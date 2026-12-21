#pragma once

#include "edge_firmware.h"
#include "edge_network.h"

typedef enum {
    EDGE_MUTATION_READY,
    EDGE_MUTATION_NETWORK_BUSY,
    EDGE_MUTATION_FIRMWARE_BUSY,
    EDGE_MUTATION_VPN_BUSY,
} edge_mutation_result;

static inline bool edge_mutation_network_active(bool network_job) {
    return network_job || edge_network_pending();
}

/* Firmware owns its own lock, including re-entry by its current owner. */
static inline edge_mutation_result edge_mutation_check(bool network_job,
                                                        bool check_firmware,
                                                        bool vpn_busy) {
    if (edge_mutation_network_active(network_job))
        return EDGE_MUTATION_NETWORK_BUSY;
    if (check_firmware && edge_firmware_active())
        return EDGE_MUTATION_FIRMWARE_BUSY;
    return vpn_busy ? EDGE_MUTATION_VPN_BUSY : EDGE_MUTATION_READY;
}

static inline bool edge_mutation_cross_process_busy(void) {
    return edge_network_pending() || edge_firmware_lock_active();
}
