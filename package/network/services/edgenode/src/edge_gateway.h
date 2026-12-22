#pragma once

#include "edge_app.h"
#include "edge_modbus_gateway.h"
#include "edge_platform.h"

typedef struct {
    bool active;
    bool external_io;
    uint8_t command_id[16], platform_id[16], device_id[16];
} edge_gateway_command;

typedef struct {
    edge_modbus_gateway *map;
    edge_modbus_gateway_server *server;
    bool network_available;
    char device[33], error[257];
    edge_gateway_command pending;
} edge_gateway;

typedef enum {
    EDGE_MAP_UNCHANGED,
    EDGE_MAP_CREATED,
    EDGE_MAP_REPLACED,
} edge_map_change;

bool edge_gateway_publish(edge_modbus_gateway *map, edge_map_change *change);
void edge_gateway_finish(edge_map_change change, bool committed);
void edge_gateway_activate(edge_gateway *gateway, edge_modbus_gateway *map);
void edge_gateway_close(edge_gateway *gateway);
bool edge_gateway_settings(edge_app *app, const iot_edge_v1_ModbusGatewaySettings *settings,
                           char *error, size_t error_size);

bool edge_gateway_order(edge_app *app, const uint8_t platform_id[16],
                        const iot_edge_v1_ModbusGatewayRequest *request,
                        char *error, size_t error_size);
void edge_gateway_describe(const edge_app *app, const edge_platform *platform,
                           const iot_edge_v1_ModbusGatewayRequest *request,
                           iot_edge_v1_ModbusGatewayResult *result);

void edge_gateway_export(const edge_gateway *gateway);
void edge_gateway_sample(void *context, const uint8_t platform[16],
                                const edge_acquisition_sample *sample);
edge_modbus_gateway *edge_gateway_prepare(
    const edge_acquisition_source *sources, size_t count, const edge_gateway_config *settings);
uint8_t edge_gateway_write(void *context,
                              const edge_modbus_gateway_write *write,
                              uint8_t command_id[16], uint64_t deadline_ms);
bool edge_gateway_owns_result(void *context, const uint8_t platform_id[16],
                              const iot_edge_v1_CommandResult *result);
bool edge_gateway_consume_result(edge_app *app, const uint8_t platform_id[16],
                                 const iot_edge_v1_CommandResult *result);
void edge_gateway_commands_stopped(edge_app *app);
void edge_gateway_network_changed(void *context, bool available);
void edge_gateway_migrate(edge_app *app);
