#define _GNU_SOURCE

#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_protocol.h"
#include "edge_protocol_catalog.h"
#include "edge_util.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void free_devices(edge_acquisition_device *devices, size_t count) {
    if (devices == NULL)
        return;
    for (size_t index = 0U; index < count; ++index) {
        edge_acquisition_device *device = &devices[index];
        if (device->driver && device->driver->destroy)
            device->driver->destroy(device);
        for (size_t point = 0U; device->points != NULL &&
                                point < device->point_count; ++point)
            edge_acq_release_response(device->points[point].response);
        edge_acq_release_response(device->read_response);
        free(device->debug_request);
        if (device->extio && device->driver != &edge_local_driver)
            edge_local_driver.destroy(device);
        edge_acq_clear_derived_pending(device);
        edge_derived_free(device->derived);
        free(device->points);
        free(device->modbus_points);
        free(device->modbus_groups);
    }
    free(devices);
}

static void free_links(edge_acquisition_link *links, size_t count) {
    if (links == NULL)
        return;
    for (size_t index = 0U; index < count; ++index) {
        close_fd(&links[index].fd);
        close_fd(&links[index].listen_fd);
    }
    free(links);
}

void edge_acq_release_resources(edge_acquisition *acquisition) {
    free_devices(acquisition->devices, acquisition->device_count);
    free_links(acquisition->links, acquisition->link_count);
    acquisition->devices = NULL;
    acquisition->device_count = 0U;
    acquisition->links = NULL;
    acquisition->link_count = 0U;
}

static bool source_precedes(const edge_acquisition_source *left,
                            const edge_acquisition_source *right) {
    if (left->priority != right->priority)
        return left->priority < right->priority;
    if (left->bootstrap != right->bootstrap)
        return left->bootstrap;
    return memcmp(left->platform_id, right->platform_id, 16U) < 0;
}

static bool shared_resource(const iot_edge_v1_EndpointConfig *left,
                            const iot_edge_v1_EndpointConfig *right) {
    if (left->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL &&
        right->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL)
        return strcmp(left->serial.channel, right->serial.channel) == 0;
    return left->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
           right->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
           left->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
           right->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
           left->port == right->port;
}

static edge_acquisition_link *assign_link(
    edge_acquisition_link *links, size_t *link_count,
    const iot_edge_v1_EndpointConfig *endpoint,
    const edge_acquisition_source *source) {
    const bool shareable = endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL ||
                           endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    if (shareable) {
        for (size_t index = 0U; index < *link_count; ++index) {
            edge_acquisition_link *link = &links[index];
            if (!shared_resource(link->endpoint, endpoint))
                continue;
            edge_acquisition_source owner = {
                .platform_id = link->owner_platform_id,
                .priority = link->owner_priority,
                .bootstrap = link->owner_bootstrap,
            };
            if (source_precedes(source, &owner)) {
                link->endpoint = endpoint;
                memcpy(link->owner_platform_id, source->platform_id, 16U);
                link->owner_priority = source->priority;
                link->owner_bootstrap = source->bootstrap;
            }
            return link;
        }
    }
    edge_acquisition_link *link = &links[(*link_count)++];
    memset(link, 0, sizeof(*link));
    link->endpoint = endpoint;
    memcpy(link->owner_platform_id, source->platform_id, 16U);
    link->owner_priority = source->priority;
    link->owner_bootstrap = source->bootstrap;
    link->fd = -1;
    link->listen_fd = -1;
    return link;
}

static bool collect_dtu_channels(const edge_acquisition *acquisition,
                                 const edge_acquisition_source *sources,
                                 size_t source_count,
                                 edge_dtu_channel dtu[EDGE_DTU_MAX_CHANNELS],
                                 size_t *dtu_count_out,
                                 char *error, size_t error_size) {
    size_t dtu_count = 0U;
    for (size_t s = 0U; s < source_count; ++s) {
        const edge_runtime_config *config = sources[s].config;
        for (uint32_t i = 0U; i < config->item_count; ++i) {
            const iot_edge_v1_ConfigItem *item = &config->items[i];
            if (item->which_item != iot_edge_v1_ConfigItem_dtu_tag || !item->item.dtu.enabled)
                continue;
            const iot_edge_v1_DtuConfig *channel = &item->item.dtu;
            if (dtu_count == EDGE_DTU_MAX_CHANNELS) {
                edge_set_error(error, error_size, "at most 8 enabled DTU channels are supported");
                return false;
            }
            if (channel->south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL &&
                strcmp(channel->serial.channel, acquisition->serial_path) != 0) {
                edge_set_error(error, error_size, "DTU serial port is not advertised");
                return false;
            }
            for (size_t p = 0U; p < source_count; ++p) {
                const edge_runtime_config *other = sources[p].config;
                for (uint32_t j = 0U; j < other->item_count; ++j) {
                    const iot_edge_v1_ConfigItem *entry = &other->items[j];
                    if (entry->which_item != iot_edge_v1_ConfigItem_device_tag ||
                        !entry->item.device.enabled)
                        continue;
                    const iot_edge_v1_EndpointConfig *endpoint =
                        edge_runtime_config_endpoint(other, entry->item.device.endpoint_id.bytes);
                    if (!endpoint || !endpoint->enabled)
                        continue;
                    if ((channel->south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL &&
                         endpoint->mode == channel->south_mode &&
                         strcmp(endpoint->serial.channel, channel->serial.channel) == 0) ||
                        (channel->south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
                         endpoint->mode == channel->south_mode &&
                         endpoint->port == channel->south_port)) {
                        edge_set_error(error, error_size,
                                  "DTU south resource is already used by acquisition");
                        return false;
                    }
                }
            }
            for (size_t j = 0U; j < dtu_count; ++j) {
                const iot_edge_v1_DtuConfig *other = &dtu[j].config;
                if ((memcmp(dtu[j].platform_id, sources[s].platform_id, 16U) == 0 &&
                     memcmp(other->channel_id.bytes, channel->channel_id.bytes, 16U) == 0) ||
                    (other->south_mode == channel->south_mode &&
                     ((channel->south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL &&
                       strcmp(other->serial.channel, channel->serial.channel) == 0) ||
                      (channel->south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
                       other->south_port == channel->south_port)))) {
                    edge_set_error(error, error_size,
                              "duplicate DTU channel or exclusive south resource");
                    return false;
                }
            }
            dtu[dtu_count].config = *channel;
            memcpy(dtu[dtu_count++].platform_id, sources[s].platform_id, 16U);
        }
    }
    *dtu_count_out = dtu_count;
    return true;
}

static void sort_acquisition_sources(const edge_acquisition_source *sources,
                                     size_t source_count, size_t order[EDGE_MAX_PLATFORMS]) {
    for (size_t i = 0U; i < source_count; ++i)
        order[i] = i;
    for (size_t index = 1U; index < source_count; ++index) {
        const size_t value = order[index];
        size_t position = index;
        while (position != 0U &&
               source_precedes(&sources[value], &sources[order[position - 1U]])) {
            order[position] = order[position - 1U];
            --position;
        }
        order[position] = value;
    }
}

static bool configure_device_points(const edge_runtime_config *config,
                                    edge_acquisition_device *runtime,
                                    const edge_acq_protocol_descriptor *info,
                                    char *error, size_t error_size) {
    const iot_edge_v1_DeviceConfig *device = runtime->config;
    const edge_device_items items = edge_runtime_config_device_items(config, device->device_id.bytes);
    edge_device_items it = items;
    const iot_edge_v1_ConfigItem *item;
    while ((item = edge_device_items_next(&it))) {
        if (item->which_item == iot_edge_v1_ConfigItem_derived_point_tag && !runtime->derived) {
            runtime->derived = edge_derived_create(config, device->device_id.bytes);
            if (!runtime->derived) {
                edge_set_error(error, error_size, "cannot allocate derived point state");
                return false;
            }
        }
        if (item->which_item == info->point_item_tag && runtime->driver != &edge_local_driver)
            ++runtime->point_count;
    }
    if (!runtime->point_count)
        return true;
    runtime->points = calloc(runtime->point_count, sizeof(*runtime->points));
    if (!runtime->points) {
        edge_set_error(error, error_size, "point memory allocation failed");
        return false;
    }
    it = items;
    size_t output = 0U;
    while ((item = edge_device_items_next(&it)))
        if (item->which_item == info->point_item_tag)
            runtime->points[output++].item = item;
    if (!(info->capabilities & EDGE_CAP_BATCH))
        return true;

    runtime->modbus_points = calloc(runtime->point_count, sizeof(*runtime->modbus_points));
    runtime->modbus_groups = calloc(runtime->point_count, sizeof(*runtime->modbus_groups));
    if (runtime->modbus_points == NULL || runtime->modbus_groups == NULL) {
        edge_set_error(error, error_size, "Modbus plan memory allocation failed");
        return false;
    }
    runtime->modbus_point_count = runtime->point_count;
    for (size_t point = 0U; point < runtime->point_count; ++point) {
        const iot_edge_v1_ModbusRegisterConfig *register_config =
            &runtime->points[point].item->item.modbus_register;
        runtime->modbus_points[point] = (edge_modbus_read_point){
            .point_index = point,
            .function = edge_acq_modbus_function(register_config->register_type),
            .address = (uint16_t)register_config->address,
            .quantity = (uint16_t)register_config->quantity,
        };
    }
    if (!edge_modbus_plan_reads(runtime->modbus_points, runtime->modbus_point_count,
                                device->modbus_merge_gap, device->modbus_max_quantity,
                                runtime->modbus_groups, runtime->point_count,
                                &runtime->modbus_group_count)) {
        edge_set_error(error, error_size, "invalid Modbus read plan");
        return false;
    }
    return true;
}

static bool configure_single_device(edge_acquisition *acquisition,
                                    const edge_acquisition_source *source,
                                    const iot_edge_v1_DeviceConfig *device,
                                    edge_acquisition_device *devices,
                                    size_t output,
                                    edge_acquisition_link *links,
                                    size_t *link_count, uint64_t now_ms,
                                    char *error, size_t error_size) {
    const edge_runtime_config *config = source->config;
    const iot_edge_v1_EndpointConfig *endpoint =
        edge_runtime_config_endpoint(config, device->endpoint_id.bytes);
    edge_acquisition_device *runtime = &devices[output];
    runtime->owner = acquisition;
    runtime->endpoint = endpoint;
    runtime->config = device;
    const edge_acq_protocol_descriptor *info = edge_driver_bind(runtime);
    if (!endpoint || !endpoint->enabled || !info) {
        edge_set_error(error, error_size, "endpoint protocol is not supported");
        return false;
    }
    runtime->raw_telemetry = source->raw_telemetry;
    runtime->external_io_enabled = source->external_io;
    memcpy(runtime->configuration_digest, config->digest,
           sizeof(runtime->configuration_digest));
    if (!configure_device_extio(config, devices, output, now_ms, error, error_size))
        return false;

    runtime->derived_deadline = INT64_MAX;
    runtime->industrial = device->industrial;
    memcpy(runtime->platform_id, source->platform_id, 16U);
    runtime->link = assign_link(links, link_count, endpoint, source);
    if (!configure_device_points(config, runtime, info, error, error_size))
        return false;
    return runtime->driver->init(devices, output, now_ms, error, error_size);
}

bool edge_acquisition_apply_multi(edge_acquisition *acquisition,
                                  const edge_acquisition_source *sources,
                                  size_t source_count, uint64_t now_ms,
                                  char *error, size_t error_size) {
    if (acquisition == NULL || sources == NULL || source_count == 0U ||
        source_count > EDGE_MAX_PLATFORMS || acquisition->worker_pid > 0) {
        edge_set_error(error, error_size, "invalid acquisition configuration");
        return false;
    }
    size_t enabled = 0U;
    for (size_t source_index = 0U; source_index < source_count; ++source_index) {
        if (sources[source_index].platform_id == NULL ||
            sources[source_index].config == NULL) {
            edge_set_error(error, error_size, "invalid platform acquisition source");
            return false;
        }
        const edge_runtime_config *config = sources[source_index].config;
        for (uint32_t index = 0U; index < config->item_count; ++index)
            if (config->items[index].which_item == iot_edge_v1_ConfigItem_device_tag &&
                config->items[index].item.device.enabled)
                ++enabled;
    }
    edge_dtu_channel dtu[EDGE_DTU_MAX_CHANNELS] = {0};
    size_t dtu_count = 0U;
    if (!collect_dtu_channels(acquisition, sources, source_count, dtu,
                              &dtu_count, error, error_size))
        return false;

    edge_acquisition_device *devices = enabled != 0U ? calloc(enabled, sizeof(*devices)) : NULL;
    edge_acquisition_link *links = enabled != 0U ? calloc(enabled, sizeof(*links)) : NULL;
    if (enabled != 0U && (devices == NULL || links == NULL)) {
        free(devices);
        free(links);
        edge_set_error(error, error_size, "acquisition memory allocation failed");
        return false;
    }
    size_t order[EDGE_MAX_PLATFORMS];
    sort_acquisition_sources(sources, source_count, order);

    size_t output = 0U;
    size_t link_count = 0U;
    for (size_t source_position = 0U; source_position < source_count; ++source_position) {
        const edge_acquisition_source *source = &sources[order[source_position]];
        const edge_runtime_config *config = source->config;
        for (uint32_t index = 0U; index < config->item_count; ++index) {
            const iot_edge_v1_ConfigItem *item = &config->items[index];
            if (item->which_item != iot_edge_v1_ConfigItem_device_tag ||
                !item->item.device.enabled)
                continue;
            if (!configure_single_device(acquisition, source, &item->item.device,
                                         devices, output, links, &link_count,
                                         now_ms, error, error_size)) {
                free_devices(devices, output + 1U);
                free_links(links, link_count);
                return false;
            }
            ++output;
        }
    }

    edge_acq_release_resources(acquisition);
    memcpy(acquisition->dtu, dtu, sizeof(dtu));
    acquisition->dtu_count = dtu_count;
    acquisition->devices = devices;
    acquisition->device_count = output;
    acquisition->links = links;
    acquisition->link_count = link_count;
    acquisition->platform_count = source_count;
    acquisition->io_enabled = false;
    for (size_t index = 0U; index < source_count; ++index) {
        acquisition->platform_io[index] = sources[index].external_io;
        acquisition->io_enabled |= sources[index].external_io;
        memcpy(acquisition->platform_ids[index], sources[index].platform_id, 16U);
        acquisition->cached_status[index] =
            (iot_edge_v1_DeviceStatusReport)iot_edge_v1_DeviceStatusReport_init_zero;
    }
    acquisition->worker_required =
        dtu_count != 0U || output != 0U || acquisition->io_enabled ||
        acquisition->serial_path[0] != '\0' || access("/etc/init.d/dtu-io", X_OK) == 0;
    char detail[96];
    snprintf(detail, sizeof(detail), "platforms=%zu devices=%zu resources=%zu",
             source_count, output, link_count);
    edge_log_write("info", "config", "acquisition config applied", detail);
    for (size_t index = 0U; index < output; ++index) {
        const edge_acquisition_device *device = &devices[index];
        edge_log_local_config(device->platform_id,
                              device->config->device_id.bytes,
                              (unsigned)device->config->protocol,
                              (unsigned)device->endpoint->transport,
                              device->runtime.io_interval_ms,
                              device->config->report_interval_sec);
    }
    return true;
}

bool edge_acquisition_apply(edge_acquisition *acquisition,
                            const edge_runtime_config *config,
                            uint64_t now_ms, char *error, size_t error_size) {
    const uint8_t platform_id[16] = {0};
    const edge_acquisition_source source = {
        .platform_id = platform_id,
        .priority = 0U,
        .bootstrap = true,
        .config = config,
    };
    return edge_acquisition_apply_multi(acquisition, &source, 1U, now_ms,
                                        error, error_size);
}

size_t edge_acquisition_device_count(const edge_acquisition *acquisition) {
    return acquisition != NULL ? acquisition->device_count : 0U;
}

size_t edge_acquisition_resource_count(const edge_acquisition *acquisition) {
    return acquisition != NULL ? acquisition->link_count : 0U;
}
