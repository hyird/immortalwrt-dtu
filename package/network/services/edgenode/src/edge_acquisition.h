#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edge.pb.h"
#include "edge_acquisition_model.h"
#include "edge_external_io.h"

typedef struct edge_acquisition edge_acquisition;
/* A NULL sample invalidates this platform cache after a worker exit. */
typedef void (*edge_acquisition_sample_callback)(void *context,
    const uint8_t platform_id[16], const edge_acquisition_sample *sample);
typedef void (*edge_acquisition_dtu_callback)(void *context, const uint8_t platform_id[16],
    const iot_edge_v1_DtuStatus *status);
typedef void (*edge_acquisition_io_callback)(void *context, const edge_external_io_snapshot *snapshot);

typedef bool (*edge_acquisition_telemetry_callback)(
    void *context, const uint8_t platform_id[16],
    const iot_edge_v1_TelemetryRecord *record);
typedef void (*edge_acquisition_debug_callback)(void *context, const uint8_t platform_id[16],
    const iot_edge_v1_RawPacket *packet);

typedef void (*edge_acquisition_serial_callback)(void *context, const uint8_t platform_id[16],
    const iot_edge_v1_SerialDebugEvent *event);

typedef bool (*edge_acquisition_command_callback)(
    void *context, const uint8_t platform_id[16],
    const iot_edge_v1_CommandResult *result);

typedef struct {
    edge_acquisition_telemetry_callback telemetry;
    edge_acquisition_command_callback command;
    edge_acquisition_sample_callback sample;
    edge_acquisition_debug_callback debug;
    edge_acquisition_dtu_callback dtu;
    edge_acquisition_io_callback io;
    edge_acquisition_serial_callback serial;
    /* Local results need no outbox. Their completion may submit the next write. */
    edge_acquisition_command_callback is_local_command;
} edge_acquisition_callbacks;

typedef struct {
    edge_acquisition_callbacks callbacks;
    void *context;
    const char *serial_path;
    bool serial_rs485, external_io_available;
} edge_acquisition_options;

/* Copies options; only the callback context is borrowed. */
edge_acquisition *edge_acquisition_create(const edge_acquisition_options *options);

/*
 * Builds a replacement runtime without opening device connections.
 */
bool edge_acquisition_apply(edge_acquisition *acquisition,
                            const edge_runtime_config *config,
                            uint64_t now_ms, char *error, size_t error_size);

/*
 * Merges platform configs into one worker. Serial channels and TCP Server
 * listeners are opened once and their platform tasks are executed serially.
 */
bool edge_acquisition_apply_multi(edge_acquisition *acquisition,
                                  const edge_acquisition_source *sources,
                                  size_t source_count, uint64_t now_ms,
                                  char *error, size_t error_size);

/* Starts the supervised acquisition worker without blocking the WebSocket loop. */
bool edge_acquisition_start(edge_acquisition *acquisition,
                            char *error, size_t error_size);
/* Reserve the replacement process before committing. It cannot perform I/O
 * until the parent releases it on the fresh IPC socket. */
bool edge_acquisition_stage(edge_acquisition *acquisition, char *error, size_t error_size);
void edge_acquisition_activate(edge_acquisition *acquisition, const edge_acquisition_source *sources);
/* Begin a nonblocking fence. On timeout the old worker resumes; a successful
 * fence is followed by asynchronous shutdown before the replacement starts. */
bool edge_acquisition_begin_swap(edge_acquisition *acquisition, uint64_t now_ms);
bool edge_acquisition_draining(const edge_acquisition *acquisition);
bool edge_acquisition_drained(const edge_acquisition *acquisition);
void edge_acquisition_retire(edge_acquisition *acquisition, uint64_t now_ms);
uint64_t edge_acquisition_deadline(const edge_acquisition *acquisition);
int edge_acquisition_child(const edge_acquisition *acquisition);
int edge_acquisition_event_fd(const edge_acquisition *acquisition);
bool edge_acquisition_set_gateway_enabled(edge_acquisition *acquisition, bool enabled);
const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition);
bool edge_acquisition_serial_request(edge_acquisition *acquisition, const uint8_t platform_id[16],
                                     const iot_edge_v1_SerialDebugRequest *request);
bool edge_acquisition_set_raw_telemetry(edge_acquisition *acquisition,
                                       const uint8_t platform_id[16], bool enabled);
bool edge_acquisition_set_external_io(edge_acquisition *acquisition,
                                      const uint8_t platform_id[16], bool enabled);

/* Heartbeat demand for old services without change notifications. */
void edge_acquisition_refresh_external_io(edge_acquisition *acquisition);

/* Drains worker events and restarts a failed worker; it performs no device I/O. */
void edge_acquisition_tick(edge_acquisition *acquisition, uint64_t now_ms);

void edge_acquisition_status(edge_acquisition *acquisition,
                             iot_edge_v1_DeviceStatusReport *report);
void edge_acquisition_status_for_platform(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    iot_edge_v1_DeviceStatusReport *report);

bool edge_acquisition_command_for_platform_until(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    const iot_edge_v1_CommandRequest *request,
    uint64_t start_before_monotonic_ms, uint64_t mapping_valid_until_monotonic_ms,
    char *error, size_t error_size);
void edge_acquisition_invalidate_command_clock(
    edge_acquisition *acquisition, const uint8_t platform_id[16]);

size_t edge_acquisition_device_count(const edge_acquisition *acquisition);
size_t edge_acquisition_resource_count(const edge_acquisition *acquisition);

void edge_acquisition_destroy(edge_acquisition *acquisition);
