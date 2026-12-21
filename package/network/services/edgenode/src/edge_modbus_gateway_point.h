#pragma once

#include "edge_modbus_gateway.h"

/* Keep existing 64-bit type codes; append native-width register encodings. */
enum {
    EDGE_GATEWAY_BOOL = 2, EDGE_GATEWAY_INT64 = 3, EDGE_GATEWAY_UINT64 = 4,
    EDGE_GATEWAY_DOUBLE = 5, EDGE_GATEWAY_INT16 = 6, EDGE_GATEWAY_UINT16 = 7,
    EDGE_GATEWAY_INT32 = 8, EDGE_GATEWAY_UINT32 = 9, EDGE_GATEWAY_FLOAT32 = 10,
    EDGE_GATEWAY_BCD = 11, EDGE_GATEWAY_BCD_SIGNED = 12
};

static inline unsigned native_words(unsigned type) {
    switch (type) {
    case EDGE_GATEWAY_BOOL: case EDGE_GATEWAY_INT16: case EDGE_GATEWAY_UINT16: return 1;
    case EDGE_GATEWAY_INT32: case EDGE_GATEWAY_UINT32: case EDGE_GATEWAY_FLOAT32: return 2;
    case EDGE_GATEWAY_INT64: case EDGE_GATEWAY_UINT64: case EDGE_GATEWAY_DOUBLE: return 4;
    default: return 0;
    }
}

/* The map keeps only this pointer-free projection, never a config snapshot. */
typedef struct {
    double scale;
    int32_t decimals;
    uint16_t native_type, raw_type, width, digits;
    bool writable, external_io, derived;
} edge_gateway_encoding;

/* A borrowed view of one source. Only management pages need source_address. */
typedef struct {
    const iot_edge_v1_DeviceConfig *owner;
    const uint8_t *device;
    const char *element, *name, *unit, *source_type;
    bool enabled, source_writable;
    edge_gateway_encoding encoding;
    char source_address[sizeof(((iot_edge_v1_ModbusGatewayPoint *)0)->source_address)];
} edge_gateway_definition;

typedef enum {
    EDGE_GATEWAY_COUNT_ONLY, EDGE_GATEWAY_MAPPING, EDGE_GATEWAY_REPORT
} edge_gateway_projection;

bool edge_gateway_define(const edge_runtime_config *config, const iot_edge_v1_ConfigItem *item,
                         edge_gateway_definition *definition, edge_gateway_projection projection);
