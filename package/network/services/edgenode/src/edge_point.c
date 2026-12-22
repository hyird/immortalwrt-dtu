#include "edge_point.h"

static const uint8_t *project(const iot_edge_v1_ConfigItem *item, edge_point_view *view) {
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag: {
        const iot_edge_v1_ModbusRegisterConfig *p = &item->item.modbus_register;
        if (view) *view = (edge_point_view){p->device_id.bytes, p->element_id, p->name, p->unit,
            p->writable, {p->data_type, p->byte_order, p->scale, p->decimals, (size_t)p->quantity * 2U, NULL}};
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    case iot_edge_v1_ConfigItem_industrial_point_tag: {
        const iot_edge_v1_IndustrialPointConfig *p = &item->item.industrial_point;
        if (view) *view = (edge_point_view){p->device_id.bytes, p->element_id, p->name, p->unit,
            p->writable, {p->data_type, p->byte_order, p->scale, p->decimals, 0, p}};
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    case iot_edge_v1_ConfigItem_s7_area_tag: {
        const iot_edge_v1_S7AreaConfig *p = &item->item.s7_area;
        if (view) *view = (edge_point_view){p->device_id.bytes, p->element_id, p->name, p->unit,
            p->writable, {p->data_type, "BIG_ENDIAN", p->scale, p->decimals, p->size, NULL}};
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    case iot_edge_v1_ConfigItem_sl651_element_tag: {
        const iot_edge_v1_Sl651ElementConfig *p = &item->item.sl651_element;
        if (view) *view = (edge_point_view){p->device_id.bytes, p->element_id, p->name, p->unit,
            p->writable, {.type = p->encoding, .scale = 1, .decimals = -1}};
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    case iot_edge_v1_ConfigItem_external_io_tag: {
        const iot_edge_v1_ExternalIoPointConfig *p = &item->item.external_io;
        if (view) {
            const char *type = p->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI ? "FLOAT64" : "BOOL";
            *view = (edge_point_view){p->device_id.bytes, p->point_id, p->name, p->unit,
                p->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO,
                {.type = type, .scale = 1, .decimals = -1}};
        }
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    case iot_edge_v1_ConfigItem_derived_point_tag: {
        const iot_edge_v1_DerivedPointConfig *p = &item->item.derived_point;
        if (view) {
            const char *type = p->data_type[0] ? p->data_type : p->boolean_result ? "BOOL" : "FLOAT64";
            *view = (edge_point_view){p->device_id.bytes, p->point_id, p->name, p->unit, false,
                {.type = type, .scale = 1, .decimals = -1}};
        }
        return p->device_id.size == 16 ? p->device_id.bytes : NULL;
    }
    default:
        if (view) *view = (edge_point_view){0};
        return NULL;
    }
}

edge_point_view edge_point_describe(const iot_edge_v1_ConfigItem *item) {
    edge_point_view view;
    project(item, &view);
    return view;
}

const uint8_t *edge_point_device_id(const iot_edge_v1_ConfigItem *item) {
    return project(item, NULL);
}
