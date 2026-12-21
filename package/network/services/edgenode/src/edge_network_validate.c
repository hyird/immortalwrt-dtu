#include "edge_network_interfaces.h"

#include <stdio.h>
#include <string.h>
#include <uci.h>

#include "edge_interface.h"
#include "edge_network_internal.h"
#include "edge_network_uci.h"

bool edge_net_selection_has_device(const edge_net_selection *selection, const char *name) {
    for (size_t index = 0; index < selection->count; ++index)
        if (strcmp(selection->names[index], name) == 0)
            return true;
    return false;
}

static bool edge_net_selection_has_bridge(const edge_net_selection *selection, const char *name) {
    for (size_t index = 0; index < sizeof(selection->bridges) / sizeof(selection->bridges[0]); ++index)
        if (selection->bridges[index][0] != '\0' && strcmp(selection->bridges[index], name) == 0)
            return true;
    return false;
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

static bool match_selected_vlan(const char *name, void *data) {
    edge_net_selection *selection = data;
    for (size_t index = 0; index < selection->count; ++index)
        if (!selection->present[index] && strcmp(selection->names[index], name) == 0) {
            selection->present[index] = true;
            return --selection->missing != 0U;
        }
    return true;
}

static bool validate_devices(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size,
                             edge_net_selection *selection) {
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (config->operation != iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT)
            continue;
        const pb_size_t count = config->bridge ? config->bridge_ports_count : 1U;
        for (pb_size_t item = 0; item < count; ++item) {
            const char *device = config->bridge ? config->bridge_ports[item] : config->device;
            if (!edge_net_valid_device_name(device) ||
                edge_network_protected_device(device, protected_name)) {
                edge_net_set_error(error, error_size,
                                   "network request contains an invalid or protected 4G device");
                return false;
            }
            if (edge_interface_is_ap_device(device)) {
                /* Old reports included hotplug APs as bridge members. */
                if (config->bridge)
                    continue;
                edge_net_set_error(error, error_size,
                                   "AP devices are attached by wireless configuration");
                return false;
            }
            if (edge_net_selection_has_device(selection, device)) {
                edge_net_set_error(error, error_size,
                                   "one device cannot be assigned to multiple interfaces");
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

static bool resolve_bridge_name(struct uci_context *context, struct uci_package *package,
    const iot_edge_v1_NetworkInterfaceConfig *config, char name[IFNAMSIZ]) {
    const char *source = config->previous_logical_name[0] != '\0'
        ? config->previous_logical_name : config->logical_name;
    struct uci_section *section = uci_lookup_section(context, package, source);
    struct uci_section *existing;
    if (section != NULL && strcmp(section->type, "interface") == 0) {
        char legacy_name[IFNAMSIZ];
        const char *device = NULL;
        if (edge_net_section_type(context, section, "bridge")) {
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
            if (!edge_net_unique_device_section(context, package, device, &existing))
                return false;
            if (existing != NULL && edge_net_section_type(context, existing, "bridge")) {
                if (strlen(device) >= IFNAMSIZ || !edge_net_valid_device_name(device))
                    return false;
                strcpy(name, device);
                return true;
            }
        }
    }
    snprintf(name, IFNAMSIZ, "br-%.*s", IFNAMSIZ - 4, config->logical_name);
    return edge_net_unique_device_section(context, package, name, &existing) &&
           (existing == NULL || edge_net_section_type(context, existing, "bridge"));
}

static bool ownership_conflicts(const edge_net_ownership *owner, const char *device) {
    if (owner->modified)
        return edge_network_protected_device(device, owner->protected_name);
    if (edge_net_selection_has_device(owner->selection, device) ||
        edge_net_selection_has_bridge(owner->selection, device))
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

static bool bridge_ownership_conflicts(const edge_net_ownership *owner, const char *device) {
    struct uci_element *element;
    uci_foreach_element(&owner->package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        const bool vlan = strcmp(section->type, "bridge-vlan") == 0;
        if (!vlan && (strcmp(section->type, "device") != 0 ||
                      !edge_net_section_type(owner->context, section, "bridge")))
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
        if (edge_net_option_ownership_conflicts(owner, ports, false, vlan))
            return true;
    }
    return false;
}

static bool token_ownership_conflicts(const edge_net_ownership *owner, const char *value,
                                      bool follow_bridge, bool vlan_ports) {
    size_t length;
    const char *token;
    while ((token = edge_net_next_device_token(&value, &length)) != NULL) {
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

bool edge_net_option_ownership_conflicts(const edge_net_ownership *owner,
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
    char *error, size_t error_size, edge_net_selection *selection) {
    bool valid = false;
    if (selection->missing != 0U) {
        edge_net_visit_configured_vlans(context, package, match_selected_vlan, selection);
        if (selection->missing != 0U) {
            edge_net_set_error(error, error_size, "network request contains an unknown device");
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
            edge_network_protected_device(name, protected_name) ||
            edge_net_selection_has_device(selection, name) ||
            edge_net_selection_has_bridge(selection, name)) {
            edge_net_set_error(error, error_size,
                               "network request conflicts with a configured bridge name");
            goto done;
        }
        strcpy(selection->bridges[index], name);
    }

    edge_net_ownership owner = { .context = context, .package = package,
        .selection = selection, .protected_name = protected_name };
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "interface") != 0)
            continue;
        owner.modified = request_modifies(request, element->name);
        const bool legacy = edge_net_section_type(context, section, "bridge");
        struct uci_option *binding = uci_lookup_option(context, section, "device");
        if (binding == NULL)
            binding = uci_lookup_option(context, section, "ifname");
        bool conflict = edge_net_option_ownership_conflicts(&owner, binding, true, false);
        if (legacy && !conflict) {
            struct uci_option *ports = uci_lookup_option(context, section, "ports");
            if (ports == NULL)
                ports = uci_lookup_option(context, section, "ifname");
            conflict = edge_net_option_ownership_conflicts(&owner, ports, false, false);
        }
        if (conflict) {
            edge_net_set_error(error, error_size, owner.modified
                ? "logical interface owns the protected 4G uplink"
                : "device is already owned by another UCI logical interface");
            goto done;
        }
    }
    valid = true;
done:
    return valid;
}

bool edge_net_validate_interfaces(struct uci_context *context, struct uci_package *package,
                                  const iot_edge_v1_NetworkConfigRequest *request,
                                  const char *protected_name, char *error, size_t error_size,
                                  edge_net_selection *selection) {
    if (request->interfaces_count == 0U || request->interfaces_count > 8U) {
        edge_net_set_error(error, error_size,
                           "network request must contain between one and eight interfaces");
        return false;
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (!edge_net_valid_section_name(config->logical_name) ||
            strcmp(config->logical_name, "loopback") == 0) {
            edge_net_set_error(error, error_size, "UCI logical interface name is invalid");
            return false;
        }
        if (config->previous_logical_name[0] != '\0' &&
            (config->operation !=
                 iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT ||
             !edge_net_valid_section_name(config->previous_logical_name) ||
             strcmp(config->previous_logical_name, "loopback") == 0 ||
             strcmp(config->previous_logical_name, config->logical_name) == 0)) {
            edge_net_set_error(error, error_size, "previous UCI logical interface name is invalid");
            return false;
        }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (strcmp(request->interfaces[previous].logical_name,
                       config->logical_name) == 0) {
                edge_net_set_error(error, error_size, "logical interface is duplicated");
                return false;
            }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (config->previous_logical_name[0] != '\0' &&
                strcmp(request->interfaces[previous].previous_logical_name,
                       config->previous_logical_name) == 0) {
                edge_net_set_error(error, error_size, "previous logical interface is duplicated");
                return false;
            }
        if (config->operation ==
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE) {
            if (config->has_dhcp_server) {
                edge_net_set_error(error, error_size,
                                   "DHCPv4 server setting requires an interface upsert");
                return false;
            }
            continue;
        }
        if (config->operation !=
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT) {
            edge_net_set_error(error, error_size, "network operation is invalid");
            return false;
        }
        if (config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP &&
            config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            edge_net_set_error(error, error_size, "address mode must be DHCP or static");
            return false;
        }
        if (config->has_dhcp_server && config->dhcp_server &&
            config->mode != iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            edge_net_set_error(error, error_size, "DHCPv4 server requires static IPv4");
            return false;
        }
        if (config->bridge) {
            if (strlen(config->logical_name) > 12U || config->device[0] != '\0' ||
                config->bridge_ports_count == 0U ||
                config->bridge_ports_count > 8U) {
                edge_net_set_error(error, error_size, "bridge interface or member list is invalid");
                return false;
            }
        } else if (config->device[0] == '\0' ||
                   config->bridge_ports_count != 0U) {
            edge_net_set_error(error, error_size, "non-bridge interface must use one device");
            return false;
        }
        if (config->mode ==
            iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            if (!edge_network_validate_static(config->ip, config->prefix_length,
                                              config->gateway, error, error_size))
                return false;
        } else if (config->ip[0] != '\0' || config->prefix_length != 0U ||
                   config->gateway[0] != '\0') {
            edge_net_set_error(error, error_size, "DHCP interface cannot contain a static address");
            return false;
        }
    }
    return validate_devices(request, protected_name, error, error_size, selection) &&
           validate_existing_ownership(context, package, request, protected_name,
                                       error, error_size, selection);
}
