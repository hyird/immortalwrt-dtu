#pragma once

#include "edge_app.h"
#include "edge_async_job.h"
#include "edge_device_runtime.h"
#include "edge_dtu.h"
#include "edge_platform.h"
#include "edge_report.h"
#include "edge_retry.h"
#include "edge_vpn.h"
#include "edge_ws_transport.h"
#include <sys/types.h>

typedef struct edge_session edge_session;

typedef struct {
    struct ev_io io;
    struct ev_timer timer;
    struct ev_child child;
    void (*on_writable)(edge_session *session);
    uint8_t id[16];
    uint8_t output[4096];
    size_t output_size;
    uint64_t output_sequence;
    uint64_t output_deadline_ms, input_deadline_ms;
    uint64_t input_ack_sequence;
    bool opening;
    bool open;
    bool output_sent;
} edge_ws_terminal_state;

typedef struct {
    edge_async_job job;
    uint8_t result_request_id[16];
    iot_edge_v1_ModemControlAction result_action;
    iot_edge_v1_ModemControlState result_state;
    char result_message[257];
    char result_apn[101];
    bool result_pending;
} edge_ws_modem_state;

typedef struct {
    uint8_t id[16];
    bool active;
    uint64_t sequence;
} edge_ws_serial_debug_state;

typedef struct {
    iot_edge_v1_DtuStatus status[EDGE_DTU_MAX_CHANNELS];
    size_t status_count;
    bool status_dirty[EDGE_DTU_MAX_CHANNELS];
    edge_report_snapshot snapshots[EDGE_DTU_MAX_CHANNELS];
} edge_ws_dtu_state;

typedef struct {
    struct ev_timer timer;
    struct edge_network_check *check;
    uint64_t nonce;
    uint8_t request_id[16];
} edge_ws_network_probe_state;

typedef enum {
    EDGE_CAPABILITY_IDLE,
    EDGE_CAPABILITY_PENDING,
    EDGE_CAPABILITY_BLOCKED,
} edge_capability_state;

typedef struct {
    uint8_t node_id[16];
    uint64_t epoch;
    bool enrolled;
    bool raw_telemetry, external_io, node_io;
} edge_ws_identity;

typedef struct {
    ev_timer timer;
    edge_command_clock clock;
    uint64_t last_report_ms, last_inbound_ms, hello_sent_monotonic_ms;
    uint16_t interval_sec;
    bool initial_pending;
    bool awaiting_traffic;
} edge_ws_heartbeat;

typedef struct {
    edge_report_snapshot capability_snapshot, device_snapshot;
    iot_edge_v1_VpnCapabilities vpn_capability;
    edge_capability_state state;
    bool vpn_capability_ready, config_retry_done, force;
} edge_ws_reporting;

typedef struct {
    ev_timer timer, progress;
    ev_io notify, worker;
    uint8_t traffic_reports_left;
    bool delivery_pending;
} edge_ws_firmware;

struct edge_session {
    edge_app *app;
    edge_platform platform;
    edge_ws_transport transport;
    ev_timer reconnect_timer, liveness_timer;
    ev_timer outbox_retry, outbox_maintenance;
    uint32_t outbox_backoff_ms;
    edge_retry retry;
    char transport_url[EDGE_URL_MAX + 32U];
    uint64_t sequence;
    bool websocket_open;

    edge_ws_identity identity;
    edge_ws_heartbeat heartbeat;
    edge_ws_reporting reporting;
    edge_ws_firmware firmware;
    edge_vpn_session vpn;
    edge_ws_terminal_state terminal;
    edge_ws_modem_state modem;
    edge_ws_serial_debug_state serial_debug;
    edge_ws_dtu_state dtu;
    edge_ws_network_probe_state network_probe;
};

bool edge_ws_init(edge_session *session, edge_app *app, size_t index);
void edge_ws_start(edge_session *session);
void edge_ws_stop(edge_session *session);
void edge_ws_wake(edge_session *session, uint64_t now_ms);
