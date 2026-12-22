#define _GNU_SOURCE

#include "edge_acquisition_transport_internal.h"
#include "edge_util.h"

#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define EDGE_LINK_EVENT_BUFFER_SIZE 8192U

int edge_acq_open_link_monitor(void) {
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
        return -1;
    const struct sockaddr_nl address = {
        .nl_family = AF_NETLINK,
        .nl_groups = RTMGRP_LINK,
    };
    if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool parse_link_event(const struct nlmsghdr *message, char name[IFNAMSIZ],
                             bool *up) {
    if ((message->nlmsg_type != RTM_NEWLINK && message->nlmsg_type != RTM_DELLINK) ||
        message->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifinfomsg)))
        return false;
    const struct ifinfomsg *info = NLMSG_DATA(message);
    name[0] = '\0';
    bool carrier_known = false;
    bool carrier = false;
    int remaining = (int)message->nlmsg_len - NLMSG_LENGTH(sizeof(*info));
    for (const struct rtattr *attribute = IFLA_RTA(info); RTA_OK(attribute, remaining);
         attribute = RTA_NEXT(attribute, remaining)) {
        if (attribute->rta_type == IFLA_IFNAME) {
            const size_t size = RTA_PAYLOAD(attribute);
            if (size == 0U)
                continue;
            const size_t copy = size < IFNAMSIZ ? size : IFNAMSIZ - 1U;
            memcpy(name, RTA_DATA(attribute), copy);
            name[copy] = '\0';
        } else if (attribute->rta_type == IFLA_CARRIER &&
                   RTA_PAYLOAD(attribute) >= sizeof(uint8_t)) {
            carrier = *(const uint8_t *)RTA_DATA(attribute) != 0U;
            carrier_known = true;
        }
    }
    if (name[0] == '\0' && message->nlmsg_type != RTM_DELLINK &&
        if_indextoname((unsigned)info->ifi_index, name) == NULL)
        return false;
    if (name[0] == '\0')
        return false;
    *up = message->nlmsg_type == RTM_DELLINK
              ? false
              : carrier_known ? carrier : (info->ifi_flags & IFF_RUNNING) != 0;
    return true;
}

static bool link_event_matches_device(const edge_acquisition_device *device,
                                      const char *name) {
    const iot_edge_v1_EndpointConfig *endpoint = device->endpoint;
    if (device->link != NULL &&
        device->endpoint->mode == iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER)
        endpoint = device->link->endpoint;
    if (endpoint == NULL || endpoint->interface_name[0] == '\0')
        return false;
    if (strcmp(endpoint->interface_name, name) == 0)
        return true;
    char path[128];
    const int size = snprintf(path, sizeof(path), "/sys/class/net/%s/brif/%s",
                              endpoint->interface_name, name);
    return size > 0 && (size_t)size < sizeof(path) && access(path, F_OK) == 0;
}

static void handle_link_state(edge_acquisition_device *devices, size_t count,
                              const char *name, bool up) {
    for (size_t index = 0U; index < count; ++index) {
        edge_acquisition_device *device = &devices[index];
        if (device->endpoint->transport != iot_edge_v1_Transport_TRANSPORT_ETHERNET ||
            !link_event_matches_device(device, name))
            continue;
        const bool changed = !device->link_state_known || device->link_up != up;
        device->link_state_known = true;
        device->link_up = up;
        if (!changed)
            continue;
        char detail[192];
        edge_acq_device_detail(device, "link", detail, sizeof(detail));
        if (!up) {
            /* A physical link loss is an external transport event, not a
             * Modbus protocol timeout. Reset the stale socket so the next
             * carrier-up event can use the normal connect path. */
            device->driver->reset(device);
            close_fd(&device->link->fd);
            close_fd(&device->link->listen_fd);
            edge_copy_text(device->last_error, sizeof(device->last_error),
                           "network link down");
            device->last_io_result = EDGE_IO_OFFLINE;
            device->has_last_io_result = true;
            device->last_io_log_ms = edge_realtime_ms();
            edge_log_write("warn", "network", "device network link down", detail);
            edge_log_local_fault(device->platform_id, device->config->device_id.bytes,
                                 (unsigned)device->config->protocol,
                                 EDGE_LOCAL_FAULT_NETWORK, 1U);
        } else {
            device->last_error[0] = '\0';
            device->has_last_io_result = false;
            edge_log_write("info", "network", "device network link up", detail);
        }
    }
}

void edge_acq_drain_link_events(edge_acquisition_device *devices, size_t count, int link_fd) {
    _Alignas(struct nlmsghdr) uint8_t buffer[EDGE_LINK_EVENT_BUFFER_SIZE];
    for (;;) {
        const ssize_t size = recv(link_fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            return;
        unsigned int remaining = (unsigned int)size;
        for (struct nlmsghdr *message = (struct nlmsghdr *)buffer;
             NLMSG_OK(message, remaining);
             message = NLMSG_NEXT(message, remaining)) {
            char name[IFNAMSIZ];
            bool up;
            if (parse_link_event(message, name, &up))
                handle_link_state(devices, count, name, up);
        }
    }
}
