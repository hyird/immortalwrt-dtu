#pragma once

#include "edge_app.h"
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
    uint64_t output_deadline_ms;
    uint64_t input_ack_sequence;
    bool open;
    bool output_sent;
} edge_ws_terminal_state;

typedef struct {
    struct ev_timer timer;
    struct ev_io io;
    struct ev_child child;
    pid_t worker_pid;
    int worker_fd;
    uint8_t result_request_id[16];
    iot_edge_v1_ModemControlAction result_action;
    iot_edge_v1_ModemControlState result_state;
    char result_message[257];
    char result_apn[101];
    bool result_pending;
    bool result_received;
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
    uint64_t nonce;
    uint8_t request_id[16];
} edge_ws_network_probe_state;

typedef enum {
    EDGE_CAPABILITY_IDLE,
    EDGE_CAPABILITY_PENDING,
    EDGE_CAPABILITY_BLOCKED,
} edge_capability_state;

struct edge_session {
    /* Core connection, identity, and transport state */
    edge_app *app;
    edge_platform platform;
    edge_ws_transport transport;
    struct ev_timer reconnect_timer;
    struct ev_timer liveness_timer;
    struct ev_timer status_report_timer;
    struct ev_timer firmware_timer;
    edge_retry retry;
    edge_command_clock command_clock;
    char transport_url[EDGE_URL_MAX + 32U];
    uint8_t node_id[16];
    uint64_t session_epoch;
    uint64_t sequence;
    uint64_t last_report_ms;
    uint64_t last_inbound_ms;
    uint64_t hello_sent_monotonic_ms;
    uint16_t report_interval_sec;
    bool websocket_open;
    bool enrolled;
    bool initial_report_pending;
    bool raw_telemetry;
    bool external_io;
    bool node_io;

    /* VPN, capability, and firmware state */
    edge_vpn_session vpn;
    iot_edge_v1_VpnCapabilities vpn_capability;
    bool vpn_capability_ready;
    edge_report_snapshot capability_snapshot;
    edge_report_snapshot device_snapshot;
    bool capability_config_retry_done;
    edge_capability_state capability_state;
    bool capability_force;
    uint8_t firmware_request_id[16];
    uint64_t firmware_total_bytes;
    bool firmware_operation_active;
    uint8_t firmware_traffic_reports_left;

    /* Grouped per-session subsystems */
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
