#pragma once

#include <stdbool.h>
#include <sys/types.h>

#include <ev.h>
#include "edge_ws_transport.h"

#include "edge_config.h"
#include "edge_acquisition.h"
#include "edge_device_runtime.h"
#include "edge_protocol.h"
#include "edge_retry.h"
#include "edge_report.h"
#include "edge_traffic.h"
#include "edge_runtime_config.h"
#include "edge_spool.h"
#include "edge_vpn.h"
#include "edge_network.h"

typedef struct edge_ws_app edge_ws_app;
typedef struct edge_ws_session edge_ws_session;
typedef struct edge_ws_vpn_worker edge_ws_vpn_worker;
typedef struct edge_ws_network_job edge_ws_network_job;

typedef struct {
    struct ev_io io;
    struct ev_timer timer;
    struct ev_child child;
    void (*on_writable)(edge_ws_session *session);
    uint8_t id[16];
    uint8_t output[4096];
    size_t output_size;
    uint64_t output_sequence;
    uint64_t output_acked_sequence;
    uint64_t output_deadline_ms;
    uint64_t input_ack_sequence;
    bool open;
    bool output_pending;
    bool output_sent;
    bool input_ack_pending;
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
    iot_edge_v1_DtuStatus status[8];
    size_t status_count;
    bool status_dirty[8];
    edge_report_snapshot snapshots[8];
} edge_ws_dtu_state;

typedef struct {
    struct ev_timer timer;
    uint64_t nonce;
    uint8_t request_id[16];
} edge_ws_network_probe_state;

struct edge_ws_session {
    /* Core connection, identity, and transport state */
    edge_ws_app *app;
    const edge_platform_config *config;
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
    uint64_t active_revision;
    uint64_t sequence;
    uint64_t last_report_ms;
    uint64_t last_inbound_ms;
    uint64_t hello_sent_monotonic_ms;
    uint16_t report_interval_sec;
    bool client_active;
    bool websocket_open;
    bool enrolled;
    bool initial_report_pending;
    bool raw_telemetry;
    bool external_io;
    bool node_io;

    /* Per-platform spool and active runtime configuration */
    edge_spool spool;
    edge_runtime_config runtime_config;

    /* VPN, capability, and firmware state */
    edge_vpn_session vpn;
    iot_edge_v1_VpnCapabilities vpn_capability;
    bool vpn_capability_ready;
    edge_report_snapshot capability_snapshot;
    edge_report_snapshot device_snapshot;
    bool capability_config_retry_done;
    bool capability_pending, capability_force, capability_blocked;
    uint8_t firmware_request_id[16];
    uint64_t firmware_total_bytes;
    bool firmware_operation_active;
    bool firmware_traffic_flush_pending;
    bool firmware_traffic_flush_followup;

    /* Grouped per-session subsystems */
    edge_ws_terminal_state terminal;
    edge_ws_modem_state modem;
    edge_ws_serial_debug_state serial_debug;
    edge_ws_dtu_state dtu;
    edge_ws_network_probe_state network_probe;
};

typedef struct edge_modbus_gateway edge_modbus_gateway;
typedef struct edge_modbus_gateway_server edge_modbus_gateway_server;

typedef struct {
    bool active;
    bool external_io;
    uint8_t command_id[16], platform_id[16], device_id[16];
} edge_ws_gateway_command;

struct edge_ws_app {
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
    bool network_mutating;
    edge_modbus_gateway *gateway;
    edge_modbus_gateway_server *gateway_server;
    edge_network_watch *network_watch;
    bool gateway_network_available;
    char gateway_device[33], gateway_error[257];
    edge_ws_gateway_command gateway_commands[8];
    edge_ws_session sessions[EDGE_MAX_PLATFORMS];
    /* Dedicated heap-backed scratch buffers avoid large stack frames and
     * prevent re-entrant overwrites between inbound, outbound, and outbox paths. */
    iot_edge_v1_Envelope inbound_envelope;
    iot_edge_v1_Envelope envelope;
    iot_edge_v1_Envelope outbox_envelope;
    iot_edge_v1_CapabilityReport capability_scratch;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
    uint8_t config_wire[EDGENODE_MAX_WS_MESSAGE];
};

bool edge_ws_app_init(edge_ws_app *app, struct ev_loop *loop,
                      const edge_app_config *config);
void edge_ws_app_start(edge_ws_app *app);
void edge_ws_app_stop(edge_ws_app *app);

/*
 * Queues a complete Envelope only in the origin platform's tmpfs outbox. ack_id
 * is the TelemetryRecord record_id or RawPacket packet_id acknowledged upstream.
 */
bool edge_ws_app_enqueue(edge_ws_app *app, const uint8_t origin_platform_id[16],
                         const uint8_t ack_id[16],
                         const iot_edge_v1_Envelope *envelope);
