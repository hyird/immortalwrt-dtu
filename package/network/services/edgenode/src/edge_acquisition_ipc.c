#define _GNU_SOURCE

#include "edge_acquisition_ipc.h"
#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_wire.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"
#include "pb_decode.h"
#include "pb_encode.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "edge_syslog.h"

typedef struct pending_packet {
    struct pending_packet *next;
    size_t size;
    uint8_t bytes[];
} pending_packet;

struct edge_acq_ipc {
    edge_acquisition_message tx;
    edge_acquisition_message rx;
    pending_packet *head, *tail;
    size_t queued;
};

struct edge_acq_ipc *edge_acq_ipc_create(void) {
    return calloc(1U, sizeof(struct edge_acq_ipc));
}

static edge_acquisition_message *begin_message(edge_acquisition *acquisition,
                                               edge_acquisition_message_type type,
                                               const uint8_t *platform_id, uint32_t size) {
    edge_acquisition_message *message = &acquisition->ipc->tx;
    acquisition_init_message(message, type, size);
    if (platform_id)
        memcpy(message->platform_id, platform_id, 16U);
    return message;
}

static bool send_packet(int fd, const void *data, size_t size) {
    ssize_t sent;
    do {
        sent = send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent == (ssize_t)size;
}

bool edge_acq_ipc_pending(edge_acquisition *acquisition) {
    return acquisition->ipc->head != NULL;
}

bool edge_acq_ipc_flush(edge_acquisition *acquisition) {
    struct edge_acq_ipc *ipc = acquisition->ipc;
    for (unsigned n = 0; n < EDGE_ACQUISITION_DRAIN_EVENTS && ipc->head; ++n) {
        pending_packet *packet = ipc->head;
        if (!send_packet(acquisition->worker_fd, packet->bytes, packet->size))
            return errno == EAGAIN || errno == EWOULDBLOCK;
        ipc->queued -= packet->size;
        ipc->head = packet->next;
        free(packet);
    }
    if (!ipc->head)
        ipc->tail = NULL;
    return true;
}

/* Only a worker may buffer reliable events. Pause new work until POLLOUT;
 * a fence or best-effort event must never overtake an earlier result. */
static bool transmit(edge_acquisition *acquisition, int flags) {
    struct edge_acq_ipc *ipc = acquisition->ipc;
    const size_t size = acquisition_message_size(ipc->tx.payload_size);
    if (!ipc->head) {
        if (send_packet(acquisition->worker_fd, &ipc->tx, size))
            return true;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return false;
    }
    if (flags || !acquisition->worker_child || ipc->queued + size > 256U * 1024U)
        return false;
    pending_packet *packet = malloc(sizeof(*packet) + size);
    if (!packet)
        return false;
    memcpy(packet->bytes, &ipc->tx, size);
    packet->size = size;
    packet->next = NULL;
    if (ipc->tail)
        ipc->tail->next = packet;
    else
        ipc->head = packet;
    ipc->tail = packet;
    ipc->queued += size;
    return true;
}

static bool payload_valid(const edge_acquisition_message *message) {
    const uint32_t size = message->payload_size;
    switch (message->type) {
    case EDGE_ACQUISITION_EVENT_DEBUG:
    case EDGE_ACQUISITION_EVENT_EXTERNAL_IO:
    case EDGE_ACQUISITION_EVENT_TELEMETRY:
    case EDGE_ACQUISITION_EVENT_SL651:
        return size <= sizeof(message->payload.telemetry);
    case EDGE_ACQUISITION_EVENT_SAMPLE:
        return size == sizeof(message->payload.sample);
    case EDGE_ACQUISITION_EVENT_IO_CAPABILITY:
        return size == sizeof(message->payload.io_capability);
    case EDGE_ACQUISITION_EVENT_DTU:
        return size == sizeof(message->payload.dtu_status);
    case EDGE_ACQUISITION_EVENT_SERIAL:
        return size == sizeof(message->payload.serial_event);
    case EDGE_ACQUISITION_EVENT_COMMAND_RESULT:
    case EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND:
        return size == sizeof(message->payload.command_result);
    case EDGE_ACQUISITION_EVENT_STATUS:
        return size == sizeof(message->payload.status);
    case EDGE_ACQUISITION_CONTROL_SERIAL:
        return size == sizeof(message->payload.serial_request);
    case EDGE_ACQUISITION_CONTROL_COMMAND:
        return size == sizeof(message->payload.command_request) &&
               message->payload.command_request.command_id.size == 16U &&
               message->payload.command_request.has_start_before_ms &&
               message->payload.command_request.values_count > 0U &&
               message->payload.command_request.values_count <=
                   sizeof(message->payload.command_request.values) / sizeof(message->payload.command_request.values[0]);
    case EDGE_ACQUISITION_CONTROL_WRITE:
        return size == sizeof(message->payload.write) &&
               message->payload.write.value_size <= sizeof(message->payload.write.value) &&
               memchr(message->payload.write.element_id, 0, sizeof(message->payload.write.element_id));
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT:
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT:
    case EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT:
        return size == 16U;
    case EDGE_ACQUISITION_EVENT_IO_QUIESCED:
    case EDGE_ACQUISITION_CONTROL_GATEWAY:
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_ENABLE:
    case EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY:
        return size == 1U;
    case EDGE_ACQUISITION_EVENT_IO_RESUMED:
    case EDGE_ACQUISITION_CONTROL_IO_REFRESH:
    case EDGE_ACQUISITION_CONTROL_STOP:
    case EDGE_ACQUISITION_CONTROL_SL651_COMMIT:
    case EDGE_ACQUISITION_CONTROL_IO_QUIESCE:
    case EDGE_ACQUISITION_CONTROL_IO_RESUME:
        return size == 0U;
    default:
        return false;
    }
}

typedef enum { FRAME_READY, FRAME_EMPTY, FRAME_INTERRUPTED, FRAME_INVALID, FRAME_CLOSED } frame_state;

static frame_state receive_frame(edge_acquisition *acquisition) {
    edge_acquisition_message *message = &acquisition->ipc->rx;
    struct iovec buffer = {.iov_base = message, .iov_len = sizeof(*message)};
    struct msghdr packet = {.msg_iov = &buffer, .msg_iovlen = 1};
    const ssize_t size = recvmsg(acquisition->worker_fd, &packet, MSG_DONTWAIT);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return FRAME_EMPTY;
    if (size < 0 && errno == EINTR)
        return FRAME_INTERRUPTED;
    if (size <= 0)
        return FRAME_CLOSED;
    /* An oversized packet can have a valid-looking prefix exactly the size
     * of the receive buffer. Never dispatch that prefix as a complete frame. */
    if ((packet.msg_flags & MSG_TRUNC) || (size_t)size < acquisition_message_size(0U) ||
        message->magic != EDGE_ACQUISITION_MAGIC ||
        message->payload_size > sizeof(message->payload) ||
        acquisition_message_size(message->payload_size) != (size_t)size ||
        !payload_valid(message))
        return FRAME_INVALID;
    return FRAME_READY;
}

static bool send_flag(edge_acquisition *acquisition, edge_acquisition_message_type type,
                      const uint8_t *platform_id, bool enabled) {
    if (acquisition->worker_pid <= 0)
        return true;
    edge_acquisition_message *message = begin_message(acquisition, type, platform_id, 1U);
    message->payload.telemetry[0] = enabled ? 1U : 0U;
    return transmit(acquisition, type == EDGE_ACQUISITION_CONTROL_GATEWAY ? 0 : MSG_DONTWAIT);
}

bool edge_acquisition_set_gateway_enabled(edge_acquisition *acquisition, bool enabled) {
    if (!acquisition || (enabled && !acquisition->callbacks.sample) ||
        !send_flag(acquisition, EDGE_ACQUISITION_CONTROL_GATEWAY, NULL, enabled))
        return false;
    acquisition->gateway_enabled = enabled;
    return true;
}

bool edge_acquisition_set_raw_telemetry(edge_acquisition *acquisition,
                                        const uint8_t platform_id[16], bool enabled) {
    if (!acquisition || !platform_id ||
        !send_flag(acquisition, EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY, platform_id, enabled))
        return false;
    edge_acq_apply_telemetry_format(acquisition, platform_id, enabled);
    return true;
}

bool edge_acquisition_set_external_io(edge_acquisition *acquisition,
                                      const uint8_t platform_id[16], bool enabled) {
    if (!acquisition || !platform_id ||
        !send_flag(acquisition, EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_ENABLE, platform_id, enabled))
        return false;
    edge_acq_apply_external_io(acquisition, platform_id, enabled);
    return true;
}

void edge_acq_apply_external_io(edge_acquisition *acquisition, const uint8_t platform_id[16], bool enabled) {
    acquisition->io_enabled = false;
    for (size_t i = 0; i < acquisition->platform_count; ++i) {
        if (!memcmp(acquisition->platform_ids[i], platform_id, 16U))
            acquisition->platform_io[i] = enabled;
        acquisition->io_enabled |= acquisition->platform_io[i];
    }
    /* A package installed after startup can be the first reason to run a
     * worker. The same path handles negotiation after staging but before
     * activation. Only the owner schedules it, never a quiesced worker. */
    if (acquisition->io_enabled && !acquisition->worker_required) {
        acquisition->worker_required = true;
        acquisition->worker_restart_at_ms = edge_monotonic_ms();
    }
    for (size_t i = 0; i < acquisition->device_count; ++i)
        if (!memcmp(acquisition->devices[i].platform_id, platform_id, 16U))
            acquisition->devices[i].external_io_enabled = enabled;
}

void edge_acquisition_refresh_external_io(edge_acquisition *acquisition) {
    if (!acquisition || acquisition->worker_fd < 0 || !acquisition->io_enabled ||
        acquisition->swap_state != EDGE_ACQ_RUNNING) return;
    begin_message(acquisition, EDGE_ACQUISITION_CONTROL_IO_REFRESH, NULL, 0U);
    (void)transmit(acquisition, MSG_DONTWAIT);
}

void edge_acq_ipc_stop(edge_acquisition *acquisition) {
    begin_message(acquisition, EDGE_ACQUISITION_CONTROL_STOP, NULL, 0U);
    (void)transmit(acquisition, MSG_DONTWAIT);
}

bool edge_acq_ipc_quiesce(edge_acquisition *acquisition, bool quiesce) {
    edge_acquisition_message *message = begin_message(acquisition,
        quiesce ? EDGE_ACQUISITION_CONTROL_IO_QUIESCE : EDGE_ACQUISITION_CONTROL_IO_RESUME,
        NULL, 0U);
    message->report_token = acquisition->io_quiesce_token;
    return transmit(acquisition, MSG_DONTWAIT);
}

bool edge_acq_ipc_quiesced(edge_acquisition *acquisition) {
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_IO_QUIESCED, acquisition->platform_ids[0], 1U);
    message->report_token = acquisition->io_quiesce_token;
    message->payload.telemetry[0] = 1U;
    return transmit(acquisition, MSG_DONTWAIT);
}

bool edge_acq_ipc_command(edge_acquisition *acquisition, const edge_acq_command *input,
                          char *error, size_t error_size) {
    if (input->write) {
        edge_acquisition_message *message = begin_message(acquisition,
            EDGE_ACQUISITION_CONTROL_WRITE, input->platform_id, sizeof(*input->write));
        memcpy(message->device_id, input->device_id, 16U);
        message->payload.write = *input->write;
    } else {
        edge_acquisition_message *message = begin_message(acquisition,
            EDGE_ACQUISITION_CONTROL_COMMAND, input->platform_id, sizeof(*input->request));
        message->command_start_before_monotonic_ms = input->start_before_monotonic_ms;
        message->mapping_valid_until_monotonic_ms = input->mapping_valid_until_monotonic_ms;
        message->command_clock_generation = input->command_clock_generation;
        message->payload.command_request = *input->request;
    }
    if (transmit(acquisition, MSG_DONTWAIT))
        return true;
    edge_set_error(error, error_size,
                   errno == EAGAIN || errno == EWOULDBLOCK
                       ? "acquisition worker command queue is full"
                       : "cannot send command to acquisition worker");
    return false;
}

bool edge_acquisition_serial_request(edge_acquisition *acquisition, const uint8_t platform_id[16],
                                     const iot_edge_v1_SerialDebugRequest *request) {
    if (!acquisition || acquisition->worker_fd < 0 || !platform_id || !request)
        return false;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_CONTROL_SERIAL, platform_id, sizeof(*request));
    message->payload.serial_request = *request;
    return transmit(acquisition, MSG_DONTWAIT);
}

iot_edge_v1_SerialDebugEvent *edge_acq_ipc_serial_buffer(edge_acquisition *acquisition) {
    return &acquisition->ipc->tx.payload.serial_event;
}

bool edge_acq_ipc_send_serial(edge_acquisition *acquisition, const uint8_t platform_id[16]) {
    begin_message(acquisition, EDGE_ACQUISITION_EVENT_SERIAL, platform_id,
                  sizeof(acquisition->ipc->tx.payload.serial_event));
    return transmit(acquisition, MSG_DONTWAIT);
}

iot_edge_v1_DeviceStatusReport *edge_acq_ipc_status_buffer(edge_acquisition *acquisition) {
    return &acquisition->ipc->tx.payload.status;
}

bool edge_acq_ipc_send_status(edge_acquisition *acquisition, const uint8_t platform_id[16]) {
    begin_message(acquisition, EDGE_ACQUISITION_EVENT_STATUS, platform_id,
                  sizeof(acquisition->ipc->tx.payload.status));
    return transmit(acquisition, MSG_DONTWAIT);
}

bool edge_acq_ipc_dtu(edge_acquisition *acquisition, const uint8_t platform_id[16],
                      const iot_edge_v1_DtuStatus *status) {
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_DTU, platform_id, sizeof(*status));
    message->payload.dtu_status = *status;
    return transmit(acquisition, MSG_DONTWAIT);
}

void edge_acq_ipc_capability(edge_acquisition *acquisition, const edge_external_io_snapshot *snapshot) {
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_IO_CAPABILITY, acquisition->platform_ids[0], sizeof(*snapshot));
    message->payload.io_capability = *snapshot;
    (void)transmit(acquisition, 0);
}

void edge_acq_ipc_io_result(edge_acquisition *acquisition, const uint8_t platform_id[16],
                            const iot_edge_v1_CommandResult *result) {
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND, platform_id, sizeof(*result));
    message->payload.command_result = *result;
    (void)transmit(acquisition, 0);
}

bool edge_acq_ipc_encode_io(const iot_edge_v1_TelemetryRecord *record, uint8_t **bytes, size_t *size) {
    size_t capacity;
    if (!pb_get_encoded_size(&capacity, iot_edge_v1_TelemetryRecord_fields, record) || capacity > 14000U)
        return false;
    uint8_t *wire = malloc(capacity);
    if (!wire)
        return false;
    pb_ostream_t stream = pb_ostream_from_buffer(wire, capacity);
    if (!pb_encode(&stream, iot_edge_v1_TelemetryRecord_fields, record)) {
        free(wire);
        return false;
    }
    *bytes = wire;
    *size = stream.bytes_written;
    return true;
}

void edge_acq_ipc_io_record(edge_acquisition *acquisition, const uint8_t platform_id[16],
                            const uint8_t *bytes, size_t size) {
    if (size > sizeof(acquisition->ipc->tx.payload.telemetry))
        return;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_EXTERNAL_IO, platform_id, (uint32_t)size);
    memcpy(message->payload.telemetry, bytes, size);
    (void)transmit(acquisition, 0);
}

static void worker_sample(void *context, const uint8_t platform_id[16],
                          const edge_acquisition_sample *sample) {
    edge_acquisition *acquisition = context;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_SAMPLE, platform_id, sizeof(*sample));
    message->payload.sample = *sample;
    if (!transmit(acquisition, 0))
        edge_syslog(LOG_WARNING, "Modbus gateway sample not delivered: acquisition backpressure");
}

static void worker_debug(void *context, const uint8_t platform_id[16],
                         const iot_edge_v1_RawPacket *packet) {
    edge_acquisition *acquisition = context;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_DEBUG, platform_id, 0U);
    pb_ostream_t stream = pb_ostream_from_buffer(message->payload.telemetry, sizeof(message->payload.telemetry));
    if (!pb_encode(&stream, iot_edge_v1_RawPacket_fields, packet)) {
        edge_syslog(LOG_WARNING, "debug packet dropped: worker encoding limit");
        edge_log_local_fault(platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_WORKER_ENCODE, 2U);
        return;
    }
    message->payload_size = (uint32_t)stream.bytes_written;
    if (!transmit(acquisition, MSG_DONTWAIT)) {
        edge_syslog(LOG_WARNING, "debug packet dropped: acquisition worker backpressure");
        edge_log_local_fault(platform_id, NULL, 0U, EDGE_LOCAL_FAULT_WORKER_SEND, 3U);
    }
}

/* Telemetry contains pointers and must cross the process boundary encoded. */
static edge_local_report_result publish_record(edge_acquisition *acquisition, edge_acquisition_message *message,
                           const edge_acquisition_device *device,
                           const iot_edge_v1_TelemetryRecord *record) {
    iot_edge_v1_TelemetryRecord stamped;
    if (device && device->raw_telemetry) {
        stamped = *record;
        stamped.configuration_sha256.size = 32U;
        memcpy(stamped.configuration_sha256.bytes, device->configuration_digest, 32U);
        record = &stamped;
    }
    const uint8_t *id = record->device_id.size == 16U ? record->device_id.bytes : NULL;
    const bool sl651 = message->type == EDGE_ACQUISITION_EVENT_SL651;
    pb_ostream_t stream = pb_ostream_from_buffer(message->payload.telemetry,
                                                 sizeof(message->payload.telemetry));
    if (!pb_encode(&stream, iot_edge_v1_TelemetryRecord_fields, record)) {
        if (!sl651)
            edge_syslog(LOG_ERR, "cannot encode complete telemetry record: %s", PB_GET_ERROR(&stream));
        edge_log_local_fault(message->platform_id, id, (unsigned)record->protocol,
                             EDGE_LOCAL_FAULT_WORKER_ENCODE, 1U);
        return EDGE_LOCAL_REPORT_INVALID;
    }
    message->payload_size = (uint32_t)stream.bytes_written;
    if (transmit(acquisition, sl651 ? MSG_DONTWAIT : 0))
        return EDGE_LOCAL_REPORT_QUEUED;
    edge_log_local_fault(message->platform_id, id, (unsigned)record->protocol,
                         EDGE_LOCAL_FAULT_WORKER_SEND, 1U);
    return EDGE_LOCAL_REPORT_ENQUEUE;
}

static bool worker_telemetry(void *context, const uint8_t platform_id[16],
                             const iot_edge_v1_TelemetryRecord *record) {
    edge_acquisition *acquisition = context;
    edge_acquisition_device *device = record->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform_id, record->device_id.bytes) : NULL;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_TELEMETRY, platform_id, 0U);
    return publish_record(acquisition, message, device, record) == EDGE_LOCAL_REPORT_QUEUED;
}

edge_local_report_result edge_acq_ipc_sl651(edge_acquisition_device *device,
                        const iot_edge_v1_TelemetryRecord *record, uint64_t token, uint32_t part) {
    edge_acquisition_message *message = begin_message(device->owner,
        EDGE_ACQUISITION_EVENT_SL651, device->platform_id, 0U);
    memcpy(message->device_id, device->config->device_id.bytes, 16U);
    message->report_token = token;
    message->report_part = part;
    return publish_record(device->owner, message, NULL, record);
}

static bool worker_command_result(void *context, const uint8_t platform_id[16],
                                  const iot_edge_v1_CommandResult *result) {
    edge_acquisition *acquisition = context;
    edge_acquisition_message *message = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_COMMAND_RESULT, platform_id, sizeof(*result));
    message->payload.command_result = *result;
    const bool sent = transmit(acquisition, 0);
    if (!sent) {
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

void edge_acq_ipc_bind_worker(edge_acquisition *acquisition) {
    acquisition->callbacks.debug = worker_debug;
    acquisition->callbacks.telemetry = worker_telemetry;
    acquisition->callbacks.command = worker_command_result;
    if (acquisition->callbacks.sample)
        acquisition->callbacks.sample = worker_sample;
    acquisition->callback_context = acquisition;
}

void edge_acq_check_resume(edge_acquisition *acquisition) {
    if ((acquisition->swap_state != EDGE_ACQ_DRAINING &&
         acquisition->swap_state != EDGE_ACQ_QUIESCED) ||
        atomic_load_explicit(&acquisition->shared->resume_token, memory_order_acquire) !=
            acquisition->io_quiesce_token)
        return;
    acquisition->swap_state = EDGE_ACQ_RUNNING;
    edge_acquisition_message *ack = begin_message(acquisition,
        EDGE_ACQUISITION_EVENT_IO_RESUMED, NULL, 0U);
    ack->report_token = acquisition->io_quiesce_token;
    (void)transmit(acquisition, 0);
}

static bool dispatch_control(edge_acquisition *acquisition, bool *stop) {
    const edge_acquisition_message *message = &acquisition->ipc->rx;
    const uint8_t *platform = message->platform_id;
    switch (message->type) {
    case EDGE_ACQUISITION_CONTROL_STOP:
        *stop = true;
        break;
    case EDGE_ACQUISITION_CONTROL_IO_QUIESCE:
        acquisition->swap_state = EDGE_ACQ_DRAINING;
        acquisition->io_quiesce_token = message->report_token;
        break;
    case EDGE_ACQUISITION_CONTROL_IO_RESUME:
        edge_acq_check_resume(acquisition);
        break;
    case EDGE_ACQUISITION_CONTROL_GATEWAY:
        acquisition->gateway_enabled = message->payload.telemetry[0] != 0;
        break;
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_ENABLE:
        edge_acq_apply_external_io(acquisition, platform, message->payload.telemetry[0] != 0);
        break;
    case EDGE_ACQUISITION_CONTROL_IO_REFRESH:
        if (acquisition->io_legacy)
            acquisition->io_refresh = true;
        break;
    case EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY:
        edge_acq_apply_telemetry_format(acquisition, platform, message->payload.telemetry[0] != 0);
        break;
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT:
    case EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT:
    case EDGE_ACQUISITION_CONTROL_SL651_COMMIT:
    case EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT: {
        edge_acquisition_device *device = edge_acq_find_device(acquisition, platform, message->device_id);
        const bool local = message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT ||
                           message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT;
        const edge_driver_receipt receipt = {
            .id = message->payload.telemetry,
            .token = message->report_token, .part = message->report_part,
            .command = message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT ||
                       message->type == EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT,
        };
        const edge_driver_ops *driver = local ? &edge_local_driver : &edge_passive_driver;
        if (local || (device && device->driver == driver))
            driver->commit(acquisition, platform, device, &receipt);
        break;
    }
    case EDGE_ACQUISITION_CONTROL_SERIAL:
        edge_acq_serial_control(acquisition, platform, &message->payload.serial_request);
        break;
    case EDGE_ACQUISITION_CONTROL_WRITE: {
        const edge_write_command *write = &message->payload.write;
        const edge_acq_command input = {
            .platform_id = platform, .device_id = message->device_id, .write = write,
            .start_before_monotonic_ms = write->start_before_monotonic_ms,
            .mapping_valid_until_monotonic_ms = write->mapping_valid_until_monotonic_ms,
            .command_clock_generation = write->command_clock_generation,
        };
        edge_acq_execute_command(acquisition, &input);
        break;
    }
    case EDGE_ACQUISITION_CONTROL_COMMAND: {
        const edge_acq_command input = {
            .platform_id = platform,
            .request = &message->payload.command_request,
            .device_id = message->payload.command_request.device_id.size == 16U
                ? message->payload.command_request.device_id.bytes : NULL,
            .start_before_monotonic_ms = message->command_start_before_monotonic_ms,
            .mapping_valid_until_monotonic_ms = message->mapping_valid_until_monotonic_ms,
            .command_clock_generation = message->command_clock_generation,
        };
        edge_acq_execute_command(acquisition, &input);
        break;
    }
    default:
        return false;
    }
    return true;
}

bool edge_acq_ipc_controls(edge_acquisition *acquisition, bool *stop, unsigned limit) {
    for (unsigned n = 0; n < limit && !*stop && !edge_acq_ipc_pending(acquisition); ++n) {
        const frame_state state = receive_frame(acquisition);
        if (state != FRAME_READY)
            return state == FRAME_EMPTY || state == FRAME_INTERRUPTED;
        if (!dispatch_control(acquisition, stop))
            return false;
    }
    return true;
}

bool edge_acq_ipc_control(edge_acquisition *acquisition, bool *stop) {
    return edge_acq_ipc_controls(acquisition, stop, 1U);
}

static bool commit_id(edge_acquisition *acquisition, edge_acquisition_message_type type,
                      const uint8_t platform[16], const uint8_t device_id[16], const uint8_t id[16]) {
    edge_acquisition_message *reply = begin_message(acquisition, type, platform, 16U);
    memcpy(reply->device_id, device_id, 16U);
    memcpy(reply->payload.telemetry, id, 16U);
    return transmit(acquisition, MSG_DONTWAIT);
}

static void receive_record(edge_acquisition *acquisition, const edge_acquisition_message *message) {
    iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(message->payload.telemetry, message->payload_size);
    if (!pb_decode(&stream, iot_edge_v1_TelemetryRecord_fields, &record)) {
        edge_syslog(LOG_ERR, "cannot decode telemetry from acquisition worker");
        edge_log_local_fault(message->platform_id, NULL, 0U, EDGE_LOCAL_FAULT_PARENT_DECODE, 1U);
    } else if (acquisition->callbacks.telemetry(acquisition->callback_context, message->platform_id, &record)) {
        if (message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO &&
            record.record_id.size == 16U && record.device_id.size == 16U) {
            commit_id(acquisition, EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT,
                      message->platform_id, record.device_id.bytes, record.record_id.bytes);
        } else if (message->type == EDGE_ACQUISITION_EVENT_SL651) {
            edge_acquisition_message *reply = begin_message(acquisition,
                EDGE_ACQUISITION_CONTROL_SL651_COMMIT, message->platform_id, 0U);
            memcpy(reply->device_id, message->device_id, 16U);
            reply->report_token = message->report_token;
            reply->report_part = message->report_part;
            (void)transmit(acquisition, MSG_DONTWAIT);
        }
    }
    pb_release(iot_edge_v1_TelemetryRecord_fields, &record);
}

static void receive_result(edge_acquisition *acquisition, const edge_acquisition_message *message) {
    const iot_edge_v1_CommandResult *result = &message->payload.command_result;
    const uint8_t *platform = message->platform_id;
    if (result->command_id.size != 16U)
        return;
    void *context = acquisition->callback_context;
    const edge_acquisition_callbacks *callbacks = &acquisition->callbacks;
    edge_acquisition_device *device = result->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform, result->device_id.bytes) : NULL;
    if (message->type == EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND) {
        const uint8_t *id = result->command_id.bytes;
        /* A retry may already be queued behind a local result. Never route it
         * to a platform after the gateway has advanced to another point. */
        if (device && edge_device_runtime_command_id_seen(&device->runtime, id))
            return;
        const bool local = device && callbacks->is_local_command &&
                           callbacks->is_local_command(context, platform, result);
        if (!local && !callbacks->command(context, platform, result))
            return;
        /* The worker retries the result, not the write, if this queue is full.
         * Its commit must precede any control sent by the local callback. */
        if (!device && !result->node_io_channel[0])
            return;
        if (!commit_id(acquisition, EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT,
                       platform, result->device_id.bytes, id))
            return;
        if (local) {
            (void)edge_device_runtime_claim_command_id(&device->runtime, id);
            (void)callbacks->command(context, platform, result);
        }
    } else if (callbacks->command(context, platform, result) &&
               device && device->driver == &edge_passive_driver) {
        commit_id(acquisition, EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT,
                  platform, result->device_id.bytes, result->command_id.bytes);
    }
}

static void dispatch_event(edge_acquisition *acquisition, const edge_acquisition_message *message) {
    void *context = acquisition->callback_context;
    const uint8_t *platform = message->platform_id;
    switch (message->type) {
    case EDGE_ACQUISITION_EVENT_SAMPLE:
        if (acquisition->callbacks.sample)
            acquisition->callbacks.sample(context, platform, &message->payload.sample);
        break;
    case EDGE_ACQUISITION_EVENT_IO_RESUMED:
        if (acquisition->swap_state == EDGE_ACQ_RESUMING &&
            message->report_token == acquisition->io_quiesce_token) {
            acquisition->swap_state = EDGE_ACQ_RUNNING;
            acquisition->swap_deadline_ms = 0;
        }
        break;
    case EDGE_ACQUISITION_EVENT_IO_QUIESCED:
        if (acquisition->swap_state == EDGE_ACQ_DRAINING &&
            message->report_token == acquisition->io_quiesce_token)
            acquisition->swap_state = EDGE_ACQ_QUIESCED;
        break;
    case EDGE_ACQUISITION_EVENT_IO_CAPABILITY:
        acquisition->io_capability = message->payload.io_capability;
        acquisition->io_capability_seen = true;
        if (acquisition->callbacks.io)
            acquisition->callbacks.io(context, &acquisition->io_capability);
        break;
    case EDGE_ACQUISITION_EVENT_DTU:
        if (acquisition->callbacks.dtu)
            acquisition->callbacks.dtu(context, platform, &message->payload.dtu_status);
        break;
    case EDGE_ACQUISITION_EVENT_SERIAL:
        if (acquisition->callbacks.serial)
            acquisition->callbacks.serial(context, platform, &message->payload.serial_event);
        break;
    case EDGE_ACQUISITION_EVENT_DEBUG: {
        iot_edge_v1_RawPacket packet = iot_edge_v1_RawPacket_init_zero;
        pb_istream_t stream = pb_istream_from_buffer(message->payload.telemetry, message->payload_size);
        if (pb_decode(&stream, iot_edge_v1_RawPacket_fields, &packet) && acquisition->callbacks.debug)
            acquisition->callbacks.debug(context, platform, &packet);
        pb_release(iot_edge_v1_RawPacket_fields, &packet);
        break;
    }
    case EDGE_ACQUISITION_EVENT_EXTERNAL_IO:
    case EDGE_ACQUISITION_EVENT_TELEMETRY:
    case EDGE_ACQUISITION_EVENT_SL651:
        receive_record(acquisition, message);
        break;
    case EDGE_ACQUISITION_EVENT_COMMAND_RESULT:
    case EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND:
        receive_result(acquisition, message);
        break;
    case EDGE_ACQUISITION_EVENT_STATUS: {
        const size_t index = edge_acq_platform_index(acquisition, platform);
        if (index != SIZE_MAX)
            acquisition->cached_status[index] = message->payload.status;
        break;
    }
    }
}

bool edge_acq_ipc_drain_events(edge_acquisition *acquisition) {
    for (size_t received = 0U; received < EDGE_ACQUISITION_DRAIN_EVENTS; ++received) {
        switch (receive_frame(acquisition)) {
        case FRAME_CLOSED:
            return false;
        case FRAME_EMPTY:
            return true;
        case FRAME_READY:
            dispatch_event(acquisition, &acquisition->ipc->rx);
            break;
        case FRAME_INTERRUPTED:
        case FRAME_INVALID:
            break;
        }
    }
    return true;
}
