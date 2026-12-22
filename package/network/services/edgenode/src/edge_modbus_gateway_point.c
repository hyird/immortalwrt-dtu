#include "edge_modbus_gateway_point.h"
#include "edge_derived.h"
#include "edge_point.h"
#include "edge_protocol_catalog.h"
#include "edge_util.h"

#include <stdio.h>
#include <string.h>

static uint16_t raw_type(const char *type) {
    if (!strcmp(type, "BOOL")) return EDGE_GATEWAY_BOOL;
    if (!strcmp(type, "INT8") || !strcmp(type, "INT16")) return EDGE_GATEWAY_INT16;
    if (!strcmp(type, "UINT8") || !strcmp(type, "BYTE") || !strcmp(type, "UINT16") ||
        !strcmp(type, "WORD")) return EDGE_GATEWAY_UINT16;
    if (!strcmp(type, "INT32")) return EDGE_GATEWAY_INT32;
    if (!strcmp(type, "UINT32") || !strcmp(type, "DWORD")) return EDGE_GATEWAY_UINT32;
    if (!strcmp(type, "INT64")) return EDGE_GATEWAY_INT64;
    if (!strcmp(type, "UINT64")) return EDGE_GATEWAY_UINT64;
    if (!strcmp(type, "FLOAT32") || !strcmp(type, "FLOAT") || !strcmp(type, "REAL"))
        return EDGE_GATEWAY_FLOAT32;
    if (!strcmp(type, "DOUBLE") || !strcmp(type, "FLOAT64") || !strcmp(type, "LREAL"))
        return EDGE_GATEWAY_DOUBLE;
    if (!strcmp(type, "BCD")) return EDGE_GATEWAY_BCD;
    if (!strcmp(type, "BCD_SIGNED")) return EDGE_GATEWAY_BCD_SIGNED;
    return 0;
}

static void scalar_encoding(edge_gateway_encoding *encoding, const char *type) {
    const uint16_t raw = raw_type(type);
    encoding->raw_type = raw;
    if (raw == EDGE_GATEWAY_BCD || raw == EDGE_GATEWAY_BCD_SIGNED) {
        /* Meter BCD uses its own byte width and precision. */
        encoding->native_type = EDGE_GATEWAY_DOUBLE;
        encoding->scale = 1;
        encoding->decimals = -1;
        return;
    }
    const bool byte = !strcmp(type, "INT8") || !strcmp(type, "UINT8") || !strcmp(type, "BYTE");
    encoding->width = byte ? 1 : (uint16_t)(native_words(raw) * 2);
    /* Acquisition leaves Bool, byte and 64-bit integer values unscaled. */
    if (byte || raw == EDGE_GATEWAY_BOOL || raw == EDGE_GATEWAY_INT64 || raw == EDGE_GATEWAY_UINT64) {
        encoding->scale = 1;
        encoding->decimals = -1;
    }
    const bool scaled_integer = encoding->scale != 1 &&
        (raw == EDGE_GATEWAY_INT16 || raw == EDGE_GATEWAY_UINT16 ||
         raw == EDGE_GATEWAY_INT32 || raw == EDGE_GATEWAY_UINT32);
    encoding->native_type = scaled_integer ? EDGE_GATEWAY_DOUBLE : raw;
}

static void report_address(edge_gateway_definition *point, const iot_edge_v1_ConfigItem *item) {
    char *address = point->source_address;
    const size_t size = sizeof(point->source_address);
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag: {
        const iot_edge_v1_ModbusRegisterConfig *value = &item->item.modbus_register;
        snprintf(address, size, "%s:%u", value->register_type, value->address);
        break;
    }
    case iot_edge_v1_ConfigItem_s7_area_tag: {
        const iot_edge_v1_S7AreaConfig *value = &item->item.s7_area;
        snprintf(address, size, "%s DB%u %u.%u", value->area, value->db_number,
                 value->start, value->start_bit);
        break;
    }
    case iot_edge_v1_ConfigItem_industrial_point_tag: {
        const iot_edge_v1_IndustrialPointConfig *value = &item->item.industrial_point;
        if (value->identifier[0])
            edge_copy_text(address, size, value->identifier);
        else
            snprintf(address, size, "%s:%u.%u", value->area, value->address, value->bit);
        break;
    }
    case iot_edge_v1_ConfigItem_sl651_element_tag: {
        const iot_edge_v1_Sl651ElementConfig *value = &item->item.sl651_element;
        snprintf(address, size, "FC%s %s:%u", value->function_code,
                 value->fixed_position ? "offset" : "guide-length",
                 value->fixed_position ? value->byte_offset : value->guide.size);
        break;
    }
    case iot_edge_v1_ConfigItem_external_io_tag:
        edge_copy_text(address, size, item->item.external_io.channel);
        break;
    case iot_edge_v1_ConfigItem_derived_point_tag:
        edge_copy_text(address, size, item->item.derived_point.kind);
        break;
    }
}

bool edge_gateway_define(const edge_runtime_config *config, const iot_edge_v1_ConfigItem *item,
                         edge_gateway_definition *point, edge_gateway_projection projection) {
    const edge_point_view source = edge_point_describe(item);
    const iot_edge_v1_DeviceConfig *owner = edge_runtime_config_device(config, source.device_id);
    if (!owner) return false;
    if (projection == EDGE_GATEWAY_COUNT_ONLY) return true;
    const bool report = projection == EDGE_GATEWAY_REPORT;
    *point = (edge_gateway_definition){
        .owner = owner, .device = source.device_id, .element = source.element_id,
        .name = source.name, .unit = source.unit, .source_type = source.scalar.type,
        .source_writable = source.writable,
        .encoding = {.scale = source.scalar.scale, .decimals = source.scalar.decimals}
    };
    if (report) report_address(point, item);
    if (point->owner->enabled) {
        const iot_edge_v1_EndpointConfig *endpoint =
            edge_runtime_config_endpoint(config, point->owner->endpoint_id.bytes);
        point->enabled = endpoint && endpoint->enabled;
    }
    if (!point->enabled && !report) return false;
    edge_gateway_encoding *encoding = &point->encoding;
    if (item->which_item == iot_edge_v1_ConfigItem_sl651_element_tag) {
        /* Report the configured flag, but passive SL651 has no write path. */
        if (!strcmp(source.scalar.type, "BCD")) encoding->native_type = EDGE_GATEWAY_DOUBLE;
        return true;
    }
    if (source.scalar.industrial) {
        encoding->width = (uint16_t)source.scalar.industrial->length;
        encoding->digits = (uint16_t)source.scalar.industrial->digits;
    }
    encoding->external_io = item->which_item == iot_edge_v1_ConfigItem_external_io_tag;
    encoding->derived = item->which_item == iot_edge_v1_ConfigItem_derived_point_tag;
    encoding->writable = source.writable;
    if (!encoding->derived || edge_derived_validate(&item->item.derived_point))
        scalar_encoding(encoding, source.scalar.type);
    return true;
}

static void report_definition(iot_edge_v1_ModbusGatewayPoint *point,
                              const edge_gateway_definition *definition) {
    point->device_id.size = 16;
    memcpy(point->device_id.bytes, definition->device, 16);
    edge_copy_text(point->device_name, sizeof(point->device_name), definition->owner->name);
    edge_copy_text(point->source_protocol, sizeof(point->source_protocol),
                   edge_protocol_name(definition->owner->protocol));
    edge_copy_text(point->element_id, sizeof(point->element_id), definition->element);
    edge_copy_text(point->name, sizeof(point->name), definition->name);
    edge_copy_text(point->unit, sizeof(point->unit), definition->unit);
    edge_copy_text(point->source_type, sizeof(point->source_type), definition->source_type);
    edge_copy_text(point->source_address, sizeof(point->source_address), definition->source_address);
    point->writable = definition->source_writable;
}

bool edge_modbus_gateway_points(const edge_modbus_gateway *map, const uint8_t platform[16],
                                const edge_runtime_config *config, bool enabled, bool listening,
                                const iot_edge_v1_ModbusGatewayRequest *request,
                                iot_edge_v1_ModbusGatewayResult *result, uint64_t now_ms) {
    if (!request->limit || request->limit > 8) {
        edge_copy_text(result->message, sizeof(result->message), "映射表每页必须为 1 - 8 个点位");
        return false;
    }
    result->offset = request->offset;
    for (uint32_t i = 0; i < config->item_count; ++i) {
        const bool on_page = result->total >= request->offset && result->points_count < request->limit;
        edge_gateway_definition definition;
        if (!edge_gateway_define(config, &config->items[i], &definition,
                                 on_page ? EDGE_GATEWAY_REPORT : EDGE_GATEWAY_COUNT_ONLY)) continue;
        ++result->total;
        if (!on_page) continue;
        iot_edge_v1_ModbusGatewayPoint *point = &result->points[result->points_count++];
        *point = (iot_edge_v1_ModbusGatewayPoint)iot_edge_v1_ModbusGatewayPoint_init_zero;
        report_definition(point, &definition);
        if (!edge_modbus_gateway_describe(map, platform, definition.device, definition.element,
                                          point, now_ms))
            edge_copy_text(point->state, sizeof(point->state), "unmapped");
        const bool unsupported = definition.source_type[0] && !definition.encoding.native_type;
        if (unsupported || !definition.enabled) {
            edge_copy_text(point->state, sizeof(point->state), unsupported ? "unsupported" : "disabled");
            point->has_mapping = false;
            point->value_address = point->value_words = 0;
            point->register_type[0] = 0;
        } else if (!enabled)
            edge_copy_text(point->state, sizeof(point->state), "gateway_disabled");
        else if (!listening)
            edge_copy_text(point->state, sizeof(point->state), "listener_error");
    }
    return true;
}
