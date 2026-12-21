#pragma once

#include "edge_network_stage.h"

#define EDGE_NET_WAN_COUNT 3U

typedef struct {
    const char *id, *modem;
    const char *ports[2];
    bool swconfig;
} edge_net_board;

/* The board is static. All packages and validated sections are borrowed from
 * context. A switch-only change may snapshot mwan3 without editing it. */
typedef struct {
    struct uci_context *context;
    struct uci_package *network, *dhcp, *mwan3;
    const edge_net_board *board;
    const char *protected_name;
    size_t port_count;
    struct uci_section *lan_dhcp;
    struct {
        struct uci_section *network, *dhcp;
    } retire[EDGE_NET_WAN_COUNT];
    struct uci_section *default_rule;
    const char *policy;
    bool sync_mwan3;
} edge_net_preset;

edge_net_stage_result edge_net_stage_preset(const edge_net_preset *preset,
    edge_net_changes *changes, char *error, size_t error_size);
