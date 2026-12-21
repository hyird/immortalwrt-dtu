#include "edge_network_preset.h"

#include <string.h>
#include <uci.h>

#include "edge_network_interfaces.h"
#include "edge_network_internal.h"
#include "edge_network_uci.h"
#include "edge_paths.h"

static bool stage_switch(const edge_net_preset *plan, char *error, size_t error_size) {
    struct uci_context *context = plan->context;
    struct uci_package *network = plan->network, *dhcp = plan->dhcp;
    iot_edge_v1_NetworkConfigRequest preset = iot_edge_v1_NetworkConfigRequest_init_zero;
    iot_edge_v1_NetworkInterfaceConfig *lan = &preset.interfaces[preset.interfaces_count++];
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    lan->bridge = true;
    strcpy(lan->logical_name, "lan");
    for (size_t i = 0; i < plan->port_count; ++i)
        strcpy(lan->bridge_ports[lan->bridge_ports_count++], plan->board->ports[i]);
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i)
        if (plan->retire[i].network) {
            iot_edge_v1_NetworkInterfaceConfig *removed = &preset.interfaces[preset.interfaces_count++];
            removed->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
            strcpy(removed->logical_name, plan->retire[i].network->e.name);
        }
    edge_net_selection selection = {0};
    if (!edge_net_validate_interfaces(context, network, &preset, plan->protected_name,
                                      error, error_size, &selection))
        return false;
    if (strcmp(selection.bridges[0], "br-lan")) {
        edge_net_set_error(error, error_size, "switch mode requires the br-lan device");
        return false;
    }
    for (pb_size_t i = 0; i < preset.interfaces_count; ++i)
        if (!edge_net_apply_interface(context, network, &preset.interfaces[i], selection.bridges[i]))
            goto rejected;

    struct uci_section *lan_network = uci_lookup_section(context, network, "lan");
    if (!edge_net_set_option(context, network, lan_network, "ipv6", "0") ||
        !edge_net_set_option(context, network, lan_network, "iface6rd", "0") ||
        !edge_net_set_option(context, network, lan_network, "delegate", "0") ||
        !edge_net_delete_option(context, network, lan_network, "ip6assign"))
        goto rejected;

    struct uci_section *lan_dhcp = plan->lan_dhcp;
    if (!lan_dhcp && (uci_add_section(context, dhcp, "dhcp", &lan_dhcp) != UCI_OK ||
                      !edge_net_set_option(context, dhcp, lan_dhcp, "interface", "lan")))
        goto rejected;
    const char *const services[] = {"dhcpv4", "ra", "dhcpv6", "ndp"};
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); ++i)
        if (!edge_net_set_option(context, dhcp, lan_dhcp, services[i], "disabled"))
            goto rejected;
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i) {
        struct uci_ptr ptr = {.p = dhcp, .s = plan->retire[i].dhcp};
        if (ptr.s && uci_delete(context, &ptr) != UCI_OK)
            goto rejected;
    }
    return true;
rejected:
    edge_net_set_error(error, error_size, "UCI rejected the switch mode configuration");
    return false;
}

edge_net_stage_result edge_net_stage_preset(const edge_net_preset *preset,
    edge_net_changes *changes, char *error, size_t error_size) {
    struct uci_context *context = preset->context;
    const bool switching = preset->dhcp != NULL;
    /* A managed network reload can regenerate and commit trackers. */
    if ((switching &&
         (!edge_net_backup_package(context, preset->network, EDGE_NETWORK_BACKUP_PATH) ||
          !edge_net_backup_package(context, preset->dhcp, EDGE_DHCP_BACKUP_PATH))) ||
        ((preset->policy || preset->sync_mwan3) &&
         !edge_net_backup_package(context, preset->mwan3, EDGE_MWAN3_BACKUP_PATH))) {
        edge_net_set_error(error, error_size, "cannot back up managed network configuration");
        return EDGE_NET_STAGE_ABORT;
    }
    if (switching && !stage_switch(preset, error, error_size))
        return EDGE_NET_STAGE_ABORT;
    if (preset->policy && !edge_net_set_option(context, preset->mwan3, preset->default_rule,
                                               "use_policy", preset->policy)) {
        edge_net_set_error(error, error_size, "UCI rejected the uplink preference");
        return EDGE_NET_STAGE_ABORT;
    }
    *changes = (edge_net_changes){
        .network = switching ? preset->network : NULL,
        .dhcp = preset->dhcp,
        .mwan3 = preset->policy ? preset->mwan3 : NULL,
    };
    return EDGE_NET_STAGE_READY;
}
