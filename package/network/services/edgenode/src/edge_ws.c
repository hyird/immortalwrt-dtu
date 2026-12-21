#include "edge_app_internal.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "edge_url.h"
#include "edge_util.h"
#include "log.h"
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#define EDGE_CONNECT_TIMEOUT_SEC 30U
#define EDGE_APPLICATION_HANDSHAKE_TIMEOUT_MS 30000U
#define EDGE_OUTBOX_ACK_TIMEOUT_MS 60000U
#define EDGE_LIVENESS_CHECK_INTERVAL_SEC 1.0

void edge_ws_log_uuid_task(const edge_session *session, const char *type,
                           const uint8_t id[16], const char *state,
                           const char *summary) {
    char uuid[37];
    edge_format_uuid_bytes(id, uuid);
    char detail[257];
    snprintf(detail, sizeof(detail),
             "platform=%s id=%s state=%s %s",
             session->platform.config->name, uuid, state != NULL ? state : "unknown",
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

struct ev_loop *edge_ws_loop(const edge_session *session) {
    return session->app->loop;
}

const edge_app_config *edge_ws_node_config(const edge_session *session) {
    return &session->app->config;
}

edge_ws_buffers *edge_ws_workspace(edge_session *session) {
    return &session->app->messages;
}

iot_edge_v1_Envelope *edge_ws_begin_message(edge_session *session, pb_size_t tag) {
    uint8_t random[10];
    if (!edge_random_bytes(random, sizeof(random))) {
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 8U);
        return NULL;
    }
    iot_edge_v1_Envelope *envelope = &edge_ws_workspace(session)->outbound;
    if (!edge_protocol_init_envelope(envelope, session->platform.config->id,
                                     session->enrolled ? session->node_id : NULL,
                                     session->session_epoch, ++session->sequence,
                                     edge_realtime_ms(), random)) {
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 10U);
        return NULL;
    }
    envelope->which_payload = tag;
    return envelope;
}

iot_edge_v1_Envelope *edge_ws_begin_reply(edge_session *session, pb_size_t tag,
                                         const iot_edge_v1_Envelope *input) {
    iot_edge_v1_Envelope *reply = edge_ws_begin_message(session, tag);
    if (reply && input->message_id.size == 16U)
        edge_protocol_set_bytes(&reply->causation_id, sizeof(reply->causation_id.bytes),
                                input->message_id.bytes, 16U);
    return reply;
}

bool edge_ws_send_envelope(edge_session *session,
                           iot_edge_v1_Envelope *envelope) {
    edge_ws_buffers *buffers = edge_ws_workspace(session);
    size_t wire_size = 0U;
    const char *error = NULL;
    if (!session->websocket_open ||
        !edge_protocol_encode(envelope, buffers->wire, sizeof(buffers->wire),
                              &wire_size, &error)) {
        syslog(LOG_ERR, "cannot encode edge envelope: %s", error != NULL ? error : "closed");
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK,
                             session->websocket_open ? 12U : 11U);
        return false;
    }
    const bool sent = edge_ws_transport_send(&session->transport, buffers->wire, wire_size);
    if (!sent)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK, 13U);
    /* Telemetry may update the same device state as a standalone snapshot. */
    if (sent && envelope->which_payload == iot_edge_v1_Envelope_telemetry_batch_tag)
        edge_report_free(&session->device_snapshot);
    return sent;
}

static void arm_reconnect_timer(edge_session *session) {
    const uint32_t delay_ms = edge_retry_delay_ms(&session->retry, edge_monotonic_ms());
    if (delay_ms == UINT32_MAX)
        return;
    ev_timer_stop(session->app->loop, &session->reconnect_timer);
    ev_timer_set(&session->reconnect_timer,
                 delay_ms == 0U ? 0.001 : (ev_tstamp)delay_ms / 1000.0, 0.0);
    ev_timer_start(session->app->loop, &session->reconnect_timer);
}

void edge_ws_wake(edge_session *session, uint64_t now_ms) {
    if (edge_retry_wake(&session->retry, now_ms))
        arm_reconnect_timer(session);
}

/* Reconnect drops connection-bound state, not an ongoing firmware transfer
 * or a modem result that must be delivered after enrollment. */
static void clear_connection(edge_session *session) {
    edge_ws_clear_report_snapshots(session);
    ev_timer_stop(session->app->loop, &session->liveness_timer);
    ev_timer_stop(session->app->loop, &session->status_report_timer);
    ev_timer_stop(session->app->loop, &session->network_probe.timer);
    edge_ws_reset_terminal_flow(session);
    session->websocket_open = false;
    session->enrolled = false;
    session->session_epoch = 0U;
    session->last_report_ms = 0U;
    session->initial_report_pending = false;
    session->network_probe.nonce = 0U;
    session->hello_sent_monotonic_ms = 0U;
}

static void schedule_reconnect(edge_session *session) {
    edge_ws_vpn_disconnect(session);
    edge_ws_close_serial_debug(session, "platform connection closed");
    edge_spool_outbox_reset(&session->platform.spool);
    clear_connection(session);
    edge_ws_invalidate_command_clock(session);
    edge_retry_failed(&session->retry, edge_monotonic_ms());
    arm_reconnect_timer(session);
}

static void websocket_open(void *user) {
    edge_session *session = user;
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
    session->report_interval_sec = session->app->config.heartbeat_interval_sec;
    syslog(LOG_INFO, "platform %s WebSocket connected", session->platform.config->name);
    char detail[96];
    snprintf(detail, sizeof(detail), "platform=%s", session->platform.config->name);
    edge_log_write("info", "ws", "platform connected", detail);
}

static void websocket_close(void *user, int code, const char *reason) {
    edge_session *session = user;
    syslog(LOG_WARNING, "platform %s WebSocket closed %d: %s", session->platform.config->name,
           code, reason != NULL ? reason : "");
    char detail[128];
    snprintf(detail, sizeof(detail), "platform=%s code=%d reason=%s",
             session->platform.config->name, code, reason != NULL ? reason : "");
    edge_log_write("warn", "ws", "platform websocket closed", detail);
    if (code != 1000)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK,
                             code >= 0 ? (unsigned)code : 0U);
    schedule_reconnect(session);
}

static void start_connection(edge_session *session) {
    edge_retry_attempt_started(&session->retry, edge_monotonic_ms());
    if (!edge_url_make_platform_transport(session->platform.config->url,
                                          session->transport_url,
                                          sizeof(session->transport_url))) {
        syslog(LOG_WARNING, "platform %s has an invalid WebSocket base URL",
               session->platform.config->name);
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 9U);
        schedule_reconnect(session);
        return;
    }
    syslog(LOG_INFO, "platform %s WebSocket connecting to %s", session->platform.config->name,
           session->transport_url);
    if (!edge_ws_transport_connect(&session->transport, session->app->loop,
                                    session->transport_url, EDGENODE_MAX_WS_MESSAGE,
                                    session, websocket_open, edge_ws_receive, websocket_close)) {
        syslog(LOG_WARNING, "platform %s WebSocket connect initialization failed",
               session->platform.config->name);
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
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
    edge_session *session = timer->data;
    const uint64_t current_ms = edge_monotonic_ms();
    if (edge_retry_attempt_timed_out(&session->retry, current_ms)) {
        syslog(LOG_WARNING, "platform %s WebSocket connection attempt timed out",
               session->platform.config->name);
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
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
    edge_session *session = timer->data;
    if (!session->websocket_open)
        return;
    const uint64_t current_ms = edge_monotonic_ms();
    const bool application_stalled =
        edge_retry_application_timed_out(&session->retry, current_ms);
    bool acknowledgement_stalled =
        edge_spool_outbox_timed_out(&session->platform.spool, current_ms,
                                    EDGE_OUTBOX_ACK_TIMEOUT_MS);
    if (acknowledgement_stalled)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_OUTBOX_SEND, 2U);
    if (!application_stalled && acknowledgement_stalled) {
        const size_t retried = edge_memory_outbox_retry_expired(
            &session->platform.spool.outbox, current_ms, EDGE_OUTBOX_ACK_TIMEOUT_MS, 2U);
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
           session->platform.config->name, reason);
    char detail[160];
    snprintf(detail, sizeof(detail), "platform=%s reason=%s",
             session->platform.config->name, reason);
    edge_log_write("warn", "ws", "platform session stalled", detail);
    edge_log_local_fault(session->platform.config->id, NULL, 0U,
                         EDGE_LOCAL_FAULT_NETWORK,
                         application_stalled ? 2U : 3U);
    edge_ws_transport_destroy(&session->transport);
    schedule_reconnect(session);
}

bool edge_ws_init(edge_session *session, edge_app *app, size_t index) {
    session->app = app;
    if (!edge_vpn_init(&session->vpn, session->platform.config->id, index))
        return false;
    ev_timer_init(&session->reconnect_timer, reconnect_timer, 0.0, 0.0);
    session->reconnect_timer.data = session;
    if (!edge_retry_init(&session->retry,
                         (uint32_t)session->platform.config->reconnect_interval_sec * 1000U,
                         EDGE_CONNECT_TIMEOUT_SEC * 1000U))
        return false;
    ev_timer_init(&session->liveness_timer, liveness_timer, 0.0, 0.0);
    session->liveness_timer.data = session;
    edge_ws_heartbeat_init(session);
    edge_ws_firmware_init(session);
    edge_ws_modem_init(session);
    edge_ws_network_probe_init(session);
    edge_ws_terminal_init(session);
    return true;
}

void edge_ws_start(edge_session *session) {
    edge_ws_firmware_resume(session);
    start_connection(session);
}

void edge_ws_stop(edge_session *session) {
    ev_timer_stop(session->app->loop, &session->reconnect_timer);
    ev_timer_stop(session->app->loop, &session->firmware_timer);
    edge_ws_modem_stop(session);
    clear_connection(session);
    edge_ws_transport_destroy(&session->transport);
}
