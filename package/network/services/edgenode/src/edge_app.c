#include "edge_app_internal.h"
#include "edge_network.h"
#include "edge_status.h"
#include "edge_util.h"
#include "edge_version.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include "edge_syslog.h"

static void traffic_ready(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    edge_app *app = watcher->data;
    edge_traffic_drain(&app->traffic);
}

static void uplink_recovered(void *context) {
    edge_app *app = context;
    const uint64_t now_ms = edge_monotonic_ms();
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_wake(&app->sessions[i], now_ms);
}

static void status_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_app *app = timer->data;
    edge_status_platform platforms[EDGE_MAX_PLATFORMS];
    for (size_t index = 0U; index < app->config.platform_count; ++index) {
        const edge_session *session = &app->sessions[index];
        platforms[index] = (edge_status_platform){
            .config = session->platform.config,
            .runtime_config = &session->platform.runtime_config,
            .staging_config = &session->platform.spool.staging_config,
            .outbox = &session->platform.spool.outbox,
            .phase = session->retry.phase,
            .last_heartbeat_ms = session->heartbeat.last_report_ms,
            .last_inbound_ms = session->heartbeat.last_inbound_ms,
            .heartbeat_interval_sec = session->heartbeat.interval_sec,
            .websocket_open = session->websocket_open,
            .enrolled = session->identity.enrolled,
        };
    }
    const edge_status_snapshot snapshot = {
        .software_version = EDGE_SOFTWARE_VERSION,
        .now_ms = edge_monotonic_ms(),
        .platforms = platforms,
        .platform_count = app->config.platform_count,
    };
    if (!edge_status_write(&snapshot))
        edge_timer_once(loop, timer, 10.);
}

static void close_platforms(edge_app *app) {
    for (size_t i = 0; i < app->config.platform_count; ++i)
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
    app->config = *config;
    app->traffic.event_fd = app->traffic.query_fd = -1;
    edge_ws_reports_init(app);
    edge_app_acquisition_init(app);
    ev_timer_init(&app->status_timer, status_timer, 0.0, 0.0);
    app->status_timer.data = app;
    return app;
}

static bool read_checkpoints(void *context, void *output) {
    const edge_app *app = context;
    edge_checkpoint *checkpoints = output;
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_spool_read_checkpoint(app->config.platforms[i].id, &checkpoints[i]);
    return true;
}

static void checkpoints_loaded(void *context, bool success, const void *reply) {
    edge_app *app = context;
    if (app->stopping) return;
    if (!success) goto failed;
    const edge_checkpoint *checkpoints = reply;
    for (size_t i = 0; i < app->config.platform_count; ++i) {
        edge_session *session = &app->sessions[i];
        if (!edge_platform_open(&session->platform, &app->config.platforms[i], &checkpoints[i]) ||
            !edge_ws_init(session, app, i))
            goto failed;
    }
    edge_app_acquisition_start(app);
    return;
failed:
    edge_syslog(LOG_ERR, "cannot restore platform sessions");
    edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 4U);
    ev_break(app->loop, EVBREAK_ALL);
}

void edge_app_start(edge_app *app) {
    if (!edge_task_start(app->loop, &app->publication, "edge-restore", 5., read_checkpoints,
                         checkpoints_loaded, app, app->config.platform_count * sizeof(edge_checkpoint)))
        checkpoints_loaded(app, false, NULL);
}

void edge_app_ready(edge_app *app) {
    app->started = true;
    edge_gateway_migrate(app);
    app->network_watch = edge_network_watch_open(app->loop, edge_gateway_network_changed,
        edge_ws_network_changed, uplink_recovered, app, &app->gateway.network_available);
    if (!app->network_watch && !app->gateway.error[0])
        edge_gateway_network_changed(app, app->gateway.network_available);
    if (app->gateway.error[0])
        edge_syslog(LOG_ERR, "Modbus gateway stopped: %s", app->gateway.error);
    edge_ws_vpn_start(app);
    _Static_assert(EDGE_MAX_PLATFORMS <= EDGE_TRAFFIC_MAX_PLATFORMS, "traffic platform capacity");
    if (edge_traffic_open(&app->traffic, app->config.platform_count, edge_monotonic_ms())) {
        ev_io_init(&app->traffic_io, traffic_ready, app->traffic.event_fd, EV_READ);
        app->traffic_io.data = app;
        ev_io_start(app->loop, &app->traffic_io);
    } else {
        edge_syslog(LOG_WARNING, "TCP traffic accounting unavailable");
    }
    edge_ws_network_start(app);
    edge_timer_once(app->loop, &app->status_timer, 0.1);
    edge_app_sync_acquisition_io(app);
    for (size_t index = 0; index < app->config.platform_count; ++index)
        edge_ws_start(&app->sessions[index]);
}

bool edge_app_draining(edge_app *app) {
    app->stopping = true;
    return edge_task_active(&app->publication) || app->gateway.migrating ||
           edge_task_active(&app->gateway.persistence);
}

void edge_app_destroy(edge_app *app) {
    if (app == NULL)
        return;
    if (!app->started) {
        edge_gateway_close(&app->gateway);
        edge_app_acquisition_close(app);
        close_platforms(app);
        return;
    }
    edge_ws_vpn_stop(app);
    edge_ws_network_stop(app);
    if (app->traffic.event_fd >= 0) ev_io_stop(app->loop, &app->traffic_io);
    edge_network_watch_close(app->network_watch);
    app->network_watch = NULL;
    edge_ws_reports_stop(app);
    ev_io_stop(app->loop, &app->traffic_query);
    ev_timer_stop(app->loop, &app->traffic_timeout);
    edge_traffic_close(&app->traffic);
    ev_timer_stop(app->loop, &app->status_timer);
    edge_status_remove();
    edge_gateway_close(&app->gateway);
    edge_app_acquisition_close(app);
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_stop(&app->sessions[i]);
    close_platforms(app);
}
