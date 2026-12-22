#pragma once

#include "edge_app_acquisition.h"
#include "edge_acquisition.h"
#include "edge_gateway.h"
#include "edge_protocol.h"
#include "edge_traffic.h"
#include "edge_app_services.h"

typedef struct edge_network_watch edge_network_watch;

typedef struct {
    edge_session *session;
    uint64_t revision, epoch, connection_generation;
    uint8_t digest[32];
} edge_config_commit;

struct edge_app {
    struct ev_loop *loop;
    edge_app_config config;
    struct ev_timer acquisition_timer;
    struct ev_timer status_timer;
    edge_task status_writer;
    bool status_dirty;
    ev_timer restore_timer;
    size_t restore_index;
    edge_capability_queue capabilities;
    struct ev_io acquisition_io;
    ev_child acquisition_child;
    edge_config_commit commits[EDGE_MAX_PLATFORMS];
    size_t commit_count;
    struct acquisition_plan *plan;
    edge_task publication;
    bool stopping, started;
    struct ev_io traffic_io;
    ev_io traffic_query;
    ev_timer traffic_timeout;
    edge_traffic traffic;
    edge_acquisition *acquisition;
    edge_ws_vpn_worker *vpn_worker;
    edge_ws_network_job *network_job;
    edge_gateway gateway;
    edge_network_watch *network_watch;
    edge_session sessions[EDGE_MAX_PLATFORMS];
    edge_ws_buffers messages;
};

size_t edge_app_sources(
    edge_app *app, const edge_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]);

void edge_app_acquisition_init(edge_app *app);
void edge_app_acquisition_start(edge_app *app);
void edge_app_ready(edge_app *app);
void edge_app_acquisition_close(edge_app *app);
