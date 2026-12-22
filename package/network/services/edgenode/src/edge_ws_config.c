#include "edge_app_acquisition.h"
#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_util.h"
#include "log.h"
#include <inttypes.h>
#include <stdio.h>

static void send_config_result(edge_session *session, uint64_t revision, bool applied,
                               const char *code, const char *message) {
    iot_edge_v1_Envelope *out = edge_ws_begin_message(session, applied
        ? iot_edge_v1_Envelope_config_applied_tag : iot_edge_v1_Envelope_config_rejected_tag);
    if (!out)
        return;
    if (applied) {
        out->payload.config_applied.revision = revision;
        edge_protocol_set_bytes(&out->payload.config_applied.sha256,
                                sizeof(out->payload.config_applied.sha256.bytes),
                                session->platform.spool.active_config.digest, 32U);
        out->payload.config_applied.endpoint_count = session->platform.runtime_config.endpoint_count;
        out->payload.config_applied.device_count = session->platform.runtime_config.device_count;
    } else {
        out->payload.config_rejected.revision = revision;
        edge_copy_text(out->payload.config_rejected.code,
                  sizeof(out->payload.config_rejected.code), code);
        edge_copy_text(out->payload.config_rejected.message,
                  sizeof(out->payload.config_rejected.message), message);
    }
    edge_ws_send_result(session, out);
    char detail[257];
    snprintf(detail, sizeof(detail),
             "platform=%s revision=%" PRIu64 " state=%s endpoints=%u devices=%u message=%s",
             session->platform.config->name, revision, applied ? "applied" : "rejected",
             session->platform.runtime_config.endpoint_count,
             session->platform.runtime_config.device_count,
             applied ? "configuration active" : (message != NULL ? message : ""));
    edge_log_write(applied ? "info" : "warn", "task",
                   "acquisition-config", detail);
}

static const char *rejection_code(edge_apply_result result) {
    switch (result) {
    case EDGE_APPLY_RUNTIME: return "config_runtime_invalid";
    case EDGE_APPLY_GATEWAY: return "modbus_gateway_invalid";
    case EDGE_APPLY_IO_BUSY: return "io_outbox_busy";
    case EDGE_APPLY_CONFIG: return "config_commit_invalid";
    case EDGE_APPLY_PENDING:
    case EDGE_APPLY_OK: return NULL;
    }
    return NULL;
}

void edge_ws_config_complete(edge_session *session, uint64_t revision,
                             edge_apply_result result, const char *error) {
    send_config_result(session, revision, result == EDGE_APPLY_OK, rejection_code(result), error);
    if (result == EDGE_APPLY_OK)
        edge_ws_config_applied(session);
}

void edge_ws_handle_config(edge_session *session,
                           iot_edge_v1_Envelope *envelope) {
    const edge_memory_config_set *active = &session->platform.spool.active_config;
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
    if (edge_app_commit_pending(session)) {
        const edge_memory_config_set *staging = &session->platform.spool.staging_config;
        switch (edge_protocol_config_replay(envelope, staging->revision, staging->digest)) {
        case EDGE_CONFIG_REPLAY_IGNORE:
            return;
        case EDGE_CONFIG_REPLAY_CONFLICT:
            send_config_result(session, staging->revision, false, "config_replay_conflict",
                               "same revision has a different digest");
            return;
        case EDGE_CONFIG_NOT_REPLAY: {
            const uint64_t revision = envelope->which_payload == iot_edge_v1_Envelope_config_begin_tag
                ? envelope->payload.config_begin.revision
                : envelope->which_payload == iot_edge_v1_Envelope_config_item_tag
                    ? envelope->payload.config_item.revision : envelope->payload.config_commit.revision;
            send_config_result(session, revision, false, "io_outbox_busy", "configuration change in progress");
            return;
        }
        case EDGE_CONFIG_REPLAY_ACK:
            /* A matching ConfigCommit subscribes to the pending outcome below. */
            break;
        }
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_begin_tag) {
        iot_edge_v1_ConfigBegin *begin = &envelope->payload.config_begin;
        if (begin->sha256.size != 32U || begin->revision <= active->revision ||
            !edge_spool_config_begin(&session->platform.spool, begin->revision,
                                     begin->item_count, begin->sha256.bytes))
            send_config_result(session, begin->revision, false,
                               "config_begin_invalid",
                               "configuration begin was rejected");
        return;
    }
    if (envelope->which_payload == iot_edge_v1_Envelope_config_item_tag) {
        edge_ws_buffers *buffers = edge_ws_workspace(session);
        iot_edge_v1_ConfigItem *item = &envelope->payload.config_item;
        if ((item->which_item == iot_edge_v1_ConfigItem_external_io_tag &&
             !session->identity.external_io) ||
            !edge_spool_config_put(&session->platform.spool, item, buffers->wire, sizeof(buffers->wire)))
            send_config_result(session, item->revision, false,
                               "config_item_invalid",
                               "configuration item was rejected");
        return;
    }

    const iot_edge_v1_ConfigCommit *commit = &envelope->payload.config_commit;
    char error[256] = "configuration digest or item count failed";
    const edge_apply_result result = commit->sha256.size == 32U
        ? edge_app_apply(session->app, session, commit->revision, commit->sha256.bytes, error, sizeof(error))
        : EDGE_APPLY_CONFIG;
    if (result != EDGE_APPLY_PENDING)
        edge_ws_config_complete(session, commit->revision, result, error);
}
