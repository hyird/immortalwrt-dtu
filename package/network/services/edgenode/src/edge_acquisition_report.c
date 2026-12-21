#define _GNU_SOURCE

#include "edge_acquisition_internal.h"

void record_id(uint64_t now_ms, uint8_t output[16]) {
    uint8_t random[10];
    if (!edge_random_bytes(random, sizeof(random))) {
        /* The acquisition scheduler is single-threaded. Keep one sequence
         * across all its source files; forked workers are separated by PID.
         * Pack 32 PID bits and 42 sequence bits around the UUID's reserved
         * version/variant bits, which edge_protocol_uuid_v7 overwrites. */
        static uint64_t sequence;
        const uint64_t next = ++sequence;
        const uint32_t pid = (uint32_t)getpid();
        random[0] = (uint8_t)(pid >> 28U);
        random[1] = (uint8_t)(pid >> 20U);
        random[2] = (uint8_t)((pid >> 14U) & 0x3fU);
        random[3] = (uint8_t)(pid >> 6U);
        random[4] = (uint8_t)((pid << 2U) | ((next >> 40U) & 0x03U));
        for (size_t index = 5U; index < sizeof(random); ++index)
            random[index] = (uint8_t)(next >> ((9U - index) * 8U));
    }
    edge_protocol_uuid_v7(now_ms, random, output);
}

void edge_acq_acquisition_status_local(edge_acquisition *acquisition,
                                       const uint8_t platform_id[16],
                                       iot_edge_v1_DeviceStatusReport *report) {
    if (acquisition == NULL || platform_id == NULL || report == NULL)
        return;
    *report = (iot_edge_v1_DeviceStatusReport)iot_edge_v1_DeviceStatusReport_init_zero;
    const size_t capacity = sizeof(report->devices) / sizeof(report->devices[0]);
    for (size_t index = 0U; index < acquisition->device_count &&
                           report->devices_count < capacity; ++index) {
        edge_acquisition_device *device = &acquisition->devices[index];
        if (memcmp(device->platform_id, platform_id, 16U) != 0)
            continue;
        iot_edge_v1_DeviceStatus *status = &report->devices[report->devices_count++];
        edge_protocol_set_bytes(&status->device_id, sizeof(status->device_id.bytes),
                                 device->config->device_id.bytes, 16U);
        const bool connected = device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO
            ? acquisition->io_connected : device->link->fd >= 0;
        if (connected) {
            edge_copy_text(status->state, sizeof(status->state), "connected");
            status->client_count =
                connected && device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET ? 1U : 0U;
        } else if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
                   device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT) {
            edge_copy_text(status->state, sizeof(status->state), "reconnecting");
        } else {
            edge_copy_text(status->state, sizeof(status->state), "disconnected");
        }
        if (device->has_last_io_result && device->last_io_result != EDGE_IO_OK)
            edge_copy_text(status->reason, sizeof(status->reason),
                      device->last_error[0] != '\0' ? device->last_error
                                                     : io_result_name(device->last_io_result));
        else
            edge_copy_text(status->reason, sizeof(status->reason), "");
        status->last_activity_at_ms = device->last_activity_at_ms;
    }
}

void edge_acquisition_status(edge_acquisition *acquisition,
                             iot_edge_v1_DeviceStatusReport *report) {
    const uint8_t platform_id[16] = {0};
    edge_acquisition_status_for_platform(acquisition, platform_id, report);
}

void edge_acquisition_status_for_platform(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    iot_edge_v1_DeviceStatusReport *report) {
    if (acquisition == NULL || platform_id == NULL || report == NULL)
        return;
    *report = (iot_edge_v1_DeviceStatusReport)iot_edge_v1_DeviceStatusReport_init_zero;
    for (size_t index = 0U; index < acquisition->platform_count; ++index)
        if (memcmp(acquisition->platform_ids[index], platform_id, 16U) == 0) {
            *report = acquisition->cached_status[index];
            return;
        }
}

void edge_acq_clear_derived_pending(edge_acquisition_device *device) {
    if (!device->derived_pending)
        return;
    free(device->derived_pending->values);
    free(device->derived_pending);
    device->derived_pending = NULL;
}

void edge_acq_apply_telemetry_format(edge_acquisition *acquisition,
                                     const uint8_t platform_id[16], bool raw) {
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        if (memcmp(device->platform_id, platform_id, 16U) != 0 || device->raw_telemetry == raw)
            continue;
        device->raw_telemetry = raw;
        for (size_t point = 0; point < device->point_count; ++point)
            device->points[point].valid = false;
        if (raw) {
            device->derived_deadline = acquisition->gateway_enabled
                ? edge_derived_deadline(device->derived, edge_realtime_ms()) : INT64_MAX;
            edge_acq_clear_derived_pending(device);
        }
    }
}

void edge_acq_publish_gateway_value(edge_acquisition_device *device,
                                    const iot_edge_v1_TelemetryValue *value,
                                    int64_t observed_at_ms) {
    edge_acquisition *owner = device->owner;
    if (!owner->sample_callback || !owner->gateway_enabled) return;
    edge_acquisition_sample sample = {0};
    memcpy(sample.device_id, device->config->device_id.bytes, 16);
    snprintf(sample.element_id, sizeof(sample.element_id), "%s", value->element_id);
    sample.value = value->value;
    sample.valid = value->has_value && (!value->quality[0] || !strcmp(value->quality, "good"));
    sample.observed_at_ms = observed_at_ms;
    if (owner->worker_child) {
        if (!edge_acq_worker_send(owner, EDGE_ACQUISITION_EVENT_SAMPLE, device->platform_id, &sample, sizeof(sample)))
            syslog(LOG_WARNING, "Modbus gateway sample not delivered: acquisition backpressure");
    } else owner->sample_callback(owner->callback_context, device->platform_id, &sample);
}

bool edge_acq_update_derived(edge_acquisition_device *device,
                             const iot_edge_v1_TelemetryValue *values,
                             size_t count, int64_t now) {
    if (device->raw_telemetry && !device->owner->gateway_enabled) return false;
    const bool changed = edge_derived_update(device->derived, values, count, now);
    device->derived_deadline = edge_derived_deadline(device->derived, now);
    if (changed && device->owner->gateway_enabled) {
        for (size_t i = 0; i < edge_derived_count(device->derived); ++i) {
            const iot_edge_v1_TelemetryValue *value = edge_derived_value(device->derived, i);
            edge_acq_publish_gateway_value(device, value, value->sample_time_ms);
        }
    }
    return changed;
}

/* Upload chunks share one logical report ID; the platform commits only after
 * every chunk is present. Small cycles use one record directly. */
static bool publish_acquisition_cycle(edge_acquisition_device *device,
                                      const uint8_t platform_id[16],
                                      iot_edge_v1_TelemetryRecord *record) {
    if (device->raw_telemetry) {
        record->configuration_sha256.size = 32U;
        memcpy(record->configuration_sha256.bytes, device->configuration_digest, 32U);
    }
    size_t encoded = 0;
    if (!pb_get_encoded_size(&encoded, iot_edge_v1_TelemetryRecord_fields, record))
        return false;
    if (encoded <= 14000)
        return device->owner->telemetry(device->owner->callback_context, platform_id, record);
    /* Preflight the complete report before enqueuing any fragment. Use actual
     * encoded sizes, not fixed point/frame counts that waste an envelope and
     * acknowledgement on each nearly empty fragment. */
    size_t values = 0, raw = 0, parts = 0;
    while (values < record->values_count || raw < record->raw_payloads_count) {
        iot_edge_v1_TelemetryRecord part;
        if (parts == 256U || !edge_protocol_telemetry_slice(record, values, raw, 14000, &part))
            return false;
        values += part.values_count;
        raw += part.raw_payloads_count;
        ++parts;
    }
    if (parts == 0) return false;
    values = raw = 0;
    for (size_t index = 0; index < parts; ++index) {
        iot_edge_v1_TelemetryRecord part;
        if (!edge_protocol_telemetry_slice(record, values, raw, 14000, &part)) return false;
        values += part.values_count;
        raw += part.raw_payloads_count;
        uint8_t id[16]; record_id((uint64_t)edge_realtime_ms(), id);
        edge_protocol_set_bytes(&part.record_id, sizeof(part.record_id.bytes), id, 16);
        part.part_index = (uint32_t)index;
        part.part_count = (uint32_t)parts;
        if (!pb_get_encoded_size(&encoded, iot_edge_v1_TelemetryRecord_fields, &part) || encoded > 14000 ||
            !device->owner->telemetry(device->owner->callback_context, platform_id, &part)) return false;
    }
    return true;
}

bool edge_acq_publish_derived_expiry(edge_acquisition_device *device) {
    const int64_t now = edge_realtime_ms();
    if (!device->derived) return true;
    if (device->raw_telemetry) {
        if (device->owner->gateway_enabled && now >= device->derived_deadline)
            (void)edge_acq_update_derived(device, NULL, 0, now);
        return true;
    }
    if (!device->derived_pending && now >= device->derived_deadline) {
        iot_edge_v1_TelemetryRecord *record = calloc(1, sizeof(*record));
        if (!record) return false;
        record->values_count = (pb_size_t)edge_derived_count(device->derived);
        record->values = calloc(record->values_count, sizeof(*record->values));
        if (!record->values) { free(record); return false; }
        const bool changed = edge_acq_update_derived(device, NULL, 0, now);
        if (!changed) { free(record->values); free(record); return true; }
        edge_derived_values(device->derived, record->values);
        record->record_id.size = record->device_id.size = record->endpoint_id.size = 16;
        record_id((uint64_t)now, record->record_id.bytes);
        memcpy(record->device_id.bytes, device->config->device_id.bytes, 16);
        memcpy(record->endpoint_id.bytes, device->config->endpoint_id.bytes, 16);
        record->protocol = device->config->protocol; record->observed_at_ms = now; record->derived_update = true;
        edge_copy_text(record->direction, sizeof(record->direction), "UP");
        edge_copy_text(record->function_code, sizeof(record->function_code), "DERIVED");
        device->derived_pending = record;
    }
    if (!device->derived_pending) return true;
    if (!publish_acquisition_cycle(device, device->platform_id, device->derived_pending)) return false;
    edge_acq_clear_derived_pending(device);
    return true;
}

void edge_acq_log_report_result(edge_acquisition_device *device,
                                edge_local_report_result result, size_t frames) {
    const int64_t now = edge_realtime_ms();
    if (result == EDGE_LOCAL_REPORT_QUEUED) {
        if (device->last_queue_failure_log_ms != 0 ||
            device->last_report_success_log_ms == 0 ||
            now - device->last_report_success_log_ms >= EDGE_IO_LOG_REPEAT_MS) {
            edge_log_local_report(device->platform_id, device->config->device_id.bytes,
                                  (unsigned)device->config->protocol, result,
                                  (unsigned)device->point_count, (unsigned)frames);
            device->last_report_success_log_ms = now;
        }
        device->last_queue_failure_log_ms = 0;
    } else if (device->last_queue_failure_log_ms == 0 ||
               now - device->last_queue_failure_log_ms >= EDGE_IO_LOG_REPEAT_MS) {
        edge_log_local_report(device->platform_id, device->config->device_id.bytes,
                              (unsigned)device->config->protocol, result,
                              (unsigned)device->point_count, (unsigned)frames);
        device->last_queue_failure_log_ms = now;
    }
}

static bool device_report(void *context, const uint8_t platform_id[16],
                          const uint8_t device_id[16], const edge_device_sample *sample) {
    edge_acquisition_device *device = context;
    bool queued = false;
    edge_local_report_result result = EDGE_LOCAL_REPORT_ALLOCATION;
    (void)sample;
    iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
    const size_t capacity = device->point_count;
    size_t raw_capacity = 0;
    for (size_t index = 0; index < capacity; ++index)
        if (device->points[index].valid)
            for (const edge_acquisition_response *part = device->points[index].response; part; part = part->previous)
                ++raw_capacity;
    if (raw_capacity > 512) {
        edge_acq_log_report_result(device, EDGE_LOCAL_REPORT_FRAME_LIMIT, raw_capacity);
        return false;
    }
    if (raw_capacity == 0) {
        edge_acq_log_report_result(device, EDGE_LOCAL_REPORT_EMPTY, 0);
        return false;
    }
    if (!device->raw_telemetry)
        record.values = calloc(capacity + edge_derived_count(device->derived), sizeof(*record.values));
    record.raw_payloads = calloc(raw_capacity, sizeof(*record.raw_payloads));
    if (device->raw_telemetry)
        record.raw_requests = calloc(raw_capacity, sizeof(*record.raw_requests));
    record.raw_packet_ids = calloc(raw_capacity, sizeof(*record.raw_packet_ids));
    const edge_acquisition_response **responses = calloc(raw_capacity, sizeof(*responses));
    if ((!device->raw_telemetry && !record.values) || !record.raw_payloads || !record.raw_packet_ids || !responses ||
        (device->raw_telemetry && !record.raw_requests)) goto cleanup;
    for (size_t index = 0; index < capacity; ++index) {
        const edge_acquisition_point *point = &device->points[index];
        if (!point->valid || !point->response) continue;
        if (!device->raw_telemetry) record.values[record.values_count++] = point->value;
        for (const edge_acquisition_response *part = point->response; part; part = part->previous) {
            size_t raw = 0;
            while (raw < record.raw_payloads_count && responses[raw] != part) ++raw;
            if (raw < record.raw_payloads_count) continue;
            responses[raw] = part;
            ++record.raw_payloads_count;
        }
    }
    /* Point definitions may be in a different order from the read plan. */
    for (size_t i = 1; i < record.raw_payloads_count; ++i) {
        const edge_acquisition_response *response = responses[i];
        size_t j = i;
        while (j > 0 && responses[j-1]->sequence > response->sequence) {
            responses[j] = responses[j-1]; --j;
        }
        responses[j] = response;
    }
    for (size_t raw = 0; raw < record.raw_payloads_count; ++raw) {
        const edge_acquisition_response *response = responses[raw];
        record.raw_payloads[raw] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(response->size));
        record.raw_packet_ids[raw] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(16));
        if (!record.raw_payloads[raw] || !record.raw_packet_ids[raw]) goto cleanup;
        record.raw_payloads[raw]->size = (pb_size_t)response->size;
        memcpy(record.raw_payloads[raw]->bytes, response->bytes, response->size);
        if (device->raw_telemetry) {
            record.raw_requests[raw] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(response->request_size));
            if (!record.raw_requests[raw]) goto cleanup;
            record.raw_requests[raw]->size = (pb_size_t)response->request_size;
            memcpy(record.raw_requests[raw]->bytes, response->bytes + response->size, response->request_size);
        }
        record.raw_packet_ids[raw]->size = 16;
        memcpy(record.raw_packet_ids[raw]->bytes, response->packet_id, 16);
    }
    record.raw_packet_ids_count = record.raw_payloads_count;
    if (device->raw_telemetry) record.raw_requests_count = record.raw_payloads_count;
    result = EDGE_LOCAL_REPORT_EMPTY;
    if ((!device->raw_telemetry && !record.values_count) || !record.raw_payloads_count) goto cleanup;
    record.observed_at_ms = responses[0]->observed_at_ms;
    device->observed_at_ms = responses[record.raw_payloads_count-1]->observed_at_ms;
    edge_protocol_set_bytes(&record.record_id, sizeof(record.record_id.bytes), device->acquisition_id, 16);
    edge_protocol_set_bytes(&record.device_id, sizeof(record.device_id.bytes), device->config->device_id.bytes, 16);
    edge_protocol_set_bytes(&record.endpoint_id, sizeof(record.endpoint_id.bytes), device->config->endpoint_id.bytes, 16);
    record.protocol = device->config->protocol;
    edge_copy_text(record.function_code, sizeof(record.function_code), "POLL");
    edge_copy_text(record.function_name, sizeof(record.function_name), "定时采集");
    edge_copy_text(record.direction, sizeof(record.direction), "UP");
    iot_edge_v1_DeviceStatusReport *status = device->owner->status_scratch;
    edge_acq_acquisition_status_local(device->owner, platform_id, status);
    for (pb_size_t i = 0; i < status->devices_count; ++i)
        if (memcmp(status->devices[i].device_id.bytes, device_id, 16) == 0) {
            record.has_device_status = true; record.device_status = status->devices[i]; break;
        }
    if (!device->raw_telemetry) {
        edge_derived_values(device->derived, record.values + record.values_count);
        record.values_count += (pb_size_t)edge_derived_count(device->derived);
    }
    result = EDGE_LOCAL_REPORT_ENQUEUE;
    queued = publish_acquisition_cycle(device, platform_id, &record);
    if (!queued)
        syslog(LOG_ERR, "cannot queue complete acquisition cycle");
    else
        result = EDGE_LOCAL_REPORT_QUEUED;
cleanup:
    for (size_t index = 0; index < raw_capacity; ++index) {
        if (record.raw_payloads) free(record.raw_payloads[index]);
        if (record.raw_requests) free(record.raw_requests[index]);
        if (record.raw_packet_ids) free(record.raw_packet_ids[index]);
    }
    free(responses); free(record.raw_payloads); free(record.raw_requests); free(record.raw_packet_ids); free(record.values);
    edge_acq_log_report_result(device, result,
                      record.raw_payloads_count ? record.raw_payloads_count : raw_capacity);
    return queued;
}

static iot_edge_v1_CommandState command_state(edge_command_result result) {
    switch (result) {
    case EDGE_COMMAND_SUCCEEDED:
        return iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED;
    case EDGE_COMMAND_READBACK_MISMATCH:
        return iot_edge_v1_CommandState_COMMAND_STATE_READBACK_MISMATCH;
    case EDGE_COMMAND_DEVICE_OFFLINE:
        return iot_edge_v1_CommandState_COMMAND_STATE_DEVICE_OFFLINE;
    case EDGE_COMMAND_TIMED_OUT:
        return iot_edge_v1_CommandState_COMMAND_STATE_TIMED_OUT;
    case EDGE_COMMAND_REJECTED_START_EXPIRED:
        return iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    default:
        return iot_edge_v1_CommandState_COMMAND_STATE_FAILED;
    }
}

static void device_command_complete(void *context, const uint8_t platform_id[16],
                                    const uint8_t device_id[16],
                                    const uint8_t command_id[16],
                                    edge_command_result result,
                                    const edge_device_sample *actual) {
    edge_acquisition_device *device = context;
    (void)device_id;
    iot_edge_v1_CommandResult output = iot_edge_v1_CommandResult_init_zero;
    edge_protocol_set_bytes(&output.command_id, sizeof(output.command_id.bytes),
                            command_id, 16U);
    edge_protocol_set_bytes(&output.device_id, sizeof(output.device_id.bytes),
                            device->config->device_id.bytes,
                            device->config->device_id.size);
    output.state = command_state(result);
    output.completed_at_ms = edge_realtime_ms();
    edge_copy_text(output.message, sizeof(output.message),
              result == EDGE_COMMAND_SUCCEEDED ? "write and readback succeeded"
              : result == EDGE_COMMAND_READBACK_MISMATCH ? "write readback mismatch"
              : result == EDGE_COMMAND_DEVICE_OFFLINE ? "device offline"
              : result == EDGE_COMMAND_TIMED_OUT ? "device response timed out"
              : result == EDGE_COMMAND_REJECTED_START_EXPIRED
                    ? "command start deadline expired before southbound write"
                    : "device command failed");
    output.write_ack_missing = device->runtime.southbound_write_started &&
                               !device->runtime.write_ack_received;
    if (result != EDGE_COMMAND_SUCCEEDED)
        edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                             (unsigned)device->config->protocol,
                             EDGE_LOCAL_FAULT_COMMAND,
                             ((unsigned)result << 2U) |
                             (device->runtime.southbound_write_started ? 2U : 0U) |
                             (device->runtime.write_ack_received ? 1U : 0U));
    if (device->runtime.write_ack_received &&
        result != EDGE_COMMAND_SUCCEEDED && result != EDGE_COMMAND_READBACK_MISMATCH)
        edge_copy_text(output.message, sizeof(output.message),
                  "write acknowledged; readback failed or unavailable");
    const edge_write_command *command = &device->runtime.writes[device->runtime.write_head];
    edge_acquisition_point *point = edge_acq_find_point(device, command->element_id);
    if (point != NULL && actual != NULL && actual->size != 0U) {
        edge_acq_fill_point_value(device, point, actual->bytes, actual->size, device->read_response);
        if (point->valid) {
            output.actual_values[0] = point->value;
            output.actual_values_count = 1U;
        }
    }
    (void)device->owner->command(device->owner->callback_context,
                                 platform_id, &output);
}

static uint64_t device_monotonic_ms(void *context) {
    (void)context;
    return edge_monotonic_ms();
}

const edge_device_driver edge_acq_driver = {
    .connect = edge_acq_device_connect,
    .handshake = edge_acq_device_handshake,
    .read = edge_acq_device_read,
    .write_readback = edge_acq_device_write_readback,
    .monotonic_ms = device_monotonic_ms,
    .disconnect = edge_acq_device_disconnect,
    .report = device_report,
    .command_complete = device_command_complete};
