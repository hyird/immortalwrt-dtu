#pragma once

#include "edge.pb.h"
#include "edge_util.h"

#ifndef _WIN32
static inline bool edge_serial_settings_valid(const iot_edge_v1_SerialSettings *settings) {
    return edge_serial_baud_speed(settings->baud_rate) != 0 &&
           settings->data_bits >= 5U && settings->data_bits <= 8U &&
           (settings->stop_bits == 1U || settings->stop_bits == 2U) &&
           (!strcmp(settings->parity, "none") || !strcmp(settings->parity, "even") ||
            !strcmp(settings->parity, "odd"));
}

/* Apply to raw termios. Speed errors, flow control and RS485 policy belong
 * to the caller: a shared acquisition port differs from an exclusive DTU. */
static inline void edge_serial_set_framing(struct termios *options,
                                           const iot_edge_v1_SerialSettings *settings,
                                           cc_t min_bytes) {
    options->c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB);
    options->c_cflag |= CLOCAL | CREAD;
    options->c_cflag |= settings->data_bits == 5U ? CS5
                        : settings->data_bits == 6U ? CS6
                        : settings->data_bits == 7U ? CS7 : CS8;
    if (!strcmp(settings->parity, "even"))
        options->c_cflag |= PARENB;
    else if (!strcmp(settings->parity, "odd"))
        options->c_cflag |= PARENB | PARODD;
    if (settings->stop_bits == 2U)
        options->c_cflag |= CSTOPB;
    options->c_cc[VMIN] = min_bytes;
    options->c_cc[VTIME] = 0;
}
#endif
