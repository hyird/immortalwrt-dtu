#define _GNU_SOURCE

#include "edge_acquisition_transport_internal.h"
#include "edge_acquisition_events.h"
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

static uint64_t wire_time_us(const edge_acquisition_device *device, size_t bytes) {
    if (device->endpoint->transport != iot_edge_v1_Transport_TRANSPORT_SERIAL)
        return 0;
    const iot_edge_v1_SerialSettings *settings = &device->endpoint->serial;
    const unsigned bits = 1U + settings->data_bits + settings->stop_bits +
        (strcmp(settings->parity, "none") != 0);
    return ((uint64_t)bytes * bits * 1000000U + settings->baud_rate - 1U) / settings->baud_rate;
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
    const bool serial = device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL;
    const uint64_t deadline = edge_acq_now_us() + EDGE_IO_TIMEOUT_MS * 1000U + wire_time_us(device, size);
    size_t offset = 0U;
    while (offset < size) {
        if (command_start_expired(device) || edge_acq_serial_paused(device))
            return false;
        const bool guarded_first_write = device->command_start_check &&
            !device->runtime.southbound_write_started;
        /* This narrows (but cannot atomically close) the check-to-write race. */
        if (guarded_first_write && !command_first_write_is_valid(device))
            return false;
        const ssize_t count = serial
            ? write(fd, data + offset, size - offset)
            : send(fd, data + offset, size - offset, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            uint64_t until = deadline;
            if (guarded_first_write) {
                if (device->command_start_before_monotonic_ms < until / 1000U)
                    until = device->command_start_before_monotonic_ms * 1000U;
                if (device->mapping_valid_until_monotonic_ms < until / 1000U)
                    until = device->mapping_valid_until_monotonic_ms * 1000U;
            }
            if (edge_acq_dispatch_stream(device->owner, fd, POLLOUT, until) > 0)
                continue;
            (void)command_start_expired(device);
            return false;
        }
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
    const bool serial = device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL;
    size_t offset = 0U;
    stream->timed_out = false;
    /* Charge one response timeout per exchange, not per byte. A slow UART
     * additionally needs the actual wire time of the requested frame. */
    if (!stream->deadline_us)
        stream->deadline_us = edge_acq_now_us() + EDGE_IO_TIMEOUT_MS * 1000U +
                              wire_time_us(device, stream->request_size);
    stream->deadline_us += wire_time_us(device, size);
    while (offset < size) {
        const ssize_t count = serial ? read(fd, data + offset, size - offset) :
            recv(fd, data + offset, size - offset, MSG_DONTWAIT);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            const int ready = edge_acq_dispatch_stream(device->owner, fd, POLLIN, stream->deadline_us);
            if (ready > 0) continue;
            stream->timed_out = ready == 0;
            return false;
        }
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
    edge_serial_set_framing(&options, settings, 1);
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

static bool serial_quiet(const edge_acquisition_device *device) {
    const iot_edge_v1_SerialSettings *settings = &device->endpoint->serial;
    const uint32_t quiet_us = edge_modbus_rtu_quiet_time_us(
        settings->baud_rate, (uint8_t)settings->data_bits,
        (uint8_t)settings->stop_bits, strcmp(settings->parity, "none") != 0);
    return edge_acq_dispatch_stream(device->owner, -1, 0, edge_acq_now_us() + quiet_us) == 0;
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

static int open_tcp_client(edge_acquisition_device *device, int *connecting) {
    const iot_edge_v1_EndpointConfig *endpoint = device->endpoint;
    device->last_error[0] = '\0';
    struct sockaddr_in address;
    if (!socket_address(endpoint->ip, endpoint->port, &address)) {
        edge_set_error(device->last_error, sizeof(device->last_error), "invalid endpoint address");
        return -1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd >= 0 && bind_interface(fd, endpoint->interface_name)) {
        if (connect(fd, (const struct sockaddr *)&address, sizeof(address)) == 0)
            return fd;
        if (errno == EINPROGRESS) {
            *connecting = fd;
            return -1;
        }
    }
    edge_set_error(device->last_error, sizeof(device->last_error), strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

static int finish_connect(edge_acquisition_device *device, int fd) {
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && !error)
        return fd;
    edge_set_error(device->last_error, sizeof(device->last_error), strerror(error ? error : errno));
    close(fd);
    return -1;
}

static int open_tcp_listener(const iot_edge_v1_EndpointConfig *endpoint) {
    struct sockaddr_in address;
    if (!socket_address(endpoint->ip, endpoint->port, &address))
        return -1;
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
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
    const int fd = accept4(link->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    /* A still-readable listener under fd/memory pressure otherwise wakes
     * forever without accepting anything. Recreate it on the retry deadline. */
    if (fd < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
        errno != ECONNABORTED)
        close_fd(&link->listen_fd);
    return fd;
}

static int open_endpoint(edge_acquisition_device *device, int *connecting) {
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_ETHERNET &&
        device->endpoint->interface_name[0] != '\0' && device->link_state_known &&
        !device->link_up) {
        edge_copy_text(device->last_error, sizeof(device->last_error), "network link down");
        return -1;
    }
    if (device->endpoint->transport == iot_edge_v1_Transport_TRANSPORT_SERIAL)
        return edge_acq_open_serial(&device->endpoint->serial);
    if (device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER)
        return accept_tcp_client(device->link);
    return open_tcp_client(device, connecting);
}

static edge_io_result attach_endpoint(edge_acquisition_device *device, int fd) {
    if (fd < 0) {
        edge_acq_log_io_result(device, EDGE_IO_OFFLINE, "connect");
        return EDGE_IO_OFFLINE;
    }
    device->link->fd = fd;
    device->link->fins_ready = false;
    ++device->link->generation;
    /* Passive devices also share this connection path, without an exchange table. */
    if (!device->exchange || !device->exchange->log_handshake_stages)
        edge_acq_log_io_result(device, EDGE_IO_OK, "connect");
    return EDGE_IO_OK;
}

void edge_acq_passive_open(edge_acquisition_device *device, int *connecting) {
    if (device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
        device->link->listen_fd < 0) {
        device->link->listen_fd = open_tcp_listener(device->link->endpoint);
        if (device->link->listen_fd < 0)
            edge_acq_log_io_result(device, EDGE_IO_OFFLINE, "connect");
        return;
    }
    const int fd = open_endpoint(device, connecting);
    if (*connecting < 0 && (fd >= 0 || device->link->listen_fd < 0))
        (void)attach_endpoint(device, fd);
}

void edge_acq_passive_connected(edge_acquisition_device *device, int fd) {
    (void)attach_endpoint(device, finish_connect(device, fd));
}

edge_io_result edge_acq_device_connect(void *context) {
    edge_acquisition_device *device = context;
    if (edge_acq_serial_paused(device))
        return EDGE_IO_OFFLINE;
    if (edge_acq_link_is_open(device->link))
        return EDGE_IO_OK;
    int connecting = -1;
    int fd = open_endpoint(device, &connecting);
    if (connecting >= 0) {
        const uint64_t deadline = edge_acq_now_us() + EDGE_IO_TIMEOUT_MS * 1000U;
        if (edge_acq_dispatch_stream(device->owner, connecting, POLLOUT, deadline) > 0)
            fd = finish_connect(device, connecting);
        else {
            edge_set_error(device->last_error, sizeof(device->last_error), "connect failed or timed out");
            close(connecting);
        }
    }
    return attach_endpoint(device, fd);
}

void edge_acq_device_disconnect(void *context) {
    edge_acquisition_device *device = context;
    edge_acq_link_close(device->link);
    if (device->exchange && device->exchange->reset)
        device->exchange->reset(device);
}

static bool tcp_socket_is_broken(int fd) {
    uint8_t byte;
    const ssize_t n = recv(fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

static edge_io_result drain_heartbeats(edge_acq_stream *stream) {
    edge_acquisition_device *device = stream->device;
    const int fd = device->link->fd;
    const size_t size = device->config->heartbeat_payload.size;
    const uint64_t started = edge_monotonic_ms();
    for (size_t drained = 0U;; ++drained) {
        if (command_start_expired(device))
            return EDGE_IO_COMMAND_START_EXPIRED;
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
        if (recv(fd, heartbeat, size, MSG_DONTWAIT) != (ssize_t)size) {
            edge_acq_link_close(device->link);
            return EDGE_IO_OFFLINE;
        }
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
        if (!serial_quiet(device))
            return EDGE_IO_OFFLINE;
    } else if (device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER &&
               device->config->heartbeat_payload.size != 0U) {
        return drain_heartbeats(stream);
    }
    return EDGE_IO_OK;
}
