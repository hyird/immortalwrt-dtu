#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "edge_app_internal.h"
#include "edge_ws_handlers.h"
#include "edge_ws_transport_internal.h"

static void check_admission(edge_session *session) {
    iot_edge_v1_Envelope *input = &edge_ws_workspace(session)->inbound;
    input->which_payload = iot_edge_v1_Envelope_modbus_gateway_request_tag;
    iot_edge_v1_ModbusGatewayRequest *request = &input->payload.modbus_gateway_request;
    request->include_points = true;
    assert(edge_ws_admit(session, input));
    request->has_settings = true; /* Explicit disable is still a write. */
    assert(!edge_ws_admit(session, input));
    request->has_settings = false;
    request->has_order = true;
    assert(!edge_ws_admit(session, input));
    session->identity.enrolled = true;
    assert(edge_ws_admit(session, input));
    session->identity.enrolled = false;
    input->which_payload = iot_edge_v1_Envelope_heartbeat_ack_tag;
    assert(edge_ws_admit(session, input));
    input->which_payload = iot_edge_v1_Envelope_telemetry_ack_tag;
    assert(!edge_ws_admit(session, input));
    session->identity.enrolled = true;
    assert(edge_ws_admit(session, input));
    input->which_payload = iot_edge_v1_Envelope_modem_control_request_tag;
    assert(!edge_ws_admit(session, input));
    input->which_payload = iot_edge_v1_Envelope_terminal_data_ack_tag;
    assert(!edge_ws_admit(session, input));
    session->terminal.open = true;
    assert(edge_ws_admit(session, input));
    session->terminal.open = false;
}

typedef struct {
    uint8_t id[16], message_id[16];
    uint64_t sequence;
} sample;

static sample enqueue(edge_session *session, uint8_t id) {
    iot_edge_v1_Envelope *out = edge_ws_begin_message(session, iot_edge_v1_Envelope_telemetry_batch_tag);
    assert(out);
    sample record = {.id = {id}, .sequence = out->sequence};
    memcpy(record.message_id, out->message_id.bytes, sizeof(record.message_id));
    out->payload.telemetry_batch.records_count = 1U;
    iot_edge_v1_TelemetryRecord *item = &out->payload.telemetry_batch.records[0];
    assert(edge_protocol_set_bytes(&item->record_id, 16U, record.id, 16U));
    item->observed_at_ms = (int64_t)record.sequence;
    assert(edge_ws_enqueue(session, record.id, out));
    return record;
}

/* Consume the actual worker queue without starting a network process. */
static uint64_t receive(edge_session *session, const sample *record) {
    edge_ws_queue *queue = &session->transport.worker->queue;
    edge_ws_packet *packet = queue->head;
    iot_edge_v1_Envelope *in = &edge_ws_workspace(session)->inbound;
    assert(packet && edge_protocol_decode(packet->bytes, packet->size, in, NULL));
    assert(edge_protocol_same_id(&in->node_id, session->identity.node_id));
    assert(in->session_epoch == session->identity.epoch);
    assert(edge_protocol_same_id(&in->message_id, record->message_id));
    assert(in->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag);
    assert(in->payload.telemetry_batch.records_count == 1U);
    const iot_edge_v1_TelemetryRecord *item = &in->payload.telemetry_batch.records[0];
    assert(edge_protocol_same_id(&item->record_id, record->id));
    assert(item->observed_at_ms == (int64_t)record->sequence);
    const uint64_t sequence = in->sequence;
    edge_protocol_release(in);
    queue->head = packet->next;
    if (!queue->head) queue->tail = NULL;
    --queue->packets;
    queue->bytes -= packet->size;
    free(packet);
    return sequence;
}

static void acknowledge(edge_session *session, const sample *record) {
    iot_edge_v1_Envelope ack = iot_edge_v1_Envelope_init_zero;
    ack.which_payload = iot_edge_v1_Envelope_telemetry_ack_tag;
    ack.payload.telemetry_ack.accepted_record_ids_count = 1U;
    assert(edge_protocol_set_bytes(&ack.payload.telemetry_ack.accepted_record_ids[0],
                                   16U, record->id, 16U));
    edge_ws_handle_outbox_ack(session, &ack);
    assert(!edge_memory_outbox_find(&session->platform.spool.outbox, record->id));
}

int main(void) {
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    edge_session *session = &app->sessions[0];
    session->app = app;
    const unsigned pid = (unsigned)getpid();
    memcpy(app->config.platforms[0].id, &pid, sizeof(pid));
    session->platform.config = &app->config.platforms[0];
    edge_spool *spool = &session->platform.spool;
    assert(edge_spool_init(spool, session->platform.config->id, EDGENODE_MAX_WS_MESSAGE));
    edge_ws_bridge bridge = {.polling = true, .connected = true, .limit = EDGE_WS_IPC_MESSAGE_LIMIT};
    session->transport.worker = &bridge;
    session->websocket_open = true;
    session->identity.node_id[0] = 5U;
    session->identity.epoch = 7U;
    check_admission(session);

    const edge_report_snapshot empty = {0};
    const iot_edge_v1_Envelope *status = edge_ws_begin_message(session, iot_edge_v1_Envelope_device_status_report_tag);
    assert(edge_report_prepare(&empty, status, false, &session->reporting.device_snapshot) == EDGE_REPORT_SEND);
    const sample first = enqueue(session, 1U);
    const edge_memory_message *saved = edge_spool_outbox_first(spool);
    assert(saved && saved->in_flight && !session->reporting.device_snapshot.payload);
    assert(bridge.queue.head && saved->payload_size == bridge.queue.head->size);
    assert(!memcmp(saved->payload, bridge.queue.head->bytes, saved->payload_size));
    assert(receive(session, &first) == first.sequence);

    /* No socket credit: do not start the deadline. When a new sample wakes
     * delivery, both frames need fresh, increasing sequence numbers. */
    bridge.queue.bytes = EDGE_WS_SEND_HIGH_WATER;
    const sample blocked = enqueue(session, 2U);
    assert(!bridge.queue.head && spool->outbox.in_flight == 1U);
    bridge.queue.bytes = 0U;
    const sample later = enqueue(session, 3U);
    const uint64_t earlier_sequence = receive(session, &blocked);
    assert(earlier_sequence > first.sequence);
    assert(receive(session, &later) > earlier_sequence);
    acknowledge(session, &blocked);
    acknowledge(session, &later);

    /* ACK loss and reconnect must preserve the original message and record. */
    edge_spool_outbox_reset(spool);
    session->identity.enrolled = false;
    edge_ws_send_outbox_window(session);
    assert(!bridge.queue.head && !spool->outbox.in_flight);
    session->identity.node_id[0] = 6U;
    ++session->identity.epoch;
    session->identity.enrolled = true;
    const uint64_t previous = session->sequence;
    edge_ws_send_outbox_window(session);
    assert(receive(session, &first) > previous);
    acknowledge(session, &first);

    /* The byte watermark is not the packet limit. A refused first send must
     * release its slot, and an IPC duplicate must not replace the saved wire. */
    bridge.queue.packets = EDGE_WS_QUEUE_PACKETS;
    const sample refused = enqueue(session, 4U);
    assert(!bridge.queue.head && !spool->outbox.in_flight && spool->outbox.count == 1U);
    bridge.queue.packets = 0U;
    const sample duplicate = enqueue(session, 4U);
    assert(receive(session, &refused) > duplicate.sequence);
    acknowledge(session, &refused);
    assert(!bridge.queue.head && !spool->outbox.count);

    char outbox[192];
    snprintf(outbox, sizeof(outbox), "%s/outbox", spool->directory);
    assert(rmdir(outbox) == 0 && rmdir(spool->directory) == 0);
    edge_spool_free(spool);
    free(app);
    return 0;
}
