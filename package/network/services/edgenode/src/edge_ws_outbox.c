#include "edge_ws_internal.h"
#include "edge_app_services.h"
#include "edge_ws_handlers.h"
#include "edge_util.h"
#include "log.h"
#include <string.h>
#include "edge_syslog.h"

#define EDGE_OUTBOX_WINDOW 16U

static void retry_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_send_outbox_window(timer->data);
}

static void retry_later(edge_session *session) {
    const uint32_t previous = session->outbox_backoff_ms;
    session->outbox_backoff_ms = !previous ? 250U : previous >= 15000U ? 30000U : previous * 2U;
    edge_timer_once(edge_ws_loop(session), &session->outbox_retry,
                    (ev_tstamp)session->outbox_backoff_ms / 1000.0);
}

static void schedule_maintenance(void *context) {
    edge_session *session = context;
    if (!ev_is_active(&session->outbox_maintenance))
        edge_timer_once(edge_ws_loop(session), &session->outbox_maintenance, 0.0);
}

static void maintenance_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    edge_spool *spool = &session->platform.spool;
    edge_spool_maintenance_step(spool);
    edge_app_status_changed(session->app);
    if (spool->resume_delivery) {
        spool->resume_delivery = false;
        edge_ws_send_outbox_window(session);
    }
}

void edge_ws_outbox_start(edge_session *session) {
    ev_timer_init(&session->outbox_retry, retry_timer, 0.0, 0.0);
    session->outbox_retry.data = session;
    ev_timer_init(&session->outbox_maintenance, maintenance_timer, 0.0, 0.0);
    session->outbox_maintenance.data = session;
    edge_spool_set_maintenance(&session->platform.spool, schedule_maintenance, session);
}

void edge_ws_outbox_stop(edge_session *session) {
    edge_spool_set_maintenance(&session->platform.spool, NULL, NULL);
    ev_timer_stop(edge_ws_loop(session), &session->outbox_maintenance);
    ev_timer_stop(edge_ws_loop(session), &session->outbox_retry);
}

static void log_send_failure(const edge_session *session, const iot_edge_v1_Envelope *envelope) {
    const iot_edge_v1_TelemetryRecord *record =
        envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
        envelope->payload.telemetry_batch.records_count != 0U
            ? &envelope->payload.telemetry_batch.records[0] : NULL;
    const uint8_t *device_id = record != NULL && record->device_id.size == 16U
        ? record->device_id.bytes : NULL;
    edge_log_local_fault(session->platform.config->id, device_id,
                         record != NULL ? (unsigned)record->protocol : 0U,
                         EDGE_LOCAL_FAULT_OUTBOX_SEND, 1U);
}

static void send_window(edge_session *session, const uint8_t *fresh_id,
                        const iot_edge_v1_Envelope *fresh) {
    if (!session->identity.enrolled || !session->websocket_open ||
        ev_is_active(&session->outbox_retry))
        return;
    edge_spool *spool = &session->platform.spool;
    /* Invalid files do not fill slots, but must still consume this turn's budget. */
    for (unsigned i = 0; i < EDGE_OUTBOX_WINDOW && spool->outbox.in_flight < EDGE_OUTBOX_WINDOW; ++i) {
        /* Do not start ACK deadlines for an unbounded local socket backlog. */
        if (edge_ws_transport_queued_bytes(&session->transport) >= EDGE_WS_SEND_HIGH_WATER) return;
        const edge_memory_message *message =
            edge_spool_outbox_next(spool, edge_monotonic_ms());
        if (message == NULL) {
            if (!spool->resume_delivery && spool->outbox.count > spool->outbox.in_flight)
                retry_later(session);
            return;
        }
        /* Only this enqueue can borrow the producer's envelope. An earlier
         * delivery consumes a newer sequence, so queued items must replay. */
        bool sent;
        if (fresh && fresh->sequence == session->sequence &&
            fresh->protocol_version == EDGENODE_PROTOCOL_VERSION && fresh->message_id.size == 16U &&
            fresh->session_epoch == session->identity.epoch &&
            edge_protocol_same_id(&fresh->node_id, session->identity.node_id) &&
            memcmp(message->message_id, fresh_id, 16U) == 0) {
            sent = edge_ws_send_wire(session, message->payload, message->payload_size,
                                     fresh->which_payload);
            if (!sent)
                log_send_failure(session, fresh);
        } else {
            iot_edge_v1_Envelope *envelope = &edge_ws_workspace(session)->outbox;
            const char *error = NULL;
            const edge_outbox_decode_result result = edge_protocol_decode_outbox(
                message->payload, message->payload_size, envelope, &error);
            if (result == EDGE_OUTBOX_DECODE_RETRY) {
                (void)edge_spool_outbox_retry(spool, message->message_id);
                retry_later(session);
                return;
            }
            if (result == EDGE_OUTBOX_DECODE_INVALID) {
                edge_syslog(LOG_ERR, "cannot decode tmpfs outbox envelope: %s",
                       error != NULL ? error : "unknown error");
                edge_log_local_fault(session->platform.config->id, NULL, 0U,
                                     EDGE_LOCAL_FAULT_OUTBOX_CORRUPT, 1U);
                if (!edge_spool_outbox_ack(spool, message->message_id)) {
                    (void)edge_spool_outbox_retry(spool, message->message_id);
                    retry_later(session);
                    return;
                }
                continue;
            }
            edge_protocol_set_id(&envelope->node_id, session->identity.node_id);
            envelope->session_epoch = session->identity.epoch;
            envelope->sequence = ++session->sequence;
            sent = edge_ws_send_envelope(session, envelope);
            if (!sent)
                log_send_failure(session, envelope);
            edge_protocol_release(envelope);
        }
        if (!sent) {
            (void)edge_spool_outbox_retry(spool, message->message_id);
            /* A nonempty socket queue wakes us on credit. With no queued
             * bytes (e.g. malloc failure) there will be no writable edge. */
            if (!edge_ws_transport_queued_bytes(&session->transport)) retry_later(session);
            return;
        }
        session->outbox_backoff_ms = 0U;
        edge_app_status_changed(session->app);
        if (spool->outbox.in_flight == 1U) edge_ws_outbox_sent(session);
    }
    if (spool->outbox.in_flight < EDGE_OUTBOX_WINDOW &&
        spool->outbox.count > spool->outbox.in_flight)
        edge_timer_once(edge_ws_loop(session), &session->outbox_retry, 0.0);
}

void edge_ws_send_outbox_window(edge_session *session) {
    send_window(session, NULL, NULL);
}

bool edge_ws_enqueue(edge_session *session, const uint8_t ack_id[16],
                     const iot_edge_v1_Envelope *envelope) {
    if (!edge_protocol_same_id(&envelope->platform_id, session->platform.config->id))
        return false;
    edge_ws_buffers *buffers = edge_ws_workspace(session);
    size_t size = 0U;
    const char *error = NULL;
    const bool encoded = edge_protocol_encode(envelope, buffers->wire, sizeof(buffers->wire), &size, &error);
    const edge_spool_put_result result = encoded
        ? edge_spool_outbox_put_priority(&session->platform.spool, ack_id, buffers->wire, size,
                                          edge_protocol_outbox_priority(envelope))
        : EDGE_SPOOL_REJECTED;
    if (result == EDGE_SPOOL_REJECTED) {
        edge_syslog(LOG_ERR, "cannot queue nanopb message for origin platform %s: %s",
               session->platform.config->name, error != NULL ? error : "tmpfs spool rejected");
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, encoded ? 7U : 8U);
        return false;
    }
    if (result == EDGE_SPOOL_INSERTED) edge_app_status_changed(session->app);
    send_window(session, ack_id, result == EDGE_SPOOL_INSERTED ? envelope : NULL);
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
