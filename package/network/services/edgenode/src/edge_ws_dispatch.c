#include "edge_ws_internal.h"

static bool valid_origin(const edge_ws_session *session, const iot_edge_v1_Envelope *envelope) {
    return edge_protocol_same_id(&envelope->platform_id, session->config->id) &&
           (!session->enrolled || (edge_protocol_same_id(&envelope->node_id, session->node_id) &&
                                   envelope->session_epoch == session->session_epoch));
}

static void handle_log_request(edge_ws_session *session,
                               const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_LogRequest *request = &input->payload.log_request;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    if (input->message_id.size == 16U)
        edge_protocol_set_bytes(&output->causation_id,
                                sizeof(output->causation_id.bytes),
                                input->message_id.bytes, 16U);
    output->which_payload = iot_edge_v1_Envelope_log_result_tag;
    edge_log_query(request, &output->payload.log_result);
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "ws", "log result send failed", "");
}

static void handle_log_level_request(edge_ws_session *session,
                                     const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_LogLevelRequest *request = &input->payload.log_level_request;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    edge_log_write("info", "log", "log level request received", request->level);
    if (input->message_id.size == 16U)
        edge_protocol_set_bytes(&output->causation_id,
                                sizeof(output->causation_id.bytes),
                                input->message_id.bytes, 16U);
    output->which_payload = iot_edge_v1_Envelope_log_level_result_tag;
    iot_edge_v1_LogLevelResult *result = &output->payload.log_level_result;
    if (request->request_id.size == 16U)
        edge_protocol_set_bytes(&result->request_id,
                                sizeof(result->request_id.bytes),
                                request->request_id.bytes, 16U);
    result->success = edge_log_set_level(request->level);
    edge_copy_text(result->level, sizeof(result->level), edge_log_level());
    edge_copy_text(result->message, sizeof(result->message),
              result->success ? "ok" : "invalid log level");
    if (result->success)
        edge_log_write("info", "log", "log level changed", result->level);
    else
        edge_log_write("warn", "log", "invalid log level", request->level);
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "ws", "log level result send failed", "");
}

static void send_pong(edge_ws_session *session, const iot_edge_v1_Envelope *input) {
    const uint64_t nonce = input->payload.ping.nonce;
    uint8_t message_id[16];
    memcpy(message_id, input->message_id.bytes, sizeof(message_id));
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_pong_tag;
    output->payload.pong.nonce = nonce;
    edge_protocol_set_bytes(&output->causation_id, sizeof(output->causation_id.bytes),
                            message_id, sizeof(message_id));
    edge_ws_send_envelope(session, output);
}

static void send_vpn_result(edge_ws_session *session,
                            const uint8_t request_id[16], uint64_t config_version,
                            bool applied, const char *error_message) {
    if (!applied)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_VPN,
                             error_message != NULL && strstr(error_message, "stale") != NULL
                                 ? 1U : 2U);
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_vpn_config_result_tag;
    iot_edge_v1_VpnConfigResult *result = &output->payload.vpn_config_result;
    edge_protocol_set_bytes(&result->request_id, sizeof(result->request_id.bytes),
                            request_id, 16U);
    result->config_version = config_version;
    result->applied = applied;
    if (!applied) {
        edge_copy_text(result->error_code, sizeof(result->error_code),
                  error_message != NULL && strstr(error_message, "stale") != NULL
                      ? "stale_config"
                      : "apply_failed");
        edge_copy_text(result->error_message, sizeof(result->error_message),
                  error_message != NULL ? error_message : "VPN configuration failed");
    }
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "vpn", "VPN configuration result send failed", "");
}

void edge_ws_vpn_completed(edge_ws_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           bool applied, const char *error) {
    uint8_t request_id[16] = {0};
    if (request->request_id.size == sizeof(request_id))
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    send_vpn_result(session, request_id, request->config_version, applied,
                    applied ? "" : error);
    char detail[320];
    snprintf(detail, sizeof(detail), "version=%" PRIu64 " applied=%u message=%s",
             request->config_version, applied ? 1U : 0U, applied ? "" : error);
    edge_log_write(applied ? "info" : "warn", "vpn", "VPN configuration", detail);
}

static void handle_vpn_config(edge_ws_session *session,
                              const iot_edge_v1_VpnConfigRequest *request) {
    if (request->request_id.size != 16U || !request->config_version)
        edge_ws_vpn_completed(session, request, false,
                               "invalid VPN request identity or version");
    else if (!edge_ws_vpn_submit(session, request))
        edge_ws_vpn_completed(session, request, false, "VPN operation queue is busy");
}

static void dispatch_platform_message(edge_ws_session *session,
                                      iot_edge_v1_Envelope *envelope) {
    // Telemetry is node -> platform only; the receive wrapper owns allocations.
    if (envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag) {
        edge_ws_transport_close(&session->transport, 1002, "unexpected telemetry");
        return;
    }
    session->last_inbound_ms = edge_monotonic_ms();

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
        if (session->enrolled)
            edge_ws_handle_config(session, envelope);
        break;
    case iot_edge_v1_Envelope_telemetry_ack_tag:
        for (pb_size_t index = 0; index < envelope->payload.telemetry_ack.accepted_record_ids_count;
             ++index) {
            const iot_edge_v1_TelemetryAck_accepted_record_ids_t *id =
                &envelope->payload.telemetry_ack.accepted_record_ids[index];
            if (id->size == 16U)
                edge_spool_outbox_ack(&session->spool, id->bytes);
        }
        edge_ws_send_outbox_window(session);
        break;
    case iot_edge_v1_Envelope_raw_packet_ack_tag:
        if (envelope->payload.raw_packet_ack.packet_id.size == 16U) {
            edge_spool_outbox_ack(
                &session->spool, envelope->payload.raw_packet_ack.packet_id.bytes);
            edge_ws_send_outbox_window(session);
        }
        break;
    case iot_edge_v1_Envelope_command_result_ack_tag:
        if (envelope->payload.command_result_ack.command_id.size == 16U) {
            edge_spool_outbox_ack(
                &session->spool, envelope->payload.command_result_ack.command_id.bytes);
            edge_ws_send_outbox_window(session);
        }
        break;
    case iot_edge_v1_Envelope_command_request_tag:
        if (session->enrolled)
            edge_ws_handle_device_command(session, &envelope->payload.command_request);
        break;
    case iot_edge_v1_Envelope_ping_tag:
        send_pong(session, envelope);
        break;
    case iot_edge_v1_Envelope_pong_tag:
        edge_ws_network_pong(session, envelope->payload.pong.nonce);
        break;
    case iot_edge_v1_Envelope_network_config_request_tag:
        if (session->enrolled)
            edge_ws_handle_network_config(session, &envelope->payload.network_config_request);
        break;
    case iot_edge_v1_Envelope_vpn_config_request_tag:
        if (session->enrolled)
            handle_vpn_config(session, &envelope->payload.vpn_config_request);
        break;
    case iot_edge_v1_Envelope_firmware_update_request_tag:
        if (session->enrolled)
            edge_ws_handle_firmware_update(session, &envelope->payload.firmware_update_request);
        break;
    case iot_edge_v1_Envelope_firmware_chunk_tag:
        if (session->enrolled)
            edge_ws_handle_firmware_chunk(session, &envelope->payload.firmware_chunk);
        break;
    case iot_edge_v1_Envelope_modem_control_request_tag:
        if (session->enrolled && session->config->bootstrap)
            edge_ws_handle_modem_control(session, &envelope->payload.modem_control_request);
        break;
    case iot_edge_v1_Envelope_log_request_tag:
        if (session->enrolled)
            handle_log_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_modbus_gateway_request_tag:
        edge_ws_handle_gateway_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_log_level_request_tag:
        if (session->enrolled)
            handle_log_level_request(session, envelope);
        break;
    case iot_edge_v1_Envelope_serial_debug_request_tag:
        if (session->enrolled)
            edge_ws_handle_serial_debug(session, &envelope->payload.serial_debug_request);
        break;
    case iot_edge_v1_Envelope_terminal_open_tag:
        if (session->enrolled && edge_capability_has_terminal())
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
        syslog(LOG_INFO, "platform %s enrollment pending", session->config->name);
        // 待审批是有效应用响应，不应每 30 秒重连。仅发送心跳等待原连接获批。
        edge_retry_application_ready(&session->retry, edge_monotonic_ms());
        edge_ws_start_status_reports(session, 300U, false);
        break;
    case iot_edge_v1_Envelope_enrollment_rejected_tag:
        syslog(LOG_WARNING, "platform %s enrollment rejected", session->config->name);
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 14U);
        edge_ws_transport_close(&session->transport, 1008,
                           "enrollment rejected");
        break;
    default:
        break;
    }
}

void edge_ws_receive(void *user, void *data, size_t size, bool binary) {
    edge_ws_session *session = user;
    /* Decode into the dedicated heap-backed inbound envelope, never the
     * outbound scratch buffer and never a 13+ KiB stack frame. */
    iot_edge_v1_Envelope *incoming = &session->app->inbound_envelope;
    *incoming = (iot_edge_v1_Envelope)iot_edge_v1_Envelope_init_zero;
    const char *error = NULL;
    if (!binary || !edge_protocol_decode(data, size, incoming, &error) ||
        !valid_origin(session, incoming)) {
        syslog(LOG_WARNING, "platform %s sent invalid nanopb envelope: %s",
               session->config->name, error != NULL ? error : "wrong origin or frame type");
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_PROTOCOL_DECODE, 8U);
        edge_ws_transport_close(&session->transport, 1002, "invalid envelope");
    } else {
        dispatch_platform_message(session, incoming);
    }
    edge_protocol_release(incoming);
}
