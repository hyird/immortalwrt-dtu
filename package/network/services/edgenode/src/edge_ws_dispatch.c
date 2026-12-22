#include "edge_ws_internal.h"
#include "edge_app_services.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "edge_util.h"
#include "log.h"
#include <string.h>
#include "edge_syslog.h"

static bool valid_origin(const edge_session *session, const iot_edge_v1_Envelope *envelope) {
    return edge_protocol_same_id(&envelope->platform_id, session->platform.config->id) &&
           (!session->identity.enrolled || (edge_protocol_same_id(&envelope->node_id, session->identity.node_id) &&
                                   envelope->session_epoch == session->identity.epoch));
}

/* Origin has already been checked. Pending connections still exchange
 * heartbeats and legacy read-only gateway requests, never delivery ACKs. */
bool edge_ws_admit(const edge_session *session, const iot_edge_v1_Envelope *envelope) {
    switch (envelope->which_payload) {
    case iot_edge_v1_Envelope_hello_ack_tag:
    case iot_edge_v1_Envelope_enrollment_pending_tag:
    case iot_edge_v1_Envelope_enrollment_rejected_tag:
    case iot_edge_v1_Envelope_heartbeat_ack_tag:
    case iot_edge_v1_Envelope_ping_tag:
    case iot_edge_v1_Envelope_pong_tag:
        return true;
    case iot_edge_v1_Envelope_modbus_gateway_request_tag:
        return session->identity.enrolled || (!envelope->payload.modbus_gateway_request.has_settings &&
                                     !envelope->payload.modbus_gateway_request.has_order);
    case iot_edge_v1_Envelope_modem_control_request_tag:
        return session->identity.enrolled && session->platform.config->bootstrap;
    case iot_edge_v1_Envelope_terminal_data_tag:
    case iot_edge_v1_Envelope_terminal_data_ack_tag:
    case iot_edge_v1_Envelope_terminal_resize_tag:
        return session->identity.enrolled && session->terminal.open;
    case iot_edge_v1_Envelope_terminal_close_tag:
        return session->identity.enrolled &&
               (session->terminal.open ||
                (session->terminal.opening &&
                 edge_protocol_same_id(&envelope->payload.terminal_close.terminal_id,
                                       session->terminal.id)));
    default:
        return session->identity.enrolled;
    }
}

static void send_pong(edge_session *session, const iot_edge_v1_Envelope *input) {
    iot_edge_v1_Envelope *output = edge_ws_begin_reply(session, iot_edge_v1_Envelope_pong_tag, input);
    if (!output)
        return;
    output->payload.pong.nonce = input->payload.ping.nonce;
    edge_ws_send_envelope(session, output);
}

static void dispatch_platform_message(edge_session *session,
                                      iot_edge_v1_Envelope *envelope) {
    // Telemetry is node -> platform only; the receive wrapper owns allocations.
    if (envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag) {
        edge_ws_transport_close(&session->transport, 1002, "unexpected telemetry");
        return;
    }
    session->heartbeat.last_inbound_ms = edge_monotonic_ms();
    edge_app_status_changed(session->app);
    if (!edge_ws_admit(session, envelope))
        return;

    switch (envelope->which_payload) {
    case iot_edge_v1_Envelope_hello_ack_tag:
        edge_ws_handle_hello_ack(session, &envelope->payload.hello_ack);
        break;
    case iot_edge_v1_Envelope_heartbeat_ack_tag:
        edge_ws_handle_heartbeat_ack(session, &envelope->payload.heartbeat_ack);
        break;
    case iot_edge_v1_Envelope_config_begin_tag:
    case iot_edge_v1_Envelope_config_item_tag:
    case iot_edge_v1_Envelope_config_commit_tag:
        edge_ws_handle_config(session, envelope);
        break;
    case iot_edge_v1_Envelope_telemetry_ack_tag:
    case iot_edge_v1_Envelope_raw_packet_ack_tag:
    case iot_edge_v1_Envelope_command_result_ack_tag:
        edge_ws_handle_outbox_ack(session, envelope);
        break;
    case iot_edge_v1_Envelope_command_request_tag:
        edge_ws_handle_device_command(session, &envelope->payload.command_request);
        break;
    case iot_edge_v1_Envelope_ping_tag:
        send_pong(session, envelope);
        break;
    case iot_edge_v1_Envelope_pong_tag:
        edge_ws_network_pong(session, envelope->payload.pong.nonce);
        break;
    case iot_edge_v1_Envelope_network_config_request_tag:
        edge_ws_handle_network_config(session, &envelope->payload.network_config_request);
        break;
    case iot_edge_v1_Envelope_vpn_config_request_tag:
        edge_ws_handle_vpn_config(session, &envelope->payload.vpn_config_request);
        break;
    case iot_edge_v1_Envelope_firmware_update_request_tag:
        edge_ws_handle_firmware_update(session, &envelope->payload.firmware_update_request);
        break;
    case iot_edge_v1_Envelope_firmware_chunk_tag:
        edge_ws_handle_firmware_chunk(session, &envelope->payload.firmware_chunk);
        break;
    case iot_edge_v1_Envelope_modem_control_request_tag:
        edge_ws_handle_modem_control(session, &envelope->payload.modem_control_request);
        break;
    case iot_edge_v1_Envelope_log_request_tag:
        edge_ws_handle_log_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_modbus_gateway_request_tag:
        edge_ws_handle_gateway_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_log_level_request_tag:
        edge_ws_handle_log_level_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_serial_debug_request_tag:
        edge_ws_handle_serial_debug(session, &envelope->payload.serial_debug_request);
        break;
    case iot_edge_v1_Envelope_terminal_open_tag:
        edge_ws_handle_terminal_open(session, &envelope->payload.terminal_open);
        break;
    case iot_edge_v1_Envelope_terminal_data_tag:
        edge_ws_handle_terminal_data(session, &envelope->payload.terminal_data);
        break;
    case iot_edge_v1_Envelope_terminal_data_ack_tag:
        edge_ws_handle_terminal_data_ack(session, &envelope->payload.terminal_data_ack);
        break;
    case iot_edge_v1_Envelope_terminal_resize_tag:
        edge_ws_handle_terminal_resize(session, &envelope->payload.terminal_resize);
        break;
    case iot_edge_v1_Envelope_terminal_close_tag:
        edge_ws_handle_terminal_close(session, &envelope->payload.terminal_close);
        break;
    case iot_edge_v1_Envelope_enrollment_pending_tag:
        edge_syslog(LOG_INFO, "platform %s enrollment pending", session->platform.config->name);
        // 待审批是有效应用响应，不应每 30 秒重连。仅发送心跳等待原连接获批。
        edge_retry_application_ready(&session->retry, edge_monotonic_ms());
        edge_ws_start_status_reports(session, 300U, false);
        break;
    case iot_edge_v1_Envelope_enrollment_rejected_tag:
        edge_syslog(LOG_WARNING, "platform %s enrollment rejected", session->platform.config->name);
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 14U);
        edge_ws_transport_close(&session->transport, 1008,
                           "enrollment rejected");
        break;
    default:
        break;
    }
}

void edge_ws_receive(void *user, void *data, size_t size, bool binary) {
    edge_session *session = user;
    /* Decode into the dedicated heap-backed inbound envelope, never the
     * outbound scratch buffer and never a 13+ KiB stack frame. */
    iot_edge_v1_Envelope *incoming = &edge_ws_workspace(session)->inbound;
    const char *error = NULL;
    const bool decoded = binary && edge_protocol_decode(data, size, incoming, &error);
    if (!decoded || !valid_origin(session, incoming)) {
        edge_syslog(LOG_WARNING, "platform %s sent invalid nanopb envelope: %s",
               session->platform.config->name, error != NULL ? error : "wrong origin or frame type");
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_PROTOCOL_DECODE, 8U);
        edge_ws_transport_close(&session->transport, 1002, "invalid envelope");
    } else {
        dispatch_platform_message(session, incoming);
    }
    if (decoded)
        edge_protocol_release(incoming);
}
