#include "edge_ws_internal.h"

static void send_config_result(edge_ws_session *session, uint64_t revision, bool applied,
                               const char *code, const char *message) {
    iot_edge_v1_Envelope *out = &session->app->envelope;
    if (!edge_ws_init_envelope(session, out))
        return;
    if (applied) {
        out->which_payload = iot_edge_v1_Envelope_config_applied_tag;
        out->payload.config_applied.revision = revision;
        edge_protocol_set_bytes(&out->payload.config_applied.sha256,
                                sizeof(out->payload.config_applied.sha256.bytes),
                                session->spool.active_config.digest, 32U);
        out->payload.config_applied.endpoint_count = session->runtime_config.endpoint_count;
        out->payload.config_applied.device_count = session->runtime_config.device_count;
    } else {
        out->which_payload = iot_edge_v1_Envelope_config_rejected_tag;
        out->payload.config_rejected.revision = revision;
        safe_copy(out->payload.config_rejected.code,
                  sizeof(out->payload.config_rejected.code), code);
        safe_copy(out->payload.config_rejected.message,
                  sizeof(out->payload.config_rejected.message), message);
    }
    edge_ws_send_envelope(session, out);
    char detail[257];
    snprintf(detail, sizeof(detail),
             "platform=%s revision=%" PRIu64 " state=%s endpoints=%u devices=%u message=%s",
             session->config->name, revision, applied ? "applied" : "rejected",
             session->runtime_config.endpoint_count,
             session->runtime_config.device_count,
             applied ? "configuration active" : (message != NULL ? message : ""));
    edge_log_write(applied ? "info" : "warn", "task",
                   "acquisition-config", detail);
}

size_t edge_ws_build_acquisition_sources(
    edge_ws_app *app, const edge_ws_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]) {
    const size_t count = app->config->platform_count;
    for (size_t index = 0U; index < count; ++index) {
        edge_ws_session *session = &app->sessions[index];
        sources[index].platform_id = session->config->id;
        sources[index].priority = session->config->priority;
        sources[index].bootstrap = session->config->bootstrap;
        sources[index].raw_telemetry = session->raw_telemetry;
        sources[index].external_io = session->external_io;
        sources[index].config = session == replacement_session
                                    ? replacement_config
                                    : &session->runtime_config;
    }
    return count;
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

void edge_ws_handle_config(edge_ws_session *session,
                           iot_edge_v1_Envelope *envelope) {
    edge_ws_app *app = session->app;
    const edge_memory_config_set *active = &session->spool.active_config;
    const edge_config_replay replay = edge_protocol_config_replay(
        envelope, active->revision, active->digest);
    if (replay == EDGE_CONFIG_REPLAY_IGNORE)
        return;
    if (replay == EDGE_CONFIG_REPLAY_ACK || replay == EDGE_CONFIG_REPLAY_CONFLICT) {
        send_config_result(session, active->revision, replay == EDGE_CONFIG_REPLAY_ACK,
                           "config_replay_conflict",
                           "same revision has a different digest");
        return;
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_begin_tag) {
        iot_edge_v1_ConfigBegin *begin = &envelope->payload.config_begin;
        if (begin->sha256.size != 32U || begin->revision <= active->revision ||
            !edge_spool_config_begin(&session->spool, begin->revision,
                                     begin->item_count, begin->sha256.bytes))
            send_config_result(session, begin->revision, false,
                               "config_begin_invalid",
                               "configuration begin was rejected");
        return;
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_item_tag) {
        iot_edge_v1_ConfigItem *item = &envelope->payload.config_item;
        if ((item->which_item == iot_edge_v1_ConfigItem_external_io_tag &&
             !session->external_io) ||
            !edge_spool_config_put(&session->spool, item, app->wire, sizeof(app->wire)))
            send_config_result(session, item->revision, false,
                               "config_item_invalid",
                               "configuration item was rejected");
        return;
    }

    const iot_edge_v1_ConfigCommit *commit = &envelope->payload.config_commit;
    edge_runtime_config candidate = {0};
    edge_acquisition *candidate_acquisition = NULL;
    edge_modbus_gateway *candidate_gateway = NULL;
    char apply_error[256] = "configuration digest or item count failed";
    const char *code = "config_commit_invalid";
    const char *message = apply_error;
    bool stopped = false;
    if (commit->sha256.size != 32U ||
        !edge_runtime_config_load(&candidate, &session->spool.staging_config,
                                  apply_error, sizeof(apply_error)))
        goto rejected;

    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t source_count = edge_ws_build_acquisition_sources(app, session, &candidate, sources);
    candidate_acquisition = edge_ws_create_acquisition(app);
    code = "config_runtime_invalid";
    if (!candidate_acquisition ||
        !edge_acquisition_apply_multi(candidate_acquisition, sources, source_count,
                                      monotonic_ms(), apply_error, sizeof(apply_error)))
        goto rejected;
    if (app->config->modbus_gateway) {
        candidate_gateway = edge_ws_prepare_gateway(
            sources, source_count, app->config->modbus_gateway_port);
        if (!candidate_gateway) {
            code = "modbus_gateway_invalid";
            message = "gateway address map unavailable, full, or listener port conflicts";
            goto rejected;
        }
    }
    if (!edge_acquisition_prepare_io_swap(app->acquisition)) {
        code = "io_outbox_busy";
        message = "external IO samples or results have not been queued";
        goto rejected;
    }

    ev_io_stop(app->loop, &app->acquisition_io);
    for (size_t i = 0; i < app->config->platform_count; ++i)
        edge_ws_close_serial_debug(&app->sessions[i],
                                   "device configuration changed; reopen serial debug");
    edge_modbus_gateway_replace(app->gateway_server, app->gateway);
    edge_acquisition_stop(app->acquisition);
    edge_ws_gateway_commands_stopped(app);
    stopped = true;

    if (!edge_acquisition_start(candidate_acquisition, apply_error, sizeof(apply_error)))
        goto rejected;
    if (!edge_spool_config_commit(&session->spool, commit->revision, commit->sha256.bytes)) {
        code = "config_commit_invalid";
        message = "configuration tmpfs commit failed";
        goto rejected;
    }

    edge_acquisition_destroy(app->acquisition);
    edge_runtime_config_free(&session->runtime_config);
    app->acquisition = candidate_acquisition;
    if (candidate_gateway)
        (void)edge_modbus_gateway_set_unit_id(candidate_gateway, app->config->modbus_gateway_unit_id);
    edge_modbus_gateway_replace(app->gateway_server, candidate_gateway);
    edge_modbus_gateway_free(app->gateway);
    app->gateway = candidate_gateway;
    edge_ws_export_gateway(app);
    session->runtime_config = candidate;
    session->dtu.status_count = 0;
    for (size_t i = 0; i < 8; ++i)
        edge_report_free(&session->dtu.snapshots[i]);
    edge_ws_sync_acquisition_io(app);
    send_config_result(session, commit->revision, true, NULL, NULL);
    /* Keep one initial-config retry for older gateways/session promotion. */
    edge_ws_queue_capability_report(session, !session->capability_config_retry_done);
    session->capability_config_retry_done = true;
    for (size_t index = 0U; index < app->config->platform_count; ++index)
        edge_ws_send_device_status(&app->sessions[index], false);
    return;

rejected:
    edge_modbus_gateway_free(candidate_gateway);
    edge_acquisition_destroy(candidate_acquisition);
    edge_runtime_config_free(&candidate);
    if (stopped) {
        /* Release the candidate's physical I/O before restarting the old worker. */
        char restart_error[128] = {0};
        if (!edge_acquisition_start(app->acquisition, restart_error, sizeof(restart_error)))
            edge_log_write("error", "acquisition",
                           "previous acquisition worker could not restart", restart_error);
        edge_ws_sync_acquisition_io(app);
    }
    send_config_result(session, commit->revision, false, code, message);
}
