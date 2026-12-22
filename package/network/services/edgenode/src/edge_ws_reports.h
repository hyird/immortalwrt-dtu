#pragma once

#include "edge_ws.h"
#include "edge_external_io.h"

/* Enrollment, heartbeat and clock mapping */
void edge_ws_heartbeat_init(edge_session *session);
void edge_ws_heartbeat_disconnect(edge_session *session);
void edge_ws_prepare_hello(edge_session *session, void (*start_transport)(edge_session *));
bool edge_ws_send_hello(edge_session *session);
void edge_ws_handle_hello_ack(edge_session *session, const iot_edge_v1_HelloAck *ack);
void edge_ws_handle_heartbeat_ack(edge_session *session, const iot_edge_v1_HeartbeatAck *ack);
void edge_ws_invalidate_command_clock(edge_session *session);
void edge_ws_start_status_reports(edge_session *session, unsigned interval, bool immediate);
bool edge_ws_send_status_report(edge_session *session);
void edge_ws_traffic_ready(edge_session *session);
void edge_ws_report_transport_writable(void *context);

/* Report snapshots and scheduling */
void edge_ws_reports_init(edge_app *app);
void edge_ws_reports_stop(edge_app *app);
void edge_ws_initial_reports(edge_session *session);
void edge_ws_clear_report_snapshots(edge_session *session);
void edge_ws_network_inventory_changed(void *context);
void edge_ws_capability_transport_writable(edge_session *session);
void edge_ws_send_dtu_status(edge_session *session);
void edge_ws_queue_capability_report(edge_session *session, bool force);
bool edge_ws_send_device_status(edge_session *session, bool force);
void edge_ws_acquisition_dtu(void *context, const uint8_t platform_id[16],
                             const iot_edge_v1_DtuStatus *status);
void edge_ws_acquisition_io_capability(void *context,
                                       const edge_external_io_snapshot *snapshot);

void edge_ws_config_applied(edge_session *session);
