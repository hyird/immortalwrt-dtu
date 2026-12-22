#define _GNU_SOURCE
#include "edge_dtu.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/serial.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "edge_process.h"
#include "edge_serial.h"
#include "edge_util.h"

#ifndef EDGE_DTU_RESOLVE_TIMEOUT_MS
#define EDGE_DTU_RESOLVE_TIMEOUT_MS 10000U
#endif

typedef struct { uint8_t *bytes; size_t offset, size, capacity; } dtu_queue;
typedef struct {
    int fd;
    bool connecting;
    uint64_t retry_at, deadline;
    uint32_t backoff;
    dtu_queue queue;
} dtu_peer;

typedef struct {
    dtu_peer *peer;
    const char *host;
    uint32_t port;
    bool listener;
    pid_t resolver;
    int addresses;
} dtu_target;

typedef union {
    struct sockaddr address;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} dtu_address;

static void close_peer(dtu_peer *peer) {
    if (peer->fd >= 0) close(peer->fd);
    peer->fd = -1;
    peer->connecting = false;
}

static void retry_connection(dtu_peer *peer) {
    /* Unsent data accumulated while offline survives the entire dial cycle. */
    peer->backoff = peer->backoff ? peer->backoff * 2U : 1000U;
    if (peer->backoff > 30000U) peer->backoff = 30000U;
    peer->retry_at = edge_monotonic_ms() + peer->backoff;
}

static void disconnect_peer(dtu_peer *peer) {
    close_peer(peer);
    peer->queue.size = peer->queue.offset = 0;
    retry_connection(peer);
}

static bool enqueue(dtu_queue *queue, const uint8_t *bytes, size_t size) {
    if (size > queue->capacity - queue->size) return false;
    if (queue->offset + queue->size + size > queue->capacity) {
        memmove(queue->bytes, queue->bytes + queue->offset, queue->size);
        queue->offset = 0;
    }
    memcpy(queue->bytes + queue->offset + queue->size, bytes, size);
    queue->size += size;
    return true;
}

static void trace(const iot_edge_v1_DtuConfig *config, iot_edge_v1_DtuStatus *status,
                  const char *direction, size_t slot, const uint8_t *bytes, size_t size) {
    if (!config->debug_enabled) return;
    const uint64_t now = edge_monotonic_ms();
    uint64_t sequence = status->traces_count ? status->traces[status->traces_count - 1].sequence : 0;
    if (status->traces_count && now - status->traces[0].monotonic_ms >= 1000) status->traces_count = 0;
    if (status->traces_count >= 8) { ++status->omitted_traces; return; }
    iot_edge_v1_DtuTrace *entry = &status->traces[status->traces_count++];
    *entry = (iot_edge_v1_DtuTrace)iot_edge_v1_DtuTrace_init_zero;
    entry->sequence = sequence + 1;
    entry->monotonic_ms = now;
    snprintf(entry->direction, sizeof(entry->direction), "%s", direction);
    entry->client_slot = (uint32_t)slot;
    entry->total_bytes = (uint32_t)size;
    entry->payload.size = (pb_size_t)(size > sizeof(entry->payload.bytes) ? sizeof(entry->payload.bytes) : size);
    memcpy(entry->payload.bytes, bytes, entry->payload.size);
}

static bool flush(dtu_peer *peer, bool serial, uint64_t *counter,
                  const iot_edge_v1_DtuConfig *config, iot_edge_v1_DtuStatus *status, size_t slot, size_t limit) {
    dtu_queue *queue = &peer->queue;
    const size_t requested = queue->size < limit ? queue->size : limit;
    ssize_t size = serial ? write(peer->fd, queue->bytes + queue->offset, requested)
                         : send(peer->fd, queue->bytes + queue->offset, requested, MSG_NOSIGNAL);
    if (size < 0) return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
    if (size == 0) return false;
    trace(config, status, slot ? "south-tx" : "north-tx", slot,
        queue->bytes + queue->offset, (size_t)size);
    queue->offset += (size_t)size;
    queue->size -= (size_t)size;
    *counter += (uint64_t)size;
    if (!queue->size) queue->offset = 0;
    return true;
}

static void keepalive(int fd) {
    int on = 1, idle = 60, interval = 10, count = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

static void discard_addresses(dtu_target *target) {
    if (target->addresses >= 0) close(target->addresses);
    target->addresses = -1;
}

/* A resolver owns no relay or acquisition descriptors. Its nonblocking pipe
 * holds the ordered candidates until a connect succeeds or the list runs out. */
static void resolve(const dtu_target *target, int fd) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                             .ai_flags = AI_NUMERICSERV | (target->listener ? AI_PASSIVE : 0)};
    struct addrinfo *addresses = NULL;
    char service[11];
    snprintf(service, sizeof(service), "%u", target->port);
    if (getaddrinfo(target->host[0] ? target->host : NULL, service, &hints, &addresses)) return;
    for (const struct addrinfo *a = addresses; a; a = a->ai_next) {
        dtu_address candidate = {0};
        if ((a->ai_family != AF_INET && a->ai_family != AF_INET6) ||
            a->ai_addrlen > sizeof(candidate)) continue;
        memcpy(&candidate, a->ai_addr, a->ai_addrlen);
        if (write(fd, &candidate, sizeof(candidate)) == (ssize_t)sizeof(candidate)) continue;
        /* musl's entire answer fits in one page. Grow only for larger host
         * resolver lists, never wait on a pipe that the parent has yet to read. */
        if (errno != EAGAIN) break;
        const int bytes = fcntl(fd, F_GETPIPE_SZ);
        if (bytes <= 0 || bytes > INT_MAX / 2 || fcntl(fd, F_SETPIPE_SZ, bytes * 2) < 0 ||
            write(fd, &candidate, sizeof(candidate)) != (ssize_t)sizeof(candidate)) break;
    }
    freeaddrinfo(addresses);
}

static bool start_resolver(dtu_target *target, uint64_t now) {
    int fds[2];
    if (pipe2(fds, O_NONBLOCK | O_CLOEXEC)) return false;
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid == 0) {
        if (!edge_process_bind_parent(parent, SIGKILL, "edge-dtu-dns")) _exit(1);
        edge_process_reset_signals();
        edge_process_close_inherited_fds(fds[1]);
        resolve(target, fds[1]);
        _exit(0);
    }
    close(fds[1]);
    if (pid < 0) {
        close(fds[0]);
        return false;
    }
    target->addresses = fds[0];
    target->resolver = pid;
    target->peer->deadline = now + EDGE_DTU_RESOLVE_TIMEOUT_MS;
    return true;
}

static bool try_address(dtu_target *target, const dtu_address *candidate) {
    const int family = candidate->address.sa_family;
    const socklen_t length = family == AF_INET ? sizeof(candidate->v4) : sizeof(candidate->v6);
    const int fd = socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    if (target->listener) {
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        if (bind(fd, &candidate->address, length) || listen(fd, EDGE_DTU_MAX_CLIENTS)) {
            close(fd);
            return false;
        }
        discard_addresses(target);
    } else {
        keepalive(fd);
        if (connect(fd, &candidate->address, length) && errno != EINPROGRESS) {
            close(fd);
            return false;
        }
        target->peer->connecting = true;
        target->peer->deadline = edge_monotonic_ms() + 10000U;
    }
    target->peer->fd = fd;
    return true;
}

static void next_address(dtu_target *target) {
    dtu_address candidate;
    close_peer(target->peer);
    while (target->addresses >= 0 &&
           read(target->addresses, &candidate, sizeof(candidate)) == (ssize_t)sizeof(candidate)) {
        if (try_address(target, &candidate)) return;
    }
    discard_addresses(target);
    if (target->listener) target->peer->retry_at = edge_monotonic_ms() + 3000U;
    else retry_connection(target->peer);
}

static void start_target(dtu_target *target, uint64_t now) {
    dtu_address candidate = {0};
    if (inet_pton(AF_INET, target->host, &candidate.v4.sin_addr) == 1) {
        candidate.v4.sin_family = AF_INET;
        candidate.v4.sin_port = htons((uint16_t)target->port);
    } else if (inet_pton(AF_INET6, target->host, &candidate.v6.sin6_addr) == 1) {
        candidate.v6.sin6_family = AF_INET6;
        candidate.v6.sin6_port = htons((uint16_t)target->port);
    } else {
        if (!start_resolver(target, now)) next_address(target);
        return;
    }
    if (!try_address(target, &candidate)) next_address(target);
}

static void earlier(uint64_t *next, uint64_t deadline) {
    if (deadline < *next) *next = deadline;
}

static void prepare_target(dtu_target *target, uint64_t now, uint64_t *next) {
    dtu_peer *peer = target->peer;
    if (target->resolver) {
        if (now >= peer->deadline) {
            /* Do not reuse the slot until SIGCHLD confirms this worker exited. */
            kill(target->resolver, SIGKILL);
            discard_addresses(target);
            peer->deadline = UINT64_MAX;
        }
    } else if (peer->connecting && now >= peer->deadline) {
        next_address(target);
    } else if (peer->fd < 0 && now >= peer->retry_at) {
        start_target(target, now);
    }
    if (target->resolver || peer->connecting) earlier(next, peer->deadline);
    else if (peer->fd < 0) earlier(next, peer->retry_at);
}

static int child_events(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL)) return -1;
    return signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
}

static int wait_timeout(uint64_t next) {
    if (next == UINT64_MAX) return -1;
    const uint64_t now = edge_monotonic_ms();
    if (now >= next) return 0;
    return next - now > INT_MAX ? INT_MAX : (int)(next - now);
}

static int serial_open(const iot_edge_v1_SerialSettings *settings) {
    int fd = open(settings->channel, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct termios attrs;
    if (ioctl(fd, TIOCEXCL) || tcgetattr(fd, &attrs)) goto failed;
    cfmakeraw(&attrs);
    attrs.c_cflag &= ~CRTSCTS;
    edge_serial_set_framing(&attrs, settings, 1);
    const speed_t speed = edge_serial_baud_speed(settings->baud_rate);
    if (!speed || cfsetispeed(&attrs, speed) || cfsetospeed(&attrs, speed) ||
        tcsetattr(fd, TCSANOW, &attrs)) goto failed;
    if (settings->rs485) {
        struct serial_rs485 rs485 = {0};
        rs485.flags = SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND;
        rs485.delay_rts_before_send = (settings->rs485_rts_delay_before_us + 999U) / 1000U;
        rs485.delay_rts_after_send = (settings->rs485_rts_delay_after_us + 999U) / 1000U;
        if (ioctl(fd, TIOCSRS485, &rs485)) goto failed;
    }
    return fd;
failed:
    close(fd);
    return -1;
}

static bool connected(dtu_peer *peer) {
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(peer->fd, SOL_SOCKET, SO_ERROR, &error, &size) || error) return false;
    peer->connecting = false;
    peer->backoff = 0;
    return true;
}

void edge_dtu_run(const iot_edge_v1_DtuConfig *config,
                  edge_dtu_status_callback callback, void *context) {
    const bool serial = config->south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL;
    const bool server = config->south_mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    const size_t count = server ? config->max_clients : 1U;
    if (!count || count > EDGE_DTU_MAX_CLIENTS || config->queue_bytes < 4096U ||
        config->queue_bytes > 65536U || config->heartbeat_interval_sec > 86400U ||
        (config->heartbeat_interval_sec && !config->heartbeat.size)) return;
    const int signals = child_events();
    if (signals < 0) return;
    dtu_peer peers[EDGE_DTU_MAX_CLIENTS + 1] = {0};
    for (size_t i = 0; i <= count; ++i) {
        peers[i].fd = -1;
        peers[i].queue.capacity = config->queue_bytes;
        peers[i].queue.bytes = malloc(config->queue_bytes);
        if (!peers[i].queue.bytes) _exit(1);
    }
    dtu_peer *north = &peers[0];
    dtu_peer listener = {.fd = -1};
    dtu_target targets[] = {
        {.peer = north, .host = config->north_host, .port = config->north_port, .addresses = -1},
        {.peer = server ? &listener : &peers[1], .host = config->south_host,
         .port = config->south_port, .listener = server, .addresses = -1},
    };
    const size_t target_count = serial ? 1U : 2U;
    uint64_t frame_deadline = 0, next_status = 0;
    size_t registration_offset = 0;
    const uint64_t heartbeat_interval = (uint64_t)config->heartbeat_interval_sec * 1000U;
    uint64_t heartbeat_at = 0;
    size_t heartbeat_offset = 0, heartbeat_before = 0;
    bool heartbeat_pending = false;
    iot_edge_v1_DtuStatus status = iot_edge_v1_DtuStatus_init_zero;
    iot_edge_v1_DtuStatus published = iot_edge_v1_DtuStatus_init_zero;
    status.channel_id.size = 16;
    memcpy(status.channel_id.bytes, config->channel_id.bytes, 16);
    for (;;) {
        uint64_t now = edge_monotonic_ms(), next = UINT64_MAX;
        for (size_t i = 0; i < target_count; ++i) prepare_target(&targets[i], now, &next);
        if (serial && peers[1].fd < 0) {
            if (now >= peers[1].retry_at) {
                peers[1].fd = serial_open(&config->serial);
                if (peers[1].fd < 0) disconnect_peer(&peers[1]);
                else peers[1].backoff = 0;
            }
            if (peers[1].fd < 0) earlier(&next, peers[1].retry_at);
        }
        if (heartbeat_interval && north->fd >= 0 && !north->connecting &&
            registration_offset == config->registration.size && !heartbeat_pending) {
            if (now >= heartbeat_at) {
                heartbeat_pending = true;
                heartbeat_offset = 0;
                /* Drain only bytes already queued before the heartbeat; new uplink cannot starve it. */
                heartbeat_before = north->queue.size;
            } else earlier(&next, heartbeat_at);
        }
        if (callback) {
            status.client_count = 0;
            status.queued_bytes = (uint32_t)north->queue.size;
            for (size_t i = 1; i <= count; ++i) {
                if (peers[i].fd >= 0 && !peers[i].connecting) ++status.client_count;
                status.queued_bytes += (uint32_t)peers[i].queue.size;
            }
            snprintf(status.north_state, sizeof(status.north_state), "%s", north->fd < 0 ? "reconnecting" : north->connecting ? "connecting" : "connected");
            snprintf(status.south_state, sizeof(status.south_state), "%s", status.client_count ? "connected" : server && listener.fd >= 0 ? "listening" : "reconnecting");
            if (memcmp(&status, &published, sizeof(status))) {
                if (now >= next_status) {
                    if (callback(context, &status)) published = status;
                    else earlier(&next, now + 1000U);
                    next_status = now + 1000U;
                } else earlier(&next, next_status);
            }
        }
        struct pollfd fds[EDGE_DTU_MAX_CLIENTS + 3];
        fds[0] = (struct pollfd){.fd = listener.fd, .events = POLLIN};
        fds[1] = (struct pollfd){.fd = signals, .events = POLLIN};
        for (size_t i = 0; i <= count; ++i) {
            dtu_peer *peer = &peers[i];
            short events = 0;
            if (peer->connecting || (peer->queue.size && (i || now >= frame_deadline)) ||
                (!i && (registration_offset < config->registration.size || heartbeat_pending))) events |= POLLOUT;
            if (!i && peer->fd >= 0 && peer->queue.size && !(events & POLLOUT))
                earlier(&next, frame_deadline);
            if (!peer->connecting && (!i || north->queue.size < north->queue.capacity)) events |= POLLIN;
            fds[i + 2] = (struct pollfd){.fd = events ? peer->fd : -1, .events = events};
        }
        const int timeout = wait_timeout(next);
        if (!timeout) continue; /* A deadline elapsed while dispatching this batch. */
        const int ready = poll(fds, count + 3U, timeout);
        if (ready < 0 && errno != EINTR) break;
        if (ready <= 0) continue;
        now = edge_monotonic_ms();
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (fds[1].revents & POLLIN) {
            struct signalfd_siginfo info;
            if (read(signals, &info, sizeof(info)) == (ssize_t)sizeof(info)) {
                /* SIGCHLD can coalesce across the two concurrent lookups. */
                for (size_t i = 0; i < target_count; ++i) {
                    dtu_target *target = &targets[i];
                    if (target->resolver && edge_process_reap_nonblock(&target->resolver)) {
                        if (now >= target->peer->deadline) discard_addresses(target);
                        next_address(target);
                    }
                }
            }
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            close_peer(&listener);
            listener.retry_at = now + 3000U;
        } else if (fds[0].revents & POLLIN) {
            int fd = accept4(listener.fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                size_t slot = 1;
                while (slot <= count && peers[slot].fd >= 0) ++slot;
                if (slot > count) close(fd);
                else { peers[slot].fd = fd; peers[slot].backoff = 0; keepalive(fd); }
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
                close_peer(&listener);
                listener.retry_at = now + 3000U;
            }
        }
        for (size_t i = 0; i <= count; ++i) {
            dtu_peer *peer = &peers[i];
            const short events = fds[i + 2].revents;
            if (peer->fd < 0 || fds[i + 2].fd != peer->fd || !events) continue;
            if (peer->connecting) {
                if ((events & POLLOUT) && !(events & (POLLERR | POLLHUP | POLLNVAL)) && connected(peer)) {
                    discard_addresses(&targets[i]);
                    if (!i) {
                        registration_offset = 0;
                        heartbeat_pending = false;
                        heartbeat_at = now + heartbeat_interval;
                    }
                } else next_address(&targets[i]);
                continue;
            }
            if (events & POLLIN) {
                uint8_t bytes[4096];
                size_t capacity = i ? north->queue.capacity - north->queue.size : sizeof(bytes);
                if (capacity > sizeof(bytes)) capacity = sizeof(bytes);
                ssize_t n = capacity ? read(peer->fd, bytes, capacity) : -1;
                if (n > 0) {
                    trace(config, &status, i ? "south-rx" : "north-rx", i, bytes, (size_t)n);
                    if (i) {
                        enqueue(&north->queue, bytes, (size_t)n);
                        frame_deadline = serial ? now + config->serial_frame_ms : 0;
                        if (north->queue.size == north->queue.capacity) frame_deadline = 0;
                    } else if (!config->uplink_only) {
                        for (size_t j = 1; j <= count; ++j) {
                            if (peers[j].fd < 0 || peers[j].connecting) continue;
                            if ((size_t)n > peers[j].queue.capacity - peers[j].queue.size && peers[j].queue.size &&
                                !flush(&peers[j], serial, &status.downstream_bytes, config, &status, j, SIZE_MAX))
                                disconnect_peer(&peers[j]);
                            if (peers[j].fd >= 0 && !enqueue(&peers[j].queue, bytes, (size_t)n)) {
                                disconnect_peer(&peers[j]);
                                snprintf(status.error, sizeof(status.error), "slow south client disconnected: queue full");
                            }
                        }
                    }
                } else if (n == 0 || (capacity && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    disconnect_peer(peer);
                    snprintf(status.error, sizeof(status.error), "%s disconnected; unsent bytes discarded", i ? "south" : "north");
                    continue;
                }
            }
            if ((events & POLLOUT) && peer->fd >= 0) {
                if (!i && registration_offset < config->registration.size) {
                    ssize_t n = send(peer->fd, config->registration.bytes + registration_offset,
                                     config->registration.size - registration_offset, MSG_NOSIGNAL);
                    if (n > 0) {
                        trace(config, &status, "registration", 0, config->registration.bytes + registration_offset, (size_t)n);
                        registration_offset += (size_t)n;
                        if (registration_offset == config->registration.size)
                            heartbeat_at = edge_monotonic_ms() + heartbeat_interval;
                    }
                    else if (!n || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) disconnect_peer(peer);
                } else if (!i && heartbeat_pending && !heartbeat_before) {
                    ssize_t n = send(peer->fd, config->heartbeat.bytes + heartbeat_offset,
                                     config->heartbeat.size - heartbeat_offset, MSG_NOSIGNAL);
                    if (n > 0) {
                        trace(config, &status, "heartbeat", 0, config->heartbeat.bytes + heartbeat_offset, (size_t)n);
                        heartbeat_offset += (size_t)n;
                        if (heartbeat_offset == config->heartbeat.size) {
                            heartbeat_pending = false;
                            heartbeat_at = edge_monotonic_ms() + heartbeat_interval;
                        }
                    } else if (!n || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) disconnect_peer(peer);
                } else if (peer->queue.size) {
                    const uint64_t before = status.upstream_bytes;
                    if (!flush(peer, serial && i, i ? &status.downstream_bytes : &status.upstream_bytes,
                               config, &status, i, !i && heartbeat_pending ? heartbeat_before : SIZE_MAX))
                        disconnect_peer(peer);
                    if (!i && heartbeat_pending) heartbeat_before -= (size_t)(status.upstream_bytes - before);
                }
            }
            if (peer->fd >= 0 && (events & (POLLERR | POLLHUP | POLLNVAL)) && !(events & POLLIN)) disconnect_peer(peer);
        }
    }
    for (size_t i = 0; i < target_count; ++i) {
        if (targets[i].resolver) kill(targets[i].resolver, SIGKILL);
        discard_addresses(&targets[i]);
    }
    for (size_t i = 0; i <= count; ++i) { close_peer(&peers[i]); free(peers[i].queue.bytes); }
    close_peer(&listener);
    close(signals);
}
