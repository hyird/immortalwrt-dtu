#include "edge_spool_internal.h"
#include "edge_spool_files.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "edge_syslog.h"
#include <unistd.h>

#include <pb_encode.h>

#include "edge_util.h"
#include "log.h"

void edge_spool_id_name(const uint8_t id[16], char output[36]) {
    edge_bytes_to_hex(id, 16U, output, 33U);
    memcpy(output + 32U, ".pb", 4U);
}

bool edge_spool_parse_id(const char *name, uint8_t id[16]) {
    if (name == NULL || strlen(name) != 35U || strcmp(name + 32U, ".pb") != 0)
        return false;
    return edge_hex_to_bytes(name, id, 16U);
}

static edge_restore_result load_batch(edge_spool *spool, const char *directory) {
    size_t bytes = 0;
    for (unsigned n = 0; n < 16U && bytes < 64U * 1024U; ++n) {
        errno = 0;
        struct dirent *entry = readdir(spool->restore);
        if (!entry)
            return errno ? EDGE_RESTORE_ERROR : EDGE_RESTORE_DONE;
        uint8_t message_id[16];
        if (!edge_spool_parse_id(entry->d_name, message_id))
            continue;
        char path[232];
        size_t size = 0U;
        if (!spool_path(path, sizeof(path), directory, entry->d_name))
            return EDGE_RESTORE_ERROR;
        bool invalid;
        uint8_t *data = spool_read_file(path, EDGENODE_MAX_WS_MESSAGE, &size, &invalid);
        bytes += size;
        iot_edge_v1_Envelope envelope;
        const edge_outbox_decode_result result = data
            ? edge_protocol_decode_outbox(data, size, &envelope, NULL)
            : (invalid ? EDGE_OUTBOX_DECODE_INVALID : EDGE_OUTBOX_DECODE_RETRY);
        const bool decoded = result == EDGE_OUTBOX_DECODE_OK;
        bool preserve = result == EDGE_OUTBOX_DECODE_RETRY;
        bool entry_ok = decoded && edge_protocol_same_id(&envelope.platform_id, spool->platform_id);
        if (entry_ok) {
            const uint8_t *ack_id = envelope.message_id.bytes;
            size_t ack_id_size = envelope.message_id.size;
            if (envelope.which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
                envelope.payload.telemetry_batch.records_count == 1U) {
                ack_id = envelope.payload.telemetry_batch.records[0].record_id.bytes;
                ack_id_size = envelope.payload.telemetry_batch.records[0].record_id.size;
            } else if (envelope.which_payload == iot_edge_v1_Envelope_raw_packet_tag) {
                ack_id = envelope.payload.raw_packet.packet_id.bytes;
                ack_id_size = envelope.payload.raw_packet.packet_id.size;
            } else if (envelope.which_payload ==
                       iot_edge_v1_Envelope_command_result_tag) {
                ack_id = envelope.payload.command_result.command_id.bytes;
                ack_id_size = envelope.payload.command_result.command_id.size;
            }
            const bool priority = edge_protocol_outbox_priority(&envelope);
            if (ack_id_size != 16U || memcmp(ack_id, message_id, 16U) != 0) {
                entry_ok = false;
            } else if (!edge_memory_outbox_put_priority(&spool->outbox, message_id, data, size, priority)) {
                entry_ok = false;
                /* Only the hard recovery limit permits dropping a regular
                 * message. An allocation failure must abort recovery. */
                preserve = priority || size <= spool->outbox.maximum_bytes - spool->outbox.bytes;
            }
        }
        if (decoded)
            edge_protocol_release(&envelope);
        if (preserve) {
            free(data);
            edge_syslog(LOG_ERR, "cannot restore outbox message: %s", path);
            return EDGE_RESTORE_ERROR;
        }
        if (!entry_ok) {
            unlink(path);
            edge_syslog(LOG_WARNING, "removed invalid or over-limit tmpfs outbox message: %s", path);
            edge_log_local_fault(spool->platform_id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_OUTBOX_CORRUPT, 2U);
        }
        free(data);
    }
    return EDGE_RESTORE_MORE;
}

edge_restore_result edge_spool_restore_step(edge_spool *spool) {
    char directory[192];
    if (!spool_path(directory, sizeof(directory), spool->directory, "outbox"))
        return EDGE_RESTORE_ERROR;
    if (!spool->restore && !(spool->restore = opendir(directory)))
        return EDGE_RESTORE_ERROR;
    /* Existing messages survive a reduced admission limit. */
    const size_t maximum = spool->outbox.maximum_bytes;
    spool->outbox.maximum_bytes = 8U * 1024U * 1024U;
    const edge_restore_result result = load_batch(spool, directory);
    spool->outbox.maximum_bytes = maximum;
    if (result != EDGE_RESTORE_MORE) {
        closedir(spool->restore);
        spool->restore = NULL;
    }
    return result;
}

bool edge_spool_outbox_put(edge_spool *spool, const uint8_t message_id[16],
                           const uint8_t *envelope, size_t envelope_size) {
    return edge_spool_outbox_put_priority(spool, message_id, envelope,
                                          envelope_size, false) != EDGE_SPOOL_REJECTED;
}

/* IPC retries create a fresh outer Envelope, but its protected business
 * payload must remain identical for the same record or command ID. */
static bool same_protected_payload(const edge_memory_message *existing,
                                   const uint8_t *wire, size_t wire_size) {
    iot_edge_v1_Envelope *old = calloc(1, sizeof(*old));
    iot_edge_v1_Envelope *incoming = calloc(1, sizeof(*incoming));
    uint8_t *old_bytes = malloc(EDGENODE_MAX_WS_MESSAGE);
    uint8_t *new_bytes = malloc(EDGENODE_MAX_WS_MESSAGE);
    const char *error = NULL;
    bool same = false;
    if (!old || !incoming || !old_bytes || !new_bytes ||
        !edge_protocol_decode(existing->payload, existing->payload_size, old, &error) ||
        !edge_protocol_decode(wire, wire_size, incoming, &error) ||
        old->which_payload != incoming->which_payload)
        goto done;
    const pb_msgdesc_t *fields = NULL;
    const void *old_payload = NULL, *new_payload = NULL;
    if (old->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
        old->payload.telemetry_batch.records_count == 1U &&
        incoming->payload.telemetry_batch.records_count == 1U) {
        fields = iot_edge_v1_TelemetryRecord_fields;
        old_payload = &old->payload.telemetry_batch.records[0];
        new_payload = &incoming->payload.telemetry_batch.records[0];
    } else if (old->which_payload == iot_edge_v1_Envelope_command_result_tag) {
        fields = iot_edge_v1_CommandResult_fields;
        old_payload = &old->payload.command_result;
        new_payload = &incoming->payload.command_result;
    }
    if (fields) {
        pb_ostream_t first = pb_ostream_from_buffer(old_bytes, EDGENODE_MAX_WS_MESSAGE);
        pb_ostream_t second = pb_ostream_from_buffer(new_bytes, EDGENODE_MAX_WS_MESSAGE);
        same = pb_encode(&first, fields, old_payload) && pb_encode(&second, fields, new_payload) &&
            first.bytes_written == second.bytes_written &&
            !memcmp(old_bytes, new_bytes, first.bytes_written);
    }
done:
    if (old) edge_protocol_release(old);
    if (incoming) edge_protocol_release(incoming);
    free(old); free(incoming); free(old_bytes); free(new_bytes);
    return same;
}

bool edge_spool_make_room(edge_spool *spool, size_t size) {
    const size_t limit = spool->outbox.maximum_bytes - size;
    spool->pending_room = 0U;
    for (unsigned i = 0; spool->outbox.bytes > limit; ++i) {
        const edge_memory_message *oldest = edge_memory_outbox_oldest_regular(&spool->outbox);
        if (!oldest) return false;
        if (i == EDGE_SPOOL_EVICTION_BUDGET) {
            spool->pending_room = size;
            if (spool->schedule) spool->schedule(spool->context);
            return false;
        }
        const bool released = oldest->in_flight;
        if (!edge_spool_outbox_ack(spool, oldest->message_id)) return false;
        if (released) edge_spool_resume_delivery(spool);
        if (i == 0U) {
            edge_syslog(LOG_WARNING, "platform outbox limit reached; evicting oldest regular messages");
            edge_log_local_fault(spool->platform_id, NULL, 0U, EDGE_LOCAL_FAULT_OUTBOX_EVICT, 1U);
        }
    }
    return true;
}

edge_spool_put_result edge_spool_outbox_put_priority(edge_spool *spool,
    const uint8_t message_id[16], const uint8_t *envelope, size_t envelope_size,
    bool priority) {
    if (spool == NULL || message_id == NULL || envelope == NULL ||
        envelope_size == 0U || envelope_size > EDGENODE_MAX_WS_MESSAGE)
        return EDGE_SPOOL_REJECTED;
    const edge_memory_message *existing =
        edge_memory_outbox_find(&spool->outbox, message_id);
    if (existing != NULL)
        return !existing->priority || same_protected_payload(existing, envelope, envelope_size)
            ? EDGE_SPOOL_DUPLICATE : EDGE_SPOOL_REJECTED;
    if (envelope_size > spool->outbox.maximum_bytes)
        return EDGE_SPOOL_REJECTED;
    if (spool->pending_room && spool->schedule) {
        if (envelope_size > spool->pending_room) spool->pending_room = envelope_size;
        return EDGE_SPOOL_REJECTED;
    }
    if (!edge_spool_make_room(spool, envelope_size)) return EDGE_SPOOL_REJECTED;
    char outbox[192];
    char name[36];
    if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox"))
        return EDGE_SPOOL_REJECTED;
    edge_spool_id_name(message_id, name);
    if (!edge_spool_write(outbox, name, envelope, envelope_size))
        return EDGE_SPOOL_REJECTED;
    if (!edge_memory_outbox_put_priority(&spool->outbox, message_id, envelope,
                                         envelope_size, priority)) {
        char path[232];
        if (spool_path(path, sizeof(path), outbox, name))
            unlink(path);
        return EDGE_SPOOL_REJECTED;
    }
    if (!priority) edge_spool_regular_added();
    return EDGE_SPOOL_INSERTED;
}

const edge_memory_message *edge_spool_outbox_first(edge_spool *spool) {
    if (spool == NULL)
        return NULL;
    for (unsigned i = 0; i < EDGE_SPOOL_EVICTION_BUDGET; ++i) {
        const edge_memory_message *message = edge_memory_outbox_first(&spool->outbox);
        if (message == NULL)
            return NULL;
        char outbox[192];
        char name[36];
        char path[232];
        edge_spool_id_name(message->message_id, name);
        if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
            !spool_path(path, sizeof(path), outbox, name))
            return NULL;
        if (access(path, F_OK) == 0)
            return message;
        if (errno != ENOENT) return NULL;
        edge_memory_outbox_ack(&spool->outbox, message->message_id);
    }
    edge_spool_resume_delivery(spool);
    return NULL;
}

const edge_memory_message *edge_spool_outbox_next(edge_spool *spool,
                                                  uint64_t now_ms) {
    if (spool == NULL)
        return NULL;
    for (unsigned i = 0; i < EDGE_SPOOL_EVICTION_BUDGET; ++i) {
        const edge_memory_message *message =
            edge_memory_outbox_next(&spool->outbox, now_ms);
        if (message == NULL)
            return NULL;
        char outbox[192];
        char name[36];
        char path[232];
        edge_spool_id_name(message->message_id, name);
        if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
            !spool_path(path, sizeof(path), outbox, name)) {
            (void)edge_memory_outbox_retry(&spool->outbox, message->message_id);
            return NULL;
        }
        if (access(path, F_OK) == 0)
            return message;
        if (errno != ENOENT) {
            (void)edge_memory_outbox_retry(&spool->outbox, message->message_id);
            return NULL;
        }
        edge_memory_outbox_ack(&spool->outbox, message->message_id);
    }
    edge_spool_resume_delivery(spool);
    return NULL;
}

bool edge_spool_outbox_timed_out(const edge_spool *spool,
                                 uint64_t now_ms, uint32_t timeout_ms) {
    return spool != NULL &&
           edge_memory_outbox_timed_out(&spool->outbox, now_ms, timeout_ms);
}

bool edge_spool_outbox_retry(edge_spool *spool, const uint8_t message_id[16]) {
    return spool != NULL && edge_memory_outbox_retry(&spool->outbox, message_id);
}

void edge_spool_outbox_reset(edge_spool *spool) {
    if (spool != NULL)
        edge_memory_outbox_reset(&spool->outbox);
}

bool edge_spool_outbox_ack(edge_spool *spool, const uint8_t message_id[16]) {
    if (spool == NULL || message_id == NULL)
        return false;
    char outbox[192];
    char name[36];
    char path[232];
    edge_spool_id_name(message_id, name);
    if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
        !spool_path(path, sizeof(path), outbox, name))
        return false;
    if (unlink(path) != 0 && errno != ENOENT)
        return false;
    return edge_memory_outbox_ack(&spool->outbox, message_id);
}
