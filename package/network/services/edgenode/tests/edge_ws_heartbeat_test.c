#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <linux/netlink.h>

#include <stdlib.h>
#include <string.h>
#include "edge_ws_transport_internal.h"
#include "edge_app_internal.h"
#include "edge_ws_reports.h"
#include "edge_ws_handlers.h"
#include "edge_ws_system.h"

static int query_fd;
ssize_t __real_sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
ssize_t __wrap_sendto(int fd, const void *data, size_t size, int flags,
                      const struct sockaddr *dest, socklen_t length) {
    if (dest->sa_family == AF_UNIX)
        return __real_sendto(fd, data, size, flags, dest, length);
    assert(fd == query_fd && dest->sa_family == AF_NETLINK);
    return (ssize_t)size;
}

void edge_ws_firmware_writable(edge_session *session) { (void)session; }
void edge_ws_send_outbox_window(edge_session *session) { (void)session; }
bool edge_ws_report_network_rollback(edge_app *app, const uint8_t *expected_id) {
    (void)app;
    (void)expected_id;
    return false;
}

static edge_session *sampling;
static unsigned refreshes;
bool edge_ws_vpn_sample_pending(const edge_session *session) {
    return sampling == session;
}
bool edge_ws_vpn_request_sample(edge_session *session) {
    if (!session->vpn.enabled)
        return false;
    assert(!sampling);
    sampling = session;
    ++refreshes;
    return true;
}
static void finish_vpn_sample(edge_session *session) {
    assert(sampling == session);
    sampling = NULL;
    session->vpn.traffic.download += 11U;
    edge_ws_vpn_sample_ready(session);
}

bool __wrap_edge_modem_control(const char *port, const iot_edge_v1_ModemControlRequest *request,
                               char *message, size_t capacity) {
    (void)port;
    assert(request->action == iot_edge_v1_ModemControlAction_MODEM_CONTROL_REDIAL);
    if (request->request_id.bytes[0] == 3U)
        raise(SIGSTOP);
    assert(capacity >= sizeof("redial complete"));
    strcpy(message, "redial complete");
    return true;
}

static void check_modem_result(edge_ws_bridge *bridge, uint8_t id, iot_edge_v1_ModemControlState state) {
    edge_ws_packet *packet = bridge->queue.head;
    assert(packet);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_modem_control_result_tag);
    const iot_edge_v1_ModemControlResult *result = &incoming.payload.modem_control_result;
    assert(result->request_id.size == 16U && result->request_id.bytes[0] == id);
    assert(result->state == state);
    if (state == iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED)
        assert(!strcmp(result->message, "redial complete"));
    edge_protocol_release(&incoming);
    bridge->queue.head = packet->next;
    if (!packet->next)
        bridge->queue.tail = NULL;
    --bridge->queue.packets;
    bridge->queue.bytes -= packet->size;
    free(packet);
}

static void verify_modem_backpressure(edge_session *session, edge_ws_bridge *bridge) {
    edge_ws_modem_init(session);
    iot_edge_v1_ModemControlRequest request = iot_edge_v1_ModemControlRequest_init_zero;
    request.action = iot_edge_v1_ModemControlAction_MODEM_CONTROL_REDIAL;
    request.request_id.size = 16U;
    request.request_id.bytes[0] = 1U;
    bridge->queue.bytes = EDGE_WS_QUEUE_LIMIT;
    edge_ws_handle_modem_control(session, &request);
    assert(session->modem.job.pid > 0);
    while (session->modem.job.pid > 0)
        ev_run(bridge->loop, EVRUN_ONCE);
    assert(session->modem.result_pending && !bridge->queue.head);
    bridge->queue.bytes = 0U;
    edge_ws_report_transport_writable(session);
    edge_ws_report_transport_writable(session);
    check_modem_result(bridge, 1U, iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED);
    assert(!bridge->queue.head && !session->modem.result_pending);
    request.request_id.bytes[0] = 2U;
    edge_ws_handle_modem_control(session, &request);
    check_modem_result(bridge, 2U, iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED);
    while (session->modem.job.pid > 0)
        ev_run(bridge->loop, EVRUN_ONCE);
    check_modem_result(bridge, 2U, iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED);
    assert(!bridge->queue.head);

    /* Expire a stopped worker without waiting a real minute. A late SIGCHLD
     * must not fail the next request or duplicate the timed-out result. */
    request.request_id.bytes[0] = 3U;
    edge_ws_handle_modem_control(session, &request);
    check_modem_result(bridge, 3U, iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED);
    ev_timer *timer = &session->modem.job.timer;
    ev_timer_stop(bridge->loop, timer);
    ev_timer_set(timer, 0., 0.);
    ev_timer_start(bridge->loop, timer);
    while (session->modem.job.pid > 0)
        ev_run(bridge->loop, EVRUN_ONCE);
    check_modem_result(bridge, 3U, iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED);
    assert(!strcmp(session->modem.result_message, "modem operation timed out"));
    request.request_id.bytes[0] = 4U;
    edge_ws_handle_modem_control(session, &request);
    check_modem_result(bridge, 4U, iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED);
    while (session->modem.job.pid > 0)
        ev_run(bridge->loop, EVRUN_ONCE);
    check_modem_result(bridge, 4U, iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED);
    assert(!bridge->queue.head);
    edge_ws_modem_stop(session);
}

/* Inspect the actual bounded worker queue before the event loop drains it. */
static void check_report(edge_session *session, uint64_t epoch,
                         uint64_t vpn_id, uint64_t vpn_download) {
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
    assert(report->has_vpn_traffic && report->vpn_traffic.download_bytes == vpn_download);
    assert(report->tcp_traffic.sample_id == 1U && report->vpn_traffic.sample_id == vpn_id);
    assert(report->active_config_version == 42U && session->heartbeat.last_report_ms != 0U);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
}

static void check_initial_report(edge_session *session, uint64_t epoch) {
    check_report(session, epoch, 1U, 19U);
    assert(ev_timer_remaining(session->app->loop, &session->heartbeat.timer) == 900.0);
}

int main(void) {
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    app->config.platform_count = 1U;
    app->config.platforms[0].id[0] = 1U;
    app->loop = ev_default_loop(0);
    assert(app->loop);
    app->traffic.event_fd = app->traffic.query_fd = -1;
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
    edge_ws_heartbeat_init(session);
    edge_ws_start_status_reports(session, 300U, false);
    assert(!bridge.queue.head && ev_timer_remaining(app->loop, &session->heartbeat.timer) == 300.0);

    session->identity.enrolled = true;
    session->identity.node_id[0] = 2U;
    session->identity.epoch = 7U;
    edge_ws_queue_capability_report(session, true);
    edge_ws_start_status_reports(session, 900U, true);
    assert(bridge.queue.head && !session->heartbeat.initial_pending && !refreshes);
    edge_ws_report_transport_writable(session);
    check_initial_report(session, 7U);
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
    check_initial_report(session, 8U);
    assert(session->heartbeat.clock.valid);
    ev_timer_stop(app->loop, &app->capabilities.timer);
    ev_timer_stop(app->loop, &session->heartbeat.timer);
    /* No clock probe or duplicate heartbeat while conntrack is busy.
     * Both a completed dump and a lost multipart reply must release it. */
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair) == 0);
    app->traffic.event_fd = pair[1];
    app->traffic.query_fd = query_fd = pair[0];
    session->vpn.enabled = true;
    for (unsigned pass = 0; pass < 2; ++pass) {
        edge_command_clock_reset(&session->heartbeat.clock);
        edge_ws_start_status_reports(session, 900U, true);
        edge_ws_report_transport_writable(session);
        assert(!bridge.queue.head && !session->heartbeat.clock.pending);
        assert(session->heartbeat.awaiting_traffic && sampling == session);
        assert(edge_ws_send_status_report(session));
        if (!pass) {
            finish_vpn_sample(session);
            edge_ws_report_transport_writable(session);
            assert(!bridge.queue.head && !session->heartbeat.clock.pending);
            struct nlmsghdr done = {.nlmsg_len = sizeof(done), .nlmsg_type = NLMSG_DONE,
                                    .nlmsg_seq = app->traffic.query_sequence};
            assert(send(pair[1], &done, sizeof(done), 0) == sizeof(done));
        }
        while (session->heartbeat.awaiting_traffic)
            ev_run(app->loop, EVRUN_ONCE);
        assert(app->traffic.query_fd == (pass ? -1 : pair[0]));
        if (pass) {
            edge_ws_report_transport_writable(session);
            assert(!bridge.queue.head && !session->heartbeat.clock.pending);
            assert(edge_ws_send_status_report(session));
            finish_vpn_sample(session);
        }
        assert(refreshes == pass + 1U);
        check_initial_report(session, 8U);
        ev_timer_stop(app->loop, &session->heartbeat.timer);
    }
    edge_traffic_close(&app->traffic);
    /* After the old sample is ACKed, a preflash report includes every
     * refresh since that sample, even with no conntrack query available. */
    edge_vpn_ack(&session->vpn, 1U);
    edge_command_clock_reset(&session->heartbeat.clock);
    session->firmware.traffic_reports_left = 1;
    assert(edge_ws_send_status_report(session));
    assert(!bridge.queue.head && !session->heartbeat.clock.pending && sampling == session);
    finish_vpn_sample(session);
    check_report(session, 8U, 2U, 33U);
    verify_modem_backpressure(session, &bridge);
    ev_loop_destroy(app->loop);
    free(app);
}
