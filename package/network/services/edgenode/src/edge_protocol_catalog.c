#include "edge_protocol_catalog.h"

/* Order is visible on the wire. */
#define DESCRIBE(id, name, log, point, model, exchange, capabilities) \
    {iot_edge_v1_Protocol_PROTOCOL_##id, EDGE_DEVICE_##id, name, log, \
     iot_edge_v1_ConfigItem_##point##_tag, EDGE_MODEL_##model | (capabilities)},
static const edge_acq_protocol_descriptor protocols[] = {
    EDGE_PROTOCOLS(DESCRIBE)
};
#undef DESCRIBE

enum { PROTOCOL_COUNT = sizeof(protocols) / sizeof(protocols[0]) };

const edge_acq_protocol_descriptor *edge_acq_protocol_info(iot_edge_v1_Protocol protocol) {
    for (size_t i = 0; i < PROTOCOL_COUNT; ++i)
        if (protocols[i].wire_protocol == protocol)
            return &protocols[i];
    return NULL;
}

bool edge_protocol_supported(iot_edge_v1_Protocol protocol) {
    return edge_acq_protocol_info(protocol) != NULL;
}

const char *edge_protocol_name(iot_edge_v1_Protocol protocol) {
    const edge_acq_protocol_descriptor *info = edge_acq_protocol_info(protocol);
    return info ? info->name : "unknown";
}

void edge_protocol_capabilities(iot_edge_v1_CapabilityReport *report) {
    _Static_assert(PROTOCOL_COUNT <= sizeof(report->supported_protocols) /
                                     sizeof(report->supported_protocols[0]),
                   "capability protocol array is too small");
    report->supported_protocols_count = PROTOCOL_COUNT;
    for (size_t i = 0; i < PROTOCOL_COUNT; ++i)
        report->supported_protocols[i] = protocols[i].wire_protocol;
}
