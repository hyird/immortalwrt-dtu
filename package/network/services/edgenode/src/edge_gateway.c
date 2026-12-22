#include "edge_gateway.h"
#include "edge_app_internal.h"
#include "edge_network.h"
#include "edge_paths.h"
#include "edge_util.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

void edge_gateway_export(const edge_gateway *gateway) {
    if (!gateway->map) {
        remove(EDGE_GATEWAY_CSV_PATH);
        return;
    }
    if (!edge_modbus_gateway_export(gateway->map, EDGE_GATEWAY_CSV_PATH)) {
        remove(EDGE_GATEWAY_CSV_PATH);
        syslog(LOG_ERR, "cannot export Modbus gateway register map");
    }
}

void edge_gateway_sample(void *context, const uint8_t platform[16],
                                const edge_acquisition_sample *sample) {
    edge_app *app = context;
    edge_modbus_gateway_update(app->gateway.map, platform, sample, edge_monotonic_ms());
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

bool edge_gateway_publish(edge_modbus_gateway *map, edge_map_change *change) {
    *change = EDGE_MAP_UNCHANGED;
    if (!edge_modbus_gateway_dirty(map))
        return true;
    if (unlink(PREVIOUS_MAP) && errno != ENOENT)
        return false;
    const bool existing = link(EDGE_GATEWAY_MAP_PATH, PREVIOUS_MAP) == 0;
    if (!existing && errno != ENOENT)
        return false;
    if (!edge_modbus_gateway_commit(map, EDGE_GATEWAY_MAP_PATH)) {
        if (existing)
            unlink(PREVIOUS_MAP);
        return false;
    }
    *change = existing ? EDGE_MAP_REPLACED : EDGE_MAP_CREATED;
    return true;
}

void edge_gateway_finish(edge_map_change change, bool committed) {
    if (change == EDGE_MAP_UNCHANGED)
        return;
    if (committed) {
        if (change == EDGE_MAP_REPLACED && unlink(PREVIOUS_MAP))
            syslog(LOG_WARNING, "cannot remove previous Modbus map: %m");
    } else if (change == EDGE_MAP_REPLACED ? rename(PREVIOUS_MAP, EDGE_GATEWAY_MAP_PATH)
                                           : unlink(EDGE_GATEWAY_MAP_PATH)) {
        syslog(LOG_ERR, "cannot restore previous Modbus map: %m");
    }
}

void edge_gateway_activate(edge_gateway *gateway, edge_modbus_gateway *map) {
    edge_modbus_gateway_replace(gateway->server, map);
    edge_modbus_gateway_free(gateway->map);
    gateway->map = map;
    edge_gateway_export(gateway);
}

void edge_gateway_close(edge_gateway *gateway) {
    edge_modbus_gateway_close(gateway->server);
    edge_modbus_gateway_free(gateway->map);
    *gateway = (edge_gateway){0};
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
            edge_modbus_gateway_update(app->gateway.map, platform_id, &sample,
                                       edge_monotonic_ms());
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

void edge_gateway_migrate(edge_app *app) {
    edge_gateway_config *settings = &app->config.gateway;
    const char *previous = settings->interface_name[0] ? settings->interface_name : app->config.lan_interface;
    edge_gateway_config candidate = *settings;
    if (!edge_network_gateway_migrate(previous, candidate.interface_name,
                                      app->gateway.error, sizeof(app->gateway.error)) ||
        !strcmp(candidate.interface_name, settings->interface_name))
        return;
    if (edge_config_save_modbus_gateway(&candidate))
        *settings = candidate;
    else
        edge_copy_text(app->gateway.error, sizeof(app->gateway.error),
                       "cannot atomically persist legacy gateway interface migration");
}

static void close_listener(edge_gateway *gateway) {
    edge_modbus_gateway_close(gateway->server);
    gateway->server = NULL;
    gateway->device[0] = '\0';
    gateway->ifindex = 0;
}

static void refresh_binding(edge_app *app);

static void gateway_resolved(void *context, const edge_network_binding *binding) {
    edge_app *app = context;
    edge_gateway *gateway = &app->gateway;
    gateway->refreshing = false;
    if (!binding || !app->config.gateway.enabled)
        return;
    if (gateway->refresh_again) {
        refresh_binding(app);
        return;
    }
    /* An intervening settings commit owns the new binding. */
    if (strcmp(binding->logical_name, app->config.gateway.interface_name))
        return;
    char device[33];
    if (!edge_network_gateway_resolve(app->config.gateway.interface_name, binding, device,
                                      gateway->error, sizeof(gateway->error))) {
        close_listener(gateway);
        return;
    }
    gateway->error[0] = '\0';
    /* A recovering server still owns this binding even without a listener FD.
     * A newly created interface of the same name is NOT the same binding. */
    if (gateway->server && gateway->ifindex == binding->ifindex && !strcmp(device, gateway->device))
        return;
    close_listener(gateway);
    app->gateway.server = edge_modbus_gateway_listen(
        app->loop, app->gateway.map, device, app->config.gateway.port);
    if (!app->gateway.server) {
        edge_copy_text(app->gateway.error, sizeof(app->gateway.error),
                  "cannot bind logical interface L3 device");
        return;
    }
    edge_copy_text(gateway->device, sizeof(gateway->device), device);
    gateway->ifindex = binding->ifindex;
    edge_modbus_gateway_set_writer(gateway->server, edge_gateway_write, app);
}

static void refresh_binding(edge_app *app) {
    edge_gateway *gateway = &app->gateway;
    const bool available = gateway->network_available;
    if (available && gateway->refreshing) {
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
    app->gateway.network_available = available;
    if (app->gateway.change.pending)
        app->gateway.change.stale = true;
    if (app->config.gateway.enabled)
        refresh_binding(app);
}

bool edge_gateway_busy(const edge_app *app) {
    return app->gateway.change.pending;
}

bool edge_gateway_begin_change(edge_app *app, const iot_edge_v1_ModbusGatewayRequest *request,
                               uint64_t epoch, edge_network_resolved callback, void *context,
                               char *error, size_t error_size) {
    if (edge_gateway_busy(app) || edge_app_acquisition_busy(app)) {
        edge_set_error(error, error_size, "配置切换中，请稍后重试");
        return false;
    }
    if (!edge_network_watch_resolve(app->network_watch, request->settings.interface_name,
                                    callback, context)) {
        edge_set_error(error, error_size, "无法查询逻辑接口，请检查网络后重试");
        return false;
    }
    app->gateway.change = (edge_gateway_change){
        .pending = true, .epoch = epoch, .id = request->request_id,
        .settings = request->settings, .include_points = request->include_points,
        .offset = request->offset, .limit = request->limit,
    };
    return true;
}

const edge_gateway_change *edge_gateway_end_change(edge_app *app) {
    app->gateway.change.pending = false;
    return &app->gateway.change;
}

bool edge_gateway_settings(edge_app *app, const iot_edge_v1_ModbusGatewaySettings *settings,
                           const edge_network_binding *binding, char *error, size_t error_size) {
    if (edge_gateway_busy(app) || edge_app_acquisition_busy(app)) {
        snprintf(error, error_size, "配置切换中，请稍后重试");
        return false;
    }
    if (!settings->port || settings->port > 65535U || settings->unit_id > 247U) {
        snprintf(error, error_size, "监听端口或从站 ID 无效（ID 必须为 1..247）");
        return false;
    }
    char device[33] = {0};
    if (settings->enabled && (!app->gateway.network_available || !binding)) {
        snprintf(error, error_size, "网络事件监听不可用，请稍后重试");
        return false;
    }
    if (!edge_network_gateway_resolve(settings->interface_name, binding,
                                      device, error, error_size))
        return false;
    edge_gateway_config candidate = {
        .enabled = settings->enabled,
        .port = (uint16_t)settings->port,
        .unit_id = settings->unit_id ? (uint8_t)settings->unit_id : 1U,
    };
    edge_copy_text(candidate.interface_name, sizeof(candidate.interface_name), settings->interface_name);
    const bool reuse = settings->enabled &&
                       app->gateway.server &&
                       app->config.gateway.port == settings->port &&
                       app->gateway.ifindex == binding->ifindex &&
                       !strcmp(app->gateway.device, device);
    edge_modbus_gateway *map = NULL;
    edge_modbus_gateway_server *server = NULL;
    if (settings->enabled) {
        edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
        const size_t count =
            edge_app_sources(app, NULL, NULL, sources);
        map = edge_gateway_prepare(sources, count, &candidate);
        if (!map) {
            snprintf(error, error_size, "地址映射不可用、容量已满或监听端口冲突");
            return false;
        }
        server = reuse ? app->gateway.server
                       : edge_modbus_gateway_listen(app->loop, map, device,
                                                    candidate.port);
        if (!server) {
            snprintf(error, error_size, "无法绑定监听接口或端口");
            goto failed;
        }
        if (!reuse)
            edge_modbus_gateway_set_writer(server, edge_gateway_write, app);
    }
    edge_map_change change;
    if (!edge_gateway_publish(map, &change)) {
        snprintf(error, error_size, "无法持久保存地址映射");
        goto failed;
    }
    if (!edge_acquisition_set_gateway_enabled(app->acquisition, settings->enabled)) {
        snprintf(error, error_size, "采集进程忙，请稍后重试");
        goto rollback;
    }
    if (!edge_config_save_modbus_gateway(&candidate)) {
        if (!edge_acquisition_set_gateway_enabled(app->acquisition,
                                                  app->config.gateway.enabled))
            syslog(LOG_ERR, "cannot restore gateway sampling mode after UCI failure");
        snprintf(error, error_size, "无法持久保存网关配置");
        goto rollback;
    }
    edge_gateway_finish(change, true);
    if (!reuse)
        edge_modbus_gateway_close(app->gateway.server);
    app->gateway.server = server;
    app->config.gateway = candidate;
    app->gateway.ifindex = settings->enabled ? binding->ifindex : 0;
    edge_copy_text(app->gateway.device, sizeof(app->gateway.device),
              settings->enabled ? device : "");
    app->gateway.error[0] = '\0';
    edge_gateway_activate(&app->gateway, map);
    return true;

rollback:
    edge_gateway_finish(change, false);
failed:
    if (!reuse)
        edge_modbus_gateway_close(server);
    edge_modbus_gateway_free(map);
    return false;
}

bool edge_gateway_order(edge_app *app, const uint8_t platform_id[16],
                        const iot_edge_v1_ModbusGatewayRequest *request,
                        char *error, size_t error_size) {
    if (edge_gateway_busy(app) || edge_app_acquisition_busy(app)) {
        snprintf(error, error_size, "配置切换中，请稍后重试");
        return false;
    }
    if (request->has_settings || request->include_points ||
        !app->config.gateway.enabled ||
        !edge_modbus_gateway_listening(app->gateway.server)) {
        snprintf(error, error_size, "请启用网关并单独提交地址排序");
        return false;
    }
    if (!edge_modbus_gateway_reorder(app->gateway.map, EDGE_GATEWAY_MAP_PATH,
                                     platform_id, &request->order)) {
        snprintf(error, error_size,
                 "映射已变化、排序无效或保存失败；请重新读取后排序");
        return false;
    }
    edge_modbus_gateway_replace(app->gateway.server, app->gateway.map);
    edge_gateway_export(&app->gateway);
    return true;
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
