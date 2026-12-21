#define _GNU_SOURCE

#include "edge_acquisition_internal.h"

void edge_acquisition_set_sample_callback(edge_acquisition *acquisition,
                                          edge_acquisition_sample_callback callback) {
    if (acquisition) {
        acquisition->sample_callback = callback;
        acquisition->gateway_enabled = callback != NULL;
    }
}

bool edge_acquisition_set_gateway_enabled(edge_acquisition *acquisition, bool enabled) {
    if (!acquisition || (enabled && !acquisition->sample_callback)) return false;
    if (acquisition->worker_pid > 0) {
        const uint8_t value = enabled ? 1 : 0;
        if (!edge_acq_worker_send(acquisition, EDGE_ACQUISITION_CONTROL_GATEWAY, (const uint8_t[16]){0}, &value, 1)) return false;
    }
    acquisition->gateway_enabled = enabled;
    return true;
}

void edge_acquisition_set_debug_callback(edge_acquisition *acquisition, edge_acquisition_debug_callback callback) {
    if (acquisition) acquisition->debug = callback;
}

void edge_acquisition_set_dtu_callback(edge_acquisition *acquisition, edge_acquisition_dtu_callback callback) {
    if (acquisition) acquisition->dtu_callback = callback;
}

edge_acquisition *edge_acquisition_create(
    edge_acquisition_telemetry_callback telemetry,
    edge_acquisition_command_callback command, void *callback_context) {
    if (telemetry == NULL || command == NULL)
        return NULL;
    edge_acquisition *value = calloc(1U, sizeof(*value));
    if (value == NULL)
        return NULL;
    value->shared = mmap(NULL, sizeof(*value->shared),
                         PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (value->shared == MAP_FAILED) {
        free(value);
        return NULL;
    }
    atomic_init(&value->shared->worker_progress_ms, 0U);
    if (!atomic_is_lock_free(&value->shared->worker_progress_ms)) {
        edge_log_write("error", "acquisition",
                       "shared 32-bit worker state is not lock-free",
                       "acquisition worker disabled");
        edge_log_local_fault(NULL, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 12U);
        (void)munmap(value->shared, sizeof(*value->shared));
        free(value);
        return NULL;
    }
    for (size_t index = 0U; index < 4U; ++index) {
        atomic_init(&value->shared->command_clock_generations[index], 1U);
        value->cached_status[index] =
            (iot_edge_v1_DeviceStatusReport)iot_edge_v1_DeviceStatusReport_init_zero;
    }
    value->ipc_tx = calloc(1U, sizeof(*value->ipc_tx));
    value->ipc_rx = calloc(1U, sizeof(*value->ipc_rx));
    value->status_scratch = calloc(1U, sizeof(*value->status_scratch));
    if (value->ipc_tx == NULL || value->ipc_rx == NULL ||
        value->status_scratch == NULL) {
        free(value->ipc_tx);
        free(value->ipc_rx);
        free(value->status_scratch);
        (void)munmap(value->shared, sizeof(*value->shared));
        free(value);
        return NULL;
    }
    value->telemetry = telemetry;
    value->command = command;
    value->callback_context = callback_context;
    value->worker_fd = -1;
    return value;
}

edge_acquisition_device *edge_acq_find_device(edge_acquisition *acquisition,
                                     const uint8_t platform_id[16],
                                     const uint8_t id[16]) {
    for (size_t index = 0U; index < acquisition->device_count; ++index)
        if (memcmp(acquisition->devices[index].platform_id, platform_id, 16U) == 0 &&
            edge_protocol_same_id(&acquisition->devices[index].config->device_id, id))
            return &acquisition->devices[index];
    return NULL;
}

static bool acquisition_command_local(edge_acquisition *acquisition,
                                      const uint8_t platform_id[16],
                                      const iot_edge_v1_CommandRequest *request,
                                      uint64_t start_before_monotonic_ms,
                                      uint64_t mapping_valid_until_monotonic_ms,
                                      uint32_t command_clock_generation,
                                      char *error, size_t error_size) {
    if (request != NULL && request->command_id.size == 16U &&
        request->device_id.size == 16U) {
        edge_acquisition_device *previous =
            edge_acq_find_device(acquisition, platform_id, request->device_id.bytes);
        if (previous != NULL && edge_device_runtime_command_id_seen(
                                    &previous->runtime, request->command_id.bytes))
            return true;
    }
    const uint64_t now = edge_monotonic_ms();
    if (request == NULL || !request->has_start_before_ms ||
        start_before_monotonic_ms == 0U || mapping_valid_until_monotonic_ms == 0U ||
        command_clock_generation == 0U || now == 0U ||
        now >= start_before_monotonic_ms || now >= mapping_valid_until_monotonic_ms ||
        !command_clock_generation_is_current(acquisition, platform_id,
                                            command_clock_generation)) {
        edge_set_error(error, error_size,
                  "command start deadline or database-time mapping expired or was invalidated");
        return false;
    }
    if (request && request->device_id.size == 16) {
        edge_acquisition_device *station =
            edge_acq_find_device(acquisition, platform_id, request->device_id.bytes);
        if (station && edge_acq_serial_paused(station)) {
            edge_set_error(error, error_size, "serial port is paused for manual debugging");
            return false;
        }
        if (station && station->sl651) {
            if (request->command_id.size != 16U) {
                edge_set_error(error, error_size, "invalid SL651 command id");
                return false;
            }
            if (edge_device_runtime_claim_command_id(&station->runtime,
                                                      request->command_id.bytes))
                return edge_acq_sl651_query_request(station, request, start_before_monotonic_ms,
                                           mapping_valid_until_monotonic_ms,
                                           command_clock_generation, error, error_size);
            return true;
        }
    }
    edge_acquisition_device *device = NULL;
    edge_write_command command;
    if (!edge_acq_build_write_command(acquisition, platform_id, request,
                             start_before_monotonic_ms, mapping_valid_until_monotonic_ms,
                             command_clock_generation, &device, &command,
                             error, error_size))
        return false;
    if (!edge_device_runtime_enqueue_write(&device->runtime, &command)) {
        edge_set_error(error, error_size, "device write queue is full");
        return false;
    }
    return true;
}

bool edge_acq_worker_send(edge_acquisition *acquisition, uint32_t type,
                 const uint8_t platform_id[16],
                 const void *payload, uint32_t payload_size) {
    if (acquisition == NULL || acquisition->worker_fd < 0 || platform_id == NULL ||
        payload == NULL || acquisition->ipc_tx == NULL ||
        payload_size > sizeof(acquisition->ipc_tx->payload))
        return false;
    edge_acquisition_message *message = acquisition->ipc_tx;
    acquisition_init_message(message, type, payload_size);
    memcpy(message->platform_id, platform_id, sizeof(message->platform_id));
    if (payload != &message->payload)
        memcpy(&message->payload, payload, payload_size);
    const size_t size = acquisition_message_size(payload_size);
    for (;;) {
        const ssize_t sent = send(acquisition->worker_fd, message, size, MSG_NOSIGNAL);
        if (sent == (ssize_t)size)
            return true;
        if (sent < 0 && errno == EINTR)
            continue;
        return false;
    }
}

static void worker_debug(void *context, const uint8_t platform_id[16], const iot_edge_v1_RawPacket *packet) {
    edge_acquisition *acquisition = context;
    edge_acquisition_message *message = acquisition->ipc_tx;
    acquisition_init_message(message, EDGE_ACQUISITION_EVENT_DEBUG, 0U);
    memcpy(message->platform_id, platform_id, 16);
    pb_ostream_t stream = pb_ostream_from_buffer(message->payload.telemetry, sizeof(message->payload.telemetry));
    if (!pb_encode(&stream, iot_edge_v1_RawPacket_fields, packet)) {
        syslog(LOG_WARNING, "debug packet dropped: worker encoding limit");
        edge_log_local_fault(platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_WORKER_ENCODE, 2U);
        return;
    }
    message->payload_size = (uint32_t)stream.bytes_written;
    const size_t size = acquisition_message_size(message->payload_size);
    if (send(acquisition->worker_fd, message, size, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)size) {
        syslog(LOG_WARNING, "debug packet dropped: acquisition worker backpressure");
        edge_log_local_fault(platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_WORKER_SEND, 3U);
    }
}

static bool worker_telemetry(void *context,
                             const uint8_t platform_id[16],
                             const iot_edge_v1_TelemetryRecord *record) {
    edge_acquisition *acquisition = context;
    edge_acquisition_message *message = acquisition->ipc_tx;
    pb_ostream_t stream = pb_ostream_from_buffer(message->payload.telemetry,
                                                 sizeof(message->payload.telemetry));
    iot_edge_v1_TelemetryRecord stamped = *record;
    edge_acquisition_device *device = record->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform_id, record->device_id.bytes) : NULL;
    if (device && device->raw_telemetry) {
        stamped.configuration_sha256.size = 32U;
        memcpy(stamped.configuration_sha256.bytes, device->configuration_digest, 32U);
    }
    if (!pb_encode(&stream, iot_edge_v1_TelemetryRecord_fields, &stamped)) {
        syslog(LOG_ERR, "cannot encode complete telemetry record: %s", PB_GET_ERROR(&stream));
        edge_log_local_fault(platform_id,
                             record->device_id.size == 16U ? record->device_id.bytes : NULL,
                             (unsigned)record->protocol, EDGE_LOCAL_FAULT_WORKER_ENCODE, 1U);
        return false;
    }
    // Pointers are process-local. Transfer serialized values, never the C struct.
    const bool sent = edge_acq_worker_send(acquisition, EDGE_ACQUISITION_EVENT_TELEMETRY,
                                  platform_id, message->payload.telemetry,
                                  (uint32_t)stream.bytes_written);
    if (!sent)
        edge_log_local_fault(platform_id,
                             record->device_id.size == 16U ? record->device_id.bytes : NULL,
                             (unsigned)record->protocol, EDGE_LOCAL_FAULT_WORKER_SEND, 1U);
    return sent;
}

static bool worker_command_result(void *context,
                                  const uint8_t platform_id[16],
                                  const iot_edge_v1_CommandResult *result) {
    const bool sent = edge_acq_worker_send(context, EDGE_ACQUISITION_EVENT_COMMAND_RESULT,
                                  platform_id, result, sizeof(*result));
    if (!sent) {
        edge_acquisition *acquisition = context;
        const uint8_t *device_id = result->device_id.size == 16U
            ? result->device_id.bytes : NULL;
        edge_acquisition_device *device = device_id != NULL
            ? edge_acq_find_device(acquisition, platform_id, device_id) : NULL;
        edge_log_local_fault(platform_id, device_id,
                             device != NULL ? (unsigned)device->config->protocol : 0U,
                             EDGE_LOCAL_FAULT_WORKER_SEND, 2U);
    }
    return sent;
}

static void worker_send_command_failure(edge_acquisition *acquisition,
                                        const uint8_t platform_id[16],
                                        const iot_edge_v1_CommandRequest *request,
                                        const char *error) {
    iot_edge_v1_CommandResult result = iot_edge_v1_CommandResult_init_zero;
    if (request->command_id.size == 16U)
        edge_protocol_set_bytes(&result.command_id, sizeof(result.command_id.bytes),
                                request->command_id.bytes, 16U);
    if (request->device_id.size == 16U)
        edge_protocol_set_bytes(&result.device_id, sizeof(result.device_id.bytes),
                                request->device_id.bytes, 16U);
    edge_acquisition_device *device = request->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform_id, request->device_id.bytes) : NULL;
    const bool write_started = device != NULL && request->command_id.size == 16U &&
        device->runtime.southbound_write_started && device->southbound_command_id_valid &&
        memcmp(device->southbound_command_id, request->command_id.bytes, 16U) == 0;
    edge_copy_text(result.node_io_channel, sizeof(result.node_io_channel), request->node_io_channel);
    result.state = write_started ? iot_edge_v1_CommandState_COMMAND_STATE_FAILED
                                 : iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    result.write_ack_missing = write_started && !device->runtime.write_ack_received;
    result.completed_at_ms = edge_realtime_ms();
    edge_copy_text(result.message, sizeof(result.message), error);
    edge_log_local_fault(platform_id,
                         request->device_id.size == 16U ? request->device_id.bytes : NULL,
                         device != NULL ? (unsigned)device->config->protocol : 0U,
                         EDGE_LOCAL_FAULT_COMMAND,
                         write_started ? 2U : 0U);
    (void)worker_command_result(acquisition, platform_id, &result);
}

static bool worker_receive_control(edge_acquisition *acquisition, bool *stop) {
    edge_acquisition_message *message = acquisition->ipc_rx;
    const ssize_t size = recv(acquisition->worker_fd, message, sizeof(*message),
                              MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return true;
    if (size < 0 && errno == EINTR)
        return true;
    if (size <= 0)
        return false;
    if ((size_t)size < offsetof(edge_acquisition_message, payload) ||
        message->magic != EDGE_ACQUISITION_MAGIC ||
        message->payload_size > sizeof(message->payload) ||
        acquisition_message_size(message->payload_size) != (size_t)size)
        return false;
    if (message->type == EDGE_ACQUISITION_CONTROL_IO_QUIESCE && message->payload_size == 0U) {
        acquisition->io_quiesce_requested = true;
        acquisition->io_quiesce_sent = false;
        acquisition->io_quiesce_token = message->report_token;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_GATEWAY && message->payload_size == 1U) {
        acquisition->gateway_enabled = message->payload.telemetry[0] != 0;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_IO_RESUME && message->payload_size == 0U) {
        acquisition->io_quiesce_requested = false;
        acquisition->io_quiesce_sent = false;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_ENABLE && message->payload_size == 1) {
        for (size_t i = 0; i < acquisition->device_count; ++i)
            if (!memcmp(acquisition->devices[i].platform_id, message->platform_id, 16U))
                acquisition->devices[i].external_io_enabled = message->payload.telemetry[0] != 0;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT && message->payload_size == 16U) {
        edge_acquisition_device *device = edge_acq_find_device(acquisition, message->platform_id, message->device_id);
        if (device && device->extio && device->extio->pending &&
            !memcmp(device->extio->pending_id, message->payload.telemetry, 16U)) {
            free(device->extio->pending);
            device->extio->pending = NULL;
            device->extio->pending_size = 0;
        }
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT && message->payload_size == 16U) {
        edge_acquisition_device *device = edge_acq_find_device(acquisition, message->platform_id, message->device_id);
        if (device && device->extio && device->extio->result &&
            !memcmp(device->extio->result->command_id.bytes, message->payload.telemetry, 16U)) {
            free(device->extio->result);
            device->extio->result = NULL;
        }
        const size_t platform = edge_acq_node_io_platform_index(acquisition, message->platform_id);
        if (platform < 4U && acquisition->node_io[platform].pending && !memcmp(acquisition->node_io[platform].result.command_id.bytes, message->payload.telemetry, 16U)) acquisition->node_io[platform].pending = false;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY && message->payload_size == 1) {
        edge_acq_apply_telemetry_format(acquisition, message->platform_id,
                                        message->payload.telemetry[0] != 0);
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_SL651_COMMIT ||
        message->type == EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT) {
        edge_acquisition_device *device =
            edge_acq_find_device(acquisition, message->platform_id, message->device_id);
        if (!device || !device->sl651)
            return true;
        edge_acquisition_sl651_state *sl = device->sl651;
        uint8_t time[6];
        edge_acq_sl651_time(device, time);
        if (message->type == EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT) {
            if (message->payload_size != 16 || !sl->result_pending ||
                memcmp(message->payload.telemetry, sl->result.command_id.bytes, 16))
                return true;
            sl->result_pending = false;
            sl->query_active = false;
            sl->command_pending = false;
            edge_sl651_command_committed(sl->session, message->payload.telemetry,
                                         edge_monotonic_ms(), time);
            return true;
        }
        if (message->report_token != sl->token ||
            message->report_part >= sl->parts)
            return true;
        sl->committed[message->report_part] = true;
        for (size_t i = 0; i < acquisition->device_count; ++i) {
            edge_acquisition_device *other = &acquisition->devices[i];
            if (!other->sl651 || other->link != device->link ||
                memcmp(other->sl651->station, sl->station, 5))
                continue;
            if (!other->sl651->report_encoded)
                return true;
            for (uint32_t part = 0; part < other->sl651->parts; ++part)
                if (!other->sl651->committed[part])
                    return true;
        }
        for (size_t i = 0; i < acquisition->device_count; ++i) {
            edge_acquisition_device *other = &acquisition->devices[i];
            if (!other->sl651 || other->link != device->link ||
                memcmp(other->sl651->station, sl->station, 5))
                continue;
            edge_acq_sl651_time(other, time);
            edge_sl651_commit(other->sl651->session, other->sl651->token, edge_monotonic_ms(), time);
        }
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_STOP) {
        *stop = true;
        return true;
    }
    if (message->type == EDGE_ACQUISITION_CONTROL_SERIAL &&
        message->payload_size == sizeof(message->payload.serial_request)) {
        edge_acq_serial_control(acquisition, message->platform_id, &message->payload.serial_request);
        return true;
    }
    if (message->type != EDGE_ACQUISITION_CONTROL_COMMAND ||
        message->payload_size != sizeof(message->payload.command_request))
        return false;
    char error[256] = {0};
    if (message->payload.command_request.external_io) {
        if (!edge_acq_external_io_command(acquisition, message))
            worker_send_command_failure(acquisition, message->platform_id, &message->payload.command_request, "external IO command rejected");
        return true;
    }
    if (!acquisition_command_local(acquisition, message->platform_id,
                                   &message->payload.command_request,
                                   message->command_start_before_monotonic_ms,
                                   message->mapping_valid_until_monotonic_ms,
                                   message->command_clock_generation,
                                   error, sizeof(error)))
        worker_send_command_failure(acquisition, message->platform_id,
                                    &message->payload.command_request,
                                    error[0] != '\0' ? error : "device command rejected");
    return true;
}

bool edge_acquisition_set_raw_telemetry(edge_acquisition *acquisition,
                                        const uint8_t platform_id[16], bool enabled) {
    if (!acquisition || !platform_id) return false;
    if (acquisition->worker_pid > 0) {
        edge_acquisition_message *message = acquisition->ipc_tx;
        acquisition_init_message(message, EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY, 1U);
        memcpy(message->platform_id, platform_id, 16);
        message->payload.telemetry[0] = enabled ? 1 : 0;
        const size_t size = acquisition_message_size(1U);
        if (send(acquisition->worker_fd, message, size, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)size)
            return false;
    }
    edge_acq_apply_telemetry_format(acquisition, platform_id, enabled);
    return true;
}

typedef struct { edge_acquisition *acquisition; const uint8_t *platform_id; } dtu_report_context;

static bool worker_dtu_status(void *context, const iot_edge_v1_DtuStatus *status) {
    const dtu_report_context *report = context;
    edge_acquisition_message *message = report->acquisition->ipc_tx;
    acquisition_init_message(message, EDGE_ACQUISITION_EVENT_DTU, sizeof(*status));
    memcpy(message->platform_id, report->platform_id, 16);
    message->payload.dtu_status = *status;
    const size_t size = acquisition_message_size(sizeof(*status));
    const bool sent = send(report->acquisition->worker_fd, message, size,
                           MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)size;
    if (!sent)
        edge_log_local_fault(report->platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_DTU, 2U);
    return sent;
}

static void dtu_supervise(edge_acquisition *acquisition, uint64_t now) {
    for (size_t i = 0; i < acquisition->dtu_count; ++i) {
        edge_dtu_channel *channel = &acquisition->dtu[i];
        if (channel->pid > 0) {
            pid_t result = waitpid(channel->pid, NULL, WNOHANG);
            if (result == channel->pid || (result < 0 && errno == ECHILD)) {
                edge_log_local_fault(channel->platform_id, NULL, 0U,
                                     EDGE_LOCAL_FAULT_DTU, 3U);
                channel->pid = 0;
                channel->retry_at = now + 1000;
            }
        }
        if (channel->pid || now < channel->retry_at) continue;
        pid_t parent = getpid();
        channel->pid = fork();
        if (channel->pid == 0) {
            (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (getppid() != parent) _exit(1);
            (void)munmap(acquisition->shared, sizeof(*acquisition->shared));
            acquisition->shared = NULL;
            acquisition->worker_child = false;
            edge_process_close_inherited_fds(acquisition->worker_fd);
            dtu_report_context report = {acquisition, channel->platform_id};
            edge_dtu_run(&channel->config, worker_dtu_status, &report);
            _exit(1);
        }
        if (channel->pid < 0) {
            edge_log_local_fault(channel->platform_id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_DTU, 4U);
            channel->pid = 0;
            channel->retry_at = now + 1000;
        }
    }
}

static size_t count_pending_writes(const edge_acquisition *acquisition) {
    size_t total = 0U;
    for (size_t i = 0U; i < acquisition->device_count; ++i) {
        const edge_acquisition_device *device = &acquisition->devices[i];
        if (!device->sl651)
            total += device->runtime.write_count;
    }
    return total;
}

void edge_acq_worker_progress(edge_acquisition *acquisition) {
    if (acquisition == NULL || !acquisition->worker_child)
        return;
    const uint64_t now = edge_monotonic_ms();
    if (now == 0U || now - acquisition->worker_progress_sent_ms < EDGE_ACQUISITION_PROGRESS_MS)
        return;
    atomic_store_explicit(&acquisition->shared->worker_progress_ms, (uint32_t)now,
                          memory_order_relaxed);
    acquisition->worker_progress_sent_ms = now;
}

static void acquisition_worker(edge_acquisition *acquisition, int worker_fd) {
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1)
        _exit(1);
    edge_process_close_inherited_fds(worker_fd);
    acquisition->worker_child = true;
    acquisition->worker_pid = 0;
    acquisition->worker_fd = worker_fd;
    acquisition->debug = worker_debug;
    acquisition->telemetry = worker_telemetry;
    acquisition->command = worker_command_result;
    acquisition->callback_context = acquisition;
    int link_fd = edge_acq_open_link_monitor();
    if (link_fd < 0) {
        edge_log_write("warn", "network", "cannot subscribe to link events",
                       "device reconnect will rely on transport errors");
        edge_log_local_fault(NULL, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 16U);
    }

    bool stop = false;
    bool status_sent[4] = {false};
    uint64_t last_status_ms[4] = {0U};
    uint64_t next_tick = edge_monotonic_ms();
    while (!stop) {
        const uint64_t current = edge_monotonic_ms();
        int timeout = current >= next_tick ? 0 : (int)(next_tick - current);
        if (timeout > 20)
            timeout = 20;
        struct pollfd descriptors[2] = {
            {.fd = worker_fd, .events = POLLIN},
            {.fd = link_fd, .events = POLLIN},
        };
        const nfds_t descriptor_count = link_fd >= 0 ? 2U : 1U;
        const int ready = poll(descriptors, descriptor_count, timeout);
        if (ready < 0 && errno != EINTR)
            break;
        if (ready > 0 && link_fd >= 0 &&
            (descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            close_fd(&link_fd);
            edge_log_write("warn", "network", "link event monitor stopped",
                           "device reconnect will rely on transport errors");
            edge_log_local_fault(NULL, NULL, 0U,
                                 EDGE_LOCAL_FAULT_NETWORK, 17U);
        } else if (ready > 0 && link_fd >= 0 &&
                   (descriptors[1].revents & POLLIN) != 0) {
            edge_acq_drain_link_events(acquisition, link_fd);
        }
        if (ready > 0 &&
            (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            break;
        if (ready > 0 && (descriptors[0].revents & POLLIN) != 0 &&
            !worker_receive_control(acquisition, &stop))
            goto done;
        if (stop)
            break;
        const uint64_t schedule_ms = edge_monotonic_ms();
        edge_acq_worker_progress(acquisition);
        dtu_supervise(acquisition, schedule_ms);
        edge_acq_serial_tick(acquisition, schedule_ms);
        edge_acq_external_io_tick(acquisition, schedule_ms);
        if (schedule_ms < next_tick)
            continue;
        size_t write_budget = 4U;
        size_t written_indices[4] = {0U};
        size_t written_count = 0U;
        size_t deferred_writes = 0U; /* Bit mask of slots in written_indices. */
        size_t pending_writes = count_pending_writes(acquisition);
        for (size_t index = 0U; index < acquisition->device_count && !stop; ++index) {
            edge_acq_worker_progress(acquisition);
            /* Commands are accepted only between synchronous protocol exchanges: an
             * already-sent request is allowed to finish or time out before any write. */
            bool control_received = false;
            for (size_t received = 0U; received < 16U && !stop; ++received) {
                struct pollfd pending = {.fd = worker_fd, .events = POLLIN};
                if (poll(&pending, 1U, 0) <= 0)
                    break;
                if (!worker_receive_control(acquisition, &stop))
                    goto done;
                control_received = true;
            }
            if (stop)
                break;
            if (control_received)
                pending_writes = count_pending_writes(acquisition);

            size_t write_index = acquisition->device_count;
            if (pending_writes != 0U) {
                /* A manual serial session suppresses device I/O, not command expiry. */
                for (size_t candidate = 0U; candidate < acquisition->device_count; ++candidate) {
                    edge_acquisition_device *device = &acquisition->devices[candidate];
                    if (!device->sl651 && device->runtime.write_count != 0U &&
                        edge_acq_serial_paused(device)) {
                        const edge_write_command *command =
                            &device->runtime.writes[device->runtime.write_head];
                        if (!command_clock_generation_is_current(
                                acquisition, device->platform_id,
                                command->command_clock_generation))
                            edge_device_runtime_reject_write(&device->runtime);
                        else
                            edge_device_runtime_expire_write(&device->runtime,
                                                             edge_monotonic_ms());
                    }
                }
                /* apply_multi keeps devices in platform priority order. Select queued
                 * writes in that order, independent of the next background-read index. */
                if (write_budget != 0U) {
                    for (size_t candidate = 0U; candidate < acquisition->device_count; ++candidate) {
                        bool deferred = false;
                        for (size_t written = 0U; written < written_count; ++written)
                            deferred |= written_indices[written] == candidate &&
                                (deferred_writes & (1U << written)) != 0U;
                        if (deferred)
                            continue;
                        edge_acquisition_device *device = &acquisition->devices[candidate];
                        if (!device->sl651 && device->runtime.write_count != 0U &&
                            !edge_acq_serial_paused(device)) {
                            write_index = candidate;
                            break;
                        }
                    }
                }
                if (write_index < acquisition->device_count) {
                    edge_acquisition_device *write_device = &acquisition->devices[write_index];
                    if (edge_acq_publish_derived_expiry(write_device)) {
                        if (edge_device_runtime_tick(&write_device->runtime, schedule_ms,
                                                     edge_realtime_ms()) == EDGE_IO_DEFERRED)
                            deferred_writes |= 1U << written_count;
                        --write_budget;
                        written_indices[written_count++] = write_index;
                    }
                }
                pending_writes = count_pending_writes(acquisition);
            }

            bool wrote_current_device = false;
            for (size_t written = 0U; written < written_count; ++written)
                wrote_current_device = wrote_current_device || written_indices[written] == index;
            edge_acquisition_device *device = &acquisition->devices[index];
            if (!edge_acq_publish_derived_expiry(device)) continue;
            if (device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO) continue;
            if (edge_acq_serial_paused(device)) {
                /* Manual control owns the port; leave other physical links running. */
            } else if (device->sl651) {
                edge_acq_sl651_poll(device, schedule_ms);
            } else if (!acquisition->io_quiesce_requested &&
                       device->runtime.write_count == 0U && !wrote_current_device) {
                edge_device_runtime_tick(&device->runtime, schedule_ms, edge_realtime_ms());
            }
        }
        const uint64_t status_now = edge_monotonic_ms();
        edge_acq_worker_progress(acquisition);
        for (size_t index = 0U; index < acquisition->platform_count; ++index) {
            iot_edge_v1_DeviceStatusReport *status = acquisition->status_scratch;
            edge_acq_acquisition_status_local(acquisition, acquisition->platform_ids[index],
                                     status);
            if (!status_sent[index] ||
                memcmp(status, &acquisition->cached_status[index], sizeof(*status)) != 0 ||
                status_now - last_status_ms[index] >= 1000U) {
                if (!edge_acq_worker_send(acquisition, EDGE_ACQUISITION_EVENT_STATUS,
                                 acquisition->platform_ids[index], status,
                                 sizeof(*status)))
                    goto done;
                acquisition->cached_status[index] = *status;
                status_sent[index] = true;
                last_status_ms[index] = status_now;
            }
        }
        next_tick = edge_monotonic_ms() + EDGE_ACQUISITION_TICK_MS;
    }
done:
    for (size_t i = 0; i < acquisition->dtu_count; ++i)
        if (acquisition->dtu[i].pid > 0) {
            kill(acquisition->dtu[i].pid, SIGKILL);
            while (waitpid(acquisition->dtu[i].pid, NULL, 0) < 0 && errno == EINTR) {}
        }
    close_fd(&link_fd);
    close(worker_fd);
    _exit(0);
}

static bool start_worker(edge_acquisition *acquisition,
                         char *error, size_t error_size) {
    if (!acquisition->worker_required)
        return true;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) {
        edge_set_error(error, error_size, "cannot create acquisition worker channel");
        return false;
    }
    for (size_t index = 0U; index < acquisition->platform_count; ++index)
        edge_acq_acquisition_status_local(acquisition, acquisition->platform_ids[index],
                                 &acquisition->cached_status[index]);
    /* The prior worker is reaped before this mapping is reused. Seed the
     * new generation before fork so the parent cannot overwrite its progress. */
    acquisition->worker_last_progress_ms = edge_monotonic_ms();
    acquisition->worker_progress_sent_ms = 0U;
    acquisition->io_quiesce_requested = false;
    atomic_store_explicit(&acquisition->shared->worker_progress_ms,
                          (uint32_t)acquisition->worker_last_progress_ms, memory_order_relaxed);
    const pid_t child = fork();
    if (child < 0) {
        close(sockets[0]);
        close(sockets[1]);
        edge_set_error(error, error_size, "cannot start acquisition worker");
        return false;
    }
    if (child == 0) {
        close(sockets[0]);
        acquisition_worker(acquisition, sockets[1]);
    }
    close(sockets[1]);
    const int flags = fcntl(sockets[0], F_GETFL, 0);
    if (flags < 0 || fcntl(sockets[0], F_SETFL, flags | O_NONBLOCK) != 0) {
        close(sockets[0]);
        (void)kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {
        }
        edge_set_error(error, error_size, "cannot configure acquisition worker channel");
        return false;
    }
    acquisition->worker_pid = child;
    acquisition->worker_fd = sockets[0];
    acquisition->worker_restart_at_ms = 0U;
    return true;
}

bool edge_acquisition_start(edge_acquisition *acquisition,
                            char *error, size_t error_size) {
    if (acquisition == NULL || acquisition->worker_pid > 0 || acquisition->worker_child) {
        edge_set_error(error, error_size, "invalid acquisition worker state");
        return false;
    }
    return start_worker(acquisition, error, error_size);
}

int edge_acquisition_event_fd(const edge_acquisition *acquisition) {
    return acquisition != NULL && !acquisition->worker_child
               ? acquisition->worker_fd
               : -1;
}

static void worker_reaped(edge_acquisition *acquisition, uint64_t now_ms) {
    edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 5U);
    if (acquisition->worker_fd >= 0)
        close(acquisition->worker_fd);
    acquisition->worker_fd = -1;
    acquisition->worker_pid = 0;
    acquisition->worker_restart_at_ms = now_ms + EDGE_ACQUISITION_RESTART_MS;
    if (acquisition->sample_callback)
        for (size_t i = 0; i < acquisition->platform_count; ++i)
            acquisition->sample_callback(acquisition->callback_context, acquisition->platform_ids[i], NULL);
    for (size_t platform = 0U; platform < acquisition->platform_count; ++platform)
        for (pb_size_t index = 0U;
             index < acquisition->cached_status[platform].devices_count; ++index) {
            edge_copy_text(acquisition->cached_status[platform].devices[index].state,
                      sizeof(acquisition->cached_status[platform].devices[index].state),
                      "worker-restarting");
            edge_copy_text(acquisition->cached_status[platform].devices[index].reason,
                      sizeof(acquisition->cached_status[platform].devices[index].reason),
                      "acquisition worker exited");
        }
}

void edge_acq_drain_worker(edge_acquisition *acquisition, uint64_t now_ms) {
    if (acquisition->worker_pid <= 0 || acquisition->worker_fd < 0)
        return;
    edge_acquisition_message *message = acquisition->ipc_rx;
    edge_acquisition_message *reply = acquisition->ipc_tx;
    for (size_t received = 0U; received < EDGE_ACQUISITION_DRAIN_EVENTS; ++received) {
        const ssize_t size = recv(acquisition->worker_fd, message, sizeof(*message), 0);
        if (size < 0 && errno == EINTR)
            continue;
        if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (size <= 0) {
            int status = 0;
            pid_t waited;
            do {
                waited = waitpid(acquisition->worker_pid, &status, WNOHANG);
            } while (waited < 0 && errno == EINTR);
            if (waited == acquisition->worker_pid || (waited < 0 && errno == ECHILD))
                worker_reaped(acquisition, now_ms);
            break;
        }
        if ((size_t)size < offsetof(edge_acquisition_message, payload) ||
            message->magic != EDGE_ACQUISITION_MAGIC ||
            message->payload_size > sizeof(message->payload) ||
            acquisition_message_size(message->payload_size) != (size_t)size)
            continue;
        if (message->type == EDGE_ACQUISITION_EVENT_SAMPLE && message->payload_size == sizeof(message->payload.sample)) {
            if (acquisition->sample_callback)
                acquisition->sample_callback(acquisition->callback_context, message->platform_id, &message->payload.sample);
        } else if (message->type == EDGE_ACQUISITION_EVENT_IO_QUIESCED && message->payload_size == 1U && message->report_token == acquisition->io_quiesce_token) {
            acquisition->io_quiesced_ack = true;
        } else if (message->type == EDGE_ACQUISITION_EVENT_IO_CAPABILITY &&
            message->payload_size == sizeof(message->payload.io_capability)) {
            acquisition->io_capability = message->payload.io_capability;
            acquisition->io_capability_seen = true;
            if (acquisition->io_callback)
                acquisition->io_callback(acquisition->callback_context, &acquisition->io_capability);
        } else if (message->type == EDGE_ACQUISITION_EVENT_DTU &&
            message->payload_size == sizeof(message->payload.dtu_status)) {
            if (acquisition->dtu_callback)
                acquisition->dtu_callback(acquisition->callback_context, message->platform_id, &message->payload.dtu_status);
        } else if (message->type == EDGE_ACQUISITION_EVENT_SERIAL &&
            message->payload_size == sizeof(message->payload.serial_event)) {
            if (acquisition->serial_callback)
                acquisition->serial_callback(acquisition->callback_context, message->platform_id,
                    &message->payload.serial_event);
        } else if (message->type == EDGE_ACQUISITION_EVENT_DEBUG) {
            iot_edge_v1_RawPacket packet = iot_edge_v1_RawPacket_init_zero;
            pb_istream_t stream = pb_istream_from_buffer(message->payload.telemetry, message->payload_size);
            if (pb_decode(&stream, iot_edge_v1_RawPacket_fields, &packet) && acquisition->debug)
                acquisition->debug(acquisition->callback_context, message->platform_id, &packet);
            pb_release(iot_edge_v1_RawPacket_fields, &packet);
        } else if (message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO ||
            message->type == EDGE_ACQUISITION_EVENT_TELEMETRY ||
            message->type == EDGE_ACQUISITION_EVENT_SL651) {
            iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
            pb_istream_t stream = pb_istream_from_buffer(message->payload.telemetry,
                                                        message->payload_size);
            if (pb_decode(&stream, iot_edge_v1_TelemetryRecord_fields, &record)) {
                const bool stored = acquisition->telemetry(acquisition->callback_context,
                                                           message->platform_id, &record);
                if (stored && message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO &&
                    record.record_id.size == 16U && record.device_id.size == 16U) {
                    acquisition_init_message(reply, EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT, 16U);
                    memcpy(reply->platform_id, message->platform_id, 16U);
                    memcpy(reply->device_id, record.device_id.bytes, 16U);
                    memcpy(reply->payload.telemetry, record.record_id.bytes, 16U);
                    (void)send(acquisition->worker_fd, reply, acquisition_message_size(16U), MSG_DONTWAIT | MSG_NOSIGNAL);
                }
                if (stored && message->type == EDGE_ACQUISITION_EVENT_SL651) {
                    acquisition_init_message(reply, EDGE_ACQUISITION_CONTROL_SL651_COMMIT, 0U);
                    memcpy(reply->platform_id, message->platform_id, 16U);
                    memcpy(reply->device_id, message->device_id, 16U);
                    reply->report_token = message->report_token;
                    reply->report_part = message->report_part;
                    (void)send(acquisition->worker_fd, reply, acquisition_message_size(0U),
                               MSG_DONTWAIT | MSG_NOSIGNAL);
                }
            } else {
                syslog(LOG_ERR, "cannot decode telemetry from acquisition worker");
                edge_log_local_fault(message->platform_id, NULL, 0U,
                                     EDGE_LOCAL_FAULT_PARENT_DECODE, 1U);
            }
            pb_release(iot_edge_v1_TelemetryRecord_fields, &record);
        } else if ((message->type == EDGE_ACQUISITION_EVENT_COMMAND_RESULT || message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND) &&
                   message->payload_size == sizeof(message->payload.command_result)) {
            const iot_edge_v1_CommandResult *result = &message->payload.command_result;
            const bool stored =
                acquisition->command(acquisition->callback_context, message->platform_id, result);
            edge_acquisition_device *device =
                result->device_id.size == 16
                    ? edge_acq_find_device(acquisition, message->platform_id, result->device_id.bytes)
                    : NULL;
            if (stored && message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND && (device || result->node_io_channel[0]) && result->command_id.size == 16U) {
                acquisition_init_message(reply, EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT, 16U);
                memcpy(reply->platform_id, message->platform_id, 16U);
                memcpy(reply->device_id, result->device_id.bytes, 16U);
                memcpy(reply->payload.telemetry, result->command_id.bytes, 16U);
                (void)send(acquisition->worker_fd, reply, acquisition_message_size(16U), MSG_DONTWAIT | MSG_NOSIGNAL);
            }
            if (stored && message->type == EDGE_ACQUISITION_EVENT_COMMAND_RESULT && device && device->sl651 && result->command_id.size == 16) {
                acquisition_init_message(reply, EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT, 16U);
                memcpy(reply->platform_id, message->platform_id, 16U);
                memcpy(reply->device_id, result->device_id.bytes, 16U);
                memcpy(reply->payload.telemetry, result->command_id.bytes, 16U);
                (void)send(acquisition->worker_fd, reply, acquisition_message_size(16U),
                           MSG_DONTWAIT | MSG_NOSIGNAL);
            }
        } else if (message->type == EDGE_ACQUISITION_EVENT_STATUS &&
                   message->payload_size == sizeof(message->payload.status)) {
            for (size_t index = 0U; index < acquisition->platform_count; ++index)
                if (memcmp(acquisition->platform_ids[index], message->platform_id,
                           16U) == 0) {
                    acquisition->cached_status[index] = message->payload.status;
                    break;
                }
        }
    }
    if (acquisition->worker_pid > 0) {
        const uint32_t published =
            atomic_load_explicit(&acquisition->shared->worker_progress_ms, memory_order_relaxed);
        if (published != (uint32_t)acquisition->worker_last_progress_ms) {
            /* Expand the lock-free millisecond slot using the real clock
             * after loading it, not the pre-drain scheduler timestamp. The
             * 49-day wrap is far longer than the watchdog window; unchanged
             * slots never renew a stalled worker, including at rollover. */
            const uint64_t observed = edge_monotonic_ms();
            const uint32_t age = (uint32_t)observed - published;
            if (age <= observed && observed - age > acquisition->worker_last_progress_ms)
                acquisition->worker_last_progress_ms = observed - age;
        }
    }
}

void edge_acquisition_tick(edge_acquisition *acquisition, uint64_t now_ms) {
    if (acquisition == NULL || acquisition->worker_child)
        return;
    edge_acq_drain_worker(acquisition, now_ms);
    if (acquisition->worker_pid > 0 && acquisition->worker_fd >= 0 &&
        now_ms >= acquisition->worker_last_progress_ms &&
        now_ms - acquisition->worker_last_progress_ms >= EDGE_ACQUISITION_WATCHDOG_MS) {
        edge_log_write("error", "acquisition", "acquisition worker stalled",
                       "watchdog=120s action=restart");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 6U);
        (void)kill(acquisition->worker_pid, SIGKILL);
        close(acquisition->worker_fd);
        acquisition->worker_fd = -1;
    }
    if (acquisition->worker_pid > 0 && acquisition->worker_fd < 0) {
        int status = 0;
        const pid_t waited = waitpid(acquisition->worker_pid, &status, WNOHANG);
        if (waited == acquisition->worker_pid || (waited < 0 && errno == ECHILD))
            worker_reaped(acquisition, now_ms);
    }
    if (acquisition->worker_required && acquisition->worker_pid == 0 &&
        now_ms >= acquisition->worker_restart_at_ms) {
        char error[128];
        if (!start_worker(acquisition, error, sizeof(error)))
            acquisition->worker_restart_at_ms = now_ms + EDGE_ACQUISITION_RESTART_MS;
    }
}

bool edge_acquisition_command_for_platform_until(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    const iot_edge_v1_CommandRequest *request,
    uint64_t start_before_monotonic_ms, uint64_t mapping_valid_until_monotonic_ms,
    char *error, size_t error_size) {
    const uint64_t now = edge_monotonic_ms();
    if (request == NULL || !request->has_start_before_ms ||
        start_before_monotonic_ms == 0U || mapping_valid_until_monotonic_ms == 0U ||
        now == 0U || now >= start_before_monotonic_ms ||
        now >= mapping_valid_until_monotonic_ms) {
        edge_set_error(error, error_size,
                  "command start deadline or database-time mapping is missing, invalid, or expired");
        return false;
    }
    if (acquisition == NULL || acquisition->worker_pid <= 0 ||
        acquisition->worker_fd < 0 || acquisition->io_quiesce_requested || platform_id == NULL) {
        edge_set_error(error, error_size, "acquisition worker is unavailable");
        return false;
    }
    const uint32_t command_clock_generation =
        command_clock_current_generation(acquisition, platform_id);
    if (command_clock_generation == 0U) {
        edge_set_error(error, error_size, "platform database-time mapping is unavailable");
        return false;
    }
    edge_acquisition_device *device = request->device_id.size == 16
        ? edge_acq_find_device(acquisition, platform_id, request->device_id.bytes) : NULL;
    if (request->external_io) {
        if (request->node_io_channel[0] ? !edge_acq_node_io_request_valid(acquisition, request) : !edge_acq_external_io_command_point(device, request)) {
            edge_set_error(error, error_size, "external IO point is unavailable or not writable");
            return false;
        }
    } else if (!device || !device->sl651) {
        edge_write_command command;
        if (!edge_acq_build_write_command(acquisition, platform_id, request,
                                 start_before_monotonic_ms,
                                 mapping_valid_until_monotonic_ms,
                                 command_clock_generation, &device, &command,
                                 error, error_size))
            return false;
    } else if (request->command_id.size != 16 || !request->values_count ||
               request->values_count > 8) {
        edge_set_error(error, error_size, "SL651 command requires configured values");
        return false;
    }
    edge_acquisition_message *message = acquisition->ipc_tx;
    acquisition_init_message(message, EDGE_ACQUISITION_CONTROL_COMMAND,
                             sizeof(message->payload.command_request));
    message->command_start_before_monotonic_ms = start_before_monotonic_ms;
    message->mapping_valid_until_monotonic_ms = mapping_valid_until_monotonic_ms;
    message->command_clock_generation = command_clock_generation;
    memcpy(message->platform_id, platform_id, 16U);
    message->payload.command_request = *request;
    const size_t size = acquisition_message_size(message->payload_size);
    const ssize_t sent = send(acquisition->worker_fd, message, size,
                              MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent == (ssize_t)size)
        return true;
    edge_set_error(error, error_size,
              sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)
                  ? "acquisition worker command queue is full"
                  : "cannot send command to acquisition worker");
    return false;
}

bool edge_acquisition_command_for_platform(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    const iot_edge_v1_CommandRequest *request,
    char *error, size_t error_size) {
    return edge_acquisition_command_for_platform_until(
        acquisition, platform_id, request, 0U, 0U, error, error_size);
}

bool edge_acquisition_command(edge_acquisition *acquisition,
                              const iot_edge_v1_CommandRequest *request,
                              char *error, size_t error_size) {
    const uint8_t platform_id[16] = {0};
    return edge_acquisition_command_for_platform(acquisition, platform_id, request,
                                                 error, error_size);
}

void edge_acquisition_invalidate_command_clock(
    edge_acquisition *acquisition, const uint8_t platform_id[16]) {
    const size_t index = command_clock_platform_index(acquisition, platform_id);
    if (index == SIZE_MAX || acquisition->shared == NULL)
        return;
    /* Zero is reserved: wrapping UINT32_MAX disables this mapping permanently. */
    _Atomic uint32_t *generation = &acquisition->shared->command_clock_generations[index];
    if (atomic_load_explicit(generation, memory_order_seq_cst) != 0U)
        (void)atomic_fetch_add_explicit(generation, 1U, memory_order_seq_cst);
}

void edge_acquisition_stop(edge_acquisition *acquisition) {
    if (acquisition == NULL || acquisition->worker_child)
        return;
    if (acquisition->worker_pid <= 0)
        return;
    if (acquisition->worker_fd >= 0) {
        edge_acquisition_message *message = acquisition->ipc_tx;
        acquisition_init_message(message, EDGE_ACQUISITION_CONTROL_STOP, 0U);
        (void)send(acquisition->worker_fd, message,
                   acquisition_message_size(0U), MSG_DONTWAIT | MSG_NOSIGNAL);
    }
    for (unsigned attempt = 0U; attempt < 20U; ++attempt) {
        pid_t waited;
        do {
            waited = waitpid(acquisition->worker_pid, NULL, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        if (waited == acquisition->worker_pid || (waited < 0 && errno == ECHILD))
            goto stopped;
        usleep(5000U);
    }
    (void)kill(acquisition->worker_pid, SIGTERM);
    for (unsigned attempt = 0U; attempt < 20U; ++attempt) {
        const pid_t waited = waitpid(acquisition->worker_pid, NULL, WNOHANG);
        if (waited == acquisition->worker_pid || (waited < 0 && errno == ECHILD))
            goto stopped;
        usleep(5000U);
    }
    (void)kill(acquisition->worker_pid, SIGKILL);
    while (waitpid(acquisition->worker_pid, NULL, 0) < 0 && errno == EINTR) {
    }
stopped:
    if (acquisition->worker_fd >= 0)
        close(acquisition->worker_fd);
    acquisition->worker_fd = -1;
    acquisition->worker_pid = 0;
}

void edge_acquisition_destroy(edge_acquisition *acquisition) {
    if (acquisition == NULL)
        return;
    edge_acquisition_stop(acquisition);
    edge_acq_release_resources(acquisition);
    free(acquisition->ipc_tx);
    free(acquisition->ipc_rx);
    free(acquisition->status_scratch);
    (void)munmap(acquisition->shared, sizeof(*acquisition->shared));
    free(acquisition);
}
