#include "edge_modbus_gateway_point.h"
#include "edge_derived.h"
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

static void point_source(edge_gateway_definition *point, const uint8_t device[16],
                         const char *element, const char *name, const char *unit, const char *type) {
    point->device = device;
    point->element = element;
    point->name = name;
    point->unit = unit;
    point->source_type = type;
}

bool edge_gateway_define(const edge_runtime_config *config, const iot_edge_v1_ConfigItem *item,
                         edge_gateway_definition *point, edge_gateway_projection projection) {
    const bool report = projection == EDGE_GATEWAY_REPORT;
    *point = (edge_gateway_definition){.encoding = {.scale = 1, .decimals = -1}};
    edge_gateway_encoding *encoding = &point->encoding;
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag: {
        const iot_edge_v1_ModbusRegisterConfig *value = &item->item.modbus_register;
        point_source(point, value->device_id.bytes, value->element_id, value->name, value->unit,
                     value->data_type);
        point->source_writable = value->writable;
        encoding->scale = value->scale;
        encoding->decimals = value->decimals;
        if (report)
            snprintf(point->source_address, sizeof(point->source_address), "%s:%u",
                     value->register_type, value->address);
        break;
    }
    case iot_edge_v1_ConfigItem_s7_area_tag: {
        const iot_edge_v1_S7AreaConfig *value = &item->item.s7_area;
        point_source(point, value->device_id.bytes, value->element_id, value->name, value->unit,
                     value->data_type);
        point->source_writable = value->writable;
        encoding->scale = value->scale;
        encoding->decimals = value->decimals;
        if (report)
            snprintf(point->source_address, sizeof(point->source_address), "%s DB%u %u.%u",
                     value->area, value->db_number, value->start, value->start_bit);
        break;
    }
    case iot_edge_v1_ConfigItem_industrial_point_tag: {
        const iot_edge_v1_IndustrialPointConfig *value = &item->item.industrial_point;
        point_source(point, value->device_id.bytes, value->element_id, value->name, value->unit,
                     value->data_type);
        point->source_writable = value->writable;
        encoding->scale = value->scale;
        encoding->decimals = value->decimals;
        encoding->width = (uint16_t)value->length;
        encoding->digits = (uint16_t)value->digits;
        if (report) {
            if (value->identifier[0])
                edge_copy_text(point->source_address, sizeof(point->source_address), value->identifier);
            else
                snprintf(point->source_address, sizeof(point->source_address), "%s:%u.%u",
                         value->area, value->address, value->bit);
        }
        break;
    }
    case iot_edge_v1_ConfigItem_sl651_element_tag: {
        const iot_edge_v1_Sl651ElementConfig *value = &item->item.sl651_element;
        point_source(point, value->device_id.bytes, value->element_id, value->name, value->unit,
                     value->encoding);
        /* Report the configured flag, but passive SL651 has no write path. */
        point->source_writable = value->writable;
        encoding->native_type = !strcmp(value->encoding, "BCD") ? EDGE_GATEWAY_DOUBLE : 0;
        if (report)
            snprintf(point->source_address, sizeof(point->source_address), "FC%s %s:%u",
                     value->function_code, value->fixed_position ? "offset" : "guide-length",
                     value->fixed_position ? value->byte_offset : value->guide.size);
        break;
    }
    case iot_edge_v1_ConfigItem_external_io_tag: {
        const iot_edge_v1_ExternalIoPointConfig *value = &item->item.external_io;
        point_source(point, value->device_id.bytes, value->point_id, value->name, value->unit,
                     value->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI ? "FLOAT64" : "BOOL");
        point->source_writable = value->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO;
        encoding->external_io = true;
        if (report)
            edge_copy_text(point->source_address, sizeof(point->source_address), value->channel);
        break;
    }
    case iot_edge_v1_ConfigItem_derived_point_tag: {
        const iot_edge_v1_DerivedPointConfig *value = &item->item.derived_point;
        point_source(point, value->device_id.bytes, value->point_id, value->name, value->unit,
                     value->data_type[0] ? value->data_type : value->boolean_result ? "BOOL" : "FLOAT64");
        encoding->derived = true;
        if (report)
            edge_copy_text(point->source_address, sizeof(point->source_address), value->kind);
        break;
    }
    default:
        return false;
    }
    point->owner = edge_runtime_config_device(config, point->device);
    if (!point->owner) return false;
    if (projection == EDGE_GATEWAY_COUNT_ONLY) return true;
    if (point->owner->enabled) {
        const iot_edge_v1_EndpointConfig *endpoint =
            edge_runtime_config_endpoint(config, point->owner->endpoint_id.bytes);
        point->enabled = endpoint && endpoint->enabled;
    }
    if (!point->enabled && !report) return false;
    if (item->which_item != iot_edge_v1_ConfigItem_sl651_element_tag) {
        encoding->writable = point->source_writable;
        if (!encoding->derived || edge_derived_validate(&item->item.derived_point))
            scalar_encoding(encoding, point->source_type);
    }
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
