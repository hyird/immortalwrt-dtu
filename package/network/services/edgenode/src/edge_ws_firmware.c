#include "edge_ws_internal.h"

static const char *firmware_state_name(iot_edge_v1_FirmwareUpdateState state) {
    switch (state) {
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_ACCEPTED:
        return "accepted";
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING:
        return "receiving";
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_VERIFYING:
        return "verifying";
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FLASHING:
        return "flashing";
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

static bool send_firmware_result(edge_ws_session *session, const uint8_t request_id[16],
                                 iot_edge_v1_FirmwareUpdateState state,
                                 const char *message, uint64_t downloaded_bytes,
                                 uint64_t total_bytes, uint32_t progress_percent) {
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output)) {
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 2U);
        return false;
    }
    output->which_payload = iot_edge_v1_Envelope_firmware_update_result_tag;
    edge_protocol_set_bytes(&output->payload.firmware_update_result.request_id,
                            sizeof(output->payload.firmware_update_result.request_id.bytes),
                            request_id, 16U);
    output->payload.firmware_update_result.state = state;
    edge_copy_text(output->payload.firmware_update_result.message,
              sizeof(output->payload.firmware_update_result.message), message);
    output->payload.firmware_update_result.downloaded_bytes = downloaded_bytes;
    output->payload.firmware_update_result.total_bytes = total_bytes;
    output->payload.firmware_update_result.progress_percent = progress_percent;
    if (!edge_ws_send_envelope(session, output)) {
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 3U);
        return false;
    }
    if (state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 1U);
    return true;
}

static bool send_firmware_chunk_request(edge_ws_session *session, bool force) {
    iot_edge_v1_FirmwareChunkRequest request =
        iot_edge_v1_FirmwareChunkRequest_init_zero;
    if (!edge_firmware_chunk_request(session->config->id, &request, force))
        return false;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_firmware_chunk_request_tag;
    output->payload.firmware_chunk_request = request;
    return edge_ws_send_envelope(session, output);
}

static void start_firmware_timer(edge_ws_session *session) {
    session->firmware_operation_active = true;
    ev_timer_stop(session->app->loop, &session->firmware_timer);
    ev_timer_set(&session->firmware_timer, 0.25, 0.5);
    ev_timer_start(session->app->loop, &session->firmware_timer);
}

void edge_ws_handle_firmware_update(edge_ws_session *session,
                                   const iot_edge_v1_FirmwareUpdateRequest *request) {
    uint8_t request_id[16] = {0};
    const uint64_t total_bytes = request->size_bytes;
    if (request->request_id.size == 16U)
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    const bool accepted =
        edge_mutation_can_start_firmware(session->app, message, sizeof(message)) &&
        edge_firmware_start(session->config->id, request, message, sizeof(message));
    send_firmware_result(
        session, request_id,
        accepted ? iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_ACCEPTED
                 : iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED,
        accepted ? "firmware update accepted" : message, 0U, total_bytes, 0U);
    char summary[160];
    snprintf(summary, sizeof(summary), "bytes=%" PRIu64 " %.120s",
             total_bytes, accepted ? "transport=ws" : message);
    edge_ws_log_uuid_task(session, "firmware-update", request_id,
                          accepted ? "accepted" : "rejected", summary);
    if (accepted) {
        memcpy(session->firmware_request_id, request_id,
               sizeof(session->firmware_request_id));
        session->firmware_total_bytes = total_bytes;
        start_firmware_timer(session);
        (void)send_firmware_chunk_request(session, true);
    }
}

static void flush_firmware_traffic(edge_ws_session *session) {
    if (session->firmware_traffic_reports_left && edge_ws_send_status_report(session))
        return;
    session->firmware_traffic_reports_left = 0U;
    edge_firmware_mark_traffic_flushed();
}

void edge_ws_handle_firmware_chunk(edge_ws_session *session,
                                  const iot_edge_v1_FirmwareChunk *chunk) {
    char message[257] = {0};
    const edge_firmware_chunk_result result = edge_firmware_receive_chunk(
        session->config->id, chunk, message, sizeof(message));
    if (result == EDGE_FIRMWARE_CHUNK_NEXT || result == EDGE_FIRMWARE_CHUNK_WAIT)
        (void)send_firmware_chunk_request(session, result == EDGE_FIRMWARE_CHUNK_NEXT);
    if (result == EDGE_FIRMWARE_CHUNK_COMPLETE) {
        /* ACK any outstanding sample first, then report the transfer's final bytes. */
        session->firmware_traffic_reports_left = 2U;
        flush_firmware_traffic(session);
    }
}

void edge_ws_firmware_traffic_ack(edge_ws_session *session) {
    if (session->firmware_traffic_reports_left) {
        --session->firmware_traffic_reports_left;
        flush_firmware_traffic(session);
    }
}

static void firmware_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_session *session = timer->data;
    const bool receiving = edge_firmware_receiving(session->config->id);
    if (!session->enrolled)
        return;
    if (receiving)
        (void)send_firmware_chunk_request(session, false);
    iot_edge_v1_FirmwareUpdateResult result = iot_edge_v1_FirmwareUpdateResult_init_zero;
    if (!edge_firmware_read_status(session->config->id, &result)) {
        if (session->firmware_operation_active && !edge_firmware_active()) {
            if (!send_firmware_result(
                    session, session->firmware_request_id,
                    iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED,
                    "firmware worker exited unexpectedly", 0U,
                    session->firmware_total_bytes, 0U))
                return;
            edge_ws_log_uuid_task(session, "firmware-update",
                                  session->firmware_request_id, "failed",
                                  "firmware worker exited unexpectedly");
            session->firmware_operation_active = false;
            ev_timer_stop(session->app->loop, &session->firmware_timer);
        }
        return;
    }
    uint8_t request_id[16] = {0};
    if (result.request_id.size == 16U)
        memcpy(request_id, result.request_id.bytes, sizeof(request_id));
    memcpy(session->firmware_request_id, request_id,
           sizeof(session->firmware_request_id));
    session->firmware_total_bytes = result.total_bytes;
    session->firmware_operation_active = true;
    const iot_edge_v1_FirmwareUpdateState state = result.state;
    const char *message = result.message;
    if (!send_firmware_result(session, request_id, state, message,
                              result.downloaded_bytes, result.total_bytes,
                              result.progress_percent))
        return;
    edge_firmware_ack_status(session->config->id);
    char summary[160];
    snprintf(summary, sizeof(summary), "progress=%u bytes=%" PRIu64 "/%" PRIu64
             " message=%.80s", result.progress_percent, result.downloaded_bytes,
             result.total_bytes, message);
    edge_ws_log_uuid_task(session, "firmware-update", request_id,
                          firmware_state_name(state), summary);
    if (state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED) {
        session->firmware_operation_active = false;
        ev_timer_stop(session->app->loop, &session->firmware_timer);
    }
}

void edge_ws_firmware_init(edge_ws_session *session) {
    ev_timer_init(&session->firmware_timer, firmware_timer, 0., 0.);
    session->firmware_timer.data = session;
}

void edge_ws_firmware_resume(edge_ws_session *session) {
    if (edge_firmware_has_status(session->config->id) || edge_firmware_receiving(session->config->id))
        start_firmware_timer(session);
}
