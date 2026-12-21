#define _GNU_SOURCE

#include "edge_acquisition_driver.h"
#include "edge_acquisition_scalar.h"
#include "edge_industrial.h"
#include "edge_s7.h"
#include "edge_util.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>
#include <syslog.h>

typedef struct {
    const char *element_id;
    const char *name;
    const char *unit;
    bool writable;
    edge_acq_scalar_format scalar;
} point_definition;

static point_definition describe_point(const iot_edge_v1_ConfigItem *item) {
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag: {
        const iot_edge_v1_ModbusRegisterConfig *p = &item->item.modbus_register;
        return (point_definition){p->element_id, p->name, p->unit, p->writable,
            {p->data_type, p->byte_order, p->scale, p->decimals, (size_t)p->quantity * 2U, NULL}};
    }
    case iot_edge_v1_ConfigItem_industrial_point_tag: {
        const iot_edge_v1_IndustrialPointConfig *p = &item->item.industrial_point;
        return (point_definition){p->element_id, p->name, p->unit, p->writable,
            {p->data_type, p->byte_order, p->scale, p->decimals, 0, p}};
    }
    default: {
        const iot_edge_v1_S7AreaConfig *p = &item->item.s7_area;
        return (point_definition){p->element_id, p->name, p->unit, p->writable,
            {p->data_type, "BIG_ENDIAN", p->scale, p->decimals, p->size, NULL}};
    }
    }
}

static void device_fault(const edge_acquisition_device *device, edge_local_fault fault,
                         unsigned reason) {
    edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                         (unsigned)device->config->protocol, fault, reason);
}

uint8_t edge_acq_modbus_function(const char *type) {
    if (strcmp(type, "COIL") == 0)
        return 1U;
    if (strcmp(type, "DISCRETE_INPUT") == 0)
        return 2U;
    if (strcmp(type, "HOLDING_REGISTER") == 0)
        return 3U;
    if (strcmp(type, "INPUT_REGISTER") == 0)
        return 4U;
    return 0U;
}

static edge_modbus_transport modbus_transport(const edge_acquisition_device *device) {
    return strcmp(device->config->modbus_mode, "RTU") == 0
               ? EDGE_MODBUS_RTU : EDGE_MODBUS_TCP;
}

static edge_s7_area s7_area(const char *area) {
    if (strcmp(area, "DB") == 0 || strcmp(area, "V") == 0)
        return EDGE_S7_AREA_DB;
    if (strcmp(area, "MK") == 0)
        return EDGE_S7_AREA_FLAGS;
    if (strcmp(area, "PE") == 0)
        return EDGE_S7_AREA_INPUTS;
    if (strcmp(area, "PA") == 0)
        return EDGE_S7_AREA_OUTPUTS;
    if (strcmp(area, "CT") == 0)
        return EDGE_S7_AREA_COUNTER;
    return EDGE_S7_AREA_TIMER;
}

static edge_s7_address s7_address(const iot_edge_v1_S7AreaConfig *point) {
    edge_s7_address address = {.area = s7_area(point->area),
                               .db_number = (uint16_t)(strcmp(point->area, "V") == 0
                                                          ? 1U : point->db_number),
                               .start_byte = point->start,
                               .start_bit = (uint8_t)point->start_bit,
                               .size = (uint16_t)point->size,
                               .bit_access = strcmp(point->data_type, "BOOL") == 0};
    return address;
}

void edge_acq_release_response(edge_acquisition_response *response) {
    while (response != NULL && --response->references == 0U) {
        edge_acquisition_response *previous = response->previous;
        free(response);
        response = previous;
    }
}

static bool retain_read_response(edge_acquisition_device *device,
                                 const uint8_t *request, size_t request_size,
                                 const uint8_t *bytes, size_t size, bool continuation) {
    if (size == 0U || size > 8192U || request_size > 4096U) {
        device_fault(device, EDGE_LOCAL_FAULT_CAPTURE, 1U);
        return false;
    }
    edge_acquisition_response *response = malloc(sizeof(*response) + size + request_size);
    if (response == NULL) {
        device_fault(device, EDGE_LOCAL_FAULT_CAPTURE, 2U);
        return false;
    }
    response->references = 1U;
    /* A continuation takes ownership of the device's preceding frame. */
    response->previous = continuation ? device->read_response : NULL;
    response->sequence = ++device->response_sequence;
    response->size = size;
    response->request_size = request_size;
    response->observed_at_ms = device->received_packet_time;
    memcpy(response->packet_id, device->received_packet_id, 16);
    memcpy(response->bytes, bytes, size);
    memcpy(response->bytes + size, request, request_size);
    if (!continuation)
        edge_acq_release_response(device->read_response);
    device->read_response = response;
    return true;
}

static edge_io_result prepare_industrial(edge_acquisition_device *device) {
    if (device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_FINS &&
        device->industrial_generation != device->link->generation)
        return edge_acq_device_handshake(device);
    return EDGE_IO_OK;
}

static edge_io_result read_industrial_point(edge_acquisition_device *device,
    const iot_edge_v1_IndustrialPointConfig *point, edge_device_sample *sample) {
    const edge_io_result ready = prepare_industrial(device);
    if (ready != EDGE_IO_OK) return ready;
    const size_t width = edge_industrial_width(point);
    uint8_t request[EDGE_INDUSTRIAL_MAX_FRAME], response[EDGE_INDUSTRIAL_MAX_FRAME];
    size_t wire_size = 0, total = 0;
    for (unsigned sequence = 0; sequence <= 255; ++sequence) {
        size_t request_size = edge_industrial_request(device->config, &device->industrial, point,
            ++device->transaction, (uint8_t)sequence, NULL, 0, request, sizeof(request));
        size_t response_size = 0, count = 0; bool more = false;
        if (!request_size) return EDGE_IO_PROTOCOL_ERROR;
        const edge_io_result exchanged =
            edge_acq_exchange(device, request, request_size, response, sizeof(response), &response_size);
        if (exchanged != EDGE_IO_OK)
            return exchanged == EDGE_IO_DEFERRED ? exchanged : EDGE_IO_NO_RESPONSE;
        const bool decoded = edge_industrial_response(
            device->config, request, request_size, response, response_size,
            sample->bytes + total, sizeof(sample->bytes) - total, &count, &more);
        if (!decoded || response_size > 4096 - wire_size) {
            device_fault(device, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, decoded ? 2U : 1U);
            edge_acq_debug_request_status(device, "failed", "industrial_read_invalid", true);
            close_fd(&device->link->fd);
            return EDGE_IO_OFFLINE;
        }
        if (!retain_read_response(device, request, request_size, response, response_size, sequence != 0))
            return EDGE_IO_PROTOCOL_ERROR;
        wire_size += response_size;
        total += count;
        if (total > width || (more && total == width)) return EDGE_IO_PROTOCOL_ERROR;
        edge_acq_debug_request_status(device, "success", "", true);
        if (!more) {
            if (total != width) return EDGE_IO_PROTOCOL_ERROR;
            sample->size = total;
            return EDGE_IO_OK;
        }
    }
    return EDGE_IO_PROTOCOL_ERROR;
}

static edge_io_result read_modbus_range(edge_acquisition_device *device,
                                        uint8_t function, uint16_t address,
                                        uint16_t quantity, uint8_t *data,
                                        size_t capacity, size_t *data_size) {
    edge_modbus_request request = {
        .transport = modbus_transport(device),
        .transaction_id = ++device->transaction,
        .unit_id = (uint8_t)device->config->modbus_slave_id,
        .function = function,
        .address = address,
        .quantity = quantity};
    uint8_t output[EDGE_MODBUS_MAX_FRAME];
    uint8_t response[EDGE_MODBUS_MAX_FRAME];
    size_t output_size = 0U;
    size_t response_size = 0U;
    uint8_t exception = 0U;
    if (request.function == 0U ||
        edge_modbus_build_read(&request, output, sizeof(output), &output_size) != EDGE_MODBUS_OK)
        return EDGE_IO_PROTOCOL_ERROR;
    const edge_io_result exchanged =
        edge_acq_exchange(device, output, output_size, response, sizeof(response), &response_size);
    if (exchanged != EDGE_IO_OK)
        return exchanged;
    const edge_modbus_result parsed = edge_modbus_parse_response(
        &request, response, response_size, NULL, 0U, data, capacity, data_size, &exception);
    edge_acq_debug_request_status(device, parsed == EDGE_MODBUS_OK ? "success" : "failed",
        parsed == EDGE_MODBUS_OK ? "" : "modbus_exception_or_invalid_response", true);
    if (parsed != EDGE_MODBUS_OK) {
        device_fault(device, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, ((unsigned)parsed << 8U) | exception);
        return EDGE_IO_PROTOCOL_ERROR;
    }
    if (!retain_read_response(device, output, output_size, response, response_size, false))
        return EDGE_IO_PROTOCOL_ERROR;
    return EDGE_IO_OK;
}

static edge_io_result read_modbus_point(edge_acquisition_device *device,
                                        const iot_edge_v1_ModbusRegisterConfig *point,
                                        edge_device_sample *sample) {
    const uint8_t function = edge_acq_modbus_function(point->register_type);
    const edge_io_result result = read_modbus_range(
        device, function, (uint16_t)point->address, (uint16_t)point->quantity,
        sample->bytes, sizeof(sample->bytes), &sample->size);
    if (result == EDGE_IO_OK && (function == 1U || function == 2U) && sample->size != 0U) {
        sample->bytes[0] &= 1U;
        sample->size = 1U;
    }
    return result;
}

static edge_io_result read_s7_point(edge_acquisition_device *device,
                                    const iot_edge_v1_S7AreaConfig *point,
                                    edge_device_sample *sample) {
    const edge_s7_address address = s7_address(point);
    const uint16_t reference = ++device->s7_reference;
    uint8_t output[EDGE_S7_MAX_FRAME];
    uint8_t response[EDGE_S7_MAX_FRAME];
    const size_t output_size = edge_s7_build_read(reference, &address, output, sizeof(output));
    size_t response_size = 0U;
    uint8_t return_code = 0U;
    if (output_size == 0U)
        return EDGE_IO_OFFLINE; /* Local request construction failed; nothing was sent. */
    const edge_io_result exchanged =
        edge_acq_exchange(device, output, output_size, response, sizeof(response), &response_size);
    if (exchanged != EDGE_IO_OK)
        return exchanged;
    const edge_s7_result result = edge_s7_parse_read(response, response_size, reference, &address,
                                                     sample->bytes, sizeof(sample->bytes),
                                                     &sample->size, &return_code);
    edge_acq_debug_request_status(device, result == EDGE_S7_OK ? "success" : "failed",
        result == EDGE_S7_OK ? "" : "s7_exception_or_invalid_response", true);
    if (result != EDGE_S7_OK) {
        device_fault(device, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, ((unsigned)result << 8U) | return_code);
        return EDGE_IO_PROTOCOL_ERROR;
    }
    if (!retain_read_response(device, output, output_size, response, response_size, false))
        return EDGE_IO_PROTOCOL_ERROR;
    if (address.bit_access && sample->size != 0U) {
        sample->bytes[0] = sample->bytes[0] != 0U;
        sample->size = 1U;
    }
    return EDGE_IO_OK;
}

void edge_acq_fill_point_value(edge_acquisition_device *device, edge_acquisition_point *point,
                               const uint8_t *raw, size_t size, edge_acquisition_response *response) {
    if (point->response != response) {
        if (response) ++response->references;
        edge_acq_release_response(point->response);
        point->response = response;
    }
    /* Raw scans depend on the exchange, not the optional local decoder. */
    const bool raw_scan = device->raw_telemetry && device->acquisition_active &&
                          device->runtime.write_count == 0;
    if (raw_scan && !edge_acq_gateway_enabled(device->owner)) {
        point->valid = response != NULL;
        return;
    }
    const point_definition config = describe_point(point->item);
    iot_edge_v1_TelemetryValue *value = &point->value;
    *value = (iot_edge_v1_TelemetryValue)iot_edge_v1_TelemetryValue_init_zero;
    edge_copy_text(value->element_id, sizeof(value->element_id), config.element_id);
    edge_copy_text(value->name, sizeof(value->name), config.name);
    edge_copy_text(value->unit, sizeof(value->unit), config.unit);
    value->has_value = edge_acq_scalar_decode(&config.scalar, raw, size, &value->value);
    point->valid = raw_scan ? response != NULL : value->has_value;
    edge_acq_publish_gateway_value(device, value, response ? response->observed_at_ms : edge_realtime_ms());
    if (value->has_value && response)
        edge_acq_publish_debug_value(device, response->packet_id, value);
}

edge_acquisition_point *edge_acq_find_point(edge_acquisition_device *device,
                                            const char *element_id) {
    for (size_t i = 0; i < device->point_count; ++i)
        if (!strcmp(describe_point(device->points[i].item).element_id, element_id))
            return &device->points[i];
    return NULL;
}

/* Command readback compares the wire bytes even if local decoding fails.
 * Only a full scan requires every decoded point to be valid. */
static edge_io_result read_point(edge_acquisition_device *device, edge_acquisition_point *point,
                                 edge_device_sample *sample) {
    const iot_edge_v1_ConfigItem *item = point->item;
    edge_io_result result;
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag:
        result = read_modbus_point(device, &item->item.modbus_register, sample);
        break;
    case iot_edge_v1_ConfigItem_industrial_point_tag:
        result = read_industrial_point(device, &item->item.industrial_point, sample);
        break;
    default:
        result = read_s7_point(device, &item->item.s7_area, sample);
        break;
    }
    if (result == EDGE_IO_OK)
        edge_acq_fill_point_value(device, point, sample->bytes, sample->size, device->read_response);
    return result;
}

static edge_io_result incomplete_sample(edge_acquisition_device *device) {
    edge_acq_log_incomplete_sample(device);
    return EDGE_IO_PROTOCOL_ERROR;
}

static edge_io_result read_modbus_groups(edge_acquisition_device *device) {
    size_t completed = 0;
    size_t first = 0;
    for (size_t i = 0; i < device->modbus_group_count; ++i) {
        const edge_modbus_read_group *group = &device->modbus_groups[i];
        uint8_t grouped[EDGE_MODBUS_MAX_FRAME];
        size_t size = 0;
        const edge_io_result result = read_modbus_range(device, group->function, group->address,
            group->quantity, grouped, sizeof(grouped), &size);
        if (result != EDGE_IO_OK) return result;

        /* The plan is sorted by function and address. Groups may overlap:
         * use the first group that fully contains each point, not just its start. */
        const uint32_t end = (uint32_t)group->address + group->quantity;
        for (size_t j = first; j < device->modbus_point_count; ++j) {
            const edge_modbus_read_point *planned = &device->modbus_points[j];
            if (planned->function > group->function ||
                (planned->function == group->function && planned->address >= end))
                break;
            if (planned->function < group->function || planned->address < group->address) {
                first = j + 1;
                continue;
            }
            edge_acquisition_point *point = &device->points[planned->point_index];
            if (point->valid || (uint32_t)planned->address + planned->quantity > end)
                continue;
            uint8_t raw[EDGE_DEVICE_VALUE_MAX];
            size_t raw_size;
            if (!edge_modbus_extract_point(group, planned, grouped, size, raw, sizeof(raw), &raw_size)) {
                device_fault(device, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, 3U);
                return EDGE_IO_PROTOCOL_ERROR;
            }
            edge_acq_fill_point_value(device, point, raw, raw_size, device->read_response);
            if (!point->valid) return incomplete_sample(device);
            ++completed;
        }
    }
    return completed == device->point_count ? EDGE_IO_OK : incomplete_sample(device);
}

static edge_io_result read_acquisition(edge_acquisition_device *device) {
    if (!edge_acq_prepare_serial_task(device)) return EDGE_IO_OFFLINE;
    if (device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_MODBUS)
        return read_modbus_groups(device);

    edge_device_sample raw;
    for (size_t i = 0; i < device->point_count; ++i) {
        edge_acquisition_point *point = &device->points[i];
        const edge_io_result result = read_point(device, point, &raw);
        if (result != EDGE_IO_OK) return result;
        if (!point->valid) return incomplete_sample(device);
    }
    return EDGE_IO_OK;
}

static edge_io_result write_modbus(edge_acquisition_device *device,
                                   const iot_edge_v1_ModbusRegisterConfig *point,
                                   const edge_write_command *command) {
    const uint8_t read_function = edge_acq_modbus_function(point->register_type);
    edge_modbus_request request = {
        .transport = modbus_transport(device),
        .transaction_id = ++device->transaction,
        .unit_id = (uint8_t)device->config->modbus_slave_id,
        .function = read_function == 1U ? 5U : point->quantity == 1U ? 6U : 16U,
        .address = (uint16_t)point->address,
        .quantity = (uint16_t)point->quantity};
    uint8_t output[EDGE_MODBUS_MAX_FRAME];
    uint8_t response[EDGE_MODBUS_MAX_FRAME];
    size_t output_size = 0U;
    size_t response_size = 0U;
    size_t ignored = 0U;
    uint8_t exception = 0U;
    if (edge_modbus_build_write(&request, command->value, command->value_size,
                                output, sizeof(output), &output_size) != EDGE_MODBUS_OK)
        return EDGE_IO_PROTOCOL_ERROR;
    const edge_io_result exchanged = edge_acq_write_command_exchange(
        device, output, output_size, response, sizeof(response), &response_size);
    if (exchanged != EDGE_IO_OK)
        return exchanged;
    if (edge_modbus_parse_response(&request, response, response_size, command->value,
                                   command->value_size, NULL, 0U, &ignored,
                                   &exception) != EDGE_MODBUS_OK) {
        edge_acq_debug_request_status(device, "failed", "modbus_write_exception", true);
        return EDGE_IO_PROTOCOL_ERROR;
    }
    edge_acq_debug_request_status(device, "success", "", true);
    return EDGE_IO_OK;
}

static edge_io_result write_s7(edge_acquisition_device *device,
                               const iot_edge_v1_S7AreaConfig *point,
                               const edge_write_command *command) {
    const edge_s7_address address = s7_address(point);
    const uint16_t reference = ++device->s7_reference;
    uint8_t output[EDGE_S7_MAX_FRAME];
    uint8_t response[EDGE_S7_MAX_FRAME];
    const size_t output_size = edge_s7_build_write(reference, &address, command->value,
                                                   command->value_size, output,
                                                   sizeof(output));
    size_t response_size = 0U;
    uint8_t return_code = 0U;
    if (output_size == 0U)
        return EDGE_IO_PROTOCOL_ERROR;
    const edge_io_result exchanged = edge_acq_write_command_exchange(
        device, output, output_size, response, sizeof(response), &response_size);
    if (exchanged != EDGE_IO_OK)
        return exchanged;
    if (edge_s7_parse_write(response, response_size, reference, &return_code) != EDGE_S7_OK) {
        edge_acq_debug_request_status(device, "failed", "s7_write_exception", true);
        return EDGE_IO_PROTOCOL_ERROR;
    }
    edge_acq_debug_request_status(device, "success", "", true);
    return EDGE_IO_OK;
}

static edge_io_result write_industrial(edge_acquisition_device *device,
    const iot_edge_v1_IndustrialPointConfig *point, const edge_write_command *command) {
    const edge_io_result ready = prepare_industrial(device);
    if (ready != EDGE_IO_OK) return ready;
    uint8_t request[EDGE_INDUSTRIAL_MAX_FRAME], response[EDGE_INDUSTRIAL_MAX_FRAME];
    size_t n = edge_industrial_request(device->config, &device->industrial, point, ++device->transaction,
        0, command->value, command->value_size, request, sizeof(request));
    size_t received = 0, ignored = 0; bool more = false;
    if (!n) return EDGE_IO_PROTOCOL_ERROR;
    const edge_io_result exchanged = edge_acq_write_command_exchange(
        device, request, n, response, sizeof(response), &received);
    if (exchanged != EDGE_IO_OK)
        return exchanged;
    if (!edge_industrial_response(device->config, request, n, response, received, NULL, 0, &ignored, &more)) {
        edge_acq_debug_request_status(device, "failed", "industrial_write_invalid", true);
        close_fd(&device->link->fd); return EDGE_IO_OFFLINE;
    }
    edge_acq_debug_request_status(device, "success", "", true);
    return EDGE_IO_OK;
}

static edge_io_result write_point(edge_acquisition_device *device,
                                  const iot_edge_v1_ConfigItem *item,
                                  const edge_write_command *command) {
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag:
        return write_modbus(device, &item->item.modbus_register, command);
    case iot_edge_v1_ConfigItem_industrial_point_tag:
        return write_industrial(device, &item->item.industrial_point, command);
    default:
        return write_s7(device, &item->item.s7_area, command);
    }
}

static edge_io_result write_acquisition(edge_acquisition_device *device,
                                        const edge_write_command *command,
                                        edge_device_sample *actual,
                                        const iot_edge_v1_TelemetryValue **readback) {
    if (!edge_acq_prepare_serial_task(device)) {
        device_fault(device, EDGE_LOCAL_FAULT_NETWORK, 8U);
        return EDGE_IO_OFFLINE;
    }
    edge_acquisition_point *point = edge_acq_find_point(device, command->element_id);
    if (!point) {
        device_fault(device, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, 7U);
        return EDGE_IO_PROTOCOL_ERROR;
    }
    if (device->runtime.write_readback_pending) {
        if (device->link->fd < 0)
            return EDGE_IO_OFFLINE;
        /* Another device may have reconnected a shared listener. Do not
         * verify a write against a different peer. */
        if (device->write_link_generation != device->link->generation)
            return EDGE_IO_PROTOCOL_ERROR;
    } else {
        const edge_io_result written = write_point(device, point->item, command);
        if (written != EDGE_IO_OK)
            return written;
        device->runtime.write_ack_received = true;
    }
    const edge_io_result result = read_point(device, point, actual);
    if (result == EDGE_IO_DEFERRED)
        device->write_link_generation = device->link->generation;
    else if (result == EDGE_IO_OK && point->valid)
        *readback = &point->value;
    return result;
}

/* A completed scan contains all configured points, in configuration order. */
static void update_derived_scan(edge_acquisition_device *device) {
    if (!device->derived || (device->raw_telemetry && !edge_acq_gateway_enabled(device->owner)))
        return;
    if (device->point_count <= 1) {
        const iot_edge_v1_TelemetryValue *value = device->point_count ? &device->points[0].value : NULL;
        (void)edge_acq_update_derived(device, value, device->point_count, edge_realtime_ms());
        return;
    }
    iot_edge_v1_TelemetryValue *values = calloc(device->point_count, sizeof(*values));
    if (!values) {
        syslog(LOG_ERR, "cannot allocate derived input snapshot");
        device_fault(device, EDGE_LOCAL_FAULT_CAPTURE, 3U);
        return;
    }
    for (size_t i = 0; i < device->point_count; ++i)
        values[i] = device->points[i].value;
    (void)edge_acq_update_derived(device, values, device->point_count, edge_realtime_ms());
    free(values);
}

static void clear_points(edge_acquisition_device *device) {
    for (size_t i = 0; i < device->point_count; ++i)
        device->points[i].valid = false;
}

static void begin_acquisition(edge_acquisition_device *device) {
    device->acquisition_active = true;
    edge_acq_debug_acquisition_state(device, "running");
    clear_points(device);
}

static void finish_acquisition(edge_acquisition_device *device, edge_io_result result) {
    edge_acq_finish_debug_acquisition(device, result);
    device->acquisition_active = false;
}

static void discard_scan(edge_acquisition_device *device, edge_io_result result) {
    clear_points(device);
    if (result == EDGE_IO_DEFERRED || !edge_acq_gateway_enabled(device->owner)) return;
    iot_edge_v1_TelemetryValue invalid = iot_edge_v1_TelemetryValue_init_zero;
    for (size_t i = 0; i < device->point_count; ++i) {
        const char *element = describe_point(device->points[i].item).element_id;
        edge_copy_text(invalid.element_id, sizeof(invalid.element_id), element);
        edge_acq_publish_gateway_value(device, &invalid, edge_realtime_ms());
    }
}

edge_io_result edge_acq_device_read(void *context, edge_device_sample *sample) {
    edge_acquisition_device *device = context;
    record_id((uint64_t)edge_realtime_ms(), device->acquisition_id);
    begin_acquisition(device);
    edge_io_result result = read_acquisition(device);
    if (result == EDGE_IO_OK)
        device->last_sample_failure_log_ms = 0;
    edge_acq_log_io_result(device, result, "read");
    if (result == EDGE_IO_OK) {
        sample->bytes[0] = 1U;
        sample->size = 1U;
        update_derived_scan(device);
    } else {
        if (result == EDGE_IO_NO_RESPONSE &&
            device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_MODBUS &&
            device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL) {
            /* A timed-out RS485 exchange can poison the mt76x8 UART transmit
             * state. Log the timeout first, then force a reconnect next scan. */
            close_fd(&device->link->fd);
            result = EDGE_IO_OFFLINE;
        }
        discard_scan(device, result);
    }
    finish_acquisition(device, result);
    return result;
}

edge_io_result edge_acq_device_write_readback(void *context, const edge_write_command *command,
                                              edge_device_sample *actual) {
    edge_acquisition_device *device = context;
    memcpy(device->acquisition_id, command->command_id, 16);
    device->command_start_before_monotonic_ms = command->start_before_monotonic_ms;
    device->mapping_valid_until_monotonic_ms = command->mapping_valid_until_monotonic_ms;
    device->command_clock_generation = command->command_clock_generation;
    device->command_start_expired = false;
    device->command_start_check = false;
    begin_acquisition(device);
    const iot_edge_v1_TelemetryValue *readback = NULL;
    const edge_io_result result = write_acquisition(device, command, actual, &readback);
    /* Failed writes still update derived expiry, but deferred attempts do not. */
    if (result != EDGE_IO_DEFERRED && device->derived)
        (void)edge_acq_update_derived(device, readback, readback ? 1U : 0U, edge_realtime_ms());
    finish_acquisition(device, result);
    return result;
}

bool edge_acq_build_write_command(edge_acquisition_device *device,
                                  const edge_acq_command *input,
                                  edge_write_command *output_command,
                                  char *error, size_t error_size) {
    const iot_edge_v1_CommandRequest *request = input->request;
    if (request->command_id.size != 16U || request->device_id.size != 16U || request->values_count != 1U) {
        edge_set_error(error, error_size, "edge command requires one device and one value");
        return false;
    }
    if (device == NULL) {
        edge_set_error(error, error_size, "edge device is not active in this platform config");
        return false;
    }
    const iot_edge_v1_CommandValue *value = &request->values[0];
    const edge_acquisition_point *point = edge_acq_find_point(device, value->element_id);
    const point_definition config = point ? describe_point(point->item) : (point_definition){0};
    if (!config.writable) {
        edge_set_error(error, error_size, "command element is missing or not writable");
        return false;
    }
    if (!value->has_expected ||
        value->expected.which_value != iot_edge_v1_ScalarValue_string_value_tag) {
        edge_set_error(error, error_size, "command value must be a string scalar");
        return false;
    }
    edge_write_command command = {0};
    memcpy(command.command_id, request->command_id.bytes, 16U);
    edge_copy_text(command.element_id, sizeof(command.element_id), value->element_id);
    command.fast_read_duration_sec = request->fast_read_duration_sec != 0U
                                         ? request->fast_read_duration_sec
                                         : device->config->command_fast_read_duration_sec;
    command.fast_read_interval_sec = request->fast_read_interval_sec != 0U
                                         ? request->fast_read_interval_sec
                                         : device->config->command_fast_read_interval_sec;
    command.start_before_monotonic_ms = input->start_before_monotonic_ms;
    command.mapping_valid_until_monotonic_ms = input->mapping_valid_until_monotonic_ms;
    command.command_clock_generation = input->command_clock_generation;
    if (command.fast_read_duration_sec > 3600U ||
        command.fast_read_interval_sec > 3600U) {
        edge_set_error(error, error_size, "command fast-read policy is invalid");
        return false;
    }
    if (command.fast_read_duration_sec != 0U && command.fast_read_interval_sec == 0U)
        command.fast_read_interval_sec = 1U;
    if (!edge_acq_scalar_encode(&config.scalar, value->expected.value.string_value,
                                command.value, sizeof(command.value), &command.value_size)) {
        edge_set_error(error, error_size, "command value cannot be encoded for the configured type");
        return false;
    }
    *output_command = command;
    return true;
}
