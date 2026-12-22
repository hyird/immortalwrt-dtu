#pragma once

#include <dirent.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edge_memory.h"
#include "edge_paths.h"
#include "edge_protocol.h"

typedef struct {
    char directory[160];
    uint8_t platform_id[16];
    edge_memory_config_set staging_config;
    edge_memory_config_set active_config;
    edge_memory_outbox outbox;
    DIR *restore;
    size_t pending_room;
    bool resume_delivery;
    void (*schedule)(void *context);
    void *context;
} edge_spool;

/* Flash is read by a supervised worker. The shared result is sparse: only
 * the bytes actually read occupy pages. Never put this type on the stack. */
#define EDGE_DTU_CHECKPOINT_MAX (1024U * 1024U)
typedef struct {
    size_t size;
    uint8_t bytes[EDGE_DTU_CHECKPOINT_MAX];
} edge_checkpoint;
/* Resolve a companion publication after validating the recovery sources
 * but before removing or renaming either snapshot. */
bool edge_spool_read_checkpoint(const uint8_t platform_id[16], edge_checkpoint *out,
                                bool (*resolve)(const char *directory, bool rollback_active));
bool edge_spool_restore_checkpoint(edge_spool *spool, const edge_checkpoint *checkpoint);

/* Restore before accepting writes or delivering messages. Each step consumes
 * at most one batch; free also closes an interrupted directory scan. */
bool edge_spool_open(edge_spool *spool, const uint8_t platform_id[16],
                     size_t outbox_maximum_bytes);
typedef enum { EDGE_RESTORE_ERROR, EDGE_RESTORE_MORE, EDGE_RESTORE_DONE } edge_restore_result;
edge_restore_result edge_spool_restore_step(edge_spool *spool);
void edge_spool_free(edge_spool *spool);

bool edge_spool_config_begin(edge_spool *spool, uint64_t revision,
                             uint32_t item_count, const uint8_t digest[32]);
/* The encoded bytes are copied before returning; scratch is caller-owned. */
bool edge_spool_config_put(edge_spool *spool, iot_edge_v1_ConfigItem *item,
                           uint8_t *scratch, size_t capacity);
/* Checks completeness, revision and ordered digest without consuming staging. */
bool edge_spool_config_valid(const edge_spool *spool, uint64_t revision,
                             const uint8_t digest[32]);
/* The caller freezes staging until publication is resolved. Only the parent
 * promotes the corresponding in-memory snapshot. */
bool edge_spool_config_persist(const edge_spool *spool, uint64_t revision,
                               const uint8_t digest[32]);
bool edge_spool_config_recover(const edge_spool *spool, bool *committed);

bool edge_spool_outbox_put(edge_spool *spool, const uint8_t message_id[16],
                           const uint8_t *envelope, size_t envelope_size);
/* Both successes retain a durable entry, but only INSERTED owns this wire. */
typedef enum {
    EDGE_SPOOL_REJECTED = 0,
    EDGE_SPOOL_INSERTED,
    EDGE_SPOOL_DUPLICATE,
} edge_spool_put_result;

edge_spool_put_result edge_spool_outbox_put_priority(edge_spool *spool,
    const uint8_t message_id[16], const uint8_t *envelope, size_t envelope_size,
    bool priority);
const edge_memory_message *edge_spool_outbox_first(edge_spool *spool);
const edge_memory_message *edge_spool_outbox_next(edge_spool *spool,
                                                  uint64_t now_ms);
bool edge_spool_outbox_timed_out(const edge_spool *spool,
                                 uint64_t now_ms, uint32_t timeout_ms);
bool edge_spool_outbox_retry(edge_spool *spool, const uint8_t message_id[16]);
void edge_spool_outbox_reset(edge_spool *spool);
bool edge_spool_outbox_ack(edge_spool *spool, const uint8_t message_id[16]);
/* Reserve checks never walk the filesystem. The owner schedules one bounded
 * step on the next loop turn for each coalesced maintenance notification. */
void edge_spool_set_maintenance(edge_spool *spool, void (*schedule)(void *), void *context);
bool edge_spool_maintain(edge_spool *spool);
void edge_spool_maintenance_step(edge_spool *spool);
