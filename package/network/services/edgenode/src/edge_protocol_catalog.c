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

void edge_protocol_capabilities(iot_edge_v1_CapabilityReport *report, bool external_io) {
    _Static_assert(PROTOCOL_COUNT <= sizeof(report->supported_protocols) /
                                     sizeof(report->supported_protocols[0]),
                   "capability protocol array is too small");
    report->supported_protocols_count = 0;
    for (size_t i = 0; i < PROTOCOL_COUNT; ++i) {
        const iot_edge_v1_Protocol protocol = protocols[i].wire_protocol;
        /* Pre-IO v6 peers reject the entire envelope above six entries. */
        if (protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO && !external_io)
            continue;
        report->supported_protocols[report->supported_protocols_count++] = protocol;
    }
}
