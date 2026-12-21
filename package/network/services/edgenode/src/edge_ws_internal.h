#pragma once

#include "edge_modbus_gateway.h"
#include "edge_protocol.h"
#include "edge_ws.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <pb_encode.h>

#include "edge_capability.h"
#include "edge_firmware.h"
#include "edge_modem.h"
#include "edge_mutation.h"
#include "edge_network.h"
#include "edge_paths.h"
#include "edge_process.h"
#include "edge_sha256.h"
#include "edge_status.h"
#include "edge_terminal.h"
#include "edge_url.h"
#include "edge_util.h"
#include "edge_version.h"
#include "edge_vpn.h"
#include "log.h"

#define EDGE_OUTBOX_WINDOW 16U
#define EDGE_CONNECT_TIMEOUT_SEC 30U
#define EDGE_APPLICATION_HANDSHAKE_TIMEOUT_MS 30000U
#define EDGE_OUTBOX_ACK_TIMEOUT_MS 60000U
#define EDGE_LIVENESS_CHECK_INTERVAL_SEC 1.0
#define EDGE_TERMINAL_ACK_TIMEOUT_MS 15000U

/* Session lifecycle and wire I/O */
edge_ws_session *edge_ws_session_for_platform(edge_ws_app *app,
                                              const uint8_t platform_id[16]);
void edge_ws_log_uuid_task(const edge_ws_session *session, const char *type,
                           const uint8_t id[16], const char *state,
                           const char *summary);
bool edge_ws_init_envelope(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope);
bool edge_ws_send_envelope(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope);
void edge_ws_receive(void *user, void *data, size_t size, bool binary);

/* Enrollment, heartbeat and clock mapping */
void edge_ws_heartbeat_init(edge_ws_session *session);
bool edge_ws_send_hello(edge_ws_session *session);
void edge_ws_handle_hello_ack(edge_ws_session *session, const iot_edge_v1_HelloAck *ack);
void edge_ws_handle_heartbeat_ack(edge_ws_session *session, const iot_edge_v1_HeartbeatAck *ack);
void edge_ws_invalidate_command_clock(edge_ws_session *session);
void edge_ws_start_status_reports(edge_ws_session *session, unsigned interval, bool immediate);
bool edge_ws_send_status_report(edge_ws_session *session);
void edge_ws_report_transport_writable(void *context);

/* Report snapshots and scheduling */
void edge_ws_reports_init(edge_ws_app *app);
void edge_ws_initial_reports(edge_ws_session *session);
void edge_ws_clear_report_snapshots(edge_ws_session *session);
void edge_ws_network_inventory_changed(void *context);
void edge_ws_capability_transport_writable(edge_ws_session *session);
void edge_ws_send_dtu_status(edge_ws_session *session);
void edge_ws_queue_capability_report(edge_ws_session *session, bool force);
bool edge_ws_send_device_status(edge_ws_session *session, bool force);
void edge_ws_acquisition_dtu(void *context, const uint8_t platform_id[16],
                             const iot_edge_v1_DtuStatus *status);
void edge_ws_acquisition_io_capability(void *context,
                                       const edge_external_io_snapshot *snapshot);

/* Acquisition bridge and per-platform outbox */
void edge_ws_acquisition_init(edge_ws_app *app);
edge_acquisition *edge_ws_create_acquisition(edge_ws_app *app);
void edge_ws_sync_acquisition_io(edge_ws_app *app);
void edge_ws_close_serial_debug(edge_ws_session *session, const char *reason);
void edge_ws_send_outbox_window(edge_ws_session *session);
void edge_ws_handle_device_command(edge_ws_session *session, const iot_edge_v1_CommandRequest *request);
void edge_ws_handle_serial_debug(edge_ws_session *session, const iot_edge_v1_SerialDebugRequest *request);

/* Firmware transfer and status delivery */
void edge_ws_firmware_init(edge_ws_session *session);
void edge_ws_firmware_resume(edge_ws_session *session);
void edge_ws_firmware_traffic_ack(edge_ws_session *session);
void edge_ws_handle_firmware_update(edge_ws_session *session,
                                    const iot_edge_v1_FirmwareUpdateRequest *request);
void edge_ws_handle_firmware_chunk(edge_ws_session *session, const iot_edge_v1_FirmwareChunk *chunk);

/* Config & acquisition staging/swap (edge_ws_config.c) */
size_t edge_ws_build_acquisition_sources(
    edge_ws_app *app, const edge_ws_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]);
void edge_ws_handle_config(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope);

/* Modbus gateway integration (edge_ws_gateway.c) */
void edge_ws_export_gateway(edge_ws_app *app);
void edge_ws_acquisition_sample(void *context, const uint8_t platform[16],
                                const edge_acquisition_sample *sample);
edge_modbus_gateway *edge_ws_prepare_gateway(
    const edge_acquisition_source *sources, size_t count, uint16_t port);
uint8_t edge_ws_gateway_write(void *context,
                              const edge_modbus_gateway_write *write,
                              uint8_t command_id[16], uint64_t deadline_ms);
bool edge_ws_consume_gateway_result(edge_ws_app *app,
                                    const uint8_t platform_id[16],
                                    const iot_edge_v1_CommandResult *result);
void edge_ws_gateway_commands_stopped(edge_ws_app *app);
void edge_ws_gateway_network_changed(void *context, bool available);
void edge_ws_handle_gateway_request(edge_ws_session *session,
                                    const iot_edge_v1_Envelope *input);

/* Modem worker integration (edge_ws_modem.c) */
void edge_ws_handle_modem_control(edge_ws_session *session,
                                  const iot_edge_v1_ModemControlRequest *request);
void edge_ws_send_pending_modem_result(edge_ws_session *session);
void edge_ws_modem_init(edge_ws_session *session);
void edge_ws_modem_stop(edge_ws_session *session);

/* VPN worker integration (edge_ws_vpn.c) */
void edge_ws_vpn_start(edge_ws_app *app);
void edge_ws_vpn_stop(edge_ws_app *app);
void edge_ws_vpn_disconnect(edge_ws_session *session);
bool edge_ws_vpn_submit(edge_ws_session *session,
                        const iot_edge_v1_VpnConfigRequest *request);
void edge_ws_vpn_completed(edge_ws_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           bool applied, const char *error);
void edge_ws_vpn_capability_ready(edge_ws_session *session);

/* Network config worker, probe and rollback */
void edge_ws_network_probe_init(edge_ws_session *session);
void edge_ws_network_pong(edge_ws_session *session, uint64_t nonce);
void edge_ws_arm_network_probe(edge_ws_session *session);
bool edge_ws_report_network_rollback(edge_ws_app *app, const uint8_t *expected_id);
void edge_ws_handle_network_config(edge_ws_session *session,
                                   const iot_edge_v1_NetworkConfigRequest *request);
void edge_ws_network_stop(edge_ws_app *app);

/* Web terminal integration (edge_ws_terminal.c) */
void edge_ws_terminal_init(edge_ws_session *session);
void edge_ws_reset_terminal_flow(edge_ws_session *session);
void edge_ws_handle_terminal_open(edge_ws_session *session,
                                  const iot_edge_v1_TerminalOpen *request);
void edge_ws_handle_terminal_data(edge_ws_session *session,
                                  const iot_edge_v1_TerminalData *data);
void edge_ws_handle_terminal_data_ack(edge_ws_session *session,
                                      const iot_edge_v1_TerminalDataAck *ack);
void edge_ws_handle_terminal_resize(edge_ws_session *session,
                                    const iot_edge_v1_TerminalResize *resize);
void edge_ws_handle_terminal_close(edge_ws_session *session,
                                   const iot_edge_v1_TerminalClose *close_msg);
