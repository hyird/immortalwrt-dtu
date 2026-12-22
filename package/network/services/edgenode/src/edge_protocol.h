#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "edge.pb.h"

#define EDGENODE_PROTOCOL_VERSION 6U
#define EDGENODE_MAX_WS_MESSAGE 16384U

typedef enum {
    EDGE_CONFIG_NOT_REPLAY = 0,
    EDGE_CONFIG_REPLAY_IGNORE,
    EDGE_CONFIG_REPLAY_ACK,
    EDGE_CONFIG_REPLAY_CONFLICT,
} edge_config_replay;

edge_config_replay edge_protocol_config_replay(const iot_edge_v1_Envelope *envelope,
    uint64_t active_revision, const uint8_t active_digest[32]);

/* Borrow ordered values/frames into a bounded fragment. Reserve the largest
 * supported fragment index/count; callers assign final IDs and numbering.
 * The output borrows record storage and must not be passed to pb_release. */
bool edge_protocol_telemetry_slice(const iot_edge_v1_TelemetryRecord *record,
    size_t value_offset, size_t raw_offset, size_t byte_limit,
    iot_edge_v1_TelemetryRecord *part);

/* Nanopb generates distinct field types with the same size/bytes layout. */
static inline bool edge_protocol_same_id(const void *field, const uint8_t id[16]) {
    pb_size_t size;
    memcpy(&size, field, sizeof(size));
    return size == 16U && memcmp((const uint8_t *)field + sizeof(size), id, 16U) == 0;
}

/* Keep nanopb's actual field capacity at the call site for fixed-width IDs. */
#define edge_protocol_set_id(field, id) \
    edge_protocol_set_bytes((field), sizeof((field)->bytes), (id), 16U)

/* Live enqueue, restart recovery and tmpfs eviction must agree. */
static inline bool edge_protocol_outbox_priority(const iot_edge_v1_Envelope *envelope) {
    return envelope->which_payload == iot_edge_v1_Envelope_command_result_tag ||
           (envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
            envelope->payload.telemetry_batch.records_count == 1U &&
            envelope->payload.telemetry_batch.records[0].protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO);
}

void edge_protocol_release(iot_edge_v1_Envelope *envelope);

bool edge_protocol_validate_imei(const char *imei);

void edge_protocol_uuid_v7(uint64_t now_ms, const uint8_t random_bytes[10],
                           uint8_t output[16]);

bool edge_protocol_set_bytes(void *field, size_t field_capacity, const uint8_t *data,
                             size_t data_size);

bool edge_protocol_init_envelope(iot_edge_v1_Envelope *envelope,
                                 const uint8_t platform_id[16], const uint8_t *node_id,
                                 uint64_t session_epoch, uint64_t sequence, int64_t now_ms,
                                 const uint8_t random_bytes[10]);

bool edge_protocol_encode(const iot_edge_v1_Envelope *envelope, uint8_t *output,
                          size_t output_capacity, size_t *output_size, const char **error);

bool edge_protocol_decode(const uint8_t *input, size_t input_size,
                          iot_edge_v1_Envelope *envelope, const char **error);

typedef enum {
    EDGE_OUTBOX_DECODE_OK,
    EDGE_OUTBOX_DECODE_INVALID,
    EDGE_OUTBOX_DECODE_RETRY,
} edge_outbox_decode_result;

edge_outbox_decode_result edge_protocol_decode_outbox(const uint8_t *wire, size_t size,
    iot_edge_v1_Envelope *envelope, const char **error);
