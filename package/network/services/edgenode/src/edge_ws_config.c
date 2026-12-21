#include "edge_ws_internal.h"

static bool encode_config_item(const iot_edge_v1_ConfigItem *item, uint8_t *output,
                               size_t capacity, size_t *output_size) {
    pb_ostream_t stream = pb_ostream_from_buffer(output, capacity);
    if (!pb_encode(&stream, iot_edge_v1_ConfigItem_fields, item))
        return false;
    *output_size = stream.bytes_written;
    return true;
}

static bool verify_config_item(iot_edge_v1_ConfigItem *item, uint8_t *encoded,
                               size_t capacity, size_t *encoded_size) {
    if (item->sha256.size != 32U)
        return false;
    uint8_t expected[32];
    memcpy(expected, item->sha256.bytes, sizeof(expected));
    item->sha256.size = 0U;
    size_t canonical_size = 0U;
    if (!encode_config_item(item, encoded, capacity, &canonical_size)) {
        memcpy(item->sha256.bytes, expected, sizeof(expected));
        item->sha256.size = sizeof(expected);
        return false;
    }
    uint8_t actual[32];
    if (edge_sha256(encoded, canonical_size, actual, 0) != 0 ||
        memcmp(expected, actual, sizeof(actual)) != 0) {
        memcpy(item->sha256.bytes, expected, sizeof(expected));
        item->sha256.size = sizeof(expected);
        return false;
    }
    memcpy(item->sha256.bytes, expected, sizeof(expected));
    item->sha256.size = sizeof(expected);
    return encode_config_item(item, encoded, capacity, encoded_size);
}

static void send_config_result(edge_ws_session *session, uint64_t revision,
                               const uint8_t digest[32], bool applied,
                               const char *code, const char *message) {
    uint8_t digest_copy[32];
    memcpy(digest_copy, digest, sizeof(digest_copy));
    iot_edge_v1_Envelope *out = &session->app->envelope;
    if (!edge_ws_init_envelope(session, out))
        return;
    if (applied) {
        out->which_payload = iot_edge_v1_Envelope_config_applied_tag;
        out->payload.config_applied.revision = revision;
        edge_protocol_set_bytes(&out->payload.config_applied.sha256,
                                sizeof(out->payload.config_applied.sha256.bytes),
                                digest_copy, 32U);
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
    const edge_config_replay replay = edge_protocol_config_replay(
        envelope, session->spool.active_config.revision,
        session->spool.active_config.digest);
    if (replay == EDGE_CONFIG_REPLAY_IGNORE)
        return;
    if (replay == EDGE_CONFIG_REPLAY_ACK || replay == EDGE_CONFIG_REPLAY_CONFLICT) {
        send_config_result(session, session->spool.active_config.revision,
                           session->spool.active_config.digest,
                           replay == EDGE_CONFIG_REPLAY_ACK,
                           "config_replay_conflict",
                           "same revision has a different digest");
        return;
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_begin_tag) {
        iot_edge_v1_ConfigBegin *begin = &envelope->payload.config_begin;
        if (begin->sha256.size != 32U || begin->revision <= session->active_revision ||
            !edge_spool_config_begin(&session->spool, begin->revision,
                                     begin->item_count, begin->sha256.bytes))
            send_config_result(session, begin->revision, begin->sha256.bytes, false,
                               "config_begin_invalid",
                               "configuration begin was rejected");
        return;
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_item_tag) {
        iot_edge_v1_ConfigItem *item = &envelope->payload.config_item;
        uint8_t *encoded = session->app->config_wire;
        size_t encoded_size = 0U;
        if ((item->which_item == iot_edge_v1_ConfigItem_external_io_tag &&
             !session->external_io) ||
            !verify_config_item(item, encoded, sizeof(session->app->config_wire),
                                &encoded_size) ||
            !edge_spool_config_put(&session->spool, item->revision, item->index,
                                   item->sha256.bytes, encoded, encoded_size))
            send_config_result(session, item->revision, item->sha256.bytes, false,
                               "config_item_invalid",
                               "configuration item was rejected");
        return;
    }

    const iot_edge_v1_ConfigCommit *commit = &envelope->payload.config_commit;
    edge_runtime_config candidate = {0};
    edge_acquisition *candidate_acquisition = NULL;
    edge_modbus_gateway *candidate_gateway = NULL;
    char apply_error[256] = "configuration digest or item count failed";
    if (commit->sha256.size != 32U ||
        !edge_runtime_config_load(&candidate, &session->spool.staging_config,
                                  apply_error, sizeof(apply_error))) {
        edge_runtime_config_free(&candidate);
        send_config_result(session, commit->revision, commit->sha256.bytes, false,
                           "config_commit_invalid", apply_error);
        return;
    }

    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t source_count = edge_ws_build_acquisition_sources(
        session->app, session, &candidate, sources);
    candidate_acquisition = edge_ws_create_acquisition(session->app);
    if (candidate_acquisition == NULL ||
        !edge_acquisition_apply_multi(candidate_acquisition, sources, source_count,
                                      monotonic_ms(), apply_error,
                                      sizeof(apply_error))) {
        edge_acquisition_destroy(candidate_acquisition);
        edge_runtime_config_free(&candidate);
        send_config_result(session, commit->revision, commit->sha256.bytes, false,
                           "config_runtime_invalid", apply_error);
        return;
    }
    if (session->app->config->modbus_gateway) {
        candidate_gateway = edge_ws_prepare_gateway(
            sources, source_count, session->app->config->modbus_gateway_port);
        if (!candidate_gateway) {
            edge_acquisition_destroy(candidate_acquisition);
            edge_runtime_config_free(&candidate);
            send_config_result(
                session, commit->revision, commit->sha256.bytes, false,
                "modbus_gateway_invalid",
                "gateway address map unavailable, full, or listener port conflicts");
            return;
        }
    }
    if (!edge_acquisition_prepare_io_swap(session->app->acquisition)) {
        edge_modbus_gateway_free(candidate_gateway);
        edge_acquisition_destroy(candidate_acquisition);
        edge_runtime_config_free(&candidate);
        send_config_result(session, commit->revision, commit->sha256.bytes, false,
                           "io_outbox_busy",
                           "external IO samples or results have not been queued");
        return;
    }

    ev_io_stop(session->app->loop, &session->app->acquisition_io);
    for (size_t i = 0; i < session->app->config->platform_count; ++i)
        edge_ws_close_serial_debug(
            &session->app->sessions[i],
            "device configuration changed; reopen serial debug");
    edge_modbus_gateway_replace(session->app->gateway_server, session->app->gateway);
    edge_acquisition_stop(session->app->acquisition);
    edge_ws_gateway_commands_stopped(session->app);

    if (!edge_acquisition_start(candidate_acquisition,
                                apply_error, sizeof(apply_error))) {
        char restart_error[128] = {0};
        if (!edge_acquisition_start(session->app->acquisition, restart_error,
                                    sizeof(restart_error)))
            edge_log_write("error", "acquisition",
                           "previous acquisition worker could not restart",
                           restart_error);
        edge_ws_sync_acquisition_io(session->app);
        edge_modbus_gateway_free(candidate_gateway);
        edge_acquisition_destroy(candidate_acquisition);
        edge_runtime_config_free(&candidate);
        send_config_result(session, commit->revision, commit->sha256.bytes, false,
                           "config_runtime_invalid", apply_error);
        return;
    }
    if (!edge_spool_config_commit(&session->spool, commit->revision,
                                  commit->sha256.bytes)) {
        edge_modbus_gateway_free(candidate_gateway);
        edge_acquisition_destroy(candidate_acquisition);
        char restart_error[128] = {0};
        if (!edge_acquisition_start(session->app->acquisition, restart_error,
                                    sizeof(restart_error)))
            edge_log_write("error", "acquisition",
                           "previous acquisition worker could not restart",
                           restart_error);
        edge_ws_sync_acquisition_io(session->app);
        edge_runtime_config_free(&candidate);
        send_config_result(session, commit->revision, commit->sha256.bytes, false,
                           "config_commit_invalid",
                           "configuration tmpfs commit failed");
        return;
    }

    edge_acquisition_destroy(session->app->acquisition);
    edge_runtime_config_free(&session->runtime_config);
    session->app->acquisition = candidate_acquisition;
    if (candidate_gateway)
        (void)edge_modbus_gateway_set_unit_id(
            candidate_gateway, session->app->config->modbus_gateway_unit_id);
    edge_modbus_gateway_replace(session->app->gateway_server, candidate_gateway);
    edge_modbus_gateway_free(session->app->gateway);
    session->app->gateway = candidate_gateway;
    edge_ws_export_gateway(session->app);
    session->runtime_config = candidate;
    session->dtu.status_count = 0;
    for (size_t i = 0; i < 8; ++i)
        edge_report_free(&session->dtu.snapshots[i]);
    session->active_revision = commit->revision;
    edge_ws_sync_acquisition_io(session->app);
    send_config_result(session, commit->revision, commit->sha256.bytes, true,
                       NULL, NULL);
    /* Keep one initial-config retry for older gateways/session promotion. */
    edge_ws_queue_capability_report(session, !session->capability_config_retry_done);
    session->capability_config_retry_done = true;
    for (size_t index = 0U; index < session->app->config->platform_count; ++index)
        edge_ws_send_device_status(&session->app->sessions[index], false);
}
