#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>

#include <stdlib.h>
#include <string.h>
#include "edge_ws_transport_internal.h"
#include "edge_app_internal.h"
#include "edge_ws_reports.h"

/* Inspect the actual bounded worker queue before the event loop drains it. */
static void check_report(edge_session *session, uint64_t epoch) {
    edge_ws_bridge *bridge = session->transport.worker;
    edge_ws_packet *packet = bridge->head;
    assert(packet && !packet->next && bridge->packets == 1U);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_heartbeat_tag);
    assert(incoming.session_epoch == epoch && incoming.node_id.size == 16U);
    assert(!memcmp(incoming.node_id.bytes, session->node_id, 16U));
    const iot_edge_v1_Heartbeat *report = &incoming.payload.heartbeat;
    assert(report->has_nonce && report->nonce != 0U);
    assert(session->command_clock.pending && session->command_clock.pending_nonce == report->nonce);
    assert(report->has_tcp_traffic && report->tcp_traffic.upload_bytes == 37U);
    assert(report->has_vpn_traffic && report->vpn_traffic.download_bytes == 19U);
    assert(report->tcp_traffic.sample_id == 1U && report->vpn_traffic.sample_id == 1U);
    assert(report->active_config_version == 42U && session->last_report_ms != 0U);
    assert(ev_timer_remaining(session->app->loop, &session->status_report_timer) == 900.0);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->head = bridge->tail = NULL;
    bridge->bytes = bridge->packets = 0U;
}

int main(void) {
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    const edge_app_config config = {.platform_count = 1U, .platforms = {{.id = {1U}}}};
    app->config = &config;
    app->loop = ev_loop_new(0);
    assert(app->loop);
    app->traffic.query_fd = -1;
    app->traffic.platform_count = 1U;
    app->traffic.windows[0].upload = 37U;
    edge_session *session = &app->sessions[0];
    session->app = app;
    session->platform.config = &config.platforms[0];
    session->websocket_open = true;
    session->vpn.traffic.download = 19U;
    session->platform.spool.active_config.revision = 42U;
    edge_ws_bridge bridge = {.loop = app->loop, .polling = true, .connected = true,
                             .limit = EDGE_WS_IPC_MESSAGE_LIMIT};
    session->transport.worker = &bridge;
    edge_ws_start_status_reports(session, 300U, false);
    assert(!bridge.head && ev_timer_remaining(app->loop, &session->status_report_timer) == 300.0);

    session->enrolled = true;
    session->node_id[0] = 2U;
    session->session_epoch = 7U;
    edge_ws_queue_capability_report(session, true);
    edge_ws_start_status_reports(session, 900U, true);
    edge_ws_report_transport_writable(session);
    check_report(session, 7U);
    assert(session->capability_state == EDGE_CAPABILITY_PENDING &&
           session->capability_force && ev_is_active(&app->capability_timer));

    /* Reconnect with an unacknowledged sample and all worker credit in use. */
    session->session_epoch = 8U;
    session->last_report_ms = 0U;
    edge_command_clock_reset(&session->command_clock);
    assert(edge_command_clock_accept_hello(&session->command_clock, 1700000000000LL, 1U, 2U));
    bridge.bytes = EDGE_WS_QUEUE_LIMIT;
    edge_ws_start_status_reports(session, 900U, true);
    assert(!bridge.head && session->last_report_ms == 0U);
    assert(session->command_clock.valid && !session->command_clock.pending);
    assert(ev_is_active(&session->status_report_timer));
    /* Move the fallback deadline close to expiry before returning credit. */
    ev_timer_stop(app->loop, &session->status_report_timer);
    ev_timer_set(&session->status_report_timer, 1.0, 900.0);
    ev_timer_start(app->loop, &session->status_report_timer);
    bridge.bytes = 0U;
    edge_ws_report_transport_writable(session);
    edge_ws_report_transport_writable(session);
    check_report(session, 8U);
    assert(session->command_clock.valid);
    ev_loop_destroy(app->loop);
    free(app);
}
