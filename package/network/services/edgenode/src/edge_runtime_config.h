#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edge.pb.h"
#include "edge_memory.h"

typedef struct {
    uint64_t revision;
    uint8_t digest[32];
    iot_edge_v1_ConfigItem *items;
    uint32_t item_count;
    uint32_t endpoint_count;
    uint32_t device_count;
    struct edge_config_index *index; /* Loaded snapshots only. */
} edge_runtime_config;

/* A copyable cursor over one device's points and SL651 metadata, in snapshot
 * order. Borrows both config and id. Items-only configs need no preparation. */
typedef struct {
    const edge_runtime_config *config;
    const uint8_t *id;
    uint32_t next, end;
} edge_device_items;

edge_device_items edge_runtime_config_device_items(const edge_runtime_config *config,
                                                   const uint8_t id[16]);
const iot_edge_v1_ConfigItem *edge_device_items_next(edge_device_items *items);

void edge_runtime_config_free(edge_runtime_config *config);

/*
 * Decodes and validates one complete staging/active nanopb snapshot. The caller
 * swaps this result into the live runtime only after the spool commit succeeds.
 */
bool edge_runtime_config_load(edge_runtime_config *output,
                              const edge_memory_config_set *snapshot,
                              char *error, size_t error_size);

const iot_edge_v1_EndpointConfig *
edge_runtime_config_endpoint(const edge_runtime_config *config, const uint8_t id[16]);

const iot_edge_v1_DeviceConfig *
edge_runtime_config_device(const edge_runtime_config *config, const uint8_t id[16]);
