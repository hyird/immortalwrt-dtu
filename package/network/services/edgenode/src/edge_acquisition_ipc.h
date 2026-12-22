#pragma once

#include "edge_acquisition_device.h"
#include "log.h"

#define EDGE_ACQUISITION_DRAIN_EVENTS 64U

struct edge_acq_ipc *edge_acq_ipc_create(void);
void edge_acq_ipc_bind_worker(edge_acquisition *acquisition);
/* Invalid controls end the worker; invalid events consume a drain slot only. */
bool edge_acq_ipc_control(edge_acquisition *acquisition, bool *stop);
bool edge_acq_ipc_controls(edge_acquisition *acquisition, bool *stop, unsigned limit);
bool edge_acq_ipc_pending(edge_acquisition *acquisition);
bool edge_acq_ipc_flush(edge_acquisition *acquisition);
bool edge_acq_ipc_drain_events(edge_acquisition *acquisition);
void edge_acq_ipc_stop(edge_acquisition *acquisition);
bool edge_acq_ipc_quiesce(edge_acquisition *acquisition, bool quiesce);
bool edge_acq_ipc_quiesced(edge_acquisition *acquisition);
bool edge_acq_ipc_command(edge_acquisition *acquisition, const edge_acq_command *input,
                          char *error, size_t error_size);

/* Fill large fixed payloads in place, before any other send on this endpoint. */
iot_edge_v1_DeviceStatusReport *edge_acq_ipc_status_buffer(edge_acquisition *acquisition);
bool edge_acq_ipc_send_status(edge_acquisition *acquisition, const uint8_t platform_id[16]);
iot_edge_v1_SerialDebugEvent *edge_acq_ipc_serial_buffer(edge_acquisition *acquisition);
bool edge_acq_ipc_send_serial(edge_acquisition *acquisition, const uint8_t platform_id[16]);
bool edge_acq_ipc_dtu(edge_acquisition *acquisition, const uint8_t platform_id[16],
                      const iot_edge_v1_DtuStatus *status);
edge_local_report_result edge_acq_ipc_sl651(edge_acquisition_device *device,
                        const iot_edge_v1_TelemetryRecord *record, uint64_t token, uint32_t part);
void edge_acq_ipc_capability(edge_acquisition *acquisition, const edge_external_io_snapshot *snapshot);
void edge_acq_ipc_io_result(edge_acquisition *acquisition, const uint8_t platform_id[16],
                            const iot_edge_v1_CommandResult *result);
void edge_acq_ipc_io_record(edge_acquisition *acquisition, const uint8_t platform_id[16],
                            const uint8_t *bytes, size_t size);
bool edge_acq_ipc_encode_io(const iot_edge_v1_TelemetryRecord *record,
                            uint8_t **bytes, size_t *size);
