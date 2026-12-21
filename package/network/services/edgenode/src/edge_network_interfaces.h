#pragma once

#include <net/if.h>

#include "edge_network.h"

struct uci_option;

typedef struct {
    const char *names[64];
    bool present[64];
    size_t count, missing;
    char bridges[8][IFNAMSIZ];
} edge_net_selection;

typedef struct {
    struct uci_context *context;
    struct uci_package *package;
    const edge_net_selection *selection;
    const char *protected_name;
    bool modified, descendants;
} edge_net_ownership;

bool edge_net_selection_has_device(const edge_net_selection *selection, const char *name);
bool edge_net_option_ownership_conflicts(const edge_net_ownership *owner,
                                         const struct uci_option *option,
                                         bool follow_bridge, bool vlan_ports);
bool edge_net_validate_interfaces(struct uci_context *context, struct uci_package *package,
                                  const iot_edge_v1_NetworkConfigRequest *request,
                                  const char *protected_name, char *error, size_t error_size,
                                  edge_net_selection *selection);
bool edge_net_apply_interface(struct uci_context *context, struct uci_package *package,
                              const iot_edge_v1_NetworkInterfaceConfig *config,
                              const char *bridge_name);

/* Select the managed package that netifd may regenerate on a manual edit. */
bool edge_net_mwan3_for_reload(struct uci_context *context, struct uci_package **out,
                               char *error, size_t error_size);
