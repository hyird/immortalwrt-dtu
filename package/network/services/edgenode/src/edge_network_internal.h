#pragma once

#include "edge_network.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>

#include <json-c/json.h>
#include <uci.h>

#include "edge_interface.h"
#include "edge_paths.h"
#include "edge_process.h"
#include "edge_util.h"

#define NETWORK_BOARD "/etc/board.json"
#define NETWORK_BACKUP EDGE_NETWORK_BACKUP_PATH
#define DHCP_BACKUP EDGE_DHCP_BACKUP_PATH
#define MWAN3_BACKUP EDGE_MWAN3_BACKUP_PATH
#define MWAN3_SERVICE "/etc/init.d/mwan3"
#define NETWORK_STATE_DIR EDGE_NETWORK_STATE_DIR
#define NETWORK_PENDING_NAME EDGE_NETWORK_PENDING_NAME
#define NETWORK_PENDING EDGE_NETWORK_PENDING_PATH
#define NETWORK_CONFIRMED UINT64_MAX
#define NETWORK_ROLLED_BACK EDGE_NETWORK_ROLLED_BACK_PATH
#define NETWORK_ROLLBACK_FAILED EDGE_NETWORK_ROLLBACK_FAILED_PATH
#define NETWORK_RESTORE_ATTEMPTS 3U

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

typedef struct {
    char device[33], l3_device[33];
    bool up, dhcp, ipv4;
} edge_net_status;

extern const char *const edge_net_uplink_policies[3];

/* Shared UCI & validation helpers (edge_network_uci.c). */
void edge_net_set_error(char *output, size_t capacity, const char *message);
bool edge_net_parse_ipv4(const char *text, uint32_t *value);
bool edge_net_parse_uint32(const char *text, int base, uint32_t *value);
bool edge_net_valid_section_name(const char *value);
bool edge_net_valid_device_name(const char *value);
bool edge_net_selection_has_device(const edge_net_selection *selection, const char *name);
bool edge_net_selection_has_bridge(const edge_net_selection *selection, const char *name);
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
bool edge_net_add_list_option(struct uci_context *context, struct uci_package *package,
                              struct uci_section *section, const char *option, const char *value);
void edge_net_prefix_to_mask(uint32_t prefix, char output[16]);
int edge_net_optional_package(struct uci_context *context, const char *name,
                              struct uci_package **out);
bool edge_net_backup_package(struct uci_context *context, struct uci_package *package,
                             const char *path);
bool edge_net_commit_package(struct uci_context *context, struct uci_package **package);

/* Ownership & interface editing helpers (edge_network.c). */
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
void edge_net_discard_backups(void);
bool edge_net_commit_changes(struct uci_context *context, struct uci_package *network,
                             struct uci_package *dhcp, struct uci_package *mwan3,
                             bool switch_mode, int guard_fd, char *error, size_t error_size);

/* Runtime status / ubus helpers (edge_network_watch.c). */
bool edge_net_switch_management_ready(void);

/* Board topology, switch mode & mwan3 helpers (edge_network_managed.c). */
bool edge_net_managed_mwan3(struct uci_context *context, struct uci_package *mwan3);
bool edge_net_managed_policies(struct uci_context *context, struct uci_package *mwan3);
bool edge_net_mwan3_dependency_conflicts(struct uci_context *context,
                                         struct uci_package *mwan3);
bool edge_net_prepare_managed(struct uci_context *context, struct uci_package *network,
                              const iot_edge_v1_NetworkConfigRequest *request,
                              const char *protected_name, int guard_fd, char *error, size_t error_size);
