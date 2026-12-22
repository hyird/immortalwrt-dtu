#pragma once

#include "edge_acquisition_device.h"

struct edge_acq_stream;

/* The registry binds one immutable table per request/response device. Scan
 * may batch points, but command verification always reads just one point. */
typedef struct edge_exchange_ops {
    edge_io_result (*scan)(edge_acquisition_device *device);
    edge_io_result (*read)(edge_acquisition_device *device, const iot_edge_v1_ConfigItem *item,
                           edge_device_sample *sample);
    edge_io_result (*write)(edge_acquisition_device *device, const iot_edge_v1_ConfigItem *item,
                            const edge_write_command *command);
    edge_io_result (*receive)(struct edge_acq_stream *stream, uint8_t *frame,
                              size_t capacity, size_t *size);
    edge_io_result (*handshake)(edge_acquisition_device *device);
    void (*reset)(edge_acquisition_device *device);
    void (*redact)(iot_edge_v1_Protocol protocol, uint8_t *frame, size_t size);
    bool log_handshake_stages;
    bool close_on_write_failure;
    bool reset_serial_on_timeout;
} edge_exchange_ops;

extern const edge_exchange_ops edge_exchange_modbus;
extern const edge_exchange_ops edge_exchange_s7;
extern const edge_exchange_ops edge_exchange_mc;
extern const edge_exchange_ops edge_exchange_fins;
extern const edge_exchange_ops edge_exchange_dlt645;
