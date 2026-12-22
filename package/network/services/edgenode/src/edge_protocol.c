#include "edge_protocol.h"

#include <errno.h>
#include <string.h>

#include "pb_decode.h"
#include "pb_encode.h"

edge_config_replay edge_protocol_config_replay(const iot_edge_v1_Envelope *envelope,
    uint64_t active_revision, const uint8_t active_digest[32]) {
    if (envelope == NULL || active_revision == 0 || active_digest == NULL)
        return EDGE_CONFIG_NOT_REPLAY;
    uint64_t revision;
    const pb_byte_t *digest;
    pb_size_t size;
    if (envelope->which_payload == iot_edge_v1_Envelope_config_begin_tag) {
        revision = envelope->payload.config_begin.revision;
        digest = envelope->payload.config_begin.sha256.bytes;
        size = envelope->payload.config_begin.sha256.size;
    } else if (envelope->which_payload == iot_edge_v1_Envelope_config_commit_tag) {
        revision = envelope->payload.config_commit.revision;
        digest = envelope->payload.config_commit.sha256.bytes;
        size = envelope->payload.config_commit.sha256.size;
    } else if (envelope->which_payload == iot_edge_v1_Envelope_config_item_tag) {
        return envelope->payload.config_item.revision == active_revision
            ? EDGE_CONFIG_REPLAY_IGNORE : EDGE_CONFIG_NOT_REPLAY;
    } else {
        return EDGE_CONFIG_NOT_REPLAY;
    }
    if (revision != active_revision) return EDGE_CONFIG_NOT_REPLAY;
    if (size != 32U || memcmp(digest, active_digest, 32U) != 0)
        return EDGE_CONFIG_REPLAY_CONFLICT;
    return envelope->which_payload == iot_edge_v1_Envelope_config_commit_tag
        ? EDGE_CONFIG_REPLAY_ACK : EDGE_CONFIG_REPLAY_IGNORE;
}

bool edge_protocol_telemetry_slice(const iot_edge_v1_TelemetryRecord *record,
    size_t value_offset, size_t raw_offset, size_t byte_limit,
    iot_edge_v1_TelemetryRecord *part) {
    if (!record || !part || record == part || record->record_id.size != 16U ||
        value_offset > record->values_count || raw_offset > record->raw_payloads_count ||
        (record->values_count && !record->values) ||
        (record->raw_payloads_count && !record->raw_payloads) ||
        (record->raw_requests_count && (!record->raw_requests ||
            record->raw_requests_count != record->raw_payloads_count || record->values_count)) ||
        (record->raw_packet_ids_count && (!record->raw_packet_ids ||
            record->raw_packet_ids_count != record->raw_payloads_count)))
        return false;
    *part = *record;
    edge_protocol_set_id(&part->report_id, record->record_id.bytes);
    part->part_index = 255U;
    part->part_count = 256U;
    part->values_count = part->raw_payloads_count = part->raw_packet_ids_count = 0;
    part->raw_requests_count = 0;
    part->raw_requests = record->raw_requests_count && raw_offset < record->raw_payloads_count
        ? record->raw_requests + raw_offset : NULL;
    part->values = value_offset < record->values_count ? record->values + value_offset : NULL;
    part->raw_payloads = raw_offset < record->raw_payloads_count
        ? record->raw_payloads + raw_offset : NULL;
    part->raw_packet_ids = record->raw_packet_ids_count && raw_offset < record->raw_payloads_count
        ? record->raw_packet_ids + raw_offset : NULL;
    size_t encoded;
    if (!pb_get_encoded_size(&encoded, iot_edge_v1_TelemetryRecord_fields, part) ||
        encoded > byte_limit) return false;
    while (value_offset + part->values_count < record->values_count) {
        ++part->values_count;
        if (!pb_get_encoded_size(&encoded, iot_edge_v1_TelemetryRecord_fields, part)) return false;
        if (encoded > byte_limit) { --part->values_count; break; }
    }
    while (raw_offset + part->raw_payloads_count < record->raw_payloads_count) {
        ++part->raw_payloads_count;
        if (record->raw_requests_count) ++part->raw_requests_count;
        if (record->raw_packet_ids_count) ++part->raw_packet_ids_count;
        if (!pb_get_encoded_size(&encoded, iot_edge_v1_TelemetryRecord_fields, part)) return false;
        if (encoded > byte_limit) {
            --part->raw_payloads_count;
            if (record->raw_requests_count) --part->raw_requests_count;
            if (record->raw_packet_ids_count) --part->raw_packet_ids_count;
            break;
        }
    }
    return part->values_count != 0 || part->raw_payloads_count != 0;
}

void edge_protocol_release(iot_edge_v1_Envelope *envelope) {
    pb_release(iot_edge_v1_Envelope_fields, envelope);
    *envelope = (iot_edge_v1_Envelope)iot_edge_v1_Envelope_init_zero;
}

bool edge_protocol_validate_imei(const char *imei) {
    if (imei == NULL || strlen(imei) != 15U)
        return false;

    unsigned sum = 0;
    for (size_t index = 0; index < 15U; ++index) {
        const unsigned char ch = (unsigned char)imei[index];
        if (ch < (unsigned char)'0' || ch > (unsigned char)'9')
            return false;

        unsigned digit = (unsigned)(ch - (unsigned char)'0');
        if ((index & 1U) != 0U) {
            digit *= 2U;
            if (digit > 9U)
                digit -= 9U;
        }
        sum += digit;
    }
    return (sum % 10U) == 0U;
}

void edge_protocol_uuid_v7(uint64_t now_ms, const uint8_t random_bytes[10],
                           uint8_t output[16]) {
    output[0] = (uint8_t)(now_ms >> 40U);
    output[1] = (uint8_t)(now_ms >> 32U);
    output[2] = (uint8_t)(now_ms >> 24U);
    output[3] = (uint8_t)(now_ms >> 16U);
    output[4] = (uint8_t)(now_ms >> 8U);
    output[5] = (uint8_t)now_ms;
    output[6] = (uint8_t)(0x70U | (random_bytes[0] & 0x0fU));
    output[7] = random_bytes[1];
    output[8] = (uint8_t)(0x80U | (random_bytes[2] & 0x3fU));
    memcpy(output + 9, random_bytes + 3, 7U);
}

bool edge_protocol_set_bytes(void *field, size_t field_capacity, const uint8_t *data,
                             size_t data_size) {
    if (field == NULL || data_size > field_capacity || (data_size != 0U && data == NULL))
        return false;

    const pb_size_t encoded_size = (pb_size_t)data_size;
    /* PB_BYTES_ARRAY_T always stores pb_size_t followed by its byte array. Use
     * memcpy so this generic helper does not violate strict-aliasing under LTO. */
    memcpy(field, &encoded_size, sizeof(encoded_size));
    if (data_size != 0U)
        memcpy((uint8_t *)field + sizeof(encoded_size), data, data_size);
    return true;
}

bool edge_protocol_init_envelope(iot_edge_v1_Envelope *envelope,
                                 const uint8_t platform_id[16], const uint8_t *node_id,
                                 uint64_t session_epoch, uint64_t sequence, int64_t now_ms,
                                 const uint8_t random_bytes[10]) {
    if (envelope == NULL || platform_id == NULL || random_bytes == NULL || now_ms < 0)
        return false;

    *envelope = (iot_edge_v1_Envelope)iot_edge_v1_Envelope_init_zero;
    envelope->protocol_version = EDGENODE_PROTOCOL_VERSION;
    envelope->session_epoch = session_epoch;
    envelope->created_at_ms = now_ms;
    envelope->sequence = sequence;

    uint8_t message_id[16];
    edge_protocol_uuid_v7((uint64_t)now_ms, random_bytes, message_id);
    if (!edge_protocol_set_id(&envelope->message_id, message_id) ||
        !edge_protocol_set_id(&envelope->platform_id, platform_id))
        return false;

    if (node_id != NULL &&
        !edge_protocol_set_id(&envelope->node_id, node_id))
        return false;
    return true;
}

bool edge_protocol_encode(const iot_edge_v1_Envelope *envelope, uint8_t *output,
                          size_t output_capacity, size_t *output_size, const char **error) {
    if (output_size != NULL)
        *output_size = 0U;
    if (error != NULL)
        *error = NULL;
    if (envelope == NULL || output == NULL || output_size == NULL ||
        output_capacity > EDGENODE_MAX_WS_MESSAGE) {
        if (error != NULL)
            *error = "invalid encode arguments";
        return false;
    }

    pb_ostream_t stream = pb_ostream_from_buffer(output, output_capacity);
    if (!pb_encode(&stream, iot_edge_v1_Envelope_fields, envelope)) {
        if (error != NULL)
            *error = PB_GET_ERROR(&stream);
        return false;
    }
    *output_size = stream.bytes_written;
    return true;
}

bool edge_protocol_decode(const uint8_t *input, size_t input_size,
                          iot_edge_v1_Envelope *envelope, const char **error) {
    if (error != NULL)
        *error = NULL;
    if (input == NULL || envelope == NULL || input_size == 0U ||
        input_size > EDGENODE_MAX_WS_MESSAGE) {
        if (error != NULL)
            *error = "invalid or oversized WebSocket message";
        return false;
    }

    /* pb_decode initializes the fields and frees partial allocations on error.
     * Only a successfully decoded envelope transfers ownership to the caller. */
    pb_istream_t stream = pb_istream_from_buffer(input, input_size);
    if (!pb_decode(&stream, iot_edge_v1_Envelope_fields, envelope)) {
        if (error != NULL)
            *error = PB_GET_ERROR(&stream);
        return false;
    }
    if (envelope->protocol_version != EDGENODE_PROTOCOL_VERSION ||
        envelope->message_id.size != 16U || envelope->platform_id.size != 16U) {
        if (error != NULL)
            *error = "invalid envelope identity or protocol version";
        edge_protocol_release(envelope);
        return false;
    }
    return true;
}

edge_outbox_decode_result edge_protocol_decode_outbox(const uint8_t *wire, size_t size,
    iot_edge_v1_Envelope *envelope, const char **error) {
    const char *reason = NULL;
    errno = 0;
    const bool decoded = edge_protocol_decode(wire, size, envelope, &reason);
    if (error) *error = reason;
    if (decoded)
        return EDGE_OUTBOX_DECODE_OK;
    /* Nanopb 0.4.9.1 also reports failed pointer allocations via the stream,
     * including on allocators that do not set errno. */
    return errno == ENOMEM || (reason && strcmp(reason, "realloc failed") == 0)
        ? EDGE_OUTBOX_DECODE_RETRY : EDGE_OUTBOX_DECODE_INVALID;
}
