#include "edge_network.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <linux/rtnetlink.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>

#include <json-c/json.h>
#include <uci.h>
#include <ev.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <stdlib.h>

#include "edge_interface.h"
#include "edge_process.h"
#include "edge_util.h"

#define NETWORK_BOARD "/etc/board.json"
#define NETWORK_BACKUP "/tmp/edgenode/network.backup"
#define NETWORK_STATE_DIR "/tmp/edgenode"
#define NETWORK_PENDING_NAME "network.pending"
#define NETWORK_PENDING NETWORK_STATE_DIR "/" NETWORK_PENDING_NAME
#define NETWORK_CONFIRMED UINT64_MAX
#define NETWORK_ROLLED_BACK "/tmp/edgenode/network.rolled-back"
#define NETWORK_ROLLBACK_FAILED "/tmp/edgenode/network.rollback-failed"

#define NETWORK_RESTORE_ATTEMPTS 3U

typedef struct {
    uint8_t platform_id[16];
    uint8_t request_id[16];
} edge_network_marker;

typedef struct {
    edge_network_marker ids;
    uint64_t deadline_ms;
} edge_network_transaction;

static bool reload_network(void);
static bool restore_network_once(void);

static void set_error(char *output, size_t capacity, const char *message) {
    edge_set_error(output, capacity, message != NULL ? message : "network error");
}

bool edge_network_pending(void) {
    return access(NETWORK_PENDING, F_OK) == 0;
}

static bool parse_ipv4(const char *text, uint32_t *value) {
    struct in_addr address;
    if (text == NULL || inet_pton(AF_INET, text, &address) != 1)
        return false;
    *value = ntohl(address.s_addr);
    return true;
}

bool edge_network_validate_static(const char *ip, uint32_t prefix_length,
                                  const char *gateway, char *error, size_t error_size) {
    uint32_t address = 0U;
    if (!parse_ipv4(ip, &address)) {
        set_error(error, error_size, "static IPv4 address is invalid");
        return false;
    }
    if (prefix_length == 0U || prefix_length > 30U) {
        set_error(error, error_size, "static IPv4 prefix must be between 1 and 30");
        return false;
    }
    const uint32_t mask = 0xFFFFFFFFU << (32U - prefix_length);
    const uint32_t host = address & ~mask;
    if (host == 0U || host == ~mask) {
        set_error(error, error_size, "static IPv4 cannot be network or broadcast address");
        return false;
    }
    if (gateway != NULL && gateway[0] != '\0') {
        uint32_t gateway_value = 0U;
        if (!parse_ipv4(gateway, &gateway_value) ||
            (gateway_value & mask) != (address & mask) || gateway_value == address) {
            set_error(error, error_size, "gateway must be a different host in the subnet");
            return false;
        }
        const uint32_t gateway_host = gateway_value & ~mask;
        if (gateway_host == 0U || gateway_host == ~mask) {
            set_error(error, error_size, "gateway cannot be network or broadcast address");
            return false;
        }
    }
    return true;
}

static bool valid_section_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 15U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_')
            return false;
    return true;
}

static bool valid_device_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 32U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_' && *value != '-' &&
            *value != '.' && *value != ':')
            return false;
    return true;
}

static bool protected_device(const char *name, const char *protected_name) {
    if (edge_interface_is_managed_vpn(name))
        return true;
    if (name == NULL || protected_name == NULL || protected_name[0] == '\0')
        return false;
    const size_t length = strlen(protected_name);
    return strcmp(name, protected_name) == 0 ||
           (strncmp(name, protected_name, length) == 0 &&
            (name[length] == '.' || name[length] == ':'));
}

static bool request_modifies(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *logical_name) {
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (strcmp(config->logical_name, logical_name) == 0 ||
            (config->previous_logical_name[0] != '\0' &&
             strcmp(config->previous_logical_name, logical_name) == 0))
            return true;
    }
    return false;
}

typedef struct {
    const char *names[64];
    bool present[64];
    size_t count, missing;
    char bridges[8][IFNAMSIZ];
} network_selection;

static bool selection_has_device(const network_selection *selection, const char *name) {
    for (size_t index = 0; index < selection->count; ++index)
        if (strcmp(selection->names[index], name) == 0)
            return true;
    return false;
}

static bool selection_has_bridge(const network_selection *selection, const char *name) {
    for (size_t index = 0; index < sizeof(selection->bridges) / sizeof(selection->bridges[0]); ++index)
        if (selection->bridges[index][0] != '\0' && strcmp(selection->bridges[index], name) == 0)
            return true;
    return false;
}

static const char *next_device_token(const char **value, size_t *length) {
    const char *start = *value;
    while (isspace((unsigned char)*start))
        ++start;
    const char *end = start;
    while (*end != '\0' && !isspace((unsigned char)*end))
        ++end;
    *value = end;
    *length = (size_t)(end - start);
    return end != start ? start : NULL;
}

static size_t split_devices(const char *value, char output[][33], size_t capacity,
                            size_t count) {
    if (value == NULL)
        return count;
    size_t length;
    const char *token;
    while (count < capacity && (token = next_device_token(&value, &length)) != NULL) {
        if (length < 33U) {
            memcpy(output[count], token, length);
            output[count][length] = '\0';
            ++count;
        }
    }
    return count;
}

static size_t option_devices(struct uci_context *context, struct uci_section *section,
                             const char *name, char output[][33], size_t capacity,
                             size_t count) {
    struct uci_option *option = uci_lookup_option(context, section, name);
    if (option == NULL)
        return count;
    if (option->type == UCI_TYPE_STRING)
        return split_devices(option->v.string, output, capacity, count);
    if (option->type == UCI_TYPE_LIST) {
        struct uci_element *element;
        uci_foreach_element(&option->v.list, element) {
            count = split_devices(element->name, output, capacity, count);
            if (count == capacity)
                break;
        }
    }
    return count;
}

static bool section_type(struct uci_context *context, struct uci_section *section,
                         const char *type) {
    const char *option = uci_lookup_option_string(context, section, "type");
    return option != NULL && strcmp(option, type) == 0;
}

static bool unique_device_section(struct uci_context *context,
                                  struct uci_package *package, const char *device,
                                  struct uci_section **result) {
    *result = NULL;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "device") != 0)
            continue;
        const char *name = uci_lookup_option_string(context, section, "name");
        if (name == NULL || strcmp(name, device) != 0)
            continue;
        if (*result != NULL)
            return false;
        *result = section;
    }
    return true;
}

struct uci_section *edge_network_bridge_section(struct uci_context *context,
    struct uci_package *package, const char *device) {
    struct uci_section *section;
    return unique_device_section(context, package, device, &section) && section != NULL &&
           section_type(context, section, "bridge") ? section : NULL;
}

static bool switch_vlan_enabled(struct uci_context *context, struct uci_package *package,
                                const char *switch_name) {
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "switch") != 0)
            continue;
        const char *name = uci_lookup_option_string(context, section, "name");
        if (strcmp(element->name, switch_name) != 0 &&
            (name == NULL || strcmp(name, switch_name) != 0))
            continue;
        const char *enabled = uci_lookup_option_string(context, section, "enable_vlan");
        return enabled == NULL || strcmp(enabled, "1") == 0;
    }
    return false;
}

static bool vlan_id(const char *value, unsigned long *id) {
    if (value == NULL || !isdigit((unsigned char)value[0]))
        return false;
    char *end;
    const unsigned long number = strtoul(value, &end, 0);
    if (*end != '\0' || number == 0U || number >= 4095U)
        return false;
    *id = number;
    return true;
}

typedef enum { CPU_NOT_MEMBER, CPU_UNTAGGED, CPU_TAGGED } switch_cpu_mode;

static switch_cpu_mode cpu_port_mode(const char *ports, int cpu) {
    if (ports == NULL)
        return CPU_NOT_MEMBER;
    size_t length;
    const char *token;
    switch_cpu_mode mode = CPU_NOT_MEMBER;
    while ((token = next_device_token(&ports, &length)) != NULL) {
        if (!isdigit((unsigned char)*token))
            return CPU_NOT_MEMBER;
        char *end;
        const unsigned long port = strtoul(token, &end, 10);
        const bool tagged = end != ports;
        for (; end < ports; ++end)
            if (*end != 't')
                return CPU_NOT_MEMBER;
        if (port == (unsigned long)cpu)
            mode = tagged ? CPU_TAGGED : CPU_UNTAGGED;
    }
    return mode;
}

static bool switch_cpu_tagged(struct uci_context *context, struct uci_package *package,
                              const char *name, int cpu) {
    /* RT305x has one egress tag setting per port. swconfig applies VLAN
     * memberships first, then any explicit switch_port `untag` setting. */
    switch_cpu_mode mode = CPU_NOT_MEMBER, override = CPU_NOT_MEMBER;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        const char *device = uci_lookup_option_string(context, section, "device");
        if (device == NULL || strcmp(device, name) != 0)
            continue;
        if (strcmp(section->type, "switch_vlan") == 0) {
            unsigned long vid;
            if (!vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid))
                continue;
            const switch_cpu_mode member =
                cpu_port_mode(uci_lookup_option_string(context, section, "ports"), cpu);
            if (member != CPU_NOT_MEMBER)
                mode = member;
        } else if (strcmp(section->type, "switch_port") == 0) {
            const char *port = uci_lookup_option_string(context, section, "port");
            const char *untag = uci_lookup_option_string(context, section, "untag");
            if (port == NULL || !isdigit((unsigned char)port[0]) || untag == NULL)
                continue;
            char *end;
            if (strtoul(port, &end, 0) == (unsigned long)cpu && *end == '\0')
                override = strcmp(untag, "0") == 0 ? CPU_TAGGED : CPU_UNTAGGED;
        }
    }
    return (override != CPU_NOT_MEMBER ? override : mode) == CPU_TAGGED;
}

static bool vlan_device_compatible(struct uci_context *context, struct uci_package *package,
                                   const char *name, const char *parent, unsigned long vid) {
    struct uci_section *section;
    if (!unique_device_section(context, package, name, &section))
        return false;
    if (section == NULL)
        return true;
    const char *type = uci_lookup_option_string(context, section, "type");
    if (type == NULL || type[0] == '\0')
        return true;
    const char *ifname = uci_lookup_option_string(context, section, "ifname");
    unsigned long configured_vid;
    return strcmp(type, "8021q") == 0 && ifname != NULL && strcmp(ifname, parent) == 0 &&
           vlan_id(uci_lookup_option_string(context, section, "vid"), &configured_vid) &&
           configured_vid == vid;
}

/* board.json records which switch ports are CPU links and their Linux devices.
 * Use the current UCI memberships, not the factory roles: the RT305x switch
 * uses `vlan` as its on-wire VID, and only tags it on tagged CPU ports. */
static void visit_configured_vlans(struct uci_context *context, struct uci_package *package,
                                  bool (*visit)(const char *, void *), void *data) {
    const int fd = open(NETWORK_BOARD, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    struct json_object *board = json_object_from_fd(fd), *switches;
    close(fd);
    if (!json_object_object_get_ex(board, "switch", &switches) ||
        !json_object_is_type(switches, json_type_object))
        goto done;

    json_object_object_foreach(switches, name, topology) {
        struct json_object *ports;
        if (!switch_vlan_enabled(context, package, name) ||
            !json_object_object_get_ex(topology, "ports", &ports) ||
            !json_object_is_type(ports, json_type_array))
            continue;
        for (size_t index = 0; index < json_object_array_length(ports); ++index) {
            struct json_object *port = json_object_array_get_idx(ports, index), *device, *num;
            if (!json_object_object_get_ex(port, "device", &device) ||
                !json_object_is_type(device, json_type_string) ||
                !json_object_object_get_ex(port, "num", &num) ||
                !json_object_is_type(num, json_type_int))
                continue;
            const char *parent = json_object_get_string(device);
            const int cpu = json_object_get_int(num);
            if (cpu < 0 || !valid_device_name(parent) || if_nametoindex(parent) == 0U ||
                !switch_cpu_tagged(context, package, name, cpu))
                continue;
            struct uci_element *element;
            uci_foreach_element(&package->sections, element) {
                struct uci_section *section = uci_to_section(element);
                if (strcmp(section->type, "switch_vlan") != 0)
                    continue;
                const char *sw = uci_lookup_option_string(context, section, "device");
                unsigned long vid;
                if (sw == NULL || strcmp(sw, name) != 0 ||
                    !vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid) ||
                    cpu_port_mode(uci_lookup_option_string(context, section, "ports"), cpu) !=
                        CPU_TAGGED)
                    continue;
                char candidate[IFNAMSIZ];
                const int length = snprintf(candidate, sizeof(candidate), "%s.%lu", parent, vid);
                if (length > 0 && (size_t)length < sizeof(candidate) &&
                    vlan_device_compatible(context, package, candidate, parent, vid) &&
                    !visit(candidate, data))
                    goto done;
            }
        }
    }
done:
    json_object_put(board);
}

typedef struct {
    char (*names)[33];
    size_t count, capacity;
} vlan_names;

static bool store_vlan(const char *name, void *data) {
    vlan_names *output = data;
    strcpy(output->names[output->count++], name);
    return output->count < output->capacity;
}

size_t edge_network_configured_vlans(struct uci_context *context,
    struct uci_package *package, char names[][33], size_t capacity) {
    vlan_names output = { .names = names, .capacity = capacity };
    if (capacity != 0U)
        visit_configured_vlans(context, package, store_vlan, &output);
    return output.count;
}

static bool match_selected_vlan(const char *name, void *data) {
    network_selection *selection = data;
    for (size_t index = 0; index < selection->count; ++index)
        if (!selection->present[index] && strcmp(selection->names[index], name) == 0) {
            selection->present[index] = true;
            return --selection->missing != 0U;
        }
    return true;
}

static bool validate_devices(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size,
                             network_selection *selection) {
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (config->operation != iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT)
            continue;
        const pb_size_t count = config->bridge ? config->bridge_ports_count : 1U;
        for (pb_size_t item = 0; item < count; ++item) {
            const char *device = config->bridge ? config->bridge_ports[item] : config->device;
            if (!valid_device_name(device) || protected_device(device, protected_name)) {
                set_error(error, error_size,
                          "network request contains an invalid or protected 4G device");
                return false;
            }
            if (edge_interface_is_ap_device(device)) {
                /* Old reports included hotplug APs as bridge members. */
                if (config->bridge)
                    continue;
                set_error(error, error_size, "AP devices are attached by wireless configuration");
                return false;
            }
            if (selection_has_device(selection, device)) {
                set_error(error, error_size, "one device cannot be assigned to multiple interfaces");
                return false;
            }
            const bool present = if_nametoindex(device) != 0U;
            selection->missing += !present;
            selection->names[selection->count] = device;
            selection->present[selection->count++] = present;
        }
    }
    return true;
}

bool edge_network_interface_device(struct uci_context *context, struct uci_section *section,
                                    char device[33]) {
    if (!section || strcmp(section->type, "interface") ||
        !valid_section_name(section->e.name) || !strcmp(section->e.name, "loopback"))
        return false;
    const char *proto = uci_lookup_option_string(context, section, "proto");
    if (!proto || (strcmp(proto, "static") && strcmp(proto, "dhcp"))) return false;
    char devices[8][33] = {{0}};
    size_t count = option_devices(context, section, "device", devices, 8U, 0U);
    if (!count) count = option_devices(context, section, "ifname", devices, 8U, 0U);
    const char *type = uci_lookup_option_string(context, section, "type");
    if (type && !strcmp(type, "bridge"))
        snprintf(device, 33U, "br-%s", section->e.name);
    else if (count == 1U)
        snprintf(device, 33U, "%s", devices[0]);
    else return false;
    return valid_device_name(device);
}

typedef struct { char device[33], l3_device[33]; bool up; } edge_network_status;

static void network_status_reply(struct ubus_request *request, int type, struct blob_attr *message) {
    (void)type;
    static const struct blobmsg_policy policy[] = {
        {.name = "device", .type = BLOBMSG_TYPE_STRING},
        {.name = "l3_device", .type = BLOBMSG_TYPE_STRING},
        {.name = "up", .type = BLOBMSG_TYPE_BOOL},
    };
    struct blob_attr *fields[3] = {0};
    if (!message) return;
    blobmsg_parse(policy, 3, fields, blob_data(message), blob_len(message));
    edge_network_status *status = request->priv;
    if (fields[0] && strlen(blobmsg_get_string(fields[0])) < sizeof(status->device))
        snprintf(status->device, sizeof(status->device), "%s", blobmsg_get_string(fields[0]));
    if (fields[1] && strlen(blobmsg_get_string(fields[1])) < sizeof(status->l3_device))
        snprintf(status->l3_device, sizeof(status->l3_device), "%s", blobmsg_get_string(fields[1]));
    status->up = fields[2] && blobmsg_get_bool(fields[2]);
}

bool edge_network_gateway_resolve(const char *logical_name, bool runtime,
                                   char device[33], char *error, size_t error_size) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool found = false;
    if (context && valid_section_name(logical_name) &&
        uci_load(context, "network", &package) == UCI_OK) {
        struct uci_section *section = uci_lookup_section(context, package, logical_name);
        found = edge_network_interface_device(context, section, device);
    }
    if (package) uci_unload(context, package);
    if (context) uci_free_context(context);
    if (!found) {
        set_error(error, error_size, "gateway requires an existing UCI logical interface");
        return false;
    }
    if (!runtime) return true;
    struct ubus_context *bus = ubus_connect(NULL);
    char object[64];
    snprintf(object, sizeof(object), "network.interface.%s", logical_name);
    uint32_t id = 0;
    edge_network_status status = {0};
    const bool ok = bus && !ubus_lookup_id(bus, object, &id) &&
        !ubus_invoke(bus, id, "status", NULL, network_status_reply, &status, 1000);
    if (bus) ubus_free(bus);
    /* During reload netifd can still report the old device. Never keep serving
     * that device once UCI has assigned a different one to this identity. */
    if (!ok || !status.up || strcmp(status.device, device)) {
        set_error(error, error_size, "logical interface is down or its runtime device does not match UCI");
        return false;
    }
    const char *resolved = status.l3_device[0] ? status.l3_device : status.device;
    if (!valid_device_name(resolved) || strlen(resolved) >= IFNAMSIZ || !if_nametoindex(resolved)) {
        set_error(error, error_size, "logical interface has no usable L3 device");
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
    set_error(error, error_size, matches ? "legacy gateway device has ambiguous logical interfaces" :
        "legacy gateway device has no configured logical interface");
    return false;
}

struct edge_network_watch {
    struct ev_loop *loop;
    ev_io io, route_io, file_io;
    struct ubus_context bus;
    struct ubus_event_handler interface_event, config_event;
    void (*logical_changed)(void *context, bool available);
    void (*inventory_changed)(void *context);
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
            (event->len && ((event->wd == watch->config_watch && !strcmp(event->name, "network")) ||
            (event->wd == watch->transaction_watch && !strcmp(event->name, NETWORK_PENDING_NAME))))) {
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
        watch->transaction_watch = inotify_add_watch(watch->file_fd, NETWORK_STATE_DIR,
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
    void (*inventory_changed)(void *context), void *context, bool *ubus_available) {
    *ubus_available = false;
    edge_network_watch *watch = calloc(1U, sizeof(*watch));
    if (!watch)
        return NULL;
    watch->loop = loop;
    watch->logical_changed = logical_changed;
    watch->inventory_changed = inventory_changed;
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

static bool resolve_bridge_name(struct uci_context *context, struct uci_package *package,
    const iot_edge_v1_NetworkInterfaceConfig *config, char name[IFNAMSIZ]) {
    const char *source = config->previous_logical_name[0] != '\0'
        ? config->previous_logical_name : config->logical_name;
    struct uci_section *section = uci_lookup_section(context, package, source);
    struct uci_section *existing;
    if (section != NULL && strcmp(section->type, "interface") == 0) {
        char legacy_name[IFNAMSIZ];
        const char *device = NULL;
        if (section_type(context, section, "bridge")) {
            if (strlen(source) <= IFNAMSIZ - 4U) {
                snprintf(legacy_name, sizeof(legacy_name), "br-%.*s", IFNAMSIZ - 4, source);
                device = legacy_name;
            }
        } else {
            device = uci_lookup_option_string(context, section, "device");
            if (device == NULL)
                device = uci_lookup_option_string(context, section, "ifname");
        }
        if (device != NULL) {
            if (!unique_device_section(context, package, device, &existing))
                return false;
            if (existing != NULL && section_type(context, existing, "bridge")) {
                if (strlen(device) >= IFNAMSIZ || !valid_device_name(device))
                    return false;
                strcpy(name, device);
                return true;
            }
        }
    }
    snprintf(name, IFNAMSIZ, "br-%.*s", IFNAMSIZ - 4, config->logical_name);
    return unique_device_section(context, package, name, &existing) &&
           (existing == NULL || section_type(context, existing, "bridge"));
}

typedef struct {
    struct uci_context *context;
    struct uci_package *package;
    const network_selection *selection;
    const char *protected_name;
    bool modified;
} network_ownership;

static bool ownership_conflicts(const network_ownership *owner, const char *device) {
    return owner->modified
        ? protected_device(device, owner->protected_name)
        : selection_has_device(owner->selection, device) ||
          selection_has_bridge(owner->selection, device);
}

static bool option_ownership_conflicts(const network_ownership *owner,
    const struct uci_option *option, bool follow_bridge, bool vlan_ports);

static bool bridge_ownership_conflicts(const network_ownership *owner, const char *device) {
    struct uci_element *element;
    uci_foreach_element(&owner->package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        const bool vlan = strcmp(section->type, "bridge-vlan") == 0;
        if (!vlan && (strcmp(section->type, "device") != 0 ||
                      !section_type(owner->context, section, "bridge")))
            continue;
        const char *name = uci_lookup_option_string(owner->context, section,
                                                   vlan ? "device" : "name");
        if (name == NULL || name[0] == '\0')
            continue;
        const size_t length = strlen(name);
        if (strncmp(name, device, length) != 0 ||
            (device[length] != '\0' && device[length] != '.'))
            continue;
        if (ownership_conflicts(owner, name))
            return true;
        struct uci_option *ports = uci_lookup_option(owner->context, section, "ports");
        if (ports == NULL && !vlan)
            ports = uci_lookup_option(owner->context, section, "ifname");
        if (option_ownership_conflicts(owner, ports, false, vlan))
            return true;
    }
    return false;
}

static bool token_ownership_conflicts(const network_ownership *owner, const char *value,
                                      bool follow_bridge, bool vlan_ports) {
    size_t length;
    const char *token;
    while ((token = next_device_token(&value, &length)) != NULL) {
        if (vlan_ports) {
            const char *flags = memchr(token, ':', length);
            if (flags != NULL)
                length = (size_t)(flags - token);
        }
        char name[33];
        if (length == 0U || length >= sizeof(name))
            continue;
        memcpy(name, token, length);
        name[length] = '\0';
        if (ownership_conflicts(owner, name) ||
            (follow_bridge && bridge_ownership_conflicts(owner, name)))
            return true;
    }
    return false;
}

static bool option_ownership_conflicts(const network_ownership *owner,
    const struct uci_option *option, bool follow_bridge, bool vlan_ports) {
    if (option == NULL)
        return false;
    if (option->type == UCI_TYPE_STRING)
        return token_ownership_conflicts(owner, option->v.string, follow_bridge, vlan_ports);
    if (option->type == UCI_TYPE_LIST) {
        struct uci_element *item;
        uci_foreach_element(&option->v.list, item)
            if (token_ownership_conflicts(owner, item->name, follow_bridge, vlan_ports))
                return true;
    }
    return false;
}

static bool validate_existing_ownership(
    const iot_edge_v1_NetworkConfigRequest *request, const char *protected_name,
    char *error, size_t error_size, network_selection *selection) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (context == NULL || uci_load(context, "network", &package) != UCI_OK) {
        if (context != NULL)
            uci_free_context(context);
        set_error(error, error_size, "cannot read UCI network configuration");
        return false;
    }

    bool valid = false;
    if (selection->missing != 0U) {
        visit_configured_vlans(context, package, match_selected_vlan, selection);
        if (selection->missing != 0U) {
            set_error(error, error_size, "network request contains an unknown device");
            goto done;
        }
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (config->operation != iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT ||
            !config->bridge)
            continue;
        char name[IFNAMSIZ];
        if (!resolve_bridge_name(context, package, config, name) ||
            protected_device(name, protected_name) || selection_has_device(selection, name) ||
            selection_has_bridge(selection, name)) {
            set_error(error, error_size, "network request conflicts with a configured bridge name");
            goto done;
        }
        strcpy(selection->bridges[index], name);
    }

    network_ownership owner = { .context = context, .package = package,
        .selection = selection, .protected_name = protected_name };
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "interface") != 0)
            continue;
        owner.modified = request_modifies(request, element->name);
        const bool legacy = section_type(context, section, "bridge");
        struct uci_option *binding = uci_lookup_option(context, section, "device");
        if (binding == NULL)
            binding = uci_lookup_option(context, section, "ifname");
        bool conflict = option_ownership_conflicts(&owner, binding, true, false);
        if (legacy && !conflict) {
            struct uci_option *ports = uci_lookup_option(context, section, "ports");
            if (ports == NULL)
                ports = uci_lookup_option(context, section, "ifname");
            conflict = option_ownership_conflicts(&owner, ports, false, false);
        }
        if (conflict) {
            set_error(error, error_size, owner.modified
                ? "logical interface owns the protected 4G uplink"
                : "device is already owned by another UCI logical interface");
            goto done;
        }
    }
    valid = true;
done:
    uci_unload(context, package);
    uci_free_context(context);
    return valid;
}

static bool validate_request(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size,
                             network_selection *selection) {
    if (request == NULL || request->request_id.size != 16U ||
        request->interfaces_count == 0U || request->interfaces_count > 8U) {
        set_error(error, error_size,
                  "network request must contain between one and eight interfaces");
        return false;
    }
    if (request->rollback_timeout_sec < 30U ||
        request->rollback_timeout_sec > 300U) {
        set_error(error, error_size, "rollback timeout must be between 30 and 300 seconds");
        return false;
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (!valid_section_name(config->logical_name) ||
            strcmp(config->logical_name, "loopback") == 0) {
            set_error(error, error_size, "UCI logical interface name is invalid");
            return false;
        }
        if (config->previous_logical_name[0] != '\0' &&
            (config->operation !=
                 iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT ||
             !valid_section_name(config->previous_logical_name) ||
             strcmp(config->previous_logical_name, "loopback") == 0 ||
             strcmp(config->previous_logical_name, config->logical_name) == 0)) {
            set_error(error, error_size, "previous UCI logical interface name is invalid");
            return false;
        }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (strcmp(request->interfaces[previous].logical_name,
                       config->logical_name) == 0) {
                set_error(error, error_size, "logical interface is duplicated");
                return false;
            }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (config->previous_logical_name[0] != '\0' &&
                strcmp(request->interfaces[previous].previous_logical_name,
                       config->previous_logical_name) == 0) {
                set_error(error, error_size, "previous logical interface is duplicated");
                return false;
            }
        if (config->operation ==
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE)
            continue;
        if (config->operation !=
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT) {
            set_error(error, error_size, "network operation is invalid");
            return false;
        }
        if (config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP &&
            config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            set_error(error, error_size, "address mode must be DHCP or static");
            return false;
        }
        if (config->bridge) {
            if (strlen(config->logical_name) > 12U || config->device[0] != '\0' ||
                config->bridge_ports_count == 0U ||
                config->bridge_ports_count > 8U) {
                set_error(error, error_size, "bridge interface or member list is invalid");
                return false;
            }
        } else if (config->device[0] == '\0' ||
                   config->bridge_ports_count != 0U) {
            set_error(error, error_size, "non-bridge interface must use one device");
            return false;
        }
        if (config->mode ==
            iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            if (!edge_network_validate_static(config->ip, config->prefix_length,
                                              config->gateway, error, error_size))
                return false;
        } else if (config->ip[0] != '\0' || config->prefix_length != 0U ||
                   config->gateway[0] != '\0') {
            set_error(error, error_size, "DHCP interface cannot contain a static address");
            return false;
        }
    }
    return validate_devices(request, protected_name, error, error_size, selection) &&
           validate_existing_ownership(request, protected_name, error, error_size, selection);
}

static bool backup_network(void) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (context == NULL || uci_load(context, "network", &package) != UCI_OK) {
        if (context != NULL)
            uci_free_context(context);
        return false;
    }
    const int fd = open(NETWORK_BACKUP, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (output == NULL) {
        if (fd >= 0) {
            close(fd);
            unlink(NETWORK_BACKUP);
        }
        uci_unload(context, package);
        uci_free_context(context);
        return false;
    }
    const bool exported = uci_export(context, output, package, true) == UCI_OK &&
                          fflush(output) == 0 && fsync(fileno(output)) == 0;
    const bool closed = fclose(output) == 0;
    uci_unload(context, package);
    uci_free_context(context);
    if (!exported || !closed)
        unlink(NETWORK_BACKUP);
    return exported && closed;
}

static void prefix_to_mask(uint32_t prefix, char output[16]) {
    const uint32_t mask = htonl(0xFFFFFFFFU << (32U - prefix));
    (void)inet_ntop(AF_INET, &mask, output, 16U);
}

static bool set_option(struct uci_context *context, struct uci_package *package,
                       struct uci_section *section, const char *option,
                       const char *value) {
    struct uci_ptr ptr = {
        .p = package,
        .s = section,
        .option = option,
        .value = value,
    };
    return uci_set(context, &ptr) == UCI_OK;
}

static bool delete_option(struct uci_context *context, struct uci_package *package,
                          struct uci_section *section, const char *option) {
    struct uci_option *existing = uci_lookup_option(context, section, option);
    if (existing == NULL)
        return true;
    struct uci_ptr ptr = {
        .p = package,
        .s = section,
        .option = option,
        .o = existing,
    };
    return uci_delete(context, &ptr) == UCI_OK;
}

static bool add_list_option(struct uci_context *context, struct uci_package *package,
                            struct uci_section *section, const char *option,
                            const char *value) {
    struct uci_ptr ptr = {
        .p = package,
        .s = section,
        .option = option,
        .value = value,
    };
    return uci_add_list(context, &ptr) == UCI_OK;
}

static bool migrate_legacy_bridge_options(struct uci_context *context,
    struct uci_package *package, struct uci_section *interface, struct uci_section *bridge) {
    /* netifd used to read bridge/device settings from the logical section.
     * Preserve them on the new device without overriding an existing device option. */
    static const char *const options[] = {
        "stp", "forward_delay", "priority", "ageing_time", "hello_time", "max_age",
        "igmp_snooping", "bridge_empty", "multicast_querier", "hash_max", "robustness",
        "query_interval", "query_response_interval", "last_member_interval",
        "vlan_filtering", "stp_kernel", "stp_proto",
        "mtu", "mtu6", "macaddr", "txqueuelen", "enabled", "ipv6", "ip6segmentrouting",
        "promisc", "rpfilter", "acceptlocal", "igmpversion", "mldversion",
        "neighreachabletime", "neighgcstaletime", "dadtransmits", "multicast_to_unicast",
        "multicast_router", "multicast_fast_leave", "multicast", "learning", "unicast_flood",
        "sendredirects", "neighlocktime", "isolate", "drop_v4_unicast_in_l2_multicast",
        "drop_v6_unicast_in_l2_multicast", "drop_gratuitous_arp", "drop_unsolicited_na",
        "arp_accept", "auth", "auth_vlan", "speed", "duplex", "vlan", "pause", "asym_pause",
        "rxpause", "txpause", "autoneg", "gro", "conduit", "eee", "tags",
    };
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); ++i) {
        struct uci_option *option = uci_lookup_option(context, interface, options[i]);
        if (option == NULL || uci_lookup_option(context, bridge, options[i]) != NULL)
            continue;
        if (option->type == UCI_TYPE_STRING &&
            !set_option(context, package, bridge, options[i], option->v.string))
            return false;
        if (option->type == UCI_TYPE_LIST) {
            struct uci_element *item;
            uci_foreach_element(&option->v.list, item)
                if (!add_list_option(context, package, bridge, options[i], item->name))
                    return false;
        }
    }
    return true;
}

static bool apply_bridge(struct uci_context *context, struct uci_package *package,
    struct uci_section *interface, const iot_edge_v1_NetworkInterfaceConfig *config,
    const char *name) {
    struct uci_section *bridge;
    if (!unique_device_section(context, package, name, &bridge))
        return false;
    if (bridge == NULL) {
        if (uci_add_section(context, package, "device", &bridge) != UCI_OK ||
            !set_option(context, package, bridge, "name", name) ||
            !set_option(context, package, bridge, "type", "bridge"))
            return false;
    } else if (!section_type(context, bridge, "bridge")) {
        return false;
    }
    if (section_type(context, interface, "bridge") &&
        !migrate_legacy_bridge_options(context, package, interface, bridge))
        return false;
    if (!delete_option(context, package, bridge, "ports") ||
        !delete_option(context, package, bridge, "ifname"))
        return false;
    for (pb_size_t index = 0; index < config->bridge_ports_count; ++index) {
        const char *port = config->bridge_ports[index];
        if (!edge_interface_is_ap_device(port) &&
            !add_list_option(context, package, bridge, "ports", port))
            return false;
    }
    return true;
}

static bool apply_interface(struct uci_context *context,
                            struct uci_package *package,
                            const iot_edge_v1_NetworkInterfaceConfig *config,
                            const char *bridge_name) {
    if (config->operation ==
        iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE) {
        struct uci_section *existing =
            uci_lookup_section(context, package, config->logical_name);
        if (existing != NULL) {
            struct uci_ptr ptr = {.p = package, .s = existing};
            if (uci_delete(context, &ptr) != UCI_OK)
                return false;
        }
        return true;
    }

    if (config->previous_logical_name[0] != '\0') {
        struct uci_section *previous =
            uci_lookup_section(context, package, config->previous_logical_name);
        if (previous == NULL)
            return false;
        struct uci_ptr rename_ptr = {
            .p = package,
            .s = previous,
            .value = config->logical_name,
        };
        if (uci_rename(context, &rename_ptr) != UCI_OK)
            return false;
    }

    struct uci_ptr section_ptr = {
        .package = "network",
        .p = package,
        .section = config->logical_name,
        .value = "interface",
    };
    if (uci_set(context, &section_ptr) != UCI_OK)
        return false;
    struct uci_section *section =
        uci_lookup_section(context, package, config->logical_name);
    if (section == NULL)
        return false;

    const char *protocol =
        config->mode == iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC
            ? "static"
            : "dhcp";
    const bool was_legacy_bridge = section_type(context, section, "bridge");
    bool applied = (!config->bridge || apply_bridge(context, package, section, config, bridge_name)) &&
                   set_option(context, package, section, "proto", protocol) &&
                   set_option(context, package, section, "device",
                              config->bridge ? bridge_name : config->device) &&
                   delete_option(context, package, section, "ifname") &&
                   delete_option(context, package, section, "type") &&
                   (!was_legacy_bridge || delete_option(context, package, section, "ports"));
    if (config->mode ==
        iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
        char netmask[16];
        prefix_to_mask(config->prefix_length, netmask);
        applied = applied && set_option(context, package, section, "ipaddr", config->ip) &&
                  set_option(context, package, section, "netmask", netmask);
        applied = applied &&
                  (config->gateway[0] != '\0'
                       ? set_option(context, package, section, "gateway", config->gateway)
                       : delete_option(context, package, section, "gateway"));
    } else {
        applied = applied && delete_option(context, package, section, "ipaddr") &&
                  delete_option(context, package, section, "netmask") &&
                  delete_option(context, package, section, "gateway");
    }
    return applied;
}

bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size) {
    if (edge_network_pending()) {
        set_error(error, error_size, "another network change is waiting for confirmation");
        return false;
    }
    if (access(NETWORK_BACKUP, F_OK) == 0) {
        set_error(error, error_size, "previous network backup requires recovery");
        return false;
    }
    network_selection selection = {0};
    if (!validate_request(request, protected_device_name, error, error_size, &selection))
        return false;
    if (!backup_network()) {
        set_error(error, error_size, "cannot back up UCI network configuration");
        return false;
    }
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool applied = context != NULL && uci_load(context, "network", &package) == UCI_OK;
    for (pb_size_t index = 0; index < request->interfaces_count && applied; ++index)
        applied = apply_interface(context, package, &request->interfaces[index],
                                  selection.bridges[index]);
    if (applied)
        applied = uci_save(context, package) == UCI_OK &&
                  uci_commit(context, &package, false) == UCI_OK;
    if (package != NULL)
        uci_unload(context, package);
    if (context != NULL)
        uci_free_context(context);
    if (!applied) {
        if (restore_network_once()) {
            unlink(NETWORK_BACKUP);
            set_error(error, error_size, "UCI rejected the network configuration");
        } else {
            set_error(error, error_size,
                      "UCI rejected the network configuration; rollback failed, backup retained");
        }
        return false;
    }
    return true;
}

static bool restore_network_once(void) {
    FILE *input = fopen(NETWORK_BACKUP, "r");
    if (input == NULL)
        return false;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool restored = context != NULL &&
                    uci_import(context, input, "network", &package, true) == UCI_OK &&
                    package != NULL && !ferror(input);
    const bool closed = fclose(input) == 0;
    /* Imported packages have no path or delta backing. Overwrite commit assigns
     * the configured path and writes the complete backup, rather than merging
     * the rejected transaction's changes back into it. */
    if (restored && closed)
        restored = uci_commit(context, &package, true) == UCI_OK;
    else
        restored = false;
    if (package != NULL) {
        uci_unload(context, package);
        package = NULL;
    }
    if (restored) {
        /* A failed prepare commit can leave saved deltas. Drop those too, or
         * the next UCI load would reapply the rejected configuration. */
        struct uci_ptr ptr = {.package = "network"};
        restored = uci_revert(context, &ptr) == UCI_OK;
        if (ptr.p != NULL)
            uci_unload(context, ptr.p);
    }
    if (context != NULL)
        uci_free_context(context);
    if (!restored)
        return false;
    return reload_network();
}

static bool reload_network(void) {
    const char *reload[] = {"/etc/init.d/network", "reload", NULL};
    return edge_process_run(reload, -1, -1) == 0;
}

static bool restore_network(void) {
    for (unsigned attempt = 0U; attempt < NETWORK_RESTORE_ATTEMPTS; ++attempt) {
        if (attempt != 0U)
            sleep(1U);
        if (restore_network_once())
            return true;
    }
    return false;
}

static bool write_marker(const char *path, const edge_network_marker *marker) {
    const int output = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (output < 0)
        return false;
    const bool written = write(output, marker, sizeof(*marker)) ==
                         (ssize_t)sizeof(*marker);
    close(output);
    return written;
}

static bool read_marker(const char *path, edge_network_marker *marker) {
    const int input = open(path, O_RDONLY | O_CLOEXEC);
    if (input < 0)
        return false;
    const bool read_ok = read(input, marker, sizeof(*marker)) ==
                         (ssize_t)sizeof(*marker);
    close(input);
    return read_ok;
}

static bool pending_lock(int fd, int operation) {
    int result;
    do {
        result = flock(fd, operation);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool set_deadline(int fd, uint64_t deadline) {
    return pwrite(fd, &deadline, sizeof(deadline),
                  offsetof(edge_network_transaction, deadline_ms)) ==
           (ssize_t)sizeof(deadline);
}

/* The detached worker keeps the pending inode across daemon reloads/stops.
 * Its exclusive lock is released only while accepting confirmation. */
static bool wait_for_confirmation(int fd, uint32_t timeout_sec) {
    const uint64_t started_ms = edge_monotonic_ms();
    const uint64_t deadline = started_ms + (uint64_t)timeout_sec * 1000U;
    if (!started_ms || !set_deadline(fd, deadline))
        return false;
    for (;;) {
        (void)pending_lock(fd, LOCK_UN);
        sleep(1U);
        if (!pending_lock(fd, LOCK_EX))
            return false;

        uint64_t state;
        if (pread(fd, &state, sizeof(state),
                  offsetof(edge_network_transaction, deadline_ms)) ==
                (ssize_t)sizeof(state) && state == NETWORK_CONFIRMED)
            return true;
        const uint64_t now_ms = edge_monotonic_ms();
        if (!now_ms || now_ms >= deadline)
            return false;
    }
}

static bool finish_rollback(const edge_network_marker *marker, bool restored) {
    if (restored)
        unlink(NETWORK_BACKUP);
    const bool reported = write_marker(
        restored ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED, marker);
    /* Failed recovery must not gate other mutations forever. The retained
     * backup independently prevents another network apply from replacing it. */
    unlink(NETWORK_PENDING);
    return restored && reported;
}

bool edge_network_activate(uint32_t rollback_timeout_sec,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]) {
    if (rollback_timeout_sec < 30U || rollback_timeout_sec > 300U ||
        platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction = {0};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request_id, 16U);
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno != EEXIST)
            (void)finish_rollback(&transaction.ids, restore_network_once());
        return false;
    }
    if (!pending_lock(fd, LOCK_EX) ||
        write(fd, &transaction, sizeof(transaction)) != (ssize_t)sizeof(transaction)) {
        (void)finish_rollback(&transaction.ids, restore_network_once());
        close(fd);
        return false;
    }
    const int worker = edge_process_detach();
    if (worker < 0)
        (void)finish_rollback(&transaction.ids, restore_network_once());
    if (worker == 0) {
        edge_process_close_inherited_fds(fd);
        sleep(1U);
        if (reload_network() && wait_for_confirmation(fd, rollback_timeout_sec)) {
            unlink(NETWORK_BACKUP);
            unlink(NETWORK_PENDING);
            _exit(0);
        }
        _exit(finish_rollback(&transaction.ids, restore_network()) ? 0 : 1);
    }
    close(fd);
    return worker > 0;
}

static int open_confirmation(const uint8_t platform_id[16],
                             edge_network_transaction *transaction) {
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat status;
    if (pending_lock(fd, LOCK_EX | LOCK_NB) &&
        read(fd, transaction, sizeof(*transaction)) == (ssize_t)sizeof(*transaction) &&
        transaction->deadline_ms != NETWORK_CONFIRMED &&
        memcmp(transaction->ids.platform_id, platform_id, 16U) == 0 &&
        fstat(fd, &status) == 0 && status.st_nlink != 0) {
        const uint64_t now_ms = edge_monotonic_ms();
        if (now_ms && now_ms < transaction->deadline_ms)
            return fd;
    }
    close(fd);
    return -1;
}

bool edge_network_probe_ready(const uint8_t platform_id[16], uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    memcpy(request_id, transaction.ids.request_id, 16U);
    close(fd);
    return true;
}

bool edge_network_confirm(const uint8_t platform_id[16], const uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    const bool confirmed = memcmp(transaction.ids.request_id, request_id, 16U) == 0 &&
                           set_deadline(fd, NETWORK_CONFIRMED);
    close(fd);
    return confirmed;
}

bool edge_network_take_rollback(uint8_t platform_id[16],
                                uint8_t request_id[16], bool *restored) {
    if (platform_id == NULL || request_id == NULL || restored == NULL ||
        edge_network_pending())
        return false;
    edge_network_marker marker;
    const bool succeeded = read_marker(NETWORK_ROLLED_BACK, &marker);
    if (!succeeded && !read_marker(NETWORK_ROLLBACK_FAILED, &marker))
        return false;
    if (unlink(succeeded ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED) != 0)
        return false;
    memcpy(platform_id, marker.platform_id, 16U);
    memcpy(request_id, marker.request_id, 16U);
    *restored = succeeded;
    return true;
}
