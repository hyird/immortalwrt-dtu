#include "edge_app_services.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_util.h"
#include "log.h"
#include <stdio.h>
#include <string.h>

static edge_task_state command_task_state(iot_edge_v1_CommandState state) {
    switch (state) {
    case iot_edge_v1_CommandState_COMMAND_STATE_ACCEPTED:
        return EDGE_TASK_ACCEPTED;
    case iot_edge_v1_CommandState_COMMAND_STATE_RUNNING:
        return EDGE_TASK_RUNNING;
    case iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED:
        return EDGE_TASK_SUCCEEDED;
    case iot_edge_v1_CommandState_COMMAND_STATE_READBACK_MISMATCH:
        return EDGE_TASK_READBACK_MISMATCH;
    case iot_edge_v1_CommandState_COMMAND_STATE_DEVICE_OFFLINE:
        return EDGE_TASK_DEVICE_OFFLINE;
    case iot_edge_v1_CommandState_COMMAND_STATE_TIMED_OUT:
        return EDGE_TASK_TIMED_OUT;
    case iot_edge_v1_CommandState_COMMAND_STATE_REJECTED:
        return EDGE_TASK_REJECTED;
    case iot_edge_v1_CommandState_COMMAND_STATE_FAILED:
        return EDGE_TASK_FAILED;
    default:
        return EDGE_TASK_UNKNOWN;
    }
}

static void edge_ws_acquisition_serial(void *context, const uint8_t platform_id[16],
                                const iot_edge_v1_SerialDebugEvent *event) {
    edge_app *app = context;
    edge_session *session = edge_app_session(app, platform_id);
    if (!session || !session->websocket_open || !session->identity.enrolled ||
        !session->serial_debug.active || !edge_protocol_same_id(&event->session_id, session->serial_debug.id)) return;
    session->serial_debug.sequence = event->sequence;
    if (!strcmp(event->kind, "closed")) session->serial_debug.active = false;
    // Sequence gaps identify discarded monitoring samples without blocking acquisition.
    if (edge_ws_transport_queued_bytes(&session->transport) >= EDGE_WS_SEND_HIGH_WATER) return;
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_serial_debug_event_tag);
    if (!envelope) return;
    envelope->payload.serial_debug_event = *event;
    (void)edge_ws_send_envelope(session, envelope);
}

void edge_ws_close_serial_debug(edge_session *session, const char *reason) {
    if (!session->serial_debug.active) return;
    iot_edge_v1_SerialDebugRequest request = iot_edge_v1_SerialDebugRequest_init_zero;
    edge_protocol_set_id(&request.session_id, session->serial_debug.id);
    request.request_sequence = UINT64_MAX;
    edge_copy_text(request.action, sizeof(request.action), "close");
    (void)edge_acquisition_serial_request(edge_app_acquisition(session->app), session->platform.config->id, &request);
    iot_edge_v1_SerialDebugEvent event = iot_edge_v1_SerialDebugEvent_init_zero;
    edge_protocol_set_id(&event.session_id, session->serial_debug.id);
    event.sequence = ++session->serial_debug.sequence;
    event.occurred_at_ms = edge_realtime_ms();
    edge_copy_text(event.kind, sizeof(event.kind), "closed");
    edge_copy_text(event.message, sizeof(event.message), reason);
    edge_ws_acquisition_serial(session->app, session->platform.config->id, &event);
    session->serial_debug.active = false;
}

static void edge_ws_acquisition_debug(void *context, const uint8_t platform_id[16], const iot_edge_v1_RawPacket *packet) {
    edge_app *app = context;
    edge_session *session = edge_app_session(app, platform_id);
    if (!session || !session->websocket_open || !session->identity.enrolled) return;
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_raw_packet_tag);
    if (!envelope) return;
    envelope->payload.raw_packet = *packet;
    (void)edge_ws_send_envelope(session, envelope);
}

static bool edge_ws_acquisition_telemetry(void *context,
                                   const uint8_t platform_id[16],
                                   const iot_edge_v1_TelemetryRecord *record) {
    edge_app *app = context;
    edge_session *session = edge_app_session(app, platform_id);
    const uint8_t *device_id = record != NULL && record->device_id.size == 16U
        ? record->device_id.bytes : NULL;
    const unsigned protocol = record != NULL ? (unsigned)record->protocol : 0U;
    if (session == NULL || record == NULL || record->record_id.size != 16U) {
        edge_log_local_fault(platform_id, device_id, protocol,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 1U);
        return false;
    }
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_telemetry_batch_tag);
    if (!envelope) {
        edge_log_local_fault(platform_id, device_id, protocol,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 2U);
        return false;
    }
    envelope->payload.telemetry_batch.records_count = 1U;
    envelope->payload.telemetry_batch.records[0] = *record;
    const bool queued = edge_ws_enqueue(session, record->record_id.bytes, envelope);
    /* Do not release the borrowed arrays owned by the acquisition IPC decoder. */
    envelope->payload.telemetry_batch.records_count = 0U;
    edge_log_local_fault(platform_id, device_id, protocol,
                         EDGE_LOCAL_FAULT_PARENT_OUTBOX, queued ? 0U : 3U);
    return queued;
}

static bool edge_ws_acquisition_command_result(void *context,
                                        const uint8_t platform_id[16],
                                        const iot_edge_v1_CommandResult *result) {
    edge_app *app = context;
    edge_session *session = edge_app_session(app, platform_id);
    const uint8_t *device_id = result != NULL && result->device_id.size == 16U
        ? result->device_id.bytes : NULL;
    if (session == NULL || result == NULL || result->command_id.size != 16U) {
        edge_log_local_fault(platform_id, device_id, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 4U);
        return false;
    }
    const uint8_t *command_id = result->command_id.bytes;
    char summary[160];
    snprintf(summary, sizeof(summary), "actualValues=%u message=%.120s",
             (unsigned)result->actual_values_count, result->message);
    edge_ws_log_uuid_task(session, "device-command", command_id,
                          command_task_state(result->state), summary);
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_command_result_tag);
    if (!envelope) {
        edge_log_local_fault(platform_id, device_id, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 5U);
        return false;
    }
    envelope->payload.command_result = *result;
    const bool queued = edge_ws_enqueue(session, command_id, envelope);
    if (!queued)
        edge_log_local_fault(platform_id, device_id, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 6U);
    return queued;
}

void edge_ws_handle_serial_debug(edge_session *session,
                                 const iot_edge_v1_SerialDebugRequest *request) {
    if (request->session_id.size != 16U) return;
    if (!strcmp(request->action, "open") && !session->serial_debug.active) {
        memcpy(session->serial_debug.id, request->session_id.bytes, 16);
        session->serial_debug.active = true;
        session->serial_debug.sequence = 0;
    }
    if (!session->serial_debug.active || memcmp(session->serial_debug.id, request->session_id.bytes, 16)) {
        iot_edge_v1_SerialDebugEvent rejected = iot_edge_v1_SerialDebugEvent_init_zero;
        edge_protocol_set_id(&rejected.session_id, request->session_id.bytes);
        rejected.sequence = 1;
        rejected.request_sequence = request->request_sequence;
        edge_copy_text(rejected.kind, sizeof(rejected.kind), "closed");
        edge_copy_text(rejected.message, sizeof(rejected.message), "another serial session is active or this session expired");
        iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
            iot_edge_v1_Envelope_serial_debug_event_tag);
        if (output) {
            output->payload.serial_debug_event = rejected;
            (void)edge_ws_send_envelope(session, output);
        }
        return;
    }
    if (!edge_acquisition_serial_request(edge_app_acquisition(session->app), session->platform.config->id, request))
        edge_ws_close_serial_debug(session, "acquisition worker unavailable");
}

void edge_ws_handle_device_command(edge_session *session,
                                  const iot_edge_v1_CommandRequest *request) {
    uint8_t command_id[16] = {0};
    uint8_t device_id[16] = {0};
    if (request->command_id.size == 16U)
        memcpy(command_id, request->command_id.bytes, sizeof(command_id));
    if (request->device_id.size == 16U)
        memcpy(device_id, request->device_id.bytes, sizeof(device_id));
    char error[257] = {0};
    uint64_t start_before_monotonic_ms = 0U;
    uint64_t mapping_valid_until_monotonic_ms = 0U;
    if (request->node_io_channel[0] && !session->identity.node_io)
        edge_copy_text(error,sizeof(error),"node IO control was not negotiated");
    if (!request->has_start_before_ms ||
        !edge_command_clock_deadline(&session->heartbeat.clock,
                                     request->start_before_ms, edge_monotonic_ms(),
                                     &start_before_monotonic_ms,
                                     &mapping_valid_until_monotonic_ms)) {
        edge_copy_text(error, sizeof(error),
                  "trusted database-time mapping is missing, stale, or deadline expired");
    }
    if (error[0] == '\0' &&
        edge_acquisition_command_for_platform_until(
            edge_app_acquisition(session->app), session->platform.config->id, request,
            start_before_monotonic_ms, mapping_valid_until_monotonic_ms,
            error, sizeof(error))) {
        char device_uuid[37];
        edge_format_uuid_bytes(device_id, device_uuid);
        char summary[160];
        snprintf(summary, sizeof(summary),
                 "device=%s values=%u timeoutMs=%u readback=%u fastRead=%u/%u",
                 device_uuid, (unsigned)request->values_count,
                 request->timeout_ms, request->readback_count,
                 request->fast_read_duration_sec,
                 request->fast_read_interval_sec);
        edge_ws_log_uuid_task(session, "device-command", command_id, EDGE_TASK_ACCEPTED, summary);
        return;
    }
    iot_edge_v1_CommandResult result = iot_edge_v1_CommandResult_init_zero;
    edge_protocol_set_id(&result.command_id, command_id);
    if (request->node_io_channel[0])
        edge_copy_text(result.node_io_channel, sizeof(result.node_io_channel), request->node_io_channel);
    else
        edge_protocol_set_id(&result.device_id, device_id);
    result.state = iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    result.completed_at_ms = edge_realtime_ms();
    edge_copy_text(result.message, sizeof(result.message),
              error[0] != '\0' ? error : "edge command rejected");
    (void)edge_ws_acquisition_command_result(session->app, session->platform.config->id, &result);
}

const edge_acquisition_callbacks edge_ws_acquisition_callbacks = {
    .telemetry = edge_ws_acquisition_telemetry,
    .command = edge_ws_acquisition_command_result,
    .debug = edge_ws_acquisition_debug,
    .dtu = edge_ws_acquisition_dtu,
    .io = edge_ws_acquisition_io_capability,
    .serial = edge_ws_acquisition_serial,
};
