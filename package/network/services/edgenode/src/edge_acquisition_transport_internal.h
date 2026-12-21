#pragma once

#include "edge_acquisition_driver.h"

/* Borrow the device's shared link for one exchange. Only a poll timeout on the
 * current read is retryable for S7, not EOF, a short frame or a bad length. */
typedef struct {
    edge_acquisition_device *device;
    bool timed_out;
} edge_acq_stream;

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
