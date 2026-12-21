#include "edge_network_internal.h"

#include <sys/file.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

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

bool edge_network_pending(void) {
    return access(NETWORK_PENDING, F_OK) == 0;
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
            edge_net_set_error(error, error_size, "cannot read UCI DHCP configuration");
            return false;
        }

        struct uci_section *section, *target;
        const char *source = renaming ? config->previous_logical_name : config->logical_name;
        if (!edge_net_unique_dhcp_section(context, *package, source, &section) ||
            (renaming && (!edge_net_unique_dhcp_section(context, *package, config->logical_name, &target) ||
                          target != NULL))) {
            edge_net_set_error(error, error_size,
                               "UCI DHCP section is ambiguous or rename target is in use");
            return false;
        }

        const bool enable = config->has_dhcp_server && config->dhcp_server;
        const bool clear_ignore = enable && edge_net_dhcp_ignored(context, section);
        if (clear_ignore && !edge_net_dhcp_ipv6_inactive(context, section)) {
            edge_net_set_error(error, error_size,
                               "cannot enable DHCPv4 on an ignored section with IPv6 services");
            return false;
        }
        if (enable && !edge_net_dhcp_pool_usable(context, section, config)) {
            edge_net_set_error(error, error_size, "DHCPv4 lease pool has no usable addresses");
            return false;
        }
        const char *desired = enable ? "server" : "disabled";
        const char *mode = edge_net_dhcp_option(context, section, "dhcpv4", "");
        const bool set_mode = config->has_dhcp_server && (section != NULL || enable) &&
                              (mode == NULL || strcmp(mode, desired) != 0);
        if (!set_mode && !clear_ignore && !(section != NULL && (deleting || renaming)))
            continue;

        if (!*changed) {
            if (!edge_net_backup_package(context, *package, DHCP_BACKUP)) {
                edge_net_set_error(error, error_size, "cannot back up UCI DHCP configuration");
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
             !edge_net_set_option(context, *package, section, "interface", config->logical_name)) ||
            (clear_ignore && !edge_net_delete_option(context, *package, section, "ignore")) ||
            (set_mode && !edge_net_set_option(context, *package, section, "dhcpv4", desired)))
            goto rejected;
    }
    return true;

rejected:
    edge_net_set_error(error, error_size, "UCI rejected the DHCP configuration");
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
            !edge_net_set_option(context, package, bridge, options[i], option->v.string))
            return false;
        if (option->type == UCI_TYPE_LIST) {
            struct uci_element *item;
            uci_foreach_element(&option->v.list, item)
                if (!edge_net_add_list_option(context, package, bridge, options[i], item->name))
                    return false;
        }
    }
    return true;
}

static bool apply_bridge(struct uci_context *context, struct uci_package *package,
    struct uci_section *interface, const iot_edge_v1_NetworkInterfaceConfig *config,
    const char *name) {
    struct uci_section *bridge;
    if (!edge_net_unique_device_section(context, package, name, &bridge))
        return false;
    if (bridge == NULL) {
        if (uci_add_section(context, package, "device", &bridge) != UCI_OK ||
            !edge_net_set_option(context, package, bridge, "name", name) ||
            !edge_net_set_option(context, package, bridge, "type", "bridge"))
            return false;
    } else if (!edge_net_section_type(context, bridge, "bridge")) {
        return false;
    }
    if (edge_net_section_type(context, interface, "bridge") &&
        !migrate_legacy_bridge_options(context, package, interface, bridge))
        return false;
    if (!edge_net_delete_option(context, package, bridge, "ports") ||
        !edge_net_delete_option(context, package, bridge, "ifname"))
        return false;
    for (pb_size_t index = 0; index < config->bridge_ports_count; ++index) {
        const char *port = config->bridge_ports[index];
        if (!edge_interface_is_ap_device(port) &&
            !edge_net_add_list_option(context, package, bridge, "ports", port))
            return false;
    }
    return true;
}

bool edge_net_apply_interface(struct uci_context *context,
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
    const bool was_legacy_bridge = edge_net_section_type(context, section, "bridge");
    bool applied = (!config->bridge || apply_bridge(context, package, section, config, bridge_name)) &&
                   edge_net_set_option(context, package, section, "proto", protocol) &&
                   edge_net_set_option(context, package, section, "device",
                                       config->bridge ? bridge_name : config->device) &&
                   edge_net_delete_option(context, package, section, "ifname") &&
                   edge_net_delete_option(context, package, section, "type") &&
                   (!was_legacy_bridge || edge_net_delete_option(context, package, section, "ports"));
    if (config->mode ==
        iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
        char netmask[16];
        edge_net_prefix_to_mask(config->prefix_length, netmask);
        applied = applied &&
                  edge_net_set_option(context, package, section, "ipaddr", config->ip) &&
                  edge_net_set_option(context, package, section, "netmask", netmask);
        applied = applied &&
                  (config->gateway[0] != '\0'
                       ? edge_net_set_option(context, package, section, "gateway", config->gateway)
                       : edge_net_delete_option(context, package, section, "gateway"));
    } else {
        applied = applied &&
                  edge_net_delete_option(context, package, section, "ipaddr") &&
                  edge_net_delete_option(context, package, section, "netmask") &&
                  edge_net_delete_option(context, package, section, "gateway");
    }
    return applied;
}

void edge_net_discard_backups(void) {
    unlink(NETWORK_BACKUP);
    unlink(DHCP_BACKUP);
    unlink(MWAN3_BACKUP);
}

static bool failed_commit(bool switch_mode, char *error, size_t error_size) {
    if (restore_network_once(switch_mode)) {
        edge_net_discard_backups();
        edge_net_set_error(error, error_size, "UCI rejected the network configuration");
    } else {
        edge_net_set_error(error, error_size,
                           "UCI rejected the network configuration; rollback failed, backup retained");
    }
    return false;
}

bool edge_net_commit_changes(struct uci_context *context, struct uci_package *network,
                             struct uci_package *dhcp, struct uci_package *mwan3,
                             bool switch_mode, int guard_fd, char *error, size_t error_size) {
    /* No save (including UCI deltas) until the owner knows all backups are complete. */
    if (guard_fd >= 0 && send(guard_fd, "C", 1, MSG_NOSIGNAL) != 1)
        return false;
    if ((!network || edge_net_commit_package(context, &network)) &&
        (!dhcp || edge_net_commit_package(context, &dhcp)) &&
        (!mwan3 || edge_net_commit_package(context, &mwan3)))
        return true;
    if (guard_fd < 0)
        return failed_commit(switch_mode, error, error_size);
    edge_net_set_error(error, error_size, "UCI rejected the network configuration");
    return false; /* The owner restores even if this process is killed. */
}

static bool prepare_interfaces(struct uci_context *context, struct uci_package *network,
    const iot_edge_v1_NetworkConfigRequest *request, const char *protected_name,
    int guard_fd, char *error, size_t error_size) {
    edge_net_selection selection = {0};
    if (!edge_net_validate_interfaces(context, network, request, protected_name, error, error_size, &selection))
        return false;
    struct uci_package *mwan3 = NULL;
    if (access(MWAN3_SERVICE, X_OK) == 0 && edge_net_optional_package(context, "mwan3", &mwan3) != UCI_OK) {
        edge_net_set_error(error, error_size, "cannot read UCI mwan3 configuration");
        return false;
    }
    const bool save_mwan3 = edge_net_managed_mwan3(context, mwan3);
    if (save_mwan3 && !edge_net_managed_policies(context, mwan3)) {
        edge_net_set_error(error, error_size, "managed IPv4 uplink policies cannot be regenerated safely");
        return false;
    }
    if (save_mwan3 && edge_net_mwan3_dependency_conflicts(context, mwan3)) {
        edge_net_set_error(error, error_size, "network change conflicts with a custom mwan3 dependency");
        return false;
    }
    if (!edge_net_backup_package(context, network, NETWORK_BACKUP)) {
        edge_net_set_error(error, error_size, "cannot back up UCI network configuration");
        return false;
    }
    if (save_mwan3 && !edge_net_backup_package(context, mwan3, MWAN3_BACKUP)) {
        edge_net_discard_backups();
        edge_net_set_error(error, error_size, "cannot back up UCI mwan3 configuration");
        return false;
    }
    struct uci_package *dhcp = NULL;
    bool dhcp_changed = false;
    if (!stage_dhcp(context, &dhcp, request, &dhcp_changed, error, error_size)) {
        edge_net_discard_backups();
        return false;
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index)
        if (!edge_net_apply_interface(context, network, &request->interfaces[index], selection.bridges[index])) {
            if (guard_fd < 0)
                return failed_commit(false, error, error_size);
            edge_net_set_error(error, error_size, "UCI rejected the network configuration");
            return false;
        }
    return edge_net_commit_changes(context, network, dhcp_changed ? dhcp : NULL, NULL,
                                   false, guard_fd, error, error_size);
}

static bool validate_request(const iot_edge_v1_NetworkConfigRequest *request,
                             char *error, size_t error_size) {
    if (edge_network_pending()) {
        edge_net_set_error(error, error_size, "another network change is waiting for confirmation");
        return false;
    }
    if (access(NETWORK_BACKUP, F_OK) == 0 || access(DHCP_BACKUP, F_OK) == 0 ||
        access(MWAN3_BACKUP, F_OK) == 0) {
        edge_net_set_error(error, error_size, "previous network backup requires recovery");
        return false;
    }
    if (!request || request->request_id.size != 16U) {
        edge_net_set_error(error, error_size, "network request ID must be 16 bytes");
        return false;
    }
    if (request->rollback_timeout_sec < 30U || request->rollback_timeout_sec > 300U) {
        edge_net_set_error(error, error_size, "rollback timeout must be between 30 and 300 seconds");
        return false;
    }
    if ((unsigned)request->uplink_preference >=
        sizeof(edge_net_uplink_policies) / sizeof(edge_net_uplink_policies[0])) {
        edge_net_set_error(error, error_size, "uplink preference is invalid");
        return false;
    }
    const bool managed = request->switch_mode || request->uplink_preference != 0;
    if (managed && request->interfaces_count) {
        edge_net_set_error(error, error_size,
                           "managed networking cannot be combined with manual interface edits");
        return false;
    }
    return true;
}

static bool prepare_request(const iot_edge_v1_NetworkConfigRequest *request,
                            const char *protected_device_name, int guard_fd,
                            char *error, size_t error_size) {
    const bool managed = request->switch_mode || request->uplink_preference != 0;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *network = NULL;
    bool ok = false;
    if (!context || uci_load(context, "network", &network) != UCI_OK)
        edge_net_set_error(error, error_size, "cannot read UCI network configuration");
    else if (managed)
        ok = edge_net_prepare_managed(context, network, request, protected_device_name,
                                      guard_fd, error, error_size);
    else
        ok = prepare_interfaces(context, network, request, protected_device_name,
                                guard_fd, error, error_size);
    if (context)
        uci_free_context(context);
    return ok;
}

bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size) {
    return validate_request(request, error, error_size) &&
           prepare_request(request, protected_device_name, -1, error, error_size);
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
        edge_net_discard_backups();
    const bool reported = write_marker(
        restored ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED, marker);
    /* Failed recovery must not gate other mutations forever. The retained
     * backup independently prevents another network apply from replacing it. */
    unlink(NETWORK_PENDING);
    return restored && reported;
}

static int reserve_transaction(const edge_network_transaction *transaction) {
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (!pending_lock(fd, LOCK_EX) ||
        write(fd, transaction, sizeof(*transaction)) != (ssize_t)sizeof(*transaction)) {
        unlink(NETWORK_PENDING);
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}

static _Noreturn void watch_transaction(int fd, const edge_network_transaction *transaction,
                                        uint32_t timeout_sec) {
    sleep(1U);
    if (reload_network(transaction->switch_mode, false) && wait_for_confirmation(fd, timeout_sec)) {
        edge_net_discard_backups();
        unlink(NETWORK_PENDING);
        _exit(0);
    }
    _exit(finish_rollback(&transaction->ids, restore_network(transaction->switch_mode)) ? 0 : 1);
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
    const int fd = reserve_transaction(&transaction);
    if (fd < 0) {
        if (errno != EEXIST)
            (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
        return false;
    }
    const int worker = edge_process_detach();
    if (worker < 0)
        (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
    if (worker == 0) {
        edge_process_close_inherited_fds(fd);
        watch_transaction(fd, &transaction, rollback_timeout_sec);
    }
    close(fd);
    return worker > 0;
}

/* Only the writer is subject to the preparation timeout. The detached owner
 * survives daemon reload, closes the transaction and performs any recovery. */
static bool prepare_supervised(const iot_edge_v1_NetworkConfigRequest *request,
                               const char *protected_name, edge_network_job_reply *reply) {
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel) != 0)
        return false;
    const pid_t writer = fork();
    if (writer == 0) {
        close(channel[0]);
        edge_process_close_inherited_fds(channel[1]);
        reply->activated = prepare_request(request, protected_name, channel[1],
                                           reply->message, sizeof(reply->message));
        _exit(send(channel[1], reply, sizeof(*reply), MSG_NOSIGNAL) == (ssize_t)sizeof(*reply)
                  ? 0 : 1);
    }
    close(channel[1]);
    bool committing = false;
    if (writer > 0) {
        const uint64_t deadline = edge_monotonic_ms() + 120000U;
        struct pollfd event = {.fd = channel[0], .events = POLLIN};
        for (;;) {
            const uint64_t now = edge_monotonic_ms();
            const int ready = now < deadline ? poll(&event, 1, (int)(deadline - now)) : 0;
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0) {
                (void)kill(writer, SIGKILL);
                break;
            }
            const ssize_t size = recv(channel[0], reply, sizeof(*reply), 0);
            if (size == 1) {
                committing = true;
                *reply = (edge_network_job_reply){0};
                continue;
            }
            if (size != (ssize_t)sizeof(*reply))
                *reply = (edge_network_job_reply){0};
            break;
        }
        while (waitpid(writer, NULL, 0) < 0 && errno == EINTR) {}
        /* The first save can race the timeout between poll and kill. */
        char phase;
        if (!committing && recv(channel[0], &phase, 1, MSG_DONTWAIT) == 1 && phase == 'C')
            committing = true;
    }
    close(channel[0]);
    return committing;
}

bool edge_network_start(const iot_edge_v1_NetworkConfigRequest *request,
                        const char *protected_device_name, const uint8_t platform_id[16],
                        int notify_fd, char *error, size_t error_size) {
    if (!validate_request(request, error, error_size))
        return false;
    const int owner = edge_process_detach();
    if (owner < 0)
        edge_net_set_error(error, error_size, "cannot start network rollback watchdog");
    if (owner != 0)
        return owner > 0;

    edge_process_reset_signals();
    edge_process_close_inherited_fds(notify_fd);
    edge_network_transaction transaction = {.switch_mode = request->switch_mode};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request->request_id.bytes, 16U);
    edge_network_job_reply reply = {0};
    const int fd = reserve_transaction(&transaction);
    if (fd < 0) {
        edge_net_set_error(reply.message, sizeof(reply.message), "cannot reserve network configuration");
    } else {
        /* If stop won the race before reservation, a replacement daemon may
         * already have admitted another mutation. Do not start new writes. */
        char unused;
        if (recv(notify_fd, &unused, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
            unlink(NETWORK_PENDING);
            _exit(1);
        }
        const bool committing = prepare_supervised(request, protected_device_name, &reply);
        if (!reply.activated) {
            if (committing)
                (void)finish_rollback(&transaction.ids, restore_network(request->switch_mode));
            else {
                edge_net_discard_backups();
                unlink(NETWORK_PENDING);
            }
            if (!reply.message[0])
                edge_net_set_error(reply.message, sizeof(reply.message),
                                   "network configuration worker timed out or exited");
        }
    }
    ssize_t sent;
    do {
        sent = send(notify_fd, &reply, sizeof(reply), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    close(notify_fd);
    if (!reply.activated)
        _exit(1);
    watch_transaction(fd, &transaction, request->rollback_timeout_sec);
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
        if (transaction->switch_mode && !edge_net_switch_management_ready()) {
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
