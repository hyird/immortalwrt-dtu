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
#include "edge_network.h"
#include "edge_capability.h"

static pid_t loop_pid;
static bool installed, stall_probe, io_enabled;
static edge_external_io_snapshot legacy_io;
static bool di_available;
static unsigned flush_acks;
int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode) {
    if (strcmp(path, "/etc/init.d/dtu-io"))
        return __real_access(path, mode);
    assert(getpid() != loop_pid && mode == X_OK);
    if (stall_probe)
        raise(SIGSTOP);
    return installed ? 0 : -1;
}

bool edge_network_pending(void) { return false; }
void edge_ws_arm_network_probe(edge_session *session) { (void)session; assert(false); }
void edge_ws_network_writable(edge_session *session) { (void)session; }
void edge_ws_firmware_resume(edge_session *session) { assert(session->identity.enrolled); }
void edge_ws_firmware_traffic_ack(edge_session *session) {
    assert(session->firmware.traffic_reports_left);
    --session->firmware.traffic_reports_left;
    ++flush_acks;
}

bool edge_acquisition_set_raw_telemetry(edge_acquisition *acquisition,
                                        const uint8_t id[16], bool enabled) {
    (void)acquisition;
    assert(id[0] == 1U);
    return enabled;
}
bool edge_acquisition_set_external_io(edge_acquisition *acquisition,
                                      const uint8_t id[16], bool enabled) {
    (void)acquisition;
    assert(id[0] == 1U);
    io_enabled = enabled;
    return true;
}
void edge_acquisition_refresh_external_io(edge_acquisition *acquisition) {
    (void)acquisition;
    assert(io_enabled);
    if (legacy_io.supported)
        legacy_io.channels[0].available = di_available;
}
void edge_app_sync_acquisition_io(edge_app *app) {
    assert(io_enabled && app->sessions[0].identity.external_io);
}
const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition) {
    (void)acquisition;
    return legacy_io.supported ? &legacy_io : NULL;
}
bool edge_capability_has_terminal(void) { return false; }
bool edge_capability_collect_network(iot_edge_v1_CapabilityReport *report, const char *name) {
    (void)report;
    (void)name;
    assert(getpid() != loop_pid);
    return true;
}
void edge_acquisition_status_for_platform(edge_acquisition *acquisition, const uint8_t id[16],
                                           iot_edge_v1_DeviceStatusReport *report) {
    (void)acquisition; (void)id; (void)report;
    assert(false);
}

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
    if (stall_probe)
        assert(!report->modem_available && report->signal_csq == 99U);
    else if (session->app->config.modem_status_path[0]) {
        assert(report->modem_available && report->signal_csq == 17U);
        assert(!strcmp(report->iccid, "898600123456D8901234"));
    }
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
}

static void check_initial_report(edge_session *session, uint64_t epoch) {
    check_report(session, epoch, 1U, 19U);
    assert(ev_timer_remaining(session->app->loop, &session->heartbeat.timer) == 900.0);
}

static void open_transport(edge_session *session) {
    assert(!session->websocket_open);
    session->websocket_open = true;
    assert(edge_ws_send_hello(session));
}

static void check_hello(edge_session *session, bool external_io, bool modem) {
    edge_ws_bridge *bridge = session->transport.worker;
    edge_ws_packet *packet = bridge->queue.head;
    assert(packet && !packet->next && session->websocket_open);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_hello_tag);
    assert(incoming.payload.hello.supports_external_io == external_io);
    assert(incoming.payload.hello.supports_external_io_milliamps == external_io);
    assert(incoming.payload.hello.supports_node_io == external_io);
    assert(incoming.payload.hello.modem_available == modem);
    assert(!strcmp(incoming.payload.hello.iccid, modem ? "898600123456D8901234" : ""));
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
}

static void check_legacy_capability(edge_session *session, edge_ws_bridge *bridge) {
    iot_edge_v1_HeartbeatAck ack = iot_edge_v1_HeartbeatAck_init_zero;
    ack.request_capability_report = true;
    edge_ws_handle_heartbeat_ack(session, &ack);
    edge_capability_queue *queue = &session->app->capabilities;
    ev_timer_stop(bridge->loop, &queue->timer);
    ev_invoke(bridge->loop, &queue->timer, EV_TIMER);
    while (edge_task_active(&queue->collection))
        ev_run(bridge->loop, EVRUN_ONCE);
    edge_ws_packet *packet = bridge->queue.head;
    assert(packet && !packet->next);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_capability_report_tag);
    const iot_edge_v1_CapabilityReport *report = &incoming.payload.capability_report;
    assert(report->supports_external_io && report->external_io_channels_count == 1U);
    assert(!strcmp(report->external_io_channels[0].channel, "DI0"));
    assert(report->external_io_channels[0].available == di_available);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
}

static void verify_reconnect(edge_session *session, edge_ws_bridge *bridge) {
    loop_pid = getpid();
    session->websocket_open = false;
    edge_ws_prepare_hello(session, open_transport);
    edge_task *task = session->heartbeat.status;
    assert(task);
    edge_ws_heartbeat_disconnect(session);
    while (edge_task_active(task))
        ev_run(bridge->loop, EVRUN_ONCE);
    assert(!session->websocket_open && !bridge->queue.head);

    char *path = session->app->config.modem_status_path;
    strcpy(path, "/tmp/edgenode-heartbeat-XXXXXX");
    const int fd = mkstemp(path);
    static const char status[] = "available=1\ncsq=17\niccid=898600123456D8901234\n";
    assert(fd >= 0 && write(fd, status, sizeof(status) - 1U) == (ssize_t)(sizeof(status) - 1U));
    close(fd);

    /* No config reload: install, uninstall, then an inaccessible service.
     * An installation change during approval cannot alter the actual offer. */
    for (unsigned i = 0; i < 4; ++i) {
        installed = i != 1;
        const bool external_only = i == 2;
        stall_probe = i == 3;
        const bool expected = installed && !stall_probe;
        edge_command_clock_reset(&session->heartbeat.clock);
        edge_ws_prepare_hello(session, open_transport);
        task = session->heartbeat.status;
        assert(task && edge_task_active(task) && !session->websocket_open && !bridge->queue.head);
        if (stall_probe) {
            /* Withhold SIGCHLD delivery through timeout, reconnect and
             * enrollment: none may depend on the kernel releasing the PID. */
            const pid_t pid = task->child.pid;
            ev_invoke(bridge->loop, &task->deadline, EV_TIMER);
            check_hello(session, false, false);
            edge_ws_heartbeat_disconnect(session);
            session->websocket_open = false;
            edge_ws_prepare_hello(session, open_transport);
            assert(!session->heartbeat.status && edge_task_active(task) && task->child.pid == pid);
        } else {
            while (edge_task_active(task))
                ev_run(bridge->loop, EVRUN_ONCE);
        }
        check_hello(session, expected, !stall_probe);

        installed = !expected;
        iot_edge_v1_HelloAck ack = iot_edge_v1_HelloAck_init_zero;
        ack.negotiated_protocol_version = EDGENODE_PROTOCOL_VERSION;
        ack.assigned_node_id.size = 16;
        ack.assigned_node_id.bytes[0] = 2;
        ack.session_epoch = i + 1U;
        ack.heartbeat_interval_sec = 900U;
        ack.raw_telemetry = ack.external_io = true;
        ack.node_io = !external_only;
        edge_ws_handle_hello_ack(session, &ack);
        assert(session->identity.external_io == expected);
        assert(session->identity.node_io == (expected && ack.node_io));
        assert(io_enabled == expected);
        edge_ws_clear_report_snapshots(session);
        edge_ws_report_transport_writable(session);
        if (stall_probe) {
            assert(edge_task_active(task) && !session->heartbeat.status);
            check_initial_report(session, ack.session_epoch);
            while (edge_task_active(task))
                ev_run(bridge->loop, EVRUN_ONCE);
            assert(!bridge->queue.head && !session->heartbeat.modem_valid);
            stall_probe = false;
            ev_invoke(bridge->loop, &session->heartbeat.timer, EV_TIMER);
            assert(session->heartbeat.status);
            while (session->heartbeat.status)
                ev_run(bridge->loop, EVRUN_ONCE);
            check_report(session, ack.session_epoch, 1U, 19U);
        } else {
            assert(!bridge->queue.head && session->heartbeat.status);
            while (session->heartbeat.status)
                ev_run(bridge->loop, EVRUN_ONCE);
            check_initial_report(session, ack.session_epoch);
        }
        if (external_only) {
            /* No sample points or notifications: the ordinary heartbeat
             * is the only opportunity to refresh the legacy service. */
            di_available = true;
            legacy_io = (edge_external_io_snapshot){
                .supported = true, .count = 1,
                .channels = {{.channel = "DI0", .kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DI,
                              .available = true}},
            };
            check_legacy_capability(session, bridge);
            di_available = false;
            ev_invoke(bridge->loop, &session->heartbeat.timer, EV_TIMER);
            while (session->heartbeat.status)
                ev_run(bridge->loop, EVRUN_ONCE);
            check_report(session, ack.session_epoch, 1U, 19U);
            check_legacy_capability(session, bridge);
            legacy_io.supported = false;
            edge_ws_clear_report_snapshots(session);
        }
        edge_ws_heartbeat_disconnect(session);
        session->websocket_open = session->identity.enrolled = false;
        session->identity.epoch = 0;
    }
    assert(unlink(path) == 0);
    path[0] = '\0';
    edge_command_clock_reset(&session->heartbeat.clock);
    session->websocket_open = true;
}

static void verify_flush(edge_session *session, edge_ws_bridge *bridge) {
    /* After ACK of the old sample the flush must include every intervening
     * refresh. Exhaust credit after sampling starts, before its completion. */
    edge_vpn_ack(&session->vpn, 1U);
    edge_command_clock_reset(&session->heartbeat.clock);
    session->firmware.traffic_reports_left = 1;
    assert(edge_ws_send_status_report(session));
    assert(!bridge->queue.head && !session->heartbeat.clock.pending && sampling == session);
    iot_edge_v1_HeartbeatAck ack = iot_edge_v1_HeartbeatAck_init_zero;
    edge_ws_handle_heartbeat_ack(session, &ack);
    bridge->queue.bytes = EDGE_WS_QUEUE_LIMIT;
    finish_vpn_sample(session);
    assert(!bridge->queue.head && !session->heartbeat.clock.pending);
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(!flush_acks);
    bridge->queue.bytes = 0U;
    edge_ws_report_transport_writable(session);
    edge_ws_report_transport_writable(session);
    assert(!sampling && refreshes == 3U);
    check_report(session, 8U, 2U, 33U);

    /* A delayed response, a partial receipt, and a duplicate must never
     * advance the verifier. Only the enqueued report has this nonce. */
    const uint64_t nonce = session->heartbeat.clock.pending_nonce;
    ack.has_nonce = true;
    ack.nonce = nonce - 1U;
    ack.traffic_sample_id = 1U;
    ack.vpn_traffic_sample_id = 2U;
    edge_ws_handle_heartbeat_ack(session, &ack);
    ack.nonce = nonce;
    ack.vpn_traffic_sample_id = 0U;
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(!flush_acks && session->firmware.traffic_reports_left == 1U);
    ack.vpn_traffic_sample_id = 2U;
    edge_ws_handle_heartbeat_ack(session, &ack);
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(flush_acks == 1U && !session->firmware.traffic_reports_left);

    /* A failed immediate enqueue also waits for writable. With no remaining
     * counters an unsolicited ACK cannot act as the empty report's receipt. */
    session->vpn.enabled = false;
    session->firmware.traffic_reports_left = 1;
    bridge->queue.bytes = EDGE_WS_QUEUE_LIMIT;
    assert(!edge_ws_send_status_report(session));
    bridge->queue.bytes = 0U;
    edge_ws_report_transport_writable(session);
    edge_ws_packet *packet = bridge->queue.head;
    assert(packet && !packet->next);
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_heartbeat_tag);
    assert(!incoming.payload.heartbeat.has_tcp_traffic && !incoming.payload.heartbeat.has_vpn_traffic);
    ack = (iot_edge_v1_HeartbeatAck)iot_edge_v1_HeartbeatAck_init_zero;
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(flush_acks == 1U);
    ack.has_nonce = true;
    ack.nonce = incoming.payload.heartbeat.nonce;
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(flush_acks == 2U);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};

    /* Legacy ACKs without a nonce still identify a nonempty sample. */
    session->app->traffic.windows[0].upload += 1U;
    session->firmware.traffic_reports_left = 1;
    assert(edge_ws_send_status_report(session));
    packet = bridge->queue.head;
    assert(packet && !packet->next);
    assert(edge_protocol_decode(packet->bytes, packet->size, &incoming, NULL));
    ack = (iot_edge_v1_HeartbeatAck)iot_edge_v1_HeartbeatAck_init_zero;
    ack.traffic_sample_id = incoming.payload.heartbeat.tcp_traffic.sample_id;
    assert(ack.traffic_sample_id == 2U);
    edge_ws_handle_heartbeat_ack(session, &ack);
    assert(flush_acks == 3U);
    edge_protocol_release(&incoming);
    free(packet);
    bridge->queue = (edge_ws_queue){0};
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
    edge_ws_reports_init(app);
    edge_ws_heartbeat_init(session);
    verify_reconnect(session, &bridge);
    edge_ws_start_status_reports(session, 300U, false);
    assert(!bridge.queue.head && ev_timer_remaining(app->loop, &session->heartbeat.timer) == 300.0);

    /* Approval on the pending socket must not wait for either report timer. */
    iot_edge_v1_HelloAck approval = iot_edge_v1_HelloAck_init_zero;
    approval.negotiated_protocol_version = EDGENODE_PROTOCOL_VERSION;
    approval.assigned_node_id.size = 16U;
    approval.assigned_node_id.bytes[0] = 3U;
    approval.session_epoch = 7U;
    approval.heartbeat_interval_sec = 900U;
    approval.raw_telemetry = true;
    edge_ws_handle_hello_ack(session, &approval);
    assert(session->identity.enrolled &&
           !memcmp(session->identity.node_id, approval.assigned_node_id.bytes, 16U));
    assert(bridge.queue.head && !session->heartbeat.initial_pending && !refreshes);
    edge_ws_report_transport_writable(session);
    check_initial_report(session, approval.session_epoch);
    edge_ws_handle_hello_ack(session, &approval);
    assert(!bridge.queue.head && !session->heartbeat.initial_pending);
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
    verify_flush(session, &bridge);
    verify_modem_backpressure(session, &bridge);
    ev_loop_destroy(app->loop);
    free(app);
}
