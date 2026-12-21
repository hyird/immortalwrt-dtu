#include "edge_network.h"

#include <errno.h>
#include <net/if.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <syslog.h>
#include <unistd.h>

#include <ev.h>
#include <libubox/blobmsg.h>
#include <libubus.h>
#include <uci.h>

#include "edge_network_internal.h"
#include "edge_paths.h"

typedef struct {
    char device[33], l3_device[33];
    bool up, dhcp, ipv4;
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
    if (fields[0] && strlen(blobmsg_get_string(fields[0])) < sizeof(status->device))
        snprintf(status->device, sizeof(status->device), "%s", blobmsg_get_string(fields[0]));
    if (fields[1] && strlen(blobmsg_get_string(fields[1])) < sizeof(status->l3_device))
        snprintf(status->l3_device, sizeof(status->l3_device), "%s", blobmsg_get_string(fields[1]));
    status->up = fields[2] && blobmsg_get_bool(fields[2]);
    status->dhcp = fields[3] && !strcmp(blobmsg_get_string(fields[3]), "dhcp");
    status->ipv4 = status->dhcp && fields[4] && has_management_ipv4(fields[4]);
}

static bool read_network_status(const char *logical_name, edge_net_status *status) {
    struct ubus_context *bus = ubus_connect(NULL);
    char object[64];
    snprintf(object, sizeof(object), "network.interface.%s", logical_name);
    uint32_t id;
    const bool ok = bus && !ubus_lookup_id(bus, object, &id) &&
        !ubus_invoke(bus, id, "status", NULL, network_status_reply, status, 250);
    if (bus)
        ubus_free(bus);
    return ok;
}

bool edge_net_switch_management_ready(void) {
    edge_net_status status = {0};
    return read_network_status("lan", &status) && status.up && status.ipv4 &&
           !strcmp(status.device, "br-lan") && !strcmp(status.l3_device, "br-lan");
}

bool edge_network_gateway_resolve(const char *logical_name, bool runtime,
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
    edge_net_status status = {0};
    if (!read_network_status(logical_name, &status) || !status.up || strcmp(status.device, device)) {
        edge_net_set_error(error, error_size,
                           "logical interface is down or its runtime device does not match UCI");
        return false;
    }
    const char *resolved = status.l3_device[0] ? status.l3_device : status.device;
    if (!edge_net_valid_device_name(resolved) || strlen(resolved) >= IFNAMSIZ ||
        !if_nametoindex(resolved)) {
        edge_net_set_error(error, error_size, "logical interface has no usable L3 device");
        return false;
    }
    snprintf(device, 33U, "%s", resolved);
    return true;
}

bool edge_network_gateway_migrate(const char *previous, char logical_name[33],
                                  char *error, size_t error_size) {
    char device[33];
    if (edge_network_gateway_resolve(previous, false, device, NULL, 0U)) {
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

struct edge_network_watch {
    struct ev_loop *loop;
    ev_io io, route_io, file_io;
    struct ubus_context bus;
    struct ubus_event_handler interface_event, config_event, uplink_event;
    void (*logical_changed)(void *context, bool available);
    void (*inventory_changed)(void *context);
    void (*uplink_recovered)(void *context);
    void *context;
    bool bus_open;
    int route_fd;
    int file_fd, config_watch, transaction_watch;
};

static void network_event(struct ubus_context *bus, struct ubus_event_handler *handler,
                          const char *type, struct blob_attr *message) {
    (void)handler; (void)type; (void)message;
    edge_network_watch *watch = container_of(bus, edge_network_watch, bus);
    watch->logical_changed(watch->context, true);
    watch->inventory_changed(watch->context);
}

static void uplink_event(struct ubus_context *bus, struct ubus_event_handler *handler,
                         const char *type, struct blob_attr *message) {
    (void)handler; (void)type; (void)message;
    edge_network_watch *watch = container_of(bus, edge_network_watch, bus);
    watch->uplink_recovered(watch->context);
}

static void network_lost(struct ubus_context *bus) {
    edge_network_watch *watch = container_of(bus, edge_network_watch, bus);
    ev_io_stop(watch->loop, &watch->io);
    watch->logical_changed(watch->context, false);
}

static void network_ready(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    edge_network_watch *watch = io->data;
    if (events & EV_ERROR) network_lost(&watch->bus);
    else ubus_handle_event(&watch->bus);
}

static void route_ready(struct ev_loop *loop, ev_io *io, int events) {
    edge_network_watch *watch = io->data;
    bool changed = false;
    char ignored;
    for (unsigned count = 0; count < 32U && !(events & EV_ERROR); ++count) {
        const ssize_t size = recv(watch->route_fd, &ignored, sizeof(ignored), MSG_TRUNC);
        if (size >= 0 || errno == ENOBUFS) {
            changed = true;
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            events |= EV_ERROR;
        break;
    }
    if (events & EV_ERROR) {
        syslog(LOG_WARNING, "network route subscription lost; restart required");
        ev_io_stop(loop, io);
        close(watch->route_fd);
        watch->route_fd = -1;
    }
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
        syslog(LOG_WARNING, "network configuration file subscription lost; restart required");
        ev_io_stop(loop, io);
        close(watch->file_fd);
        watch->file_fd = -1;
        return;
    }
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
            watch->inventory_changed(watch->context);
            return;
        }
        offset += sizeof(*event) + event->len;
    }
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
        syslog(LOG_WARNING, "network configuration or transaction file events unavailable");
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
    if (ubus_connect_ctx(&watch->bus, NULL) == 0) {
        watch->bus.connection_lost = network_lost;
        watch->interface_event.cb = watch->config_event.cb = network_event;
        if (ubus_register_event_handler(&watch->bus, &watch->interface_event, "network.interface") ||
            ubus_register_event_handler(&watch->bus, &watch->config_event, "config.change")) {
            ubus_shutdown(&watch->bus);
        } else {
            watch->bus_open = *ubus_available = true;
            ev_io_init(&watch->io, network_ready, watch->bus.sock.fd, EV_READ);
            watch->io.data = watch;
            ev_io_start(loop, &watch->io);
            if (watch->uplink_recovered) {
                watch->uplink_event.cb = uplink_event;
                if (ubus_register_event_handler(&watch->bus, &watch->uplink_event,
                                                "edgenode.uplink"))
                    syslog(LOG_WARNING, "mwan3 uplink recovery events unavailable");
            }
        }
    }
    watch->route_fd = open_route_watch();
    if (watch->route_fd >= 0) {
        ev_io_init(&watch->route_io, route_ready, watch->route_fd, EV_READ);
        watch->route_io.data = watch;
        ev_io_start(loop, &watch->route_io);
    } else {
        syslog(LOG_WARNING, "network link and address events unavailable");
    }
    open_network_file_watch(watch);
    if (!watch->bus_open && watch->route_fd < 0 && watch->file_fd < 0) {
        free(watch);
        return NULL;
    }
    return watch;
}

void edge_network_watch_close(edge_network_watch *watch) {
    if (!watch)
        return;
    if (watch->bus_open) {
        ev_io_stop(watch->loop, &watch->io);
        ubus_shutdown(&watch->bus);
    }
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
