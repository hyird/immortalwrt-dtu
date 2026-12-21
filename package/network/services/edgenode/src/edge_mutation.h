#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "edge_firmware.h"
#include "edge_network.h"
#include "edge_util.h"
#include "edge_ws.h"

/*
 * Global system-mutation coordinator shared by network changes, firmware
 * upgrades, and VPN namespace/firewall mutations. Centralizes the exclusion
 * rules so no two global system transitions can overlap.
 */
typedef enum {
    EDGE_MUTATION_NETWORK = 1,
    EDGE_MUTATION_FIRMWARE = 2,
    EDGE_MUTATION_VPN = 3,
} edge_mutation_kind;

bool edge_ws_vpn_mutating(const edge_ws_app *app);

static inline bool edge_mutation_network_active(const edge_ws_app *app) {
    return (app != NULL && app->network_mutating) || edge_network_pending();
}

static inline bool edge_mutation_system_busy_for_vpn(const edge_ws_app *app) {
    return edge_mutation_network_active(app) || edge_firmware_active();
}

static inline bool edge_mutation_cross_process_busy(void) {
    return edge_network_pending() || edge_firmware_lock_active();
}

static inline bool edge_mutation_can_start_network(const edge_ws_app *app,
                                                   char *reason, size_t reason_size) {
    if (edge_mutation_network_active(app)) {
        edge_set_error(reason, reason_size,
                       "another network change is waiting for confirmation");
        return false;
    }
    if (edge_firmware_active()) {
        edge_set_error(reason, reason_size,
                       "firmware update is in progress");
        return false;
    }
    if (edge_ws_vpn_mutating(app)) {
        edge_set_error(reason, reason_size,
                       "VPN network changes are in progress");
        return false;
    }
    return true;
}

static inline bool edge_mutation_can_start_firmware(const edge_ws_app *app,
                                                    char *reason, size_t reason_size) {
    if (edge_mutation_network_active(app)) {
        edge_set_error(reason, reason_size,
                       "network configuration is waiting for confirmation");
        return false;
    }
    if (edge_ws_vpn_mutating(app)) {
        edge_set_error(reason, reason_size,
                       "VPN network changes are in progress");
        return false;
    }
    return true;
}

static inline bool edge_mutation_can_start_vpn(const edge_ws_app *app,
                                               char *reason, size_t reason_size) {
    if (edge_mutation_network_active(app)) {
        edge_set_error(reason, reason_size,
                       "network configuration is waiting for confirmation");
        return false;
    }
    if (edge_firmware_active()) {
        edge_set_error(reason, reason_size,
                       "firmware update is in progress");
        return false;
    }
    return true;
}
