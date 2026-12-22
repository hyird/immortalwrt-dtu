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
    _Atomic uint32_t resume_token;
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
    EDGE_ACQ_RESUMING,
    EDGE_ACQ_STOPPING,
} edge_acq_swap_state;

struct edge_acquisition {
    edge_acquisition_callbacks callbacks;
    bool gateway_enabled;
    edge_external_io_snapshot io_capability;
    bool io_capability_seen;
    bool io_refresh, io_legacy;
    struct {
        bool pending;
        uint64_t retry_ms;
        iot_edge_v1_CommandResult result;
        edge_device_runtime commands;
    } node_io[EDGE_MAX_PLATFORMS];
    bool io_connected;
    bool io_enabled;
    bool platform_io[EDGE_MAX_PLATFORMS];
    struct edge_acq_events *events;
    struct edge_acq_local_job *local_job;
    uint64_t io_reconnect_ms;
    edge_acq_swap_state swap_state;
    uint32_t io_quiesce_token;
    uint64_t swap_deadline_ms;
    edge_dtu_channel dtu[EDGE_DTU_MAX_CHANNELS];
    size_t dtu_count;
    char serial_path[97];
    bool serial_rs485;
    edge_serial_session serial_sessions[EDGE_MAX_PLATFORMS];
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
    bool worker_required, external_io_available;
    bool worker_child;
};

edge_acquisition_device *edge_acq_find_device(edge_acquisition *acquisition,
                                              const uint8_t platform_id[16],
                                              const uint8_t id[16]);
size_t edge_acq_platform_index(const edge_acquisition *acquisition, const uint8_t platform_id[16]);
uint32_t command_clock_current_generation(const edge_acquisition *acquisition,
                                           const uint8_t platform_id[16]);
void edge_acq_run_scheduler(edge_acquisition *acquisition);
void edge_acq_check_resume(edge_acquisition *acquisition);
void edge_acq_execute_command(edge_acquisition *acquisition, const edge_acq_command *input);
/* Worker-scoped channels share ownership, not device polling semantics. */
typedef struct {
    void (*tick)(edge_acquisition *acquisition, uint64_t now);
    void (*stop)(edge_acquisition *acquisition);
} edge_channel_ops;

extern const edge_channel_ops edge_dtu_channels;
extern const edge_channel_ops edge_serial_channels;
void edge_acq_release_resources(edge_acquisition *acquisition);

void edge_acq_apply_external_io(edge_acquisition *acquisition, const uint8_t platform_id[16], bool enabled);
void edge_acq_apply_telemetry_format(edge_acquisition *acquisition,
                                     const uint8_t platform_id[16], bool raw);
void edge_acq_acquisition_status_local(edge_acquisition *acquisition,
                                       const uint8_t platform_id[16],
                                       iot_edge_v1_DeviceStatusReport *report);
bool edge_acq_publish_derived_expiry(edge_acquisition_device *device);
void edge_acq_serial_control(edge_acquisition *acquisition, const uint8_t platform_id[16],
                             const iot_edge_v1_SerialDebugRequest *request);

bool configure_device_extio(const edge_runtime_config *config, edge_acquisition_device *devices,
                            size_t output, uint64_t now_ms, char *error, size_t error_size);
