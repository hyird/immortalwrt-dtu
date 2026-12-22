#include "edge_gateway.h"
#include "edge_app_internal.h"
#include "edge_modbus_gateway_map.h"
#include "edge_network.h"
#include "edge_paths.h"
#include "edge_spool_files.h"
#include "edge_util.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include "edge_syslog.h"
#include <unistd.h>

#define GATEWAY_READ_TIMEOUT 3.
#define GATEWAY_WRITE_TIMEOUT 10.
#define CSV_TEMP EDGE_GATEWAY_CSV_PATH ".tmp"

static bool export_csv(void *context, void *reply) {
    (void)reply;
    const edge_gateway *gateway = context;
    return edge_modbus_gateway_export(gateway->map, CSV_TEMP) &&
           !rename(CSV_TEMP, EDGE_GATEWAY_CSV_PATH);
}

static void exported(void *context, bool success, const void *reply) {
    (void)context;
    (void)reply;
    if (!success) {
        remove(CSV_TEMP);
        remove(EDGE_GATEWAY_CSV_PATH);
        edge_syslog(LOG_ERR, "cannot export Modbus gateway register map");
    }
}

static void stop_sampling(edge_app *app) {
    /* A full control socket can postpone this optimization, not a committed
     * disable. A further sample or worker exit gives us another chance. */
    app->gateway.stop_sampling_pending = !edge_acquisition_set_gateway_enabled(app->acquisition, false);
}

void edge_gateway_sample(void *context, const uint8_t platform[16],
                                const edge_acquisition_sample *sample) {
    edge_app *app = context;
    if (app->gateway.stop_sampling_pending)
        stop_sampling(app);
    const uint64_t now = edge_monotonic_ms();
    edge_modbus_gateway_update(app->gateway.map, platform, sample, now);
    /* A prepared order or settings change must also see invalidations and
     * readbacks while its private fork snapshot is being persisted. */
    if (app->gateway.change.map)
        edge_modbus_gateway_update(app->gateway.change.map, platform, sample, now);
    if (sample == NULL)
        edge_gateway_commands_stopped(app);
}

edge_modbus_gateway *edge_gateway_prepare(
    const edge_acquisition_source *sources, size_t count, const edge_gateway_config *settings) {
    const uint16_t port = settings->port;
    for (size_t s = 0; s < count; ++s) {
        const edge_runtime_config *config = sources[s].config;
        for (size_t i = 0; i < config->item_count; ++i) {
            const iot_edge_v1_ConfigItem *item = &config->items[i];
            if ((item->which_item == iot_edge_v1_ConfigItem_endpoint_tag &&
                 item->item.endpoint.enabled &&
                 item->item.endpoint.mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
                 item->item.endpoint.port == port) ||
                (item->which_item == iot_edge_v1_ConfigItem_dtu_tag &&
                 item->item.dtu.enabled &&
                 item->item.dtu.south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
                 item->item.dtu.south_port == port))
                return NULL;
        }
    }
    edge_modbus_gateway *map = edge_modbus_gateway_prepare(EDGE_GATEWAY_MAP_PATH, sources, count);
    if (map && !edge_modbus_gateway_set_unit_id(map, settings->unit_id)) {
        edge_modbus_gateway_free(map);
        return NULL;
    }
    return map;
}

/* A settings or snapshot commit can still fail after the map rename. Keep
 * the old inode until that commit succeeds, without copying the map. */
#define PREVIOUS_MAP EDGE_GATEWAY_MAP_PATH ".previous"
#define MAP_OWNER EDGE_SPOOL_ROOT "/gateway.pending"

static bool clear_backup(void) {
    return (!unlink(PREVIOUS_MAP) || errno == ENOENT) &&
           (!unlink(MAP_OWNER) || errno == ENOENT);
}

bool edge_gateway_publish(edge_modbus_gateway *map, edge_map_change *change, const edge_spool *owner) {
    *change = EDGE_MAP_UNCHANGED;
    if (!edge_modbus_gateway_dirty(map))
        return true;
    if (!clear_backup())
        return false;
    const bool existing = link(EDGE_GATEWAY_MAP_PATH, PREVIOUS_MAP) == 0;
    if (!existing) {
        if (errno != ENOENT)
            return false;
        /* A valid map always has a header. An empty backup marks a create
         * even if the worker is killed after rename and before reporting. */
        const int fd = open(PREVIOUS_MAP, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0)
            return false;
        close(fd);
    }
    /* One serialized publisher. Pin the exact staging inode across promotion,
     * even when a revision/digest is retried. Both links live on tmpfs. */
    if (owner) {
        char begin[224];
        if (!spool_path(begin, sizeof(begin), owner->directory, "staging/begin.pb") ||
            link(begin, MAP_OWNER)) {
            edge_gateway_discard_backup();
            return false;
        }
    }
    if (!edge_modbus_gateway_commit(map, EDGE_GATEWAY_MAP_PATH)) {
        edge_gateway_discard_backup();
        return false;
    }
    *change = existing ? EDGE_MAP_REPLACED : EDGE_MAP_CREATED;
    return true;
}

static void discard_partial_map(void) {
    if (unlink(EDGE_GATEWAY_MAP_PATH ".tmp") && errno != ENOENT)
        edge_syslog(LOG_WARNING, "cannot remove interrupted Modbus map: %m");
}

bool edge_gateway_recover(void) {
    struct stat backup;
    discard_partial_map();
    if (stat(PREVIOUS_MAP, &backup))
        return errno == ENOENT && (!unlink(MAP_OWNER) || errno == ENOENT);
    if (backup.st_size) {
        if (rename(PREVIOUS_MAP, EDGE_GATEWAY_MAP_PATH))
            return false;
        /* Before publication these names may still reference the same inode. */
    } else if (unlink(EDGE_GATEWAY_MAP_PATH) && errno != ENOENT) {
        return false;
    }
    return clear_backup();
}

bool edge_gateway_resolve_checkpoint(const char *directory, bool rollback_active) {
    struct stat owner;
    if (lstat(MAP_OWNER, &owner))
        return errno == ENOENT;
    /* A crash before promotion still leaves the publishing snapshot staged.
     * An active snapshot may undo only its own map, never another platform's
     * or a stale backup from an earlier, already committed publication. */
    const char *parts[] = {"staging/begin.pb", "active/begin.pb"};
    for (unsigned i = 0; i < (rollback_active ? 2U : 1U); ++i) {
        struct stat begin;
        char path[224];
        if (!spool_path(path, sizeof(path), directory, parts[i]))
            return false;
        if (lstat(path, &begin)) {
            if (errno == ENOENT || errno == ENOTDIR)
                continue;
            return false;
        }
        if (owner.st_dev == begin.st_dev && owner.st_ino == begin.st_ino)
            return edge_gateway_recover();
    }
    return true;
}

void edge_gateway_discard_backup(void) {
    if (!clear_backup())
        edge_syslog(LOG_WARNING, "cannot remove previous Modbus map: %m");
}

void edge_gateway_finish(edge_map_change change, bool committed) {
    if (change == EDGE_MAP_UNCHANGED)
        return;
    if (committed) {
        edge_gateway_discard_backup();
    } else if (!edge_gateway_recover()) {
        edge_syslog(LOG_ERR, "cannot restore previous Modbus map: %m");
    }
}

void edge_gateway_activate(edge_gateway *gateway, edge_modbus_gateway *map) {
    edge_modbus_gateway_replace(gateway->server, map);
    edge_modbus_gateway_free(gateway->map);
    gateway->map = map;
    edge_task_cancel(EV_DEFAULT, &gateway->csv);
    if (map) {
        map->dirty = false; /* Publication was in a child, not this address space. */
        if (!edge_task_start(EV_DEFAULT, &gateway->csv, "edge-map-csv", GATEWAY_WRITE_TIMEOUT,
                             export_csv, exported, gateway, 0))
            exported(gateway, false, NULL);
    } else {
        remove(CSV_TEMP);
        remove(EDGE_GATEWAY_CSV_PATH);
    }
}

void edge_gateway_close(edge_gateway *gateway) {
    edge_task_cancel(EV_DEFAULT, &gateway->resolution);
    edge_task_cancel(EV_DEFAULT, &gateway->persistence);
    edge_task_cancel(EV_DEFAULT, &gateway->csv);
    edge_task_cancel(EV_DEFAULT, &gateway->page);
    edge_modbus_gateway_close(gateway->change.server);
    edge_modbus_gateway_free(gateway->change.map);
    edge_modbus_gateway_close(gateway->server);
    edge_modbus_gateway_free(gateway->map);
    *gateway = (edge_gateway){0};
    remove(CSV_TEMP);
    remove(EDGE_GATEWAY_CSV_PATH);
}

uint8_t edge_gateway_write(void *context,
                              const edge_modbus_gateway_write *write,
                              uint8_t command_id[16], uint64_t deadline_ms) {
    edge_app *app = context;
    const uint64_t now = edge_monotonic_ms();
    if (now == 0U || now >= deadline_ms)
        return 4U;
    /* A rebound listener must still wait for the old command's readback. */
    edge_gateway_command *pending = &app->gateway.pending;
    if (pending->active)
        return 6U;
    if (!edge_random_bytes(command_id, 16U))
        return 4U;
    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    request.command_id.size = request.device_id.size = 16U;
    memcpy(request.command_id.bytes, command_id, 16U);
    memcpy(request.device_id.bytes, write->device_id, 16U);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id),
              write->element_id);
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value =
        iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value,
              sizeof(request.values[0].expected.value.string_value), write->value);
    request.external_io = write->external_io;
    const uint64_t remaining = deadline_ms - now;
    request.timeout_ms = remaining > UINT32_MAX ? UINT32_MAX : (uint32_t)remaining;
    request.readback_count = 1U;
    request.has_start_before_ms = true;
    /* This is a trusted local monotonic deadline, not a remote DB timestamp.
     * The public acquisition API still stamps/checks the current generation. */
    request.start_before_ms = 1;
    pending->active = true;
    pending->external_io = write->external_io;
    memcpy(pending->command_id, command_id, 16U);
    memcpy(pending->platform_id, write->platform_id, 16U);
    memcpy(pending->device_id, write->device_id, 16U);
    char error[256] = {0};
    if (!edge_acquisition_command_for_platform_until(
            app->acquisition, write->platform_id, &request, deadline_ms,
            deadline_ms, error, sizeof(error))) {
        pending->active = false;
        return 6U;
    }
    return 0U;
}

bool edge_gateway_owns_result(void *context, const uint8_t platform_id[16],
                              const iot_edge_v1_CommandResult *result) {
    const edge_app *app = context;
    const edge_gateway_command *pending = &app->gateway.pending;
    return pending->active && result && result->command_id.size == 16U && result->device_id.size == 16U &&
           !memcmp(pending->command_id, result->command_id.bytes, 16U) &&
           !memcmp(pending->platform_id, platform_id, 16U) &&
           !memcmp(pending->device_id, result->device_id.bytes, 16U);
}

bool edge_gateway_consume_result(edge_app *app, const uint8_t platform_id[16],
                                 const iot_edge_v1_CommandResult *result) {
    if (!edge_gateway_owns_result(app, platform_id, result))
        return false;
    edge_gateway_command *pending = &app->gateway.pending;
    const bool success =
        result->state == iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED;
    const bool external_io = pending->external_io;
    pending->active = false; /* Release before completion can submit the next point. */
    if (success && external_io) {
        /* Protocol reads already publish samples while parsing. External IO
         * reports the real output readback here, ahead of its ordinary period. */
        for (pb_size_t value = 0U; value < result->actual_values_count; ++value) {
            const iot_edge_v1_TelemetryValue *actual = &result->actual_values[value];
            edge_acquisition_sample sample = {
                .valid = actual->has_value,
                .observed_at_ms = result->completed_at_ms,
                .value = actual->value,
            };
            memcpy(sample.device_id, result->device_id.bytes, 16U);
            edge_copy_text(sample.element_id, sizeof(sample.element_id),
                      actual->element_id);
            edge_gateway_sample(app, platform_id, &sample);
        }
    }
    /* A replaced/destroyed server has no matching random command ID. */
    edge_modbus_gateway_write_result(app->gateway.server,
                                     result->command_id.bytes, success);
    return true;
}

void edge_gateway_commands_stopped(edge_app *app) {
    /* Only after the old worker is definitely stopped and its IPC is closed:
     * no further result can arrive, so these IDs may now be retired. */
    edge_gateway_command *pending = &app->gateway.pending;
    if (!pending->active)
        return;
    pending->active = false;
    edge_modbus_gateway_write_result(app->gateway.server, pending->command_id,
                                     false);
}

static void refresh_binding(edge_app *app);

typedef struct {
    char device[33], error[257];
} gateway_resolution;

static bool migrate_interface(void *context, void *reply) {
    const edge_app *app = context;
    gateway_resolution *result = reply;
    edge_gateway_config candidate = app->config.gateway;
    const char *previous = candidate.interface_name[0] ? candidate.interface_name : app->config.lan_interface;
    if (!edge_network_gateway_migrate(previous, result->device, result->error, sizeof(result->error)) ||
        !strcmp(result->device, candidate.interface_name))
        return true;
    edge_copy_text(candidate.interface_name, sizeof(candidate.interface_name), result->device);
    if (!edge_config_save_modbus_gateway(&candidate))
        edge_copy_text(result->error, sizeof(result->error),
                       "cannot atomically persist legacy gateway interface migration");
    return true;
}

static void migrated(void *context, bool success, const void *reply) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    const gateway_resolution *result = reply;
    gateway->migrating = false;
    if (!success || result->error[0]) {
        edge_copy_text(gateway->error, sizeof(gateway->error),
                       success ? result->error : "gateway interface migration failed or timed out");
        edge_syslog(LOG_ERR, "Modbus gateway stopped: %s", gateway->error);
        return;
    }
    edge_copy_text(app->config.gateway.interface_name, sizeof(app->config.gateway.interface_name),
                   result->device);
    if (app->config.gateway.enabled)
        refresh_binding(app);
}

void edge_gateway_migrate(edge_app *app) {
    if (app->stopping)
        return;
    /* Interface migration may overlap acquisition plans, which only depend
     * on enabled/port/unit. Settings and the first bind wait for its result. */
    app->gateway.migrating = edge_task_start(app->loop, &app->gateway.resolution,
        "edge-gw-migrate", GATEWAY_WRITE_TIMEOUT, migrate_interface, migrated, app,
        sizeof(gateway_resolution));
    if (!app->gateway.migrating)
        migrated(app, false, NULL);
}

static void close_listener(edge_gateway *gateway) {
    edge_modbus_gateway_close(gateway->server);
    gateway->server = NULL;
    gateway->device[0] = '\0';
    gateway->ifindex = 0;
}

static bool check_binding(void *context, void *reply) {
    const edge_app *app = context;
    gateway_resolution *result = reply;
    const edge_network_binding *binding = &app->gateway.binding;
    return edge_network_gateway_resolve(binding->logical_name, binding, result->device,
                                        result->error, sizeof(result->error)) || result->error[0];
}

static bool obsolete_refresh(edge_app *app) {
    edge_gateway *gateway = &app->gateway;
    gateway->refreshing = false;
    if (app->stopping || !app->config.gateway.enabled || !gateway->network_available)
        return true;
    if (gateway->refresh_again || (gateway->change.session && !gateway->change.order)) {
        refresh_binding(app);
        return true;
    }
    return false;
}

static void binding_checked(void *context, bool success, const void *reply) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    const edge_network_binding *binding = &gateway->binding;
    if (obsolete_refresh(app) || strcmp(binding->logical_name, app->config.gateway.interface_name))
        return;
    const gateway_resolution *result = reply;
    if (!success || result->error[0]) {
        close_listener(gateway);
        edge_copy_text(gateway->error, sizeof(gateway->error),
                       success ? result->error : "cannot validate logical interface");
        return;
    }
    gateway->error[0] = '\0';
    /* A recovering listener still owns the binding, even with no open FD. */
    if (gateway->server && gateway->ifindex == binding->ifindex &&
        !strcmp(result->device, gateway->device))
        return;
    close_listener(gateway);
    gateway->server = edge_modbus_gateway_listen(
        app->loop, gateway->map, result->device, app->config.gateway.port);
    if (!gateway->server) {
        edge_copy_text(gateway->error, sizeof(gateway->error),
                       "cannot bind logical interface L3 device");
        return;
    }
    edge_copy_text(gateway->device, sizeof(gateway->device), result->device);
    gateway->ifindex = binding->ifindex;
    edge_modbus_gateway_set_writer(gateway->server, edge_gateway_write, app);
}

static void gateway_resolved(void *context, const edge_network_binding *binding) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    if (obsolete_refresh(app) || !binding ||
        strcmp(binding->logical_name, app->config.gateway.interface_name))
        return;
    gateway->binding = *binding;
    gateway->refreshing = edge_task_start(app->loop, &gateway->resolution, "edge-gw-iface",
        GATEWAY_READ_TIMEOUT, check_binding, binding_checked, app, sizeof(gateway_resolution));
    if (!gateway->refreshing)
        binding_checked(app, false, NULL);
}

static void refresh_binding(edge_app *app) {
    if (app->stopping)
        return;
    edge_gateway *gateway = &app->gateway;
    const bool available = gateway->network_available;
    if (available && (gateway->refreshing || (gateway->change.session && !gateway->change.order))) {
        gateway->refresh_again = true;
        return;
    }
    gateway->refresh_again = false;
    if (available && edge_network_watch_resolve(app->network_watch,
            app->config.gateway.interface_name, gateway_resolved, app)) {
        gateway->refreshing = true;
        return;
    }
    close_listener(gateway);
    edge_copy_text(gateway->error, sizeof(gateway->error),
                   available ? "cannot query logical interface" :
                               "network event subscription unavailable; reconnecting");
}

void edge_gateway_network_changed(void *context, bool available) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    gateway->network_available = available;
    if (gateway->change.settings.enabled)
        gateway->change.stale = true;
    if (!gateway->migrating && app->config.gateway.enabled)
        refresh_binding(app);
}

bool edge_gateway_busy(const edge_app *app) {
    return app->gateway.change.session != NULL;
}

static bool current_session(const edge_gateway_change *change) {
    const edge_session *session = change->session;
    return !session->app->stopping && session->websocket_open && session->identity.enrolled &&
           session->identity.epoch == change->epoch &&
           session->connection_generation == change->connection_generation;
}

static void complete_change(edge_app *app, const char *error) {
    edge_gateway *gateway = &app->gateway;
    edge_gateway_change *change = &gateway->change;
    if (error && change->sampling_changed)
        stop_sampling(app);
    edge_modbus_gateway_close(change->server);
    edge_modbus_gateway_free(change->map);
    change->map = NULL;
    change->server = NULL;
    if (current_session(change))
        change->complete(change->session, error);
    *change = (edge_gateway_change){0};
    if (gateway->refresh_again && !gateway->refreshing && app->config.gateway.enabled)
        refresh_binding(app);
}

static const char order_error[] = "映射已变化、排序无效或保存失败；请重新读取后排序";
static const char stale_error[] = "网络状态已变化，请稍后重试";
static const char busy_error[] = "配置切换中，请稍后重试";
static const char map_error[] = "地址映射不可用、容量已满或监听端口冲突";

typedef enum { SAVED, MAP_FAILED_TO_SAVE, SETTINGS_FAILED_TO_SAVE } save_status;

static bool persist_change(void *context, void *reply) {
    const edge_app *app = context;
    const edge_gateway_change *change = &app->gateway.change;
    save_status *status = reply;
    if (change->order) {
        /* No settings or checkpoint follows an order. The atomic rename
         * alone commits it, just as it does for the next boot. */
        *status = clear_backup() &&
                  edge_modbus_gateway_commit(change->map, EDGE_GATEWAY_MAP_PATH)
                      ? SAVED : MAP_FAILED_TO_SAVE;
        return true;
    }
    edge_map_change publication;
    if (!edge_gateway_publish(change->map, &publication, NULL)) {
        *status = MAP_FAILED_TO_SAVE;
        return true;
    }
    const bool saved = edge_config_save_modbus_gateway(&change->settings);
    edge_gateway_finish(publication, saved);
    *status = saved ? SAVED : SETTINGS_FAILED_TO_SAVE;
    return true;
}

static bool same_order(const edge_modbus_gateway *disk, const edge_modbus_gateway *map) {
    if (disk->count != map->count)
        return false;
    for (size_t i = 0; i < disk->count; ++i) {
        const edge_gateway_point *a = &disk->points[i], *b = &map->points[i];
        if (memcmp(a->platform, b->platform, 16) || memcmp(a->device, b->device, 16) ||
            strcmp(a->element, b->element))
            return false;
    }
    return true;
}

static bool recover_change(void *context, void *reply) {
    const edge_app *app = context;
    const edge_gateway_change *change = &app->gateway.change;
    bool *committed = reply;
    *committed = false;
    if (change->order) {
        /* A killed writer can have completed rename. Compare only persisted
         * identities; the live layout and samples aren't in the map file. */
        discard_partial_map();
        edge_modbus_gateway *disk = edge_modbus_gateway_load(EDGE_GATEWAY_MAP_PATH);
        if (!disk)
            return false;
        *committed = same_order(disk, change->map);
        const bool known = *committed || same_order(disk, app->gateway.map);
        edge_modbus_gateway_free(disk);
        return known;
    }
    const bool restored = !edge_modbus_gateway_dirty(change->map) || edge_gateway_recover();
    /* A lost exit status is not proof that the UCI rename did not happen. */
    return edge_config_save_modbus_gateway(&app->config.gateway) && restored;
}

static void activate_change(edge_app *app) {
    edge_gateway *gateway = &app->gateway;
    edge_gateway_change *change = &gateway->change;
    /* Once authorized and persisted the change is node state, even if the
     * requester disconnected. Never activate a stale physical binding. */
    if (!change->order) {
        const bool disabling = app->config.gateway.enabled && !change->settings.enabled;
        app->config.gateway = change->settings;
        if (change->server || !change->settings.enabled || change->stale)
            close_listener(gateway);
        /* Until all clients are gone a queued partial write can still need
         * the preceding command's readback to merge the untouched words. */
        if (disabling)
            stop_sampling(app);
        gateway->error[0] = '\0';
        if (change->stale) {
            gateway->refresh_again = true;
        } else if (change->settings.enabled) {
            if (change->server) {
                gateway->server = change->server;
                change->server = NULL;
                edge_modbus_gateway_set_writer(gateway->server, edge_gateway_write, app);
                edge_modbus_gateway_start(gateway->server);
            }
            gateway->ifindex = change->binding.ifindex;
            edge_copy_text(gateway->device, sizeof(gateway->device), change->device);
        }
    }
    edge_gateway_activate(gateway, change->map);
    change->map = NULL;
    complete_change(app, NULL);
}

static void recovered(void *context, bool success, const void *reply) {
    edge_app *app = context;
    if (!success) {
        /* Don't serve or acknowledge either layout if flash is unreadable. */
        edge_syslog(LOG_ERR, "cannot resolve interrupted gateway persistence");
        close_listener(&app->gateway);
        ev_break(app->loop, EVBREAK_ALL);
    } else if (*(const bool *)reply) {
        activate_change(app);
    } else {
        complete_change(app, "网关配置保存超时或进程异常");
    }
}

static void change_saved(void *context, bool success, const void *reply) {
    edge_app *app = context;
    if (!success) {
        if (!edge_task_start(app->loop, &app->gateway.persistence, "edge-gw-undo", GATEWAY_WRITE_TIMEOUT,
                             recover_change, recovered, app, sizeof(bool)))
            recovered(app, false, NULL);
        return;
    }
    const save_status status = *(const save_status *)reply;
    if (status == SAVED)
        activate_change(app);
    else
        complete_change(app, app->gateway.change.order ? order_error :
            status == MAP_FAILED_TO_SAVE ? "无法持久保存地址映射" : "无法持久保存网关配置");
}

static bool begin_save(edge_app *app) {
    return edge_task_start(app->loop, &app->gateway.persistence, "edge-gw-save",
                           GATEWAY_WRITE_TIMEOUT, persist_change, change_saved, app, sizeof(save_status));
}

typedef struct {
    gateway_resolution interface;
    edge_gateway_snapshot map;
} gateway_preparation;

static bool prepare_settings(void *context, void *reply) {
    edge_app *app = context;
    const edge_gateway_change *change = &app->gateway.change;
    const edge_gateway_config *settings = &change->settings;
    gateway_resolution *result = reply;
    if (!edge_network_gateway_resolve(settings->interface_name,
                                      settings->enabled ? &change->binding : NULL,
                                      result->device, result->error, sizeof(result->error)))
        return result->error[0] != '\0';
    if (settings->enabled) {
        edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
        const size_t count = edge_app_sources(app, NULL, NULL, sources);
        edge_modbus_gateway *map = edge_gateway_prepare(sources, count, settings);
        if (map) {
            edge_gateway_snapshot_save(&((gateway_preparation *)reply)->map, map);
            edge_modbus_gateway_free(map);
        } else {
            edge_copy_text(result->error, sizeof(result->error), map_error);
        }
    }
    return true;
}

static void settings_prepared(void *context, bool success, const void *reply) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    edge_gateway_change *change = &gateway->change;
    const gateway_resolution *result = reply;
    if (change->stale || !current_session(change)) {
        complete_change(app, stale_error);
        return;
    }
    if (!success || result->error[0]) {
        complete_change(app, success ? result->error : "网关配置校验失败或超时");
        return;
    }
    if (change->settings.enabled) {
        change->map = edge_gateway_snapshot_load(&((const gateway_preparation *)reply)->map);
        if (!change->map) {
            complete_change(app, map_error);
            return;
        }
        edge_gateway_copy_samples(change->map, gateway->map);
        edge_copy_text(change->device, sizeof(change->device), result->device);
        if (!gateway->server || app->config.gateway.port != change->settings.port ||
            gateway->ifindex != change->binding.ifindex || strcmp(gateway->device, change->device)) {
            change->server = edge_modbus_gateway_reserve(
                app->loop, change->map, change->device, change->settings.port);
            if (!change->server) {
                complete_change(app, "无法绑定监听接口或端口");
                return;
            }
        }
    }
    if (!app->config.gateway.enabled && change->settings.enabled) {
        if (!edge_acquisition_set_gateway_enabled(app->acquisition, true)) {
            complete_change(app, "采集进程忙，请稍后重试");
            return;
        }
        gateway->stop_sampling_pending = false;
        change->sampling_changed = true;
    }
    if (!begin_save(app))
        complete_change(app, busy_error);
}

static bool validate_settings(edge_app *app) {
    const size_t size = app->gateway.change.settings.enabled ?
        sizeof(gateway_preparation) : sizeof(gateway_resolution);
    return edge_task_start(app->loop, &app->gateway.persistence, "edge-gw-check",
                           GATEWAY_READ_TIMEOUT, prepare_settings, settings_prepared, app, size);
}

static void settings_resolved(void *context, const edge_network_binding *binding) {
    edge_app *app = context;
    edge_gateway_change *change = &app->gateway.change;
    if (!binding || change->stale || !current_session(change)) {
        complete_change(app, stale_error);
        return;
    }
    change->binding = *binding;
    if (!validate_settings(app))
        complete_change(app, busy_error);
}

bool edge_gateway_begin_change(edge_session *session, const iot_edge_v1_ModbusGatewayRequest *request,
                               edge_gateway_complete complete, char *error, size_t error_size) {
    edge_app *app = session->app;
    if (app->stopping || edge_gateway_busy(app) || app->gateway.migrating ||
        edge_app_acquisition_busy(app)) {
        edge_set_error(error, error_size, busy_error);
        return false;
    }
    edge_gateway_change *change = &app->gateway.change;
    *change = (edge_gateway_change){
        .session = session, .complete = complete, .epoch = session->identity.epoch,
        .connection_generation = session->connection_generation,
        .id = request->request_id, .order = request->has_order,
        .include_points = request->include_points, .offset = request->offset, .limit = request->limit,
    };
    if (app->gateway.refreshing && !request->has_order)
        app->gateway.refresh_again = true;
    const char *failure = busy_error;
    if (request->has_order) {
        if (request->has_settings || request->include_points || !app->config.gateway.enabled ||
            !edge_modbus_gateway_listening(app->gateway.server)) {
            failure = "请启用网关并单独提交地址排序";
        } else if (!edge_gateway_plan_order(app->gateway.map, session->platform.config->id,
                                            &request->order, &change->map)) {
            failure = order_error;
        } else if (!change->map) {
            complete_change(app, NULL);
            return true;
        } else if (begin_save(app)) {
            return true;
        }
    } else {
        const iot_edge_v1_ModbusGatewaySettings *settings = &request->settings;
        if (!settings->port || settings->port > 65535U || settings->unit_id > 247U) {
            failure = "监听端口或从站 ID 无效（ID 必须为 1..247）";
        } else {
            change->settings = (edge_gateway_config){
                .enabled = settings->enabled, .port = (uint16_t)settings->port,
                .unit_id = settings->unit_id ? (uint8_t)settings->unit_id : 1U,
            };
            edge_copy_text(change->settings.interface_name, sizeof(change->settings.interface_name),
                           settings->interface_name);
            if (settings->enabled) {
                if (app->gateway.network_available &&
                    edge_network_watch_resolve(app->network_watch, settings->interface_name,
                                               settings_resolved, app))
                    return true;
                failure = "无法查询逻辑接口，请检查网络后重试";
            } else if (validate_settings(app)) {
                return true;
            }
        }
    }
    edge_modbus_gateway_free(change->map);
    *change = (edge_gateway_change){0};
    edge_set_error(error, error_size, failure);
    return false;
}

void edge_gateway_describe(const edge_app *app, const edge_platform *platform,
                           const iot_edge_v1_ModbusGatewayRequest *request,
                           iot_edge_v1_ModbusGatewayResult *result) {
    result->has_settings = true;
    const edge_gateway_config *settings = &app->config.gateway;
    result->settings.enabled = settings->enabled;
    result->settings.port = settings->port;
    result->settings.unit_id = settings->unit_id;
    edge_copy_text(result->settings.interface_name,
                   sizeof(result->settings.interface_name), settings->interface_name);
    if (result->success && !request->has_settings && app->gateway.error[0])
        edge_copy_text(result->message, sizeof(result->message), app->gateway.error);
    if (!result->success || !request->include_points)
        return;

    edge_modbus_gateway *loaded = NULL;
    const edge_modbus_gateway *map = app->gateway.map;
    if (!map) {
        loaded = edge_modbus_gateway_load(EDGE_GATEWAY_MAP_PATH);
        map = loaded;
        if (!map) {
            edge_copy_text(result->message, sizeof(result->message), "无法读取寄存器地址预留表");
            result->success = false;
            return;
        }
    }
    if (!edge_modbus_gateway_digest(map, platform->config->id,
                                    result->mapping_digest.bytes)) {
        edge_modbus_gateway_free(loaded);
        edge_copy_text(result->message, sizeof(result->message), "无法计算映射表版本");
        result->success = false;
        return;
    }
    result->mapping_digest.size = 32;
    result->success = edge_modbus_gateway_points(
        map, platform->config->id, &platform->runtime_config,
        app->config.gateway.enabled,
        edge_modbus_gateway_listening(app->gateway.server), request,
        result, edge_monotonic_ms());
    edge_modbus_gateway_free(loaded);
}
