#define _GNU_SOURCE

#include "edge_acquisition_transport_internal.h"
#include "edge_industrial.h"
#include "edge_protocol_catalog.h"
#include "edge_s7.h"
#include "edge_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EDGE_MODBUS_TCP_RESYNC_BYTES 1024U
#define EDGE_MODBUS_TCP_MAX_DROPPED_FRAMES 4U

static inline const char *protocol_name(const edge_acquisition_device *device) {
    return edge_acq_protocol_info(device->config->protocol)->name;
}

static inline const char *log_source(const edge_acquisition_device *device) {
    return edge_acq_protocol_info(device->config->protocol)->log_source;
}

static inline const char *mode_name(iot_edge_v1_LinkMode mode) {
    switch (mode) {
    case iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER:
        return "tcp-server";
    case iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT:
        return "tcp-client";
    case iot_edge_v1_LinkMode_LINK_MODE_SERIAL:
        return "serial";
    default:
        return "unknown";
    }
}

static inline const char *device_label(const edge_acquisition_device *device) {
    if (device->config->device_code[0] != '\0')
        return device->config->device_code;
    if (device->config->name[0] != '\0')
        return device->config->name;
    return "unknown";
}

void edge_acq_device_detail(const edge_acquisition_device *device, const char *operation,
                            char *detail, size_t size) {
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL) {
        snprintf(detail, size, "device=%.32s operation=%.16s protocol=%.12s serial=%.64s",
                 device_label(device), operation, protocol_name(device),
                 device->endpoint->serial.channel);
        return;
    }
    snprintf(detail, size,
             "device=%.32s operation=%.16s protocol=%.12s mode=%.12s endpoint=%.40s:%u interface=%.16s",
             device_label(device), operation, protocol_name(device),
             mode_name(device->endpoint->mode), device->endpoint->ip,
             device->endpoint->port, device->endpoint->interface_name);
}

void edge_acq_log_io_result(edge_acquisition_device *device, edge_io_result result,
                            const char *operation) {
    if (result == EDGE_IO_DEFERRED)
        return;
    const int64_t now = edge_realtime_ms();
    const unsigned stage = !strcmp(operation, "connect") ? 1U :
        !strcmp(operation, "s7-cotp") ? 2U :
        !strcmp(operation, "s7-setup") ? 3U :
        !strcmp(operation, "handshake") ? 4U : 5U;
    if (!device->local_io_seen[stage] || device->local_io_result[stage] != result ||
        (result != EDGE_IO_OK && now - device->local_io_log_ms[stage] >= EDGE_IO_LOG_REPEAT_MS)) {
        edge_log_local_io(device->platform_id, device->config->device_id.bytes,
                          (unsigned)device->config->protocol, operation, (unsigned)result);
        device->local_io_seen[stage] = true;
        device->local_io_result[stage] = result;
        device->local_io_log_ms[stage] = now;
    }
    const bool repeat_failure =
        result != EDGE_IO_OK && device->last_io_log_ms > 0 &&
        now - device->last_io_log_ms >= EDGE_IO_LOG_REPEAT_MS;
    if (device->has_last_io_result && device->last_io_result == result &&
        !repeat_failure)
        return;
    char detail[192];
    edge_acq_device_detail(device, operation, detail, sizeof(detail));
    if (result != EDGE_IO_OK && device->last_error[0] != '\0') {
        char extended[256];
        snprintf(extended, sizeof(extended), "%.160s error=%.80s",
                 detail, device->last_error);
        edge_copy_text(detail, sizeof(detail), extended);
    }
    char message[96];
    snprintf(message, sizeof(message), "device io %s: %s",
             result == EDGE_IO_OK ? "ready" : "failed", io_result_name(result));
    edge_log_write(result == EDGE_IO_OK ? "info" : "warn", log_source(device),
                   message, detail);
    device->last_io_result = result;
    device->last_io_log_ms = now;
    device->has_last_io_result = true;
}

void edge_acq_log_incomplete_sample(edge_acquisition_device *device) {
    unsigned invalid = 0U;
    for (size_t index = 0U; index < device->point_count; ++index)
        invalid += !device->points[index].valid;
    if (invalid == 0U) {
        device->last_sample_failure_log_ms = 0;
        return;
    }
    const int64_t now = edge_realtime_ms();
    if (device->last_sample_failure_log_ms == 0 ||
        now - device->last_sample_failure_log_ms >= EDGE_IO_LOG_REPEAT_MS) {
        edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                             (unsigned)device->config->protocol,
                             EDGE_LOCAL_FAULT_SAMPLE_INCOMPLETE, invalid);
        device->last_sample_failure_log_ms = now;
    }
}

/* All readers consume the fixed header before trusting its wire length. */
static bool finish_frame(edge_acq_stream *stream, uint8_t *frame, size_t capacity,
                         size_t header, size_t length, size_t *size) {
    if (length < header || length > capacity ||
        !edge_acq_stream_read_exact(stream, frame + header, length - header))
        return false;
    *size = length;
    return true;
}

static bool receive_modbus_rtu(edge_acq_stream *stream, uint8_t *frame,
                               size_t capacity, size_t *size) {
    if (capacity < 3U || !edge_acq_stream_read_exact(stream, frame, 3U))
        return false;
    size_t length;
    if ((frame[1] & 0x80U) != 0U)
        length = 5U;
    else if (frame[1] >= 1U && frame[1] <= 4U)
        length = (size_t)frame[2] + 5U;
    else
        length = 8U;
    return finish_frame(stream, frame, capacity, 3U, length, size);
}

static bool receive_modbus_tcp(edge_acq_stream *stream, uint8_t *frame,
                               size_t capacity, size_t *size) {
    /* Some gateways prefix the first MBAP header with a registration banner.
     * Discard only one byte per failed candidate, without reading ahead. */
    if (capacity < 7U)
        return false;
    size_t have = 0U;
    for (size_t discarded = 0U; discarded <= EDGE_MODBUS_TCP_RESYNC_BYTES; ++discarded) {
        while (have < 7U) {
            if (!edge_acq_stream_read_exact(stream, frame + have, 1U))
                return false;
            ++have;
        }
        const size_t length = ((size_t)frame[4] << 8U) | frame[5];
        if (frame[2] == 0U && frame[3] == 0U && length >= 2U && length + 6U <= capacity)
            return finish_frame(stream, frame, capacity, 7U, length + 6U, size);
        memmove(frame, frame + 1U, 6U);
        have = 6U;
    }
    return false;
}

static bool receive_s7(edge_acq_stream *stream, uint8_t *frame,
                       size_t capacity, size_t *size) {
    if (capacity < 4U || !edge_acq_stream_read_exact(stream, frame, 4U))
        return false;
    const size_t length = ((size_t)frame[2] << 8U) | frame[3];
    return length >= 7U && finish_frame(stream, frame, capacity, 4U, length, size);
}

edge_io_result edge_acq_receive_s7(edge_acq_stream *stream, uint8_t *frame,
                                   size_t capacity, size_t *size) {
    if (receive_s7(stream, frame, capacity, size))
        return EDGE_IO_OK;
    edge_acq_link_close(stream->device->link);
    /* Only a fully sent read may retry on a new TCP session. Guarded
     * writes convert a closed-link timeout to OFFLINE before returning. */
    return stream->timed_out &&
           stream->device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET
               ? EDGE_IO_NO_RESPONSE : EDGE_IO_OFFLINE;
}

static edge_io_result receive_industrial(edge_acq_stream *stream, uint8_t *frame,
                                         size_t capacity, size_t *size, unsigned wake_limit) {
    const iot_edge_v1_DeviceConfig *config = stream->device->config;
    const size_t header = edge_industrial_header_size(config);
    if (header == 0U || capacity < header)
        goto failed;
    for (unsigned wake = 0U;; ++wake) {
        if (!edge_acq_stream_read_exact(stream, frame, 1U))
            goto failed;
        if (wake == wake_limit || frame[0] != 0xfeU)
            break;
    }
    if (edge_acq_stream_read_exact(stream, frame + 1U, header - 1U) &&
        finish_frame(stream, frame, capacity, header,
                     edge_industrial_frame_size(config, frame, header), size))
        return EDGE_IO_OK;

failed:
    edge_acq_link_close(stream->device->link);
    return EDGE_IO_OFFLINE;
}

edge_io_result edge_acq_receive_industrial(edge_acq_stream *stream, uint8_t *frame,
                                           size_t capacity, size_t *size) {
    return receive_industrial(stream, frame, capacity, size, 0U);
}

edge_io_result edge_acq_receive_dlt645(edge_acq_stream *stream, uint8_t *frame,
                                       size_t capacity, size_t *size) {
    return receive_industrial(stream, frame, capacity, size, 4U);
}

static bool modbus_tcp_response_matches_request(const uint8_t *request,
                                                size_t request_size,
                                                const uint8_t *response,
                                                size_t response_size) {
    if (request == NULL || request_size < 8U || response == NULL || response_size < 8U)
        return false;
    if (response[0] != request[0] || response[1] != request[1] ||
        response[2] != 0U || response[3] != 0U || response[6] != request[6])
        return false;
    const uint8_t expected_function = request[7];
    return response[7] == expected_function ||
           response[7] == (uint8_t)(expected_function | 0x80U);
}

static void log_packet(const edge_acquisition_device *device, const char *direction,
                       const uint8_t *data, size_t size) {
    if (automatic_debug_enabled(device))
        edge_log_packet(log_source(device), direction, device_label(device), data, size);
}

edge_io_result edge_acq_receive_modbus(edge_acq_stream *stream, uint8_t *frame,
                                       size_t capacity, size_t *size) {
    if (edge_acq_modbus_transport(stream->device) == EDGE_MODBUS_RTU)
        return receive_modbus_rtu(stream, frame, capacity, size) ? EDGE_IO_OK : EDGE_IO_NO_RESPONSE;
    for (unsigned dropped = 0U; dropped < EDGE_MODBUS_TCP_MAX_DROPPED_FRAMES; ++dropped) {
        if (!receive_modbus_tcp(stream, frame, capacity, size))
            break;
        if (modbus_tcp_response_matches_request(stream->request, stream->request_size, frame, *size))
            return EDGE_IO_OK;
        log_packet(stream->device, "drop", frame, *size);
    }
    return EDGE_IO_NO_RESPONSE;
}

static const uint8_t *debug_bytes(const edge_acquisition_device *device, const uint8_t *bytes,
                                  size_t size, uint8_t *sanitized) {
    if (!device->exchange->redact)
        return bytes;
    memcpy(sanitized, bytes, size);
    device->exchange->redact(device->config->protocol, sanitized, size);
    return sanitized;
}

edge_io_result edge_acq_exchange(edge_acquisition_device *device,
                                 const uint8_t *request, size_t request_size,
                                 uint8_t *response, size_t capacity, size_t *response_size) {
    /* Every exchange is real progress, even during a scan longer than the watchdog window. */
    edge_acq_worker_progress(device->owner);
    edge_acq_stream stream = {.device = device, .request = request, .request_size = request_size};
    const edge_io_result ready = edge_acq_stream_prepare(&stream);
    if (ready != EDGE_IO_OK)
        return ready;

    const edge_exchange_ops *ops = device->exchange;
    uint8_t sanitized[EDGE_INDUSTRIAL_MAX_FRAME];
    if (ops->redact && request_size > sizeof(sanitized))
        return EDGE_IO_PROTOCOL_ERROR;
    const uint8_t *logged = debug_bytes(device, request, request_size, sanitized);
    edge_acq_debug_request_begin(device, logged, request_size);
    if (!edge_acq_stream_write_all(&stream, request, request_size)) {
        edge_acq_debug_request_status(device, "failed", "socket_write_failed", true);
        if (device->command_start_check && device->command_start_expired)
            return EDGE_IO_COMMAND_START_EXPIRED;
        if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET ||
            ops->close_on_write_failure) {
            edge_acq_link_close(device->link);
            edge_copy_text(device->last_error, sizeof(device->last_error), "TCP write failed");
        }
        return edge_acq_link_is_open(device->link) ? EDGE_IO_NO_RESPONSE : EDGE_IO_OFFLINE;
    }
    device->last_activity_at_ms = edge_realtime_ms();
    log_packet(device, "tx", logged, request_size);
    edge_acq_debug_request_status(device, "waiting", "", false);

    const edge_io_result received = ops->receive(&stream, response, capacity, response_size);
    if (received != EDGE_IO_OK) {
        edge_acq_debug_request_status(device, "failed", "response_timeout_or_connection_closed", true);
        return received;
    }
    logged = debug_bytes(device, response, *response_size, sanitized);
    record_id((uint64_t)edge_realtime_ms(), device->received_packet_id);
    device->received_packet_time = edge_realtime_ms();
    edge_acq_debug_packet(device, device->received_packet_id, "RX", logged, *response_size,
                          true, false);
    device->last_activity_at_ms = edge_realtime_ms();
    log_packet(device, "rx", logged, *response_size);
    return EDGE_IO_OK;
}

edge_io_result edge_acq_write_command_exchange(edge_acquisition_device *device,
                                               const uint8_t *request, size_t request_size,
                                               uint8_t *response, size_t capacity,
                                               size_t *response_size) {
    device->command_start_expired = false;
    device->command_start_check = true;
    const edge_io_result result = edge_acq_exchange(device, request, request_size,
                                                    response, capacity, response_size);
    device->command_start_check = false;
    /* A write that got no reply on a closed socket is never retried. */
    if (result == EDGE_IO_NO_RESPONSE && !edge_acq_link_is_open(device->link))
        return EDGE_IO_OFFLINE;
    return result;
}

static bool parse_hex16(const char *text, uint16_t *value) {
    if (text == NULL || text[0] == '\0')
        return false;
    char *end = NULL;
    errno = 0;
    const unsigned long parsed = strtoul(text, &end, 16);
    if (errno != 0 || end == text || *end != '\0' || parsed > 0xffffUL)
        return false;
    *value = (uint16_t)parsed;
    return true;
}

edge_io_result edge_acq_handshake_fins(edge_acquisition_device *device) {
    edge_acquisition_link *link = device->link;
    device->industrial = device->config->industrial;
    if (link->fins_ready) {
        if (device->industrial.fins_source_node &&
            device->industrial.fins_source_node != link->fins_source_node)
            return EDGE_IO_PROTOCOL_ERROR;
        device->industrial.fins_source_node = link->fins_source_node;
        if (!device->industrial.fins_destination_node)
            device->industrial.fins_destination_node = link->fins_destination_node;
        device->industrial_generation = link->generation;
        return EDGE_IO_OK;
    }
    uint8_t request[20], response[24];
    size_t size = 0U;
    const size_t sent = edge_fins_node_request((uint8_t)device->industrial.fins_source_node,
                                               request, sizeof(request));
    const edge_io_result exchanged = sent != 0U
        ? edge_acq_exchange(device, request, sent, response, sizeof(response), &size)
        : EDGE_IO_NO_RESPONSE;
    if (exchanged != EDGE_IO_OK)
        return exchanged == EDGE_IO_DEFERRED ? exchanged : EDGE_IO_NO_RESPONSE;
    if (!edge_fins_node_response(response, size, &device->industrial)) {
        edge_acq_debug_request_status(device, "failed", "fins_node_negotiation_failed", true);
        edge_acq_link_close(link);
        return EDGE_IO_OFFLINE;
    }
    link->fins_ready = true;
    link->fins_source_node = device->industrial.fins_source_node;
    link->fins_destination_node = response[23];
    device->industrial_generation = link->generation;
    edge_acq_debug_request_status(device, "success", "", true);
    return EDGE_IO_OK;
}

static edge_io_result s7_handshake_exchange(edge_acquisition_device *device, const char *operation,
                                            const uint8_t *request, size_t request_size,
                                            uint8_t response[EDGE_S7_MAX_FRAME], size_t *size) {
    const edge_io_result result = request_size != 0U
        ? edge_acq_exchange(device, request, request_size, response, EDGE_S7_MAX_FRAME, size)
        : EDGE_IO_NO_RESPONSE;
    if (result == EDGE_IO_OK || result == EDGE_IO_DEFERRED)
        return result;
    edge_acq_log_io_result(device, EDGE_IO_NO_RESPONSE, operation);
    return EDGE_IO_NO_RESPONSE;
}

static edge_io_result s7_invalid_response(edge_acquisition_device *device, const char *operation,
                                          const char *reason, unsigned fault) {
    edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                         (unsigned)device->config->protocol, EDGE_LOCAL_FAULT_PROTOCOL_DECODE, fault);
    edge_acq_debug_request_status(device, "failed", reason, true);
    edge_acq_log_io_result(device, EDGE_IO_PROTOCOL_ERROR, operation);
    return EDGE_IO_PROTOCOL_ERROR;
}

edge_io_result edge_acq_handshake_s7(edge_acquisition_device *device) {
    uint16_t local = 0x0100U;
    uint16_t remote = 0U;
    if (strcmp(device->config->s7_connection_mode, "TSAP") == 0) {
        if (!parse_hex16(device->config->s7_local_tsap, &local) ||
            !parse_hex16(device->config->s7_remote_tsap, &remote))
            return EDGE_IO_PROTOCOL_ERROR;
    } else {
        const uint16_t type = strcmp(device->config->s7_connection_type, "OP") == 0 ? 2U
                              : strcmp(device->config->s7_connection_type, "S7_BASIC") == 0
                                  ? 3U : 1U;
        remote = (uint16_t)((type << 8U) | ((device->config->s7_rack & 7U) << 5U) |
                            (device->config->s7_slot & 31U));
    }
    uint8_t request[EDGE_S7_MAX_FRAME];
    uint8_t response[EDGE_S7_MAX_FRAME];
    size_t response_size = 0U;
    const size_t cotp_size = edge_s7_build_cotp_connect(local, remote, request, sizeof(request));
    const edge_io_result cotp = s7_handshake_exchange(device, "s7-cotp", request, cotp_size,
                                                      response, &response_size);
    if (cotp != EDGE_IO_OK)
        return cotp;
    if (edge_s7_parse_cotp_confirm(response, response_size) != EDGE_S7_OK)
        return s7_invalid_response(device, "s7-cotp", "s7_cotp_invalid", 4U);
    edge_acq_debug_request_status(device, "success", "", true);

    const uint16_t reference = ++device->s7_reference;
    const size_t request_size = edge_s7_build_setup(reference, EDGE_S7_DEFAULT_PDU_LENGTH,
                                                    request, sizeof(request));
    const edge_io_result setup = s7_handshake_exchange(device, "s7-setup", request, request_size,
                                                       response, &response_size);
    if (setup != EDGE_IO_OK)
        return setup;
    if (edge_s7_parse_setup(response, response_size, reference,
                            &device->s7_pdu_length) != EDGE_S7_OK)
        return s7_invalid_response(device, "s7-setup", "s7_setup_invalid", 5U);
    edge_acq_debug_request_status(device, "success", "", true);
    if (!device->s7_handshake_logged) {
        char detail[192];
        edge_acq_device_detail(device, "s7-handshake", detail, sizeof(detail));
        edge_log_write("info", "s7", "s7 handshake succeeded", detail);
        device->s7_handshake_logged = true;
    }
    return EDGE_IO_OK;
}

edge_io_result edge_acq_device_handshake(void *context) {
    edge_acquisition_device *device = context;
    const edge_exchange_ops *ops = device->exchange;
    if (!ops->handshake)
        return EDGE_IO_OK;
    const bool standalone = !device->acquisition_active;
    if (standalone) {
        record_id((uint64_t)edge_realtime_ms(), device->acquisition_id);
        device->acquisition_active = true;
        edge_acq_debug_acquisition_state(device, "running");
    }
    const edge_io_result result = ops->handshake(device);
    if (!ops->log_handshake_stages)
        edge_acq_log_io_result(device, result, "handshake");
    if (standalone) {
        edge_acq_finish_debug_acquisition(device, result);
        device->acquisition_active = false;
    }
    return result;
}
