#include "edge_network_internal.h"

void edge_net_set_error(char *output, size_t capacity, const char *message) {
    edge_set_error(output, capacity, message != NULL ? message : "network error");
}

bool edge_net_parse_ipv4(const char *text, uint32_t *value) {
    struct in_addr address;
    if (text == NULL || inet_pton(AF_INET, text, &address) != 1)
        return false;
    *value = ntohl(address.s_addr);
    return true;
}

bool edge_net_parse_uint32(const char *text, int base, uint32_t *value) {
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

bool edge_network_validate_static(const char *ip, uint32_t prefix_length,
                                  const char *gateway, char *error, size_t error_size) {
    uint32_t address = 0U;
    if (!edge_net_parse_ipv4(ip, &address)) {
        edge_net_set_error(error, error_size, "static IPv4 address is invalid");
        return false;
    }
    if (prefix_length == 0U || prefix_length > 30U) {
        edge_net_set_error(error, error_size, "static IPv4 prefix must be between 1 and 30");
        return false;
    }
    const uint32_t mask = 0xFFFFFFFFU << (32U - prefix_length);
    const uint32_t host = address & ~mask;
    if (host == 0U || host == ~mask) {
        edge_net_set_error(error, error_size, "static IPv4 cannot be network or broadcast address");
        return false;
    }
    if (gateway != NULL && gateway[0] != '\0') {
        uint32_t gateway_value = 0U;
        if (!edge_net_parse_ipv4(gateway, &gateway_value) ||
            (gateway_value & mask) != (address & mask) || gateway_value == address) {
            edge_net_set_error(error, error_size, "gateway must be a different host in the subnet");
            return false;
        }
        const uint32_t gateway_host = gateway_value & ~mask;
        if (gateway_host == 0U || gateway_host == ~mask) {
            edge_net_set_error(error, error_size, "gateway cannot be network or broadcast address");
            return false;
        }
    }
    return true;
}

bool edge_net_valid_section_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 15U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_')
            return false;
    return true;
}

bool edge_net_valid_device_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 32U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_' && *value != '-' &&
            *value != '.' && *value != ':')
            return false;
    return true;
}

bool edge_network_protected_device(const char *name, const char *protected_name) {
    if (edge_interface_is_managed_vpn(name))
        return true;
    if (name == NULL || protected_name == NULL || protected_name[0] == '\0')
        return false;
    const size_t length = strlen(protected_name);
    return strcmp(name, protected_name) == 0 ||
           (strncmp(name, protected_name, length) == 0 &&
            (name[length] == '.' || name[length] == ':'));
}

bool edge_net_selection_has_device(const edge_net_selection *selection, const char *name) {
    for (size_t index = 0; index < selection->count; ++index)
        if (strcmp(selection->names[index], name) == 0)
            return true;
    return false;
}

bool edge_net_selection_has_bridge(const edge_net_selection *selection, const char *name) {
    for (size_t index = 0; index < sizeof(selection->bridges) / sizeof(selection->bridges[0]); ++index)
        if (selection->bridges[index][0] != '\0' && strcmp(selection->bridges[index], name) == 0)
            return true;
    return false;
}

const char *edge_net_next_device_token(const char **value, size_t *length) {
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
    while (count < capacity && (token = edge_net_next_device_token(&value, &length)) != NULL) {
        if (length < 33U) {
            memcpy(output[count], token, length);
            output[count][length] = '\0';
            ++count;
        }
    }
    return count;
}

size_t edge_network_option_devices(struct uci_context *context, struct uci_section *section,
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

bool edge_net_section_type(struct uci_context *context, struct uci_section *section,
                           const char *type) {
    const char *option = uci_lookup_option_string(context, section, "type");
    return option != NULL && strcmp(option, type) == 0;
}

bool edge_net_unique_device_section(struct uci_context *context,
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
    return edge_net_unique_device_section(context, package, device, &section) && section != NULL &&
           edge_net_section_type(context, section, "bridge") ? section : NULL;
}

/* config_get also reads a singleton UCI list as a scalar. */
const char *edge_net_dhcp_option(struct uci_context *context, struct uci_section *section,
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

bool edge_net_unique_dhcp_section(struct uci_context *context, struct uci_package *package,
                                  const char *logical, struct uci_section **result) {
    *result = NULL;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "dhcp") != 0)
            continue;
        const char *interface = edge_net_dhcp_option(context, section, "interface", NULL);
        if (interface == NULL || strcmp(interface, logical) != 0)
            continue;
        if (*result != NULL)
            return false;
        *result = section;
    }
    return true;
}

bool edge_net_dhcp_ignored(struct uci_context *context, struct uci_section *section) {
    const char *value = edge_net_dhcp_option(context, section, "ignore", "");
    return value != NULL &&
           (strcmp(value, "1") == 0 || strcmp(value, "on") == 0 ||
            strcmp(value, "true") == 0 || strcmp(value, "yes") == 0 ||
            strcmp(value, "enabled") == 0);
}

bool edge_network_dhcp_server(struct uci_context *context, struct uci_package *package,
                              const char *logical, bool static_ipv4, bool *enabled) {
    struct uci_section *section;
    if (package == NULL || !edge_net_unique_dhcp_section(context, package, logical, &section))
        return false;
    const char *mode = edge_net_dhcp_option(context, section, "dhcpv4", "");
    if (mode == NULL)
        return false;
    *enabled = static_ipv4 && section != NULL && !edge_net_dhcp_ignored(context, section) &&
               strcmp(mode, "disabled") != 0;
    return true;
}

bool edge_net_dhcp_ipv6_inactive(struct uci_context *context, struct uci_section *section) {
    const char *const names[] = {"ra", "dhcpv6", "ndp"};
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); ++index) {
        const char *mode = edge_net_dhcp_option(context, section, names[index], "disabled");
        if (mode == NULL || strcmp(mode, "disabled") != 0)
            return false;
    }
    return true;
}

bool edge_net_dhcp_pool_usable(struct uci_context *context, struct uci_section *section,
                               const iot_edge_v1_NetworkInterfaceConfig *config) {
    const char *start_text = edge_net_dhcp_option(context, section, "start", "100");
    const char *limit_text = edge_net_dhcp_option(context, section, "limit", "150");
    const char *mask_text = edge_net_dhcp_option(context, section, "netmask", "");
    uint32_t address, start, limit;
    if (!edge_net_parse_ipv4(config->ip, &address) ||
        (!edge_net_parse_uint32(start_text, 0, &start) && !edge_net_parse_ipv4(start_text, &start)) ||
        !edge_net_parse_uint32(limit_text, 10, &limit) || limit == 0U || mask_text == NULL)
        return false;

    uint32_t hostmask = UINT32_MAX >> config->prefix_length;
    if (*mask_text != '\0') {
        uint32_t mask, prefix;
        if (edge_net_parse_ipv4(mask_text, &mask)) {
            hostmask = ~mask;
            if ((hostmask & (hostmask + 1U)) != 0U)
                return false;
        } else if (edge_net_parse_uint32(mask_text, 10, &prefix) && prefix <= 32U) {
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
    return first != last || !edge_net_parse_ipv4(config->gateway, &gateway) ||
           ((address & ~hostmask) | (uint32_t)first) != gateway;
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

bool edge_net_vlan_id(const char *value, unsigned long *id) {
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
    while ((token = edge_net_next_device_token(&ports, &length)) != NULL) {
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
            if (!edge_net_vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid))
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

bool edge_net_vlan_device_compatible(struct uci_context *context, struct uci_package *package,
                                     const char *name, const char *parent, unsigned long vid) {
    struct uci_section *section;
    if (!edge_net_unique_device_section(context, package, name, &section))
        return false;
    if (section == NULL)
        return true;
    const char *type = uci_lookup_option_string(context, section, "type");
    if (type == NULL || type[0] == '\0')
        return true;
    const char *ifname = uci_lookup_option_string(context, section, "ifname");
    unsigned long configured_vid;
    return strcmp(type, "8021q") == 0 && ifname != NULL && strcmp(ifname, parent) == 0 &&
           edge_net_vlan_id(uci_lookup_option_string(context, section, "vid"), &configured_vid) &&
           configured_vid == vid;
}

/* board.json records which switch ports are CPU links and their Linux devices.
 * Use the current UCI memberships, not the factory roles: the RT305x switch
 * uses `vlan` as its on-wire VID, and only tags it on tagged CPU ports. */
void edge_net_visit_configured_vlans(struct uci_context *context, struct uci_package *package,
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
            if (cpu < 0 || !edge_net_valid_device_name(parent) || if_nametoindex(parent) == 0U ||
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
                    !edge_net_vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid) ||
                    cpu_port_mode(uci_lookup_option_string(context, section, "ports"), cpu) !=
                        CPU_TAGGED)
                    continue;
                char candidate[IFNAMSIZ];
                const int length = snprintf(candidate, sizeof(candidate), "%s.%lu", parent, vid);
                if (length > 0 && (size_t)length < sizeof(candidate) &&
                    edge_net_vlan_device_compatible(context, package, candidate, parent, vid) &&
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
        edge_net_visit_configured_vlans(context, package, store_vlan, &output);
    return output.count;
}

bool edge_network_interface_device(struct uci_context *context, struct uci_section *section,
                                   char device[33]) {
    if (!section || strcmp(section->type, "interface") ||
        !edge_net_valid_section_name(section->e.name) || !strcmp(section->e.name, "loopback"))
        return false;
    const char *proto = uci_lookup_option_string(context, section, "proto");
    if (!proto || (strcmp(proto, "static") && strcmp(proto, "dhcp"))) return false;
    char devices[8][33] = {{0}};
    size_t count = edge_network_option_devices(context, section, "device", devices, 8U, 0U);
    if (!count) count = edge_network_option_devices(context, section, "ifname", devices, 8U, 0U);
    const char *type = uci_lookup_option_string(context, section, "type");
    if (type && !strcmp(type, "bridge"))
        snprintf(device, 33U, "br-%s", section->e.name);
    else if (count == 1U)
        snprintf(device, 33U, "%s", devices[0]);
    else return false;
    return edge_net_valid_device_name(device);
}

void edge_net_prefix_to_mask(uint32_t prefix, char output[16]) {
    const uint32_t mask = htonl(0xFFFFFFFFU << (32U - prefix));
    (void)inet_ntop(AF_INET, &mask, output, 16U);
}

bool edge_net_set_option(struct uci_context *context, struct uci_package *package,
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

bool edge_net_delete_option(struct uci_context *context, struct uci_package *package,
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

bool edge_net_add_list_option(struct uci_context *context, struct uci_package *package,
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

int edge_net_optional_package(struct uci_context *context, const char *name,
                              struct uci_package **out) {
    const int rc = uci_load(context, name, out);
    return rc == UCI_ERR_NOTFOUND ? UCI_OK : rc;
}

bool edge_net_backup_package(struct uci_context *context, struct uci_package *package,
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

bool edge_net_commit_package(struct uci_context *context, struct uci_package **package) {
    return uci_save(context, *package) == UCI_OK && uci_commit(context, package, false) == UCI_OK;
}
