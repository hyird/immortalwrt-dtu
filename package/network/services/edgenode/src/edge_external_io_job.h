#pragma once

#include "edge_external_io.h"

#include <sys/types.h>

/* Includes the unbounded libubus greeting and lookup as well as the 1 s RPC. */
#define EDGE_EXTERNAL_IO_DEADLINE_MS 1500U

typedef struct {
    pid_t pid;
    int fd;
    uint64_t deadline_ms;
} edge_external_io_job;

typedef struct {
    edge_external_io_snapshot snapshot;
    bool success, started, actual;
} edge_external_io_reply;

/* NULL channel reads a snapshot. Collect on SIGCHLD; expiry never waits for
 * the child. Keep ownership until collected, even after a timeout. */
bool edge_external_io_start(edge_external_io_job *job, const char *socket_path,
                            const char *channel, bool value,
                            edge_external_io_permit_write permit, void *context);
bool edge_external_io_watch_start(edge_external_io_job *job, const char *socket_path);
bool edge_external_io_collect(edge_external_io_job *job, edge_external_io_reply *reply);
void edge_external_io_cancel(edge_external_io_job *job);
