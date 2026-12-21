#include "edge_ws_internal.h"

static const char *command_state_name(iot_edge_v1_CommandState state) {
    switch (state) {
    case iot_edge_v1_CommandState_COMMAND_STATE_ACCEPTED:
        return "accepted";
    case iot_edge_v1_CommandState_COMMAND_STATE_RUNNING:
        return "running";
    case iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED:
        return "succeeded";
    case iot_edge_v1_CommandState_COMMAND_STATE_READBACK_MISMATCH:
        return "readback-mismatch";
    case iot_edge_v1_CommandState_COMMAND_STATE_DEVICE_OFFLINE:
        return "device-offline";
    case iot_edge_v1_CommandState_COMMAND_STATE_TIMED_OUT:
        return "timed-out";
    case iot_edge_v1_CommandState_COMMAND_STATE_REJECTED:
        return "rejected";
    case iot_edge_v1_CommandState_COMMAND_STATE_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

void edge_ws_sync_acquisition_io(edge_ws_app *app) {
    const int fd = edge_acquisition_event_fd(app->acquisition);
    if (ev_is_active(&app->acquisition_io) && app->acquisition_io.fd == fd)
        return;
    ev_io_stop(app->loop, &app->acquisition_io);
    if (fd >= 0) {
        ev_io_set(&app->acquisition_io, fd, EV_READ);
        ev_io_start(app->loop, &app->acquisition_io);
    }
}

void edge_ws_send_outbox_window(edge_ws_session *session) {
    if (!session->enrolled || !session->websocket_open)
        return;
    while (session->spool.outbox.in_flight < EDGE_OUTBOX_WINDOW) {
        /* Do not start ACK deadlines for an unbounded local socket backlog. */
        if (edge_ws_transport_queued_bytes(&session->transport) >= 65536) return;
        const edge_memory_message *message =
            edge_spool_outbox_next(&session->spool, edge_monotonic_ms());
        if (message == NULL)
            return;
        uint8_t message_id[16];
        memcpy(message_id, message->message_id, sizeof(message_id));
        iot_edge_v1_Envelope *envelope = &session->app->outbox_envelope;
        const char *error = NULL;
        if (!edge_protocol_decode(message->payload, message->payload_size, envelope,
                                  &error)) {
            syslog(LOG_ERR, "cannot decode tmpfs outbox envelope: %s",
                   error != NULL ? error : "unknown error");
            edge_log_local_fault(session->config->id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_OUTBOX_CORRUPT, 1U);
            (void)edge_spool_outbox_ack(&session->spool, message_id);
            continue;
        }
        edge_protocol_set_bytes(&envelope->node_id, sizeof(envelope->node_id.bytes),
                                session->node_id, sizeof(session->node_id));
        envelope->session_epoch = session->session_epoch;
        envelope->sequence = ++session->sequence;
        const iot_edge_v1_TelemetryRecord *record =
            envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag &&
            envelope->payload.telemetry_batch.records_count != 0U
                ? &envelope->payload.telemetry_batch.records[0] : NULL;
        const uint8_t *device_id = record != NULL && record->device_id.size == 16U
            ? record->device_id.bytes : NULL;
        const unsigned protocol = record != NULL ? (unsigned)record->protocol : 0U;
        const bool sent = edge_ws_send_envelope(session, envelope);
        if (!sent)
            edge_log_local_fault(session->config->id, device_id, protocol,
                                 EDGE_LOCAL_FAULT_OUTBOX_SEND, 1U);
        edge_protocol_release(envelope);
        if (!sent) {
            (void)edge_spool_outbox_retry(&session->spool, message_id);
            return;
        }
    }
}

static void edge_ws_acquisition_serial(void *context, const uint8_t platform_id[16],
                                const iot_edge_v1_SerialDebugEvent *event) {
    edge_ws_app *app = context;
    edge_ws_session *session = edge_ws_session_for_platform(app, platform_id);
    if (!session || !session->websocket_open || !session->enrolled ||
        !session->serial_debug.active || !edge_protocol_same_id(&event->session_id, session->serial_debug.id)) return;
    session->serial_debug.sequence = event->sequence;
    if (!strcmp(event->kind, "closed")) session->serial_debug.active = false;
    // Sequence gaps identify discarded monitoring samples without blocking acquisition.
    if (edge_ws_transport_queued_bytes(&session->transport) >= 65536) return;
    iot_edge_v1_Envelope *envelope = &app->envelope;
    if (!edge_ws_init_envelope(session, envelope)) return;
    envelope->which_payload = iot_edge_v1_Envelope_serial_debug_event_tag;
    envelope->payload.serial_debug_event = *event;
    (void)edge_ws_send_envelope(session, envelope);
}

void edge_ws_close_serial_debug(edge_ws_session *session, const char *reason) {
    if (!session->serial_debug.active) return;
    iot_edge_v1_SerialDebugRequest request = iot_edge_v1_SerialDebugRequest_init_zero;
    edge_protocol_set_bytes(&request.session_id, 16, session->serial_debug.id, 16);
    request.request_sequence = UINT64_MAX;
    edge_copy_text(request.action, sizeof(request.action), "close");
    (void)edge_acquisition_serial_request(session->app->acquisition, session->config->id, &request);
    iot_edge_v1_SerialDebugEvent event = iot_edge_v1_SerialDebugEvent_init_zero;
    edge_protocol_set_bytes(&event.session_id, 16, session->serial_debug.id, 16);
    event.sequence = ++session->serial_debug.sequence;
    event.occurred_at_ms = edge_realtime_ms();
    edge_copy_text(event.kind, sizeof(event.kind), "closed");
    edge_copy_text(event.message, sizeof(event.message), reason);
    edge_ws_acquisition_serial(session->app, session->config->id, &event);
    session->serial_debug.active = false;
}

static void edge_ws_acquisition_debug(void *context, const uint8_t platform_id[16], const iot_edge_v1_RawPacket *packet) {
    edge_ws_app *app = context;
    edge_ws_session *session = edge_ws_session_for_platform(app, platform_id);
    if (!session || !session->websocket_open || !session->enrolled) return;
    iot_edge_v1_Envelope *envelope = &app->envelope;
    if (!edge_ws_init_envelope(session, envelope)) return;
    envelope->which_payload = iot_edge_v1_Envelope_raw_packet_tag;
    envelope->payload.raw_packet = *packet;
    (void)edge_ws_send_envelope(session, envelope);
}

static bool enqueue_for_session(edge_ws_session *session, const uint8_t ack_id[16],
                                const iot_edge_v1_Envelope *envelope) {
    if (!edge_protocol_same_id(&envelope->platform_id, session->config->id))
        return false;
    edge_ws_app *app = session->app;
    size_t size = 0U;
    const char *error = NULL;
    const bool encoded = edge_protocol_encode(envelope, app->wire, sizeof(app->wire), &size, &error);
    if (!encoded || !edge_spool_outbox_put_priority(&session->spool, ack_id, app->wire, size,
                                                    edge_protocol_outbox_priority(envelope))) {
        syslog(LOG_ERR, "cannot queue nanopb message for origin platform %s: %s",
               session->config->name, error != NULL ? error : "tmpfs spool rejected");
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, encoded ? 7U : 8U);
        return false;
    }
    edge_ws_send_outbox_window(session);
    return true;
}

static bool edge_ws_acquisition_telemetry(void *context,
                                   const uint8_t platform_id[16],
                                   const iot_edge_v1_TelemetryRecord *record) {
    edge_ws_app *app = context;
    edge_ws_session *session = edge_ws_session_for_platform(app, platform_id);
    const uint8_t *device_id = record != NULL && record->device_id.size == 16U
        ? record->device_id.bytes : NULL;
    const unsigned protocol = record != NULL ? (unsigned)record->protocol : 0U;
    if (session == NULL || record == NULL || record->record_id.size != 16U) {
        edge_log_local_fault(platform_id, device_id, protocol,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 1U);
        return false;
    }
    iot_edge_v1_Envelope *envelope = &session->app->envelope;
    if (!edge_ws_init_envelope(session, envelope)) {
        edge_log_local_fault(platform_id, device_id, protocol,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 2U);
        return false;
    }
    envelope->which_payload = iot_edge_v1_Envelope_telemetry_batch_tag;
    envelope->payload.telemetry_batch.records_count = 1U;
    envelope->payload.telemetry_batch.records[0] = *record;
    const bool queued = enqueue_for_session(session, record->record_id.bytes, envelope);
    /* Do not release the borrowed arrays owned by the acquisition IPC decoder. */
    envelope->payload.telemetry_batch.records_count = 0U;
    edge_log_local_fault(platform_id, device_id, protocol,
                         EDGE_LOCAL_FAULT_PARENT_OUTBOX, queued ? 0U : 3U);
    return queued;
}

static bool edge_ws_acquisition_command_result(void *context,
                                        const uint8_t platform_id[16],
                                        const iot_edge_v1_CommandResult *result) {
    edge_ws_app *app = context;
    if (edge_ws_consume_gateway_result(app, platform_id, result))
        return true;
    edge_ws_session *session = edge_ws_session_for_platform(app, platform_id);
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
                          command_state_name(result->state), summary);
    iot_edge_v1_Envelope *envelope = &session->app->envelope;
    if (!edge_ws_init_envelope(session, envelope)) {
        edge_log_local_fault(platform_id, device_id, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 5U);
        return false;
    }
    envelope->which_payload = iot_edge_v1_Envelope_command_result_tag;
    envelope->payload.command_result = *result;
    const bool queued = enqueue_for_session(session, command_id, envelope);
    if (!queued)
        edge_log_local_fault(platform_id, device_id, 0U,
                             EDGE_LOCAL_FAULT_PARENT_OUTBOX, 6U);
    return queued;
}

void edge_ws_handle_serial_debug(edge_ws_session *session,
                                 const iot_edge_v1_SerialDebugRequest *request) {
    if (request->session_id.size != 16U) return;
    if (!strcmp(request->action, "open") && !session->serial_debug.active) {
        memcpy(session->serial_debug.id, request->session_id.bytes, 16);
        session->serial_debug.active = true;
        session->serial_debug.sequence = 0;
    }
    if (!session->serial_debug.active || memcmp(session->serial_debug.id, request->session_id.bytes, 16)) {
        iot_edge_v1_SerialDebugEvent rejected = iot_edge_v1_SerialDebugEvent_init_zero;
        edge_protocol_set_bytes(&rejected.session_id, 16, request->session_id.bytes, 16);
        rejected.sequence = 1;
        rejected.request_sequence = request->request_sequence;
        edge_copy_text(rejected.kind, sizeof(rejected.kind), "closed");
        edge_copy_text(rejected.message, sizeof(rejected.message), "another serial session is active or this session expired");
        iot_edge_v1_Envelope *output = &session->app->envelope;
        if (edge_ws_init_envelope(session, output)) {
            output->which_payload = iot_edge_v1_Envelope_serial_debug_event_tag;
            output->payload.serial_debug_event = rejected;
            (void)edge_ws_send_envelope(session, output);
        }
        return;
    }
    if (!edge_acquisition_serial_request(session->app->acquisition, session->config->id, request))
        edge_ws_close_serial_debug(session, "acquisition worker unavailable");
}

void edge_ws_handle_device_command(edge_ws_session *session,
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
    if (request->node_io_channel[0] && !session->node_io)
        edge_copy_text(error,sizeof(error),"node IO control was not negotiated");
    if (!request->has_start_before_ms ||
        !edge_command_clock_deadline(&session->command_clock,
                                     request->start_before_ms, edge_monotonic_ms(),
                                     &start_before_monotonic_ms,
                                     &mapping_valid_until_monotonic_ms)) {
        edge_copy_text(error, sizeof(error),
                  "trusted database-time mapping is missing, stale, or deadline expired");
    }
    if (error[0] == '\0' &&
        edge_acquisition_command_for_platform_until(
            session->app->acquisition, session->config->id, request,
            start_before_monotonic_ms, mapping_valid_until_monotonic_ms,
            error, sizeof(error))) {
        char device_uuid[37];
        edge_config_format_uuid(device_id, device_uuid);
        char summary[160];
        snprintf(summary, sizeof(summary),
                 "device=%s values=%u timeoutMs=%u readback=%u fastRead=%u/%u",
                 device_uuid, (unsigned)request->values_count,
                 request->timeout_ms, request->readback_count,
                 request->fast_read_duration_sec,
                 request->fast_read_interval_sec);
        edge_ws_log_uuid_task(session, "device-command", command_id, "accepted", summary);
        return;
    }
    iot_edge_v1_CommandResult result = iot_edge_v1_CommandResult_init_zero;
    edge_protocol_set_bytes(&result.command_id, sizeof(result.command_id.bytes),
                            command_id, sizeof(command_id));
    if (request->node_io_channel[0]) edge_copy_text(result.node_io_channel,sizeof(result.node_io_channel),request->node_io_channel);
    else edge_protocol_set_bytes(&result.device_id,sizeof(result.device_id.bytes),device_id,sizeof(device_id));
    result.state = iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    result.completed_at_ms = edge_realtime_ms();
    edge_copy_text(result.message, sizeof(result.message),
              error[0] != '\0' ? error : "edge command rejected");
    (void)edge_ws_acquisition_command_result(session->app, session->config->id, &result);
}

edge_acquisition *edge_ws_create_acquisition(edge_ws_app *app) {
    edge_acquisition *acquisition = edge_acquisition_create(
        edge_ws_acquisition_telemetry, edge_ws_acquisition_command_result, app);
    if (acquisition == NULL)
        return NULL;
    edge_acquisition_set_sample_callback(acquisition, edge_ws_acquisition_sample);
    (void)edge_acquisition_set_gateway_enabled(acquisition, app->config->modbus_gateway);
    edge_acquisition_set_debug_callback(acquisition, edge_ws_acquisition_debug);
    edge_acquisition_set_dtu_callback(acquisition, edge_ws_acquisition_dtu);
    edge_acquisition_set_io_callback(acquisition, edge_ws_acquisition_io_capability);
    edge_acquisition_enable_serial_debug(acquisition, app->config->serial_port,
                                         app->config->serial_rs485,
                                         edge_ws_acquisition_serial);
    return acquisition;
}

static void process_acquisition(edge_ws_app *app, bool periodic) {
    edge_acquisition_tick(app->acquisition, edge_monotonic_ms());
    for (size_t i = 0; i < app->config->platform_count; ++i) {
        edge_ws_send_dtu_status(&app->sessions[i]);
        if (periodic)
            edge_ws_send_outbox_window(&app->sessions[i]);
    }
    edge_ws_sync_acquisition_io(app);
}

static void acquisition_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    process_acquisition(timer->data, true);
}

static void acquisition_io(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    process_acquisition(watcher->data, false);
}

void edge_ws_acquisition_init(edge_ws_app *app) {
    ev_timer_init(&app->acquisition_timer, acquisition_timer, 0.0, 1.0);
    app->acquisition_timer.data = app;
    ev_io_init(&app->acquisition_io, acquisition_io, 0, EV_READ);
    app->acquisition_io.data = app;
}
