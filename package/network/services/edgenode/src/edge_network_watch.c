#include "edge_network.h"

#include <errno.h>
#include <net/if.h>
#include <linux/rtnetlink.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include "edge_syslog.h"
#include <unistd.h>

#include <ev.h>
#include <libubox/blobmsg.h>
#include <libubus.h>
#include <uci.h>

#include "edge_async_job.h"
#include "edge_network_internal.h"
#include "edge_paths.h"
#include "edge_process.h"

typedef struct {
    edge_network_binding binding;
    bool dhcp, ipv4;
} edge_net_status;

static bool has_management_ipv4(struct blob_attr *addresses) {
    static const struct blobmsg_policy policy = {.name = "address", .type = BLOBMSG_TYPE_STRING};
    struct blob_attr *item;
    size_t remaining;
    blobmsg_for_each_attr(item, addresses, remaining) {
        struct blob_attr *address = NULL;
        uint32_t ipv4;
        if (blobmsg_type(item) == BLOBMSG_TYPE_TABLE &&
            !blobmsg_parse(&policy, 1, &address, blobmsg_data(item), blobmsg_data_len(item)) &&
            address && edge_net_parse_ipv4(blobmsg_get_string(address), &ipv4) &&
            (ipv4 >> 24U) != 0U && (ipv4 >> 24U) != 127U && (ipv4 >> 24U) < 224U &&
            (ipv4 >> 16U) != 0xA9FEU)
            return true;
    }
    return false;
}

static void network_status_reply(struct ubus_request *request, int type, struct blob_attr *message) {
    (void)type;
    static const struct blobmsg_policy policy[] = {
        {.name = "device", .type = BLOBMSG_TYPE_STRING},
        {.name = "l3_device", .type = BLOBMSG_TYPE_STRING},
        {.name = "up", .type = BLOBMSG_TYPE_BOOL},
        {.name = "proto", .type = BLOBMSG_TYPE_STRING},
        {.name = "ipv4-address", .type = BLOBMSG_TYPE_ARRAY},
    };
    struct blob_attr *fields[sizeof(policy) / sizeof(policy[0])] = {0};
    if (!message) return;
    if (blobmsg_parse(policy, sizeof(fields) / sizeof(fields[0]), fields,
                      blob_data(message), blob_len(message)))
        return;
    edge_net_status *status = request->priv;
    edge_network_binding *binding = &status->binding;
    binding->up = false;
    if (!fields[0] || strlen(blobmsg_get_string(fields[0])) >= sizeof(binding->device) ||
        (fields[1] && strlen(blobmsg_get_string(fields[1])) >= sizeof(binding->l3_device)))
        return;
    strcpy(binding->device, blobmsg_get_string(fields[0]));
    strcpy(binding->l3_device, fields[1] ? blobmsg_get_string(fields[1]) : "");
    binding->up = fields[2] && blobmsg_get_bool(fields[2]);
    status->dhcp = fields[3] && !strcmp(blobmsg_get_string(fields[3]), "dhcp");
    status->ipv4 = status->dhcp && fields[4] && has_management_ipv4(fields[4]);
}

/* libubus can wait indefinitely even with a finite invoke timeout. Only
 * deadline-supervised worker processes may enter these calls. */
static int read_network_status(struct ubus_context *bus, const char *logical_name,
                               edge_net_status *status) {
    char object[64];
    snprintf(object, sizeof(object), "network.interface.%s", logical_name);
    uint32_t id = 0;
    const int result = ubus_lookup_id(bus, object, &id);
    if (result || !id)
        return result ? result : UBUS_STATUS_NOT_FOUND;
    return ubus_invoke(bus, id, "status", NULL, network_status_reply, status, 250);
}

bool edge_net_switch_management_ready(void) {
    struct ubus_context *bus = ubus_connect(NULL);
    if (!bus)
        return false;
    edge_net_status status = {0};
    const bool ok = !read_network_status(bus, "lan", &status);
    ubus_free(bus);
    return ok && status.binding.up && status.ipv4 &&
           !strcmp(status.binding.device, "br-lan") && !strcmp(status.binding.l3_device, "br-lan");
}

bool edge_network_gateway_resolve(const char *logical_name, const edge_network_binding *runtime,
                                  char device[33], char *error, size_t error_size) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool found = false;
    if (context && edge_net_valid_section_name(logical_name) &&
        uci_load(context, "network", &package) == UCI_OK) {
        struct uci_section *section = uci_lookup_section(context, package, logical_name);
        found = edge_network_interface_device(context, section, device);
    }
    if (package) uci_unload(context, package);
    if (context) uci_free_context(context);
    if (!found) {
        edge_net_set_error(error, error_size, "gateway requires an existing UCI logical interface");
        return false;
    }
    if (!runtime) return true;
    /* During reload netifd can still report the old device. */
    if (!runtime->up || strcmp(runtime->logical_name, logical_name) ||
        strcmp(runtime->device, device)) {
        edge_net_set_error(error, error_size,
                           "logical interface is down or its runtime device does not match UCI");
        return false;
    }
    const char *resolved = runtime->l3_device[0] ? runtime->l3_device : runtime->device;
    if (!edge_net_valid_device_name(resolved) || strlen(resolved) >= IFNAMSIZ ||
        !runtime->ifindex || if_nametoindex(resolved) != runtime->ifindex) {
        edge_net_set_error(error, error_size, "logical interface has no usable L3 device");
        return false;
    }
    snprintf(device, 33U, "%s", resolved);
    return true;
}

bool edge_network_gateway_migrate(const char *previous, char logical_name[33],
                                  char *error, size_t error_size) {
    char device[33];
    if (edge_network_gateway_resolve(previous, NULL, device, NULL, 0U)) {
        snprintf(logical_name, 33U, "%s", previous);
        return true;
    }
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    size_t matches = 0U;
    if (context && previous && previous[0] &&
        uci_load(context, "network", &package) == UCI_OK) {
        struct uci_element *element;
        uci_foreach_element(&package->sections, element) {
            if (edge_network_interface_device(context, uci_to_section(element), device) &&
                !strcmp(device, previous)) {
                ++matches;
                snprintf(logical_name, 33U, "%s", element->name);
            }
        }
    }
    if (package) uci_unload(context, package);
    if (context) uci_free_context(context);
    if (matches == 1U) return true;
    logical_name[0] = '\0';
    edge_net_set_error(error, error_size,
                       matches ? "legacy gateway device has ambiguous logical interfaces"
                               : "legacy gateway device has no configured logical interface");
    return false;
}

/* The parent never touches a libubus context. A single worker owns the
 * subscription and serializes status queries on that same connection. */
enum bus_event { BUS_READY, BUS_CHANGED, BUS_UPLINK, BUS_STATUS };

typedef struct {
    enum bus_event event;
    edge_network_binding binding;
} bus_message;

typedef struct {
    struct ubus_context bus;
    int channel;
} bus_worker;

typedef struct {
    edge_network_resolved callback;
    void *context;
    ev_tstamp deadline;
} bus_query;

struct edge_network_watch {
    struct ev_loop *loop;
    ev_io route_io, file_io;
    edge_async_job worker;
    ev_tstamp retry_delay, ready_since;
    bus_query queries[2]; /* one listener refresh and one settings change */
    unsigned pending;
    void (*logical_changed)(void *context, bool available);
    void (*inventory_changed)(void *context);
    void (*uplink_recovered)(void *context);
    void *context;
    bool bus_open;
    int route_fd;
    int file_fd, config_watch, transaction_watch;
};

static void publish_event(bus_worker *worker, const bus_message *message) {
    /* A lost event would leave an old binding or miss the only uplink wake.
     * On channel overflow discard the subscription and resync both instead. */
    if (send(worker->channel, message, sizeof(*message), MSG_NOSIGNAL) != (ssize_t)sizeof(*message))
        _exit(1);
}

static void network_event(struct ubus_context *bus, struct ubus_event_handler *handler,
                          const char *type, struct blob_attr *message) {
    (void)handler;
    bus_worker *worker = container_of(bus, bus_worker, bus);
    if (!strncmp(type, "ubus.object.", sizeof("ubus.object.") - 1U)) {
        /* After a ubusd restart, netifd may register *after* our first
         * lookup, without emitting another link-up event. */
        static const struct blobmsg_policy path = {.name = "path", .type = BLOBMSG_TYPE_STRING};
        struct blob_attr *object = NULL;
        if (!message || blobmsg_parse(&path, 1, &object, blob_data(message), blob_len(message)) ||
            !object || strncmp(blobmsg_get_string(object), "network.interface.",
                               sizeof("network.interface.") - 1U))
            return;
    }
    publish_event(worker, &(bus_message){
        .event = !strcmp(type, "edgenode.uplink") ? BUS_UPLINK : BUS_CHANGED,
    });
}

static void network_lost(struct ubus_context *bus) {
    (void)bus;
    _exit(1);
}

static void worker_event(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    if (events & EV_ERROR)
        _exit(1);
    bus_worker *worker = io->data;
    /* Readiness guarantees only one byte; libubus may block on the rest
     * of a header/body or on the write of an event acknowledgement. */
    alarm(2);
    ubus_handle_event(&worker->bus);
    alarm(0);
}

static void worker_query(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    bus_worker *worker = io->data;
    edge_net_status status = {0};
    edge_network_binding *binding = &status.binding;
    const ssize_t size = recv(io->fd, binding->logical_name, sizeof(binding->logical_name), 0);
    if (size < 0 && !(events & EV_ERROR) && (errno == EAGAIN || errno == EINTR))
        return;
    if (size <= 0 || binding->logical_name[size - 1] || (events & EV_ERROR))
        _exit(1);
    const int result = read_network_status(&worker->bus, binding->logical_name, &status);
    if (result == UBUS_STATUS_TIMEOUT || result == UBUS_STATUS_CONNECTION_FAILED)
        _exit(1);
    if (result)
        binding->up = false;
    if (binding->up)
        binding->ifindex = if_nametoindex(binding->l3_device[0] ? binding->l3_device : binding->device);
    publish_event(worker, &(bus_message){.event = BUS_STATUS, .binding = *binding});
}

static void run_worker(pid_t parent, int channel, bool uplink) {
    edge_process_reset_signals();
    if (signal(SIGALRM, SIG_DFL) == SIG_ERR ||
        !edge_process_bind_parent(parent, SIGKILL, "edge-ubus"))
        _exit(1);
    edge_process_close_inherited_fds(channel);
    bus_worker worker = {.channel = channel};
    struct ubus_event_handler handler = {.cb = network_event};
    struct ev_loop *loop = ev_loop_new(0);
    if (!loop || ubus_connect_ctx(&worker.bus, NULL))
        _exit(1);
    worker.bus.connection_lost = network_lost;
    if (ubus_register_event_handler(&worker.bus, &handler, "network.interface") ||
        ubus_register_event_handler(&worker.bus, &handler, "config.change") ||
        ubus_register_event_handler(&worker.bus, &handler, "ubus.object.*") ||
        (uplink && ubus_register_event_handler(&worker.bus, &handler, "edgenode.uplink")))
        _exit(1);

    ev_io events, queries;
    ev_io_init(&events, worker_event, worker.bus.sock.fd, EV_READ);
    ev_io_init(&queries, worker_query, channel, EV_READ);
    events.data = queries.data = &worker;
    ev_io_start(loop, &events);
    ev_io_start(loop, &queries);
    publish_event(&worker, &(bus_message){.event = BUS_READY});
    ev_run(loop, 0);
    _exit(1);
}

static void bus_failed(edge_network_watch *watch) {
    edge_job_cancel(watch->loop, &watch->worker);
    if (watch->bus_open && ev_now(watch->loop) - watch->ready_since >= 10.)
        watch->retry_delay = 0.;
    watch->retry_delay = watch->retry_delay ? watch->retry_delay * 2. : 0.25;
    if (watch->retry_delay > 30.)
        watch->retry_delay = 30.;
    edge_timer_once(watch->loop, &watch->worker.timer, watch->retry_delay);
    watch->bus_open = false;
    watch->logical_changed(watch->context, false);
    for (unsigned i = 0; i < watch->pending; ++i)
        watch->queries[i].callback(watch->queries[i].context, NULL);
    watch->pending = 0;
}

static void worker_exited(struct ev_loop *loop, ev_child *child, int events) {
    (void)loop;
    (void)events;
    edge_network_watch *watch = child->data;
    watch->worker.pid = 0;
    bus_failed(watch);
}

static void start_worker(edge_network_watch *watch) {
    const pid_t parent = getpid();
    int channel;
    const pid_t pid = edge_job_fork(watch->loop, &watch->worker, &channel);
    if (pid == 0)
        run_worker(parent, channel, watch->uplink_recovered != NULL);
    if (pid < 0) {
        bus_failed(watch);
        return;
    }
    /* Total deadline from fork, not just the final register invocation. */
    edge_timer_once(watch->loop, &watch->worker.timer, 2.);
}

static void bus_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_network_watch *watch = timer->data;
    if (watch->worker.pid)
        bus_failed(watch);
    else
        start_worker(watch);
}

bool edge_network_watch_resolve(edge_network_watch *watch, const char *logical_name,
                                edge_network_resolved callback, void *context) {
    if (!watch || !watch->bus_open || watch->worker.io.fd < 0 || watch->pending == 2U ||
        !edge_net_valid_section_name(logical_name))
        return false;
    const size_t size = strlen(logical_name) + 1U;
    if (send(watch->worker.io.fd, logical_name, size, MSG_NOSIGNAL) != (ssize_t)size) {
        /* Fail outside the caller's dispatch stack. Suppress outstanding
         * replies now so none can cancel the disconnect deadline. */
        edge_job_close_channel(watch->loop, &watch->worker.io);
        edge_timer_once(watch->loop, &watch->worker.timer, 0.);
        return false;
    }
    if (!watch->pending)
        edge_timer_once(watch->loop, &watch->worker.timer, 2.);
    watch->queries[watch->pending++] = (bus_query){callback, context, ev_now(watch->loop) + 2.};
    return true;
}

static void network_ready(struct ev_loop *loop, ev_io *io, int events) {
    edge_network_watch *watch = io->data;
    bus_message message;
    const ssize_t count = recv(io->fd, &message, sizeof(message), 0);
    if (!(events & EV_ERROR) && count < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (events & EV_ERROR || count != (ssize_t)sizeof(message)) {
        bus_failed(watch);
        return;
    }
    switch (message.event) {
    case BUS_READY:
        ev_timer_stop(loop, &watch->worker.timer);
        watch->bus_open = true;
        watch->ready_since = ev_now(loop);
        watch->logical_changed(watch->context, true);
        watch->inventory_changed(watch->context);
        if (watch->retry_delay && watch->uplink_recovered)
            watch->uplink_recovered(watch->context);
        break;
    case BUS_CHANGED:
        if (watch->bus_open) {
            watch->logical_changed(watch->context, true);
            watch->inventory_changed(watch->context);
        }
        break;
    case BUS_UPLINK:
        if (watch->uplink_recovered)
            watch->uplink_recovered(watch->context);
        break;
    case BUS_STATUS: {
        const bus_query query = watch->queries[0];
        if (ev_now(loop) >= query.deadline) {
            bus_failed(watch);
            return;
        }
        ev_timer_stop(loop, &watch->worker.timer);
        if (--watch->pending) {
            watch->queries[0] = watch->queries[1];
            edge_timer_once(loop, &watch->worker.timer, watch->queries[0].deadline - ev_now(loop));
        }
        query.callback(query.context, &message.binding);
        break;
    }
    }
}

static void route_ready(struct ev_loop *loop, ev_io *io, int events) {
    edge_network_watch *watch = io->data;
    bool changed = false;
    bool link_changed = false;
    struct nlmsghdr header;
    for (unsigned count = 0; count < 32U && !(events & EV_ERROR); ++count) {
        const ssize_t size = recv(watch->route_fd, &header, sizeof(header), MSG_TRUNC);
        if (size >= 0 || errno == ENOBUFS) {
            changed = true;
            if (size < (ssize_t)sizeof(header) || header.nlmsg_type == RTM_NEWLINK ||
                header.nlmsg_type == RTM_DELLINK)
                link_changed = true;
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            events |= EV_ERROR;
        break;
    }
    if (events & EV_ERROR) {
        edge_syslog(LOG_WARNING, "network route subscription lost; restart required");
        ev_io_stop(loop, io);
        close(watch->route_fd);
        watch->route_fd = -1;
    }
    if (link_changed && watch->bus_open)
        watch->logical_changed(watch->context, true);
    if (changed)
        watch->inventory_changed(watch->context);
}

static int open_route_watch(void) {
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
        return -1;
    const struct sockaddr_nl address = {
        .nl_family = AF_NETLINK,
        .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE,
    };
    if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void network_file_ready(struct ev_loop *loop, ev_io *io, int events) {
    edge_network_watch *watch = io->data;
    _Alignas(struct inotify_event) char buffer[4096];
    const ssize_t count = events & EV_ERROR ? -1 : read(watch->file_fd, buffer, sizeof(buffer));
    if (count < 0) {
        if (!(events & EV_ERROR) && (errno == EAGAIN || errno == EINTR))
            return;
        edge_syslog(LOG_WARNING, "network configuration file subscription lost; restart required");
        ev_io_stop(loop, io);
        close(watch->file_fd);
        watch->file_fd = -1;
        return;
    }
    bool changed = false, network = false;
    for (size_t offset = 0; offset + sizeof(struct inotify_event) <= (size_t)count;) {
        const struct inotify_event *event = (const void *)(buffer + offset);
        if ((event->mask & IN_Q_OVERFLOW) ||
            (event->len &&
             ((event->wd == watch->config_watch &&
               (!strcmp(event->name, "network") || !strcmp(event->name, "dhcp") ||
                !strcmp(event->name, "mwan3") || !strcmp(event->name, "firewall") ||
                !strcmp(event->name, "wireless"))) ||
              (event->wd == watch->transaction_watch &&
               !strcmp(event->name, EDGE_NETWORK_PENDING_NAME))))) {
            changed = true;
            if ((event->mask & IN_Q_OVERFLOW) || !strcmp(event->name, "network"))
                network = true;
        }
        offset += sizeof(*event) + event->len;
    }
    if (network && watch->bus_open)
        watch->logical_changed(watch->context, true);
    if (changed)
        watch->inventory_changed(watch->context);
}

static void open_network_file_watch(edge_network_watch *watch) {
    watch->file_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    watch->config_watch = watch->transaction_watch = -1;
    if (watch->file_fd >= 0) {
        watch->config_watch = inotify_add_watch(watch->file_fd, "/etc/config",
                                               IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM);
        watch->transaction_watch = inotify_add_watch(watch->file_fd, EDGE_NETWORK_STATE_DIR,
                                                    IN_DELETE | IN_MOVED_FROM);
    }
    if (watch->config_watch < 0 || watch->transaction_watch < 0)
        edge_syslog(LOG_WARNING, "network configuration or transaction file events unavailable");
    if (watch->config_watch >= 0 || watch->transaction_watch >= 0) {
        ev_io_init(&watch->file_io, network_file_ready, watch->file_fd, EV_READ);
        watch->file_io.data = watch;
        ev_io_start(watch->loop, &watch->file_io);
    } else if (watch->file_fd >= 0) {
        close(watch->file_fd);
        watch->file_fd = -1;
    }
}

edge_network_watch *edge_network_watch_open(struct ev_loop *loop,
    void (*logical_changed)(void *context, bool available),
    void (*inventory_changed)(void *context), void (*uplink_recovered)(void *context),
    void *context, bool *ubus_available) {
    *ubus_available = false;
    edge_network_watch *watch = calloc(1U, sizeof(*watch));
    if (!watch)
        return NULL;
    watch->loop = loop;
    watch->logical_changed = logical_changed;
    watch->inventory_changed = inventory_changed;
    watch->uplink_recovered = uplink_recovered;
    watch->context = context;
    edge_job_init(&watch->worker, watch, network_ready, bus_timer, worker_exited);
    watch->route_fd = open_route_watch();
    if (watch->route_fd >= 0) {
        ev_io_init(&watch->route_io, route_ready, watch->route_fd, EV_READ);
        watch->route_io.data = watch;
        ev_io_start(loop, &watch->route_io);
    } else {
        edge_syslog(LOG_WARNING, "network link and address events unavailable");
    }
    open_network_file_watch(watch);
    start_worker(watch);
    return watch;
}

void edge_network_watch_close(edge_network_watch *watch) {
    if (!watch)
        return;
    edge_job_cancel(watch->loop, &watch->worker);
    if (watch->route_fd >= 0) {
        ev_io_stop(watch->loop, &watch->route_io);
        close(watch->route_fd);
    }
    if (watch->file_fd >= 0) {
        ev_io_stop(watch->loop, &watch->file_io);
        close(watch->file_fd);
    }
    free(watch);
}
