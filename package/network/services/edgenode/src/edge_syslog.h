#pragma once

#include <syslog.h>

/* Best effort, including when logd is absent or its datagram queue is full. */
void edge_syslog(int priority, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
