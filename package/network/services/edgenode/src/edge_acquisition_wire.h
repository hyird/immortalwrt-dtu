#pragma once

#include "edge_acquisition.h"
#include "edge_protocol.h"
#include "edge_device_runtime.h"

#include <stddef.h>
#include <string.h>

/* Local SOCK_SEQPACKET ABI. Only the IPC implementation and wire tests use it. */
#define EDGE_ACQUISITION_MAGIC 0x45414351U
typedef struct edge_acquisition_message edge_acquisition_message;

typedef enum {
    EDGE_ACQUISITION_EVENT_SAMPLE = 23,
    EDGE_ACQUISITION_CONTROL_GATEWAY = 24,
    EDGE_ACQUISITION_EVENT_EXTERNAL_IO = 14,
    EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMIT = 15,
    EDGE_ACQUISITION_EVENT_IO_CAPABILITY = 16,
    EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_ENABLE = 17,
    EDGE_ACQUISITION_EVENT_EXTERNAL_IO_COMMAND = 18,
    EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT = 19,
    EDGE_ACQUISITION_CONTROL_IO_QUIESCE = 20,
    EDGE_ACQUISITION_CONTROL_IO_RESUME = 21,
    EDGE_ACQUISITION_EVENT_IO_QUIESCED = 22,
    EDGE_ACQUISITION_CONTROL_RAW_TELEMETRY = 13,
    EDGE_ACQUISITION_EVENT_DTU = 12,
    EDGE_ACQUISITION_CONTROL_SERIAL = 10,
    EDGE_ACQUISITION_EVENT_SERIAL = 11,
    EDGE_ACQUISITION_EVENT_DEBUG = 9,
    EDGE_ACQUISITION_EVENT_TELEMETRY = 1,
    EDGE_ACQUISITION_EVENT_COMMAND_RESULT = 2,
    EDGE_ACQUISITION_EVENT_STATUS = 3,
    EDGE_ACQUISITION_CONTROL_COMMAND = 4,
    EDGE_ACQUISITION_CONTROL_WRITE = 25,
    EDGE_ACQUISITION_EVENT_IO_RESUMED = 26,
    EDGE_ACQUISITION_CONTROL_IO_REFRESH = 27,
    EDGE_ACQUISITION_CONTROL_STOP = 5,
    EDGE_ACQUISITION_EVENT_SL651 = 6,
    EDGE_ACQUISITION_CONTROL_SL651_COMMIT = 7,
    EDGE_ACQUISITION_CONTROL_SL651_COMMAND_COMMIT = 8,
} edge_acquisition_message_type;

struct edge_acquisition_message {
    uint32_t magic;
    uint32_t type;
    uint32_t payload_size;
    uint64_t report_token;
    uint32_t report_part;
    uint64_t command_start_before_monotonic_ms;
    uint64_t mapping_valid_until_monotonic_ms;
    uint32_t command_clock_generation;
    uint8_t device_id[16];
    uint8_t platform_id[16];
    union {
        uint8_t telemetry[EDGENODE_MAX_WS_MESSAGE];
        iot_edge_v1_CommandResult command_result;
        iot_edge_v1_DeviceStatusReport status;
        iot_edge_v1_CommandRequest command_request;
        edge_write_command write;
        iot_edge_v1_SerialDebugRequest serial_request;
        iot_edge_v1_SerialDebugEvent serial_event;
        iot_edge_v1_DtuStatus dtu_status;
        edge_external_io_snapshot io_capability;
        edge_acquisition_sample sample;
    } payload;
};

static inline size_t acquisition_message_size(uint32_t payload_size) {
    return offsetof(edge_acquisition_message, payload) + payload_size;
}

static inline void acquisition_init_message(edge_acquisition_message *message,
                                            uint32_t type,
                                            uint32_t payload_size) {
    memset(message, 0, offsetof(edge_acquisition_message, payload));
    message->magic = EDGE_ACQUISITION_MAGIC;
    message->type = type;
    message->payload_size = payload_size;
}
