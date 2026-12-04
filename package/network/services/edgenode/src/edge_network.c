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
#define DHCP_BACKUP "/tmp/edgenode/dhcp.backup"
#define MWAN3_BACKUP "/tmp/edgenode/mwan3.backup"
#define MWAN3_SERVICE "/etc/init.d/mwan3"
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
    bool switch_mode;
} edge_network_transaction;

static bool reload_network(bool switch_mode, bool restoring);
static bool restore_network_once(bool switch_mode);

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

/* config_get also reads a singleton UCI list as a scalar. */
static const char *dhcp_option(struct uci_context *context, struct uci_section *section,
                              const char *name, const char *fallback) {
    struct uci_option *option = section != NULL ? uci_lookup_option(context, section, name) : NULL;
    if (option == NULL)
        return fallback;
    const char *value;
    if (option->type == UCI_TYPE_STRING) {
        value = option->v.string;
    } else {
        struct uci_list *list = &option->v.list;
        if (uci_list_empty(list) || list->next != list->prev)
            return NULL;
        value = list_to_element(list->next)->name;
    }
    return *value != '\0' ? value : fallback;
}

static bool unique_dhcp_section(struct uci_context *context, struct uci_package *package,
                                const char *logical, struct uci_section **result) {
    *result = NULL;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "dhcp") != 0)
            continue;
        const char *interface = dhcp_option(context, section, "interface", NULL);
        if (interface == NULL || strcmp(interface, logical) != 0)
            continue;
        if (*result != NULL)
            return false;
        *result = section;
    }
    return true;
}

static bool dhcp_ignored(struct uci_context *context, struct uci_section *section) {
    const char *value = dhcp_option(context, section, "ignore", "");
    return value != NULL &&
           (strcmp(value, "1") == 0 || strcmp(value, "on") == 0 ||
            strcmp(value, "true") == 0 || strcmp(value, "yes") == 0 ||
            strcmp(value, "enabled") == 0);
}

bool edge_network_dhcp_server(struct uci_context *context, struct uci_package *package,
                             const char *logical, bool static_ipv4, bool *enabled) {
    struct uci_section *section;
    if (package == NULL || !unique_dhcp_section(context, package, logical, &section))
        return false;
    const char *mode = dhcp_option(context, section, "dhcpv4", "");
    if (mode == NULL)
        return false;
    *enabled = static_ipv4 && section != NULL && !dhcp_ignored(context, section) &&
               strcmp(mode, "disabled") != 0;
    return true;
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

typedef struct {
    char device[33], l3_device[33];
    bool up, dhcp, ipv4;
} edge_network_status;

static bool has_management_ipv4(struct blob_attr *addresses) {
    static const struct blobmsg_policy policy = {.name = "address", .type = BLOBMSG_TYPE_STRING};
    struct blob_attr *item;
    size_t remaining;
    blobmsg_for_each_attr(item, addresses, remaining) {
        struct blob_attr *address = NULL;
        uint32_t ipv4;
        if (blobmsg_type(item) == BLOBMSG_TYPE_TABLE &&
            !blobmsg_parse(&policy, 1, &address, blobmsg_data(item), blobmsg_data_len(item)) &&
            address && parse_ipv4(blobmsg_get_string(address), &ipv4) &&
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
    edge_network_status *status = request->priv;
    if (fields[0] && strlen(blobmsg_get_string(fields[0])) < sizeof(status->device))
        snprintf(status->device, sizeof(status->device), "%s", blobmsg_get_string(fields[0]));
    if (fields[1] && strlen(blobmsg_get_string(fields[1])) < sizeof(status->l3_device))
        snprintf(status->l3_device, sizeof(status->l3_device), "%s", blobmsg_get_string(fields[1]));
    status->up = fields[2] && blobmsg_get_bool(fields[2]);
    status->dhcp = fields[3] && !strcmp(blobmsg_get_string(fields[3]), "dhcp");
    status->ipv4 = status->dhcp && fields[4] && has_management_ipv4(fields[4]);
}

static bool read_network_status(const char *logical_name, edge_network_status *status) {
    struct ubus_context *bus = ubus_connect(NULL);
    char object[64];
    snprintf(object, sizeof(object), "network.interface.%s", logical_name);
    uint32_t id;
    const bool ok = bus && !ubus_lookup_id(bus, object, &id) &&
        !ubus_invoke(bus, id, "status", NULL, network_status_reply, status, 1000);
    if (bus)
        ubus_free(bus);
    return ok;
}

static bool switch_management_ready(void) {
    edge_network_status status = {0};
    return read_network_status("lan", &status) && status.up && status.ipv4 &&
           !strcmp(status.device, "br-lan") && !strcmp(status.l3_device, "br-lan");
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
    /* During reload netifd can still report the old device. */
    edge_network_status status = {0};
    if (!read_network_status(logical_name, &status) || !status.up || strcmp(status.device, device)) {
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
               !strcmp(event->name, NETWORK_PENDING_NAME))))) {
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
    bool modified, descendants;
} network_ownership;

static bool ownership_conflicts(const network_ownership *owner, const char *device) {
    if (owner->modified)
        return protected_device(device, owner->protected_name);
    if (selection_has_device(owner->selection, device) ||
        selection_has_bridge(owner->selection, device))
        return true;
    if (owner->descendants)
        for (size_t i = 0; i < owner->selection->count; ++i) {
            const char *parent = owner->selection->names[i];
            const size_t length = strlen(parent);
            if (!strncmp(parent, device, length) &&
                (device[length] == '.' || device[length] == ':'))
                return true;
        }
    return false;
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
    struct uci_context *context, struct uci_package *package,
    const iot_edge_v1_NetworkConfigRequest *request, const char *protected_name,
    char *error, size_t error_size, network_selection *selection) {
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
    return valid;
}

static bool validate_interfaces(struct uci_context *context, struct uci_package *package,
                             const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size,
                             network_selection *selection) {
    if (request->interfaces_count == 0U || request->interfaces_count > 8U) {
        set_error(error, error_size, "network request must contain between one and eight interfaces");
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
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE) {
            if (config->has_dhcp_server) {
                set_error(error, error_size, "DHCPv4 server setting requires an interface upsert");
                return false;
            }
            continue;
        }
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
        if (config->has_dhcp_server && config->dhcp_server &&
            config->mode != iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            set_error(error, error_size, "DHCPv4 server requires static IPv4");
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
           validate_existing_ownership(context, package, request, protected_name,
                                       error, error_size, selection);
}

static bool backup_package(struct uci_context *context, struct uci_package *package,
                           const char *path) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (output == NULL) {
        if (fd >= 0) {
            close(fd);
            unlink(path);
        }
        return false;
    }
    const bool exported = uci_export(context, output, package, true) == UCI_OK &&
                          fflush(output) == 0 && fsync(fileno(output)) == 0;
    const bool closed = fclose(output) == 0;
    if (!exported || !closed)
        unlink(path);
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

static bool parse_uint32(const char *text, int base, uint32_t *value) {
    /* ipcalc's assert_uint32 rejects non-normalized decimal limit/prefix
     * values. The start offset goes through dhcp_calc first. */
    if (text == NULL || !isdigit((unsigned char)*text) ||
        (base == 10 && text[0] == '0' && text[1] != '\0'))
        return false;
    char *end;
    errno = 0;
    const unsigned long long number = strtoull(text, &end, base);
    if (errno != 0 || *end != '\0' || number > UINT32_MAX)
        return false;
    *value = (uint32_t)number;
    return true;
}

static bool dhcp_pool_usable(struct uci_context *context, struct uci_section *section,
                             const iot_edge_v1_NetworkInterfaceConfig *config) {
    const char *start_text = dhcp_option(context, section, "start", "100");
    const char *limit_text = dhcp_option(context, section, "limit", "150");
    const char *mask_text = dhcp_option(context, section, "netmask", "");
    uint32_t address, start, limit;
    if (!parse_ipv4(config->ip, &address) ||
        (!parse_uint32(start_text, 0, &start) && !parse_ipv4(start_text, &start)) ||
        !parse_uint32(limit_text, 10, &limit) || limit == 0U || mask_text == NULL)
        return false;

    uint32_t hostmask = UINT32_MAX >> config->prefix_length;
    if (*mask_text != '\0') {
        uint32_t mask, prefix;
        if (parse_ipv4(mask_text, &mask)) {
            hostmask = ~mask;
            if ((hostmask & (hostmask + 1U)) != 0U)
                return false;
        } else if (parse_uint32(mask_text, 10, &prefix) && prefix <= 32U) {
            hostmask = prefix == 32U ? 0U : UINT32_MAX >> prefix;
        } else {
            return false;
        }
    }

    /* dnsmasq passes these offsets to ipcalc.sh, which masks start into the
     * subnet rather than requiring the offset to be below the host count. */
    const uint32_t host = address & hostmask;
    const uint32_t lower = hostmask >= 3U ? 1U : 0U;
    const uint32_t upper = hostmask - lower;
    uint64_t first = start & hostmask;
    if (first < lower)
        first = lower;
    if (first == host)
        ++first;
    uint64_t last = first + limit - 1U;
    if (last > upper)
        last = upper;
    if (last == host) {
        if (last == 0U)
            return false;
        --last;
    }
    if (first > last)
        return false;
    uint32_t gateway;
    return first != last || !parse_ipv4(config->gateway, &gateway) ||
           ((address & ~hostmask) | (uint32_t)first) != gateway;
}

static bool dhcp_ipv6_inactive(struct uci_context *context, struct uci_section *section) {
    const char *const names[] = {"ra", "dhcpv6", "ndp"};
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); ++index) {
        const char *mode = dhcp_option(context, section, names[index], "disabled");
        if (mode == NULL || strcmp(mode, "disabled") != 0)
            return false;
    }
    return true;
}

/* Stage changes without saving a delta. Retarget an existing section on
 * rename; on deletion remove its binding so a reused name cannot serve it. */
static bool stage_dhcp(struct uci_context *context, struct uci_package **package,
                       const iot_edge_v1_NetworkConfigRequest *request, bool *changed,
                       char *error, size_t error_size) {
    bool attempted_load = false;
    int loaded = UCI_ERR_NOTFOUND;
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        const bool deleting =
            config->operation == iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
        const bool renaming = config->previous_logical_name[0] != '\0';
        if (!deleting && !renaming && !config->has_dhcp_server)
            continue;
        if (!attempted_load) {
            loaded = uci_load(context, "dhcp", package);
            attempted_load = true;
        }
        if (loaded != UCI_OK) {
            if (loaded == UCI_ERR_NOTFOUND && !config->has_dhcp_server)
                continue;
            set_error(error, error_size, "cannot read UCI DHCP configuration");
            return false;
        }

        struct uci_section *section, *target;
        const char *source = renaming ? config->previous_logical_name : config->logical_name;
        if (!unique_dhcp_section(context, *package, source, &section) ||
            (renaming && (!unique_dhcp_section(context, *package, config->logical_name, &target) ||
                          target != NULL))) {
            set_error(error, error_size, "UCI DHCP section is ambiguous or rename target is in use");
            return false;
        }

        const bool enable = config->has_dhcp_server && config->dhcp_server;
        const bool clear_ignore = enable && dhcp_ignored(context, section);
        if (clear_ignore && !dhcp_ipv6_inactive(context, section)) {
            set_error(error, error_size, "cannot enable DHCPv4 on an ignored section with IPv6 services");
            return false;
        }
        if (enable && !dhcp_pool_usable(context, section, config)) {
            set_error(error, error_size, "DHCPv4 lease pool has no usable addresses");
            return false;
        }
        const char *desired = enable ? "server" : "disabled";
        const char *mode = dhcp_option(context, section, "dhcpv4", "");
        const bool set_mode = config->has_dhcp_server && (section != NULL || enable) &&
                              (mode == NULL || strcmp(mode, desired) != 0);
        if (!set_mode && !clear_ignore && !(section != NULL && (deleting || renaming)))
            continue;

        if (!*changed) {
            if (!backup_package(context, *package, DHCP_BACKUP)) {
                set_error(error, error_size, "cannot back up UCI DHCP configuration");
                return false;
            }
            *changed = true;
        }
        if (deleting) {
            struct uci_ptr ptr = {.p = *package, .s = section};
            if (uci_delete(context, &ptr) == UCI_OK)
                continue;
            goto rejected;
        }
        const bool creating = section == NULL;
        if ((creating && uci_add_section(context, *package, "dhcp", &section) != UCI_OK) ||
            ((creating || renaming) &&
             !set_option(context, *package, section, "interface", config->logical_name)) ||
            (clear_ignore && !delete_option(context, *package, section, "ignore")) ||
            (set_mode && !set_option(context, *package, section, "dhcpv4", desired)))
            goto rejected;
    }
    return true;

rejected:
    set_error(error, error_size, "UCI rejected the DHCP configuration");
    return false;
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
        if (previous == NULL || strcmp(previous->type, "interface") != 0 ||
            uci_lookup_section(context, package, config->logical_name) != NULL)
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

typedef struct {
    const char *id, *modem;
    const char *ports[2];
    bool swconfig;
} managed_board;

static const managed_board managed_boards[] = {
    {"tastek,it692", "eth1", {"eth0.1"}, true},
    {"tastek,it694", "usb0", {"eth0.1", "eth0.2"}, true},
    {"ebyte,ecm30", "usb0", {"eth0", "eth1"}, false},
};

static bool equals(const char *actual, const char *expected) {
    return actual != NULL && !strcmp(actual, expected);
}

static bool value_is(struct uci_context *context, struct uci_section *section,
                     const char *key, const char *value) {
    return section && equals(uci_lookup_option_string(context, section, key), value);
}

static bool type_is(const struct uci_section *section, const char *type) {
    return section && !strcmp(section->type, type);
}

static bool only_options(const struct uci_section *section, const char *keys) {
    struct uci_element *option;
    uci_foreach_element(&section->options, option) {
        const size_t length = strlen(option->name);
        const char *rest = keys, *key;
        size_t size;
        while ((key = next_device_token(&rest, &size)) != NULL)
            if (size == length && !memcmp(option->name, key, size))
                break;
        if (key == NULL)
            return false;
    }
    return true;
}

/* Match every token (not just a truncated copy of a UCI string or list). */
static bool match_tokens(const char *value, const char *const names[], size_t count,
                         unsigned *seen) {
    size_t length;
    const char *token;
    while ((token = next_device_token(&value, &length)) != NULL) {
        size_t i = 0;
        for (; i < count; ++i)
            if (strlen(names[i]) == length && !memcmp(token, names[i], length))
                break;
        if (i == count || (*seen & (1U << i)))
            return false;
        *seen |= 1U << i;
    }
    return true;
}

static bool option_mask(struct uci_context *context, struct uci_section *section,
                        const char *option, const char *const names[], size_t count,
                        unsigned *seen) {
    struct uci_option *value = uci_lookup_option(context, section, option);
    if (!value)
        return true;
    if (value->type == UCI_TYPE_STRING)
        return match_tokens(value->v.string, names, count, seen);
    struct uci_element *item;
    uci_foreach_element(&value->v.list, item)
        if (!match_tokens(item->name, names, count, seen))
            return false;
    return true;
}

static struct json_object *board_field(struct json_object *object, const char *key) {
    struct json_object *result;
    return json_object_object_get_ex(object, key, &result) ? result : NULL;
}

static const char *board_string(struct json_object *object, const char *key) {
    struct json_object *field = board_field(object, key);
    return json_object_is_type(field, json_type_string) ? json_object_get_string(field) : NULL;
}

static struct json_object *read_board(void) {
    const int fd = open(NETWORK_BOARD, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct json_object *board = json_object_from_fd(fd);
    close(fd);
    return board;
}

static bool exact_binding(struct uci_context *context, struct uci_section *section,
                          const char *first, const char *second) {
    const char *const names[] = {first, second};
    const size_t count = second ? 2U : 1U;
    unsigned seen = 0U;
    return option_mask(context, section, "device", names, count, &seen) &&
           option_mask(context, section, "ifname", names, count, &seen) &&
           (seen == 1U || seen == 2U);
}

static const managed_board *find_managed_board(struct json_object *board) {
    const char *id = board_string(board_field(board, "model"), "id");
    for (size_t i = 0; i < sizeof(managed_boards) / sizeof(managed_boards[0]); ++i)
        if (equals(id, managed_boards[i].id))
            return &managed_boards[i];
    return NULL;
}

static bool switch_modem_available(struct uci_context *context, struct uci_package *network,
                                   const managed_board *board) {
    struct uci_section *modem = uci_lookup_section(context, network, "wwan_4g");
    return type_is(modem, "interface") && value_is(context, modem, "proto", "dhcp") &&
           exact_binding(context, modem, board->modem, NULL) &&
           !uci_lookup_option(context, modem, "ports") &&
           !section_type(context, modem, "bridge") && if_nametoindex(board->modem) != 0U;
}

/* A missing VLAN can be instantiated by netifd from verified board/UCI
 * topology. An existing name must actually be the expected Linux 802.1Q link. */
static bool live_stock_vlans(bool two_ports) {
    unsigned needed = 0U;
    if (if_nametoindex("eth0.1"))
        needed |= 1U << 1U;
    if (two_ports && if_nametoindex("eth0.2"))
        needed |= 1U << 2U;
    if (!needed)
        return true;
    FILE *file = fopen("/proc/net/vlan/config", "r");
    if (!file)
        return false;
    char line[128];
    while (needed && fgets(line, sizeof(line), file)) {
        char name[IFNAMSIZ], parent[IFNAMSIZ];
        unsigned vid;
        if (sscanf(line, "%15s | %u | %15s", name, &vid, parent) != 3 || strcmp(parent, "eth0"))
            continue;
        if (vid == 1U && !strcmp(name, "eth0.1"))
            needed &= ~(1U << 1U);
        else if (vid == 2U && !strcmp(name, "eth0.2"))
            needed &= ~(1U << 2U);
    }
    fclose(file);
    return needed == 0U;
}

static bool stock_swconfig_ports(struct json_object *board, struct uci_context *context,
                                struct uci_package *network, bool two_ports) {
    struct json_object *sw = board_field(board_field(board, "switch"), "switch0");
    struct json_object *ports = board_field(sw, "ports");
    bool cpu = false;
    if (!json_object_is_type(ports, json_type_array) || !if_nametoindex("eth0"))
        return false;
    for (size_t i = 0; i < json_object_array_length(ports); ++i) {
        struct json_object *port = json_object_array_get_idx(ports, i);
        if (!equals(board_string(port, "device"), "eth0"))
            continue;
        struct json_object *num = board_field(port, "num");
        if (cpu || !json_object_is_type(num, json_type_int) || json_object_get_int(num) != 6)
            return false;
        cpu = true;
    }
    if (!cpu)
        return false;

    const char *const single[] = {"0", "6t"};
    const char *const routed[] = {"1", "2", "3", "4", "6t"};
    unsigned vlans = 0, switches = 0;
    struct uci_element *element;
    uci_foreach_element(&network->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (type_is(section, "switch")) {
            if (strcmp(element->name, "switch0") && !value_is(context, section, "name", "switch0"))
                continue;
            if (++switches != 1U || !value_is(context, section, "enable_vlan", "1"))
                return false;
        } else if (type_is(section, "switch_port") && value_is(context, section, "device", "switch0")) {
            /* Any per-port VLAN override makes the observed layout ambiguous. */
            return false;
        } else if (type_is(section, "switch_vlan") && value_is(context, section, "device", "switch0")) {
            unsigned long vid;
            unsigned members = 0U;
            if (!vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid) ||
                vid > (two_ports ? 2U : 1U) || (vlans & (1U << vid)) ||
                !only_options(section, "device vlan ports"))
                return false;
            const bool lan = two_ports && vid == 1U;
            const size_t count = lan ? 5U : 2U;
            if (!option_mask(context, section, "ports", lan ? routed : single, count, &members) ||
                members != (1U << count) - 1U ||
                !vlan_device_compatible(context, network, vid == 1U ? "eth0.1" : "eth0.2", "eth0", vid))
                return false;
            vlans |= 1U << vid;
        }
    }
    return switches == 1U && vlans == (two_ports ? 6U : 2U) && live_stock_vlans(two_ports);
}

static bool stock_board_ports(const managed_board *board, struct json_object *metadata,
                              struct uci_context *context, struct uci_package *network) {
    struct json_object *lan = board_field(board_field(metadata, "network"), "lan");
    if (board->swconfig) {
        struct json_object *wan = board_field(board_field(metadata, "network"), "wan");
        return equals(board_string(lan, "device"), board->ports[0]) &&
               (!board->ports[1] || equals(board_string(wan, "device"), board->ports[1])) &&
               stock_swconfig_ports(metadata, context, network, board->ports[1] != NULL);
    }
    struct json_object *ports = board_field(lan, "ports");
    unsigned seen = 0U;
    if (!json_object_is_type(ports, json_type_array) || json_object_array_length(ports) != 2U)
        return false;
    for (size_t i = 0; i < 2U; ++i) {
        struct json_object *port = json_object_array_get_idx(ports, i);
        if (!json_object_is_type(port, json_type_string) ||
            !match_tokens(json_object_get_string(port), board->ports, 2U, &seen))
            return false;
    }
    return seen == 3U && if_nametoindex(board->ports[0]) && if_nametoindex(board->ports[1]);
}

static const char *const uplink_policies[] = {NULL, "dtu_4g_first", "dtu_wired_first"};

static bool managed_mwan3(struct uci_context *context, struct uci_package *mwan3) {
    if (!mwan3)
        return false;
    /* Network startup migrates recognized legacy layouts before EdgeNode starts. */
    struct uci_section *globals = uci_lookup_section(context, mwan3, "globals");
    return type_is(globals, "globals") && value_is(context, globals, "dtu_managed", "1");
}

static bool generated_mwan3_section(struct uci_context *context, struct uci_section *section) {
    return value_is(context, section, "dtu_managed", "1") &&
           (type_is(section, "interface") || type_is(section, "member") ||
            (type_is(section, "policy") &&
             (equals(section->e.name, uplink_policies[1]) ||
              equals(section->e.name, uplink_policies[2]))));
}

static bool managed_policy(struct uci_context *context, struct uci_package *mwan3,
                           const char *name) {
    struct uci_section *policy = uci_lookup_section(context, mwan3, name);
    if (!type_is(policy, "policy") || !value_is(context, policy, "dtu_managed", "1") ||
        !only_options(policy, "dtu_managed use_member last_resort dtu_require_online") ||
        !value_is(context, policy, "last_resort", "unreachable") ||
        !value_is(context, policy, "dtu_require_online", "1"))
        return false;

    struct uci_option *members = uci_lookup_option(context, policy, "use_member");
    if (members == NULL)
        return true; /* Preference still applies when eligible uplinks are added. */
    if (members->type != UCI_TYPE_LIST)
        return false;
    struct uci_element *item;
    uci_foreach_element(&members->v.list, item) {
        struct uci_section *member = uci_lookup_section(context, mwan3, item->name);
        uint32_t metric;
        if (!type_is(member, "member") || !value_is(context, member, "dtu_managed", "1") ||
            !parse_uint32(uci_lookup_option_string(context, member, "metric"), 10, &metric) ||
            metric == 0U || !value_is(context, member, "weight", "1"))
            return false;
        const char *interface = uci_lookup_option_string(context, member, "interface");
        struct uci_section *tracker = interface ? uci_lookup_section(context, mwan3, interface) : NULL;
        if (!type_is(tracker, "interface") || !value_is(context, tracker, "dtu_managed", "1") ||
            !value_is(context, tracker, "family", "ipv4") || !value_is(context, tracker, "enabled", "1"))
            return false;
    }
    return true;
}

static bool managed_policies(struct uci_context *context, struct uci_package *mwan3) {
    return managed_policy(context, mwan3, uplink_policies[1]) &&
           managed_policy(context, mwan3, uplink_policies[2]);
}

static iot_edge_v1_NetworkUplinkPreference uplink_preference(struct uci_context *context,
    struct uci_package *mwan3) {
    if (!managed_mwan3(context, mwan3) || access(MWAN3_SERVICE, X_OK) != 0 ||
        !managed_policies(context, mwan3))
        return iot_edge_v1_NetworkUplinkPreference_NETWORK_UPLINK_UNSPECIFIED;
    struct uci_section *rule = uci_lookup_section(context, mwan3, "default_rule_v4");
    if (type_is(rule, "rule") && only_options(rule, "dest_ip use_policy family") &&
        value_is(context, rule, "family", "ipv4") && value_is(context, rule, "dest_ip", "0.0.0.0/0"))
        for (size_t i = 1; i < sizeof(uplink_policies) / sizeof(uplink_policies[0]); ++i)
            if (value_is(context, rule, "use_policy", uplink_policies[i]))
                return (iot_edge_v1_NetworkUplinkPreference)i;
    return iot_edge_v1_NetworkUplinkPreference_NETWORK_UPLINK_UNSPECIFIED;
}

typedef struct {
    struct uci_section *retire[3], *lan_dhcp, *retire_dhcp[3];
    bool active, sync_mwan3;
} switch_plan;

static const char *const wan_names[] = {"wan", "wan6", "wan_6"};

static bool option_absent_or(struct uci_context *context, struct uci_section *section,
                             const char *name, const char *allowed) {
    return !uci_lookup_option(context, section, name) ||
           value_is(context, section, name, "") || value_is(context, section, name, allowed);
}

static bool stock_wan(struct uci_context *context, struct uci_package *network,
                      const managed_board *board, switch_plan *plan) {
    for (size_t i = 0; i < sizeof(wan_names) / sizeof(wan_names[0]); ++i) {
        struct uci_section *section = uci_lookup_section(context, network, wan_names[i]);
        plan->retire[i] = section;
        if (!section)
            continue;
        if (!type_is(section, "interface") || !board->ports[1])
            return false;
        if (i == 0U) {
            if (!exact_binding(context, section, board->ports[1], NULL) ||
                !value_is(context, section, "proto", "dhcp") ||
                !only_options(section, "device ifname type proto metric ipv6 delegate iface6rd") ||
                !option_absent_or(context, section, "type", ""))
                return false;
        } else if (!plan->retire[0] ||
                   !exact_binding(context, section, board->ports[1], "@wan") ||
                   !value_is(context, section, "proto", "dhcpv6") ||
                   !only_options(section, "device ifname proto metric") ||
                   !option_absent_or(context, section, "metric",
                        dhcp_option(context, plan->retire[0], "metric", ""))) {
            return false;
        }
    }
    return true;
}

static bool switch_dhcp(struct uci_context *context, struct uci_package *dhcp, switch_plan *plan) {
    if (!dhcp || !unique_dhcp_section(context, dhcp, "lan", &plan->lan_dhcp))
        return false;
    for (size_t i = 0; i < sizeof(wan_names) / sizeof(wan_names[0]); ++i)
        if (!unique_dhcp_section(context, dhcp, wan_names[i], &plan->retire_dhcp[i]))
            return false;
    struct uci_element *element;
    uci_foreach_element(&dhcp->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (!type_is(section, "dhcp"))
            continue;
        const network_selection selected = {.names = {"lan", "wan", "wan6", "wan_6"}, .count = 4U};
        const network_ownership owner = {.selection = &selected};
        if (section == plan->lan_dhcp ||
            !option_ownership_conflicts(&owner, uci_lookup_option(context, section, "interface"),
                                        false, false))
            continue;
        bool eligible = false;
        for (size_t i = 0; i < sizeof(wan_names) / sizeof(wan_names[0]); ++i)
            eligible |= section == plan->retire_dhcp[i];
        if (!eligible || !dhcp_ignored(context, section) || !dhcp_ipv6_inactive(context, section) ||
            !only_options(section, "interface ignore dhcpv4 dhcpv6 ra ndp"))
            return false;
    }
    return true;
}

static bool references(struct uci_context *context, struct uci_section *section,
                       const char *key, const network_selection *selection, bool vlan_ports) {
    const network_ownership owner = {.selection = selection, .descendants = true};
    return option_ownership_conflicts(&owner, uci_lookup_option(context, section, key),
                                      false, vlan_ports);
}

static bool has_token(const char *value, const char *name) {
    const size_t name_length = strlen(name);
    size_t length;
    const char *token;
    while ((token = next_device_token(&value, &length)) != NULL)
        if (length == name_length && !memcmp(token, name, length))
            return true;
    return false;
}

static bool mwan3_option_references(const struct uci_option *option, const char *name) {
    if (option == NULL)
        return false;
    if (option->type == UCI_TYPE_STRING)
        return has_token(option->v.string, name);
    struct uci_element *item;
    uci_foreach_element(&option->v.list, item)
        if (has_token(item->name, name))
            return true;
    return false;
}

static bool mwan3_dependency_conflicts(struct uci_context *context, struct uci_package *mwan3) {
    struct uci_element *target;
    uci_foreach_element(&mwan3->sections, target) {
        struct uci_section *generated = uci_to_section(target);
        if (!generated_mwan3_section(context, generated))
            continue;
        const char *key = type_is(generated, "interface") ? "interface" :
                          type_is(generated, "member") ? "use_member" : NULL;
        if (key == NULL)
            continue; /* The two policy names survive topology changes. */
        struct uci_element *element;
        uci_foreach_element(&mwan3->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (!generated_mwan3_section(context, section) &&
                mwan3_option_references(uci_lookup_option(context, section, key), target->name))
                return true;
        }
    }
    return false;
}

static bool switch_network_conflicts(struct uci_context *context, struct uci_package *network,
    const managed_board *board, struct uci_section *lan, struct uci_section *bridge,
    const switch_plan *plan) {
    network_selection devices = {.names = {board->ports[0], "br-lan"},
                                 .count = 2U};
    if (board->ports[1])
        devices.names[devices.count++] = board->ports[1];
    if (board->swconfig)
        devices.names[devices.count++] = "eth0";
    network_selection aliases = {.names = {"@lan", "@wan", "@wan6", "@wan_6"}, .count = 4U};
    network_selection logical = {.names = {"lan", "wan", "wan6", "wan_6"}, .count = 4U};
    struct uci_element *element;
    uci_foreach_element(&network->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (section == lan || section == bridge || section == plan->retire[0] ||
            section == plan->retire[1] || section == plan->retire[2])
            continue;
        const char *name = type_is(section, "device")
            ? uci_lookup_option_string(context, section, "name") : NULL;
        if (name && selection_has_device(&devices, name)) {
            if (only_options(section, "name macaddr mtu mtu6"))
                continue; /* Physical-device properties without alternate ownership. */
            if (board->swconfig && (equals(name, board->ports[0]) ||
                                    (board->ports[1] && equals(name, board->ports[1]))) &&
                section_type(context, section, "8021q") &&
                only_options(section, "name type ifname vid macaddr mtu mtu6"))
                continue; /* Same parent and VID were verified against stock swconfig. */
            return true;
        }
        const network_selection modem = {.names = {board->modem, "@wwan_4g"}, .count = 2U};
        const bool modem_interface = type_is(section, "interface") &&
            (equals(element->name, "wwan_4g") ||
             ((equals(element->name, "wwan_4g6") || equals(element->name, "wwan_4g_6")) &&
              value_is(context, section, "proto", "dhcpv6") &&
              exact_binding(context, section, board->modem, "@wwan_4g")));
        if (!modem_interface && (references(context, section, "device", &modem, false) ||
            references(context, section, "ifname", &modem, false) ||
            references(context, section, "ports", &modem, type_is(section, "bridge-vlan"))))
            return true;
        if (references(context, section, "device", &devices, false) ||
            references(context, section, "ifname", &devices, false) ||
            references(context, section, "name", &devices, false) ||
            references(context, section, "ports", &devices, type_is(section, "bridge-vlan")) ||
            references(context, section, "device", &aliases, false) ||
            references(context, section, "ifname", &aliases, false) ||
            references(context, section, "interface", &logical, false) ||
            references(context, section, "in", &logical, false) ||
            references(context, section, "out", &logical, false))
            return true;
    }
    return false;
}

static int optional_package(struct uci_context *context, const char *name, struct uci_package **out) {
    const int rc = uci_load(context, name, out);
    return rc == UCI_ERR_NOTFOUND ? UCI_OK : rc;
}

static bool switch_external_conflicts(struct uci_context *context, const managed_board *board,
                                      struct uci_package *mwan3, bool managed) {
    const network_selection wan = {.names = {"wan", "wan6", "wan_6"}, .count = 3U};
    network_selection devices = {.names = {board->ports[0], "br-lan"}, .count = 2U};
    if (board->ports[1])
        devices.names[devices.count++] = board->ports[1];
    if (mwan3) {
        const network_selection wired = {.names = {"lan", "wan", "wan6", "wan_6"}, .count = 4U};
        if (managed && mwan3_dependency_conflicts(context, mwan3))
            return true;
        struct uci_element *element;
        uci_foreach_element(&mwan3->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (managed && generated_mwan3_section(context, section))
                continue;
            if ((type_is(section, "interface") && selection_has_device(&wired, element->name)) ||
                references(context, section, "interface", &wired, false) ||
                references(context, section, "device", &devices, false))
                return true;
        }
    }
    const char *const packages[] = {"wireless", "firewall"};
    for (size_t i = 0; i < sizeof(packages) / sizeof(packages[0]); ++i) {
        struct uci_package *package = NULL;
        if (optional_package(context, packages[i], &package) != UCI_OK)
            return true;
        if (!package)
            continue;
        bool conflict = false;
        struct uci_element *element;
        uci_foreach_element(&package->sections, element) {
            struct uci_section *section = uci_to_section(element);
            const bool wan_zone = i == 1U && type_is(section, "zone") &&
                                  value_is(context, section, "name", "wan");
            const bool custom_lan_zone = i == 1U && type_is(section, "zone") &&
                !value_is(context, section, "name", "lan") &&
                references(context, section, "network",
                           &(const network_selection){.names = {"lan"}, .count = 1U}, false);
            if (custom_lan_zone || (!wan_zone && references(context, section, "network", &wan, false)) ||
                (i == 1U && references(context, section, "device", &devices, false))) {
                conflict = true;
                break;
            }
        }
        uci_unload(context, package);
        if (conflict)
            return true;
    }
    return false;
}

static bool plan_switch(struct json_object *metadata, const managed_board *board,
    struct uci_context *context, struct uci_package *network, struct uci_package *dhcp,
    struct uci_package *mwan3, const char *protected_name, switch_plan *plan,
    char *error, size_t error_size) {
    if (!switch_modem_available(context, network, board)) {
        set_error(error, error_size, "switch mode requires the board's separate modem uplink");
        return false;
    }
    if (!stock_board_ports(board, metadata, context, network)) {
        set_error(error, error_size, "switch mode requires the board's stock Ethernet port topology");
        return false;
    }
    struct uci_section *lan = uci_lookup_section(context, network, "lan"), *bridge = NULL;
    const bool legacy = lan && section_type(context, lan, "bridge");
    const bool dhcp_client = value_is(context, lan, "proto", "dhcp");
    const bool bound = lan && exact_binding(context, lan, "br-lan", NULL);
    unsigned ports = 0U;
    const size_t port_count = board->ports[1] ? 2U : 1U;
    for (size_t i = 0; i < port_count; ++i)
        if (protected_device(board->ports[i], protected_name)) {
            set_error(error, error_size, "switch mode contains a protected Ethernet device");
            return false;
        }
    if (!type_is(lan, "interface") || !(dhcp_client || value_is(context, lan, "proto", "static")) ||
        !unique_device_section(context, network, "br-lan", &bridge) ||
        (bridge && (!bound && !legacy)) ||
        (bridge && (!section_type(context, bridge, "bridge") ||
                    !option_absent_or(context, bridge, "vlan_filtering", "0"))) ||
        (legacy && !option_absent_or(context, lan, "vlan_filtering", "0")) ||
        !option_absent_or(context, lan, "auto", "1") ||
        !option_absent_or(context, lan, "defaultroute", "1") ||
        !(legacy ?
            option_mask(context, lan, "device", board->ports, port_count, &ports) &&
            option_mask(context, lan, "ifname", board->ports, port_count, &ports) &&
            option_mask(context, lan, "ports", board->ports, port_count, &ports) :
            option_absent_or(context, lan, "type", "") &&
            !uci_lookup_option(context, lan, "ports") &&
            (bound ? bridge != NULL :
             option_mask(context, lan, "device", board->ports, port_count, &ports) &&
             option_mask(context, lan, "ifname", board->ports, port_count, &ports))) ||
        (bridge && (!option_mask(context, bridge, "ports", board->ports, port_count, &ports) ||
                    !option_mask(context, bridge, "ifname", board->ports, port_count, &ports))) ||
        ports == 0U) {
        set_error(error, error_size, "LAN has custom, unknown, or protected devices or bridge settings");
        return false;
    }
    if (!stock_wan(context, network, board, plan) || !switch_dhcp(context, dhcp, plan)) {
        set_error(error, error_size, "switch mode would remove a custom WAN, WAN6, or DHCP configuration");
        return false;
    }
    plan->sync_mwan3 = managed_mwan3(context, mwan3) && access(MWAN3_SERVICE, X_OK) == 0;
    if (plan->sync_mwan3 && !managed_policies(context, mwan3)) {
        set_error(error, error_size, "managed IPv4 uplink policies cannot be regenerated safely");
        return false;
    }
    if (switch_network_conflicts(context, network, board, lan, bridge, plan) ||
        switch_external_conflicts(context, board, mwan3, plan->sync_mwan3)) {
        set_error(error, error_size, "switch mode conflicts with another network owner or custom rule");
        return false;
    }
    plan->active = dhcp_client && bound && !legacy && ports == (1U << port_count) - 1U &&
                  !plan->retire[0] && !plan->retire[1] && !plan->retire[2] &&
                  !plan->retire_dhcp[0] && !plan->retire_dhcp[1] && !plan->retire_dhcp[2] &&
                  value_is(context, lan, "ipv6", "0") && value_is(context, lan, "delegate", "0") &&
                  value_is(context, lan, "iface6rd", "0") && !uci_lookup_option(context, lan, "ip6assign") &&
                  plan->lan_dhcp && value_is(context, plan->lan_dhcp, "dhcpv4", "disabled") &&
                  dhcp_ipv6_inactive(context, plan->lan_dhcp);
    return true;
}

bool edge_network_collect_managed(struct uci_context *context, struct uci_package *network,
    struct uci_package *dhcp, const char *protected_name, iot_edge_v1_ManagedNetworkCapability *out) {
    struct json_object *metadata = read_board();
    const managed_board *board = find_managed_board(metadata);
    struct uci_package *mwan3 = NULL;
    if (board && optional_package(context, "mwan3", &mwan3) == UCI_OK) {
        out->uplink_preference = uplink_preference(context, mwan3);
        switch_plan plan = {0};
        if (plan_switch(metadata, board, context, network, dhcp, mwan3, protected_name, &plan, NULL, 0U)) {
            for (size_t i = 0; i < 2U && board->ports[i]; ++i) {
                strcpy(out->switch_ports[i], board->ports[i]);
                ++out->switch_ports_count;
            }
            out->switch_mode_active = plan.active;
        }
        if (mwan3)
            uci_unload(context, mwan3);
    }
    json_object_put(metadata);
    return out->uplink_preference != 0 || out->switch_ports_count != 0;
}

static bool commit_package(struct uci_context *context, struct uci_package **package) {
    return uci_save(context, *package) == UCI_OK && uci_commit(context, package, false) == UCI_OK;
}

static void discard_backups(void) {
    unlink(NETWORK_BACKUP);
    unlink(DHCP_BACKUP);
    unlink(MWAN3_BACKUP);
}

static bool failed_commit(bool switch_mode, char *error, size_t error_size) {
    if (restore_network_once(switch_mode)) {
        discard_backups();
        set_error(error, error_size, "UCI rejected the network configuration");
    } else {
        set_error(error, error_size,
                  "UCI rejected the network configuration; rollback failed, backup retained");
    }
    return false;
}

static bool stage_switch(struct uci_context *context, struct uci_package *network,
    struct uci_package *dhcp, const managed_board *board, const switch_plan *plan,
    const char *protected_name, char *error, size_t error_size) {
    iot_edge_v1_NetworkConfigRequest preset = iot_edge_v1_NetworkConfigRequest_init_zero;
    iot_edge_v1_NetworkInterfaceConfig *lan = &preset.interfaces[preset.interfaces_count++];
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    lan->bridge = true;
    strcpy(lan->logical_name, "lan");
    for (size_t i = 0; i < 2U && board->ports[i]; ++i)
        strcpy(lan->bridge_ports[lan->bridge_ports_count++], board->ports[i]);
    for (size_t i = 0; i < sizeof(wan_names) / sizeof(wan_names[0]); ++i)
        if (plan->retire[i]) {
            iot_edge_v1_NetworkInterfaceConfig *removed = &preset.interfaces[preset.interfaces_count++];
            removed->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
            strcpy(removed->logical_name, wan_names[i]);
        }
    network_selection selection = {0};
    if (!validate_interfaces(context, network, &preset, protected_name, error, error_size, &selection))
        return false;
    if (strcmp(selection.bridges[0], "br-lan")) {
        set_error(error, error_size, "switch mode requires the br-lan device");
        return false;
    }
    for (pb_size_t i = 0; i < preset.interfaces_count; ++i)
        if (!apply_interface(context, network, &preset.interfaces[i], selection.bridges[i]))
            goto rejected;

    struct uci_section *lan_network = uci_lookup_section(context, network, "lan");
    if (!set_option(context, network, lan_network, "ipv6", "0") ||
        !set_option(context, network, lan_network, "iface6rd", "0") ||
        !set_option(context, network, lan_network, "delegate", "0") ||
        !delete_option(context, network, lan_network, "ip6assign"))
        goto rejected;

    struct uci_section *lan_dhcp = plan->lan_dhcp;
    if (!lan_dhcp && (uci_add_section(context, dhcp, "dhcp", &lan_dhcp) != UCI_OK ||
                      !set_option(context, dhcp, lan_dhcp, "interface", "lan")))
        goto rejected;
    const char *const services[] = {"dhcpv4", "ra", "dhcpv6", "ndp"};
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); ++i)
        if (!set_option(context, dhcp, lan_dhcp, services[i], "disabled"))
            goto rejected;
    for (size_t i = 0; i < sizeof(wan_names) / sizeof(wan_names[0]); ++i) {
        struct uci_ptr ptr = {.p = dhcp, .s = plan->retire_dhcp[i]};
        if (ptr.s && uci_delete(context, &ptr) != UCI_OK)
            goto rejected;
    }
    return true;
rejected:
    set_error(error, error_size, "UCI rejected the switch mode configuration");
    return false;
}

static bool prepare_managed(struct uci_context *context, struct uci_package *network,
                            const iot_edge_v1_NetworkConfigRequest *request,
                            const char *protected_name, char *error, size_t error_size) {
    struct json_object *metadata = read_board();
    const managed_board *board = find_managed_board(metadata);
    struct uci_package *mwan3 = NULL, *dhcp = NULL;
    switch_plan plan = {0};
    bool eligible = false;
    const bool priority = request->uplink_preference != 0;
    if (!board) {
        set_error(error, error_size, "managed networking requires a known board");
    } else if (optional_package(context, "mwan3", &mwan3) != UCI_OK ||
               (priority && !uplink_preference(context, mwan3))) {
        set_error(error, error_size, "managed IPv4 uplink policy is unavailable");
    } else if (request->switch_mode) {
        if (uci_load(context, "dhcp", &dhcp) != UCI_OK)
            set_error(error, error_size, "cannot read UCI DHCP configuration");
        else
            eligible = plan_switch(metadata, board, context, network, dhcp, mwan3,
                                   protected_name, &plan, error, error_size);
    } else {
        eligible = true;
    }
    json_object_put(metadata);
    if (!eligible)
        return false;

    /* A managed network reload can regenerate and commit trackers. */
    const bool save_mwan3 = priority || plan.sync_mwan3;
    if ((request->switch_mode &&
         (!backup_package(context, network, NETWORK_BACKUP) || !backup_package(context, dhcp, DHCP_BACKUP))) ||
        (save_mwan3 && !backup_package(context, mwan3, MWAN3_BACKUP))) {
        discard_backups();
        set_error(error, error_size, "cannot back up managed network configuration");
        return false;
    }
    if (request->switch_mode && !stage_switch(context, network, dhcp, board, &plan,
                                             protected_name, error, error_size)) {
        discard_backups();
        return false;
    }
    if (priority && !set_option(context, mwan3, uci_lookup_section(context, mwan3, "default_rule_v4"),
                               "use_policy", uplink_policies[request->uplink_preference])) {
        discard_backups();
        set_error(error, error_size, "UCI rejected the uplink preference");
        return false;
    }
    if ((request->switch_mode && (!commit_package(context, &network) || !commit_package(context, &dhcp))) ||
        (priority && !commit_package(context, &mwan3)))
        return failed_commit(request->switch_mode, error, error_size);
    return true;
}

static bool prepare_interfaces(struct uci_context *context, struct uci_package *network,
    const iot_edge_v1_NetworkConfigRequest *request, const char *protected_name,
    char *error, size_t error_size) {
    network_selection selection = {0};
    if (!validate_interfaces(context, network, request, protected_name, error, error_size, &selection))
        return false;
    struct uci_package *mwan3 = NULL;
    if (access(MWAN3_SERVICE, X_OK) == 0 && optional_package(context, "mwan3", &mwan3) != UCI_OK) {
        set_error(error, error_size, "cannot read UCI mwan3 configuration");
        return false;
    }
    const bool save_mwan3 = managed_mwan3(context, mwan3);
    if (save_mwan3 && !managed_policies(context, mwan3)) {
        set_error(error, error_size, "managed IPv4 uplink policies cannot be regenerated safely");
        return false;
    }
    if (save_mwan3 && mwan3_dependency_conflicts(context, mwan3)) {
        set_error(error, error_size, "network change conflicts with a custom mwan3 dependency");
        return false;
    }
    if (!backup_package(context, network, NETWORK_BACKUP)) {
        set_error(error, error_size, "cannot back up UCI network configuration");
        return false;
    }
    if (save_mwan3 && !backup_package(context, mwan3, MWAN3_BACKUP)) {
        discard_backups();
        set_error(error, error_size, "cannot back up UCI mwan3 configuration");
        return false;
    }
    struct uci_package *dhcp = NULL;
    bool dhcp_changed = false;
    if (!stage_dhcp(context, &dhcp, request, &dhcp_changed, error, error_size)) {
        discard_backups();
        return false;
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index)
        if (!apply_interface(context, network, &request->interfaces[index], selection.bridges[index]))
            return failed_commit(false, error, error_size);
    if (!commit_package(context, &network) || (dhcp_changed && !commit_package(context, &dhcp)))
        return failed_commit(false, error, error_size);
    return true;
}

bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size) {
    if (edge_network_pending()) {
        set_error(error, error_size, "another network change is waiting for confirmation");
        return false;
    }
    if (access(NETWORK_BACKUP, F_OK) == 0 || access(DHCP_BACKUP, F_OK) == 0 ||
        access(MWAN3_BACKUP, F_OK) == 0) {
        set_error(error, error_size, "previous network backup requires recovery");
        return false;
    }
    if (!request || request->request_id.size != 16U) {
        set_error(error, error_size, "network request ID must be 16 bytes");
        return false;
    }
    if (request->rollback_timeout_sec < 30U || request->rollback_timeout_sec > 300U) {
        set_error(error, error_size, "rollback timeout must be between 30 and 300 seconds");
        return false;
    }
    if ((unsigned)request->uplink_preference >= sizeof(uplink_policies) / sizeof(uplink_policies[0])) {
        set_error(error, error_size, "uplink preference is invalid");
        return false;
    }
    const bool managed = request->switch_mode || request->uplink_preference != 0;
    if (managed && request->interfaces_count) {
        set_error(error, error_size, "managed networking cannot be combined with manual interface edits");
        return false;
    }
    struct uci_context *context = uci_alloc_context();
    struct uci_package *network = NULL;
    bool ok = false;
    if (!context || uci_load(context, "network", &network) != UCI_OK)
        set_error(error, error_size, "cannot read UCI network configuration");
    else if (managed)
        ok = prepare_managed(context, network, request, protected_device_name, error, error_size);
    else
        ok = prepare_interfaces(context, network, request, protected_device_name, error, error_size);
    if (context)
        uci_free_context(context);
    return ok;
}

static bool restore_package(const char *name, const char *backup) {
    FILE *input = fopen(backup, "r");
    if (input == NULL)
        return false;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool restored = context != NULL &&
                    uci_import(context, input, name, &package, true) == UCI_OK &&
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
        struct uci_ptr ptr = {.package = name};
        restored = uci_revert(context, &ptr) == UCI_OK;
        if (ptr.p != NULL)
            uci_unload(context, ptr.p);
    }
    if (context != NULL)
        uci_free_context(context);
    return restored;
}

static bool restore_network_once(bool switch_mode) {
    bool restored = true;
    if (access(NETWORK_BACKUP, F_OK) == 0)
        restored &= restore_package("network", NETWORK_BACKUP);
    if (access(DHCP_BACKUP, F_OK) == 0)
        restored &= restore_package("dhcp", DHCP_BACKUP);
    if (access(MWAN3_BACKUP, F_OK) == 0)
        restored &= restore_package("mwan3", MWAN3_BACKUP);
    return restored && reload_network(switch_mode, true);
}

static bool reload_network(bool switch_mode, bool restoring) {
    const bool reload_mwan3 = access(MWAN3_BACKUP, F_OK) == 0;
    const char *mode = reload_mwan3 ? (restoring ? "restore-managed-mwan3" : "defer-managed-mwan3") :
                       switch_mode ? "edgenode-switch" : NULL;
    const char *network[] = {"/etc/init.d/network", "reload", mode, NULL};
    if (access(NETWORK_BACKUP, F_OK) == 0 && edge_process_run(network, -1, -1) != 0)
        return false;
    if (access(DHCP_BACKUP, F_OK) == 0) {
        const char *dnsmasq[] = {"/etc/init.d/dnsmasq", "reload", NULL};
        const char *odhcpd[] = {"/etc/init.d/odhcpd", "reload", NULL};
        if (edge_process_run(dnsmasq, -1, -1) != 0 ||
            (access(odhcpd[0], X_OK) == 0 && edge_process_run(odhcpd, -1, -1) != 0))
            return false;
    }
    const char *mwan3[] = {MWAN3_SERVICE, "reload", NULL};
    return !reload_mwan3 || edge_process_run(mwan3, -1, -1) == 0;
}

static bool restore_network(bool switch_mode) {
    for (unsigned attempt = 0U; attempt < NETWORK_RESTORE_ATTEMPTS; ++attempt) {
        if (attempt != 0U)
            sleep(1U);
        if (restore_network_once(switch_mode))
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
        discard_backups();
    const bool reported = write_marker(
        restored ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED, marker);
    /* Failed recovery must not gate other mutations forever. The retained
     * backup independently prevents another network apply from replacing it. */
    unlink(NETWORK_PENDING);
    return restored && reported;
}

bool edge_network_activate(uint32_t rollback_timeout_sec,
                           bool switch_mode,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]) {
    if (rollback_timeout_sec < 30U || rollback_timeout_sec > 300U ||
        platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction = {.switch_mode = switch_mode};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request_id, 16U);
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno != EEXIST)
            (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
        return false;
    }
    if (!pending_lock(fd, LOCK_EX) ||
        write(fd, &transaction, sizeof(transaction)) != (ssize_t)sizeof(transaction)) {
        (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
        close(fd);
        return false;
    }
    const int worker = edge_process_detach();
    if (worker < 0)
        (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
    if (worker == 0) {
        edge_process_close_inherited_fds(fd);
        sleep(1U);
        if (reload_network(switch_mode, false) && wait_for_confirmation(fd, rollback_timeout_sec)) {
            discard_backups();
            unlink(NETWORK_PENDING);
            _exit(0);
        }
        _exit(finish_rollback(&transaction.ids, restore_network(switch_mode)) ? 0 : 1);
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
        if (transaction->switch_mode && !switch_management_ready()) {
            close(fd);
            return -1;
        }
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
