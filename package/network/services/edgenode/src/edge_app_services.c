#include "edge_app_internal.h"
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

void edge_app_sample_traffic(edge_session *session, iot_edge_v1_TcpTraffic *report) {
    edge_traffic_sample(&session->app->traffic, (size_t)(session - session->app->sessions),
                        edge_monotonic_ms(), report);
}

void edge_app_ack_traffic(edge_session *session, uint64_t sample_id) {
    edge_traffic_ack(&session->app->traffic, (size_t)(session - session->app->sessions), sample_id);
}
