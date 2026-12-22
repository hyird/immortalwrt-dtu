#define _GNU_SOURCE

#include "edge_acquisition_transport_internal.h"
#include "edge_serial.h"
#include "edge_util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/serial.h>
#endif

#define EDGE_TCP_HEARTBEAT_DRAIN_MS 20U

static void close_on_exec(int fd) {
    const int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
        return -1;
    return flags;
}

/* Each partial transfer gets its own wait; EINTR starts the wait over. */
static bool wait_fd(int fd, short events, bool *timed_out) {
    struct pollfd descriptor = {.fd = fd, .events = events};
    int result;
    do {
        result = poll(&descriptor, 1U, EDGE_IO_TIMEOUT_MS);
    } while (result < 0 && errno == EINTR);
    if (timed_out != NULL)
        *timed_out = result == 0;
    return result > 0 && (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0 &&
           (descriptor.revents & events) != 0;
}

static void observe_serial(edge_acquisition_device *device, const char *direction,
                           const uint8_t *data, size_t size) {
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL) {
        const iot_edge_v1_SerialSettings *serial = &device->endpoint->serial;
        edge_acq_serial_observe(device->owner, serial->channel, serial, direction, data, size);
    }
}

static bool command_start_expired(edge_acquisition_device *device) {
    if (!device->command_start_check || device->runtime.southbound_write_started)
        return false;
    const uint64_t now = edge_monotonic_ms();
    if (now != 0U && now < device->command_start_before_monotonic_ms &&
        now < device->mapping_valid_until_monotonic_ms &&
        command_clock_generation_is_current(device->owner, device->platform_id,
                                            device->command_clock_generation))
        return false;
    device->command_start_expired = true;
    return true;
}

bool edge_acq_stream_write_all(edge_acq_stream *stream, const uint8_t *data, size_t size) {
    edge_acquisition_device *device = stream->device;
    const int fd = device->link->fd;
    size_t offset = 0U;
    while (offset < size) {
        if (command_start_expired(device) || edge_acq_serial_paused(device))
            return false;
        if (!wait_fd(fd, POLLOUT, NULL)) {
            (void)command_start_expired(device);
            return false;
        }
        const bool guarded_first_write = device->command_start_check &&
            !device->runtime.southbound_write_started;
        /* This narrows (but cannot atomically close) the check-to-write race. */
        if (guarded_first_write && !command_first_write_is_valid(device))
            return false;
        const ssize_t count = write(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        if (guarded_first_write) {
            device->runtime.southbound_write_started = true;
            if (device->runtime.write_count != 0U) {
                memcpy(device->southbound_command_id,
                       device->runtime.writes[device->runtime.write_head].command_id, 16U);
                device->southbound_command_id_valid = true;
            }
        }
        observe_serial(device, "TX", data + offset, (size_t)count);
        if (!device->debug_request && !device->exchange->redact)
            edge_acq_debug_packet(device, NULL, "TX", data + offset, (size_t)count, true, false);
        offset += (size_t)count;
    }
    return true;
}

bool edge_acq_stream_read_exact(edge_acq_stream *stream, uint8_t *data, size_t size) {
    edge_acquisition_device *device = stream->device;
    const int fd = device->link->fd;
    size_t offset = 0U;
    stream->timed_out = false;
    while (offset < size) {
        if (!wait_fd(fd, POLLIN, &stream->timed_out))
            return false;
        const ssize_t count = read(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        /* Only the complete protocol frame receives a packet ID. */
        observe_serial(device, "RX", data + offset, (size_t)count);
        offset += (size_t)count;
    }
    return true;
}

static bool configure_serial(int fd, const iot_edge_v1_SerialSettings *settings) {
    const speed_t speed = edge_serial_baud_speed(settings->baud_rate);
    if (fd < 0 || speed == (speed_t)0)
        return false;
    struct termios options;
    if (tcgetattr(fd, &options) != 0)
        return false;
    cfmakeraw(&options);
    cfsetispeed(&options, speed);
    cfsetospeed(&options, speed);
    edge_serial_set_framing(&options, settings, 0);
    /* Every exchange already bounds request completion before the scheduler can
     * select another task. On the mt76x8 RS485 UART, tcdrain() can nevertheless
     * wait forever after a silent slave and stall the acquisition worker. Apply
     * the settings immediately; the request path enforces the Modbus quiet gap. */
    if (tcsetattr(fd, TCSANOW, &options) != 0)
        return false;
#if defined(__linux__) && defined(TIOCSRS485)
    struct serial_rs485 mode;
    memset(&mode, 0, sizeof(mode));
    if (settings->rs485)
        mode.flags = SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND;
    (void)ioctl(fd, TIOCSRS485, &mode);
#endif
    (void)tcflush(fd, TCIFLUSH);
    return true;
}

static void wait_serial_quiet(const edge_acquisition_device *device) {
    const iot_edge_v1_SerialSettings *settings = &device->endpoint->serial;
    const uint32_t quiet_us = edge_modbus_rtu_quiet_time_us(
        settings->baud_rate, (uint8_t)settings->data_bits,
        (uint8_t)settings->stop_bits, strcmp(settings->parity, "none") != 0);
    struct timespec remaining = {
        .tv_sec = quiet_us / 1000000U,
        .tv_nsec = (long)(quiet_us % 1000000U) * 1000L,
    };
    while (nanosleep(&remaining, &remaining) != 0 && errno == EINTR) {
    }
}

int edge_acq_open_serial(const iot_edge_v1_SerialSettings *settings) {
    int fd = open(settings->channel, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (!configure_serial(fd, settings)) {
        close(fd);
        return -1;
    }
    return fd;
}

bool edge_acq_prepare_serial_task(edge_acquisition_device *device) {
    return device->endpoint->transport != iot_edge_v1_Transport_TRANSPORT_SERIAL ||
           configure_serial(device->link->fd, &device->endpoint->serial);
}

static bool socket_address(const char *ip, uint32_t port, struct sockaddr_in *address) {
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_port = htons((uint16_t)port);
    return inet_pton(AF_INET, ip, &address->sin_addr) == 1;
}

static bool bind_interface(int fd, const char *name) {
#ifdef SO_BINDTODEVICE
    return name == NULL || name[0] == '\0' ||
           setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, strlen(name) + 1U) == 0;
#else
    (void)fd;
    (void)name;
    return true;
#endif
}

static int open_tcp_client(edge_acquisition_device *device) {
    const iot_edge_v1_EndpointConfig *endpoint = device->endpoint;
    device->last_error[0] = '\0';
    struct sockaddr_in address;
    if (!socket_address(endpoint->ip, endpoint->port, &address)) {
        edge_set_error(device->last_error, sizeof(device->last_error), "invalid endpoint address");
        return -1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        goto system_error;
    close_on_exec(fd);
    if (!bind_interface(fd, endpoint->interface_name))
        goto system_error;
    const int flags = set_nonblocking(fd);
    if (flags < 0)
        goto system_error;
    if (connect(fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        if (errno != EINPROGRESS || !wait_fd(fd, POLLOUT, NULL)) {
            edge_set_error(device->last_error, sizeof(device->last_error),
                           errno == EINPROGRESS ? "connect timeout" : strerror(errno));
            goto failed;
        }
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
            edge_set_error(device->last_error, sizeof(device->last_error),
                           error != 0 ? strerror(error) : strerror(errno));
            goto failed;
        }
    }
    if (fcntl(fd, F_SETFL, flags) != 0)
        goto system_error;
    return fd;

system_error:
    edge_set_error(device->last_error, sizeof(device->last_error), strerror(errno));
failed:
    if (fd >= 0)
        close(fd);
    return -1;
}

static int open_tcp_listener(const iot_edge_v1_EndpointConfig *endpoint) {
    struct sockaddr_in address;
    if (!socket_address(endpoint->ip, endpoint->port, &address))
        return -1;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    close_on_exec(fd);
    if (set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }
    const int enabled = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    if (!bind_interface(fd, endpoint->interface_name) ||
        bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int accept_tcp_client(edge_acquisition_link *link) {
    if (link->listen_fd < 0) {
        link->listen_fd = open_tcp_listener(link->endpoint);
        if (link->listen_fd < 0)
            return -1;
    }
    const int fd = accept(link->listen_fd, NULL, NULL);
    if (fd >= 0)
        close_on_exec(fd);
    return fd;
}

edge_io_result edge_acq_device_connect(void *context) {
    edge_acquisition_device *device = context;
    if (edge_acq_serial_paused(device))
        return EDGE_IO_OFFLINE;
    if (edge_acq_link_is_open(device->link))
        return EDGE_IO_OK;
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
        device->endpoint->interface_name[0] != '\0' && device->link_state_known &&
        !device->link_up) {
        edge_copy_text(device->last_error, sizeof(device->last_error), "network link down");
        return EDGE_IO_OFFLINE;
    }
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL)
        device->link->fd = edge_acq_open_serial(&device->endpoint->serial);
    else if (device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER)
        device->link->fd = accept_tcp_client(device->link);
    else
        device->link->fd = open_tcp_client(device);
    if (!edge_acq_link_is_open(device->link)) {
        edge_acq_log_io_result(device, EDGE_IO_OFFLINE, "connect");
        return EDGE_IO_OFFLINE;
    }
    device->link->fins_ready = false;
    ++device->link->generation;
    /* Passive devices also share this connection path, without an exchange table. */
    if (!device->exchange || !device->exchange->log_handshake_stages)
        edge_acq_log_io_result(device, EDGE_IO_OK, "connect");
    return EDGE_IO_OK;
}

void edge_acq_device_disconnect(void *context) {
    edge_acquisition_device *device = context;
    edge_acq_link_close(device->link);
    if (device->exchange && device->exchange->reset)
        device->exchange->reset(device);
}

static bool tcp_socket_is_broken(int fd) {
    struct pollfd descriptor = {.fd = fd, .events = POLLIN};
    for (;;) {
        const int result = poll(&descriptor, 1U, 0);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0)
            return false;
        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return true;
        if ((descriptor.revents & POLLIN) != 0) {
            uint8_t probe = 0U;
            const ssize_t received = recv(fd, &probe, sizeof(probe),
                                          MSG_PEEK | MSG_DONTWAIT);
            if (received == 0)
                return true;
            if (received < 0 && errno != EINTR && errno != EAGAIN &&
                errno != EWOULDBLOCK)
                return true;
        }
        return false;
    }
}

static edge_io_result drain_heartbeats(edge_acq_stream *stream) {
    edge_acquisition_device *device = stream->device;
    const int fd = device->link->fd;
    const size_t size = device->config->heartbeat_payload.size;
    const uint64_t started = edge_monotonic_ms();
    for (size_t drained = 0U;; ++drained) {
        if (command_start_expired(device))
            return EDGE_IO_COMMAND_START_EXPIRED;
        int available = 0;
        if (ioctl(fd, FIONREAD, &available) != 0 || available < (int)size)
            return EDGE_IO_OK;
        uint8_t heartbeat[sizeof(device->config->heartbeat_payload.bytes)];
        const ssize_t peeked = recv(fd, heartbeat, size, MSG_PEEK | MSG_DONTWAIT);
        if (peeked != (ssize_t)size ||
            memcmp(heartbeat, device->config->heartbeat_payload.bytes, size) != 0)
            return EDGE_IO_OK;
        /* Defer only if a complete heartbeat still heads the stream. Leave it
         * queued for the next turn; it must never look like a response. */
        if (drained >= EDGE_TCP_HEARTBEAT_DRAIN_FRAMES ||
            edge_monotonic_ms() - started >= EDGE_TCP_HEARTBEAT_DRAIN_MS)
            return EDGE_IO_DEFERRED;
        if (!edge_acq_stream_read_exact(stream, heartbeat, size))
            return EDGE_IO_OK;
    }
}

edge_io_result edge_acq_stream_prepare(edge_acq_stream *stream) {
    edge_acquisition_device *device = stream->device;
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
        tcp_socket_is_broken(device->link->fd)) {
        edge_acq_link_close(device->link);
        edge_copy_text(device->last_error, sizeof(device->last_error),
                       "TCP peer disconnected before request");
        return EDGE_IO_OFFLINE;
    }
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL) {
        (void)tcflush(device->link->fd, TCIFLUSH);
        wait_serial_quiet(device);
    } else if (device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
               device->config->heartbeat_payload.size != 0U) {
        return drain_heartbeats(stream);
    }
    return EDGE_IO_OK;
}
