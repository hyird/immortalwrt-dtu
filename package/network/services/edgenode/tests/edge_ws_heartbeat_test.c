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
    edge_ws_packet *packet = bridge->queue.head;
    assert(packet && !packet->next && bridge->queue.packets == 1U);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_heartbeat_tag);
    assert(incoming.session_epoch == epoch && incoming.node_id.size == 16U);
    assert(!memcmp(incoming.node_id.bytes, session->identity.node_id, 16U));
    const iot_edge_v1_Heartbeat *report = &incoming.payload.heartbeat;
    assert(report->has_nonce && report->nonce != 0U);
    assert(session->heartbeat.clock.pending && session->heartbeat.clock.pending_nonce == report->nonce);
    assert(report->has_tcp_traffic && report->tcp_traffic.upload_bytes == 37U);
    assert(report->has_vpn_traffic && report->vpn_traffic.download_bytes == 19U);
    assert(report->tcp_traffic.sample_id == 1U && report->vpn_traffic.sample_id == 1U);
    assert(report->active_config_version == 42U && session->heartbeat.last_report_ms != 0U);
    assert(ev_timer_remaining(session->app->loop, &session->heartbeat.timer) == 900.0);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
}

int main(void) {
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    app->config.platform_count = 1U;
    app->config.platforms[0].id[0] = 1U;
    app->loop = ev_loop_new(0);
    assert(app->loop);
    app->traffic.query_fd = -1;
    app->traffic.platform_count = 1U;
    app->traffic.windows[0].upload = 37U;
    edge_session *session = &app->sessions[0];
    session->app = app;
    session->platform.config = &app->config.platforms[0];
    session->websocket_open = true;
    session->vpn.traffic.download = 19U;
    session->platform.spool.active_config.revision = 42U;
    edge_ws_bridge bridge = {.loop = app->loop, .polling = true, .connected = true,
                             .limit = EDGE_WS_IPC_MESSAGE_LIMIT};
    session->transport.worker = &bridge;
    edge_ws_start_status_reports(session, 300U, false);
    assert(!bridge.queue.head && ev_timer_remaining(app->loop, &session->heartbeat.timer) == 300.0);

    session->identity.enrolled = true;
    session->identity.node_id[0] = 2U;
    session->identity.epoch = 7U;
    edge_ws_queue_capability_report(session, true);
    edge_ws_start_status_reports(session, 900U, true);
    edge_ws_report_transport_writable(session);
    check_report(session, 7U);
    assert(session->reporting.state == EDGE_CAPABILITY_PENDING &&
           session->reporting.force && ev_is_active(&app->capabilities.timer));

    /* Reconnect with an unacknowledged sample and all worker credit in use. */
    session->identity.epoch = 8U;
    session->heartbeat.last_report_ms = 0U;
    edge_command_clock_reset(&session->heartbeat.clock);
    assert(edge_command_clock_accept_hello(&session->heartbeat.clock, 1700000000000LL, 1U, 2U));
    bridge.queue.bytes = EDGE_WS_QUEUE_LIMIT;
    edge_ws_start_status_reports(session, 900U, true);
    assert(!bridge.queue.head && session->heartbeat.last_report_ms == 0U);
    assert(session->heartbeat.clock.valid && !session->heartbeat.clock.pending);
    assert(ev_is_active(&session->heartbeat.timer));
    /* Move the fallback deadline close to expiry before returning credit. */
    ev_timer_stop(app->loop, &session->heartbeat.timer);
    ev_timer_set(&session->heartbeat.timer, 1.0, 900.0);
    ev_timer_start(app->loop, &session->heartbeat.timer);
    bridge.queue.bytes = 0U;
    edge_ws_report_transport_writable(session);
    edge_ws_report_transport_writable(session);
    check_report(session, 8U);
    assert(session->heartbeat.clock.valid);
    ev_loop_destroy(app->loop);
    free(app);
}
