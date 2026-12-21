#define _GNU_SOURCE

#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_util.h"

#include <stdlib.h>
#include <string.h>

static bool debug_packets_enabled(const edge_acquisition_device *device) {
    return automatic_debug_enabled(device) &&
           (device->endpoint->debug_enabled || device->config->debug_enabled) &&
           device->owner->debug != NULL;
}

/* Fill the caller's zeroed packet in place. A request uses the device's
 * configured endpoint ID; observations use the active endpoint. */
static void init_packet(iot_edge_v1_RawPacket *packet, const edge_acquisition_device *device,
                        const uint8_t endpoint_id[16], const char *direction,
                        const uint8_t *packet_id, bool identified) {
    packet->debug = true;
    packet->acquisition_id.size = 16U;
    memcpy(packet->acquisition_id.bytes, device->acquisition_id, 16U);
    packet->observed_at_ms = edge_realtime_ms();
    packet->packet_id.size = 16U;
    if (packet_id != NULL)
        memcpy(packet->packet_id.bytes, packet_id, 16U);
    else
        record_id((uint64_t)packet->observed_at_ms, packet->packet_id.bytes);
    packet->endpoint_id.size = 16U;
    memcpy(packet->endpoint_id.bytes, endpoint_id, 16U);
    if (identified) {
        packet->device_id.size = 16U;
        memcpy(packet->device_id.bytes, device->config->device_id.bytes, 16U);
    }
    edge_copy_text(packet->direction, sizeof(packet->direction), direction);
}

static void emit_packet(edge_acquisition_device *device, const iot_edge_v1_RawPacket *packet) {
    device->owner->debug(device->owner->callback_context, device->platform_id, packet);
}

static void emit_acquisition_state(edge_acquisition_device *device, const char *state) {
    iot_edge_v1_RawPacket packet = iot_edge_v1_RawPacket_init_zero;
    init_packet(&packet, device, device->endpoint->endpoint_id.bytes, "RX", NULL, true);
    edge_copy_text(packet.acquisition_state, sizeof(packet.acquisition_state), state);
    emit_packet(device, &packet);
}

void edge_acq_debug_acquisition_state(edge_acquisition_device *device, const char *state) {
    if (debug_packets_enabled(device))
        emit_acquisition_state(device, state);
}

void edge_acq_finish_debug_acquisition(edge_acquisition_device *device, edge_io_result result) {
    if (!debug_packets_enabled(device))
        return;
    if (result == EDGE_IO_OK || result == EDGE_IO_DEFERRED) {
        emit_acquisition_state(device, result == EDGE_IO_OK ? "success" : "deferred");
        return;
    }
    for (size_t index = 0U; index < device->point_count; ++index) {
        if (device->points[index].valid) {
            emit_acquisition_state(device, "partial");
            return;
        }
    }
    emit_acquisition_state(device, "failed");
}

static const uint8_t *reply_id(const edge_acquisition_device *device, const char *direction) {
    if (device->debug_request && !strcmp(direction, "RX"))
        return device->debug_request->packet_id.bytes;
    if (device->config->protocol == iot_edge_v1_Protocol_PROTOCOL_SL651 &&
        !strcmp(direction, "TX") && memcmp(device->received_packet_id, (const uint8_t[16]){0}, 16U))
        return device->received_packet_id;
    return NULL;
}

void edge_acq_debug_packet(edge_acquisition_device *device, const uint8_t id[16],
                           const char *direction, const uint8_t *data,
                           size_t size, bool identified, bool device_only) {
    if (!debug_packets_enabled(device) || !data || !size)
        return;
    uint8_t generated[16];
    if (!id) {
        record_id((uint64_t)edge_realtime_ms(), generated);
        id = generated;
    }
    const char *status = !strcmp(direction, "TX") ? "sent" : "received";
    for (size_t offset = 0U; offset < size;) {
        iot_edge_v1_RawPacket packet = iot_edge_v1_RawPacket_init_zero;
        init_packet(&packet, device, device->endpoint->endpoint_id.bytes, direction, id, identified);
        packet.device_only = device_only;
        packet.payload_offset = (uint32_t)offset;
        const uint8_t *reply = reply_id(device, direction);
        if (reply) {
            packet.reply_to_packet_id.size = 16U;
            memcpy(packet.reply_to_packet_id.bytes, reply, 16U);
        }
        edge_copy_text(packet.status, sizeof(packet.status), status);
        const size_t capacity = sizeof(packet.payload.bytes);
        const size_t part = size - offset > capacity ? capacity : size - offset;
        packet.payload.size = (pb_size_t)part;
        memcpy(packet.payload.bytes, data + offset, part);
        emit_packet(device, &packet);
        offset += part;
    }
}

void edge_acq_debug_request_status(edge_acquisition_device *device, const char *status,
                                   const char *reason, bool finished) {
    iot_edge_v1_RawPacket *packet = device->debug_request;
    if (!packet)
        return;
    edge_copy_text(packet->status, sizeof(packet->status), status);
    edge_copy_text(packet->reason, sizeof(packet->reason), reason ? reason : "");
    if (device->owner->debug)
        emit_packet(device, packet);
    if (finished) {
        free(packet);
        device->debug_request = NULL;
    }
}

void edge_acq_debug_request_begin(edge_acquisition_device *device,
                                  const uint8_t *request, size_t size) {
    edge_acq_debug_request_status(device, "failed", "request_replaced", true);
    if (!debug_packets_enabled(device) || !size || size > sizeof(device->debug_request->payload.bytes))
        return;
    iot_edge_v1_RawPacket *packet = calloc(1, sizeof(*packet));
    if (!packet)
        return;
    device->debug_request = packet;
    init_packet(packet, device, device->config->endpoint_id.bytes, "TX", NULL, true);
    packet->payload.size = (pb_size_t)size;
    memcpy(packet->payload.bytes, request, size);
    edge_acq_debug_request_status(device, "sending", "", false);
}

/* Share the decoded value with debug before history policy or outbox work. */
void edge_acq_publish_debug_value(edge_acquisition_device *device, const uint8_t packet_id[16],
                                  const iot_edge_v1_TelemetryValue *value) {
    if (!debug_packets_enabled(device))
        return;
    iot_edge_v1_RawPacket packet = iot_edge_v1_RawPacket_init_zero;
    init_packet(&packet, device, device->endpoint->endpoint_id.bytes, "RX", packet_id, true);
    edge_copy_text(packet.status, sizeof(packet.status), "received");
    packet.has_parsed_value = true;
    packet.parsed_value = *value;
    emit_packet(device, &packet);
}
