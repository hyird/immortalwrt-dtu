#pragma once

#include "edge_acquisition_driver.h"
#include "edge_acquisition_exchange.h"

#include <string.h>

/* Borrow the device's shared link for one exchange. Only a response deadline
 * is retryable for S7, not EOF, a short frame or a bad length. */
typedef struct edge_acq_stream {
    edge_acquisition_device *device;
    const uint8_t *request;
    size_t request_size;
    bool timed_out;
    uint64_t deadline_us;
} edge_acq_stream;

static inline edge_modbus_transport edge_acq_modbus_transport(const edge_acquisition_device *device) {
    return strcmp(device->config->modbus_mode, "RTU") == 0 ? EDGE_MODBUS_RTU : EDGE_MODBUS_TCP;
}

edge_io_result edge_acq_receive_modbus(edge_acq_stream *stream, uint8_t *frame,
                                       size_t capacity, size_t *size);
edge_io_result edge_acq_receive_s7(edge_acq_stream *stream, uint8_t *frame,
                                   size_t capacity, size_t *size);
edge_io_result edge_acq_receive_industrial(edge_acq_stream *stream, uint8_t *frame,
                                           size_t capacity, size_t *size);
edge_io_result edge_acq_receive_dlt645(edge_acq_stream *stream, uint8_t *frame,
                                       size_t capacity, size_t *size);
edge_io_result edge_acq_handshake_fins(edge_acquisition_device *device);
edge_io_result edge_acq_handshake_s7(edge_acquisition_device *device);

edge_io_result edge_acq_stream_prepare(edge_acq_stream *stream);
bool edge_acq_stream_write_all(edge_acq_stream *stream, const uint8_t *data, size_t size);
bool edge_acq_stream_read_exact(edge_acq_stream *stream, uint8_t *data, size_t size);

static inline bool edge_acq_link_is_open(const edge_acquisition_link *link) {
    return link->fd >= 0;
}

static inline void edge_acq_link_close(edge_acquisition_link *link) {
    close_fd(&link->fd);
}

void edge_acq_device_detail(const edge_acquisition_device *device, const char *operation,
                            char *detail, size_t size);
