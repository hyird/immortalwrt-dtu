#pragma once

#include "edge_ws_internal.h"
#include "edge_acquisition.h"
#include "edge_task.h"

typedef struct edge_gateway edge_gateway;
typedef struct edge_ws_vpn_worker edge_ws_vpn_worker;
typedef struct edge_ws_network_job edge_ws_network_job;

typedef struct {
    ev_timer timer;
    edge_task collection;
    uint64_t deadline_ms;
    unsigned retry_sec;
    bool inventory_changed, inventory_retried;
} edge_capability_queue;

/* Cross-platform services borrow these objects from the application loop.
 * A configuration swap can replace acquisition, never cache it in a session. */
struct ev_loop *edge_app_loop(const edge_app *app);
const edge_app_config *edge_app_settings(const edge_app *app);
edge_acquisition *edge_app_acquisition(const edge_app *app);
void edge_app_sync_acquisition_io(edge_app *app);
edge_gateway *edge_app_gateway(edge_app *app);
void edge_app_status_changed(edge_app *app);
edge_session *edge_app_sessions(edge_app *app);
edge_session *edge_app_session(edge_app *app, const uint8_t platform_id[16]);
edge_capability_queue *edge_app_capabilities(edge_app *app);
edge_ws_network_job *edge_app_network_job(const edge_app *app);
void edge_app_set_network_job(edge_app *app, edge_ws_network_job *job);
edge_ws_vpn_worker *edge_app_vpn_worker(const edge_app *app);
void edge_app_set_vpn_worker(edge_app *app, edge_ws_vpn_worker *worker);
void edge_app_refresh_gateway(edge_app *app);
void edge_app_register_traffic(edge_session *session);
bool edge_app_request_traffic(edge_session *session);
void edge_app_sample_traffic(edge_session *session, iot_edge_v1_TcpTraffic *report);
void edge_app_ack_traffic(edge_session *session, uint64_t sample_id);
