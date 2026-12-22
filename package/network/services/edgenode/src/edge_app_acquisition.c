#include "edge_app_internal.h"
#include "edge_util.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "log.h"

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

void edge_app_sync_acquisition_io(edge_app *app) {
    const int fd = edge_acquisition_event_fd(app->acquisition);
    if (ev_is_active(&app->acquisition_io) && app->acquisition_io.fd == fd)
        return;
    ev_io_stop(app->loop, &app->acquisition_io);
    if (fd >= 0) {
        ev_io_set(&app->acquisition_io, fd, EV_READ);
        ev_io_start(app->loop, &app->acquisition_io);
    }
}

static void process_acquisition(edge_app *app, bool periodic) {
    edge_acquisition_tick(app->acquisition, edge_monotonic_ms());
    for (size_t i = 0; i < app->config.platform_count; ++i) {
        edge_ws_send_dtu_status(&app->sessions[i]);
        if (periodic)
            edge_ws_send_outbox_window(&app->sessions[i]);
    }
    edge_app_sync_acquisition_io(app);
}

static void acquisition_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    process_acquisition(timer->data, true);
}

static void acquisition_io(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    process_acquisition(watcher->data, false);
}

void edge_app_acquisition_init(edge_app *app) {
    ev_timer_init(&app->acquisition_timer, acquisition_timer, 0.0, 1.0);
    app->acquisition_timer.data = app;
    ev_io_init(&app->acquisition_io, acquisition_io, 0, EV_READ);
    app->acquisition_io.data = app;
}

typedef struct {
    edge_runtime_config config;
    edge_acquisition *acquisition;
    edge_modbus_gateway *map;
} acquisition_plan;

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
    edge_acquisition_stop(app->acquisition);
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

edge_apply_result edge_app_apply(edge_app *app, edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size) {
    acquisition_plan plan = {0};
    bool stopped = false;
    edge_platform *platform = replacement ? &replacement->platform : NULL;
    if (platform) {
        if (!edge_spool_config_valid(&platform->spool, revision, digest)) {
            edge_set_error(error, error_size, "configuration digest or item count failed");
            return EDGE_APPLY_CONFIG;
        }
        if (!edge_runtime_config_load(&plan.config, &platform->spool.staging_config, error, error_size))
            return EDGE_APPLY_CONFIG;
    }
    edge_apply_result result = prepare(app, replacement, &plan, error, error_size);
    if (result != EDGE_APPLY_OK)
        goto failed;
    if (platform) {
        if (!edge_acquisition_prepare_io_swap(app->acquisition)) {
            edge_set_error(error, error_size, "external IO samples or results have not been queued");
            result = EDGE_APPLY_IO_BUSY;
            goto failed;
        }
        stop_current(app);
        stopped = true;
    }
    if (!edge_acquisition_start(plan.acquisition, error, error_size)) {
        result = EDGE_APPLY_RUNTIME;
        goto failed;
    }
    /* No event loop dispatch until the new worker, map and snapshot agree. */
    edge_map_change change;
    if (!edge_gateway_publish(plan.map, &change)) {
        edge_set_error(error, error_size, "cannot persist gateway address map");
        result = EDGE_APPLY_GATEWAY;
        goto failed;
    }
    if (platform && !edge_spool_config_commit(&platform->spool, revision, digest)) {
        edge_gateway_finish(change, false);
        edge_set_error(error, error_size, "configuration tmpfs commit failed");
        result = EDGE_APPLY_CONFIG;
        goto failed;
    }
    edge_gateway_finish(change, true);
    edge_acquisition_destroy(app->acquisition);
    app->acquisition = plan.acquisition;
    edge_gateway_activate(&app->gateway, plan.map);
    if (platform) {
        edge_runtime_config_free(&platform->runtime_config);
        platform->runtime_config = plan.config;
        edge_app_sync_acquisition_io(app);
    }
    return EDGE_APPLY_OK;

failed:
    abort_plan(app, &plan, stopped);
    return result;
}
