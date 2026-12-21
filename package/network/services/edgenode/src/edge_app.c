#include "edge_app_internal.h"
#include "edge_network.h"
#include "edge_process.h"
#include "edge_status.h"
#include "edge_terminal.h"
#include "edge_util.h"
#include "edge_version.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

static void traffic_ready(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    edge_app *app = watcher->data;
    edge_traffic_drain(&app->traffic);
}

edge_session *edge_app_session(edge_app *app,
                               const uint8_t platform_id[16]) {
    if (app == NULL || platform_id == NULL)
        return NULL;
    for (size_t index = 0U; index < app->config->platform_count; ++index)
        if (memcmp(app->sessions[index].platform.config->id, platform_id, 16U) == 0)
            return &app->sessions[index];
    return NULL;
}

static void uplink_recovered(void *context) {
    edge_app *app = context;
    const uint64_t now_ms = edge_monotonic_ms();
    for (size_t i = 0; i < app->config->platform_count; ++i)
        edge_ws_wake(&app->sessions[i], now_ms);
}

static void status_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_app *app = timer->data;
    edge_ws_vpn_start(app);
    edge_terminal_reap();
    edge_status_platform platforms[EDGE_MAX_PLATFORMS];
    for (size_t index = 0U; index < app->config->platform_count; ++index) {
        const edge_session *session = &app->sessions[index];
        platforms[index] = (edge_status_platform){
            .config = session->platform.config,
            .runtime_config = &session->platform.runtime_config,
            .staging_config = &session->platform.spool.staging_config,
            .outbox = &session->platform.spool.outbox,
            .phase = session->retry.phase,
            .last_heartbeat_ms = session->last_report_ms,
            .last_inbound_ms = session->last_inbound_ms,
            .heartbeat_interval_sec = session->report_interval_sec,
            .websocket_open = session->websocket_open,
            .enrolled = session->enrolled,
        };
    }
    const edge_status_snapshot snapshot = {
        .software_version = EDGE_SOFTWARE_VERSION,
        .now_ms = edge_monotonic_ms(),
        .platforms = platforms,
        .platform_count = app->config->platform_count,
    };
    (void)edge_status_write(&snapshot);
    edge_process_report_progress();
}

static void close_platforms(edge_app *app) {
    for (size_t i = 0; i < app->config->platform_count; ++i)
        edge_platform_close(&app->sessions[i].platform);
    free(app);
}

edge_app *edge_app_create(struct ev_loop *loop, const edge_app_config *config) {
    if (!loop || !config || config->platform_count > EDGE_MAX_PLATFORMS)
        return NULL;
    edge_app *app = calloc(1U, sizeof(*app));
    if (!app) {
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 2U);
        return NULL;
    }
    edge_log_init();
    app->loop = loop;
    app->config_storage = *config;
    config = &app->config_storage;
    app->config = config;
    app->traffic.event_fd = app->traffic.query_fd = -1;
    edge_ws_reports_init(app);
    for (size_t index = 0; index < config->platform_count; ++index) {
        edge_session *session = &app->sessions[index];
        if (!edge_platform_open(&session->platform, &config->platforms[index]) ||
            !edge_ws_init(session, app, index))
            goto failed;
    }
    edge_app_acquisition_init(app);
    ev_timer_init(&app->status_timer, status_timer, 0.0, 0.0);
    app->status_timer.data = app;
    char error[256] = {0};
    if (edge_app_apply(app, NULL, 0, NULL, error, sizeof(error)) != EDGE_APPLY_OK) {
        syslog(LOG_ERR, "acquisition or gateway initialization rejected: %s", error);
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 6U);
        goto failed;
    }
    edge_gateway_migrate(app);
    app->network_watch = edge_network_watch_open(loop, edge_gateway_network_changed,
        edge_ws_network_inventory_changed, uplink_recovered, app, &app->gateway.network_available);
    if (!app->gateway.error[0])
        edge_gateway_network_changed(app, app->gateway.network_available);
    if (app->gateway.error[0])
        syslog(LOG_ERR, "Modbus gateway stopped: %s", app->gateway.error);
    return app;

failed:
    close_platforms(app);
    return NULL;
}

void edge_app_start(edge_app *app) {
    if (app == NULL)
        return;
    edge_ws_vpn_start(app);
    _Static_assert(EDGE_MAX_PLATFORMS <= EDGE_TRAFFIC_MAX_PLATFORMS, "traffic platform capacity");
    if (edge_traffic_open(&app->traffic, app->config->platform_count, edge_monotonic_ms())) {
        ev_io_init(&app->traffic_io, traffic_ready, app->traffic.event_fd, EV_READ);
        app->traffic_io.data = app;
        ev_io_start(app->loop, &app->traffic_io);
    } else {
        syslog(LOG_WARNING, "TCP traffic accounting unavailable");
    }
    ev_timer_start(app->loop, &app->acquisition_timer);
    ev_timer_set(&app->status_timer, 0.1, 2.0);
    ev_timer_start(app->loop, &app->status_timer);
    edge_app_sync_acquisition_io(app);
    for (size_t index = 0; index < app->config->platform_count; ++index)
        edge_ws_start(&app->sessions[index]);
}

void edge_app_destroy(edge_app *app) {
    if (app == NULL)
        return;
    edge_ws_vpn_stop(app);
    edge_ws_network_stop(app);
    if (app->traffic.event_fd >= 0) ev_io_stop(app->loop, &app->traffic_io);
    edge_network_watch_close(app->network_watch);
    app->network_watch = NULL;
    ev_timer_stop(app->loop, &app->capability_timer);
    edge_traffic_close(&app->traffic);
    ev_timer_stop(app->loop, &app->acquisition_timer);
    ev_timer_stop(app->loop, &app->status_timer);
    edge_status_remove();
    ev_io_stop(app->loop, &app->acquisition_io);
    edge_gateway_close(&app->gateway);
    edge_acquisition_destroy(app->acquisition);
    for (size_t i = 0; i < app->config->platform_count; ++i)
        edge_ws_stop(&app->sessions[i]);
    close_platforms(app);
}
