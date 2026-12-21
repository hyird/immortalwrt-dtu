#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Commands stay in the supervised VPN worker's process group. */
int edge_vpn_run_command(const char *const argv[], int input, int output,
                         unsigned timeout_ms);

/* Atomically publish a new key or return the existing publisher's key. */
bool edge_vpn_load_key(const char *key_path, uint8_t key[32]);
