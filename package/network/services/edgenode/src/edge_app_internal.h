#pragma once

#include "edge_app.h"
#include "edge_acquisition.h"
#include "edge_gateway.h"
#include "edge_protocol.h"
#include "edge_traffic.h"
#include "edge_ws.h"

typedef struct edge_ws_vpn_worker edge_ws_vpn_worker;
typedef struct edge_ws_network_job edge_ws_network_job;
typedef struct edge_network_watch edge_network_watch;

struct edge_app {
    struct ev_loop *loop;
    const edge_app_config *config;
    edge_app_config config_storage;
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
    /* Dedicated heap-backed scratch buffers avoid large stack frames and
     * prevent re-entrant overwrites between inbound, outbound, and outbox paths. */
    iot_edge_v1_Envelope inbound_envelope;
    iot_edge_v1_Envelope envelope;
    iot_edge_v1_Envelope outbox_envelope;
    iot_edge_v1_CapabilityReport capability_scratch;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
};

edge_session *edge_app_session(edge_app *app,
                               const uint8_t platform_id[16]);

size_t edge_app_sources(
    edge_app *app, const edge_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]);

typedef enum {
    EDGE_APPLY_OK,
    EDGE_APPLY_CONFIG,
    EDGE_APPLY_RUNTIME,
    EDGE_APPLY_GATEWAY,
    EDGE_APPLY_IO_BUSY,
} edge_apply_result;

edge_apply_result edge_app_apply(edge_app *app, edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size);

void edge_app_acquisition_init(edge_app *app);
void edge_app_sync_acquisition_io(edge_app *app);
