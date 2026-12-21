#pragma once

#include "edge.pb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Borrowed from a configured point. Industrial widths and meter formats are
 * defined by the industrial point itself; other writes use the configured span. */
typedef struct {
    const char *type;
    const char *byte_order;
    double scale;
    int32_t decimals;
    size_t span;
    const iot_edge_v1_IndustrialPointConfig *industrial;
} edge_acq_scalar_format;

/* The destination is part of a zero-initialized telemetry value. */
bool edge_acq_scalar_decode(const edge_acq_scalar_format *format,
                            const uint8_t *raw, size_t size, iot_edge_v1_ScalarValue *value);
bool edge_acq_scalar_encode(const edge_acq_scalar_format *format, const char *text,
                            uint8_t *output, size_t capacity, size_t *size);
