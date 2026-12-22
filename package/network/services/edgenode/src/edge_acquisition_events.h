#pragma once

#include "edge_acquisition_internal.h"
#include "edge_external_io_job.h"

#include <poll.h>
#include <time.h>

static inline uint64_t edge_acq_now_us(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000000U + (uint64_t)now.tv_nsec / 1000U;
}

/* Only the owner session registers interest in a shared passive stream. */
uint64_t edge_acq_sl651_deadline(const edge_acquisition_device *device);
short edge_acq_sl651_events(const edge_acquisition_device *device);
void edge_acq_sl651_ready(edge_acquisition_device *device, short revents, uint64_t now);
void edge_acq_serial_ready(edge_acquisition *acquisition, size_t index, short revents);

/* Keep a connecting socket private until SO_ERROR confirms the connection. */
void edge_acq_passive_open(edge_acquisition_device *device, int *connecting);
void edge_acq_passive_connected(edge_acquisition_device *device, int fd);

/* A codec retains ownership of the active stream while the dispatcher services
 * other channels. A negative fd requests just the RTU inter-frame deadline. */
int edge_acq_dispatch_stream(edge_acquisition *acquisition, int fd, short events,
                             uint64_t deadline_us);

struct edge_acq_local_job {
    edge_external_io_job bus, watch;
    struct edge_acq_output *head, *tail;
    bool writing, advertised, sampling;
};

uint64_t edge_acq_local_deadline(const edge_acquisition *acquisition);
uint64_t edge_acq_local_interest(edge_acquisition *acquisition, struct pollfd *fd, uint64_t now);
void edge_acq_local_ready(edge_acquisition *acquisition, uint64_t now);
void edge_acq_local_exited(edge_acquisition *acquisition);
void edge_acq_local_stop(edge_acquisition *acquisition);
