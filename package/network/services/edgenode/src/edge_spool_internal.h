#pragma once

#include "edge_spool.h"

/* Startup validates each source before replacing any recovered state. */
bool edge_spool_restore_config(edge_spool *spool, const char *uuid);
bool edge_spool_restore_outbox(edge_spool *spool, size_t maximum_bytes);

/* Global retention consults live priority metadata before reading cold files. */
#define EDGE_SPOOL_EVICTION_BUDGET 8U
void edge_spool_regular_added(void);
void edge_spool_id_name(const uint8_t id[16], char output[36]);
bool edge_spool_make_room(edge_spool *spool, size_t size);
static inline void edge_spool_resume_delivery(edge_spool *spool) {
    spool->resume_delivery = true;
    if (spool->schedule) spool->schedule(spool->context);
}
void edge_spool_register(edge_spool *spool);
void edge_spool_unregister(edge_spool *spool);
bool edge_spool_reserve(size_t incoming_bytes);
bool edge_spool_write(const char *directory, const char *name,
                      const uint8_t *data, size_t size);
bool edge_spool_parse_id(const char *name, uint8_t id[16]);
