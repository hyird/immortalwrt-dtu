#pragma once

#include "edge_network.h"

#define NETWORK_BOARD "/etc/board.json"

bool edge_net_parse_uint32(const char *text, int base, uint32_t *value);
const char *edge_net_next_device_token(const char **value, size_t *length);
bool edge_net_section_type(struct uci_context *context, struct uci_section *section,
                           const char *type);
bool edge_net_unique_device_section(struct uci_context *context,
                                    struct uci_package *package, const char *device,
                                    struct uci_section **result);
const char *edge_net_dhcp_option(struct uci_context *context, struct uci_section *section,
                                 const char *name, const char *fallback);
bool edge_net_unique_dhcp_section(struct uci_context *context, struct uci_package *package,
                                  const char *logical, struct uci_section **result);
bool edge_net_dhcp_ignored(struct uci_context *context, struct uci_section *section);
bool edge_net_dhcp_ipv6_inactive(struct uci_context *context, struct uci_section *section);
bool edge_net_dhcp_pool_usable(struct uci_context *context, struct uci_section *section,
                               const iot_edge_v1_NetworkInterfaceConfig *config);
bool edge_net_vlan_id(const char *value, unsigned long *id);
bool edge_net_vlan_device_compatible(struct uci_context *context, struct uci_package *package,
                                     const char *name, const char *parent, unsigned long vid);
void edge_net_visit_configured_vlans(struct uci_context *context, struct uci_package *package,
                                     bool (*visit)(const char *, void *), void *data);
bool edge_net_set_option(struct uci_context *context, struct uci_package *package,
                         struct uci_section *section, const char *option, const char *value);
bool edge_net_delete_option(struct uci_context *context, struct uci_package *package,
                            struct uci_section *section, const char *option);
int edge_net_optional_package(struct uci_context *context, const char *name,
                              struct uci_package **out);
