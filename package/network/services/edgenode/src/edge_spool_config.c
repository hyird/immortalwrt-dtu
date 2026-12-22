#include "edge_spool_internal.h"
#include "edge_spool_files.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "edge_syslog.h"
#include <unistd.h>

#include <pb_decode.h>
#include <pb_encode.h>

#include "edge_sha256.h"
#include "edge_util.h"
#include "log.h"

static bool encode_message(const pb_msgdesc_t *fields, const void *message,
                           uint8_t *output, size_t capacity, size_t *size) {
    pb_ostream_t stream = pb_ostream_from_buffer(output, capacity);
    if (!pb_encode(&stream, fields, message))
        return false;
    *size = stream.bytes_written;
    return true;
}

static spool_read_result decode_message(const pb_msgdesc_t *fields, const uint8_t *data,
                                        size_t size, void *message) {
    pb_istream_t stream = pb_istream_from_buffer(data, size);
    errno = 0;
    if (pb_decode(&stream, fields, message))
        return SPOOL_READ_OK;
    const char *reason = PB_GET_ERROR(&stream);
    return errno == ENOMEM || (reason && !strcmp(reason, "realloc failed"))
        ? SPOOL_READ_RETRY : SPOOL_READ_INVALID;
}

static bool verify_config_item(iot_edge_v1_ConfigItem *item, uint8_t *scratch,
                               size_t capacity) {
    if (item->sha256.size != 32U)
        return false;
    /* Omit the digest from its own encoding without changing the bytes. */
    item->sha256.size = 0U;
    size_t size = 0U;
    const bool encoded = encode_message(iot_edge_v1_ConfigItem_fields, item,
                                        scratch, capacity, &size);
    item->sha256.size = 32U;
    uint8_t actual[32];
    return encoded && edge_sha256(scratch, size, actual, 0) == 0 &&
           memcmp(actual, item->sha256.bytes, sizeof(actual)) == 0;
}

static spool_read_result restore_config_item(edge_memory_config_set *config, uint32_t index,
                                             const uint8_t *data, size_t size) {
    iot_edge_v1_ConfigItem item = iot_edge_v1_ConfigItem_init_zero;
    uint8_t scratch[EDGENODE_MAX_WS_MESSAGE];
    spool_read_result result = decode_message(iot_edge_v1_ConfigItem_fields, data, size, &item);
    if (result != SPOOL_READ_OK)
        return result;
    if (item.index != index || item.revision != config->revision ||
        !verify_config_item(&item, scratch, sizeof(scratch)))
        result = SPOOL_READ_INVALID;
    else if (!edge_memory_config_put(config, item.revision, index, item.sha256.bytes, data, size))
        result = SPOOL_READ_RETRY;
    else
        config->items[index].requires_checkpoint = item.which_item == iot_edge_v1_ConfigItem_dtu_tag;
    pb_release(iot_edge_v1_ConfigItem_fields, &item);
    return result;
}

static bool encode_begin(const edge_memory_config_set *config,
                         uint8_t data[iot_edge_v1_ConfigBegin_size], size_t *size) {
    iot_edge_v1_ConfigBegin begin = iot_edge_v1_ConfigBegin_init_zero;
    begin.revision = config->revision;
    begin.item_count = config->item_count;
    begin.sha256.size = 32U;
    memcpy(begin.sha256.bytes, config->digest, 32U);
    return encode_message(iot_edge_v1_ConfigBegin_fields, &begin, data,
                          iot_edge_v1_ConfigBegin_size, size);
}

static spool_read_result restore_begin(edge_memory_config_set *config, const uint8_t *data,
                                       size_t size) {
    iot_edge_v1_ConfigBegin begin = iot_edge_v1_ConfigBegin_init_zero;
    const spool_read_result result = decode_message(iot_edge_v1_ConfigBegin_fields, data, size, &begin);
    if (result != SPOOL_READ_OK)
        return result;
    if (begin.sha256.size != 32U || !begin.revision || begin.item_count > EDGE_MAX_CONFIG_ITEMS)
        return SPOOL_READ_INVALID;
    return edge_memory_config_begin(config, begin.revision, begin.item_count, begin.sha256.bytes)
        ? SPOOL_READ_OK : SPOOL_READ_RETRY;
}

static void item_name(uint32_t index, char name[32]) {
    snprintf(name, 32, "%08lu.pb", (unsigned long)index);
}

static spool_read_result read_part(const char *directory, const char *name,
                                   uint8_t *data, size_t maximum, size_t *size) {
    char path[224];
    if (!spool_path(path, sizeof(path), directory, name))
        return SPOOL_READ_RETRY;
    const spool_read_result result = spool_read_bounded(path, data, maximum, size);
    return result == SPOOL_READ_MISSING ? SPOOL_READ_INVALID : result;
}

static spool_read_result load_snapshot(const char *directory, edge_memory_config_set *candidate) {
    struct stat root;
    if (lstat(directory, &root))
        return errno == ENOENT ? SPOOL_READ_MISSING : SPOOL_READ_RETRY;
    if (!S_ISDIR(root.st_mode))
        return SPOOL_READ_INVALID;
    uint8_t data[EDGENODE_MAX_WS_MESSAGE];
    size_t size;
    spool_read_result result = read_part(directory, "begin.pb", data, iot_edge_v1_ConfigBegin_size, &size);
    if (result == SPOOL_READ_OK)
        result = restore_begin(candidate, data, size);
    for (uint32_t i = 0; result == SPOOL_READ_OK && i < candidate->item_count; ++i) {
        char name[32];
        item_name(i, name);
        result = read_part(directory, name, data, sizeof(data), &size);
        if (result == SPOOL_READ_OK)
            result = restore_config_item(candidate, i, data, size);
    }
    if (result != SPOOL_READ_OK)
        return result;
    iot_edge_v1_ConfigCommit commit = iot_edge_v1_ConfigCommit_init_zero;
    result = read_part(directory, "commit.pb", data, iot_edge_v1_ConfigCommit_size, &size);
    if (result == SPOOL_READ_OK)
        result = decode_message(iot_edge_v1_ConfigCommit_fields, data, size, &commit);
    if (result != SPOOL_READ_OK)
        return result;
    return commit.sha256.size == 32U &&
           edge_memory_config_valid(candidate, commit.revision, commit.sha256.bytes)
        ? SPOOL_READ_OK : SPOOL_READ_INVALID;
}

/* EDTU0001 is a little-endian length-prefixed ConfigBegin followed by the
 * exact ConfigItem bytes. Stream it without a second snapshot-sized buffer. */
static void checkpoint_length(uint8_t *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(value >> (i * 8U));
}

static bool checkpoint_part(const uint8_t *bytes, size_t total, size_t *offset,
                            const uint8_t **part, size_t *size) {
    if (*offset > total || total - *offset < 4U) return false;
    uint32_t length = 0;
    for (unsigned i = 0; i < 4; ++i) length |= (uint32_t)bytes[*offset + i] << (i * 8U);
    *offset += 4U;
    if (length > total - *offset) return false;
    *part = bytes + *offset;
    *size = length;
    *offset += length;
    return true;
}

static bool write_part(spool_file *file, const uint8_t *data, size_t size) {
    uint8_t length[4];
    checkpoint_length(length, (uint32_t)size);
    return spool_file_write(file, length, sizeof(length)) && spool_file_write(file, data, size);
}

/* A platform with an existing checkpoint must replace it even when the last
 * DTU was removed. An untouched file handle means no checkpoint is required. */
static bool prepare_checkpoint(const edge_spool *spool, spool_file *file) {
    const edge_memory_config_set *config = &spool->staging_config;
    char name[37], path[192];
    edge_format_uuid_bytes(spool->platform_id, name);
    if (!spool_path(path, sizeof(path), EDGE_DTU_CONFIG_ROOT, name))
        return false;
    bool required = access(path, F_OK) == 0;
    if (!required && errno != ENOENT)
        return false;
    size_t capacity = 12U + iot_edge_v1_ConfigBegin_size;
    for (uint32_t i = 0; i < config->item_count; ++i) {
        const edge_memory_config_item *source = &config->items[i];
        required |= source->requires_checkpoint;
        if (capacity > EDGE_DTU_CHECKPOINT_MAX - 4U ||
            source->payload_size > EDGE_DTU_CHECKPOINT_MAX - capacity - 4U)
            return false;
        capacity += source->payload_size + 4U;
    }
    if (!required)
        return true;
    uint8_t begin[iot_edge_v1_ConfigBegin_size];
    size_t size;
    if (!encode_begin(config, begin, &size) || !spool_mkdir(EDGE_DTU_CONFIG_ROOT) ||
        !edge_spool_reserve(capacity - sizeof(begin) + size) ||
        !spool_file_open(file, EDGE_DTU_CONFIG_ROOT, name))
        return false;
    bool ok = spool_file_write(file, (const uint8_t *)"EDTU0001", 8U) &&
              write_part(file, begin, size);
    for (uint32_t i = 0; ok && i < config->item_count; ++i)
        ok = write_part(file, config->items[i].payload, config->items[i].payload_size);
    if (ok && spool_file_seal(file))
        return true;
    spool_file_discard(file);
    return false;
}

static spool_read_result decode_checkpoint(edge_memory_config_set *candidate,
                                           const uint8_t *bytes, size_t total) {
    size_t offset = 8U, size;
    const uint8_t *part;
    if (total < 12U || memcmp(bytes, "EDTU0001", 8U) ||
        !checkpoint_part(bytes, total, &offset, &part, &size))
        return SPOOL_READ_INVALID;
    spool_read_result result = restore_begin(candidate, part, size);
    for (uint32_t i = 0; result == SPOOL_READ_OK && i < candidate->item_count; ++i) {
        if (!checkpoint_part(bytes, total, &offset, &part, &size))
            return SPOOL_READ_INVALID;
        result = restore_config_item(candidate, i, part, size);
    }
    if (result != SPOOL_READ_OK)
        return result;
    return offset == total && candidate->digest_valid ? SPOOL_READ_OK : SPOOL_READ_INVALID;
}

/* The publisher stores the exact staged bytes. Compare against the verified
 * tmpfs candidate without allocating or decoding a second complete snapshot. */
static bool checkpoint_matches(const edge_memory_config_set *config,
                               const uint8_t *bytes, size_t total) {
    size_t offset = 8U, size, begin_size;
    const uint8_t *part;
    uint8_t begin[iot_edge_v1_ConfigBegin_size];
    if (total < 12U || memcmp(bytes, "EDTU0001", 8U) ||
        !checkpoint_part(bytes, total, &offset, &part, &size) ||
        !encode_begin(config, begin, &begin_size) || size != begin_size || memcmp(part, begin, size))
        return false;
    for (uint32_t i = 0; i < config->item_count; ++i) {
        const edge_memory_config_item *item = &config->items[i];
        if (!checkpoint_part(bytes, total, &offset, &part, &size) ||
            size != item->payload_size || memcmp(part, item->payload, size))
            return false;
    }
    return offset == total;
}

/* All accepted snapshots, including tmpfs-only ones, are bounded by
 * prepare_checkpoint. Hand off just the selected wire image to the parent. */
static bool pack_snapshot(const edge_memory_config_set *config, edge_checkpoint *out) {
    size_t size;
    memcpy(out->bytes, "EDTU0001", 8U);
    if (!encode_begin(config, out->bytes + 12U, &size))
        return false;
    checkpoint_length(out->bytes + 8U, (uint32_t)size);
    out->size = 12U + size;
    for (uint32_t i = 0; i < config->item_count; ++i) {
        const edge_memory_config_item *item = &config->items[i];
        if (out->size > sizeof(out->bytes) - 4U ||
            item->payload_size > sizeof(out->bytes) - out->size - 4U)
            return false;
        checkpoint_length(out->bytes + out->size, (uint32_t)item->payload_size);
        memcpy(out->bytes + out->size + 4U, item->payload, item->payload_size);
        out->size += 4U + item->payload_size;
    }
    return true;
}

static bool contains_dtu(const edge_memory_config_set *config) {
    for (uint32_t i = 0; i < config->item_count; ++i)
        if (config->items[i].requires_checkpoint)
            return true;
    return false;
}

static bool checkpoint_pending(const char *directory, bool *pending) {
    char path[224];
    if (!spool_path(path, sizeof(path), directory, "checkpoint.pending"))
        return false;
    *pending = access(path, F_OK) == 0;
    return *pending || errno == ENOENT;
}

static bool clear_pending(const char *directory) {
    char path[224];
    return spool_path(path, sizeof(path), directory, "checkpoint.pending") &&
           (!unlink(path) || errno == ENOENT);
}

/* Carry the requirement through the staging rename, even for the first DTU
 * (no old checkpoint) and the last DTU's removal (no new DTU item). */
static bool mark_pending(const char *directory, bool required) {
    char path[224], commit[224];
    return clear_pending(directory) && (!required ||
        (spool_path(path, sizeof(path), directory, "checkpoint.pending") &&
         spool_path(commit, sizeof(commit), directory, "commit.pb") &&
         link(commit, path) == 0));
}

static bool finish_promotion(const char *active, const char *previous) {
    return clear_pending(active) && spool_remove_tree(previous);
}

bool edge_spool_read_checkpoint(const uint8_t platform_id[16], edge_checkpoint *out,
                                bool (*resolve)(const char *directory, bool rollback_active)) {
    char uuid[37], directory[160], path[192], active[192], previous[192];
    edge_format_uuid_bytes(platform_id, uuid);
    if (!spool_path(path, sizeof(path), EDGE_DTU_CONFIG_ROOT, uuid) ||
        !spool_path(directory, sizeof(directory), EDGE_SPOOL_ROOT, uuid) ||
        !spool_path(active, sizeof(active), directory, "active") ||
        !spool_path(previous, sizeof(previous), directory, "active.previous"))
        return false;

    spool_read_result flash = spool_read_bounded(path, out->bytes, sizeof(out->bytes), &out->size);
    if (flash == SPOOL_READ_RETRY)
        return false;
    bool ok = false, pending = false;
    edge_memory_config_set candidate = {0};
    const spool_read_result current = load_snapshot(active, &candidate);
    if (current == SPOOL_READ_RETRY ||
        (current == SPOOL_READ_OK && !checkpoint_pending(active, &pending)))
        goto done;
    if (current == SPOOL_READ_OK && checkpoint_matches(&candidate, out->bytes, out->size))
        goto keep_active;

    /* A different checkpoint is authoritative only after full validation.
     * A corrupt one must not displace an already committed tmpfs snapshot. */
    if (flash == SPOOL_READ_OK) {
        if (pending || current != SPOOL_READ_OK)
            edge_memory_config_free(&candidate);
        edge_memory_config_set saved = {0};
        flash = decode_checkpoint(&saved, out->bytes, out->size);
        edge_memory_config_free(&saved);
        if (flash == SPOOL_READ_RETRY)
            goto done;
    }
    if (flash == SPOOL_READ_INVALID) {
        edge_syslog(LOG_ERR, "invalid DTU checkpoint rejected for %s", uuid);
        out->size = 0;
    }
    const bool unmarked = current == SPOOL_READ_OK && !pending && !out->size;
    if (unmarked) {
        /* Keep the verified bytes while reusing candidate for the old
         * snapshot. A half-removed directory is not a transaction marker. */
        if (!pack_snapshot(&candidate, out))
            goto done;
        if (!contains_dtu(&candidate))
            goto keep_active;
    }

    /* Neither the gateway nor either directory may be changed on a
     * temporary read/allocator failure, even when only previous is usable. */
    edge_memory_config_free(&candidate);
    const spool_read_result fallback = load_snapshot(previous, &candidate);
    if (fallback == SPOOL_READ_RETRY)
        goto done;
    /* Legacy writers did not mark an interrupted first DTU addition.
     * Only a complete, pre-DTU predecessor supports that inference. */
    if (unmarked && (fallback != SPOOL_READ_OK || contains_dtu(&candidate)))
        goto keep_active;
    const bool restore = fallback == SPOOL_READ_OK &&
        (flash != SPOOL_READ_OK || checkpoint_matches(&candidate, out->bytes, out->size));
    if (restore && flash != SPOOL_READ_OK && !pack_snapshot(&candidate, out))
        goto done;
    if (resolve && !resolve(directory, current == SPOOL_READ_OK))
        goto done;
    if (current == SPOOL_READ_INVALID) {
        edge_syslog(LOG_WARNING, "invalid tmpfs active configuration for platform %s", uuid);
        edge_log_local_fault(platform_id, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 11U);
        if (!out->size) {
            /* No validated replacement: leave the damaged tree for diagnosis. */
            ok = true;
            goto done;
        }
    }
    if (current != SPOOL_READ_MISSING && !spool_remove_tree(active))
        goto done;
    ok = restore ? rename(previous, active) == 0 :
         fallback == SPOOL_READ_MISSING || spool_remove_tree(previous);
    goto done;

keep_active:
    ok = (!resolve || resolve(directory, false)) && finish_promotion(active, previous);
done:
    edge_memory_config_free(&candidate);
    return ok;
}

bool edge_spool_restore_checkpoint(edge_spool *spool, const edge_checkpoint *checkpoint) {
    if (!checkpoint->size)
        return true;
    edge_memory_config_set candidate = {0};
    const bool ok = decode_checkpoint(&candidate, checkpoint->bytes, checkpoint->size) == SPOOL_READ_OK &&
        edge_memory_config_commit(&spool->active_config, &candidate, candidate.revision, candidate.digest);
    edge_memory_config_free(&candidate);
    return ok;
}

bool edge_spool_config_begin(edge_spool *spool, uint64_t revision,
                             uint32_t item_count, const uint8_t digest[32]) {
    if (!spool || !edge_memory_config_begin(&spool->staging_config, revision, item_count, digest))
        return false;
    char staging[192];
    uint8_t encoded[iot_edge_v1_ConfigBegin_size];
    size_t size;
    if (spool_path(staging, sizeof(staging), spool->directory, "staging") &&
        spool_remove_tree(staging) && spool_mkdir(staging) &&
        encode_begin(&spool->staging_config, encoded, &size) &&
        edge_spool_write(staging, "begin.pb", encoded, size))
        return true;
    edge_memory_config_free(&spool->staging_config);
    return false;
}

bool edge_spool_config_put(edge_spool *spool, iot_edge_v1_ConfigItem *item,
                           uint8_t *scratch, size_t capacity) {
    size_t size;
    if (!spool || !item || !scratch || item->revision != spool->staging_config.revision ||
        item->index >= spool->staging_config.item_count ||
        !verify_config_item(item, scratch, capacity) ||
        !encode_message(iot_edge_v1_ConfigItem_fields, item, scratch, capacity, &size))
        return false;
    char staging[192], name[32];
    if (!spool_path(staging, sizeof(staging), spool->directory, "staging"))
        return false;
    item_name(item->index, name);
    /* Reserve ownership before replacing the file. A failed retransmit must
     * not invalidate an already complete, retryable snapshot. */
    edge_memory_config_item saved = {
        .payload = malloc(size),
        .payload_size = size,
        .requires_checkpoint = item->which_item == iot_edge_v1_ConfigItem_dtu_tag,
    };
    if (!saved.payload)
        return false;
    if (!edge_spool_write(staging, name, scratch, size)) {
        free(saved.payload);
        return false;
    }
    memcpy(saved.payload, scratch, size);
    memcpy(saved.digest, item->sha256.bytes, sizeof(saved.digest));
    edge_memory_config_install(&spool->staging_config, item->index, saved);
    return true;
}

bool edge_spool_config_valid(const edge_spool *spool, uint64_t revision,
                             const uint8_t digest[32]) {
    return spool && edge_memory_config_valid(&spool->staging_config, revision, digest);
}

static bool write_commit(const char *directory, const edge_memory_config_set *config) {
    iot_edge_v1_ConfigCommit commit = iot_edge_v1_ConfigCommit_init_zero;
    commit.revision = config->revision;
    commit.sha256.size = 32U;
    memcpy(commit.sha256.bytes, config->digest, 32U);
    uint8_t encoded[iot_edge_v1_ConfigCommit_size];
    size_t size;
    return encode_message(iot_edge_v1_ConfigCommit_fields, &commit, encoded, sizeof(encoded), &size) &&
           edge_spool_write(directory, "commit.pb", encoded, size);
}

bool edge_spool_config_persist(const edge_spool *spool, uint64_t revision,
                               const uint8_t digest[32]) {
    if (!edge_spool_config_valid(spool, revision, digest))
        return false;
    char staging[192], active[192], previous[192];
    spool_file checkpoint = {0};
    if (!spool_path(staging, sizeof(staging), spool->directory, "staging") ||
        !spool_path(active, sizeof(active), spool->directory, "active") ||
        !spool_path(previous, sizeof(previous), spool->directory, "active.previous") ||
        !write_commit(staging, &spool->staging_config) ||
        !prepare_checkpoint(spool, &checkpoint))
        return false;

    /* Both candidates are sealed before either active path changes. Never
     * delete a previous snapshot if rollback itself was interrupted. */
    if (!mark_pending(staging, checkpoint.directory != NULL))
        goto discard;
    if (access(active, F_OK) != 0 &&
        (errno != ENOENT || (rename(previous, active) != 0 && errno != ENOENT)))
        goto discard;
    if (!spool_remove_tree(previous))
        goto discard;
    const bool had_active = rename(active, previous) == 0;
    if (!had_active && errno != ENOENT)
        goto discard;
    const bool promoted = rename(staging, active) == 0;
    if (promoted) {
        if (!checkpoint.directory || spool_file_publish(&checkpoint)) {
            if (!finish_promotion(active, previous))
                edge_syslog(LOG_WARNING, "cannot clean up committed snapshot for %s", spool->directory);
            return true;
        }
    } else if (checkpoint.directory) {
        spool_file_discard(&checkpoint);
    }
    if (promoted && rename(active, staging) != 0)
        edge_syslog(LOG_ERR, "cannot restore staging snapshot for %s", spool->directory);
    if (had_active && rename(previous, active) != 0)
        edge_syslog(LOG_ERR, "cannot restore active snapshot for %s", spool->directory);
    return false;

discard:
    if (checkpoint.directory)
        spool_file_discard(&checkpoint);
    return false;
}

/* Interrupted child: the staging rename is the tmpfs commit point. If a
 * checkpoint is required, its atomic rename must have happened as well. */
bool edge_spool_config_recover(const edge_spool *spool, bool *committed) {
    char staging[192], active[192], previous[192], uuid[37], path[192];
    edge_format_uuid_bytes(spool->platform_id, uuid);
    if (!spool_path(staging, sizeof(staging), spool->directory, "staging") ||
        !spool_path(active, sizeof(active), spool->directory, "active") ||
        !spool_path(previous, sizeof(previous), spool->directory, "active.previous") ||
        !spool_path(path, sizeof(path), EDGE_DTU_CONFIG_ROOT, uuid))
        return false;
    *committed = false;
    if (access(staging, F_OK) != 0) {
        if (errno != ENOENT || access(active, F_OK) != 0)
            return false;
        bool pending;
        if (!checkpoint_pending(active, &pending))
            return false;
        if (access(path, F_OK) == 0) {
            bool invalid;
            size_t size;
            uint8_t *bytes = spool_read_file(path, EDGE_DTU_CHECKPOINT_MAX, &size, &invalid);
            if (!bytes && !invalid)
                return false;
            *committed = checkpoint_matches(&spool->staging_config, bytes, size);
            free(bytes);
        } else if (errno == ENOENT) {
            *committed = !pending && !contains_dtu(&spool->staging_config);
        } else {
            return false;
        }
        if (*committed)
            return finish_promotion(active, previous);
        if (rename(active, staging))
            return false;
    }
    if (access(active, F_OK) == 0)
        return true;
    return errno == ENOENT && (!rename(previous, active) || errno == ENOENT);
}
