#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "edge_app_internal.h"
#include "edge_capability.h"
#include "edge_process.h"
#include "edge_terminal.h"
#include "edge_util.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "edge_ws_transport_internal.h"

bool edge_capability_has_terminal(void) {
    return true;
}

const char *edge_terminal_test_shell(void) {
    return "/proc/self/exe";
}

/* Exercise the real decoder and dispatcher without linking unrelated
 * services. A frame reaching any of these routes is a test failure. */
#define UNEXPECTED_ROUTE(name, type) \
    void name(edge_session *session, type value) { \
        (void)session; (void)value; abort(); \
    }
UNEXPECTED_ROUTE(edge_ws_handle_hello_ack, const iot_edge_v1_HelloAck *)
UNEXPECTED_ROUTE(edge_ws_handle_heartbeat_ack, const iot_edge_v1_HeartbeatAck *)
UNEXPECTED_ROUTE(edge_ws_handle_config, iot_edge_v1_Envelope *)
UNEXPECTED_ROUTE(edge_ws_handle_device_command, const iot_edge_v1_CommandRequest *)
UNEXPECTED_ROUTE(edge_ws_network_pong, uint64_t)
UNEXPECTED_ROUTE(edge_ws_handle_network_config, const iot_edge_v1_NetworkConfigRequest *)
UNEXPECTED_ROUTE(edge_ws_handle_vpn_config, const iot_edge_v1_VpnConfigRequest *)
UNEXPECTED_ROUTE(edge_ws_handle_firmware_update, const iot_edge_v1_FirmwareUpdateRequest *)
UNEXPECTED_ROUTE(edge_ws_handle_firmware_chunk, const iot_edge_v1_FirmwareChunk *)
UNEXPECTED_ROUTE(edge_ws_handle_modem_control, const iot_edge_v1_ModemControlRequest *)
UNEXPECTED_ROUTE(edge_ws_handle_log_request, const iot_edge_v1_Envelope *)
UNEXPECTED_ROUTE(edge_ws_handle_gateway_request, const iot_edge_v1_Envelope *)
UNEXPECTED_ROUTE(edge_ws_handle_log_level_request, const iot_edge_v1_Envelope *)
UNEXPECTED_ROUTE(edge_ws_handle_serial_debug, const iot_edge_v1_SerialDebugRequest *)
#undef UNEXPECTED_ROUTE

void edge_ws_start_status_reports(edge_session *session, unsigned interval, bool immediate) {
    (void)session; (void)interval; (void)immediate;
    abort();
}

static unsigned ack_wakeups;

void __wrap_edge_ws_outbox_sent(edge_session *session) {
    assert(session->platform.spool.outbox.in_flight == 1U);
    ++ack_wakeups;
}

#ifdef __linux__
static bool fail_decode;
void *__real_realloc(void *ptr, size_t size);
void *__wrap_realloc(void *ptr, size_t size) {
    if (fail_decode) {
        fail_decode = false;
        return NULL;
    }
    return __real_realloc(ptr, size);
}
#endif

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
    session->terminal.opening = true;
    assert(!edge_ws_admit(session, input));
    input->which_payload = iot_edge_v1_Envelope_terminal_close_tag;
    input->payload.terminal_close.terminal_id.size = 0U;
    assert(!edge_ws_admit(session, input));
    assert(edge_protocol_set_id(&input->payload.terminal_close.terminal_id, session->terminal.id));
    session->identity.enrolled = false;
    assert(!edge_ws_admit(session, input));
    session->identity.enrolled = true;
    session->terminal.opening = false;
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
    iot_edge_v1_TelemetryValue value = iot_edge_v1_TelemetryValue_init_zero;
    strcpy(value.element_id, "temperature");
    item->values = &value;
    item->values_count = 1U;
    assert(edge_ws_enqueue(session, record.id, out));
    item->values = NULL;
    item->values_count = 0U;
    return record;
}

/* Consume the actual worker queue without starting a network process. */
static iot_edge_v1_Envelope *dequeue(edge_session *session) {
    edge_ws_queue *queue = &session->transport.worker->queue;
    edge_ws_packet *packet = queue->head;
    iot_edge_v1_Envelope *in = &edge_ws_workspace(session)->inbound;
    assert(packet && edge_protocol_decode(packet->bytes, packet->size, in, NULL));
    assert(edge_protocol_same_id(&in->node_id, session->identity.node_id));
    assert(in->session_epoch == session->identity.epoch);
    queue->head = packet->next;
    if (!queue->head) queue->tail = NULL;
    --queue->packets;
    queue->bytes -= packet->size;
    free(packet);
    return in;
}

static uint64_t receive(edge_session *session, const sample *record) {
    iot_edge_v1_Envelope *in = dequeue(session);
    assert(edge_protocol_same_id(&in->message_id, record->message_id));
    assert(in->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag);
    assert(in->payload.telemetry_batch.records_count == 1U);
    const iot_edge_v1_TelemetryRecord *item = &in->payload.telemetry_batch.records[0];
    assert(edge_protocol_same_id(&item->record_id, record->id));
    assert(item->observed_at_ms == (int64_t)record->sequence);
    assert(item->values_count == 1U && !strcmp(item->values[0].element_id, "temperature"));
    const uint64_t sequence = in->sequence;
    edge_protocol_release(in);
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

static void dispatch_terminal(edge_session *session, pb_size_t tag, const uint8_t id[16]) {
    iot_edge_v1_Envelope *frame = edge_ws_begin_message(session, tag);
    assert(frame);
    if (tag == iot_edge_v1_Envelope_terminal_open_tag) {
        assert(edge_protocol_set_id(&frame->payload.terminal_open.terminal_id, id));
        frame->payload.terminal_open.rows = 31U;
        frame->payload.terminal_open.columns = 89U;
    } else if (tag == iot_edge_v1_Envelope_terminal_close_tag) {
        assert(edge_protocol_set_id(&frame->payload.terminal_close.terminal_id, id));
    } else {
        assert(tag == iot_edge_v1_Envelope_terminal_data_ack_tag);
        assert(edge_protocol_set_id(&frame->payload.terminal_data_ack.terminal_id, id));
        frame->payload.terminal_data_ack.sequence = 1U;
    }
    uint8_t wire[256];
    size_t size;
    assert(edge_protocol_encode(frame, wire, sizeof(wire), &size, NULL));
    edge_ws_receive(session, wire, size, true);
}

static void check_terminal(edge_session *session) {
    struct ev_loop *loop = edge_ws_loop(session);
    edge_ws_terminal_state *term = &session->terminal;
    const uint8_t id[16] = {7}, other[16] = {8};
    edge_ws_terminal_init(session);
    dispatch_terminal(session, iot_edge_v1_Envelope_terminal_open_tag, id);
    assert(term->opening && !term->open);
    dispatch_terminal(session, iot_edge_v1_Envelope_terminal_close_tag, other);
    assert(term->opening && !session->transport.worker->queue.head);
    dispatch_terminal(session, iot_edge_v1_Envelope_terminal_close_tag, id);
    assert(!term->opening && !term->open && !ev_is_active(&term->child) &&
           !ev_is_active(&term->io) && !ev_is_active(&term->timer));

    /* Reuse the same ID immediately. Deliver SIGCHLD before either startup
     * packet to force a successful exec and exit to race with the handshake. */
    dispatch_terminal(session, iot_edge_v1_Envelope_terminal_open_tag, id);
    assert(term->opening);
    ev_io_stop(loop, &term->io);
    while (term->opening && ev_is_active(&term->child))
        ev_run(loop, EVRUN_ONCE);
    assert(term->opening);
    ev_io_start(loop, &term->io);
    while (term->opening || (term->open && !term->output_sent))
        ev_run(loop, EVRUN_ONCE);
    iot_edge_v1_Envelope *in = dequeue(session);
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_opened_tag &&
           edge_protocol_same_id(&in->payload.terminal_opened.terminal_id, id));
    edge_protocol_release(in);
    in = dequeue(session);
    const iot_edge_v1_TerminalData *data = &in->payload.terminal_data;
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_data_tag &&
           edge_protocol_same_id(&data->terminal_id, id) && data->sequence == 1U &&
           data->data.size == 4U && !memcmp(data->data.bytes, "tail", 4U));
    edge_protocol_release(in);
    assert(term->open && !session->transport.worker->queue.head);
    dispatch_terminal(session, iot_edge_v1_Envelope_terminal_data_ack_tag, id);
    while (term->open)
        ev_run(loop, EVRUN_ONCE);
    in = dequeue(session);
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_close_tag &&
           edge_protocol_same_id(&in->payload.terminal_close.terminal_id, id) &&
           in->payload.terminal_close.exit_code == 37);
    edge_protocol_release(in);
    assert(!session->transport.worker->queue.head);
}

static void unexpected_exit(struct ev_loop *loop, ev_child *watcher, int events) {
    (void)loop; (void)watcher; (void)events;
    abort();
}

/* A live child holds the read end without consuming anything. A pipe gives
 * deterministic backpressure without PTY echo or line discipline buffering. */
static int attach_idle_terminal(edge_session *session, const uint8_t id[16]) {
    int ends[2];
    assert(pipe2(ends, O_NONBLOCK | O_CLOEXEC) == 0);
    const pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        edge_process_reset_signals();
        edge_process_close_inherited_fds(ends[0]);
        alarm(5);
        pause();
        _exit(1);
    }
    assert(edge_terminal_test_attach(ends[1], id));
    edge_terminal_test_set_child(id, pid);
    edge_ws_terminal_state *term = &session->terminal;
    memcpy(term->id, id, sizeof(term->id));
    term->open = true;
    ev_child_init(&term->child, unexpected_exit, pid, 0);
    ev_child_start(edge_ws_loop(session), &term->child);
    return ends[0];
}

static void send_input(edge_session *session, uint64_t sequence, uint8_t byte) {
    iot_edge_v1_TerminalData data = iot_edge_v1_TerminalData_init_zero;
    assert(edge_protocol_set_id(&data.terminal_id, session->terminal.id));
    data.sequence = sequence;
    data.data.size = 1U;
    data.data.bytes[0] = byte;
    edge_ws_handle_terminal_data(session, &data);
}

static void check_input(edge_session *session, int reader, uint64_t sequence, uint8_t byte) {
    iot_edge_v1_Envelope *in = dequeue(session);
    const iot_edge_v1_TerminalDataAck *ack = &in->payload.terminal_data_ack;
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_data_ack_tag &&
           edge_protocol_same_id(&ack->terminal_id, session->terminal.id) &&
           ack->sequence == sequence);
    edge_protocol_release(in);
    uint8_t bytes[2];
    assert(read(reader, bytes, sizeof(bytes)) == 1 && bytes[0] == byte);
    assert(!session->transport.worker->queue.head);
}

static void fill_input(const uint8_t id[16]) {
    const int writer = edge_terminal_fd(id);
    const uint8_t filler[4096] = {0};
    ssize_t n;
    do {
        n = write(writer, filler, sizeof(filler));
    } while (n > 0 || (n < 0 && errno == EINTR));
    assert(n == -1 && errno == EAGAIN);
}

static void drain_filler(int reader) {
    uint8_t bytes[4096];
    ssize_t n;
    while ((n = read(reader, bytes, sizeof(bytes))) > 0)
        assert(!memchr(bytes, 'x', (size_t)n));
    assert(n == -1 && errno == EAGAIN);
}

static void check_terminal_stall(edge_session *session) {
    struct ev_loop *loop = edge_ws_loop(session);
    edge_ws_terminal_state *term = &session->terminal;
    edge_session *other = &session->app->sessions[1];
    edge_ws_bridge bridge = {.polling = true, .connected = true, .limit = EDGE_WS_IPC_MESSAGE_LIMIT};
    other->app = session->app;
    other->app->config.platforms[1].id[0] = 42;
    other->platform.config = &other->app->config.platforms[1];
    other->transport.worker = &bridge;
    other->websocket_open = true;
    other->identity.enrolled = true;
    other->identity.node_id[0] = 8U;
    other->identity.epoch = 9U;
    edge_ws_terminal_init(other);
    const uint8_t id[16] = {9}, other_id[16] = {10};
    const int healthy = attach_idle_terminal(other, other_id);
    const int blocked = attach_idle_terminal(session, id);
    fill_input(id);
    send_input(session, 1U, 'x');
    assert(edge_terminal_has_pending_input(id) && (term->io.events & EV_WRITE));
    assert(term->write_deadline_ms > edge_monotonic_ms() && ev_is_active(&term->timer));
    assert(!term->input_ack_sequence && !session->transport.worker->queue.head);

    /* Another EAGAIN cannot restart the deadline. */
    const uint64_t shortened = edge_monotonic_ms() + 1000U;
    term->write_deadline_ms = shortened;
    ev_invoke(loop, &term->io, EV_WRITE);
    assert(term->write_deadline_ms == shortened && ev_is_active(&term->timer));
    assert(ev_timer_remaining(loop, &term->timer) <= 1.0);
    /* The other terminal recovers normally, with exactly one write and ACK. */
    fill_input(other_id);
    send_input(other, 1U, 'a');
    assert(other->terminal.write_deadline_ms && !bridge.queue.head);
    drain_filler(healthy);
    ev_invoke(loop, &other->terminal.io, EV_WRITE);
    ev_invoke(loop, &other->terminal.io, EV_WRITE);
    check_input(other, healthy, 1U, 'a');
    assert(!other->terminal.write_deadline_ms && !ev_is_active(&other->terminal.timer));

    /* No more I/O from this child: only the one-shot deadline can close it. */
    term->write_deadline_ms = edge_monotonic_ms();
    ev_invoke(loop, &term->timer, EV_TIMER);
    assert(!term->open && !term->write_deadline_ms && !ev_is_active(&term->io) &&
           !ev_is_active(&term->timer) && !ev_is_active(&term->child));
    assert(edge_terminal_fd(id) == -1 && !edge_terminal_has_pending_input(id));
    assert(session->websocket_open && session->identity.enrolled);
    iot_edge_v1_Envelope *in = dequeue(session);
    const iot_edge_v1_TerminalClose *closed = &in->payload.terminal_close;
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_close_tag &&
           edge_protocol_same_id(&closed->terminal_id, id) && closed->exit_code == -1 &&
           strstr(closed->reason, "timed out"));
    edge_protocol_release(in);
    ev_invoke(loop, &term->io, EV_WRITE);
    ev_invoke(loop, &term->timer, EV_TIMER);
    assert(!session->transport.worker->queue.head);
    send_input(other, 2U, 'b');
    check_input(other, healthy, 2U, 'b');

    /* If write readiness wins dispatch order at expiry, the late byte still
     * must not reach the reader or get an ACK. */
    fill_input(other_id);
    send_input(other, 3U, 'x');
    assert(other->terminal.write_deadline_ms && !bridge.queue.head);
    drain_filler(healthy);
    other->terminal.write_deadline_ms = edge_monotonic_ms();
    ev_invoke(loop, &other->terminal.io, EV_WRITE);
    in = dequeue(other);
    assert(in->which_payload == iot_edge_v1_Envelope_terminal_close_tag &&
           edge_protocol_same_id(&in->payload.terminal_close.terminal_id, other_id));
    edge_protocol_release(in);
    assert(!other->terminal.open && !bridge.queue.head);
    other->transport.worker = NULL;
    const pid_t children[] = {term->child.pid, other->terminal.child.pid};
    for (size_t i = 0; i < 2U; ++i)
        assert(waitpid(children[i], NULL, 0) == children[i] || errno == ECHILD);
    uint8_t bytes[4096];
    ssize_t n;
    while ((n = read(blocked, bytes, sizeof(bytes))) > 0)
        assert(!memchr(bytes, 'x', (size_t)n));
    assert(n == 0 && read(healthy, bytes, sizeof(bytes)) == 0);
    close(blocked);
    close(healthy);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "-l"))
        return write(STDOUT_FILENO, "tail", 4) == 4 ? 37 : 1;
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    app->loop = ev_default_loop(EVFLAG_AUTO);
    assert(app->loop);
    edge_session *session = &app->sessions[0];
    session->app = app;
    const unsigned pid = (unsigned)getpid();
    memcpy(app->config.platforms[0].id, &pid, sizeof(pid));
    session->platform.config = &app->config.platforms[0];
    edge_spool *spool = &session->platform.spool;
    assert(edge_spool_open(spool, session->platform.config->id, EDGENODE_MAX_WS_MESSAGE));
    edge_ws_outbox_start(session);
    edge_ws_bridge bridge = {.polling = true, .connected = true, .limit = EDGE_WS_IPC_MESSAGE_LIMIT};
    session->transport.worker = &bridge;
    session->websocket_open = true;
    session->identity.node_id[0] = 5U;
    session->identity.epoch = 7U;
    check_admission(session);
    check_terminal(session);
    check_terminal_stall(session);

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
#ifdef __linux__
    /* A failed pointer-field allocation must relinquish the window slot but
     * not the durable record, and writable events must not bypass backoff. */
    const unsigned wakeups = ack_wakeups;
    fail_decode = true;
    edge_ws_send_outbox_window(session);
    assert(!fail_decode && !bridge.queue.head && !spool->outbox.in_flight);
    assert(ack_wakeups == wakeups && session->sequence == previous);
    assert(edge_spool_outbox_first(spool) == saved);
    assert(ev_is_active(&session->outbox_retry));
    const ev_tstamp delay = ev_timer_remaining(app->loop, &session->outbox_retry);
    assert(delay > 0.0);
    edge_ws_send_outbox_window(session);
    assert(!bridge.queue.head && edge_spool_outbox_first(spool) == saved);
    ev_timer_stop(app->loop, &session->outbox_retry);
    ev_invoke(app->loop, &session->outbox_retry, EV_TIMER);
    assert(!ev_is_active(&session->outbox_retry) && ack_wakeups == wakeups + 1U);
    assert(edge_spool_outbox_first(spool) == saved && saved->in_flight);
#else
    edge_ws_send_outbox_window(session);
#endif
    assert(receive(session, &first) > previous);
    acknowledge(session, &first);

    /* The byte watermark is not the packet limit. A refused first send must
     * release its slot, and an IPC duplicate must not replace the saved wire. */
    bridge.queue.packets = EDGE_WS_QUEUE_PACKETS;
    bridge.queue.bytes = EDGE_WS_QUEUE_PACKETS;
    const sample refused = enqueue(session, 4U);
    assert(!bridge.queue.head && !spool->outbox.in_flight && spool->outbox.count == 1U);
    bridge.queue.packets = 0U;
    bridge.queue.bytes = 0U;
    const sample duplicate = enqueue(session, 4U);
    assert(receive(session, &refused) > duplicate.sequence);
    acknowledge(session, &refused);
    assert(!bridge.queue.head && !spool->outbox.count);

    const uint8_t corrupt_id[16] = {5}, invalid[] = {0};
    assert(edge_spool_outbox_put(spool, corrupt_id, invalid, sizeof(invalid)));
    const sample valid = enqueue(session, 6U);
    assert(!edge_memory_outbox_find(&spool->outbox, corrupt_id));
    assert(receive(session, &valid) == valid.sequence);
    acknowledge(session, &valid);
    edge_ws_outbox_stop(session);
    ev_loop_destroy(app->loop);

    char outbox[192];
    snprintf(outbox, sizeof(outbox), "%s/outbox", spool->directory);
    assert(rmdir(outbox) == 0 && rmdir(spool->directory) == 0);
    edge_spool_free(spool);
    free(app);
    return 0;
}
