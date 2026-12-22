#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EDGE_MAX_PLATFORMS 4U
#define EDGE_URL_MAX 255U
#define EDGE_BOOTSTRAP_PLATFORM_ID "00000000-0000-7000-8000-000000000001"

typedef struct {
    uint8_t id[16];
    char name[49];
    /* HTTP or HTTPS platform base address without a path. */
    char url[EDGE_URL_MAX + 1U];
    bool enabled;
    uint16_t priority;
    uint16_t reconnect_interval_sec;
    uint32_t outbox_max_bytes;
    bool bootstrap;
} edge_platform_config;

typedef struct {
    bool enabled;
    uint16_t port;
    uint8_t unit_id;
    char interface_name[33];
} edge_gateway_config;

typedef struct {
    char imei[16];
    char model[129];
    char serial_port[97];
    char lan_interface[33];
    char wan_interface[33];
    char modem_at_port[97];
    char modem_status_path[129];
    edge_gateway_config gateway;
    bool bridge;
    bool serial_rs485;
    bool terminal_available, external_io_available;
    uint16_t heartbeat_interval_sec;
    uint8_t platform_count;
    edge_platform_config platforms[EDGE_MAX_PLATFORMS];
} edge_app_config;

/* Loads /etc/config/edgenode through libuci. error never contains credentials. */
bool edge_config_load(edge_app_config *config, char *error, size_t error_size);

bool edge_config_save_modbus_gateway(const edge_gateway_config *config);
