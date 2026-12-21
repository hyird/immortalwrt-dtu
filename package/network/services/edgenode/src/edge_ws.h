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
typedef struct edge_ws_vpn_worker edge_ws_vpn_worker;

typedef struct {
    edge_vpn_session vpn;
    iot_edge_v1_VpnCapabilities vpn_capability;
    bool vpn_capability_ready;
    edge_ws_transport transport;
    struct ev_timer reconnect_timer;
    struct ev_timer liveness_timer;
    struct ev_timer status_report_timer;
    struct ev_timer firmware_timer;
    struct ev_timer modem_timer;
    struct ev_io modem_io;
    struct ev_child modem_child;
    struct ev_timer network_timer;
    struct ev_timer reload_timer;
    struct ev_timer terminal_timer;
    edge_ws_app *app;
    const edge_platform_config *config;
    char transport_url[EDGE_URL_MAX + 32U];
    uint8_t node_id[16];
    uint8_t terminal_id[16];
    uint8_t serial_debug_id[16];
    bool serial_debug_active;
    uint64_t serial_debug_sequence;
    uint8_t terminal_output[4096];
    uint64_t session_epoch;
    uint64_t active_revision;
    iot_edge_v1_DtuStatus dtu_status[8];
    size_t dtu_status_count;
    bool dtu_status_dirty[8];
    edge_report_snapshot capability_snapshot;
    edge_report_snapshot device_snapshot;
    edge_report_snapshot dtu_snapshots[8];
    bool capability_config_retry_done;
    bool capability_pending, capability_force, capability_blocked;
    uint64_t network_probe_nonce;
    uint8_t network_probe_request_id[16];
    uint8_t firmware_request_id[16];
    uint64_t firmware_total_bytes;
    pid_t modem_worker_pid;
    int modem_worker_fd;
    uint8_t modem_result_request_id[16];
    iot_edge_v1_ModemControlAction modem_result_action;
    iot_edge_v1_ModemControlState modem_result_state;
    char modem_result_message[257];
    char modem_result_apn[101];
    edge_spool spool;
    edge_runtime_config runtime_config;
    uint64_t sequence;
    uint64_t last_report_ms;
    uint64_t last_inbound_ms;
    uint64_t hello_sent_monotonic_ms;
    edge_command_clock command_clock;
    uint64_t terminal_output_sequence;
    uint64_t terminal_output_acked_sequence;
    uint64_t terminal_output_deadline_ms;
    uint64_t terminal_input_ack_sequence;
    size_t terminal_output_size;
    edge_retry retry;
    uint16_t report_interval_sec;
    bool client_active;
    bool websocket_open;
    bool enrolled;
    bool initial_report_pending;
    bool raw_telemetry;
    bool external_io;
    bool node_io;
    bool terminal_open;
    bool terminal_output_pending;
    bool terminal_output_sent;
    bool terminal_input_ack_pending;
    bool firmware_operation_active;
    bool firmware_traffic_flush_pending;
    bool firmware_traffic_flush_followup;
    bool modem_result_pending;
    bool modem_result_received;
} edge_ws_session;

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
    edge_modbus_gateway *gateway;
    edge_modbus_gateway_server *gateway_server;
    edge_network_watch *network_watch;
    bool gateway_network_available;
    char gateway_device[33], gateway_error[257];
    edge_ws_gateway_command gateway_commands[8];
    edge_ws_session sessions[EDGE_MAX_PLATFORMS];
    iot_edge_v1_Envelope envelope;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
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
