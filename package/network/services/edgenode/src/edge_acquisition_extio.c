#define _GNU_SOURCE

#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct edge_acquisition_extio_state {
    const iot_edge_v1_ExternalIoPointConfig *points[15];
    size_t count;
    uint64_t next_ms;
    uint64_t retry_ms;
    uint8_t *pending;
    size_t pending_size;
    uint8_t pending_id[16];
    bool unavailable;
    iot_edge_v1_CommandResult *result;
    uint64_t result_retry_ms;
};

bool configure_device_extio(const edge_runtime_config *config,
                                   edge_acquisition_device *devices,
                                   size_t output, uint64_t now_ms,
                                   char *error, size_t error_size) {
    edge_acquisition_device *runtime = &devices[output];
    const iot_edge_v1_DeviceConfig *device = runtime->config;
    edge_device_items items = edge_runtime_config_device_items(config, device->device_id.bytes);
    const iot_edge_v1_ConfigItem *entry;
    while ((entry = edge_device_items_next(&items))) {
        if (entry->which_item != iot_edge_v1_ConfigItem_external_io_tag)
            continue;
        if (!runtime->extio) {
            runtime->extio = calloc(1U, sizeof(*runtime->extio));
            if (!runtime->extio) {
                edge_set_error(error, error_size, "external IO memory allocation failed");
                return false;
            }
            runtime->extio->next_ms = now_ms;
        }
        const iot_edge_v1_ExternalIoPointConfig *point = &entry->item.external_io;
        if (runtime->extio->count == 15U ||
            (runtime->extio->count != 0U &&
             memcmp(runtime->extio->points[0]->model_id.bytes, point->model_id.bytes, 16U) != 0)) {
            edge_set_error(error, error_size, "invalid external IO model or point count");
            return false;
        }
        if (point->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO) {
            for (size_t previous = 0U; previous < output; ++previous)
                for (size_t p = 0U; devices[previous].extio && p < devices[previous].extio->count; ++p)
                    if (devices[previous].extio->points[p]->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO &&
                        strcmp(devices[previous].extio->points[p]->channel, point->channel) == 0) {
                        edge_set_error(error, error_size,
                                  "external IO output belongs to another device or platform");
                        return false;
                    }
        }
        runtime->extio->points[runtime->extio->count++] = point;
    }
    return true;
}

static void local_destroy(edge_acquisition_device *device) {
    edge_acquisition_extio_state *extio = device->extio;
    if (extio) {
        free(extio->pending);
        free(extio->result);
        free(extio);
    }
}

static bool local_pending(const edge_acquisition_device *device, bool taking_port) {
    const edge_acquisition_extio_state *extio = device->extio;
    return !taking_port && extio && (extio->pending || extio->result);
}

static void edge_acq_extio_commit_record(edge_acquisition_device *device, const uint8_t id[16]) {
    if (device && device->extio && device->extio->pending &&
        !memcmp(device->extio->pending_id, id, 16U)) {
        free(device->extio->pending);
        device->extio->pending = NULL;
        device->extio->pending_size = 0;
    }
}

static void edge_acq_extio_commit_command(edge_acquisition *acquisition, const uint8_t platform_id[16],
                                   edge_acquisition_device *device, const uint8_t id[16]) {
    if (device && device->extio && device->extio->result &&
        !memcmp(device->extio->result->command_id.bytes, id, 16U)) {
        free(device->extio->result);
        device->extio->result = NULL;
    }
    const size_t platform = edge_acq_platform_index(acquisition, platform_id);
    if (platform != SIZE_MAX && acquisition->node_io[platform].pending &&
        !memcmp(acquisition->node_io[platform].result.command_id.bytes, id, 16U))
        acquisition->node_io[platform].pending = false;
}

const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition) {
    return acquisition ? &acquisition->io_capability : NULL;
}

static bool valid_output_value(const iot_edge_v1_CommandRequest *request) {
    const iot_edge_v1_CommandValue *value = &request->values[0];
    return request->external_io && request->command_id.size == 16U && request->values_count == 1U &&
           value->has_expected && value->expected.which_value == iot_edge_v1_ScalarValue_string_value_tag &&
           (!strcmp(value->expected.value.string_value, "0") || !strcmp(value->expected.value.string_value, "1"));
}

static const iot_edge_v1_ExternalIoPointConfig *edge_acq_external_io_command_point(
    edge_acquisition_device *device, const iot_edge_v1_CommandRequest *request) {
    if (!device || !device->extio || !device->external_io_enabled || !valid_output_value(request))
        return NULL;
    for (size_t i = 0; i < device->extio->count; ++i)
        if (device->extio->points[i]->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO &&
            !strcmp(device->extio->points[i]->point_id, request->values[0].element_id)) return device->extio->points[i];
    return NULL;
}

static bool node_io_channel_unbound(const edge_acquisition *acquisition, const char *channel) {
    for (size_t i = 0; i < acquisition->device_count; ++i)
        for (size_t j = 0; acquisition->devices[i].extio && j < acquisition->devices[i].extio->count; ++j)
            if (!strcmp(acquisition->devices[i].extio->points[j]->channel, channel)) return false;
    return true;
}

static bool edge_acq_node_io_request_valid(const edge_acquisition *acquisition, const iot_edge_v1_CommandRequest *request) {
    if (request->device_id.size || !valid_output_value(request) ||
        strcmp(request->values[0].element_id, request->node_io_channel) ||
        !node_io_channel_unbound(acquisition, request->node_io_channel))
        return false;
    for (size_t i = 0; i < acquisition->io_capability.count; ++i) {
        const edge_external_io_channel *channel = &acquisition->io_capability.channels[i];
        if (!strcmp(channel->channel, request->node_io_channel))
            return channel->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO && channel->available && channel->controllable;
    }
    return false;
}

static bool local_prepare(edge_acquisition *acquisition, edge_acquisition_device *device,
                          const edge_acq_command *input, edge_write_command *write,
                          char *error, size_t capacity) {
    (void)write;
    const iot_edge_v1_CommandRequest *request = input->request;
    if (request->node_io_channel[0] ? edge_acq_node_io_request_valid(acquisition, request)
                                    : edge_acq_external_io_command_point(device, request) != NULL)
        return true;
    edge_set_error(error, capacity, "external IO point is unavailable or not writable");
    return false;
}

typedef struct {
    edge_acquisition *acquisition;
    const edge_acq_command *input;
} external_io_write_guard;

static bool external_io_write_permitted(void *context) {
    const external_io_write_guard *guard = context;
    const edge_acq_command *input = guard->input;
    const char *channel = input->request->node_io_channel;
    const uint64_t now = edge_monotonic_ms();
    return (!channel[0] || node_io_channel_unbound(guard->acquisition, channel)) &&
        now && now < input->start_before_monotonic_ms && now < input->mapping_valid_until_monotonic_ms &&
        command_clock_generation_is_current(guard->acquisition, input->platform_id, input->command_clock_generation);
}

static bool edge_acq_external_io_command(edge_acquisition *acquisition, edge_acquisition_device *device,
                                  const edge_acq_command *input) {
    const iot_edge_v1_CommandRequest *request = input->request;
    const bool node_command = request->node_io_channel[0] != 0;
    const size_t platform = node_command ? edge_acq_platform_index(acquisition, input->platform_id) : SIZE_MAX;
    const iot_edge_v1_ExternalIoPointConfig *point = node_command ? NULL : edge_acq_external_io_command_point(device, request);
    if (platform != SIZE_MAX && acquisition->node_io[platform].pending &&
        !memcmp(acquisition->node_io[platform].result.command_id.bytes, request->command_id.bytes, 16U))
        return true;
    if (acquisition->swap_state != EDGE_ACQ_RUNNING ||
        (node_command ? platform == SIZE_MAX || acquisition->node_io[platform].pending ||
                        !edge_acq_node_io_request_valid(acquisition, request)
                      : !point || device->extio->result))
        return false;
    external_io_write_guard guard = {acquisition, input};
    if (!external_io_write_permitted(&guard)) return false;
    iot_edge_v1_CommandResult *result = calloc(1, sizeof(*result));
    if (!result) return false;
    edge_device_runtime *commands = node_command ? &acquisition->node_io[platform].commands : &device->runtime;
    if (!edge_device_runtime_claim_command_id(commands, request->command_id.bytes)) { free(result); return false; }
    edge_protocol_set_id(&result->command_id, request->command_id.bytes);
    if (node_command) edge_copy_text(result->node_io_channel, sizeof(result->node_io_channel), request->node_io_channel);
    else {
        edge_protocol_set_id(&result->device_id, request->device_id.bytes);
    }
    const char *channel = node_command ? request->node_io_channel : point->channel;
    const bool expected = !strcmp(request->values[0].expected.value.string_value, "1");
    bool started = false, actual = false;
    const bool success = edge_external_io_write(NULL, channel, expected, external_io_write_permitted, &guard, &started, &actual);
    result->state = success ? iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED :
        started ? iot_edge_v1_CommandState_COMMAND_STATE_FAILED : iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    result->write_ack_missing = started && !success;
    result->completed_at_ms = edge_realtime_ms();
    edge_copy_text(result->message, sizeof(result->message), success ? "external IO output readback confirmed" :
              started ? "external IO write result is uncertain" : "external IO write was not started");
    if (success) {
        result->actual_values_count = 1U;
        iot_edge_v1_TelemetryValue *value = &result->actual_values[0];
        edge_copy_text(value->element_id, sizeof(value->element_id), node_command ? channel : point->point_id);
        edge_copy_text(value->name, sizeof(value->name), node_command ? channel : point->name);
        value->has_value = true;
        value->value.kind = iot_edge_v1_ValueKind_VALUE_BOOL;
        value->value.which_value = iot_edge_v1_ScalarValue_bool_value_tag;
        value->value.value.bool_value = actual;
        if (!node_command)
            (void)edge_acq_update_derived(device, value, 1U, result->completed_at_ms);
    }
    if (node_command) {
        acquisition->node_io[platform].result = *result;
        acquisition->node_io[platform].pending = true;
        acquisition->node_io[platform].retry_ms = 0;
        free(result);
    } else {
        device->extio->result = result;
        device->extio->result_retry_ms = 0;
    }
    acquisition->io_next_read_ms = 0;
    return true;
}

static bool io_capability_changed(const edge_external_io_snapshot *left, const edge_external_io_snapshot *right) {
    if (left->supported != right->supported || left->count != right->count) return true;
    for (size_t i = 0; i < left->count; ++i) {
        const edge_external_io_channel *a = &left->channels[i], *b = &right->channels[i];
        if (strcmp(a->channel, b->channel) || a->kind != b->kind || a->available != b->available || a->controllable != b->controllable || (a->available && a->value != b->value)) return true;
    }
    return false;
}

static bool read_external_io(edge_acquisition *acquisition, uint64_t now, edge_external_io_snapshot *snapshot) {
    const bool connected = edge_external_io_read(NULL, snapshot);
    if (!connected) {
        *snapshot = acquisition->io_capability;
        for (size_t i = 0; i < snapshot->count; ++i) {
            snapshot->channels[i].available = false;
            snapshot->channels[i].controllable = false;
        }
        acquisition->io_reconnect_ms = now + 5000U;
    }
    acquisition->io_connected = connected;
    acquisition->io_next_read_ms = now + 1000U;
    if (!acquisition->io_capability_seen || io_capability_changed(&acquisition->io_capability, snapshot)) {
        acquisition->io_capability = *snapshot;
        acquisition->io_capability_seen = true;
        if (acquisition->platform_count)
            edge_acq_ipc_capability(acquisition, snapshot);
    }
    return connected;
}

static bool prepare_external_io(edge_acquisition_device *device, const edge_external_io_snapshot *snapshot, uint64_t now) {
    edge_acquisition_extio_state *extio = device->extio;
    iot_edge_v1_TelemetryValue values[15] = {0};
    bool any_available = false;
    for (size_t i = 0; i < extio->count; ++i) {
        const iot_edge_v1_ExternalIoPointConfig *point = extio->points[i];
        iot_edge_v1_TelemetryValue *value = &values[i];
        edge_copy_text(value->element_id, sizeof(value->element_id), point->point_id);
        edge_copy_text(value->name, sizeof(value->name), point->name);
        edge_copy_text(value->unit, sizeof(value->unit), point->unit);
        value->hidden = point->hidden;
        for (size_t j = 0; j < snapshot->count; ++j) {
            const edge_external_io_channel *channel = &snapshot->channels[j];
            if (strcmp(channel->channel, point->channel) || channel->kind != point->kind || !channel->available) continue;
            value->has_value = true;
            if (point->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI) {
                value->value.kind = iot_edge_v1_ValueKind_VALUE_DOUBLE;
                value->value.which_value = iot_edge_v1_ScalarValue_double_value_tag;
                value->value.value.double_value = (double)channel->value / 1000.0;
            } else {
                value->value.kind = iot_edge_v1_ValueKind_VALUE_BOOL;
                value->value.which_value = iot_edge_v1_ScalarValue_bool_value_tag;
                value->value.value.bool_value = channel->value != 0;
            }
            any_available = true;
            break;
        }
    }
    for (size_t i = 0; i < extio->count; ++i)
        edge_acq_publish_gateway_value(device, &values[i], edge_realtime_ms());
    (void)edge_acq_update_derived(device, values, extio->count, edge_realtime_ms());
    const uint64_t interval = device->config->io_interval_ms ? device->config->io_interval_ms : (uint64_t)device->config->report_interval_sec * 1000U;
    extio->next_ms = now + interval;
    if (!any_available && extio->unavailable) return true;
    extio->unavailable = !any_available;
    iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
    record.record_id.size = 16U;
    record_id((uint64_t)edge_realtime_ms(), record.record_id.bytes);
    edge_protocol_set_id(&record.device_id, device->config->device_id.bytes);
    edge_protocol_set_id(&record.endpoint_id, device->config->endpoint_id.bytes);
    edge_protocol_set_id(&record.model_id, extio->points[0]->model_id.bytes);
    record.protocol = iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO;
    record.configuration_sha256.size = 32U;
    memcpy(record.configuration_sha256.bytes, device->configuration_digest, 32U);
    record.observed_at_ms = edge_realtime_ms();
    record.values = values;
    record.values_count = (pb_size_t)extio->count;
    edge_copy_text(record.direction, sizeof(record.direction), "UP");
    if (!edge_acq_ipc_encode_io(&record, &extio->pending, &extio->pending_size))
        return false;
    memcpy(extio->pending_id, record.record_id.bytes, 16U);
    extio->retry_ms = now;
    return true;
}

static bool local_due(const edge_acquisition_device *device, uint64_t now) {
    const edge_acquisition_extio_state *io = device->extio;
    return device->owner->swap_state == EDGE_ACQ_RUNNING && device->external_io_enabled &&
           io && io->count && !io->pending && now >= io->next_ms;
}

static void local_tick_shared(edge_acquisition *acquisition, uint64_t now) {
    bool due = false;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        if (local_due(device, now)) { due = true; break; }
    }
    if (due || (acquisition->swap_state == EDGE_ACQ_RUNNING && now >= acquisition->io_next_read_ms && (acquisition->io_connected || now >= acquisition->io_reconnect_ms) && (acquisition->io_enabled || access("/etc/init.d/dtu-io", X_OK) == 0))) {
        edge_external_io_snapshot snapshot = {0};
        (void)read_external_io(acquisition, now, &snapshot);
        for (size_t i = 0; i < acquisition->device_count; ++i) {
            edge_acquisition_device *device = &acquisition->devices[i];
            if (local_due(device, now) && !prepare_external_io(device, &snapshot, now)) {
                edge_log_local_fault(device->platform_id, device->config->device_id.bytes, 0U, EDGE_LOCAL_FAULT_WORKER_ENCODE, 3U);
            }
        }
    }
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        edge_acquisition_extio_state *extio = device->extio;
        if (!extio) continue;
        if (extio->result && now >= extio->result_retry_ms) {
            edge_acq_ipc_io_result(acquisition, device->platform_id, extio->result);
            extio->result_retry_ms = now + 1000U;
        }
        if (!device->external_io_enabled || !extio->pending || now < extio->retry_ms) continue;
        edge_acq_ipc_io_record(acquisition, device->platform_id, extio->pending, extio->pending_size);
        extio->retry_ms = now + 1000U;
    }
    for (size_t i = 0; i < acquisition->platform_count; ++i) {
        if (acquisition->node_io[i].pending && now >= acquisition->node_io[i].retry_ms) {
            edge_acq_ipc_io_result(acquisition, acquisition->platform_ids[i], &acquisition->node_io[i].result);
            acquisition->node_io[i].retry_ms = now + 1000U;
        }
    }
}

static bool local_init(edge_acquisition_device *devices, size_t index, uint64_t now,
                       char *error, size_t capacity) {
    (void)now;
    const edge_acquisition_device *device = &devices[index];
    if (device->endpoint->transport != iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO ||
        !device->extio || device->point_count) {
        edge_set_error(error, capacity, "invalid standalone external IO device");
        return false;
    }
    return true;
}

static bool local_connected(const edge_acquisition_device *device) {
    return device->owner->io_connected;
}

static bool local_submit(edge_acquisition *acquisition, edge_acquisition_device *device,
                         const edge_acq_command *input, char *error, size_t capacity) {
    if (edge_acq_external_io_command(acquisition, device, input))
        return true;
    edge_set_error(error, capacity, "external IO command rejected");
    return false;
}

static void local_commit(edge_acquisition *acquisition, const uint8_t platform[16],
                         edge_acquisition_device *device, const edge_driver_receipt *receipt) {
    if (receipt->command)
        edge_acq_extio_commit_command(acquisition, platform, device, receipt->id);
    else
        edge_acq_extio_commit_record(device, receipt->id);
}

const edge_driver_ops edge_local_driver = {
    .init = local_init, .destroy = local_destroy, .connected = local_connected,
    .pending = local_pending, .tick_shared = local_tick_shared,
    .prepare = local_prepare, .submit = local_submit, .commit = local_commit,
};
