#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edge.pb.h"

/* Industrial widths and meter formats are defined by the industrial point
 * itself; other writes use the configured span. */
typedef struct {
    const char *type;
    const char *byte_order;
    double scale;
    int32_t decimals;
    size_t span;
    const iot_edge_v1_IndustrialPointConfig *industrial;
} edge_acq_scalar_format;

typedef struct {
    const uint8_t *device_id;
    const char *element_id;
    const char *name;
    const char *unit;
    bool writable; /* Configured flag, not a promise that the driver can write. */
    edge_acq_scalar_format scalar;
} edge_point_view;

/* All pointers borrow the item. Non-points return an empty view. Only
 * request/response points have a wire format. */
edge_point_view edge_point_describe(const iot_edge_v1_ConfigItem *item);

/* For indexing: check ownership without projecting the scalar format. */
const uint8_t *edge_point_device_id(const iot_edge_v1_ConfigItem *item);
