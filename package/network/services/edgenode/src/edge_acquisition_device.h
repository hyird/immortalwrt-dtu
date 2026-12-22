#pragma once

#include "edge_acquisition.h"
#include "edge_derived.h"
#include "edge_device_runtime.h"
#include "edge_modbus.h"

typedef struct edge_acquisition_device edge_acquisition_device;
typedef struct edge_acquisition_link edge_acquisition_link;
typedef struct edge_acquisition_extio_state edge_acquisition_extio_state;
typedef struct edge_acquisition_sl651_state edge_acquisition_sl651_state;

typedef struct edge_acquisition_response {
    size_t references;
    size_t size;
    size_t request_size;
    int64_t observed_at_ms;
    uint8_t packet_id[16];
    uint64_t sequence;
    struct edge_acquisition_response *previous;
    uint8_t bytes[];
} edge_acquisition_response;

typedef struct {
    const iot_edge_v1_ConfigItem *item;
    iot_edge_v1_TelemetryValue value;
    bool valid;
    edge_acquisition_response *response;
} edge_acquisition_point;

struct edge_acquisition_link {
    const iot_edge_v1_EndpointConfig *endpoint;
    uint8_t owner_platform_id[16];
    uint16_t owner_priority;
    bool owner_bootstrap;
    int fd;
    int listen_fd;
    bool fins_ready;
    uint32_t fins_source_node, fins_destination_node;
    uint64_t generation;
};

struct edge_acquisition_device {
    uint8_t acquisition_id[16];
    bool acquisition_active;
    bool raw_telemetry;
    bool external_io_enabled;
    uint8_t configuration_digest[32];
    edge_acquisition_extio_state *extio;
    iot_edge_v1_RawPacket *debug_request;
    uint8_t received_packet_id[16];
    int64_t received_packet_time;
    edge_acquisition *owner;
    const struct edge_driver_ops *driver;
    const struct edge_exchange_ops *exchange;
    edge_acquisition_link *link;
    uint8_t platform_id[16];
    const iot_edge_v1_EndpointConfig *endpoint;
    const iot_edge_v1_DeviceConfig *config;
    edge_derived *derived;
    int64_t derived_deadline;
    iot_edge_v1_TelemetryRecord *derived_pending;
    edge_acquisition_point *points;
    size_t point_count;
    edge_modbus_read_point *modbus_points;
    size_t modbus_point_count;
    edge_modbus_read_group *modbus_groups;
    size_t modbus_group_count;
    edge_acquisition_response *read_response;
    uint64_t response_sequence;
    edge_device_runtime runtime;
    edge_acquisition_sl651_state *sl651;
    bool command_start_check, command_start_expired;
    uint64_t mapping_valid_until_monotonic_ms;
    uint32_t command_clock_generation;
    bool southbound_command_id_valid;
    uint8_t southbound_command_id[16];
    uint64_t command_start_before_monotonic_ms;
    uint64_t write_link_generation;
    uint16_t transaction;
    uint16_t s7_reference;
    uint16_t s7_pdu_length;
    int64_t observed_at_ms;
    int64_t last_activity_at_ms;
    edge_io_result last_io_result;
    int64_t last_io_log_ms;
    int64_t local_io_log_ms[6];
    edge_io_result local_io_result[6];
    bool local_io_seen[6];
    int64_t last_sample_failure_log_ms;
    int64_t last_queue_failure_log_ms;
    int64_t last_report_success_log_ms;
    char last_error[128];
    bool has_last_io_result;
    bool s7_handshake_logged;
    iot_edge_v1_IndustrialConnectionConfig industrial;
    uint64_t industrial_generation;
    bool link_state_known;
    bool link_up;
};

/* Borrowed for a single admission or execution, never enqueued by pointer. */
typedef struct {
    const uint8_t *platform_id;
    /* Active writes cross IPC already encoded; queries and IO carry a request. */
    const iot_edge_v1_CommandRequest *request;
    const edge_write_command *write;
    const uint8_t *device_id;
    uint64_t start_before_monotonic_ms;
    uint64_t mapping_valid_until_monotonic_ms;
    uint32_t command_clock_generation;
} edge_acq_command;
