#include "edge_app_internal.h"
#include "edge_ws_reports.h"
#include "edge_util.h"
#include <string.h>

edge_session *edge_app_session(edge_app *app,
                               const uint8_t platform_id[16]) {
    if (app == NULL || platform_id == NULL)
        return NULL;
    for (size_t index = 0U; index < app->config.platform_count; ++index)
        if (memcmp(app->sessions[index].platform.config->id, platform_id, 16U) == 0)
            return &app->sessions[index];
    return NULL;
}

struct ev_loop *edge_ws_loop(const edge_session *session) {
    return session->app->loop;
}

const edge_app_config *edge_ws_node_config(const edge_session *session) {
    return &session->app->config;
}

edge_ws_buffers *edge_ws_workspace(edge_session *session) {
    return &session->app->messages;
}

struct ev_loop *edge_app_loop(const edge_app *app) {
    return app->loop;
}

const edge_app_config *edge_app_settings(const edge_app *app) {
    return &app->config;
}

edge_acquisition *edge_app_acquisition(const edge_app *app) {
    return app->acquisition;
}

edge_gateway *edge_app_gateway(edge_app *app) {
    return &app->gateway;
}

/* A fixed coalescing window, not a debounce: sustained input cannot starve
 * publication, and an idle session does not rewrite its entire config. */
void edge_app_status_changed(edge_app *app) {
    if (!app->started || app->stopping) return;
    if (edge_task_active(&app->status_writer))
        app->status_dirty = true;
    else if (!ev_is_active(&app->status_timer))
        edge_timer_once(app->loop, &app->status_timer, 1.);
}

edge_session *edge_app_sessions(edge_app *app) {
    return app->sessions;
}

edge_capability_queue *edge_app_capabilities(edge_app *app) {
    return &app->capabilities;
}

edge_ws_network_job *edge_app_network_job(const edge_app *app) {
    return app->network_job;
}

void edge_app_set_network_job(edge_app *app, edge_ws_network_job *job) {
    app->network_job = job;
}

edge_ws_vpn_worker *edge_app_vpn_worker(const edge_app *app) {
    return app->vpn_worker;
}

void edge_app_set_vpn_worker(edge_app *app, edge_ws_vpn_worker *worker) {
    app->vpn_worker = worker;
}

void edge_app_refresh_gateway(edge_app *app) {
    edge_gateway_network_changed(app, app->gateway.network_available);
}

void edge_app_register_traffic(edge_session *session) {
    edge_traffic_register(&session->app->traffic, (size_t)(session - session->app->sessions),
                          edge_ws_transport_socket_fd(&session->transport));
}

static void finish_traffic_query(edge_app *app, bool success) {
    ev_io_stop(app->loop, &app->traffic_query);
    ev_timer_stop(app->loop, &app->traffic_timeout);
    if (!success)
        edge_traffic_query_abort(&app->traffic);
    for (size_t i = 0; i < app->config.platform_count; ++i)
        if (app->sessions[i].heartbeat.awaiting_traffic)
            edge_ws_traffic_ready(&app->sessions[i]);
}

static void query_ready(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    edge_app *app = io->data;
    const int result = events & EV_ERROR ? -1 : edge_traffic_query_read(&app->traffic);
    if (result)
        finish_traffic_query(app, result > 0);
}

static void query_expired(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    finish_traffic_query(timer->data, false);
}

/* One multipart conntrack dump covers all sessions. Start the clock probe
 * only after the dump, so a slow kernel cannot skew the measured RTT. */
bool edge_app_request_traffic(edge_session *session) {
    edge_app *app = session->app;
    if (!ev_is_active(&app->traffic_query)) {
        if (!edge_traffic_query_start(&app->traffic)) {
            edge_traffic_query_abort(&app->traffic);
            return false;
        }
        ev_io_init(&app->traffic_query, query_ready, app->traffic.query_fd, EV_READ);
        ev_timer_init(&app->traffic_timeout, query_expired, 0.1, 0.);
        app->traffic_query.data = app->traffic_timeout.data = app;
        ev_io_start(app->loop, &app->traffic_query);
        ev_timer_start(app->loop, &app->traffic_timeout);
    }
    session->heartbeat.awaiting_traffic = true;
    return true;
}

void edge_app_sample_traffic(edge_session *session, iot_edge_v1_TcpTraffic *report) {
    edge_traffic_sample(&session->app->traffic, (size_t)(session - session->app->sessions),
                        edge_monotonic_ms(), report);
}

void edge_app_ack_traffic(edge_session *session, uint64_t sample_id) {
    edge_traffic_ack(&session->app->traffic, (size_t)(session - session->app->sessions), sample_id);
}
