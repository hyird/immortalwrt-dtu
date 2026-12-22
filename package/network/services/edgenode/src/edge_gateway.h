#pragma once

#include "edge_app.h"
#include "edge_modbus_gateway.h"
#include "edge_network.h"
#include "edge_platform.h"
#include "edge_task.h"

struct edge_session;
typedef void (*edge_gateway_complete)(struct edge_session *session, const char *error);

typedef struct {
    bool active;
    bool external_io;
    uint8_t command_id[16], platform_id[16], device_id[16];
} edge_gateway_command;

/* Do not retain a decoded request (its optional order alone is 13 KiB). */
typedef struct {
    struct edge_session *session;
    edge_gateway_complete complete;
    bool stale, include_points, order, sampling_changed;
    uint64_t epoch, connection_generation;
    iot_edge_v1_ModbusGatewayRequest_request_id_t id;
    edge_gateway_config settings;
    uint32_t offset, limit;
    edge_network_binding binding;
    char device[33];
    edge_modbus_gateway *map;
    edge_modbus_gateway_server *server; /* Only a newly reserved listener, never the live one. */
} edge_gateway_change;

typedef struct edge_gateway {
    edge_modbus_gateway *map;
    edge_modbus_gateway_server *server;
    bool network_available, migrating, refreshing, refresh_again, stop_sampling_pending;
    unsigned ifindex;
    edge_task resolution, persistence, csv, page;
    edge_network_binding binding;
    uint64_t page_epoch, page_generation;
    iot_edge_v1_ModbusGatewayRequest_request_id_t page_id;
    uint32_t page_offset, page_limit;
    bool page_settings;
    edge_gateway_change change;
    char device[33], error[257];
    edge_gateway_command pending;
} edge_gateway;

typedef enum {
    EDGE_MAP_UNCHANGED,
    EDGE_MAP_CREATED,
    EDGE_MAP_REPLACED,
} edge_map_change;

bool edge_gateway_publish(edge_modbus_gateway *map, edge_map_change *change, const edge_spool *owner);
void edge_gateway_finish(edge_map_change change, bool committed);
/* Worker-only recovery for an interrupted dirty-map publication. */
bool edge_gateway_recover(void);
/* A matching staging owner always rolls back. Set rollback_active only
 * when startup has decided to reject the promoted snapshot as well. */
bool edge_gateway_resolve_checkpoint(const char *directory, bool rollback_active);
/* At startup discard unclaimed backups only after resolving every platform. */
void edge_gateway_discard_backup(void);
void edge_gateway_activate(edge_gateway *gateway, edge_modbus_gateway *map);
void edge_gateway_close(edge_gateway *gateway);
bool edge_gateway_busy(const edge_app *app);
bool edge_gateway_begin_change(struct edge_session *session,
                               const iot_edge_v1_ModbusGatewayRequest *request,
                               edge_gateway_complete complete, char *error, size_t error_size);
void edge_gateway_describe(const edge_app *app, const edge_platform *platform,
                           const iot_edge_v1_ModbusGatewayRequest *request,
                           iot_edge_v1_ModbusGatewayResult *result);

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
