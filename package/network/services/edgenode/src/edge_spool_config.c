#include "edge_spool_internal.h"
#include "edge_spool_files.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edge_syslog.h"
#include <unistd.h>
#include <sys/stat.h>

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

static bool decode_message(const pb_msgdesc_t *fields, const uint8_t *data,
                           size_t size, void *message) {
    pb_istream_t stream = pb_istream_from_buffer(data, size);
    return pb_decode(&stream, fields, message);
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

static bool restore_config_item(edge_memory_config_set *config, uint32_t index,
                                const uint8_t *data, size_t size) {
    iot_edge_v1_ConfigItem item = iot_edge_v1_ConfigItem_init_zero;
    uint8_t scratch[EDGENODE_MAX_WS_MESSAGE];
    const bool ok = decode_message(iot_edge_v1_ConfigItem_fields, data, size, &item) &&
                    item.index == index && item.revision == config->revision &&
                    verify_config_item(&item, scratch, sizeof(scratch)) &&
                    edge_memory_config_put(config, item.revision, index, item.sha256.bytes,
                                           data, size);
    if (ok)
        config->items[index].requires_checkpoint = item.which_item == iot_edge_v1_ConfigItem_dtu_tag;
    pb_release(iot_edge_v1_ConfigItem_fields, &item);
    return ok;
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

static bool restore_begin(edge_memory_config_set *config, const uint8_t *data, size_t size) {
    iot_edge_v1_ConfigBegin begin = iot_edge_v1_ConfigBegin_init_zero;
    return decode_message(iot_edge_v1_ConfigBegin_fields, data, size, &begin) &&
           begin.sha256.size == 32U &&
           edge_memory_config_begin(config, begin.revision, begin.item_count, begin.sha256.bytes);
}

static void item_name(uint32_t index, char name[32]) {
    snprintf(name, 32, "%08lu.pb", (unsigned long)index);
}

static bool load_snapshot(const char *directory, edge_memory_config_set *active) {
    char path[224];
    if (!spool_path(path, sizeof(path), directory, "begin.pb"))
        return false;
    edge_memory_config_set candidate = {0};
    size_t size = 0U;
    uint8_t *data = spool_read_file(path, iot_edge_v1_ConfigBegin_size, &size, NULL);
    bool ok = data && restore_begin(&candidate, data, size);
    free(data);
    for (uint32_t i = 0; ok && i < candidate.item_count; ++i) {
        char name[32];
        item_name(i, name);
        if (!spool_path(path, sizeof(path), directory, name)) {
            ok = false;
            break;
        }
        data = spool_read_file(path, EDGENODE_MAX_WS_MESSAGE, &size, NULL);
        ok = data && restore_config_item(&candidate, i, data, size);
        free(data);
    }
    if (ok && spool_path(path, sizeof(path), directory, "commit.pb")) {
        iot_edge_v1_ConfigCommit commit = iot_edge_v1_ConfigCommit_init_zero;
        data = spool_read_file(path, iot_edge_v1_ConfigCommit_size, &size, NULL);
        ok = data && decode_message(iot_edge_v1_ConfigCommit_fields, data, size, &commit) &&
             commit.sha256.size == 32U &&
             edge_memory_config_commit(active, &candidate, commit.revision, commit.sha256.bytes);
        free(data);
    } else {
        ok = false;
    }
    edge_memory_config_free(&candidate);
    return ok;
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

void edge_spool_read_checkpoint(const uint8_t platform_id[16], edge_checkpoint *out) {
    char uuid[37], path[192];
    edge_format_uuid_bytes(platform_id, uuid);
    out->size = 0;
    struct stat info;
    if (!spool_path(path, sizeof(path), EDGE_DTU_CONFIG_ROOT, uuid) || stat(path, &info))
        return;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || (uint64_t)info.st_size > sizeof(out->bytes) ||
        !spool_read_into(path, out->bytes, (size_t)info.st_size)) {
        edge_syslog(LOG_ERR, "cannot read DTU checkpoint for %s", uuid);
        return;
    }
    out->size = (size_t)info.st_size;
}

static void decode_checkpoint(edge_spool *spool, const uint8_t *bytes, size_t total) {
    size_t offset = 8U, size;
    const uint8_t *part;
    edge_memory_config_set candidate = {0};
    bool ok = total >= 12U && memcmp(bytes, "EDTU0001", 8U) == 0 &&
              checkpoint_part(bytes, total, &offset, &part, &size) &&
              restore_begin(&candidate, part, size);
    for (uint32_t i = 0; ok && i < candidate.item_count; ++i)
        ok = checkpoint_part(bytes, total, &offset, &part, &size) &&
             restore_config_item(&candidate, i, part, size);
    if (!ok || offset != total ||
        !edge_memory_config_commit(&spool->active_config, &candidate, candidate.revision,
                                   candidate.digest))
        edge_syslog(LOG_ERR, "invalid DTU checkpoint rejected for %s", spool->directory);
    edge_memory_config_free(&candidate);
}

void edge_spool_restore_checkpoint(edge_spool *spool, const edge_checkpoint *checkpoint) {
    if (checkpoint->size)
        decode_checkpoint(spool, checkpoint->bytes, checkpoint->size);
}

bool edge_spool_restore_config(edge_spool *spool, const char *uuid) {
    char active[192], previous[192];
    if (!spool_path(active, sizeof(active), spool->directory, "active") ||
        !spool_path(previous, sizeof(previous), spool->directory, "active.previous"))
        return false;
    /* An interrupted swap can leave both directories. Do not discard the
     * fallback until the replacement's items and commit have been verified. */
    if (access(active, F_OK) == 0 && !load_snapshot(active, &spool->active_config)) {
        edge_syslog(LOG_WARNING, "discarded incomplete tmpfs active configuration for platform %s", uuid);
        edge_log_local_fault(spool->platform_id, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 11U);
        spool_remove_tree(active);
    }
    if (access(previous, F_OK) == 0) {
        if (!spool->active_config.revision && load_snapshot(previous, &spool->active_config)) {
            if (rename(previous, active) != 0)
                return false;
        } else {
            spool_remove_tree(previous);
        }
    }
    return true;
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
    if (access(previous, F_OK) == 0 && access(active, F_OK) != 0 &&
        rename(previous, active) != 0)
        goto discard;
    if (!spool_remove_tree(previous))
        goto discard;
    const bool had_active = rename(active, previous) == 0;
    if (!had_active && errno != ENOENT)
        goto discard;
    const bool promoted = rename(staging, active) == 0;
    if (promoted) {
        if (!checkpoint.directory || spool_file_publish(&checkpoint)) {
            spool_remove_tree(previous);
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
        const edge_memory_config_set *config = &spool->staging_config;
        bool required = access(path, F_OK) == 0;
        if (!required && errno != ENOENT)
            return false;
        for (uint32_t i = 0; !required && i < config->item_count; ++i)
            required = config->items[i].requires_checkpoint;
        if (required) {
            edge_spool restored = {0};
            size_t size;
            uint8_t *bytes = spool_read_file(path, EDGE_DTU_CHECKPOINT_MAX, &size, NULL);
            if (bytes) {
                decode_checkpoint(&restored, bytes, size);
                free(bytes);
                if (!restored.active_config.revision) return false;
            } else if (errno != ENOENT) {
                return false;
            }
            *committed = restored.active_config.revision == config->revision &&
                         !memcmp(restored.active_config.digest, config->digest, 32);
            edge_memory_config_free(&restored.active_config);
        } else {
            *committed = true;
        }
        if (*committed)
            return spool_remove_tree(previous);
        if (rename(active, staging))
            return false;
    }
    if (access(active, F_OK) == 0)
        return true;
    return errno == ENOENT && (!rename(previous, active) || errno == ENOENT);
}
