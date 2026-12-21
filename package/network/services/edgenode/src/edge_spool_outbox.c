#include "edge_spool_internal.h"
#include "edge_spool_files.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <pb_encode.h>

#include "edge_util.h"
#include "log.h"

static void id_name(const uint8_t id[16], char output[36]) {
    edge_bytes_to_hex(id, 16U, output, 33U);
    memcpy(output + 32U, ".pb", 4U);
}

bool edge_spool_parse_id(const char *name, uint8_t id[16]) {
    if (name == NULL || strlen(name) != 35U || strcmp(name + 32U, ".pb") != 0)
        return false;
    return edge_hex_to_bytes(name, id, 16U);
}

static bool load_outbox(edge_spool *spool, const char *directory) {
    DIR *input = opendir(directory);
    if (input == NULL)
        return errno == ENOENT;
    struct dirent *entry;
    while ((entry = readdir(input)) != NULL) {
        uint8_t message_id[16];
        if (!edge_spool_parse_id(entry->d_name, message_id))
            continue;
        char path[232];
        size_t size = 0U;
        if (!spool_path(path, sizeof(path), directory, entry->d_name)) {
            continue;
        }
        uint8_t *data = spool_read_file(path, EDGENODE_MAX_WS_MESSAGE, &size);
        iot_edge_v1_Envelope envelope = iot_edge_v1_Envelope_init_zero;
        const char *error = NULL;
        bool entry_ok = true;
        bool preserve = false;
        if (data == NULL || !edge_protocol_decode(data, size, &envelope, &error) ||
            envelope.platform_id.size != 16U ||
            memcmp(envelope.platform_id.bytes, spool->platform_id, 16U) != 0)
            entry_ok = false;
        else {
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
                preserve = priority;
            }
        }
        edge_protocol_release(&envelope);
        if (preserve) {
            free(data);
            closedir(input);
            syslog(LOG_ERR, "cannot restore protected outbox message: %s", path);
            return false;
        }
        if (!entry_ok) {
            unlink(path);
            syslog(LOG_WARNING, "removed invalid or over-limit tmpfs outbox message: %s", path);
            edge_log_local_fault(spool->platform_id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_OUTBOX_CORRUPT, 2U);
        }
        free(data);
    }
    closedir(input);
    return true;
}

bool edge_spool_restore_outbox(edge_spool *spool, size_t maximum_bytes) {
    char directory[192];
    if (!spool_path(directory, sizeof(directory), spool->directory, "outbox") ||
        !spool_mkdir(directory))
        return false;
    /* Admit an existing backlog even when the configured limit was reduced.
     * New writes respect that limit until the backlog drains. */
    edge_memory_outbox_init(&spool->outbox, 8U * 1024U * 1024U);
    const bool restored = load_outbox(spool, directory);
    spool->outbox.maximum_bytes = maximum_bytes;
    return restored;
}

bool edge_spool_outbox_put(edge_spool *spool, const uint8_t message_id[16],
                           const uint8_t *envelope, size_t envelope_size) {
    return edge_spool_outbox_put_priority(spool, message_id, envelope,
                                          envelope_size, false);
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

bool edge_spool_outbox_put_priority(edge_spool *spool,
                                    const uint8_t message_id[16],
                                    const uint8_t *envelope, size_t envelope_size,
                                    bool priority) {
    if (spool == NULL || message_id == NULL || envelope == NULL ||
        envelope_size == 0U || envelope_size > EDGENODE_MAX_WS_MESSAGE)
        return false;
    const edge_memory_message *existing =
        edge_memory_outbox_find(&spool->outbox, message_id);
    if (existing != NULL)
        return !existing->priority || same_protected_payload(existing, envelope, envelope_size);
    if (envelope_size > spool->outbox.maximum_bytes)
        return false;
    (void)edge_spool_outbox_first(spool);
    while (spool->outbox.bytes > spool->outbox.maximum_bytes - envelope_size) {
        const edge_memory_message *oldest =
            edge_memory_outbox_oldest_regular(&spool->outbox);
        if (oldest == NULL)
            return false;
        if (!edge_spool_outbox_ack(spool, oldest->message_id))
            return false;
        syslog(LOG_WARNING, "platform outbox limit reached; removed oldest nanopb message");
        edge_log_local_fault(spool->platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_OUTBOX_EVICT, 1U);
    }
    char outbox[192];
    char name[36];
    if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox"))
        return false;
    id_name(message_id, name);
    if (!edge_spool_write(outbox, name, envelope, envelope_size))
        return false;
    (void)edge_spool_outbox_first(spool);
    if (!edge_memory_outbox_put_priority(&spool->outbox, message_id, envelope,
                                         envelope_size, priority)) {
        char path[232];
        if (spool_path(path, sizeof(path), outbox, name))
            unlink(path);
        return false;
    }
    return true;
}

const edge_memory_message *edge_spool_outbox_first(edge_spool *spool) {
    if (spool == NULL)
        return NULL;
    for (;;) {
        const edge_memory_message *message = edge_memory_outbox_first(&spool->outbox);
        if (message == NULL)
            return NULL;
        char outbox[192];
        char name[36];
        char path[232];
        id_name(message->message_id, name);
        if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
            !spool_path(path, sizeof(path), outbox, name))
            return NULL;
        if (access(path, F_OK) == 0)
            return message;
        /* A global 15% cleanup may have removed another session's oldest file. */
        edge_memory_outbox_ack(&spool->outbox, message->message_id);
    }
}

const edge_memory_message *edge_spool_outbox_next(edge_spool *spool,
                                                  uint64_t now_ms) {
    if (spool == NULL)
        return NULL;
    for (;;) {
        const edge_memory_message *message =
            edge_memory_outbox_next(&spool->outbox, now_ms);
        if (message == NULL)
            return NULL;
        char outbox[192];
        char name[36];
        char path[232];
        id_name(message->message_id, name);
        if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
            !spool_path(path, sizeof(path), outbox, name)) {
            (void)edge_memory_outbox_retry(&spool->outbox, message->message_id);
            return NULL;
        }
        if (access(path, F_OK) == 0)
            return message;
        edge_memory_outbox_ack(&spool->outbox, message->message_id);
    }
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
    id_name(message_id, name);
    if (!spool_path(outbox, sizeof(outbox), spool->directory, "outbox") ||
        !spool_path(path, sizeof(path), outbox, name))
        return false;
    if (unlink(path) != 0 && errno != ENOENT)
        return false;
    spool_sync_directory(outbox);
    return edge_memory_outbox_ack(&spool->outbox, message_id);
}
