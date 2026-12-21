#pragma once

#include "edge_runtime_config.h"

/* Pointer-free local sample; independent of platform telemetry negotiation. */
typedef struct {
    uint8_t device_id[16];
    char element_id[65];
    iot_edge_v1_ScalarValue value;
    bool valid;
    int64_t observed_at_ms;
} edge_acquisition_sample;

typedef struct {
    const uint8_t *platform_id;
    uint16_t priority;
    bool bootstrap;
    bool raw_telemetry;
    bool external_io;
    const edge_runtime_config *config;
} edge_acquisition_source;
