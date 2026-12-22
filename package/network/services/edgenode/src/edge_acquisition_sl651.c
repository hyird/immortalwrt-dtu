#define _GNU_SOURCE

#include "edge_acquisition_driver.h"
#include "edge_acquisition_events.h"
#include "edge_acquisition_ipc.h"
#include "edge_protocol.h"
#include "edge_sl651.h"
#include "edge_util.h"
#include "log.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { SL651_VALUE_PARTS_MAX = 128, SL651_PARTS_MAX = 256 };

/* Normally a frame leaves in one write. A blocked link may already have
 * multiple station receipts in flight; preserve their ACK order. */
typedef struct sl651_tx {
    struct sl651_tx *next;
    edge_acquisition_device *sender;
    uint64_t deadline;
    uint8_t acquisition_id[16], packet_id[16];
    size_t size, offset;
    uint8_t bytes[];
} sl651_tx;

struct edge_acquisition_sl651_state {
    edge_sl651_session *session;
    edge_acquisition_sl651_state *owner;
    sl651_tx *tx, *tx_last;
    size_t tx_bytes;
    bool tx_failed;
    uint8_t station[5];
    bool transmitter, query_active, command_pending;
    uint8_t command_id[16];
    pb_bytes_array_t *request;
    uint64_t token;
    uint64_t result_deadline;
    unsigned result_backoff;
    bool report_raw, report_has_request;
    uint32_t parts;
    bool committed[SL651_PARTS_MAX];
    uint8_t record_ids[SL651_PARTS_MAX][16];
    iot_edge_v1_CommandResult result;
    bool result_pending;
};

static int sl651_timezone(const edge_acquisition_device *device) {
    const char *zone = device->config->timezone;
    unsigned hours = 8, minutes = 0;
    if (strlen(zone) != 6 || (zone[0] != '+' && zone[0] != '-') ||
        sscanf(zone + 1, "%2u:%2u", &hours, &minutes) != 2 || hours > 23 || minutes > 59)
        return 8 * 3600;
    return (zone[0] == '-' ? -1 : 1) * (int)(hours * 3600 + minutes * 60);
}

static void edge_acq_sl651_time(void *context, uint8_t output[6]) {
    edge_acquisition_device *device = context;
    time_t now = (time_t)(edge_realtime_ms() / 1000 + sl651_timezone(device));
    struct tm local;
    gmtime_r(&now, &local);
    unsigned values[6] = {(unsigned)(local.tm_year + 1900) % 100,
                          (unsigned)local.tm_mon + 1,
                          (unsigned)local.tm_mday,
                          (unsigned)local.tm_hour,
                          (unsigned)local.tm_min,
                          (unsigned)local.tm_sec};
    for (size_t i = 0; i < 6; ++i)
        output[i] = (uint8_t)((values[i] / 10) * 16 + values[i] % 10);
}

static int64_t sl651_observed(edge_acquisition_device *device, const uint8_t *body) {
    unsigned values[6];
    for (size_t i = 0; i < 6; ++i)
        values[i] = (body[i + 2] >> 4U) * 10U + (body[i + 2] & 15U);
    struct tm local = {.tm_year = (int)values[0] + 100,
                       .tm_mon = (int)values[1] - 1,
                       .tm_mday = (int)values[2],
                       .tm_hour = (int)values[3],
                       .tm_min = (int)values[4],
                       .tm_sec = (int)values[5]};
    return ((int64_t)timegm(&local) - sl651_timezone(device)) * 1000;
}

static pb_bytes_array_t *sl651_copy_bytes(const uint8_t *bytes, size_t size) {
    pb_bytes_array_t *copy = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(size));
    if (copy)
        edge_protocol_set_bytes(copy, size, bytes, size);
    return copy;
}

static void sl651_tx_pop(edge_acquisition_sl651_state *owner) {
    sl651_tx *tx = owner->tx;
    owner->tx = tx->next;
    if (!owner->tx)
        owner->tx_last = NULL;
    owner->tx_bytes -= sizeof(*tx) + tx->size;
    free(tx);
}

static void sl651_tx_reset(edge_acquisition_sl651_state *sl) {
    while (sl->tx)
        sl651_tx_pop(sl);
    sl->tx_failed = false;
}

static ssize_t sl651_write(edge_acquisition_device *device, const uint8_t *bytes, size_t size) {
    const bool serial = device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL;
    ssize_t n = serial ? write(device->link->fd, bytes, size)
                       : send(device->link->fd, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return 0;
    if (n <= 0)
        return -1;
    edge_acq_debug_packet(device, NULL, "TX", bytes, (size_t)n, true, false);
    if (serial)
        edge_acq_serial_observe(device->owner, device->endpoint->serial.channel,
                                &device->endpoint->serial, "TX", bytes, (size_t)n);
    return n;
}

static bool edge_acq_sl651_send(void *context, const uint8_t *bytes, size_t size,
                const uint8_t acquisition_id[16], const uint8_t *reply_to_packet_id) {
    edge_acquisition_device *device = context;
    edge_acquisition_sl651_state *sl = device->sl651;
    const bool control_request = sl->command_pending &&
        reply_to_packet_id == NULL &&
        memcmp(acquisition_id, sl->command_id, 16U) == 0 &&
        edge_sl651_is_control_request(bytes, size);
    if (control_request && device->runtime.southbound_write_started)
        return false; /* Never retransmit an already-started control request. */

    if (size >= 17 && size <= 4096 && (bytes[11] & 0x80U) && bytes[size - 3] == 0x05) {
        pb_bytes_array_t *request = sl651_copy_bytes(bytes, size);
        if (!request) return false;
        free(sl->request);
        sl->request = request;
    }
    if (edge_acq_serial_paused(device)) return false;
    memcpy(device->acquisition_id, acquisition_id, 16);
    if (reply_to_packet_id) memcpy(device->received_packet_id, reply_to_packet_id, 16);
    else memset(device->received_packet_id, 0, 16);
    if (!sl->transmitter)
        return true;
    if (device->link->fd < 0)
        return false;
    edge_acquisition_sl651_state *owner = sl->owner;
    if (owner->tx_failed || (owner->tx && control_request))
        return false;
    if (control_request && !command_first_write_is_valid(device))
        return false;
    ssize_t n = owner->tx ? 0 : sl651_write(device, bytes, size);
    if (n < 0) {
        owner->tx_failed = true;
        return false;
    }
    if (control_request) {
        /* Never queue an unstarted write past the admission clock check. */
        if (!n)
            return false;
        device->runtime.southbound_write_started = true;
        memcpy(device->southbound_command_id, sl->command_id, 16U);
        device->southbound_command_id_valid = true;
    }
    if ((size_t)n == size)
        return true;
    size -= (size_t)n;
    const size_t storage = sizeof(sl651_tx) + size;
    if (storage + owner->tx_bytes > 2U * EDGE_SL651_FRAME_MAX)
        return false;
    sl651_tx *tx = malloc(storage);
    if (!tx) {
        owner->tx_failed = n > 0;
        return false;
    }
    tx->next = NULL;
    tx->sender = device;
    tx->deadline = edge_monotonic_ms() + EDGE_IO_TIMEOUT_MS;
    tx->size = size;
    tx->offset = 0;
    memcpy(tx->bytes, bytes + n, size);
    memcpy(tx->acquisition_id, acquisition_id, 16);
    memcpy(tx->packet_id, device->received_packet_id, 16);
    if (owner->tx_last)
        owner->tx_last->next = tx;
    else
        owner->tx = tx;
    owner->tx_last = tx;
    owner->tx_bytes += storage;
    return true;
}

static void edge_acq_sl651_trace(void *context, const uint8_t *bytes, size_t size,
                 uint8_t packet_id[16], uint8_t acquisition_id[16]) {
    edge_acquisition_device *device = context;
    static const uint8_t empty[16] = {0};
    if (!memcmp(acquisition_id, empty, 16)) record_id((uint64_t)edge_realtime_ms(), acquisition_id);
    memcpy(device->acquisition_id, acquisition_id, 16);
    record_id((uint64_t)edge_realtime_ms(), packet_id);
    memcpy(device->received_packet_id, packet_id, 16);
    edge_acq_debug_packet(device, packet_id, "RX", bytes, size, true, false);
}

static bool sl651_value(const iot_edge_v1_Sl651ElementConfig *element, const uint8_t *bytes,
                        size_t size, iot_edge_v1_ScalarValue *value) {
    if (!strcmp(element->encoding, "BCD")) {
        double decoded;
        if (!edge_sl651_bcd(bytes, size, element->digits, &decoded))
            return false;
        scalar_double(value, decoded);
        return true;
    }
    value->kind = iot_edge_v1_ValueKind_VALUE_STRING;
    value->which_value = iot_edge_v1_ScalarValue_string_value_tag;
    char *text = value->value.string_value;
    if (!strcmp(element->encoding, "TIME_YYMMDDHHMMSS")) {
        if (size != 5 && size != 6)
            return false;
        for (size_t i = 0; i < size; ++i)
            if ((bytes[i] & 15) > 9 || (bytes[i] >> 4) > 9)
                return false;
        snprintf(text, sizeof(value->value.string_value), "20%02X-%02X-%02XT%02X:%02X:%02X",
                 bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], size == 6 ? bytes[5] : 0);
        return true;
    }
    if (size * 2 >= sizeof(value->value.string_value)) {
        if (strcmp(element->encoding, "HEX") || size > sizeof(value->value.bytes_value.bytes))
            return false;
        value->kind = iot_edge_v1_ValueKind_VALUE_BYTES;
        value->which_value = iot_edge_v1_ScalarValue_bytes_value_tag;
        value->value.bytes_value.size = (pb_size_t)size;
        memcpy(value->value.bytes_value.bytes, bytes, size);
        return true;
    }
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < size; ++i) {
        text[i * 2] = hex[bytes[i] >> 4];
        text[i * 2 + 1] = hex[bytes[i] & 15];
    }
    text[size * 2] = 0;
    return true;
}

static void edge_acq_sl651_diagnostic(void *context, edge_sl651_fault_reason reason) {
    edge_acquisition_device *device = context;
    edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                         (unsigned)device->config->protocol,
                         reason == EDGE_SL651_FAULT_FRAME ? EDGE_LOCAL_FAULT_SL651_FRAME :
                         reason == EDGE_SL651_FAULT_OVERFLOW ? EDGE_LOCAL_FAULT_SL651_BUFFER :
                         EDGE_LOCAL_FAULT_SL651_REPORT, (unsigned)reason);
}

/* One submission attempt owns the decoded values and the raw-part workspace.
 * Only the token, mode, record IDs and commit state survive a retry. */
typedef struct {
    edge_acquisition_device *device;
    const edge_sl651_frame *frame;
    iot_edge_v1_TelemetryRecord record;
    iot_edge_v1_TelemetryValue *values;
    size_t count, value_parts, frame_count;
    uint16_t ends[SL651_PARTS_MAX]; /* Exclusive indices within values or raw frames. */
    pb_bytes_array_t **scratch;
    pb_bytes_array_t *request;
    edge_local_report_result result;
} sl651_report;

static void sl651_release_values(sl651_report *report) {
    for (size_t i = 0; i < report->count; ++i)
        free(report->values[i].encoded_value);
    free(report->values);
    report->values = NULL;
    report->count = 0;
}

static bool sl651_report_values(sl651_report *report, size_t frames) {
    edge_acquisition_device *device = report->device;
    const edge_sl651_frame *frame = report->frame;
    const bool raw = device->sl651->report_raw;
    if (raw && !edge_acq_gateway_enabled(device->owner))
        return true;

    /* Response elements take precedence, including when none of them decode. */
    size_t matches[2] = {0}, guide[2] = {8, 8};
    for (size_t i = 0; i < device->point_count; ++i) {
        const iot_edge_v1_Sl651ElementConfig *element = &device->points[i].item->item.sl651_element;
        if (strcmp(report->record.function_code, element->function_code))
            continue;
        const size_t group = element->response_element;
        ++matches[group];
        if (element->fixed_position && element->length &&
            element->byte_offset <= frame->body_size &&
            element->length <= frame->body_size - element->byte_offset &&
            guide[group] < element->byte_offset + element->length)
            guide[group] = element->byte_offset + element->length;
    }
    const size_t response = matches[1] != 0;
    const size_t derived = raw ? 0 : edge_derived_count(device->derived);
    const size_t capacity = matches[response] + derived;
    if (capacity) {
        report->values = calloc(capacity, sizeof(*report->values));
        if (!report->values)
            return false;
    }
    size_t binary_size = 0;
    for (size_t i = 0; matches[response] && i < device->point_count; ++i) {
        const iot_edge_v1_Sl651ElementConfig *element = &device->points[i].item->item.sl651_element;
        if (element->response_element != response ||
            strcmp(report->record.function_code, element->function_code))
            continue;
        --matches[response];
        const uint8_t *bytes;
        size_t size;
        if (!edge_sl651_field(frame->body, frame->body_size, element->fixed_position,
                              element->fixed_position ? element->byte_offset : guide[response],
                              element->guide.bytes, element->guide.size, element->length, &bytes, &size))
            continue;
        const bool binary = !strcmp(element->encoding, "JPEG") ||
            (size > 63 && (!strcmp(element->encoding, "HEX") || !strcmp(element->encoding, "DICT")));
        if (raw && binary)
            continue;
        iot_edge_v1_TelemetryValue *value = &report->values[report->count];
        edge_copy_text(value->element_id, sizeof(value->element_id), element->element_id);
        if (binary) {
            if (size <= 8192 && size <= EDGE_SL651_BODY_MAX - binary_size) {
                value->encoded_value = sl651_copy_bytes(bytes, size);
                if (!value->encoded_value)
                    return false;
                edge_copy_text(value->encoding, sizeof(value->encoding), element->encoding);
                binary_size += size;
            }
        } else {
            value->has_value = sl651_value(element, bytes, size, &value->value);
        }
        if (!value->has_value && !value->encoded_value) {
            if (raw) {
                edge_acq_publish_gateway_value(device, value, report->record.observed_at_ms);
                memset(value, 0, sizeof(*value));
                continue;
            }
            edge_copy_text(device->last_error, sizeof(device->last_error),
                           "SL651 value exceeds telemetry encoding or is invalid");
            report->result = EDGE_LOCAL_REPORT_INVALID;
            return false;
        }
        edge_copy_text(value->name, sizeof(value->name), element->name);
        edge_copy_text(value->unit, sizeof(value->unit), element->unit);
        ++report->count;
    }

    /* Debug sees the parsed values before sample times and gateway publication. */
    const uint8_t *packet = frames ? edge_sl651_report_packet_id(device->sl651->session, frames - 1)
                                   : frame->packet_id;
    if (packet)
        for (size_t i = 0; i < report->count; ++i)
            edge_acq_publish_debug_value(device, packet, &report->values[i]);
    for (size_t i = 0; i < report->count; ++i) {
        report->values[i].sample_time_ms = report->record.observed_at_ms;
        edge_acq_publish_gateway_value(device, &report->values[i], report->record.observed_at_ms);
    }
    (void)edge_acq_update_derived(device, report->values, report->count, edge_realtime_ms());
    if (raw) {
        sl651_release_values(report);
    } else if (derived) {
        edge_derived_values(device->derived, report->values + report->count);
        report->count += derived;
    }
    return true;
}

static size_t sl651_bytes_space(size_t size) {
    const size_t alignment = _Alignof(pb_bytes_array_t);
    return (PB_BYTES_ARRAY_T_ALLOCSIZE(size) + alignment - 1) / alignment * alignment;
}

/* Preflight every part before enqueueing. IPC encodes synchronously, so only
 * the largest raw part needs storage for its pointer tables and nanopb bytes. */
static bool sl651_report_plan(sl651_report *report) {
    edge_acquisition_sl651_state *sl = report->device->sl651;
    const size_t frames = edge_sl651_report_frame_count(sl->session);
    if (!sl651_report_values(report, frames))
        return false;

    report->result = EDGE_LOCAL_REPORT_FRAME_LIMIT;
    size_t parts = 0, bytes = 0, items = 0;
    for (size_t i = 0; i < report->count; ++i) {
        const pb_bytes_array_t *binary = report->values[i].encoded_value;
        const size_t estimate = 512 + (binary ? binary->size : 0);
        if (!items || items == 8 || bytes + estimate > 12288) {
            if (parts == SL651_VALUE_PARTS_MAX)
                return false;
            ++parts;
            bytes = items = 0;
        }
        ++items;
        bytes += estimate;
        report->ends[parts - 1] = (uint16_t)(i + 1);
    }
    report->value_parts = parts;
    report->frame_count = frames;
    if (!frames) {
        report->result = EDGE_LOCAL_REPORT_EMPTY;
        return false;
    }
    if (sl->report_has_request)
        report->request = sl->request;
    size_t space = 0, largest = 0;
    for (size_t i = 0; i < frames; ++i) {
        const uint8_t *data;
        size_t size;
        if (!edge_sl651_report_frame(sl->session, i, &data, &size)) {
            report->result = EDGE_LOCAL_REPORT_INVALID;
            return false;
        }
        const size_t estimate = size + 32 + (!i && report->request ? report->request->size : 0);
        if (!i || bytes + estimate > 12000) {
            if (parts == SL651_PARTS_MAX)
                return false;
            ++parts;
            bytes = space = 0;
        }
        bytes += estimate;
        space += (sl->report_raw ? 3U : 2U) * sizeof(*report->scratch) +
                 sl651_bytes_space(size) + sl651_bytes_space(16);
        if (space > largest)
            largest = space;
        report->ends[parts - 1] = (uint16_t)(i + 1);
    }
    report->record.part_count = (uint32_t)parts;
    report->result = EDGE_LOCAL_REPORT_ALLOCATION;
    report->scratch = malloc(largest);
    return report->scratch != NULL;
}

static pb_bytes_array_t *sl651_pack(uint8_t **cursor, const uint8_t *bytes, size_t size) {
    pb_bytes_array_t *field = (void *)*cursor;
    edge_protocol_set_bytes(field, size, bytes, size);
    *cursor += sl651_bytes_space(size);
    return field;
}

static bool sl651_raw_part(sl651_report *report, size_t first, size_t count) {
    edge_acquisition_sl651_state *sl = report->device->sl651;
    iot_edge_v1_TelemetryRecord *record = &report->record;
    static pb_bytes_array_t empty_request = {0};
    record->values = NULL;
    record->values_count = 0;
    record->raw_payloads = report->scratch;
    record->raw_packet_ids = record->raw_payloads + count;
    record->raw_payloads_count = record->raw_packet_ids_count = (pb_size_t)count;
    pb_bytes_array_t **end = record->raw_packet_ids + count;
    if (sl->report_raw) {
        record->raw_requests = end;
        record->raw_requests_count = (pb_size_t)count;
        end += count;
    }
    uint8_t *cursor = (void *)end;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *bytes;
        size_t size;
        if (!edge_sl651_report_frame(sl->session, first + i, &bytes, &size))
            return false;
        record->raw_payloads[i] = sl651_pack(&cursor, bytes, size);
        const uint8_t *id = edge_sl651_report_packet_id(sl->session, first + i);
        record->raw_packet_ids[i] = sl651_pack(&cursor, id, 16);
        if (sl->report_raw)
            record->raw_requests[i] = first + i == 0 && report->request
                ? report->request : &empty_request;
    }
    return true;
}

static void sl651_report_enqueue(sl651_report *report, uint64_t token) {
    edge_acquisition_device *device = report->device;
    edge_acquisition_sl651_state *sl = device->sl651;
    iot_edge_v1_TelemetryRecord *record = &report->record;
    if (!sl->parts) {
        sl->parts = record->part_count;
        memset(sl->committed, 0, sl->parts * sizeof(sl->committed[0]));
        for (size_t i = 0; i < sl->parts; ++i)
            record_id((uint64_t)edge_realtime_ms(), sl->record_ids[i]);
    }
    device->observed_at_ms = record->observed_at_ms;
    device->last_activity_at_ms = edge_realtime_ms();
    edge_protocol_set_id(&record->report_id, report->frame->acquisition_id);
    edge_protocol_set_id(&record->device_id, device->config->device_id.bytes);
    edge_protocol_set_id(&record->endpoint_id, device->config->endpoint_id.bytes);
    record->protocol = iot_edge_v1_Protocol_PROTOCOL_SL651;
    if (sl->report_raw) {
        record->configuration_sha256.size = 32U;
        memcpy(record->configuration_sha256.bytes, device->configuration_digest, 32U);
    }
    edge_copy_text(record->direction, sizeof(record->direction), "UP");
    report->result = EDGE_LOCAL_REPORT_QUEUED;
    for (uint32_t part = 0; part < record->part_count; ++part) {
        if (sl->committed[part])
            continue;
        record->part_index = part;
        edge_protocol_set_id(&record->record_id, sl->record_ids[part]);
        const size_t first = !part || part == report->value_parts ? 0 : report->ends[part - 1];
        const size_t count = report->ends[part] - first;
        if (part < report->value_parts) {
            record->values = report->values + first;
            record->values_count = (pb_size_t)count;
        } else if (!sl651_raw_part(report, first, count)) {
            report->result = EDGE_LOCAL_REPORT_INVALID;
            return;
        }
        const edge_local_report_result result = edge_acq_ipc_sl651(device, record, token, part);
        if (result != EDGE_LOCAL_REPORT_QUEUED) {
            report->result = result;
            return;
        }
    }
}

static edge_sl651_report_result edge_acq_sl651_report(void *context, uint64_t token,
                                                       const edge_sl651_frame *frame) {
    edge_acquisition_device *device = context;
    edge_acquisition_sl651_state *sl = device->sl651;
    if (sl->token != token) {
        sl->token = token;
        sl->parts = 0;
        sl->report_raw = device->raw_telemetry;
        sl->report_has_request = sl->report_raw && sl->query_active &&
            !memcmp(sl->command_id, frame->acquisition_id, 16U);
    }
    sl651_report report = {.device = device, .frame = frame, .result = EDGE_LOCAL_REPORT_ALLOCATION};
    report.record.observed_at_ms = sl651_observed(device, frame->body);
    snprintf(report.record.function_code, sizeof(report.record.function_code), "%02X", frame->function);
    if (sl651_report_plan(&report))
        sl651_report_enqueue(&report, token);
    free(report.scratch);
    sl651_release_values(&report);
    if (report.result == EDGE_LOCAL_REPORT_QUEUED) {
        memcpy(device->acquisition_id, frame->acquisition_id, 16);
        edge_acq_finish_debug_acquisition(device, EDGE_IO_OK);
    }
    edge_acq_log_report_result(device, report.result, report.frame_count);
    if (report.result == EDGE_LOCAL_REPORT_QUEUED)
        return EDGE_SL651_REPORT_QUEUED;
    if (report.result == EDGE_LOCAL_REPORT_ALLOCATION || report.result == EDGE_LOCAL_REPORT_ENQUEUE)
        return EDGE_SL651_REPORT_RETRY;
    return EDGE_SL651_REPORT_INVALID;
}

static void edge_acq_sl651_command_result(void *context, const uint8_t id[16], bool success,
                          const char *reason) {
    edge_acquisition_device *device = context;
    edge_acquisition_sl651_state *sl = device->sl651;
    sl->result = (iot_edge_v1_CommandResult)iot_edge_v1_CommandResult_init_zero;
    edge_protocol_set_id(&sl->result.command_id, id);
    edge_protocol_set_id(&sl->result.device_id, device->config->device_id.bytes);
    sl->result.state = success ? iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED
                               : iot_edge_v1_CommandState_COMMAND_STATE_FAILED;
    device->runtime.write_ack_received = success;
    sl->result.write_ack_missing =
        device->runtime.southbound_write_started && !device->runtime.write_ack_received;
    sl->result.completed_at_ms = edge_realtime_ms();
    edge_copy_text(sl->result.message, sizeof(sl->result.message), reason);
    if (!success)
        edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                             (unsigned)device->config->protocol,
                             EDGE_LOCAL_FAULT_COMMAND,
                             (device->runtime.southbound_write_started ? 2U : 0U) |
                             (device->runtime.write_ack_received ? 1U : 0U));
    if (!success) {
        size_t count;
        edge_acquisition_device *devices = edge_acq_devices(device->owner, &count);
        for (size_t i = 0; i < count; ++i) {
            edge_acquisition_device *other = &devices[i];
            if (other->sl651 && other->link == device->link &&
                !memcmp(other->sl651->station, sl->station, 5))
                edge_sl651_quarantine(other->sl651->session);
        }
    }
    sl->result_pending = true;
    sl->result_backoff = 100;
    sl->result_deadline = edge_monotonic_ms() + sl->result_backoff;
    edge_acq_report_command(device, &sl->result);
}

static void sl651_link_failed(edge_acquisition_device *device) {
    edge_acquisition_sl651_state *owner = device->sl651->owner;
    sl651_tx_reset(owner);
    close_fd(&device->link->fd);
    edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                         (unsigned)device->config->protocol, EDGE_LOCAL_FAULT_NETWORK, 4U);
    size_t count;
    edge_acquisition_device *devices = edge_acq_devices(device->owner, &count);
    for (size_t i = 0; i < count; ++i)
        if (devices[i].sl651 && devices[i].link == device->link)
            edge_sl651_disconnect(devices[i].sl651->session);
}

uint64_t edge_acq_sl651_deadline(const edge_acquisition_device *device) {
    const edge_acquisition_sl651_state *sl = device->sl651;
    if (sl->tx_failed)
        return 0;
    uint64_t next = edge_sl651_deadline(sl->session);
    if (sl->tx && sl->tx->deadline < next)
        next = sl->tx->deadline;
    if (sl->result_pending && sl->result_deadline < next)
        next = sl->result_deadline;
    return next;
}

short edge_acq_sl651_events(const edge_acquisition_device *device) {
    const edge_acquisition_sl651_state *sl = device->sl651;
    if (sl != sl->owner || sl->tx_failed || edge_acq_serial_paused(device))
        return 0;
    if (sl->tx)
        return POLLOUT;
    size_t count;
    edge_acquisition_device *devices = edge_acq_devices(device->owner, &count);
    bool receive = device->owner->swap_state == EDGE_ACQ_RUNNING;
    for (size_t i = 0; i < count; ++i) {
        const edge_acquisition_sl651_state *other = devices[i].sl651;
        if (!other || devices[i].link != device->link)
            continue;
        if (!edge_sl651_ready(other->session))
            return 0;
        /* Draining must finish an admitted query but not start a new report. */
        if (device->owner->swap_state == EDGE_ACQ_DRAINING && other->query_active && !other->result_pending)
            receive = true;
    }
    return receive ? POLLIN : 0;
}

void edge_acq_sl651_ready(edge_acquisition_device *device, short revents, uint64_t now) {
    edge_acquisition_sl651_state *sl = device->sl651;
    if (device->link->fd < 0 || sl != sl->owner)
        return;
    if (sl->tx) {
        sl651_tx *tx = sl->tx;
        if (now >= tx->deadline || (revents & (POLLERR | POLLHUP | POLLNVAL))) {
            sl651_link_failed(device);
            return;
        }
        if (!(revents & POLLOUT))
            return;
        memcpy(tx->sender->acquisition_id, tx->acquisition_id, 16);
        memcpy(tx->sender->received_packet_id, tx->packet_id, 16);
        ssize_t n = sl651_write(tx->sender, tx->bytes + tx->offset, tx->size - tx->offset);
        if (n < 0) {
            sl651_link_failed(device);
            return;
        }
        tx->offset += (size_t)n;
        if (tx->offset == tx->size)
            sl651_tx_pop(sl);
        return;
    }
    if (!(revents & POLLIN)) {
        if (revents & (POLLERR | POLLHUP | POLLNVAL))
            sl651_link_failed(device);
        return;
    }
    if (device->owner->swap_state != EDGE_ACQ_RUNNING && !(edge_acq_sl651_events(device) & POLLIN))
        return;
    uint8_t bytes[4096], time[6];
    const bool serial = device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL;
    ssize_t n = serial ? read(device->link->fd, bytes, sizeof(bytes))
                       : recv(device->link->fd, bytes, sizeof(bytes), MSG_DONTWAIT);
    if (n < 0 && !(revents & (POLLERR | POLLHUP | POLLNVAL)) &&
        (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (n <= 0) {
        sl651_link_failed(device);
        return;
    }
    if (serial)
        edge_acq_serial_observe(device->owner, device->endpoint->serial.channel,
                                &device->endpoint->serial, "RX", bytes, (size_t)n);
    size_t count;
    edge_acquisition_device *devices = edge_acq_devices(device->owner, &count);
    for (size_t i = 0; i < count; ++i) {
        edge_acquisition_device *other = &devices[i];
        if (!other->sl651 || other->link != device->link)
            continue;
        bool first = true;
        for (size_t j = 0; j < i; ++j) {
            edge_acquisition_device *previous = &devices[j];
            if (previous->link == other->link && !memcmp(previous->platform_id, other->platform_id, 16)) first = false;
        }
        bool framed = (size_t)n >= 17 && bytes[0] == 0x7e && bytes[1] == 0x7e &&
            ((((size_t)bytes[11] & 15U) << 8U) + bytes[12] + 17U == (size_t)n);
        bool identified = false;
        if (framed) for (size_t j = 0; j < count; ++j) {
            const edge_acquisition_device *candidate = &devices[j];
            if (candidate->sl651 && candidate->link == other->link &&
                !memcmp(candidate->platform_id, other->platform_id, 16) &&
                !memcmp(candidate->sl651->station, bytes + 3, 5)) identified = true;
        }
        if (first && other->endpoint->debug_enabled && !identified)
            edge_acq_debug_packet(other, NULL, "RX", bytes, (size_t)n, false, false);
        edge_acq_sl651_time(other, time);
        edge_sl651_receive(other->sl651->session, bytes, (size_t)n, now, time);
    }
}

static bool sl651_encode(const iot_edge_v1_Sl651ElementConfig *element, const char *text,
                         uint8_t *out, size_t cap) {
    size_t length = element->length;
    if (!length || length > cap)
        return false;
    memset(out, 0, length);
    if (!strcmp(element->encoding, "BCD")) {
        if (element->digits > 7 || length > 31)
            return false;
        char *end;
        errno = 0;
        double number = strtod(text, &end);
        if (end == text || *end || errno || !isfinite(number))
            return false;
        bool negative = number < 0;
        size_t sign = negative ? 1 : 0;
        if (length <= sign)
            return false;
        char decimal[96];
        int count = snprintf(decimal, sizeof(decimal), "%.*f", (int)element->digits, fabs(number));
        if (count <= 0 || (size_t)count >= sizeof(decimal))
            return false;
        size_t digits = 0;
        for (int i = 0; i < count; ++i)
            if (decimal[i] != '.')
                decimal[digits++] = decimal[i];
        if (digits > (length - sign) * 2)
            return false;
        size_t padding = (length - sign) * 2 - digits;
        for (size_t i = 0; i < digits; ++i) {
            if (decimal[i] < '0' || decimal[i] > '9')
                return false;
            size_t position = padding + i;
            out[sign + position / 2] |= (uint8_t)((decimal[i] - '0') << (position % 2 ? 0 : 4));
        }
        if (negative)
            out[0] = 0xFF;
        return true;
    }
    size_t digits = strlen(text);
    if (!digits || digits > length * 2)
        return false;
    for (size_t i = 0; i < digits; ++i) {
        char ch = text[i];
        unsigned digit = ch >= '0' && ch <= '9'   ? (unsigned)(ch - '0')
                         : ch >= 'A' && ch <= 'F' ? (unsigned)(ch - 'A' + 10)
                         : ch >= 'a' && ch <= 'f' ? (unsigned)(ch - 'a' + 10)
                                                  : 16;
        if (digit > 15)
            return false;
        size_t position = length * 2 - digits + i;
        out[position / 2] |= (uint8_t)(digit << (position % 2 ? 0 : 4));
    }
    return true;
}

static bool passive_prepare(edge_acquisition *acquisition, edge_acquisition_device *device,
                            const edge_acq_command *input, edge_write_command *write,
                            char *error, size_t capacity) {
    (void)acquisition;
    (void)device;
    (void)write;
    const iot_edge_v1_CommandRequest *request = input->request;
    if (request->command_id.size != 16U || !request->values_count ||
        request->values_count > sizeof(request->values) / sizeof(request->values[0])) {
        edge_set_error(error, capacity, "SL651 command requires configured values");
        return false;
    }
    return true;
}

static bool passive_submit(edge_acquisition *acquisition, edge_acquisition_device *device,
                           const edge_acq_command *input, char *error, size_t error_size) {
    (void)acquisition;
    const iot_edge_v1_CommandRequest *request = input->request;
    if (!edge_device_runtime_claim_command_id(&device->runtime, request->command_id.bytes))
        return true;
    const uint64_t start_before_monotonic_ms = input->start_before_monotonic_ms;
    const uint64_t mapping_valid_until_monotonic_ms = input->mapping_valid_until_monotonic_ms;
    const uint32_t command_clock_generation = input->command_clock_generation;
    edge_acquisition_sl651_state *sl = device->sl651;
    if (sl->command_pending || sl->query_active) {
        edge_set_error(error, error_size, "SL651 station already has a pending command");
        return false;
    }
    uint8_t body[4087] = {0};
    bool occupied[4087] = {0};
    size_t size = 0;
    const iot_edge_v1_Sl651ElementConfig *elements[8] = {0};
    const char *function = NULL;
    for (pb_size_t i = 0; i < request->values_count; ++i) {
        const iot_edge_v1_CommandValue *value = &request->values[i];
        if (!value->has_expected ||
            value->expected.which_value != iot_edge_v1_ScalarValue_string_value_tag) {
            edge_set_error(error, error_size, "SL651 command requires a string expected value");
            return false;
        }
        for (size_t j = 0; j < device->point_count; ++j) {
            const iot_edge_v1_Sl651ElementConfig *element =
                &device->points[j].item->item.sl651_element;
            if (!strcmp(element->element_id, value->element_id) && element->writable &&
                !element->response_element) {
                if (elements[i]) {
                    edge_set_error(error, error_size, "ambiguous SL651 command element");
                    return false;
                }
                elements[i] = element;
            }
        }
        if (!elements[i] || (function && strcmp(function, elements[i]->function_code))) {
            edge_set_error(error, error_size, "SL651 command elements must share a writable function");
            return false;
        }
        function = elements[i]->function_code;
    }
    for (unsigned pass = 0; pass < 2; ++pass)
        for (pb_size_t i = 0; i < request->values_count; ++i) {
            const iot_edge_v1_Sl651ElementConfig *element = elements[i];
            if (element->fixed_position != (pass == 0))
                continue;
            size_t offset = size;
            if (element->fixed_position) {
                if (element->byte_offset < 8) {
                    edge_set_error(error, error_size, "SL651 fixed command overlaps serial/time");
                    return false;
                }
                offset = element->byte_offset - 8;
            } else {
                if (element->guide.size > sizeof(body) - size) {
                    edge_set_error(error, error_size, "SL651 command guide exceeds frame limit");
                    return false;
                }
                memcpy(body + size, element->guide.bytes, element->guide.size);
                offset += element->guide.size;
            }
            if (offset > sizeof(body) || element->length > sizeof(body) - offset ||
                !sl651_encode(element, request->values[i].expected.value.string_value,
                              body + offset, sizeof(body) - offset)) {
                edge_set_error(error, error_size, "invalid SL651 command value or length");
                return false;
            }
            for (size_t j = offset; j < offset + element->length; ++j) {
                if (occupied[j]) {
                    edge_set_error(error, error_size, "overlapping SL651 command elements");
                    return false;
                }
                occupied[j] = true;
            }
            if (size < offset + element->length)
                size = offset + element->length;
        }
    char *end;
    unsigned long code = strtoul(function, &end, 16);
    if (strlen(function) != 2 || *end || code > 255) {
        edge_set_error(error, error_size, "invalid SL651 command function code");
        return false;
    }
    size_t count;
    edge_acquisition_device *devices = edge_acq_devices(device->owner, &count);
    for (size_t i = 0; i < count; ++i) {
        edge_acquisition_device *other = &devices[i];
        if (other->sl651 && other->link == device->link &&
            !memcmp(other->sl651->station, sl->station, 5) && other->sl651->query_active) {
            edge_set_error(error, error_size, "SL651 physical station command is busy");
            return false;
        }
    }
    bool previous = sl->transmitter;
    sl->transmitter = true;
    uint8_t time[6];
    edge_acq_sl651_time(device, time);
    device->command_start_before_monotonic_ms = start_before_monotonic_ms;
    device->mapping_valid_until_monotonic_ms = mapping_valid_until_monotonic_ms;
    device->command_clock_generation = command_clock_generation;
    device->command_start_expired = false;
    device->runtime.southbound_write_started = false;
    device->runtime.write_ack_received = false;
    sl->command_pending = true;
    memcpy(sl->command_id, request->command_id.bytes, 16U);
    if (edge_monotonic_ms() == 0U ||
        edge_monotonic_ms() >= start_before_monotonic_ms ||
        !edge_sl651_query(sl->session, request->command_id.bytes, (uint8_t)code, body, size,
                          edge_monotonic_ms(), request->timeout_ms, time)) {
        sl->transmitter = previous;
        sl->command_pending = false;
        if (device->runtime.southbound_write_started) {
            edge_sl651_quarantine(sl->session);
            edge_set_error(error, error_size, "SL651 write may have started; result is uncertain and will not be resent");
        } else {
            edge_set_error(error, error_size, device->command_start_expired ||
                    edge_monotonic_ms() >= start_before_monotonic_ms
                ? "command start deadline expired before southbound write"
                : "SL651 command requires an online M2/M3/M4 station without a pending or "
                  "timed-out query");
        }
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        edge_acquisition_device *other = &devices[i];
        if (other != device && other->sl651 && other->link == device->link &&
            !memcmp(other->sl651->station, sl->station, 5))
            other->sl651->transmitter = false;
    }
    if (sl->owner->tx && sl->owner->tx->deadline > edge_sl651_deadline(sl->session))
        sl->owner->tx->deadline = edge_sl651_deadline(sl->session);
    sl->query_active = true;
    return true;
}

static bool passive_init(edge_acquisition_device *devices, size_t output, uint64_t now,
                         char *error, size_t error_size) {
    (void)now;
    edge_acquisition_device *runtime = &devices[output];
    const iot_edge_v1_DeviceConfig *device = runtime->config;
    const iot_edge_v1_EndpointConfig *endpoint = runtime->endpoint;
    uint8_t station[5];
    const char *code = device->device_code;
    const size_t size = strlen(code);
    if (size == 0U || size > 10U) {
        edge_set_error(error, error_size, "SL651 requires a BCD station address");
        return false;
    }
    char padded[11] = "0000000000";
    memcpy(padded + 10U - size, code, size);
    for (size_t i = 0U; i < 10U; ++i) {
        if (padded[i] < '0' || padded[i] > '9') {
            edge_set_error(error, error_size, "SL651 station address must be decimal");
            return false;
        }
    }
    for (size_t i = 0U; i < 5U; ++i)
        station[i] = (uint8_t)((padded[i * 2U] - '0') * 16 + padded[i * 2U + 1U] - '0');

    runtime->sl651 = calloc(1U, sizeof(*runtime->sl651));
    if (!runtime->sl651) {
        edge_set_error(error, error_size, "SL651 state allocation failed");
        return false;
    }
    const edge_sl651_callbacks callbacks = {
        edge_acq_sl651_send, edge_acq_sl651_report,
        edge_acq_sl651_command_result, edge_acq_sl651_trace,
        edge_acq_sl651_diagnostic, edge_acq_sl651_time,
    };
    runtime->sl651->session =
        edge_sl651_create(device->sl651_response_mode, station, callbacks, runtime);
    if (!runtime->sl651->session) {
        edge_set_error(error, error_size, "SL651 session allocation failed");
        return false;
    }
    memcpy(runtime->sl651->station, station, 5U);
    runtime->sl651->transmitter = true;
    runtime->sl651->owner = runtime->sl651;

    for (size_t i = 0U; i < output; ++i) {
        if (devices[i].link != runtime->link)
            continue;
        if (!devices[i].sl651 ||
            (endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL &&
             memcmp(&endpoint->serial, &devices[i].endpoint->serial,
                    sizeof(endpoint->serial)) != 0)) {
            edge_set_error(error, error_size,
                      "SL651 passive stream requires matching exclusive serial settings");
            return false;
        }
        runtime->sl651->owner = devices[i].sl651->owner;
        if (runtime->sl651->transmitter &&
            memcmp(devices[i].sl651->station, runtime->sl651->station, 5U) == 0) {
            const unsigned previous_mode = devices[i].config->sl651_response_mode;
            const unsigned current_mode = device->sl651_response_mode;
            if ((previous_mode ? previous_mode : 1U) != (current_mode ? current_mode : 1U)) {
                edge_set_error(error, error_size, "shared SL651 station response modes conflict");
                return false;
            }
            runtime->sl651->transmitter = false;
            edge_sl651_share(runtime->sl651->session, devices[i].sl651->session);
        }
    }
    return true;
}

static void passive_destroy(edge_acquisition_device *device) {
    edge_acquisition_sl651_state *sl = device->sl651;
    if (!sl) return;
    edge_sl651_destroy(sl->session);
    sl651_tx_reset(sl);
    free(sl->request);
    free(sl);
    device->sl651 = NULL;
}

static bool passive_pending(const edge_acquisition_device *device, bool taking_port) {
    const edge_acquisition_sl651_state *sl = device->sl651;
    (void)taking_port;
    return sl->query_active || sl->result_pending || sl->owner->tx ||
           !edge_sl651_ready(sl->session);
}

static void passive_reset(edge_acquisition_device *device) {
    sl651_tx_reset(device->sl651);
    edge_sl651_disconnect(device->sl651->session);
}

static void edge_acq_sl651_commit_command(edge_acquisition_device *device, const uint8_t id[16]) {
    if (!device || !device->sl651)
        return;
    edge_acquisition_sl651_state *sl = device->sl651;
    if (!sl->result_pending || memcmp(id, sl->result.command_id.bytes, 16U))
        return;
    uint8_t time[6];
    edge_acq_sl651_time(device, time);
    sl->result_pending = false;
    sl->query_active = false;
    sl->command_pending = false;
    edge_sl651_command_committed(sl->session, id, edge_monotonic_ms(), time);
}

static void edge_acq_sl651_commit_report(edge_acquisition_device *device, uint64_t token, uint32_t part) {
    if (!device || !device->sl651)
        return;
    edge_acquisition_sl651_state *sl = device->sl651;
    if (token != sl->token || part >= sl->parts)
        return;
    if (sl->committed[part])
        return;
    sl->committed[part] = true;
    for (uint32_t i = 0; i < sl->parts; ++i)
        if (!sl->committed[i])
            return;
    uint8_t time[6];
    edge_acq_sl651_time(device, time);
    edge_sl651_commit(sl->session, token, edge_monotonic_ms(), time);
}

static void passive_commit(edge_acquisition *acquisition, const uint8_t platform[16],
                           edge_acquisition_device *device, const edge_driver_receipt *receipt) {
    (void)acquisition;
    (void)platform;
    if (receipt->command)
        edge_acq_sl651_commit_command(device, receipt->id);
    else
        edge_acq_sl651_commit_report(device, receipt->token, receipt->part);
}

static edge_io_result passive_tick(edge_acquisition_device *device, uint64_t now) {
    edge_acquisition_sl651_state *sl = device->sl651;
    if (sl->tx_failed || (sl->tx && now >= sl->tx->deadline))
        sl651_link_failed(device);
    if (sl->result_pending && now >= sl->result_deadline) {
        edge_acq_report_command(device, &sl->result);
        sl->result_backoff = sl->result_backoff < 1500 ? 2 * sl->result_backoff : 3000;
        sl->result_deadline = now + sl->result_backoff;
    }
    if (now >= edge_sl651_deadline(sl->session)) {
        uint8_t time[6];
        edge_acq_sl651_time(device, time);
        edge_sl651_tick(sl->session, now, time);
    }
    return device->last_io_result;
}

const edge_driver_ops edge_passive_driver = {
    .init = passive_init, .destroy = passive_destroy, .reset = passive_reset,
    .connected = edge_driver_stream_connected, .pending = passive_pending,
    .tick = passive_tick, .prepare = passive_prepare, .submit = passive_submit,
    .commit = passive_commit,
};
