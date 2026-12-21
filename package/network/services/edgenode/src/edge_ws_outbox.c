#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_util.h"
#include "log.h"
#include <string.h>
#include <syslog.h>

#define EDGE_OUTBOX_WINDOW 16U

void edge_ws_send_outbox_window(edge_session *session) {
    if (!session->enrolled || !session->websocket_open)
        return;
    while (session->platform.spool.outbox.in_flight < EDGE_OUTBOX_WINDOW) {
        /* Do not start ACK deadlines for an unbounded local socket backlog. */
        if (edge_ws_transport_queued_bytes(&session->transport) >= EDGE_WS_SEND_HIGH_WATER) return;
        const edge_memory_message *message =
            edge_spool_outbox_next(&session->platform.spool, edge_monotonic_ms());
        if (message == NULL)
            return;
        uint8_t message_id[16];
        memcpy(message_id, message->message_id, sizeof(message_id));
        iot_edge_v1_Envelope *envelope = &edge_ws_workspace(session)->outbox;
        const char *error = NULL;
        if (!edge_protocol_decode(message->payload, message->payload_size, envelope,
                                  &error)) {
            syslog(LOG_ERR, "cannot decode tmpfs outbox envelope: %s",
                   error != NULL ? error : "unknown error");
            edge_log_local_fault(session->platform.config->id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_OUTBOX_CORRUPT, 1U);
            (void)edge_spool_outbox_ack(&session->platform.spool, message_id);
            continue;
        }
        edge_protocol_set_bytes(&envelope->node_id, sizeof(envelope->node_id.bytes),
                                session->node_id, sizeof(session->node_id));
        envelope->session_epoch = session->session_epoch;
        envelope->sequence = ++session->sequence;
        const iot_edge_v1_TelemetryRecord *record =
            envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
            envelope->payload.telemetry_batch.records_count != 0U
                ? &envelope->payload.telemetry_batch.records[0] : NULL;
        const uint8_t *device_id = record != NULL && record->device_id.size == 16U
            ? record->device_id.bytes : NULL;
        const unsigned protocol = record != NULL ? (unsigned)record->protocol : 0U;
        const bool sent = edge_ws_send_envelope(session, envelope);
        if (!sent)
            edge_log_local_fault(session->platform.config->id, device_id, protocol,
                                 EDGE_LOCAL_FAULT_OUTBOX_SEND, 1U);
        edge_protocol_release(envelope);
        if (!sent) {
            (void)edge_spool_outbox_retry(&session->platform.spool, message_id);
            return;
        }
    }
}

bool edge_ws_enqueue(edge_session *session, const uint8_t ack_id[16],
                     const iot_edge_v1_Envelope *envelope) {
    if (!edge_protocol_same_id(&envelope->platform_id, session->platform.config->id))
        return false;
    edge_ws_buffers *buffers = edge_ws_workspace(session);
    size_t size = 0U;
    const char *error = NULL;
    const bool encoded = edge_protocol_encode(envelope, buffers->wire, sizeof(buffers->wire), &size, &error);
    if (!encoded || !edge_spool_outbox_put_priority(&session->platform.spool, ack_id, buffers->wire, size,
                                                    edge_protocol_outbox_priority(envelope))) {
        syslog(LOG_ERR, "cannot queue nanopb message for origin platform %s: %s",
               session->platform.config->name, error != NULL ? error : "tmpfs spool rejected");
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, encoded ? 7U : 8U);
        return false;
    }
    edge_ws_send_outbox_window(session);
    return true;
}

void edge_ws_handle_outbox_ack(edge_session *session, const iot_edge_v1_Envelope *input) {
    edge_spool *spool = &session->platform.spool;
    switch (input->which_payload) {
    case iot_edge_v1_Envelope_telemetry_ack_tag: {
        const iot_edge_v1_TelemetryAck *ack = &input->payload.telemetry_ack;
        for (pb_size_t i = 0; i < ack->accepted_record_ids_count; ++i)
            if (ack->accepted_record_ids[i].size == 16U)
                edge_spool_outbox_ack(spool, ack->accepted_record_ids[i].bytes);
        break;
    }
    case iot_edge_v1_Envelope_raw_packet_ack_tag:
        if (input->payload.raw_packet_ack.packet_id.size != 16U)
            return;
        edge_spool_outbox_ack(spool, input->payload.raw_packet_ack.packet_id.bytes);
        break;
    case iot_edge_v1_Envelope_command_result_ack_tag:
        if (input->payload.command_result_ack.command_id.size != 16U)
            return;
        edge_spool_outbox_ack(spool, input->payload.command_result_ack.command_id.bytes);
        break;
    default:
        return;
    }
    edge_ws_send_outbox_window(session);
}
