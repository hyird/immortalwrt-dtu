#pragma once

#include "edge_network.h"

#define MWAN3_SERVICE "/etc/init.d/mwan3"

extern const char *const edge_net_uplink_policies[3];

/* Borrowed from the caller's UCI context. Only packages with staged edits
 * are committed; a reload can also affect a backup-only package. */
typedef struct {
    struct uci_package *network, *dhcp, *mwan3;
} edge_net_changes;

typedef enum {
    EDGE_NET_STAGE_INVALID,  /* No transaction-owned backups. */
    EDGE_NET_STAGE_ABORT,    /* Discard snapshots, no reload needed. */
    EDGE_NET_STAGE_REJECTED, /* Direct manual edits require synchronous recovery. */
    EDGE_NET_STAGE_READY,
} edge_net_stage_result;

bool edge_net_backup_package(struct uci_context *context, struct uci_package *package,
                             const char *path);
edge_net_stage_result edge_net_stage_interfaces(struct uci_context *context,
    struct uci_package *network, const iot_edge_v1_NetworkConfigRequest *request,
    const char *protected_name, edge_net_changes *changes, char *error, size_t error_size);
edge_net_stage_result edge_net_stage_managed(struct uci_context *context,
    struct uci_package *network, const iot_edge_v1_NetworkConfigRequest *request,
    const char *protected_name, edge_net_changes *changes, char *error, size_t error_size);
