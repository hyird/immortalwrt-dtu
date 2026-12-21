#include "edge_protocol_catalog.h"

/* Order is visible on the wire. Passive SL651 and external IO use their
 * own schedulers, not the request/response device driver. */
static const edge_acq_protocol_descriptor protocols[] = {
    {iot_edge_v1_Protocol_PROTOCOL_MODBUS, EDGE_DEVICE_MODBUS, "Modbus", "modbus",
     iot_edge_v1_ConfigItem_modbus_register_tag},
    {iot_edge_v1_Protocol_PROTOCOL_S7, EDGE_DEVICE_S7, "S7", "s7",
     iot_edge_v1_ConfigItem_s7_area_tag},
    {iot_edge_v1_Protocol_PROTOCOL_SL651, EDGE_DEVICE_MODBUS, "SL651", "sl651",
     iot_edge_v1_ConfigItem_sl651_element_tag},
    {iot_edge_v1_Protocol_PROTOCOL_MC, EDGE_DEVICE_MC, "MC", "mc",
     iot_edge_v1_ConfigItem_industrial_point_tag},
    {iot_edge_v1_Protocol_PROTOCOL_FINS, EDGE_DEVICE_FINS, "FINS", "fins",
     iot_edge_v1_ConfigItem_industrial_point_tag},
    {iot_edge_v1_Protocol_PROTOCOL_DLT645, EDGE_DEVICE_DLT645, "DLT645", "dlt645",
     iot_edge_v1_ConfigItem_industrial_point_tag},
    {iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO, EDGE_DEVICE_MODBUS, "ExternalIO", "external-io",
     iot_edge_v1_ConfigItem_external_io_tag},
};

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
