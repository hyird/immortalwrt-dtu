#include "edge_app_internal.h"
#include "edge_util.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>

size_t edge_app_sources(
    edge_app *app, const edge_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]) {
    const size_t count = app->config.platform_count;
    for (size_t index = 0U; index < count; ++index) {
        edge_session *session = &app->sessions[index];
        sources[index].platform_id = session->platform.config->id;
        sources[index].priority = session->platform.config->priority;
        sources[index].bootstrap = session->platform.config->bootstrap;
        sources[index].raw_telemetry = session->identity.raw_telemetry;
        sources[index].external_io = session->identity.external_io;
        sources[index].config = session == replacement_session
                                    ? replacement_config
                                    : &session->platform.runtime_config;
    }
    return count;
}

typedef struct acquisition_plan {
    edge_runtime_config config;
    edge_acquisition *acquisition;
    edge_modbus_gateway *map;
    bool retiring;
} acquisition_plan;

static void advance_commits(edge_app *app);

void edge_app_sync_acquisition_io(edge_app *app) {
    const int fd = edge_acquisition_event_fd(app->acquisition);
    if (!ev_is_active(&app->acquisition_io) || app->acquisition_io.fd != fd) {
        ev_io_stop(app->loop, &app->acquisition_io);
        if (fd >= 0) {
            ev_io_set(&app->acquisition_io, fd, EV_READ);
            ev_io_start(app->loop, &app->acquisition_io);
        }
    }
    const int pid = edge_acquisition_child(app->acquisition);
    if (!ev_is_active(&app->acquisition_child) || app->acquisition_child.pid != pid) {
        ev_child_stop(app->loop, &app->acquisition_child);
        if (pid > 0) {
            ev_child_set(&app->acquisition_child, pid, 0);
            ev_child_start(app->loop, &app->acquisition_child);
        }
    }
    const uint64_t deadline = edge_acquisition_deadline(app->acquisition);
    if (!deadline) {
        ev_timer_stop(app->loop, &app->acquisition_timer);
    } else {
        const uint64_t now = edge_monotonic_ms();
        edge_timer_once(app->loop, &app->acquisition_timer,
                        deadline > now ? (deadline - now) / 1000.0 : 0.0);
    }
}

static void process_acquisition(edge_app *app) {
    edge_acquisition_tick(app->acquisition, edge_monotonic_ms());
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_send_dtu_status(&app->sessions[i]);
    advance_commits(app);
    edge_app_sync_acquisition_io(app);
}

static void acquisition_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    process_acquisition(timer->data);
}

static void acquisition_io(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    process_acquisition(watcher->data);
}

static void acquisition_exit(struct ev_loop *loop, ev_child *child, int events) {
    (void)events;
    ev_child_stop(loop, child);
    process_acquisition(child->data);
}

void edge_app_acquisition_init(edge_app *app) {
    ev_timer_init(&app->acquisition_timer, acquisition_timer, 0.0, 0.0);
    app->acquisition_timer.data = app;
    ev_io_init(&app->acquisition_io, acquisition_io, 0, EV_READ);
    app->acquisition_io.data = app;
    ev_child_init(&app->acquisition_child, acquisition_exit, 0, 0);
    app->acquisition_child.data = app;
}

static bool route_result(void *context, const uint8_t platform_id[16],
                         const iot_edge_v1_CommandResult *result) {
    return edge_gateway_consume_result(context, platform_id, result) ||
           edge_ws_acquisition_callbacks.command(context, platform_id, result);
}

static edge_apply_result prepare(edge_app *app, edge_session *replacement,
                                 acquisition_plan *plan, char *error, size_t error_size) {
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t count = edge_app_sources(app, replacement, &plan->config, sources);
    edge_acquisition_options options = {
        .callbacks = edge_ws_acquisition_callbacks, .context = app,
        .serial_path = app->config.serial_port, .serial_rs485 = app->config.serial_rs485,
    };
    options.callbacks.sample = edge_gateway_sample;
    options.callbacks.command = route_result;
    options.callbacks.is_local_command = edge_gateway_owns_result;
    plan->acquisition = edge_acquisition_create(&options);
    if (!plan->acquisition) {
        edge_set_error(error, error_size, "cannot allocate acquisition runtime");
        return EDGE_APPLY_RUNTIME;
    }
    (void)edge_acquisition_set_gateway_enabled(plan->acquisition, app->config.gateway.enabled);
    if (!edge_acquisition_apply_multi(plan->acquisition, sources, count,
                                      edge_monotonic_ms(), error, error_size))
        return EDGE_APPLY_RUNTIME;
    if (app->config.gateway.enabled) {
        plan->map = edge_gateway_prepare(sources, count, &app->config.gateway);
        if (!plan->map) {
            edge_set_error(error, error_size, "gateway address map unavailable, full, or listener port conflicts");
            return EDGE_APPLY_GATEWAY;
        }
    }
    return EDGE_APPLY_OK;
}

static void stop_current(edge_app *app) {
    ev_io_stop(app->loop, &app->acquisition_io);
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_close_serial_debug(&app->sessions[i],
                                   "device configuration changed; reopen serial debug");
    edge_modbus_gateway_replace(app->gateway.server, app->gateway.map);
    edge_acquisition_retire(app->acquisition, edge_monotonic_ms());
    edge_gateway_commands_stopped(app);
}

static void abort_plan(edge_app *app, acquisition_plan *plan, bool stopped) {
    /* Both workers borrow their configuration. Release physical I/O first. */
    edge_acquisition_destroy(plan->acquisition);
    edge_modbus_gateway_free(plan->map);
    edge_runtime_config_free(&plan->config);
    if (stopped) {
        char error[128] = {0};
        if (!edge_acquisition_start(app->acquisition, error, sizeof(error)))
            edge_log_write("error", "acquisition", "previous acquisition worker could not restart", error);
        edge_app_sync_acquisition_io(app);
    }
}

static edge_apply_result publish(edge_app *app, acquisition_plan *plan,
                                 const edge_config_commit *commit, char *error, size_t error_size) {
    edge_platform *platform = commit ? &commit->session->platform : NULL;
    /* Other sessions may have renegotiated capabilities during the fence. */
    if (platform) {
        for (size_t i = 0; i < app->config.platform_count; ++i) {
            const edge_session *session = &app->sessions[i];
            const uint8_t *id = session->platform.config->id;
            edge_acquisition_set_raw_telemetry(plan->acquisition, id, session->identity.raw_telemetry);
            edge_acquisition_set_external_io(plan->acquisition, id, session->identity.external_io);
        }
    }
    if (!edge_acquisition_start(plan->acquisition, error, error_size))
        return EDGE_APPLY_RUNTIME;
    edge_map_change change;
    if (!edge_gateway_publish(plan->map, &change)) {
        edge_set_error(error, error_size, "cannot persist gateway address map");
        return EDGE_APPLY_GATEWAY;
    }
    if (platform && !edge_spool_config_commit(&platform->spool, commit->revision, commit->digest)) {
        edge_gateway_finish(change, false);
        edge_set_error(error, error_size, "configuration tmpfs commit failed");
        return EDGE_APPLY_CONFIG;
    }
    edge_gateway_finish(change, true);
    edge_acquisition_destroy(app->acquisition);
    app->acquisition = plan->acquisition;
    edge_gateway_activate(&app->gateway, plan->map);
    if (platform) {
        edge_runtime_config_free(&platform->runtime_config);
        platform->runtime_config = plan->config;
    }
    return EDGE_APPLY_OK;
}

bool edge_app_acquisition_busy(const edge_app *app) {
    return app->commit_count != 0;
}

bool edge_app_commit_pending(const edge_session *session) {
    for (size_t i = 0; i < session->app->commit_count; ++i)
        if (session->app->commits[i].session == session)
            return true;
    return false;
}

/* One staged snapshot per platform, one physical owner. Build the next
 * plan only after publishing its predecessor, never against a stale map. */
static void advance_commits(edge_app *app) {
    while (app->commit_count) {
        const edge_config_commit *commit = app->commits;
        edge_session *session = commit->session;
        char error[256] = "cannot allocate acquisition plan";
        edge_apply_result result = EDGE_APPLY_RUNTIME;
        if (!app->plan) {
            app->plan = calloc(1, sizeof(*app->plan));
            if (!app->plan)
                goto complete;
            if (!edge_runtime_config_load(&app->plan->config, &session->platform.spool.staging_config,
                                          error, sizeof(error))) {
                result = EDGE_APPLY_CONFIG;
                goto complete;
            }
            result = prepare(app, session, app->plan, error, sizeof(error));
            if (result != EDGE_APPLY_OK)
                goto complete;
            if (!edge_acquisition_begin_swap(app->acquisition, edge_monotonic_ms())) {
                result = EDGE_APPLY_IO_BUSY;
                edge_set_error(error, sizeof(error), "acquisition worker busy");
                goto complete;
            }
        }
        if (!app->plan->retiring) {
            if (edge_acquisition_draining(app->acquisition))
                return;
            if (!edge_acquisition_drained(app->acquisition)) {
                result = EDGE_APPLY_IO_BUSY;
                edge_set_error(error, sizeof(error), "acquisition results have not been queued");
                goto complete;
            }
            stop_current(app);
            app->plan->retiring = true;
        }
        if (edge_acquisition_child(app->acquisition))
            return;
        result = publish(app, app->plan, commit, error, sizeof(error));
complete:
        if (app->plan && result != EDGE_APPLY_OK)
            abort_plan(app, app->plan, app->plan->retiring);
        free(app->plan);
        app->plan = NULL;
        if (session->identity.enrolled && session->identity.epoch == commit->epoch)
            edge_ws_config_complete(session, commit->revision, result, error);
        else if (result == EDGE_APPLY_OK)
            edge_ws_config_applied(session);
        --app->commit_count;
        memmove(app->commits, app->commits + 1, app->commit_count * sizeof(*commit));
    }
}

edge_apply_result edge_app_apply(edge_app *app, edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size) {
    if (!replacement) {
        acquisition_plan plan = {0};
        edge_apply_result result = prepare(app, NULL, &plan, error, error_size);
        if (result == EDGE_APPLY_OK)
            result = publish(app, &plan, NULL, error, error_size);
        if (result != EDGE_APPLY_OK)
            abort_plan(app, &plan, false);
        return result;
    }
    if (edge_gateway_busy(app) || edge_app_commit_pending(replacement)) {
        edge_set_error(error, error_size, "configuration change in progress");
        return EDGE_APPLY_IO_BUSY;
    }
    if (!edge_spool_config_valid(&replacement->platform.spool, revision, digest)) {
        edge_set_error(error, error_size, "configuration digest or item count failed");
        return EDGE_APPLY_CONFIG;
    }
    edge_config_commit *commit = &app->commits[app->commit_count++];
    commit->session = replacement;
    commit->epoch = replacement->identity.epoch;
    commit->revision = revision;
    memcpy(commit->digest, digest, sizeof(commit->digest));
    if (app->commit_count == 1) {
        advance_commits(app);
        edge_app_sync_acquisition_io(app);
    }
    return EDGE_APPLY_PENDING;
}

void edge_app_acquisition_close(edge_app *app) {
    ev_child_stop(app->loop, &app->acquisition_child);
    ev_timer_stop(app->loop, &app->acquisition_timer);
    ev_io_stop(app->loop, &app->acquisition_io);
    if (app->plan) {
        abort_plan(app, app->plan, false);
        free(app->plan);
    }
    edge_acquisition_destroy(app->acquisition);
}
