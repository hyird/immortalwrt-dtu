#pragma once

#include "edge_modbus_gateway_point.h"

#define EDGE_GATEWAY_HASH_BUCKETS 256U

typedef struct {
    uint8_t platform[16], device[16];
    char element[65];
    bool active, ambiguous_write;
    uint8_t native_quality;
    uint16_t hash_next, value_address;
    uint32_t timeout_sec;
    uint64_t native_bits, observed_at_ms, received_at_ms;
    edge_gateway_encoding encoding;
} edge_gateway_point;

struct edge_modbus_gateway {
    size_t count;
    size_t capacity;
    edge_gateway_point *points;
    uint16_t *holding, *discrete;
    size_t holding_count, discrete_count;
    uint8_t unit_id;
    bool dirty;
    uint16_t buckets[EDGE_GATEWAY_HASH_BUCKETS];
};

/* Returns count when the identity has no reserved slot. */
size_t edge_gateway_find(const edge_modbus_gateway *gateway, const uint8_t platform[16],
                         const uint8_t device[16], const char *element);
