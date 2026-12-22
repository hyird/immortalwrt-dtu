#pragma once

#include "edge_app.h"
#include "edge_modbus_gateway.h"
#include "edge_network.h"
#include "edge_platform.h"

typedef struct {
    bool active;
    bool external_io;
    uint8_t command_id[16], platform_id[16], device_id[16];
} edge_gateway_command;

/* Do not retain a decoded request (its optional order alone is 13 KiB). */
typedef struct {
    bool pending, stale, include_points;
    uint64_t epoch;
    iot_edge_v1_ModbusGatewayRequest_request_id_t id;
    iot_edge_v1_ModbusGatewaySettings settings;
    uint32_t offset, limit;
} edge_gateway_change;

typedef struct {
    edge_modbus_gateway *map;
    edge_modbus_gateway_server *server;
    bool network_available, refreshing, refresh_again;
    unsigned ifindex;
    edge_gateway_change change;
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
bool edge_gateway_busy(const edge_app *app);
bool edge_gateway_begin_change(edge_app *app, const iot_edge_v1_ModbusGatewayRequest *request,
                               uint64_t epoch, edge_network_resolved callback, void *context,
                               char *error, size_t error_size);
const edge_gateway_change *edge_gateway_end_change(edge_app *app);
bool edge_gateway_settings(edge_app *app, const iot_edge_v1_ModbusGatewaySettings *settings,
                           const edge_network_binding *binding, char *error, size_t error_size);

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
