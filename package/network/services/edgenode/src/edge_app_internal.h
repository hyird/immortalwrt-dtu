#pragma once

#include "edge_app_acquisition.h"
#include "edge_acquisition.h"
#include "edge_gateway.h"
#include "edge_protocol.h"
#include "edge_traffic.h"
#include "edge_ws_internal.h"

typedef struct edge_ws_vpn_worker edge_ws_vpn_worker;
typedef struct edge_ws_network_job edge_ws_network_job;
typedef struct edge_network_watch edge_network_watch;

struct edge_app {
    struct ev_loop *loop;
    edge_app_config config;
    struct ev_timer acquisition_timer;
    struct ev_timer status_timer;
    struct ev_timer capability_timer;
    uint64_t capability_deadline_ms;
    unsigned capability_retry_sec;
    struct ev_io acquisition_io;
    struct ev_io traffic_io;
    edge_traffic traffic;
    edge_acquisition *acquisition;
    edge_ws_vpn_worker *vpn_worker;
    edge_ws_network_job *network_job;
    edge_gateway gateway;
    edge_network_watch *network_watch;
    edge_session sessions[EDGE_MAX_PLATFORMS];
    edge_ws_buffers messages;
    iot_edge_v1_CapabilityReport capability_scratch;
};

edge_session *edge_app_session(edge_app *app,
                               const uint8_t platform_id[16]);

size_t edge_app_sources(
    edge_app *app, const edge_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]);

void edge_app_acquisition_init(edge_app *app);
void edge_app_sync_acquisition_io(edge_app *app);
