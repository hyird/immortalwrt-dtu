#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void edge_net_set_error(char *output, size_t capacity, const char *message);
bool edge_net_parse_ipv4(const char *text, uint32_t *value);
bool edge_net_valid_section_name(const char *value);
bool edge_net_valid_device_name(const char *value);
bool edge_net_switch_management_ready(void);
