#pragma once

#include "edge_acquisition_device.h"
#include "edge_dtu.h"
#include "edge_config.h"

#include <stdatomic.h>
#include <sys/types.h>

#define EDGE_ACQUISITION_RESTART_MS 5000U
#define EDGE_ACQUISITION_WATCHDOG_MS 120000U
#define EDGE_ACQUISITION_PROGRESS_MS 1000U

typedef struct {
    _Atomic uint32_t command_clock_generations[EDGE_MAX_PLATFORMS];
    _Atomic uint32_t worker_progress_ms;
} edge_acquisition_shared;

typedef struct {
    bool active, manual;
    int fd;
    uint8_t platform_id[16], id[16];
    uint64_t last_request, event_sequence, expires_ms, dropped_bytes;
    iot_edge_v1_SerialSettings settings;
    uint8_t pending[1024];
    size_t pending_size, pending_offset;
    uint64_t pending_request, pending_deadline;
} edge_serial_session;

typedef struct {
    iot_edge_v1_DtuConfig config;
    uint8_t platform_id[16];
    pid_t pid;
    uint64_t retry_at;
} edge_dtu_channel;

typedef enum {
    EDGE_ACQ_RUNNING,
    EDGE_ACQ_DRAINING,
    EDGE_ACQ_QUIESCED,
} edge_acq_swap_state;

struct edge_acquisition {
    edge_acquisition_sample_callback sample_callback;
    bool gateway_enabled;
    edge_acquisition_dtu_callback dtu_callback;
    edge_acquisition_io_callback io_callback;
    edge_external_io_snapshot io_capability;
    bool io_capability_seen;
    uint64_t io_next_read_ms;
    struct {
        bool pending;
        uint64_t retry_ms;
        iot_edge_v1_CommandResult result;
        edge_device_runtime commands;
    } node_io[EDGE_MAX_PLATFORMS];
    bool io_connected;
    bool io_enabled;
    uint64_t io_reconnect_ms;
    edge_acq_swap_state swap_state;
    uint64_t io_quiesce_token;
    edge_dtu_channel dtu[EDGE_DTU_MAX_CHANNELS];
    size_t dtu_count;
    edge_acquisition_serial_callback serial_callback;
    char serial_path[97];
    bool serial_rs485;
    edge_serial_session serial_sessions[EDGE_MAX_PLATFORMS];
    edge_acquisition_debug_callback debug;
    edge_acquisition_telemetry_callback telemetry;
    edge_acquisition_command_callback command;
    void *callback_context;
    edge_acquisition_device *devices;
    size_t device_count;
    edge_acquisition_link *links;
    size_t link_count;
    uint8_t platform_ids[EDGE_MAX_PLATFORMS][16];
    edge_acquisition_shared *shared;
    iot_edge_v1_DeviceStatusReport cached_status[EDGE_MAX_PLATFORMS];
    struct edge_acq_ipc *ipc;
    size_t platform_count;
    pid_t worker_pid;
    int worker_fd;
    uint64_t worker_restart_at_ms;
    uint64_t worker_last_progress_ms;
    uint64_t worker_progress_sent_ms;
    bool worker_required;
    bool worker_child;
};

edge_acquisition_device *edge_acq_find_device(edge_acquisition *acquisition,
                                              const uint8_t platform_id[16],
                                              const uint8_t id[16]);
size_t edge_acq_platform_index(const edge_acquisition *acquisition, const uint8_t platform_id[16]);
uint32_t command_clock_current_generation(const edge_acquisition *acquisition,
                                           const uint8_t platform_id[16]);
void edge_acq_run_scheduler(edge_acquisition *acquisition);
void edge_acq_execute_command(edge_acquisition *acquisition, const edge_acq_command *input);
void edge_acq_supervise_dtu(edge_acquisition *acquisition, uint64_t now);
void edge_acq_release_resources(edge_acquisition *acquisition);

void edge_acq_apply_telemetry_format(edge_acquisition *acquisition,
                                     const uint8_t platform_id[16], bool raw);
void edge_acq_acquisition_status_local(edge_acquisition *acquisition,
                                       const uint8_t platform_id[16],
                                       iot_edge_v1_DeviceStatusReport *report);
bool edge_acq_publish_derived_expiry(edge_acquisition_device *device);
void edge_acq_serial_control(edge_acquisition *acquisition, const uint8_t platform_id[16],
                             const iot_edge_v1_SerialDebugRequest *request);
void edge_acq_serial_tick(edge_acquisition *acquisition, uint64_t now);

bool configure_device_extio(const edge_runtime_config *config, edge_acquisition_device *devices,
                            size_t output, uint64_t now_ms, char *error, size_t error_size);
void edge_acq_extio_destroy(edge_acquisition_extio_state *extio);
bool edge_acq_extio_pending(const edge_acquisition_extio_state *extio);
void edge_acq_extio_commit_record(edge_acquisition_device *device, const uint8_t id[16]);
void edge_acq_extio_commit_command(edge_acquisition *acquisition, const uint8_t platform_id[16],
                                   edge_acquisition_device *device, const uint8_t id[16]);
bool edge_acq_external_io_valid(const edge_acquisition *acquisition, edge_acquisition_device *device,
                                const iot_edge_v1_CommandRequest *request);
bool edge_acq_external_io_command(edge_acquisition *acquisition, edge_acquisition_device *device,
                                  const edge_acq_command *input);
void edge_acq_external_io_tick(edge_acquisition *acquisition, uint64_t now);
