#undef NDEBUG
#include "edge_sl651.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static uint8_t sent[EDGE_SL651_FRAME_MAX];
static size_t sent_size;
static uint8_t sent_acquisition[16], reported_acquisition[16];
static unsigned trace_sequence;
static unsigned reports, commands;
static unsigned failures;
static unsigned fault_counts[7];
static uint64_t token;
static bool send_bytes(void *context, const uint8_t *bytes, size_t size,
                       const uint8_t acquisition_id[16], const uint8_t *reply_to_packet_id) {
    memcpy(sent_acquisition, acquisition_id, 16); (void)reply_to_packet_id;
    (void)context;
    memcpy(sent, bytes, size);
    sent_size = size;
    return true;
}
static edge_sl651_report_result report(void *context, uint64_t value, const edge_sl651_frame *frame) {
    (void)context;
    assert(frame->body_size >= 8);
    memcpy(reported_acquisition, frame->acquisition_id, 16);
    token = value;
    ++reports;
    return EDGE_SL651_REPORT_QUEUED;
}
static void trace_packet(void *context, const uint8_t *bytes, size_t size,
                         uint8_t packet_id[16], uint8_t acquisition_id[16]) {
    (void)context; (void)bytes; (void)size;
    memset(packet_id, 0, 16);
    packet_id[0] = (uint8_t)++trace_sequence;
    bool assigned = false;
    for (size_t index = 0; index < 16; ++index) assigned |= acquisition_id[index] != 0;
    if (!assigned) { memcpy(acquisition_id, packet_id, 16); acquisition_id[15] = 1; }
}
static void command(void *context, const uint8_t id[16], bool success, const char *reason) {
    (void)context;
    (void)id;
    (void)reason;
    if (success)
        ++commands;
    else
        ++failures;
}
static void record_fault(void *context, edge_sl651_fault_reason reason) {
    (void)context;
    assert(reason > 0 && reason <= EDGE_SL651_FAULT_TIMEOUT);
    ++fault_counts[reason];
}
static size_t upstream(uint8_t *out, uint8_t function, uint8_t ending, unsigned serial) {
    const uint8_t bytes[] = {0x7E, 0x7E, 1, 0, 0, 0, 0, 1,    0,    0,    0,    0, 12, 2, 0,
                             0,    0x24, 1, 2, 3, 4, 5, 0xAB, 0x12, 0x12, 0x34, 3, 0,  0};
    memcpy(out, bytes, sizeof(bytes));
    out[10] = function;
    out[15] = (uint8_t)serial;
    out[26] = ending;
    uint16_t crc = edge_sl651_crc(out, 27);
    out[27] = (uint8_t)(crc >> 8U);
    out[28] = (uint8_t)crc;
    return sizeof(bytes);
}
static size_t packet(uint8_t *out, unsigned total, unsigned sequence, uint8_t ending,
                     const uint8_t *body, size_t size) {
    (void)upstream(out, 0x32, ending, 1);
    out[12] = (uint8_t)(size + 3);
    out[13] = 0x16;
    unsigned packed = total * 4096 + sequence;
    out[14] = (uint8_t)(packed >> 16);
    out[15] = (uint8_t)(packed >> 8);
    out[16] = (uint8_t)packed;
    memcpy(out + 17, body, size);
    out[17 + size] = ending;
    uint16_t crc = edge_sl651_crc(out, 18 + size);
    out[18 + size] = (uint8_t)(crc >> 8);
    out[19 + size] = (uint8_t)crc;
    return 20 + size;
}
static const edge_sl651_callbacks callbacks = {
    send_bytes, report, command, trace_packet, record_fault, NULL,
};

static void test_control_request_classification(void) {
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    edge_sl651_session *s = edge_sl651_create(2, station, callbacks, NULL);
    uint8_t input[64], response[64];
    const size_t input_size = upstream(input, 0x32, 3, 1);
    reports = 0;
    edge_sl651_receive(s, input, input_size, 1000U, time);
    edge_sl651_commit(s, token, 1000U, time);

    const uint8_t command_id[16] = {0x74U};
    assert(edge_sl651_query(s, command_id, 0x37, NULL, 0U, 2000U, 1000U, time));
    assert(edge_sl651_is_control_request(sent, sent_size));

    edge_sl651_frame frame;
    assert(edge_sl651_parse(input, input_size, &frame));
    const uint8_t endings[] = {6U, 0x15U, 4U};
    for (size_t index = 0; index < sizeof(endings); ++index) {
        const size_t response_size = edge_sl651_confirm(
            &frame, endings[index], 0U, time, response, sizeof(response));
        assert(response_size != 0U &&
               !edge_sl651_is_control_request(response, response_size));
    }
    edge_sl651_destroy(s);
}

static void test_missing_packets_and_timeout(void) {
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    edge_sl651_session *s = edge_sl651_create(3, station, callbacks, NULL);
    uint8_t input[64], body[12] = {0, 1, 0x24, 1, 2, 3, 4, 5, 0xAB, 0x12, 0x12, 0x34};
    reports = commands = failures = 0;
    sent_size = 0;
    size_t n = packet(input, 3, 3, 3, body + 10, 2);
    edge_sl651_receive(s, input, n, 1000, time);
    assert(!reports && sent[sent_size - 3] == 0x15 && sent[16] == 1);
    n = packet(input, 3, 1, 3, body, 8);
    edge_sl651_receive(s, input, n, 1001, time);
    assert(!reports && sent[sent_size - 3] == 0x15 && sent[16] == 2);
    n = packet(input, 3, 2, 3, body + 8, 2);
    edge_sl651_receive(s, input, n, 1002, time);
    assert(reports == 1 && sent[sent_size - 3] == 0x15);
    assert(edge_sl651_report_frame_count(s) == 3);
    for (size_t index = 0; index < 3; ++index) {
        const uint8_t *raw;
        size_t raw_size;
        assert(edge_sl651_report_frame(s, index, &raw, &raw_size));
        edge_sl651_frame original;
        assert(edge_sl651_parse(raw, raw_size, &original));
        assert(original.sequence == index + 1 && original.total == 3);
        uint8_t expected[64];
        size_t expected_size = packet(expected, 3, (unsigned)index + 1, 3,
                                      body + (index == 0 ? 0 : index == 1 ? 8 : 10),
                                      index == 0 ? 8 : 2);
        assert(raw_size == expected_size && memcmp(raw, expected, raw_size) == 0);
    }
    edge_sl651_commit(s, token + 1, 1002, time);
    assert(sent[sent_size - 3] == 0x15);
    edge_sl651_commit(s, token, 1002, time);
    assert(reported_acquisition[15] == 1 && !memcmp(sent_acquisition, reported_acquisition, 16));
    assert(sent[sent_size - 3] == 4 && sent[16] == 3 && sent[18] == 1);
    /* A final packet repeated after EOT loss is safely confirmed again. */
    n = packet(input, 3, 3, 3, body + 10, 2);
    edge_sl651_receive(s, input, n, 1003, time);
    assert(reports == 1);
    edge_sl651_commit(s, token, 1003, time);
    assert(sent[sent_size - 3] == 4 && sent[16] == 3);
    uint8_t id[16] = {1};
    assert(edge_sl651_query(s, id, 0x37, NULL, 0, 2000, 1000, time));
    uint8_t request[64];
    size_t request_size = sent_size;
    memcpy(request, sent, sent_size);
    for (unsigned retry = 1; retry <= 2; ++retry) {
        edge_sl651_tick(s, 2000 + retry * 1000, time);
        assert(!failures && sent_size == request_size && !memcmp(request, sent, sent_size));
    }
    edge_sl651_tick(s, 5000, time);
    assert(failures == 1 && !edge_sl651_query(s, id, 0x37, NULL, 0, 5001, 1000, time));
    edge_sl651_destroy(s);
    s = edge_sl651_create(2, station, callbacks, NULL);
    reports = 0;
    sent_size = 0;
    n = upstream(input, 0x32, 3, 1);
    input[n - 1] ^= 1;
    edge_sl651_receive(s, input, n, 1000, time);
    assert(!reports && !sent_size && fault_counts[EDGE_SL651_FAULT_FRAME] == 1U);
    uint8_t overflow[EDGE_SL651_FRAME_MAX * 2U + 1U] = {0};
    edge_sl651_receive(s, overflow, sizeof(overflow), 1001, time);
    assert(fault_counts[EDGE_SL651_FAULT_OVERFLOW] == 1U);
    edge_sl651_destroy(s);
}
static void test_disconnected_query(void) {
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    const uint8_t id[16] = {7}, body[10] = {0, 2, 0x24, 1, 2, 3, 4, 5, 0x12, 0x34};
    edge_sl651_session *s = edge_sl651_create(3, station, callbacks, NULL);
    uint8_t input[64], frames[2][64], ids[2][16];
    size_t n = upstream(input, 0x32, 3, 1);
    edge_sl651_receive(s, input, n, 1000, time);
    edge_sl651_commit(s, token, 1000, time);
    assert(edge_sl651_query(s, id, 0x32, NULL, 0, 1001, 100, time));
    reports = commands = failures = 0;
    sent_size = 0;
    const size_t sizes[] = {packet(frames[0], 2, 1, 0x17, body, 8),
                            packet(frames[1], 2, 2, 3, body + 8, 2)};
    for (size_t i = 0; i < 2; ++i)
        edge_sl651_receive(s, frames[i], sizes[i], 1002, time);
    assert(reports == 1 && edge_sl651_report_frame_count(s) == 2);
    const uint64_t pending = token;
    for (size_t i = 0; i < 2; ++i)
        memcpy(ids[i], edge_sl651_report_packet_id(s, i), 16);
    /* Buffered bytes after the complete report belong to the old socket. */
    edge_sl651_receive(s, input, n, 1003, time);
    edge_sl651_disconnect(s);
    edge_sl651_tick(s, 4002, time);
    assert(reports == 2 && token == pending && !memcmp(reported_acquisition, id, 16));
    for (size_t i = 0; i < 2; ++i) {
        const uint8_t *raw;
        size_t size;
        assert(edge_sl651_report_frame(s, i, &raw, &size));
        assert(size == sizes[i] && !memcmp(raw, frames[i], size));
        assert(!memcmp(ids[i], edge_sl651_report_packet_id(s, i), 16));
    }
    edge_sl651_commit(s, pending, 4003, time);
    assert(commands == 1 && !failures && !edge_sl651_ready(s));
    edge_sl651_disconnect(s);
    edge_sl651_tick(s, 8000, time);
    edge_sl651_command_committed(s, id, 8001, time);
    assert(!sent_size && !failures && commands == 1 && reports == 2 && edge_sl651_ready(s));
    assert(!edge_sl651_query(s, id, 0x37, NULL, 0, 8002, 100, time));

    edge_sl651_receive(s, input, n, 8003, time);
    edge_sl651_commit(s, token, 8003, time);
    assert(edge_sl651_query(s, id, 0x37, NULL, 0, 8004, 100, time));
    sent_size = 0;
    n = upstream(input, 0x37, 0x17, 3);
    edge_sl651_receive(s, input, n, 8005, time);
    edge_sl651_disconnect(s);
    edge_sl651_commit(s, token, 8006, time);
    edge_sl651_tick(s, 9000, time);
    assert(failures == 1 && commands == 1 && !sent_size && edge_sl651_ready(s));
    edge_sl651_destroy(s);
}
typedef struct {
    edge_sl651_report_result outcome;
    uint8_t acquisition[16], packet[16];
    uint64_t token;
    unsigned attempts;
} submission;

static edge_sl651_report_result attempt(void *context, uint64_t value, const edge_sl651_frame *frame) {
    submission *state = context;
    if (state->token == value) {
        assert(!memcmp(state->acquisition, frame->acquisition_id, 16));
        assert(!memcmp(state->packet, frame->packet_id, 16));
    } else {
        state->token = value;
        memcpy(state->acquisition, frame->acquisition_id, 16);
        memcpy(state->packet, frame->packet_id, 16);
    }
    ++state->attempts;
    return state->outcome;
}

static void test_rejected_query(void) {
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    const uint8_t id[16] = {9};
    edge_sl651_callbacks cb = callbacks;
    cb.report = attempt;
    submission state = {.outcome = EDGE_SL651_REPORT_INVALID};
    edge_sl651_session *s = edge_sl651_create(3, station, cb, &state);
    uint8_t input[64], body[10] = {0, 1, 0x24, 1, 2, 3, 4, 5, 0x1F, 0x34};
    size_t n = upstream(input, 0x31, 3, 1);
    edge_sl651_receive(s, input, n, 1000, time);
    assert(edge_sl651_ready(s) && edge_sl651_query(s, id, 0x32, NULL, 0, 1001, 100, time));
    sent_size = commands = failures = 0;
    state.outcome = EDGE_SL651_REPORT_RETRY;
    n = packet(input, 2, 1, 0x17, body, 8);
    edge_sl651_receive(s, input, n, 1002, time);
    n = packet(input, 2, 2, 3, body + 8, 2);
    edge_sl651_receive(s, input, n, 1003, time);
    assert(!edge_sl651_ready(s) && !memcmp(id, state.acquisition, 16));
    uint64_t retry = edge_sl651_deadline(s);
    assert(retry > 1003 && retry < UINT64_MAX);
    edge_sl651_tick(s, retry - 1, time);
    assert(state.attempts == 2 && !commands && !failures && !sent_size);
    state.outcome = EDGE_SL651_REPORT_INVALID;
    edge_sl651_tick(s, retry, time);
    assert(state.attempts == 3 && failures == 1 && !commands && !sent_size);
    assert(edge_sl651_ready(s) && edge_sl651_deadline(s) == UINT64_MAX);
    assert(!edge_sl651_query(s, id, 0x32, NULL, 0, retry, 100, time));
    /* Corrected retransmission has the same first packet and serial. */
    body[8] = 0x12;
    state.outcome = EDGE_SL651_REPORT_QUEUED;
    n = packet(input, 2, 1, 0x17, body, 8);
    edge_sl651_receive(s, input, n, retry + 1, time);
    assert(state.attempts == 3 && !sent_size);
    n = packet(input, 2, 2, 3, body + 8, 2);
    edge_sl651_receive(s, input, n, retry + 2, time);
    assert(state.attempts == 4 && !sent_size);
    edge_sl651_commit(s, state.token, retry + 3, time);
    assert(sent_size == 28 && sent[sent_size - 3] == 4 && failures == 1 && !commands);
    edge_sl651_destroy(s);
}

static void test_shared_rejection(void) {
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    const uint8_t id[16] = {8};
    edge_sl651_callbacks cb = callbacks;
    cb.report = attempt;
    submission a = {.outcome = EDGE_SL651_REPORT_QUEUED};
    submission b = {.outcome = EDGE_SL651_REPORT_INVALID};
    edge_sl651_session *left = edge_sl651_create(2, station, cb, &a);
    edge_sl651_session *right = edge_sl651_create(2, station, cb, &b);
    edge_sl651_share(right, left);
    uint8_t input[64];
    size_t n = upstream(input, 0x32, 3, 1);
    edge_sl651_receive(left, input, n, 1000, time);
    edge_sl651_receive(right, input, n, 1000, time);
    edge_sl651_commit(left, a.token, 1001, time);
    assert(edge_sl651_query(left, id, 0x37, NULL, 0, 1002, 100, time));
    sent_size = commands = failures = 0;
    n = upstream(input, 0x37, 0x17, 2);
    n += upstream(input + n, 0x32, 3, 3);
    edge_sl651_receive(right, input, n, 1003, time);
    edge_sl651_receive(left, input, n, 1003, time);
    uint64_t old = a.token;
    assert(a.attempts == 2 && b.attempts == 2 && !sent_size);
    b.outcome = EDGE_SL651_REPORT_QUEUED;
    edge_sl651_commit(left, old, 1004, time);
    assert(!sent_size && failures == 1 && !commands);
    assert(a.attempts == 3 && b.attempts == 3 && old != a.token);
    edge_sl651_commit(left, old, 1005, time);
    edge_sl651_commit(right, b.token, 1006, time);
    assert(!sent_size && !edge_sl651_ready(left) && !edge_sl651_ready(right));
    edge_sl651_commit(left, a.token, 1007, time);
    assert(sent_size == 25 && sent[15] == 3 && sent[22] == 4);
    assert(edge_sl651_ready(left) && edge_sl651_ready(right));
    edge_sl651_destroy(left);
    edge_sl651_destroy(right);
}
int main(void) {
    test_control_request_classification();
    test_missing_packets_and_timeout();
    test_disconnected_query();
    test_rejected_query();
    test_shared_rejection();
    const uint8_t station[5] = {0, 0, 0, 0, 1}, time[6] = {0x24, 1, 2, 3, 4, 5};
    for (unsigned mode = 1; mode <= 4; ++mode) {
        reports = commands = 0;
        sent_size = 0;
        edge_sl651_session *s = edge_sl651_create(mode, station, callbacks, NULL);
        assert(s);
        uint8_t input[64];
        size_t n = upstream(input, 0x32, 3, 1);
        edge_sl651_receive(s, input, 5, 1000, time);
        assert(reports == 0);
        edge_sl651_receive(s, input + 5, n - 5, 1000, time);
        assert(reports == 1 && sent_size == 0);
        edge_sl651_commit(s, token, 1000, time);
        assert((sent_size != 0) == (mode == 2));
        if (sent_size)
            assert(sent[sent_size - 3] == 4 && sent[15] == 1);
        uint8_t id[16] = {1};
        bool queried = edge_sl651_query(s, id, 0x37, NULL, 0, 2000, 3000, time);
        assert(queried == (mode != 1));
        if (queried) {
            size_t serial = mode == 3 ? 17 : 14;
            assert(sent[serial] == 0 && sent[serial + 1] == 0 && sent[sent_size - 3] == 5);
            n = upstream(input, 0x37, 0x17, 2);
            edge_sl651_receive(s, input, n, 2001, time);
            edge_sl651_commit(s, token, 2001, time);
            assert(!commands && sent[sent_size - 3] == 6);
            edge_sl651_tick(s, 5001, time);
            assert(sent[sent_size - 3] == 6);
            n = upstream(input, 0x37, 3, 3);
            edge_sl651_receive(s, input, n, 2002, time);
            edge_sl651_commit(s, token, 2002, time);
            assert(commands == 1 && sent[sent_size - 3] == 6);
            edge_sl651_command_committed(s, id, 2002, time);
            assert(sent[sent_size - 3] == 4);
        }
        edge_sl651_destroy(s);
    }
    uint8_t body[] = {0,    1,    0x24, 1,    2,    3,    4,    5,   0x50,
                      0x18, 0xAB, 0x12, 0xFF, 0xAB, 0x12, 0x12, 0x34};
    uint8_t guide[] = {0xAB, 0x12};
    const uint8_t *value;
    size_t size;
    assert(edge_sl651_field(body, sizeof(body), false, 0, guide, 2, 2, &value, &size));
    assert(value == body + 15 && size == 2);
    assert(edge_sl651_field(body, sizeof(body), true, 2, NULL, 0, 6, &value, &size));
    assert(value == body + 2 && size == 6);
    assert(!edge_sl651_field(body, sizeof(body), true, 16, NULL, 0, 2, &value, &size));
    double number;
    uint8_t negative[] = {0xFF, 0x12, 0x34};
    assert(edge_sl651_bcd(negative, 3, 2, &number));
    assert(number == -12.34);
    puts("SL651 mode and element tests passed");
    return 0;
}
