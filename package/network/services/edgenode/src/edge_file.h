#pragma once

#include <stdbool.h>
#include <stdio.h>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include "edge_util.h"
#endif

static inline void edge_file_unlink(const char *path) {
#ifdef _WIN32
    (void)_unlink(path);
#else
    (void)unlink(path);
#endif
}

/* Consume a staged sibling, never the destination. Directory durability and
 * rollback (when required) belong to the transaction that owns the paths. */
static inline bool edge_file_publish(const char *path, const char *temporary, bool ready) {
    if (ready && rename(temporary, path) == 0)
        return true;
    edge_file_unlink(temporary);
    return false;
}

/* Always close the stream. For transient files fclose alone flushes stdio. */
static inline bool edge_file_finish_stream(const char *path, const char *temporary,
                                           FILE *output, bool written, bool sync_data) {
    if (written && sync_data) {
#ifdef _WIN32
        written = fflush(output) == 0 && _commit(_fileno(output)) == 0;
#else
        written = fflush(output) == 0 && fsync(fileno(output)) == 0;
#endif
    }
    const bool closed = fclose(output) == 0;
    return edge_file_publish(path, temporary, written && closed);
}

#ifndef _WIN32
static inline bool edge_file_pid_path(char *temporary, size_t capacity, const char *path) {
    const int n = snprintf(temporary, capacity, "%s.tmp.%ld", path, (long)getpid());
    return n > 0 && (size_t)n < capacity;
}

/* Consume fd even after an interrupted write or failed sync. */
static inline bool edge_file_seal(int fd, bool written) {
    const bool synced = written && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    return synced && closed;
}

static inline bool edge_file_write_atomic(const char *path, const char *temporary,
                                          const void *data, size_t size, bool durable) {
    const int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const bool written = edge_write_all(fd, data, size);
    const bool sealed = durable ? edge_file_seal(fd, written) : close(fd) == 0 && written;
    return edge_file_publish(path, temporary, sealed);
}
#endif
