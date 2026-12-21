#include "edge_network_stage.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <uci.h>

#include "edge_interface.h"
#include "edge_network_interfaces.h"
#include "edge_network_internal.h"
#include "edge_network_uci.h"
#include "edge_paths.h"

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
            if (!edge_net_backup_package(context, *package, EDGE_DHCP_BACKUP_PATH)) {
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

static bool edge_net_add_list_option(struct uci_context *context, struct uci_package *package,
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

static void edge_net_prefix_to_mask(uint32_t prefix, char output[16]) {
    const uint32_t mask = htonl(0xFFFFFFFFU << (32U - prefix));
    (void)inet_ntop(AF_INET, &mask, output, 16U);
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

edge_net_stage_result edge_net_stage_interfaces(struct uci_context *context,
    struct uci_package *network, const iot_edge_v1_NetworkConfigRequest *request,
    const char *protected_name, edge_net_changes *changes, char *error, size_t error_size) {
    edge_net_selection selection = {0};
    if (!edge_net_validate_interfaces(context, network, request, protected_name,
                                      error, error_size, &selection))
        return EDGE_NET_STAGE_INVALID;

    struct uci_package *mwan3 = NULL;
    if (!edge_net_mwan3_for_reload(context, &mwan3, error, error_size))
        return EDGE_NET_STAGE_INVALID;
    if (!edge_net_backup_package(context, network, EDGE_NETWORK_BACKUP_PATH)) {
        edge_net_set_error(error, error_size, "cannot back up UCI network configuration");
        return EDGE_NET_STAGE_INVALID;
    }
    if (mwan3 && !edge_net_backup_package(context, mwan3, EDGE_MWAN3_BACKUP_PATH)) {
        edge_net_set_error(error, error_size, "cannot back up UCI mwan3 configuration");
        return EDGE_NET_STAGE_ABORT;
    }
    struct uci_package *dhcp = NULL;
    bool dhcp_changed = false;
    if (!stage_dhcp(context, &dhcp, request, &dhcp_changed, error, error_size))
        return EDGE_NET_STAGE_ABORT;
    for (pb_size_t index = 0; index < request->interfaces_count; ++index)
        if (!edge_net_apply_interface(context, network, &request->interfaces[index],
                                      selection.bridges[index]))
            return EDGE_NET_STAGE_REJECTED;

    /* Reload may regenerate managed trackers, but no mwan3 edit was staged. */
    *changes = (edge_net_changes){.network = network, .dhcp = dhcp_changed ? dhcp : NULL};
    return EDGE_NET_STAGE_READY;
}
