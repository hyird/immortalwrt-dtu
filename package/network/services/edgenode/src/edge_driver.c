#include "edge_acquisition_driver.h"
#include "edge_acquisition_exchange.h"
#include "edge_util.h"

bool edge_driver_stream_connected(const edge_acquisition_device *device) {
    return device->link->fd >= 0;
}

static bool poll_init(edge_acquisition_device *devices, size_t index, uint64_t now,
                      char *error, size_t capacity) {
    edge_acquisition_device *device = &devices[index];
    const iot_edge_v1_DeviceConfig *config = device->config;
    const edge_acq_protocol_descriptor *info = edge_acq_protocol_info(config->protocol);
    if ((info->capabilities & EDGE_CAP_CLIENT_ONLY) &&
        (device->endpoint->transport != iot_edge_v1_Transport_TRANSPORT_ETHERNET ||
         device->endpoint->mode != iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT)) {
        edge_set_error(error, capacity, "S7 requires TCP Client endpoint");
        return false;
    }
    for (size_t i = 0; i < index; ++i) {
        if (devices[i].link == device->link && devices[i].driver != device->driver) {
            edge_set_error(error, capacity, "SL651 cannot share a physical stream with a polling protocol");
            return false;
        }
    }
    if (!edge_device_runtime_init(&device->runtime, info->device_protocol,
                                  device->platform_id, config->device_id.bytes,
                                  config->io_interval_ms, config->report_interval_sec,
                                  now, &edge_acq_driver, device)) {
        edge_set_error(error, capacity, "device runtime initialization failed");
        return false;
    }
    return true;
}

static void poll_reset(edge_acquisition_device *device) {
    edge_device_runtime_close(&device->runtime);
}

static bool poll_pending(const edge_acquisition_device *device, bool taking_port) {
    (void)taking_port;
    return device->runtime.write_count != 0;
}

static edge_io_result poll_tick(edge_acquisition_device *device, uint64_t now) {
    return edge_device_runtime_tick(&device->runtime, now, edge_realtime_ms());
}

static bool poll_submit(edge_acquisition *acquisition, edge_acquisition_device *device,
                        const edge_acq_command *input, char *error, size_t capacity) {
    (void)acquisition;
    if (!edge_device_runtime_enqueue_write(&device->runtime, input->write)) {
        edge_set_error(error, capacity, "device write queue is full");
        return false;
    }
    return true;
}

static const edge_driver_ops edge_poll_driver = {
    .init = poll_init, .destroy = poll_reset, .reset = poll_reset,
    .connected = edge_driver_stream_connected, .pending = poll_pending,
    .tick = poll_tick, .prepare = edge_acq_build_write_command, .submit = poll_submit,
};

const edge_acq_protocol_descriptor *edge_driver_bind(edge_acquisition_device *device) {
    const edge_acq_protocol_descriptor *info = edge_acq_protocol_info(device->config->protocol);
    if (!info)
        return NULL;
    switch (info->device_protocol) {
#define BIND(id, name, log, point, model, codec, caps) \
    case EDGE_DEVICE_##id: \
        device->driver = &edge_##model##_driver; \
        device->exchange = codec; \
        break;
        EDGE_PROTOCOLS(BIND)
#undef BIND
    }
    return info;
}
