#define _GNU_SOURCE

#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"

#include <errno.h>
#include <poll.h>
#include <string.h>

#define EDGE_WRITES_PER_TICK 4U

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
    (void)acquisition->command(acquisition->callback_context, platform_id, &result);
}

static bool acquisition_command_local(edge_acquisition *acquisition, const edge_acq_command *input,
                                      char *error, size_t error_size) {
    const iot_edge_v1_CommandRequest *request = input->request;
    edge_acquisition_device *device = request->device_id.size == 16U
        ? edge_acq_find_device(acquisition, input->platform_id, request->device_id.bytes) : NULL;
    if (request->external_io) {
        if (edge_acq_external_io_command(acquisition, device, input))
            return true;
        edge_set_error(error, error_size, "external IO command rejected");
        return false;
    }
    if (device && request->command_id.size == 16U &&
        edge_device_runtime_command_id_seen(&device->runtime, request->command_id.bytes))
        return true;
    const uint64_t now = edge_monotonic_ms();
    if (!request->has_start_before_ms || now == 0U || now >= input->start_before_monotonic_ms ||
        now >= input->mapping_valid_until_monotonic_ms ||
        !command_clock_generation_is_current(acquisition, input->platform_id,
                                             input->command_clock_generation)) {
        edge_set_error(error, error_size,
                       "command start deadline or database-time mapping expired or was invalidated");
        return false;
    }
    if (device && edge_acq_serial_paused(device)) {
        edge_set_error(error, error_size, "serial port is paused for manual debugging");
        return false;
    }
    if (device && device->sl651) {
        if (request->command_id.size != 16U) {
            edge_set_error(error, error_size, "invalid SL651 command id");
            return false;
        }
        if (!edge_device_runtime_claim_command_id(&device->runtime, request->command_id.bytes))
            return true;
        return edge_acq_sl651_query_request(device, request, input->start_before_monotonic_ms,
                                            input->mapping_valid_until_monotonic_ms,
                                            input->command_clock_generation, error, error_size);
    }
    edge_write_command command;
    if (!edge_acq_build_write_command(device, input, &command, error, error_size))
        return false;
    if (!edge_device_runtime_enqueue_write(&device->runtime, &command)) {
        edge_set_error(error, error_size, "device write queue is full");
        return false;
    }
    return true;
}

void edge_acq_execute_command(edge_acquisition *acquisition, const edge_acq_command *input) {
    char error[256] = {0};
    if (!acquisition_command_local(acquisition, input, error, sizeof(error)))
        worker_send_command_failure(acquisition, input->platform_id, input->request,
                                    error[0] ? error : "device command rejected");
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
        acquisition->worker_fd < 0 || acquisition->swap_state != EDGE_ACQ_RUNNING || platform_id == NULL) {
        edge_set_error(error, error_size, "acquisition worker is unavailable");
        return false;
    }
    const uint32_t command_clock_generation =
        command_clock_current_generation(acquisition, platform_id);
    if (command_clock_generation == 0U) {
        edge_set_error(error, error_size, "platform database-time mapping is unavailable");
        return false;
    }
    const edge_acq_command input = {
        .platform_id = platform_id,
        .request = request,
        .start_before_monotonic_ms = start_before_monotonic_ms,
        .mapping_valid_until_monotonic_ms = mapping_valid_until_monotonic_ms,
        .command_clock_generation = command_clock_generation,
    };
    edge_acquisition_device *device = request->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform_id, request->device_id.bytes) : NULL;
    if (request->external_io) {
        if (!edge_acq_external_io_valid(acquisition, device, request)) {
            edge_set_error(error, error_size, "external IO point is unavailable or not writable");
            return false;
        }
    } else if (!device || !device->sl651) {
        edge_write_command command;
        if (!edge_acq_build_write_command(device, &input, &command, error, error_size))
            return false;
    } else if (request->command_id.size != 16U || !request->values_count ||
               request->values_count > sizeof(request->values) / sizeof(request->values[0])) {
        edge_set_error(error, error_size, "SL651 command requires configured values");
        return false;
    }
    return edge_acq_ipc_command(acquisition, &input, error, error_size);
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

static size_t count_pending_writes(const edge_acquisition *acquisition) {
    size_t total = 0U;
    for (size_t i = 0U; i < acquisition->device_count; ++i) {
        const edge_acquisition_device *device = &acquisition->devices[i];
        if (!device->sl651)
            total += device->runtime.write_count;
    }
    return total;
}

static void finish_drain(edge_acquisition *acquisition) {
    /* An earlier command may still need a later tick for its readback. */
    if (acquisition->swap_state != EDGE_ACQ_DRAINING || !acquisition->platform_count)
        return;
    for (size_t i = 0; i < acquisition->platform_count; ++i)
        if (acquisition->node_io[i].pending)
            return;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        const edge_acquisition_device *device = &acquisition->devices[i];
        if (device->runtime.write_count ||
            (device->sl651 && edge_acq_sl651_pending(device->sl651)) ||
            (device->extio && edge_acq_extio_pending(device->extio)))
            return;
    }
    if (edge_acq_ipc_quiesced(acquisition))
        acquisition->swap_state = EDGE_ACQ_QUIESCED;
}

void edge_acq_run_scheduler(edge_acquisition *acquisition) {
    const int worker_fd = acquisition->worker_fd;
    int link_fd = edge_acq_open_link_monitor();
    if (link_fd < 0) {
        edge_log_write("warn", "network", "cannot subscribe to link events",
                       "device reconnect will rely on transport errors");
        edge_log_local_fault(NULL, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 16U);
    }

    bool stop = false;
    bool status_sent[EDGE_MAX_PLATFORMS] = {false};
    uint64_t last_status_ms[EDGE_MAX_PLATFORMS] = {0U};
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
            edge_acq_drain_link_events(acquisition->devices, acquisition->device_count, link_fd);
        }
        if (ready > 0 &&
            (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            break;
        if (ready > 0 && (descriptors[0].revents & POLLIN) != 0 &&
            !edge_acq_ipc_control(acquisition, &stop))
            goto done;
        if (stop)
            break;
        const uint64_t schedule_ms = edge_monotonic_ms();
        edge_acq_worker_progress(acquisition);
        edge_acq_supervise_dtu(acquisition, schedule_ms);
        edge_acq_serial_tick(acquisition, schedule_ms);
        edge_acq_external_io_tick(acquisition, schedule_ms);
        finish_drain(acquisition);
        if (schedule_ms < next_tick)
            continue;
        size_t write_budget = EDGE_WRITES_PER_TICK;
        size_t written_indices[EDGE_WRITES_PER_TICK] = {0U};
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
                if (!edge_acq_ipc_control(acquisition, &stop))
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
            } else if (acquisition->swap_state == EDGE_ACQ_RUNNING &&
                       device->runtime.write_count == 0U && !wrote_current_device) {
                edge_device_runtime_tick(&device->runtime, schedule_ms, edge_realtime_ms());
            }
        }
        const uint64_t status_now = edge_monotonic_ms();
        edge_acq_worker_progress(acquisition);
        for (size_t index = 0U; index < acquisition->platform_count; ++index) {
            iot_edge_v1_DeviceStatusReport *status = edge_acq_ipc_status_buffer(acquisition);
            edge_acq_acquisition_status_local(acquisition, acquisition->platform_ids[index],
                                     status);
            if (!status_sent[index] ||
                memcmp(status, &acquisition->cached_status[index], sizeof(*status)) != 0 ||
                status_now - last_status_ms[index] >= 1000U) {
                if (!edge_acq_ipc_send_status(acquisition, acquisition->platform_ids[index]))
                    goto done;
                acquisition->cached_status[index] = *status;
                status_sent[index] = true;
                last_status_ms[index] = status_now;
            }
        }
        next_tick = edge_monotonic_ms() + EDGE_ACQUISITION_TICK_MS;
    }
done:
    close_fd(&link_fd);
}
