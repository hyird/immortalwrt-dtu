#pragma once

#include "edge_acquisition_device.h"
#include "edge_protocol_catalog.h"

/* A device has one primary driver and may additionally own local IO points.
 * The latter all share one node snapshot, never a bus transaction per device. */
typedef struct {
    const uint8_t *id;
    uint64_t token;
    uint32_t part;
    bool command;
} edge_driver_receipt;

typedef struct edge_driver_ops {
    bool (*init)(edge_acquisition_device *devices, size_t index, uint64_t now,
                 char *error, size_t capacity);
    void (*destroy)(edge_acquisition_device *device);
    void (*reset)(edge_acquisition_device *device);
    bool (*connected)(const edge_acquisition_device *device);
    bool (*pending)(const edge_acquisition_device *device, bool taking_port);
    edge_io_result (*tick)(edge_acquisition_device *device, uint64_t now);
    void (*tick_shared)(edge_acquisition *acquisition, uint64_t now);
    bool (*prepare)(edge_acquisition *acquisition, edge_acquisition_device *device,
                    const edge_acq_command *input,
                    edge_write_command *write, char *error, size_t capacity);
    bool (*submit)(edge_acquisition *acquisition, edge_acquisition_device *device,
                   const edge_acq_command *input, char *error, size_t capacity);
    void (*commit)(edge_acquisition *acquisition, const uint8_t platform[16],
                   edge_acquisition_device *device, const edge_driver_receipt *receipt);
} edge_driver_ops;

extern const edge_driver_ops edge_local_driver;
extern const edge_driver_ops edge_passive_driver;
bool edge_driver_stream_connected(const edge_acquisition_device *device);
const edge_acq_protocol_descriptor *edge_driver_bind(edge_acquisition_device *device);
