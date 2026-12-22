#include "edge_runtime_config.h"
#include "edge_industrial.h"
#include "edge_dtu.h"
#include "edge_derived.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pb_decode.h>

#include "edge_point.h"
#include "edge_protocol_catalog.h"
#include "edge_serial.h"
#include "edge_util.h"

/* Three stable ID-sorted spans: endpoints, devices, then their owned items.
 * Only the snapshot offsets move; equal IDs retain first-match semantics. */
struct edge_config_index {
    uint32_t end;
    uint16_t order[];
};

static const uint8_t *owner_id(const iot_edge_v1_ConfigItem *item) {
    if (item->which_item == iot_edge_v1_ConfigItem_sl651_function_tag)
        return item->item.sl651_function.device_id.size == 16 ?
            item->item.sl651_function.device_id.bytes : NULL;
    if (item->which_item == iot_edge_v1_ConfigItem_sl651_dictionary_tag)
        return item->item.sl651_dictionary.device_id.size == 16 ?
            item->item.sl651_dictionary.device_id.bytes : NULL;
    return edge_point_device_id(item);
}

static const uint8_t *item_key(const iot_edge_v1_ConfigItem *item) {
    if (item->which_item == iot_edge_v1_ConfigItem_endpoint_tag)
        return item->item.endpoint.endpoint_id.size == 16 ? item->item.endpoint.endpoint_id.bytes : NULL;
    if (item->which_item == iot_edge_v1_ConfigItem_device_tag)
        return item->item.device.device_id.size == 16 ? item->item.device.device_id.bytes : NULL;
    return owner_id(item);
}

static uint32_t bound(const edge_runtime_config *config, uint32_t first, uint32_t end,
                      const uint8_t id[16], bool upper) {
    while (first < end) {
        const uint32_t mid = first + (end - first) / 2;
        const iot_edge_v1_ConfigItem *item = &config->items[config->index->order[mid]];
        const int comparison = memcmp(item_key(item), id, 16);
        if (comparison < 0 || (upper && comparison == 0))
            first = mid + 1;
        else
            end = mid;
    }
    return first;
}

static bool build_index(edge_runtime_config *config) {
    struct edge_config_index *index = config->index;
    uint32_t endpoints = 0, devices = config->endpoint_count;
    index->end = config->endpoint_count + config->device_count;
    for (uint32_t i = 0; i < config->item_count; ++i) {
        const iot_edge_v1_ConfigItem *item = &config->items[i];
        if (item->which_item == iot_edge_v1_ConfigItem_dtu_tag) continue;
        const uint8_t *id = item_key(item);
        if (!id) return false;
        uint32_t first, end;
        if (item->which_item == iot_edge_v1_ConfigItem_endpoint_tag) {
            first = 0;
            end = endpoints++;
        } else if (item->which_item == iot_edge_v1_ConfigItem_device_tag) {
            first = config->endpoint_count;
            end = devices++;
        } else {
            first = config->endpoint_count + config->device_count;
            end = index->end++;
        }
        const uint32_t pos = bound(config, first, end, id, true);
        if (pos != end)
            memmove(index->order + pos + 1, index->order + pos, (end - pos) * sizeof(*index->order));
        index->order[pos] = (uint16_t)i;
    }
    return true;
}

static const iot_edge_v1_ConfigItem *lookup(const edge_runtime_config *config,
                                            const uint8_t id[16], pb_size_t tag) {
    if (!config || !id) return NULL;
    if (!config->index) {
        for (uint32_t i = 0; i < config->item_count; ++i) {
            const iot_edge_v1_ConfigItem *item = &config->items[i];
            if (item->which_item != tag) continue;
            const uint8_t *key = item_key(item);
            if (key && !memcmp(key, id, 16)) return item;
        }
        return NULL;
    }
    const bool device = tag == iot_edge_v1_ConfigItem_device_tag;
    const uint32_t first = device ? config->endpoint_count : 0;
    const uint32_t end = first + (device ? config->device_count : config->endpoint_count);
    const uint32_t pos = bound(config, first, end, id, false);
    if (pos == end) return NULL;
    const iot_edge_v1_ConfigItem *item = &config->items[config->index->order[pos]];
    return !memcmp(item_key(item), id, 16) ? item : NULL;
}

edge_device_items edge_runtime_config_device_items(const edge_runtime_config *config,
                                                   const uint8_t id[16]) {
    if (!config || !id) return (edge_device_items){0};
    edge_device_items items = {.config = config, .id = id, .end = config->item_count};
    if (config->index) {
        const uint32_t first = config->endpoint_count + config->device_count;
        items.next = bound(config, first, config->index->end, id, false);
        items.end = bound(config, items.next, config->index->end, id, true);
    }
    return items;
}

const iot_edge_v1_ConfigItem *edge_device_items_next(edge_device_items *items) {
    const edge_runtime_config *config = items->config;
    while (items->next < items->end) {
        const uint32_t pos = items->next++;
        if (config->index) return &config->items[config->index->order[pos]];
        const iot_edge_v1_ConfigItem *item = &config->items[pos];
        const uint8_t *id = owner_id(item);
        if (id && !memcmp(id, items->id, 16)) return item;
    }
    return NULL;
}

void edge_runtime_config_free(edge_runtime_config *config) {
    if (config == NULL)
        return;
    if (config->index) {
        for (uint32_t i = 0; i < config->item_count; ++i)
            pb_release(iot_edge_v1_ConfigItem_fields, &config->items[i]);
        free(config->items);
        free(config->index);
    }
    memset(config, 0, sizeof(*config));
}

const iot_edge_v1_EndpointConfig *
edge_runtime_config_endpoint(const edge_runtime_config *config, const uint8_t id[16]) {
    const iot_edge_v1_ConfigItem *item = lookup(config, id, iot_edge_v1_ConfigItem_endpoint_tag);
    return item ? &item->item.endpoint : NULL;
}

const iot_edge_v1_DeviceConfig *
edge_runtime_config_device(const edge_runtime_config *config, const uint8_t id[16]) {
    const iot_edge_v1_ConfigItem *item = lookup(config, id, iot_edge_v1_ConfigItem_device_tag);
    return item ? &item->item.device : NULL;
}

static bool valid_endpoint(const iot_edge_v1_EndpointConfig *value) {
    if (value->endpoint_id.size != 16U || value->protocol ==
                                                    iot_edge_v1_Protocol_PROTOCOL_UNSPECIFIED)
        return false;
    if (value->protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO ||
        value->transport == iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO)
        return value->protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO &&
               value->transport == iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO &&
               value->mode == iot_edge_v1_LinkMode_LINK_MODE_UNSPECIFIED &&
               !value->has_serial && !value->interface_name[0] && !value->ip[0] && !value->port;
    if (value->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL)
        return value->mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL && value->has_serial &&
               value->serial.channel[0] != '\0' && value->serial.baud_rate >= 300U &&
               value->serial.data_bits >= 5U && value->serial.data_bits <= 8U &&
               value->serial.stop_bits >= 1U && value->serial.stop_bits <= 2U;
    if (value->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET)
        return (value->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT ||
                value->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER) &&
               value->ip[0] != '\0' && value->port != 0U && value->port <= 65535U;
    return false;
}

static bool valid_dtu(const iot_edge_v1_DtuConfig *value) {
    if (value->channel_id.size != 16U || !value->name[0] || !value->north_host[0] ||
        !value->north_port || value->north_port > 65535U ||
        value->max_clients < 1U || value->max_clients > EDGE_DTU_MAX_CLIENTS ||
        value->queue_bytes < 4096U || value->queue_bytes > 65536U ||
        value->serial_frame_ms > 1000U || value->heartbeat_interval_sec > 86400U ||
        (value->heartbeat_interval_sec && !value->heartbeat.size)) return false;
    if (value->south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL) {
        const iot_edge_v1_SerialSettings *s = &value->serial;
        return value->has_serial && !strncmp(s->channel, "/dev/", 5) &&
            edge_serial_settings_valid(s) &&
            s->rs485_rts_delay_before_us <= 1000000U && s->rs485_rts_delay_after_us <= 1000000U;
    }
    return (value->south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT ||
            value->south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER) &&
        value->south_host[0] && value->south_port && value->south_port <= 65535U;
}

static bool valid_device(const edge_runtime_config *config,
                         const iot_edge_v1_DeviceConfig *value) {
    if (value->device_id.size != 16U || value->endpoint_id.size != 16U ||
        value->device_code[0] == '\0' || value->report_interval_sec == 0U ||
        value->command_fast_read_duration_sec > 3600U ||
        value->command_fast_read_interval_sec > 3600U ||
        (value->command_fast_read_duration_sec != 0U &&
         value->command_fast_read_interval_sec == 0U) ||
        (value->io_interval_ms != 0U &&
         (value->io_interval_ms < 1000U || value->io_interval_ms > 3600000U)) ||
        !edge_protocol_supported(value->protocol) || value->sl651_response_mode > 4)
        return false;
    const iot_edge_v1_EndpointConfig *endpoint =
        edge_runtime_config_endpoint(config, value->endpoint_id.bytes);
    if (edge_industrial_protocol(value->protocol) &&
        (!edge_industrial_valid_device(value) || endpoint == NULL ||
         (value->protocol != iot_edge_v1_Protocol_PROTOCOL_DLT645 &&
          endpoint->transport != iot_edge_v1_Transport_TRANSPORT_ETHERNET))) return false;
    return endpoint != NULL && endpoint->protocol == value->protocol;
}

static bool valid_sl651_function(const char *code) {
    if (strlen(code) != 2) return false;
    for (size_t i = 0; i < 2; ++i)
        if (!((code[i] >= '0' && code[i] <= '9') || (code[i] >= 'A' && code[i] <= 'F')))
            return false;
    return true;
}

static bool valid_sl651_element(const iot_edge_v1_Sl651ElementConfig *point) {
    if (!point->element_id[0] || !valid_sl651_function(point->function_code) ||
        point->digits > 7 || point->length > 65536 ||
        (strcmp(point->encoding, "BCD") && strcmp(point->encoding, "HEX") && strcmp(point->encoding, "DICT") &&
         strcmp(point->encoding, "JPEG") && strcmp(point->encoding, "TIME_YYMMDDHHMMSS")))
        return false;
    if (point->fixed_position)
        return point->length && point->byte_offset <= 65536U - point->length &&
               (!point->writable || point->byte_offset >= 8);
    size_t n = point->guide.size;
    const uint8_t *guide = point->guide.bytes;
    if ((n != 2 && n != 3) || (guide[0] == 0xFF ? n != 3 : n != 2)) return false;
    if (guide[0] >= 0xF0 && guide[0] != 0xFF) {
        if (guide[1] != guide[0]) return false;
        if (guide[0] == 0xF0) return point->length == 5;
        if (guide[0] == 0xF1) return point->length == 6;
        if (guide[0] == 0xF2 || guide[0] == 0xF3) return true;
        return point->length > 0;
    }
    return point->length && point->length == (uint32_t)(guide[n - 1] >> 3U) &&
           point->digits == (guide[n - 1] & 7U);
}

static bool valid_point(const edge_runtime_config *config,
                        const iot_edge_v1_ConfigItem *item) {
    const iot_edge_v1_DeviceConfig *device = edge_runtime_config_device(config, owner_id(item));
    if (!device) return false;
    switch (item->which_item) {
    case iot_edge_v1_ConfigItem_modbus_register_tag: {
        const iot_edge_v1_ModbusRegisterConfig *point = &item->item.modbus_register;
        const bool bit = strcmp(point->register_type, "COIL") == 0 ||
                         strcmp(point->register_type, "DISCRETE_INPUT") == 0;
        const bool word = strcmp(point->register_type, "HOLDING_REGISTER") == 0 ||
                          strcmp(point->register_type, "INPUT_REGISTER") == 0;
        const bool order = strcmp(point->byte_order, "BIG_ENDIAN") == 0 ||
                           strcmp(point->byte_order, "LITTLE_ENDIAN") == 0 ||
                           strcmp(point->byte_order, "BIG_ENDIAN_BYTE_SWAP") == 0 ||
                           strcmp(point->byte_order, "LITTLE_ENDIAN_BYTE_SWAP") == 0;
        if (point->element_id[0] == '\0' || (!bit && !word) || !order ||
            point->address > 65535U || point->quantity == 0U ||
            (bit && point->quantity > 2000U) || (word && point->quantity > 125U) ||
            (bit && strcmp(point->data_type, "BOOL") != 0) ||
            (point->writable && strcmp(point->register_type, "DISCRETE_INPUT") == 0) ||
            (point->writable && strcmp(point->register_type, "INPUT_REGISTER") == 0))
            return false;
        return device->protocol == iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    }
    case iot_edge_v1_ConfigItem_industrial_point_tag:
        return edge_industrial_protocol(device->protocol) &&
               edge_industrial_valid_point(device, &item->item.industrial_point);
    case iot_edge_v1_ConfigItem_s7_area_tag: {
        const iot_edge_v1_S7AreaConfig *point = &item->item.s7_area;
        return device->protocol == iot_edge_v1_Protocol_PROTOCOL_S7 && point->element_id[0] &&
               point->size && point->size <= 512U && point->start <= 0x1fffffU && point->start_bit <= 7U;
    }
    case iot_edge_v1_ConfigItem_sl651_function_tag:
        return device->protocol == iot_edge_v1_Protocol_PROTOCOL_SL651 &&
               valid_sl651_function(item->item.sl651_function.function_code);
    case iot_edge_v1_ConfigItem_sl651_element_tag:
        return device->protocol == iot_edge_v1_Protocol_PROTOCOL_SL651 &&
               valid_sl651_element(&item->item.sl651_element);
    case iot_edge_v1_ConfigItem_sl651_dictionary_tag:
        return device->protocol == iot_edge_v1_Protocol_PROTOCOL_SL651;
    default:
        return false;
    }
}

static bool valid_external_io(const edge_runtime_config *config, const iot_edge_v1_ConfigItem *item,
                              uint8_t *outputs) {
    const iot_edge_v1_ExternalIoPointConfig *point = &item->item.external_io;
    if (item->kind != iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO ||
        point->device_id.size != 16U || point->model_id.size != 16U ||
        !edge_runtime_config_device(config, point->device_id.bytes) ||
        !point->name[0] || strlen(point->point_id) != 36U)
        return false;
    for (size_t i = 0; i < 36U; ++i) {
        const char ch = point->point_id[i];
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (ch != '-') return false;
        } else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
    }
    if (point->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DI) {
        if (strlen(point->channel) != 3U || strncmp(point->channel, "di", 2U) ||
            point->channel[2] < '0' || point->channel[2] > '3' || point->unit[0]) return false;
    } else if (point->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO) {
        if (strlen(point->channel) != 3U || strncmp(point->channel, "do", 2U) ||
            point->channel[2] < '0' || point->channel[2] > '6' || point->unit[0]) return false;
        /* Outputs are exclusive across devices; input channels are not. */
        const uint8_t bit = (uint8_t)(1U << (point->channel[2] - '0'));
        if (*outputs & bit) return false;
        *outputs |= bit;
    } else if (point->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI) {
        if (strlen(point->channel) != 3U || strncmp(point->channel, "AI", 2U) ||
            point->channel[2] < '0' || point->channel[2] > '3' ||
            strcmp(point->unit, "mA")) return false;
    } else {
        return false;
    }
    edge_device_items items = edge_runtime_config_device_items(config, point->device_id.bytes);
    const iot_edge_v1_ConfigItem *other;
    while ((other = edge_device_items_next(&items)) && other != item) {
        if (other->which_item != iot_edge_v1_ConfigItem_external_io_tag) continue;
        const iot_edge_v1_ExternalIoPointConfig *previous = &other->item.external_io;
        if (!strcmp(previous->point_id, point->point_id) ||
            !strcmp(previous->channel, point->channel)) return false;
    }
    return true;
}

bool edge_runtime_config_load(edge_runtime_config *output,
                              const edge_memory_config_set *snapshot,
                              char *error, size_t error_size) {
    if (output == NULL || snapshot == NULL || snapshot->revision == 0U ||
        snapshot->received_count != snapshot->item_count || snapshot->item_count > UINT16_MAX) {
        edge_set_error(error, error_size, "configuration snapshot is incomplete");
        return false;
    }
    edge_runtime_config candidate = {0};
    candidate.revision = snapshot->revision;
    memcpy(candidate.digest, snapshot->digest, sizeof(candidate.digest));
    candidate.item_count = snapshot->item_count;
    if (candidate.item_count != 0U) {
        candidate.items = calloc(candidate.item_count, sizeof(*candidate.items));
        candidate.index = malloc(sizeof(*candidate.index) +
                                 candidate.item_count * sizeof(*candidate.index->order));
        if (!candidate.items || !candidate.index) {
            free(candidate.items);
            free(candidate.index);
            edge_set_error(error, error_size, "configuration memory allocation failed");
            return false;
        }
    }
    for (uint32_t index = 0; index < candidate.item_count; ++index) {
        const edge_memory_config_item *source = &snapshot->items[index];
        pb_istream_t stream = pb_istream_from_buffer(source->payload, source->payload_size);
        candidate.items[index] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
        if (!source->present ||
            !pb_decode(&stream, iot_edge_v1_ConfigItem_fields, &candidate.items[index])) {
            edge_runtime_config_free(&candidate);
            edge_set_error(error, error_size, "configuration item decode failed");
            return false;
        }
        const iot_edge_v1_ConfigItem *item = &candidate.items[index];
        if (item->which_item == iot_edge_v1_ConfigItem_endpoint_tag)
            ++candidate.endpoint_count;
        else if (item->which_item == iot_edge_v1_ConfigItem_device_tag)
            ++candidate.device_count;
    }
    if (candidate.index && !build_index(&candidate)) {
        edge_runtime_config_free(&candidate);
        edge_set_error(error, error_size, "configuration reference or value is invalid");
        return false;
    }
    uint8_t outputs = 0;
    for (uint32_t index = 0; index < candidate.item_count; ++index) {
        const iot_edge_v1_ConfigItem *item = &candidate.items[index];
        bool valid = true;
        if (item->revision != candidate.revision || item->index != index)
            valid = false;
        else if (item->which_item == iot_edge_v1_ConfigItem_endpoint_tag)
            valid = valid_endpoint(&item->item.endpoint);
        else if (item->which_item == iot_edge_v1_ConfigItem_device_tag)
            valid = valid_device(&candidate, &item->item.device);
        else if (item->which_item == iot_edge_v1_ConfigItem_derived_point_tag)
            valid = item->kind == iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DERIVED_POINT && edge_derived_validate(&item->item.derived_point) && edge_runtime_config_device(&candidate, item->item.derived_point.device_id.bytes);
        else if (item->which_item == iot_edge_v1_ConfigItem_dtu_tag)
            valid = item->kind == iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DTU && valid_dtu(&item->item.dtu);
        else if (item->which_item == iot_edge_v1_ConfigItem_external_io_tag)
            valid = valid_external_io(&candidate, item, &outputs);
        else
            valid = valid_point(&candidate, item);
        if (!valid) {
            edge_runtime_config_free(&candidate);
            edge_set_error(error, error_size, "configuration reference or value is invalid");
            return false;
        }
    }
    if (!edge_derived_validate_config(&candidate)) {
        edge_runtime_config_free(&candidate);
        edge_set_error(error, error_size, "derived point dependency is invalid or unordered");
        return false;
    }
    edge_runtime_config_free(output);
    *output = candidate;
    return true;
}
