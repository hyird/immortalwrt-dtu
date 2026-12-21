#include "edge_ws_internal.h"

static void traffic_ready(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    edge_ws_app *app = watcher->data;
    edge_traffic_drain(&app->traffic);
}

edge_ws_session *edge_ws_session_for_platform(edge_ws_app *app,
                                              const uint8_t platform_id[16]) {
    if (app == NULL || platform_id == NULL)
        return NULL;
    for (size_t index = 0U; index < app->config->platform_count; ++index)
        if (memcmp(app->sessions[index].config->id, platform_id, 16U) == 0)
            return &app->sessions[index];
    return NULL;
}

void edge_ws_log_uuid_task(const edge_ws_session *session, const char *type,
                           const uint8_t id[16], const char *state,
                           const char *summary) {
    char uuid[37];
    edge_config_format_uuid(id, uuid);
    char detail[257];
    snprintf(detail, sizeof(detail),
             "platform=%s id=%s state=%s %s",
             session->config->name, uuid, state != NULL ? state : "unknown",
             summary != NULL ? summary : "");
    edge_log_write(
        state != NULL &&
                (strcmp(state, "failed") == 0 || strcmp(state, "rejected") == 0 ||
                 strcmp(state, "timed-out") == 0 ||
                 strcmp(state, "readback-mismatch") == 0)
            ? "warn"
            : "info",
        "task", type, detail);
}

bool edge_ws_init_envelope(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope) {
    uint8_t random[10];
    if (!edge_random_bytes(random, sizeof(random))) {
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 8U);
        return false;
    }
    const bool initialized = edge_protocol_init_envelope(
        envelope, session->config->id,
        session->enrolled ? session->node_id : NULL,
        session->session_epoch, ++session->sequence, edge_realtime_ms(), random);
    if (!initialized)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 10U);
    return initialized;
}

bool edge_ws_send_envelope(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope) {
    size_t wire_size = 0U;
    const char *error = NULL;
    if (!session->websocket_open ||
        !edge_protocol_encode(envelope, session->app->wire, sizeof(session->app->wire),
                              &wire_size, &error)) {
        syslog(LOG_ERR, "cannot encode edge envelope: %s", error != NULL ? error : "closed");
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK,
                             session->websocket_open ? 12U : 11U);
        return false;
    }
    const bool sent = edge_ws_transport_send(&session->transport, session->app->wire, wire_size);
    if (!sent)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 13U);
    /* Telemetry may update the same device state as a standalone snapshot. */
    if (sent && envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag)
        edge_report_free(&session->device_snapshot);
    return sent;
}

static void arm_reconnect_timer(edge_ws_session *session) {
    const uint32_t delay_ms = edge_retry_delay_ms(&session->retry, edge_monotonic_ms());
    if (delay_ms == UINT32_MAX)
        return;
    ev_timer_stop(session->app->loop, &session->reconnect_timer);
    ev_timer_set(&session->reconnect_timer,
                 delay_ms == 0U ? 0.001 : (ev_tstamp)delay_ms / 1000.0, 0.0);
    ev_timer_start(session->app->loop, &session->reconnect_timer);
}

static void uplink_recovered(void *context) {
    edge_ws_app *app = context;
    const uint64_t now_ms = edge_monotonic_ms();
    for (size_t index = 0; index < app->config->platform_count; ++index) {
        edge_ws_session *session = &app->sessions[index];
        if (edge_retry_wake(&session->retry, now_ms))
            arm_reconnect_timer(session);
    }
}

static void schedule_reconnect(edge_ws_session *session) {
    edge_ws_vpn_disconnect(session);
    edge_ws_clear_report_snapshots(session);
    edge_ws_close_serial_debug(session, "platform connection closed");
    edge_spool_outbox_reset(&session->spool);
    session->websocket_open = false;
    session->enrolled = false;
    session->session_epoch = 0U;
    session->last_report_ms = 0U;
    session->initial_report_pending = false;
    session->network_probe.nonce = 0U;
    session->hello_sent_monotonic_ms = 0U;
    edge_ws_invalidate_command_clock(session);
    ev_timer_stop(session->app->loop, &session->liveness_timer);
    ev_timer_stop(session->app->loop, &session->status_report_timer);
    ev_timer_stop(session->app->loop, &session->network_probe.timer);
    edge_ws_reset_terminal_flow(session);
    edge_retry_failed(&session->retry, edge_monotonic_ms());
    arm_reconnect_timer(session);
}

static void websocket_open(void *user) {
    edge_ws_session *session = user;
    edge_traffic_register(&session->app->traffic,
        (size_t)(session - session->app->sessions),
        edge_ws_transport_socket_fd(&session->transport));
    session->websocket_open = true;
    session->hello_sent_monotonic_ms = 0U;
    edge_ws_invalidate_command_clock(session);
    edge_command_clock_reset(&session->command_clock);
    edge_retry_transport_connected(&session->retry, edge_monotonic_ms(),
                                   EDGE_APPLICATION_HANDSHAKE_TIMEOUT_MS);
    ev_timer_stop(session->app->loop, &session->reconnect_timer);
    ev_timer_stop(session->app->loop, &session->liveness_timer);
    ev_timer_set(&session->liveness_timer, EDGE_LIVENESS_CHECK_INTERVAL_SEC,
                 EDGE_LIVENESS_CHECK_INTERVAL_SEC);
    ev_timer_start(session->app->loop, &session->liveness_timer);
    if (!edge_ws_send_hello(session)) {
        edge_ws_transport_close(&session->transport, 1011, "hello failed");
        return;
    }
    session->report_interval_sec = session->app->config->heartbeat_interval_sec;
    syslog(LOG_INFO, "platform %s WebSocket connected", session->config->name);
    char detail[96];
    snprintf(detail, sizeof(detail), "platform=%s", session->config->name);
    edge_log_write("info", "ws", "platform connected", detail);
}

static void websocket_close(void *user, int code, const char *reason) {
    edge_ws_session *session = user;
    syslog(LOG_WARNING, "platform %s WebSocket closed %d: %s", session->config->name,
           code, reason != NULL ? reason : "");
    char detail[128];
    snprintf(detail, sizeof(detail), "platform=%s code=%d reason=%s",
             session->config->name, code, reason != NULL ? reason : "");
    edge_log_write("warn", "ws", "platform websocket closed", detail);
    if (code != 1000)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK,
                             code >= 0 ? (unsigned)code : 0U);
    schedule_reconnect(session);
}

static void status_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_app *app = timer->data;
    edge_ws_vpn_start(app);
    edge_terminal_reap();
    edge_status_platform platforms[EDGE_MAX_PLATFORMS];
    for (size_t index = 0U; index < app->config->platform_count; ++index) {
        const edge_ws_session *session = &app->sessions[index];
        platforms[index] = (edge_status_platform){
            .config = session->config,
            .runtime_config = &session->runtime_config,
            .staging_config = &session->spool.staging_config,
            .outbox = &session->spool.outbox,
            .phase = session->retry.phase,
            .last_heartbeat_ms = session->last_report_ms,
            .last_inbound_ms = session->last_inbound_ms,
            .heartbeat_interval_sec = session->report_interval_sec,
            .websocket_open = session->websocket_open,
            .enrolled = session->enrolled,
        };
    }
    const edge_status_snapshot snapshot = {
        .software_version = EDGE_SOFTWARE_VERSION,
        .now_ms = edge_monotonic_ms(),
        .platforms = platforms,
        .platform_count = app->config->platform_count,
    };
    (void)edge_status_write(&snapshot);
    edge_process_report_progress();
}

static void start_connection(edge_ws_session *session) {
    edge_retry_attempt_started(&session->retry, edge_monotonic_ms());
    if (!edge_url_make_platform_transport(session->config->url,
                                          session->transport_url,
                                          sizeof(session->transport_url))) {
        syslog(LOG_WARNING, "platform %s has an invalid WebSocket base URL",
               session->config->name);
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 9U);
        schedule_reconnect(session);
        return;
    }
    syslog(LOG_INFO, "platform %s WebSocket connecting to %s", session->config->name,
           session->transport_url);
    if (!edge_ws_transport_connect(&session->transport, session->app->loop,
                                    session->transport_url, EDGENODE_MAX_WS_MESSAGE,
                                    session, websocket_open, edge_ws_receive, websocket_close)) {
        syslog(LOG_WARNING, "platform %s WebSocket connect initialization failed",
               session->config->name);
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 15U);
        schedule_reconnect(session);
        return;
    }
    edge_ws_transport_set_writable_callback(&session->transport, edge_ws_report_transport_writable);
    arm_reconnect_timer(session);
}

static void reconnect_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_session *session = timer->data;
    const uint64_t current_ms = edge_monotonic_ms();
    if (edge_retry_attempt_timed_out(&session->retry, current_ms)) {
        syslog(LOG_WARNING, "platform %s WebSocket connection attempt timed out",
               session->config->name);
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 1U);
        edge_ws_transport_destroy(&session->transport);
        schedule_reconnect(session);
        return;
    }
    if (!edge_retry_should_start(&session->retry, current_ms)) {
        arm_reconnect_timer(session);
        return;
    }
    start_connection(session);
}

static void liveness_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_session *session = timer->data;
    if (!session->websocket_open)
        return;
    const uint64_t current_ms = edge_monotonic_ms();
    const bool application_stalled =
        edge_retry_application_timed_out(&session->retry, current_ms);
    bool acknowledgement_stalled =
        edge_spool_outbox_timed_out(&session->spool, current_ms,
                                    EDGE_OUTBOX_ACK_TIMEOUT_MS);
    if (acknowledgement_stalled)
        edge_log_local_fault(session->config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_OUTBOX_SEND, 2U);
    if (!application_stalled && acknowledgement_stalled) {
        const size_t retried = edge_memory_outbox_retry_expired(
            &session->spool.outbox, current_ms, EDGE_OUTBOX_ACK_TIMEOUT_MS, 2U);
        if (retried != SIZE_MAX) {
            acknowledgement_stalled = false;
            edge_ws_send_outbox_window(session);
        }
    }
    if (!application_stalled && !acknowledgement_stalled)
        return;
    const char *reason = application_stalled
                             ? "application handshake timed out"
                             : "outbox acknowledgement timed out";
    syslog(LOG_WARNING, "platform %s %s; reconnecting",
           session->config->name, reason);
    char detail[160];
    snprintf(detail, sizeof(detail), "platform=%s reason=%s",
             session->config->name, reason);
    edge_log_write("warn", "ws", "platform session stalled", detail);
    edge_log_local_fault(session->config->id, NULL, 0U,
                         EDGE_LOCAL_FAULT_NETWORK,
                         application_stalled ? 2U : 3U);
    edge_ws_transport_destroy(&session->transport);
    schedule_reconnect(session);
}

static void free_session_config(edge_ws_session *session) {
    edge_runtime_config_free(&session->runtime_config);
    edge_spool_free(&session->spool);
}

bool edge_ws_app_init(edge_ws_app *app, struct ev_loop *loop,
                      const edge_app_config *config) {
    if (app == NULL || loop == NULL || config == NULL)
        return false;
    memset(app, 0, sizeof(*app));
    edge_log_init();
    app->loop = loop;
    app->config_storage = *config;
    config = &app->config_storage;
    app->config = config;
    app->traffic.event_fd = app->traffic.query_fd = -1;
    edge_ws_reports_init(app);
    for (size_t index = 0; index < config->platform_count; ++index) {
        edge_ws_session *session = &app->sessions[index];
        session->app = app;
        session->config = &config->platforms[index];
        if (!edge_vpn_init(&session->vpn, session->config->id, index) ||
            !edge_spool_init(&session->spool, session->config->id,
                             session->config->outbox_max_bytes))
            goto failed;
        if (session->spool.active_config.revision != 0U) {
            char error[256];
            if (!edge_runtime_config_load(&session->runtime_config,
                                          &session->spool.active_config,
                                          error, sizeof(error))) {
                syslog(LOG_ERR, "platform %s active config rejected: %s",
                       session->config->name, error);
                edge_log_local_fault(session->config->id, NULL, 0U,
                                     EDGE_LOCAL_FAULT_CONFIG, 5U);
                goto failed;
            }
        }
        ev_timer_init(&session->reconnect_timer, reconnect_timer, 0.0, 0.0);
        session->reconnect_timer.data = session;
        if (!edge_retry_init(&session->retry,
                             (uint32_t)session->config->reconnect_interval_sec * 1000U,
                             EDGE_CONNECT_TIMEOUT_SEC * 1000U))
            goto failed;
        ev_timer_init(&session->liveness_timer, liveness_timer, 0.0, 0.0);
        session->liveness_timer.data = session;
        edge_ws_heartbeat_init(session);
        edge_ws_firmware_init(session);
        edge_ws_modem_init(session);
        edge_ws_network_probe_init(session);
        edge_ws_terminal_init(session);
    }
    edge_ws_acquisition_init(app);
    ev_timer_init(&app->status_timer, status_timer, 0.0, 0.0);
    app->status_timer.data = app;
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t source_count = edge_ws_build_acquisition_sources(app, NULL, NULL, sources);
    app->acquisition = edge_ws_create_acquisition(app);
    char acquisition_error[256] = {0};
    if (app->acquisition == NULL ||
        !edge_acquisition_apply_multi(app->acquisition, sources, source_count,
                                      edge_monotonic_ms(), acquisition_error,
                                      sizeof(acquisition_error)) ||
        (config->modbus_gateway &&
         (!(app->gateway = edge_ws_prepare_gateway(sources, source_count, config->modbus_gateway_port)) ||
          !edge_modbus_gateway_set_unit_id(app->gateway, config->modbus_gateway_unit_id))) ||
        !edge_acquisition_start(app->acquisition, acquisition_error,
                                sizeof(acquisition_error))) {
        syslog(LOG_ERR, "acquisition or Modbus gateway initialization rejected: %s", acquisition_error[0] ? acquisition_error : "gateway map unavailable or LAN listener cannot bind");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 6U);
        edge_acquisition_destroy(app->acquisition);
        app->acquisition = NULL;
        edge_modbus_gateway_free(app->gateway);
        app->gateway = NULL;
        goto failed;
    }
    char logical_name[33] = {0};
    const char *previous = config->modbus_gateway_interface[0] ?
        config->modbus_gateway_interface : config->lan_interface;
    if (edge_network_gateway_migrate(previous, logical_name, app->gateway_error, sizeof(app->gateway_error))) {
        if (strcmp(logical_name, config->modbus_gateway_interface)) {
            edge_app_config candidate = app->config_storage;
            edge_copy_text(candidate.modbus_gateway_interface, sizeof(candidate.modbus_gateway_interface), logical_name);
            if (edge_config_save_modbus_gateway(&candidate))
                app->config_storage = candidate;
            else edge_copy_text(app->gateway_error, sizeof(app->gateway_error), "cannot atomically persist legacy gateway interface migration");
        }
    }
    app->network_watch = edge_network_watch_open(loop, edge_ws_gateway_network_changed,
        edge_ws_network_inventory_changed, uplink_recovered, app, &app->gateway_network_available);
    if (!app->gateway_error[0])
        edge_ws_gateway_network_changed(app, app->gateway_network_available);
    if (app->gateway_error[0])
        syslog(LOG_ERR, "Modbus gateway stopped: %s", app->gateway_error);
    edge_ws_export_gateway(app);
    return true;

failed:
    for (size_t i = 0; i < config->platform_count; ++i)
        free_session_config(&app->sessions[i]);
    return false;
}

void edge_ws_app_start(edge_ws_app *app) {
    if (app == NULL)
        return;
    edge_ws_vpn_start(app);
    _Static_assert(EDGE_MAX_PLATFORMS <= EDGE_TRAFFIC_MAX_PLATFORMS, "traffic platform capacity");
    if (edge_traffic_open(&app->traffic, app->config->platform_count, edge_monotonic_ms())) {
        ev_io_init(&app->traffic_io, traffic_ready, app->traffic.event_fd, EV_READ);
        app->traffic_io.data = app;
        ev_io_start(app->loop, &app->traffic_io);
    } else {
        syslog(LOG_WARNING, "TCP traffic accounting unavailable");
    }
    ev_timer_start(app->loop, &app->acquisition_timer);
    ev_timer_set(&app->status_timer, 0.1, 2.0);
    ev_timer_start(app->loop, &app->status_timer);
    edge_ws_sync_acquisition_io(app);
    for (size_t index = 0; index < app->config->platform_count; ++index) {
        edge_ws_firmware_resume(&app->sessions[index]);
        start_connection(&app->sessions[index]);
    }
}

void edge_ws_app_stop(edge_ws_app *app) {
    if (app == NULL)
        return;
    edge_ws_vpn_stop(app);
    edge_ws_network_stop(app);
    if (app->traffic.event_fd >= 0) ev_io_stop(app->loop, &app->traffic_io);
    edge_network_watch_close(app->network_watch);
    app->network_watch = NULL;
    ev_timer_stop(app->loop, &app->capability_timer);
    edge_traffic_close(&app->traffic);
    ev_timer_stop(app->loop, &app->acquisition_timer);
    ev_timer_stop(app->loop, &app->status_timer);
    edge_status_remove();
    ev_io_stop(app->loop, &app->acquisition_io);
    edge_modbus_gateway_close(app->gateway_server);
    app->gateway_server = NULL;
    edge_acquisition_destroy(app->acquisition);
    edge_ws_gateway_commands_stopped(app);
    app->acquisition = NULL;
    edge_modbus_gateway_free(app->gateway);
    app->gateway = NULL;
    remove(EDGE_GATEWAY_CSV_PATH);
    for (size_t index = 0; index < app->config->platform_count; ++index) {
        edge_ws_session *session = &app->sessions[index];
        edge_ws_clear_report_snapshots(session);
        ev_timer_stop(app->loop, &session->reconnect_timer);
        ev_timer_stop(app->loop, &session->liveness_timer);
        ev_timer_stop(app->loop, &session->status_report_timer);
        ev_timer_stop(app->loop, &session->firmware_timer);
        ev_timer_stop(app->loop, &session->network_probe.timer);
        edge_ws_modem_stop(session);
        edge_ws_reset_terminal_flow(session);
        edge_ws_transport_destroy(&session->transport);
        free_session_config(session);
        session->websocket_open = false;
    }
}
