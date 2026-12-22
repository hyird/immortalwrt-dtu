#define _GNU_SOURCE

#include "edge_acquisition_events.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_process.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Only notification-capable services promise a lease renewal after 30 s. */
#define IO_WATCH_TIMEOUT_MS 45000U

struct edge_acquisition_extio_state {
    const iot_edge_v1_ExternalIoPointConfig *points[15];
    size_t count;
    uint64_t next_ms;
    uint64_t retry_ms;
    uint8_t *pending;
    size_t pending_size;
    uint8_t pending_id[16];
    bool unavailable, expired;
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
            if (!device->io_interval_ms && !device->report_interval_sec) {
                edge_set_error(error, error_size, "external IO sampling interval is missing");
                return false;
            }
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
    const size_t platform = edge_acq_platform_index(acquisition, input->platform_id);
    if (platform != SIZE_MAX && acquisition->platform_io[platform] &&
        (request->node_io_channel[0] ? edge_acq_node_io_request_valid(acquisition, request)
                                     : edge_acq_external_io_command_point(device, request) != NULL))
        return true;
    edge_set_error(error, capacity, "external IO point is unavailable or not writable");
    return false;
}

/* Keep only the immutable command fields needed after the IPC buffer is reused.
 * One physical bus runs one operation at a time, including readback. */
typedef struct edge_acq_output {
    struct edge_acq_output *next;
    edge_acquisition *owner;
    edge_acquisition_device *device;
    const iot_edge_v1_ExternalIoPointConfig *point;
    iot_edge_v1_CommandResult *result;
    size_t platform;
    uint64_t deadline;
    uint32_t generation;
    bool expected;
} edge_acq_output;

static bool external_io_write_permitted(void *context) {
    const edge_acq_output *output = context;
    const edge_acquisition *owner = output->owner;
    const uint64_t now = edge_monotonic_ms();
    return owner->platform_io[output->platform] && now && now < output->deadline &&
        command_clock_generation_is_current(owner, owner->platform_ids[output->platform],
                                            output->generation);
}

static bool edge_acq_external_io_command(edge_acquisition *acquisition, edge_acquisition_device *device,
                                  const edge_acq_command *input) {
    const iot_edge_v1_CommandRequest *request = input->request;
    const bool node_command = request->node_io_channel[0] != 0;
    const size_t platform = edge_acq_platform_index(acquisition, input->platform_id);
    const iot_edge_v1_ExternalIoPointConfig *point = node_command ? NULL : edge_acq_external_io_command_point(device, request);
    if (platform == SIZE_MAX || (!node_command && !point))
        return false;
    struct edge_acq_local_job *jobs = acquisition->local_job;
    for (const edge_acq_output *it = jobs->head; it; it = it->next)
        if (it->platform == platform && it->device == device)
            return !memcmp(it->result->command_id.bytes, request->command_id.bytes, 16U);
    const iot_edge_v1_CommandResult *pending = node_command
        ? (acquisition->node_io[platform].pending ? &acquisition->node_io[platform].result : NULL)
        : device->extio->result;
    if (pending)
        return !memcmp(pending->command_id.bytes, request->command_id.bytes, 16U);
    if (acquisition->swap_state != EDGE_ACQ_RUNNING ||
        (node_command && !edge_acq_node_io_request_valid(acquisition, request)))
        return false;
    edge_acq_output *output = calloc(1, sizeof(*output));
    if (!output) return false;
    output->owner = acquisition;
    output->platform = platform;
    output->device = device;
    output->point = point;
    output->generation = input->command_clock_generation;
    output->deadline = input->start_before_monotonic_ms < input->mapping_valid_until_monotonic_ms
        ? input->start_before_monotonic_ms : input->mapping_valid_until_monotonic_ms;
    output->expected = !strcmp(request->values[0].expected.value.string_value, "1");
    edge_device_runtime *commands = node_command ? &acquisition->node_io[platform].commands : &device->runtime;
    iot_edge_v1_CommandResult *result = node_command ?
        &acquisition->node_io[platform].result : calloc(1, sizeof(*result));
    if (!result || !external_io_write_permitted(output) ||
        !edge_device_runtime_claim_command_id(commands, request->command_id.bytes)) {
        if (!node_command) free(result);
        free(output);
        return false;
    }
    output->result = result;
    if (node_command) {
        memset(result, 0, sizeof(*result));
        edge_copy_text(result->node_io_channel, sizeof(result->node_io_channel), request->node_io_channel);
    } else {
        edge_protocol_set_id(&result->device_id, request->device_id.bytes);
    }
    edge_protocol_set_id(&result->command_id, request->command_id.bytes);
    if (jobs->tail) jobs->tail->next = output;
    else jobs->head = output;
    jobs->tail = output;
    return true;
}

static void finish_output(edge_acquisition *acquisition, const edge_external_io_reply *reply) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    edge_acq_output *output = jobs->head;
    iot_edge_v1_CommandResult *result = output->result;
    const iot_edge_v1_ExternalIoPointConfig *point = output->point;
    const bool node_command = !point;
    const char *channel = result->node_io_channel;
    const size_t platform = output->platform;
    edge_acquisition_device *device = output->device;
    const bool started = reply->started, actual = reply->actual, success = reply->success;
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
        acquisition->node_io[platform].pending = true;
        acquisition->node_io[platform].retry_ms = 0;
    } else {
        device->extio->result = result;
        device->extio->result_retry_ms = 0;
    }
    jobs->head = output->next;
    if (!jobs->head) jobs->tail = NULL;
    free(output);
    acquisition->io_refresh = true;
}

static bool io_capability_changed(const edge_external_io_snapshot *left, const edge_external_io_snapshot *right) {
    if (left->supported != right->supported || left->count != right->count) return true;
    for (size_t i = 0; i < left->count; ++i) {
        const edge_external_io_channel *a = &left->channels[i], *b = &right->channels[i];
        if (strcmp(a->channel, b->channel) || a->kind != b->kind || a->available != b->available || a->controllable != b->controllable || (a->available && a->value != b->value)) return true;
    }
    return false;
}

static void update_capability(edge_acquisition *acquisition, uint64_t now,
                              edge_external_io_snapshot *snapshot, bool connected) {
    if (!connected) {
        *snapshot = acquisition->io_capability;
        for (size_t i = 0; i < snapshot->count; ++i) {
            snapshot->channels[i].available = false;
            snapshot->channels[i].controllable = false;
        }
        acquisition->io_reconnect_ms = now + 5000U;
    }
    acquisition->io_connected = connected;
    if (!acquisition->io_capability_seen || io_capability_changed(&acquisition->io_capability, snapshot)) {
        acquisition->io_capability = *snapshot;
        acquisition->io_capability_seen = true;
        if (acquisition->platform_count)
            edge_acq_ipc_capability(acquisition, snapshot);
    }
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
    if (any_available || !extio->expired) {
        const int64_t timestamp = edge_realtime_ms();
        for (size_t i = 0; i < extio->count; ++i)
            edge_acq_publish_gateway_value(device, &values[i], timestamp);
        (void)edge_acq_update_derived(device, values, extio->count, timestamp);
    }
    extio->expired = !any_available;
    /* Invalidate the gateway on time even when the preceding sample is
     * awaiting a receipt. Never replace that record or its identity. */
    if (extio->pending) return true;
    const uint64_t interval = device->config->io_interval_ms ? device->config->io_interval_ms : (uint64_t)device->config->report_interval_sec * 1000U;
    extio->next_ms = now + interval;
    if (!any_available && extio->unavailable) return true;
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
    extio->unavailable = !any_available;
    memcpy(extio->pending_id, record.record_id.bytes, 16U);
    extio->retry_ms = now;
    return true;
}

static bool local_due(const edge_acquisition_device *device, uint64_t now) {
    const edge_acquisition_extio_state *io = device->extio;
    return device->owner->swap_state == EDGE_ACQ_RUNNING && device->external_io_enabled &&
           io && io->count && !io->pending && now >= io->next_ms;
}

static void finish_sample(edge_acquisition *acquisition, edge_external_io_snapshot *snapshot,
                          uint64_t now, bool connected) {
    update_capability(acquisition, now, snapshot, connected);
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        if (local_due(device, now) && !prepare_external_io(device, snapshot, now))
            edge_log_local_fault(device->platform_id, device->config->device_id.bytes, 0U,
                                 EDGE_LOCAL_FAULT_WORKER_ENCODE, 3U);
    }
}

static void finish_operation(edge_acquisition *acquisition, edge_external_io_reply *reply) {
    if (acquisition->local_job->writing)
        finish_output(acquisition, reply);
    else
        finish_sample(acquisition, &reply->snapshot, edge_monotonic_ms(), reply->success);
}

static bool watching(const edge_acquisition *acquisition) {
    return acquisition->io_enabled && acquisition->swap_state == EDGE_ACQ_RUNNING;
}

/* Close the readiness interest immediately, but keep the PID until SIGCHLD.
 * A disabled channel or configuration drain is not a service outage. */
static void stop_watch(edge_acquisition *acquisition, uint64_t now) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    edge_external_io_cancel(&jobs->watch);
    close_fd(&jobs->watch.fd);
    jobs->sampling = false;
    if (watching(acquisition))
        finish_sample(acquisition, &(edge_external_io_snapshot){0}, now, false);
}

void edge_acq_local_exited(edge_acquisition *acquisition) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    edge_external_io_reply reply;
    if (jobs->bus.pid && edge_external_io_collect(&jobs->bus, &reply))
        finish_operation(acquisition, &reply);
    if (jobs->watch.pid && edge_process_reap_nonblock(&jobs->watch.pid) && jobs->watch.fd >= 0)
        stop_watch(acquisition, edge_monotonic_ms());
}

uint64_t edge_acq_local_interest(edge_acquisition *acquisition, struct pollfd *fd, uint64_t now) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    edge_external_io_job *watch = &jobs->watch;
    *fd = (struct pollfd){.fd = -1, .events = POLLIN};
    if (jobs->bus.pid && now >= jobs->bus.deadline_ms)
        edge_external_io_cancel(&jobs->bus);
    uint64_t next = jobs->bus.pid ? jobs->bus.deadline_ms : UINT64_MAX;
    if (watch->pid && watch->fd >= 0) {
        if (now >= watch->deadline_ms || (!jobs->sampling && !watching(acquisition))) {
            stop_watch(acquisition, now);
        } else {
            if (!edge_acq_ipc_pending(acquisition)) fd->fd = watch->fd;
            if (watch->deadline_ms < next) next = watch->deadline_ms;
        }
    }
    return next;
}

void edge_acq_local_ready(edge_acquisition *acquisition, uint64_t now) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    edge_external_io_job *watch = &jobs->watch;
    edge_external_io_sample sample;
    const ssize_t size = recv(watch->fd, &sample, sizeof(sample), MSG_TRUNC);
    if (size < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (size == 1) {
        const uint8_t event = *(const uint8_t *)&sample;
        if (event == EDGE_IO_CHANGED) acquisition->io_refresh = true;
        /* A stream of invalidations cannot extend a pending RPC deadline. */
        if (!jobs->sampling) watch->deadline_ms = now + IO_WATCH_TIMEOUT_MS;
        return;
    }
    if (size != sizeof(sample) || !jobs->sampling) {
        stop_watch(acquisition, now);
        return;
    }
    jobs->sampling = false;
    acquisition->io_legacy = !sample.notifications;
    watch->deadline_ms = sample.notifications ? now + IO_WATCH_TIMEOUT_MS : UINT64_MAX;
    if (!watching(acquisition)) return;
    finish_sample(acquisition, &sample.snapshot, now, true);
}

void edge_acq_local_stop(edge_acquisition *acquisition) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    if (jobs->bus.pid) {
        edge_external_io_cancel(&jobs->bus);
        close_fd(&jobs->bus.fd);
    }
    if (jobs->watch.pid) {
        edge_external_io_cancel(&jobs->watch);
        close_fd(&jobs->watch.fd);
    }
    while (jobs->head) {
        edge_acq_output *output = jobs->head;
        jobs->head = output->next;
        if (output->point) free(output->result);
        free(output);
    }
}

static uint64_t next_operation(const edge_acquisition *acquisition) {
    const struct edge_acq_local_job *jobs = acquisition->local_job;
    if (jobs->bus.pid || jobs->sampling) return UINT64_MAX;
    if (jobs->head) return 0;
    if (acquisition->swap_state != EDGE_ACQ_RUNNING) return UINT64_MAX;
    if (!acquisition->io_enabled)
        return jobs->advertised && !acquisition->io_capability_seen ? 0 : UINT64_MAX;
    if (!jobs->watch.pid)
        return acquisition->io_connected ? 0 : acquisition->io_reconnect_ms;
    if (jobs->watch.fd < 0) return UINT64_MAX;
    if (acquisition->io_refresh) return 0;
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        const edge_acquisition_device *device = &acquisition->devices[i];
        if (local_due(device, next))
            next = device->extio->next_ms;
    }
    return next;
}

/* Loss of a subscription invalidates each point at its own next sample
 * deadline, not at the reconnect deadline. No repeated offline sampling. */
static bool needs_expiry(const edge_acquisition_device *device) {
    const edge_acquisition *owner = device->owner;
    const edge_acquisition_extio_state *io = device->extio;
    return watching(owner) && device->external_io_enabled && owner->io_capability_seen &&
           !owner->io_connected && !io->unavailable && (!io->pending || !io->expired);
}

uint64_t edge_acq_local_deadline(const edge_acquisition *acquisition) {
    uint64_t next = next_operation(acquisition);
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        const edge_acquisition_extio_state *io = acquisition->devices[i].extio;
        if (!io) continue;
        if (needs_expiry(&acquisition->devices[i]) && io->next_ms < next) next = io->next_ms;
        if (io->result && io->result_retry_ms < next) next = io->result_retry_ms;
        if (io->pending && io->retry_ms < next) next = io->retry_ms;
    }
    for (size_t i = 0; i < acquisition->platform_count; ++i)
        if (acquisition->node_io[i].pending && acquisition->node_io[i].retry_ms < next)
            next = acquisition->node_io[i].retry_ms;
    return next;
}

static void local_tick_shared(edge_acquisition *acquisition, uint64_t now) {
    struct edge_acq_local_job *jobs = acquisition->local_job;
    if (now >= next_operation(acquisition)) {
        edge_acq_output *output = jobs->head;
        jobs->advertised = false;
        if (!output && acquisition->io_enabled) {
            edge_external_io_job *watch = &jobs->watch;
            acquisition->io_refresh = false;
            if (!watch->pid) {
                jobs->sampling = edge_external_io_watch_start(watch, NULL);
                if (!jobs->sampling)
                    finish_sample(acquisition, &(edge_external_io_snapshot){0}, now, false);
            } else {
                const uint8_t request = 1;
                if (send(watch->fd, &request, sizeof(request), MSG_NOSIGNAL) != sizeof(request)) {
                    stop_watch(acquisition, now);
                } else {
                    jobs->sampling = true;
                    watch->deadline_ms = now + EDGE_EXTERNAL_IO_DEADLINE_MS;
                }
            }
        } else {
            jobs->writing = output != NULL;
            const char *channel = !output ? NULL :
                output->point ? output->point->channel : output->result->node_io_channel;
            if ((output && !external_io_write_permitted(output)) ||
                !edge_external_io_start(&jobs->bus, NULL, channel, output && output->expected,
                                        external_io_write_permitted, output))
                finish_operation(acquisition, &(edge_external_io_reply){0});
        }
    }
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        edge_acquisition_extio_state *extio = device->extio;
        if (!extio) continue;
        if (now >= extio->next_ms && needs_expiry(device) &&
            !prepare_external_io(device, &acquisition->io_capability, now))
            edge_log_local_fault(device->platform_id, device->config->device_id.bytes, 0U,
                                 EDGE_LOCAL_FAULT_WORKER_ENCODE, 3U);
        if (extio->result && now >= extio->result_retry_ms) {
            edge_acq_ipc_io_result(acquisition, device->platform_id, extio->result);
            extio->result_retry_ms = now + 1000U;
        }
        /* Disabling IO only closes sampling admission. Retain the original
         * encoded bytes and ID through drain until their actual commit. */
        if (!extio->pending || now < extio->retry_ms) continue;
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
