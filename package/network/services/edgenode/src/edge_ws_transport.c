#include "edge_ws_transport_internal.h"
#include "edge_process.h"
#include "edge_async_job.h"
#include <libwebsockets.h>
#include <signal.h>
#include <unistd.h>

#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "edge_syslog.h"

#if defined(LWS_WITHOUT_EXTENSIONS) || !defined(LWS_WITH_LIBEV)
#error "EdgeNode requires libwebsockets permessage-deflate and built-in libev support"
#endif

typedef struct {
    struct lws_context *context;
    struct lws *socket;
    edge_ws_queue queue;
    uint8_t *incoming;
    size_t incoming_size;
    size_t message_limit;
    bool stopping;
    bool connected;
    bool notified;
    bool closing;
    bool incoming_binary;
    uint16_t close_code;
    char close_reason[124];
    char url[1024];
    char path[1024];
    char host[1024];
    void *user;
    void (*opened)(void *user);
    void (*received)(void *user, void *data, size_t size, bool binary);
    void (*closed)(void *user, int code, const char *reason);
} edge_native_transport;

static bool queue_has_room(const edge_ws_queue *queue, size_t size) {
    return queue->packets < EDGE_WS_QUEUE_PACKETS && size <= EDGE_WS_QUEUE_LIMIT - queue->bytes;
}

static void queue_append(edge_ws_queue *queue, edge_ws_packet *packet) {
    packet->next = NULL;
    if (queue->tail) queue->tail->next = packet;
    else queue->head = packet;
    queue->tail = packet;
    queue->bytes += packet->size;
    ++queue->packets;
}

static bool queue_push(edge_ws_queue *queue, const void *data, size_t size, size_t prefix) {
    if (!data || !size || !queue_has_room(queue, size))
        return false;
    edge_ws_packet *packet = malloc(sizeof(*packet) + prefix + size);
    if (!packet) return false;
    packet->size = size;
    memcpy(packet->bytes + prefix, data, size);
    queue_append(queue, packet);
    return true;
}

/* IPC handoff releases local storage, not the sender's credit. */
static void queue_pop(edge_ws_queue *queue) {
    edge_ws_packet *packet = queue->head;
    queue->head = packet->next;
    if (!queue->head) queue->tail = NULL;
    free(packet);
}

static bool queue_release(edge_ws_queue *queue, size_t size) {
    if (!size || size > queue->bytes || !queue->packets) return false;
    queue->bytes -= size;
    --queue->packets;
    return true;
}

static void queue_clear(edge_ws_queue *queue) {
    while (queue->head) queue_pop(queue);
    queue->bytes = queue->packets = 0;
}

static void native_destroy(edge_native_transport *transport);
static void worker_sent(void *user, size_t size);

#define EDGE_WS_UNACKNOWLEDGED_TIMEOUT_MS 10000U

static void disconnected(edge_native_transport *transport, int code, const char *reason) {
    transport->socket = NULL;
    transport->connected = false;
    if (!transport->stopping && !transport->notified) {
        transport->notified = true;
        transport->closed(transport->user, code, reason);
    }
}

static void remember_close(edge_native_transport *transport, uint16_t code,
                           const void *reason, size_t size) {
    const unsigned char *text = reason;
    transport->close_code = code;
    if (size >= sizeof(transport->close_reason))
        size = sizeof(transport->close_reason) - 1U;
    for (size_t i = 0; i < size; ++i)
        transport->close_reason[i] = text[i] < 0x20 || text[i] == 0x7f ? ' ' : (char)text[i];
    transport->close_reason[size] = '\0';
}

static int websocket_callback(struct lws *socket, enum lws_callback_reasons reason,
                              void *user, void *input, size_t size) {
    edge_native_transport *transport = lws_context_user(lws_get_context(socket));
    if (!transport || transport->stopping) return 0;
    switch (reason) {
    case LWS_CALLBACK_WS_EXT_DEFAULTS:
        if (user && strcmp(user, "permessage-deflate") == 0)
            snprintf(input, size, "compression_level=9; mem_level=8");
        break;
    case LWS_CALLBACK_CLIENT_ESTABLISHED: {
        /* A stuck uplink must reconnect; the per-platform outbox keeps its
         * unacknowledged telemetry and command results for replay. */
        const unsigned int timeout = EDGE_WS_UNACKNOWLEDGED_TIMEOUT_MS;
        const int fd = lws_get_socket_fd(socket);
        if (fd < 0 || setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT,
                                 &timeout, sizeof(timeout)) != 0) {
            edge_syslog(LOG_ERR, "cannot configure websocket TCP user timeout: %s",
                   fd < 0 ? "socket unavailable" : strerror(errno));
            return -1;
        }
        transport->socket = socket;
        transport->connected = true;
        transport->opened(transport->user);
        break;
    }
    case LWS_CALLBACK_CLIENT_RECEIVE:
        if (transport->closing) return -1;
        if (!transport->incoming_size)
            transport->incoming_binary = lws_frame_is_binary(socket);
        if (size > transport->message_limit - transport->incoming_size) {
            remember_close(transport, 1009, "message too large", 17);
            lws_close_reason(socket, LWS_CLOSE_STATUS_MESSAGE_TOO_LARGE, NULL, 0);
            return -1;
        }
        if (!transport->incoming) {
            transport->incoming = malloc(transport->message_limit);
            if (!transport->incoming) {
                remember_close(transport, 1011, "receive allocation failed", 25);
                lws_close_reason(socket, LWS_CLOSE_STATUS_UNEXPECTED_CONDITION, NULL, 0);
                return -1;
            }
        }
        if (size) memcpy(transport->incoming + transport->incoming_size, input, size);
        transport->incoming_size += size;
        if (lws_is_final_fragment(socket) && !lws_remaining_packet_payload(socket)) {
            transport->received(transport->user, transport->incoming,
                                transport->incoming_size, transport->incoming_binary);
            transport->incoming_size = 0;
        }
        break;
    case LWS_CALLBACK_CLIENT_WRITEABLE: {
        if (transport->closing) {
            lws_close_reason(socket, (enum lws_close_status)transport->close_code,
                             (unsigned char *)transport->close_reason,
                             strlen(transport->close_reason));
            return -1;
        }
        edge_ws_packet *packet = transport->queue.head;
        if (!packet) break;
        /* 每次 writable 仅提交一条完整业务消息；LWS 管理压缩及部分写入。 */
        int written = lws_write(socket, packet->bytes + LWS_PRE, packet->size,
                                LWS_WRITE_BINARY);
        if (written < 0 || (size_t)written < packet->size) return -1;
        queue_release(&transport->queue, packet->size);
        worker_sent(transport->user, packet->size);
        queue_pop(&transport->queue);
        if (transport->queue.head) lws_callback_on_writable(socket);
        break;
    }
    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
        disconnected(transport, 1006, input ? (const char *)input : "connection failed");
        break;
    case LWS_CALLBACK_WS_PEER_INITIATED_CLOSE: {
        const unsigned char *payload = input;
        /* LWS supplies the close frame payload, without a terminating NUL. */
        if (size >= 2U)
            remember_close(transport, (uint16_t)((payload[0] << 8) | payload[1]),
                           payload + 2, size - 2U);
        else
            remember_close(transport, 1005, "peer closed without status", 26);
        break;
    }
    case LWS_CALLBACK_CLIENT_CLOSED:
        disconnected(transport, transport->close_code ? transport->close_code : 1006,
                     transport->close_code ? transport->close_reason :
                     "connection lost without close frame");
        break;
    default:
        break;
    }
    return 0;
}

static const struct lws_protocols protocols[] = {
    { .name = "edgenode", .callback = websocket_callback, .rx_buffer_size = 4096 },
    { .name = NULL }
};

/* WS 原生 Ping/Pong 负责连接存活；应用状态上报不续期连接看门狗。 */
static const lws_retry_bo_t idle_policy = {
    .secs_since_valid_ping = 300,
    .secs_since_valid_hangup = 360,
};

static const struct lws_extension extensions[] = {
    { "permessage-deflate", lws_extension_callback_pm_deflate, "permessage-deflate" },
    { NULL, NULL, NULL }
};

static bool native_connect(edge_native_transport *transport, struct ev_loop *loop,
                               const char *url, size_t message_limit, void *user,
                               void (*opened)(void *),
                               void (*received)(void *, void *, size_t, bool),
                               void (*closed)(void *, int, const char *)) {
    native_destroy(transport);
    if (!loop || !url || strlen(url) >= sizeof(transport->url) || !message_limit ||
        message_limit > INT_MAX || !opened || !received || !closed) return false;
    transport->user = user;
    transport->opened = opened;
    transport->received = received;
    transport->closed = closed;
    transport->message_limit = message_limit;
    strcpy(transport->url, url);
    const char *scheme, *address, *path;
    int port;
    if (lws_parse_uri(transport->url, &scheme, &address, &port, &path) ||
        (strcmp(scheme, "ws") && strcmp(scheme, "wss"))) return false;
    if (snprintf(transport->path, sizeof(transport->path), "/%s", path) >=
        (int)sizeof(transport->path)) return false;
    bool tls = strcmp(scheme, "wss") == 0;
    bool ipv6 = strchr(address, ':') != NULL;
    if (snprintf(transport->host, sizeof(transport->host), ipv6 ? "[%s]:%d" : "%s:%d",
                 address, port) >= (int)sizeof(transport->host)) return false;
    /* 借用 EdgeNode 已有 libev loop，LWS 不创建或销毁应用事件循环。
     * TLS、压缩残留、socket watcher 与传输定时器均由原生 libev 后端驱动。 */
    void *loops[] = { loop };
    struct lws_context_creation_info info = {
        .port = CONTEXT_PORT_NO_LISTEN,
        .protocols = protocols,
        .extensions = extensions,
        .options = LWS_SERVER_OPTION_LIBEV | LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT,
        .foreign_loops = loops,
        .user = transport,
        .timeout_secs = 30,
        .fd_limit_per_thread = 8,
    };
    transport->context = lws_create_context(&info);
    if (!transport->context) return false;
    struct lws_client_connect_info connection = {
        .context = transport->context,
        .address = address,
        .port = port,
        .path = transport->path,
        .host = transport->host,
        .ssl_connection = tls ? LCCSCF_USE_SSL | LCCSCF_ALLOW_INSECURE |
            LCCSCF_ALLOW_SELFSIGNED | LCCSCF_ALLOW_EXPIRED |
            LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK : 0,
        .local_protocol_name = "edgenode",
        .pwsi = &transport->socket,
        .retry_and_idle_policy = &idle_policy,
    };
    /* TLS remains encrypted, but server certificates are deliberately not
     * authenticated, including their validity dates on an unsynchronized node. */
    transport->notified = true; /* 同步失败由调用方安排一次重连。 */
    if (!lws_client_connect_via_info(&connection)) {
        native_destroy(transport);
        return false;
    }
    transport->notified = false;
    return true;
}

static bool native_send(edge_native_transport *transport, const void *data, size_t size) {
    if (!transport->connected || transport->closing || size > transport->message_limit ||
        !queue_push(&transport->queue, data, size, LWS_PRE))
        return false;
    lws_callback_on_writable(transport->socket);
    return true;
}

static void native_close(edge_native_transport *transport, uint16_t code, const char *reason) {
    if (!transport->socket) return;
    transport->closing = true;
    remember_close(transport, code, reason, reason ? strlen(reason) : 0U);
    lws_callback_on_writable(transport->socket);
}

static void native_destroy(edge_native_transport *transport) {
    transport->stopping = true;
    if (transport->context) lws_context_destroy(transport->context);
    queue_clear(&transport->queue);
    free(transport->incoming);
    memset(transport, 0, sizeof(*transport));
}

/* A platform's resolver, TLS engine and inflater live in a disposable process.
 * SOCK_SEQPACKET preserves envelopes and bounds kernel buffering. Both sides
 * use nonblocking I/O; a stalled peer cannot hold the shared application loop.
 * The parent services at most four inbound messages per 10 ms per platform. */
#define EDGE_WS_IPC_BATCH 4U
#define EDGE_WS_IPC_EVENTS 64U
#define EDGE_WS_IPC_INTERVAL 0.01

enum { IPC_OPEN = 1, IPC_BINARY, IPC_TEXT, IPC_CLOSE, IPC_PROGRESS, IPC_SENT };
_Static_assert(offsetof(edge_ws_ipc, bytes) == sizeof(edge_ws_ipc_header), "IPC header layout");

typedef struct {
    edge_native_transport native;
    struct ev_loop *loop;
    struct ev_io io;
    struct ev_timer timer;
    struct ev_timer progress_timer;
    int fd;
    edge_ws_ipc rx_ipc;
} edge_ws_worker;

/* SOCK_SEQPACKET sends header and borrowed payload atomically; no full-size
 * transmit scratch or second payload copy on either side of the channel. */
static bool ipc_send(int fd, uint32_t type, uint32_t code, const void *data, size_t size) {
    if (size > EDGE_WS_IPC_MESSAGE_LIMIT) return false;
    edge_ws_ipc_header header = {.type = type, .size = (uint32_t)size, .code = code};
    struct iovec parts[] = {
        {.iov_base = &header, .iov_len = sizeof(header)},
        {.iov_base = (void *)data, .iov_len = size},
    };
    struct msghdr packet = {.msg_iov = parts, .msg_iovlen = size ? 2U : 1U};
    return sendmsg(fd, &packet, MSG_DONTWAIT | MSG_NOSIGNAL) == (ssize_t)(sizeof(header) + size);
}

/* 1 = complete message, 0 = would block, -1 = closed or malformed. */
static int ipc_receive(int fd, edge_ws_ipc *message, int *passed_fd) {
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec iov = {.iov_base = message, .iov_len = sizeof(*message)};
    struct msghdr header = {.msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    *passed_fd = -1;
    const ssize_t length = recvmsg(fd, &header, MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC);
    if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return 0;
    for (struct cmsghdr *item = CMSG_FIRSTHDR(&header); length >= 0 && item;
         item = CMSG_NXTHDR(&header, item)) {
        if (item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_RIGHTS &&
            item->cmsg_len >= CMSG_LEN(sizeof(int)))
            memcpy(passed_fd, CMSG_DATA(item), sizeof(*passed_fd));
    }
    if ((header.msg_flags & MSG_CTRUNC) || length < (ssize_t)offsetof(edge_ws_ipc, bytes) ||
        length > (ssize_t)sizeof(*message) || message->header.size > sizeof(message->bytes) ||
        (size_t)length != offsetof(edge_ws_ipc, bytes) + message->header.size ||
        (*passed_fd >= 0 && message->header.type != IPC_OPEN)) {
        if (*passed_fd >= 0) close(*passed_fd);
        *passed_fd = -1;
        return -1;
    }
    return 1;
}

static void worker_opened(void *user) {
    edge_ws_worker *worker = user;
    const int socket_fd = lws_get_socket_fd(worker->native.socket);
    edge_ws_ipc_header message = {.type = IPC_OPEN};
    struct iovec iov = {.iov_base = &message, .iov_len = sizeof(message)};
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr header = {.msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *item = CMSG_FIRSTHDR(&header);
    item->cmsg_level = SOL_SOCKET;
    item->cmsg_type = SCM_RIGHTS;
    item->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(item), &socket_fd, sizeof(socket_fd));
    if (sendmsg(worker->fd, &header, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)iov.iov_len)
        _exit(1);
}

static void worker_sent(void *user, size_t size) {
    edge_ws_worker *worker = user;
    if (!ipc_send(worker->fd, IPC_SENT, (uint32_t)size, NULL, 0)) _exit(1);
    if (!ev_is_active(&worker->io) && !ev_is_active(&worker->timer) &&
        queue_has_room(&worker->native.queue, EDGE_WS_IPC_MESSAGE_LIMIT))
        ev_io_start(worker->loop, &worker->io);
}

static void worker_received(void *user, void *data, size_t size, bool binary) {
    edge_ws_worker *worker = user;
    /* No unbounded inbound queue: overload terminates only this connection.
     * Reliable application messages retain their existing acknowledgement path. */
    if (!ipc_send(worker->fd, binary ? IPC_BINARY : IPC_TEXT, 0, data, size)) _exit(1);
}

static void worker_closed(void *user, int code, const char *reason) {
    edge_ws_worker *worker = user;
    const size_t size = reason ? strnlen(reason, 123U) : 0;
    (void)ipc_send(worker->fd, IPC_CLOSE, (uint32_t)code, reason, size);
    ev_break(worker->loop, EVBREAK_ALL);
}

static void worker_service(edge_ws_worker *worker) {
    for (unsigned i = 0; i < EDGE_WS_IPC_BATCH; ++i) {
        /* Backpressure propagates through IPC instead of discarding accepted
         * outbound messages when the network queue is full. */
        if (!queue_has_room(&worker->native.queue, EDGE_WS_IPC_MESSAGE_LIMIT)) {
            ev_io_stop(worker->loop, &worker->io);
            return; /* worker_sent resumes reads when credit returns. */
        }
        edge_ws_ipc *message = &worker->rx_ipc;
        int passed_fd;
        const int result = ipc_receive(worker->fd, message, &passed_fd);
        if (passed_fd >= 0) { close(passed_fd); _exit(1); }
        if (!result)
            return;
        if (result < 0) _exit(0);
        if (message->header.type == IPC_CLOSE && message->header.size < 124U) {
            message->bytes[message->header.size] = 0;
            native_close(&worker->native, (uint16_t)message->header.code, (char *)message->bytes);
            return;
        }
        if (message->header.type != IPC_BINARY ||
            !native_send(&worker->native, message->bytes, message->header.size)) _exit(1);
    }
    ev_io_stop(worker->loop, &worker->io);
    edge_timer_once(worker->loop, &worker->timer, EDGE_WS_IPC_INTERVAL);
}

static void worker_io_cb(struct ev_loop *loop, struct ev_io *io, int events) {
    (void)loop;
    (void)events;
    worker_service(io->data);
}

static void worker_timer_cb(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_ws_worker *worker = timer->data;
    if (queue_has_room(&worker->native.queue, EDGE_WS_IPC_MESSAGE_LIMIT))
        ev_io_start(loop, &worker->io);
}

static void worker_progress_cb(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_worker *worker = timer->data;
    if (!ipc_send(worker->fd, IPC_PROGRESS, 0, NULL, 0)) _exit(1);
}

static void worker_run(int fd, pid_t parent, const char *url, size_t limit) {
    /* Do not inherit libev signal handlers, PTYs, other platforms' sockets or
     * acquisition descriptors. A main-process death must also kill the worker. */
    edge_process_reset_signals();
    if (!edge_process_bind_parent(parent, SIGKILL, "edgenode-ws")) _exit(1);
    edge_process_close_inherited_fds(fd);
    edge_ws_worker *worker = calloc(1U, sizeof(*worker));
    if (!worker) _exit(1);
    worker->fd = fd;
    worker->loop = ev_loop_new(EVFLAG_NOENV);
    if (!worker->loop) _exit(1);
    ev_io_init(&worker->io, worker_io_cb, fd, EV_READ);
    worker->io.data = worker;
    ev_io_start(worker->loop, &worker->io);
    ev_timer_init(&worker->timer, worker_timer_cb, EDGE_WS_IPC_INTERVAL, 0.0);
    worker->timer.data = worker;
    ev_timer_init(&worker->progress_timer, worker_progress_cb, 1.0, 1.0);
    worker->progress_timer.data = worker;
    ev_timer_start(worker->loop, &worker->progress_timer);
    if (!native_connect(&worker->native, worker->loop, url, limit, worker,
                        worker_opened, worker_received, worker_closed)) _exit(1);
    ev_run(worker->loop, 0);
    /* All native allocations and sockets belong to this worker. Exiting avoids
     * making parent progress depend on library shutdown. */
    _exit(0);
}

static void bridge_update_io(edge_ws_bridge *bridge) {
    if (bridge->retired || bridge->notified || bridge->fd < 0) {
        ev_io_stop(bridge->loop, &bridge->io);
        return;
    }
    int events = 0;
    if (!bridge->cooldown) {
        events |= EV_READ;
        if ((bridge->queue.head && !bridge->closing) ||
            (bridge->closing && !bridge->close_sent))
            events |= EV_WRITE;
    }
    if (events == 0) {
        ev_io_stop(bridge->loop, &bridge->io);
    } else if (!ev_is_active(&bridge->io) ||
               (bridge->io.events & (EV_READ | EV_WRITE)) != events) {
        ev_io_stop(bridge->loop, &bridge->io);
        ev_io_set(&bridge->io, bridge->fd, events);
        ev_io_start(bridge->loop, &bridge->io);
    }
}

static void bridge_notify(edge_ws_bridge *bridge, int code, const char *reason) {
    if (bridge->notified) return;
    bridge->notified = true;
    bridge->connected = false;
    ev_io_stop(bridge->loop, &bridge->io);
    ev_timer_stop(bridge->loop, &bridge->timer);
    ev_timer_stop(bridge->loop, &bridge->watchdog);
    bridge->closed(bridge->user, code, reason);
}

static bool bridge_send(edge_ws_bridge *bridge, uint32_t type, uint32_t code,
                        const void *data, size_t size) {
    if (ipc_send(bridge->fd, type, code, data, size))
        return true;
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        bridge_notify(bridge, 1006, "cannot send to platform transport worker");
    return false;
}

static void bridge_service(edge_ws_bridge *bridge, int events) {
    if (bridge->retired || bridge->notified) return;
    bridge->polling = true;
    unsigned received_count = 0, received_events = 0;
    bool credit_released = false;
    edge_ws_ipc *rx = &bridge->rx;
    if (events & EV_READ) {
        /* Credit/progress messages are not application work. Charging them to
         * the four-envelope budget halves receive capacity during bidirectional
         * traffic and can make a healthy recovery burst overflow its IPC pipe. */
        for (; received_events < EDGE_WS_IPC_EVENTS &&
               received_count < EDGE_WS_IPC_BATCH && !bridge->notified; ++received_events) {
            int passed_fd;
            const int result = ipc_receive(bridge->fd, rx, &passed_fd);
            if (!result) break;
            if (result < 0) {
                bridge_notify(bridge, 1006, "platform transport worker stopped");
                break;
            }
            bridge->last_progress = ev_now(bridge->loop);
            if (rx->header.type == IPC_OPEN && !bridge->connected && !rx->header.size && passed_fd >= 0) {
                bridge->socket_fd = passed_fd;
                bridge->connected = true;
                edge_timer_once(bridge->loop, &bridge->watchdog, 10.0);
                bridge->opened(bridge->user);
                bridge->socket_fd = -1;
            } else if (rx->header.type == IPC_SENT && !rx->header.size &&
                       queue_release(&bridge->queue, rx->header.code)) {
                credit_released = true;
            } else if ((rx->header.type == IPC_BINARY || rx->header.type == IPC_TEXT) &&
                       bridge->connected && rx->header.size <= bridge->limit) {
                ++received_count;
                if (!bridge->closing)
                    bridge->received(bridge->user, rx->bytes, rx->header.size,
                                     rx->header.type == IPC_BINARY);
            } else if (rx->header.type == IPC_PROGRESS && !rx->header.size) {
                /* Worker progress is separate from platform/application liveness. */
            } else if (rx->header.type == IPC_CLOSE && rx->header.size < 124U) {
                rx->bytes[rx->header.size] = 0;
                bridge_notify(bridge, (int)rx->header.code, (char *)rx->bytes);
            } else {
                bridge_notify(bridge, 1006, "invalid platform worker message");
            }
            if (passed_fd >= 0) close(passed_fd);
            /* Callbacks may destroy or replace the public transport. */
            if (bridge->retired) break;
        }
    }
    if (credit_released && bridge->writable &&
        !bridge->retired && !bridge->notified && !bridge->closing)
        bridge->writable(bridge->user);
    unsigned sent_count = 0;
    if ((events & EV_WRITE) && !bridge->retired && !bridge->notified) {
        for (; sent_count < EDGE_WS_IPC_BATCH && bridge->queue.head && !bridge->closing; ++sent_count) {
            edge_ws_packet *packet = bridge->queue.head;
            if (!bridge_send(bridge, IPC_BINARY, 0, packet->bytes, packet->size))
                break;
            queue_pop(&bridge->queue);
        }
        if (bridge->closing && !bridge->close_sent && !bridge->notified)
            bridge->close_sent = bridge_send(bridge, IPC_CLOSE, bridge->close_code,
                                             bridge->close_reason, strlen(bridge->close_reason));
    }
    if (!bridge->retired && !bridge->notified) {
        if (received_count == EDGE_WS_IPC_BATCH || received_events == EDGE_WS_IPC_EVENTS ||
            sent_count == EDGE_WS_IPC_BATCH) {
            bridge->cooldown = true;
            edge_timer_once(bridge->loop, &bridge->timer, EDGE_WS_IPC_INTERVAL);
        }
        bridge_update_io(bridge);
    }
    bridge->polling = false;
    if (bridge->retired && bridge->io.fd < 0)
        free(bridge);
}

static void bridge_io_cb(struct ev_loop *loop, struct ev_io *io, int events) {
    (void)loop;
    bridge_service(io->data, events);
}

static void bridge_cooldown_cb(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_bridge *bridge = timer->data;
    bridge->cooldown = false;
    bridge_update_io(bridge);
}

static void bridge_watchdog_cb(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_ws_bridge *bridge = timer->data;
    const ev_tstamp left = bridge->last_progress + (bridge->connected ? 10.0 : 30.0)
                           - ev_now(loop);
    if (left > 0.0) {
        edge_timer_once(loop, timer, left);
        return;
    }
    if (!edge_process_reap_nonblock(&bridge->pid))
        (void)kill(bridge->pid, SIGKILL);
    bridge_notify(bridge, 1006, "platform transport worker timed out");
}

/* Reuse the stopped IPC watcher until the pidfd reports exit. The default
 * loop's SIGCHLD handler may have consumed the status already. */
static void bridge_reap(struct ev_loop *loop, ev_io *io, int events) {
    (void)events;
    edge_ws_bridge *bridge = io->data;
    edge_job_close_channel(loop, io);
    (void)edge_process_reap_nonblock(&bridge->pid);
    if (!bridge->polling)
        free(bridge);
}

bool edge_ws_transport_connect(edge_ws_transport *transport, struct ev_loop *loop,
                               const char *url, size_t limit, void *user,
                               void (*opened)(void *),
                               void (*received)(void *, void *, size_t, bool),
                               void (*closed)(void *, int, const char *)) {
    edge_ws_transport_destroy(transport);
    if (!loop || !url || strlen(url) >= 1024U || !limit ||
        limit > EDGE_WS_IPC_MESSAGE_LIMIT || !opened || !received || !closed) return false;
    edge_ws_bridge *bridge = calloc(1, sizeof(*bridge));
    if (!bridge) return false;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets)) {
        free(bridge);
        return false;
    }
    /* Linux doubles SO_SNDBUF; still a fixed per-platform kernel allocation. */
    const int capacity = 65536;
    if (setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) ||
        setsockopt(sockets[1], SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity))) {
        close(sockets[0]); close(sockets[1]); free(bridge);
        return false;
    }
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid == 0) worker_run(sockets[1], parent, url, limit);
    close(sockets[1]);
    if (pid < 0) {
        close(sockets[0]); free(bridge);
        return false;
    }
    bridge->loop = loop;
    bridge->pid = pid;
    bridge->fd = sockets[0];
    bridge->socket_fd = -1;
    bridge->limit = limit;
    bridge->last_progress = ev_now(loop);
    bridge->user = user;
    bridge->opened = opened;
    bridge->received = received;
    bridge->closed = closed;
    ev_io_init(&bridge->io, bridge_io_cb, bridge->fd, EV_READ);
    bridge->io.data = bridge;
    ev_timer_init(&bridge->timer, bridge_cooldown_cb, EDGE_WS_IPC_INTERVAL, 0.0);
    bridge->timer.data = bridge;
    ev_timer_init(&bridge->watchdog, bridge_watchdog_cb, 30.0, 0.0);
    bridge->watchdog.data = bridge;
    transport->worker = bridge;
    ev_io_start(loop, &bridge->io);
    ev_timer_start(loop, &bridge->watchdog);
    return true;
}

void edge_ws_transport_set_writable_callback(edge_ws_transport *transport, void (*callback)(void *)) {
    if (transport->worker)
        transport->worker->writable = callback;
}

bool edge_ws_transport_send(edge_ws_transport *transport, const void *data, size_t size) {
    edge_ws_bridge *bridge = transport->worker;
    if (!bridge || !bridge->connected || bridge->closing || bridge->notified ||
        bridge->results.head || size > bridge->limit || !queue_push(&bridge->queue, data, size, 0U))
        return false;
    if (!bridge->polling)
        bridge_update_io(bridge);
    return true;
}

bool edge_ws_transport_send_result(edge_ws_transport *transport, const void *data, size_t size) {
    edge_ws_bridge *bridge = transport->worker;
    if (!bridge || !bridge->connected || bridge->closing || bridge->notified || size > bridge->limit)
        return false;
    if (!bridge->results.head && queue_has_room(&bridge->queue, size))
        return edge_ws_transport_send(transport, data, size);
    /* Only defer on credit exhaustion: allocation failure alone would never
     * produce a writable event. Do not retain full protobuf workspaces. */
    return bridge->results.packets < 32U && size <= 64U * 1024U - bridge->results.bytes &&
           queue_push(&bridge->results, data, size, 0U);
}

void edge_ws_transport_flush_results(edge_ws_transport *transport) {
    edge_ws_bridge *bridge = transport->worker;
    if (!bridge || !bridge->results.head) return;
    edge_ws_queue *results = &bridge->results;
    while (results->head && queue_has_room(&bridge->queue, results->head->size)) {
        edge_ws_packet *packet = results->head;
        results->head = packet->next;
        if (!results->head) results->tail = NULL;
        queue_release(results, packet->size);
        queue_append(&bridge->queue, packet);
    }
    if (!bridge->polling)
        bridge_update_io(bridge);
}

size_t edge_ws_transport_queued_bytes(const edge_ws_transport *transport) {
    const edge_ws_bridge *bridge = transport->worker;
    return bridge ? bridge->queue.bytes + bridge->results.bytes : 0;
}

int edge_ws_transport_socket_fd(const edge_ws_transport *transport) {
    return transport->worker ? transport->worker->socket_fd : -1;
}

void edge_ws_transport_close(edge_ws_transport *transport, uint16_t code, const char *reason) {
    edge_ws_bridge *bridge = transport->worker;
    if (!bridge || !bridge->connected || bridge->notified) return;
    bridge->closing = true;
    bridge->close_code = code;
    snprintf(bridge->close_reason, sizeof(bridge->close_reason), "%s", reason ? reason : "");
    if (!bridge->polling)
        bridge_update_io(bridge);
}

void edge_ws_transport_destroy(edge_ws_transport *transport) {
    edge_ws_bridge *bridge = transport->worker;
    if (!bridge) return;
    transport->worker = NULL;
    bridge->retired = true;
    bridge->connected = false;
    ev_io_stop(bridge->loop, &bridge->io);
    ev_timer_stop(bridge->loop, &bridge->timer);
    ev_timer_stop(bridge->loop, &bridge->watchdog);
    close(bridge->fd);
    bridge->fd = -1;
    queue_clear(&bridge->queue);
    queue_clear(&bridge->results);
    bridge->io.fd = -1;
    if (!edge_process_reap_nonblock(&bridge->pid)) {
        (void)kill(bridge->pid, SIGKILL);
        const int pidfd = edge_process_pidfd_open(bridge->pid);
        if (pidfd >= 0) {
            ev_io_init(&bridge->io, bridge_reap, pidfd, EV_READ);
            bridge->io.data = bridge;
            ev_io_start(bridge->loop, &bridge->io);
            return;
        }
        (void)edge_process_reap_nonblock(&bridge->pid);
    }
    if (!bridge->polling)
        free(bridge);
}
