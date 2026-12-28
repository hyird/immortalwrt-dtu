#pragma once

#include "edge.pb.h"
#include "edge_device_runtime.h"

#include "edge_driver_registry.h"

typedef struct {
    iot_edge_v1_Protocol wire_protocol;
    edge_device_protocol device_protocol;
    const char *name;
    const char *log_source;
    pb_size_t point_item_tag;
    unsigned capabilities;
} edge_acq_protocol_descriptor;

bool edge_protocol_supported(iot_edge_v1_Protocol protocol);
const char *edge_protocol_name(iot_edge_v1_Protocol protocol);
const edge_acq_protocol_descriptor *edge_acq_protocol_info(iot_edge_v1_Protocol protocol);
void edge_protocol_capabilities(iot_edge_v1_CapabilityReport *report, bool external_io);
