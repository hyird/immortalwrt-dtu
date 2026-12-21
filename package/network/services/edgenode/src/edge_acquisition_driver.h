#pragma once

#include "edge_acquisition_device.h"
#include "log.h"

#include <unistd.h>

#define EDGE_IO_TIMEOUT_MS 800
#define EDGE_IO_LOG_REPEAT_MS 60000
#define EDGE_TCP_HEARTBEAT_DRAIN_FRAMES 32U

static inline void close_fd(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static inline bool automatic_debug_enabled(const edge_acquisition_device *device) {
    return !device->runtime.silent_background_read;
}

static inline const char *io_result_name(edge_io_result result) {
    switch (result) {
    case EDGE_IO_OK:
        return "ok";
    case EDGE_IO_NO_RESPONSE:
        return "no-response";
    case EDGE_IO_OFFLINE:
        return "offline";
    case EDGE_IO_PROTOCOL_ERROR:
        return "protocol-error";
    default:
        return "failed";
    }
}

static inline void scalar_double(iot_edge_v1_ScalarValue *value, double input) {
    value->kind = iot_edge_v1_ValueKind_VALUE_DOUBLE;
    value->which_value = iot_edge_v1_ScalarValue_double_value_tag;
    value->value.double_value = input;
}

/* Called only by the main worker at scheduler/protocol-exchange boundaries. */
void edge_acq_worker_progress(edge_acquisition *acquisition);
bool command_clock_generation_is_current(const edge_acquisition *acquisition,
                                         const uint8_t platform_id[16], uint32_t generation);
bool command_first_write_is_valid(edge_acquisition_device *device);

/* Reporting and device runtime callbacks (edge_acquisition_report.c) */
extern const edge_device_driver edge_acq_driver;
/* Shared across acquisition translation units; IDs are not cryptographic keys. */
void record_id(uint64_t now_ms, uint8_t output[16]);
void edge_acq_clear_derived_pending(edge_acquisition_device *device);
void edge_acq_publish_gateway_value(edge_acquisition_device *device,
                                    const iot_edge_v1_TelemetryValue *value,
                                    int64_t observed_at_ms);
bool edge_acq_update_derived(edge_acquisition_device *device,
                             const iot_edge_v1_TelemetryValue *values,
                             size_t count, int64_t now);
void edge_acq_log_report_result(edge_acquisition_device *device,
                                edge_local_report_result result, size_t frames);
bool edge_acq_gateway_enabled(const edge_acquisition *acquisition);
void edge_acq_report_command(edge_acquisition_device *device,
                             const iot_edge_v1_CommandResult *result);
edge_acquisition_device *edge_acq_devices(edge_acquisition *acquisition, size_t *count);

/* Transport & Netlink functions (edge_acquisition_transport.c) */
void edge_acq_log_io_result(edge_acquisition_device *device, edge_io_result result,
                            const char *operation);
void edge_acq_log_incomplete_sample(edge_acquisition_device *device);
int edge_acq_open_serial(const iot_edge_v1_SerialSettings *settings);
bool edge_acq_prepare_serial_task(edge_acquisition_device *device);
edge_io_result edge_acq_device_connect(void *context);
void edge_acq_device_disconnect(void *context);
edge_io_result edge_acq_exchange(edge_acquisition_device *device,
                                 const uint8_t *request, size_t request_size,
                                 uint8_t *response, size_t capacity,
                                 size_t *response_size);
edge_io_result edge_acq_write_command_exchange(edge_acquisition_device *device,
                                               const uint8_t *request, size_t request_size,
                                               uint8_t *response, size_t capacity,
                                               size_t *response_size);
edge_io_result edge_acq_device_handshake(void *context);

/* Packet debugging (edge_acquisition_debug.c) */
void edge_acq_debug_acquisition_state(edge_acquisition_device *device, const char *state);
void edge_acq_finish_debug_acquisition(edge_acquisition_device *device, edge_io_result result);
/* A NULL id generates one identity shared by all fragments. */
void edge_acq_debug_packet(edge_acquisition_device *device, const uint8_t id[16],
                           const char *direction, const uint8_t *data,
                           size_t size, bool identified, bool device_only);
void edge_acq_debug_request_status(edge_acquisition_device *device, const char *status,
                                   const char *reason, bool finished);
void edge_acq_debug_request_begin(edge_acquisition_device *device,
                                  const uint8_t *request, size_t size);
void edge_acq_publish_debug_value(edge_acquisition_device *device,
                                  const uint8_t packet_id[16],
                                  const iot_edge_v1_TelemetryValue *value);

/* Codec & Protocol Read/Write functions (edge_acquisition_codec.c) */
uint8_t edge_acq_modbus_function(const char *type);
void edge_acq_release_response(edge_acquisition_response *response);
void edge_acq_fill_point_value(edge_acquisition_device *device,
                               edge_acquisition_point *point,
                               const uint8_t *raw, size_t size,
                               edge_acquisition_response *response);
edge_acquisition_point *edge_acq_find_point(edge_acquisition_device *device,
                                            const char *element_id);
edge_io_result edge_acq_device_read(void *context, edge_device_sample *sample);
edge_io_result edge_acq_device_write_readback(void *context,
                                              const edge_write_command *command,
                                              edge_device_sample *actual);
bool edge_acq_build_write_command(edge_acquisition_device *device,
                                  const edge_acq_command *input,
                                  edge_write_command *output_command,
                                  char *error, size_t error_size);

bool edge_acq_serial_paused(const edge_acquisition_device *device);
void edge_acq_serial_observe(edge_acquisition *acquisition, const char *path,
                             const iot_edge_v1_SerialSettings *settings,
                             const char *direction, const uint8_t *bytes, size_t size);

int edge_acq_open_link_monitor(void);
void edge_acq_drain_link_events(edge_acquisition_device *devices, size_t count, int link_fd);

bool configure_sl651_device(edge_acquisition_device *devices, size_t output,
                            char *error, size_t error_size);
void edge_acq_sl651_destroy(edge_acquisition_sl651_state *sl);
bool edge_acq_sl651_pending(const edge_acquisition_sl651_state *sl);
bool edge_acq_sl651_busy(const edge_acquisition_sl651_state *sl);
void edge_acq_sl651_reset(edge_acquisition_sl651_state *sl);
void edge_acq_sl651_commit_report(edge_acquisition_device *device, uint64_t token, uint32_t part);
void edge_acq_sl651_commit_command(edge_acquisition_device *device, const uint8_t id[16]);
void edge_acq_sl651_poll(edge_acquisition_device *device, uint64_t now);
bool edge_acq_sl651_query_request(edge_acquisition_device *device,
                                  const iot_edge_v1_CommandRequest *request,
                                  uint64_t start_before_monotonic_ms,
                                  uint64_t mapping_valid_until_monotonic_ms,
                                  uint32_t command_clock_generation,
                                  char *error, size_t error_size);
