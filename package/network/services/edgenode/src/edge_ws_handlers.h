#pragma once

#include "edge_ws.h"
#include "edge_acquisition.h"

/* Acquisition bridge and per-platform outbox */
extern const edge_acquisition_callbacks edge_ws_acquisition_callbacks;
void edge_ws_close_serial_debug(edge_session *session, const char *reason);
void edge_ws_outbox_start(edge_session *session);
void edge_ws_outbox_stop(edge_session *session);
void edge_ws_send_outbox_window(edge_session *session);
void edge_ws_handle_device_command(edge_session *session, const iot_edge_v1_CommandRequest *request);
void edge_ws_handle_serial_debug(edge_session *session, const iot_edge_v1_SerialDebugRequest *request);

/* Firmware transfer and status delivery */
void edge_ws_firmware_init(edge_session *session);
void edge_ws_firmware_resume(edge_session *session);
void edge_ws_firmware_stop(edge_session *session);
void edge_ws_firmware_writable(edge_session *session);
void edge_ws_firmware_traffic_ack(edge_session *session);
void edge_ws_handle_firmware_update(edge_session *session,
                                    const iot_edge_v1_FirmwareUpdateRequest *request);
void edge_ws_handle_firmware_chunk(edge_session *session, const iot_edge_v1_FirmwareChunk *chunk);

void edge_ws_handle_config(edge_session *session,
                           iot_edge_v1_Envelope *envelope);

void edge_ws_handle_gateway_request(edge_session *session,
                                    const iot_edge_v1_Envelope *input);

/* Modem worker integration (edge_ws_modem.c) */
void edge_ws_handle_modem_control(edge_session *session,
                                  const iot_edge_v1_ModemControlRequest *request);
void edge_ws_send_pending_modem_result(edge_session *session);
void edge_ws_modem_init(edge_session *session);
void edge_ws_modem_stop(edge_session *session);

void edge_ws_handle_log_request(edge_session *session, const iot_edge_v1_Envelope *input);
void edge_ws_handle_log_level_request(edge_session *session, const iot_edge_v1_Envelope *input);
void edge_ws_handle_outbox_ack(edge_session *session, const iot_edge_v1_Envelope *input);
bool edge_ws_enqueue(edge_session *session, const uint8_t ack_id[16],
                     const iot_edge_v1_Envelope *envelope);
