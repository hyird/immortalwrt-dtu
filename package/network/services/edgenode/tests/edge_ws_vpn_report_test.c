#undef NDEBUG
#include <assert.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edge_app_internal.h"
#include "edge_ws_reports.h"
#include "edge_ws_system.h"
#include "edge_network.h"
#include "edge_network_internal.h"
#include "edge_capability.h"
#include "log.h"

static unsigned elapsed_ms;
int __real_clock_gettime(clockid_t clock, struct timespec *value);
int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    if (clock != CLOCK_MONOTONIC)
        return __real_clock_gettime(clock, value);
    value->tv_sec = elapsed_ms / 1000U;
    value->tv_nsec = (long)(elapsed_ms % 1000U) * 1000000L;
    return 0;
}

static edge_app *application;
static bool blocked, network_ready, transaction_pending, link_up, stalled;
static pid_t loop_pid;
static unsigned *collected, delivered[2];
static bool seen_up[2], seen_vpn[2];
static int notify_fd;
static bool rollback_ready, job_rejected;
static unsigned applied[2], confirmed[2], restored[2], rejected[2], probes[2];
static uint8_t network_requester = 1;
static const uint8_t change_id[16] = {42};

bool edge_ws_transport_send(edge_ws_transport *transport, const void *data, size_t size) {
    if (transport == &application->sessions[0].transport && blocked)
        return false;
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    const char *error = NULL;
    assert(edge_protocol_decode(data, size, &incoming, &error));
    const unsigned slot = incoming.platform_id.bytes[0] - 1U;
    assert(slot < 2U && transport == &application->sessions[slot].transport);
    if (incoming.which_payload == iot_edge_v1_Envelope_network_config_result_tag) {
        const iot_edge_v1_NetworkConfigResult *result = &incoming.payload.network_config_result;
        assert(result->request_id.size == 16 && !memcmp(result->request_id.bytes, change_id, 16));
        if (result->success && !strcmp(result->message, "network configuration confirmed")) {
            assert(confirmed[slot] < applied[slot]);
            ++confirmed[slot];
        } else if (result->success) {
            ++applied[slot];
        } else if (result->rolled_back)
            ++restored[slot];
        else
            ++rejected[slot];
        edge_protocol_release(&incoming);
        return true;
    }
    if (incoming.which_payload == iot_edge_v1_Envelope_ping_tag) {
        assert(incoming.session_epoch == 2 && incoming.payload.ping.nonce != 0);
        ++probes[slot];
        edge_protocol_release(&incoming);
        return true;
    }
    assert(incoming.which_payload == iot_edge_v1_Envelope_capability_report_tag);
    const iot_edge_v1_CapabilityReport *report = &incoming.payload.capability_report;
    assert(report->interfaces_count == 1U && !strcmp(report->interfaces[0].name, "eth0.2"));
    const iot_edge_v1_Protocol supported[] = {
        iot_edge_v1_Protocol_PROTOCOL_MODBUS, iot_edge_v1_Protocol_PROTOCOL_S7,
        iot_edge_v1_Protocol_PROTOCOL_SL651, iot_edge_v1_Protocol_PROTOCOL_MC,
        iot_edge_v1_Protocol_PROTOCOL_FINS, iot_edge_v1_Protocol_PROTOCOL_DLT645,
        iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO,
    };
    assert(report->supported_protocols_count == sizeof(supported) / sizeof(supported[0]));
    assert(!memcmp(report->supported_protocols, supported, sizeof(supported)));
    ++delivered[slot];
    seen_up[slot] = report->interfaces[0].up;
    seen_vpn[slot] = report->has_vpn;
    if (report->has_vpn)
        assert(!strcmp(report->vpn.public_key, "platform-key"));
    edge_protocol_release(&incoming);
    return true;
}
bool edge_capability_has_terminal(void) { return false; }
bool edge_capability_collect_network(iot_edge_v1_CapabilityReport *report, const char *name) {
    (void)name;
    assert(getpid() != loop_pid);
    if (stalled) {
        pause();
        return false;
    }
    ++*collected;
    report->interfaces_count = 1U;
    strcpy(report->interfaces[0].name, "eth0.2");
    report->interfaces[0].up = link_up;
    /* A late UCI error may leave valid-looking partial data in the reply. */
    return network_ready;
}
const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition) {
    (void)acquisition;
    return NULL;
}
bool edge_network_pending(void) { return transaction_pending; }
bool edge_firmware_active(void) { return false; }
bool edge_ws_vpn_mutating(const edge_app *app) { (void)app; return false; }
void edge_gateway_network_changed(void *context, bool available) {
    assert(context == application && available == application->gateway.network_available);
}
bool edge_network_start(const iot_edge_v1_NetworkConfigRequest *request,
                        const char *protected_name, const uint8_t owner[16],
                        int fd, char *error, size_t error_size) {
    (void)protected_name; (void)error; (void)error_size;
    assert(owner[0] == network_requester && !memcmp(request->request_id.bytes, change_id, 16));
    notify_fd = dup(fd);
    assert(notify_fd >= 0);
    return true;
}
bool edge_network_read_rollback(edge_network_marker *marker, bool *success) {
    if (!rollback_ready)
        return false;
    memcpy(marker->platform_id, application->sessions[0].platform.config->id, 16);
    memcpy(marker->request_id, change_id, 16);
    *success = true;
    return true;
}
bool edge_network_ack_rollback(const edge_network_marker *marker, bool success) {
    assert(rollback_ready && success && !memcmp(marker->request_id, change_id, 16));
    rollback_ready = false;
    return true;
}
void edge_network_check_start(struct ev_loop *loop, struct edge_network_check **slot,
                              const uint8_t owner[16], const uint8_t *confirm_id,
                              edge_network_checked done, void *context) {
    (void)loop;
    assert(!*slot);
    if (transaction_pending && owner[0] == network_requester &&
        (!confirm_id || !memcmp(confirm_id, change_id, sizeof(change_id))))
        done(context, change_id, confirm_id != NULL);
}

void edge_network_check_cancel(struct ev_loop *loop, struct edge_network_check **slot) {
    (void)loop;
    assert(!*slot);
}

void edge_network_guard_notify(void (*changed)(void *), void *context) {
    (void)changed;
    (void)context;
}

void edge_ws_vpn_start(edge_app *app) { (void)app; }
void edge_log_local_fault(const uint8_t platform[16], const uint8_t device[16], unsigned protocol,
                           edge_local_fault fault, unsigned reason) {
    (void)platform; (void)device; (void)protocol; (void)fault; (void)reason;
}
void edge_log_write(const char *level, const char *source, const char *message, const char *detail) {
    (void)level;
    if (!strcmp(source, "task") && !strcmp(message, "network-config"))
        job_rejected = strstr(detail, "state=rejected") != NULL;
}
static void expect_delivered(unsigned first, unsigned second) {
    assert(delivered[0] == first && delivered[1] == second);
}

static void start_collection(edge_app *app) {
    ev_timer *timer = &app->capabilities.timer;
    assert(ev_is_active(timer));
    ev_timer_stop(app->loop, timer);
    ev_invoke(app->loop, timer, EV_TIMER);
    assert(edge_task_active(&app->capabilities.collection));
}

static void finish_collection(edge_app *app) {
    while (edge_task_active(&app->capabilities.collection))
        ev_run(app->loop, EVRUN_ONCE);
}

static void complete_change(edge_app *app, bool activated) {
    const edge_network_job_reply reply = {.activated = activated};
    assert(send(notify_fd, &reply, sizeof(reply), MSG_NOSIGNAL) == sizeof(reply));
    close(notify_fd);
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(!app->network_job);
}

static void network_job_checks(edge_app *app) {
    edge_session *owner = &app->sessions[0];
    iot_edge_v1_NetworkConfigRequest request = iot_edge_v1_NetworkConfigRequest_init_zero;
    request.request_id.size = 16;
    memcpy(request.request_id.bytes, change_id, 16);
    owner->identity.epoch = 1;
    for (unsigned i = 0; i < 2; ++i)
        edge_ws_network_probe_init(&app->sessions[i]);
    edge_ws_handle_network_config(owner, &request);
    const unsigned before = *collected;
    edge_ws_network_inventory_changed(app);
    ev_timer_stop(app->loop, &app->capabilities.timer);
    ev_invoke(app->loop, &app->capabilities.timer, EV_TIMER);
    assert(*collected == before);
    complete_change(app, false);
    assert(rejected[0] == 1 && !rejected[1]);
    ev_run(app->loop, 0);
    assert(*collected == before + 1);

    edge_ws_handle_network_config(owner, &request);
    rollback_ready = true;
    assert(!edge_ws_report_network_rollback(app, NULL) && rollback_ready);
    complete_change(app, false);
    assert(!rollback_ready && restored[0] == 1 && restored[1] == 1);
    assert(rejected[0] == 1 && !rejected[1]);

    /* The watchdog can finish before the worker reply is processed. Neither
     * job completion nor a pending-enrollment heartbeat may drop the result. */
    edge_session *peer = &app->sessions[1];
    edge_ws_handle_network_config(owner, &request);
    owner->identity.enrolled = false;
    peer->websocket_open = false;
    rollback_ready = true;
    job_rejected = false;
    complete_change(app, true);
    assert(job_rejected && rollback_ready);
    assert(!edge_ws_report_network_rollback(app, NULL) && rollback_ready);
    assert(restored[0] == 1 && restored[1] == 1);
    owner->identity.enrolled = true;
    blocked = true;
    (void)edge_ws_report_network_rollback(app, NULL);
    assert(rollback_ready);
    peer->websocket_open = true;
    (void)edge_ws_report_network_rollback(app, NULL);
    assert(rollback_ready && restored[0] == 1 && restored[1] == 2);
    (void)edge_ws_report_network_rollback(app, NULL);
    edge_ws_network_writable(peer);
    assert(rollback_ready && restored[0] == 1 && restored[1] == 2);
    owner->websocket_open = false;
    blocked = false;
    (void)edge_ws_report_network_rollback(app, NULL);
    assert(rollback_ready && restored[0] == 1 && restored[1] == 2);
    owner->websocket_open = true;
    edge_ws_network_writable(owner);
    assert(!rollback_ready && restored[0] == 2 && restored[1] == 2);
    (void)edge_ws_report_network_rollback(app, NULL);
    assert(restored[0] == 2 && restored[1] == 2);

    /* A pending heartbeat can still notify another enrolled platform. */
    owner->identity.enrolled = false;
    rollback_ready = true;
    (void)edge_ws_report_network_rollback(app, NULL);
    assert(!rollback_ready && restored[0] == 2 && restored[1] == 3);
    owner->identity.enrolled = true;

    edge_ws_handle_network_config(owner, &request);
    owner->identity.epoch = 2; /* re-enrolled before pending was visible */
    transaction_pending = true;
    complete_change(app, true);
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(applied[0] == 1 && applied[1] == 1);
    assert(probes[0] == 1 && probes[1] == 0);
    const uint64_t nonce = owner->network_probe.nonce;
    edge_ws_network_pong(peer, nonce);
    edge_ws_network_pong(owner, nonce + 1U);
    assert(applied[0] == 1 && applied[1] == 1);
    edge_ws_network_pong(owner, nonce);
    assert(confirmed[0] == 1 && confirmed[1] == 1 && !owner->network_probe.nonce);
    transaction_pending = false;
    ev_timer_stop(app->loop, &app->capabilities.timer);

    /* B can finish a change while A has no credit. A must receive both
     * phases in order after reenrollment, and B must not get duplicates. */
    network_requester = 2;
    peer->identity.epoch = 2;
    blocked = true;
    edge_ws_handle_network_config(peer, &request);
    transaction_pending = true;
    complete_change(app, true);
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(applied[0] == 1 && applied[1] == 2 && probes[1] == 1);
    edge_ws_network_pong(peer, peer->network_probe.nonce);
    assert(confirmed[0] == 1 && confirmed[1] == 2);
    transaction_pending = false;
    ev_timer_stop(app->loop, &app->capabilities.timer);
    edge_ws_network_disarm(owner);
    owner->identity.enrolled = false;
    blocked = false;
    edge_ws_network_writable(owner);
    assert(applied[0] == 1 && confirmed[0] == 1);
    owner->identity.enrolled = true;
    ++owner->identity.epoch;
    edge_ws_network_writable(owner);
    edge_ws_network_writable(owner);
    edge_ws_network_writable(peer);
    assert(applied[0] == 2 && applied[1] == 2 && confirmed[0] == 2 && confirmed[1] == 2);
    network_requester = 1;

    /* Stopping must release the parent endpoint without reporting failure
     * or taking ownership of the detached worker. */
    edge_ws_handle_network_config(owner, &request);
    assert(app->network_job);
    edge_ws_network_stop(app);
    char byte;
    assert(recv(notify_fd, &byte, sizeof(byte), MSG_DONTWAIT) == 0);
    close(notify_fd);
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(!app->network_job && rejected[0] == 1 && !rejected[1]);

    /* By contrast, a worker exiting before its packet is a real failure. */
    edge_ws_handle_network_config(owner, &request);
    assert(app->network_job);
    close(notify_fd);
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(!app->network_job && rejected[0] == 2 && !rejected[1]);
}

int main(void) {
    edge_app *app = calloc(1, sizeof(*app));
    assert(app);
    application = app;
    app->config.platform_count = 2;
    loop_pid = getpid();
    collected = mmap(NULL, sizeof(*collected), PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(collected != MAP_FAILED);
    app->loop = EV_DEFAULT;
    assert(app->loop);
    edge_ws_reports_init(app);
    for (size_t i = 0; i < 2; ++i) {
        app->config.platforms[i].id[0] = (uint8_t)(i + 1);
        edge_session *session = &app->sessions[i];
        session->app = app;
        session->platform.config = &app->config.platforms[i];
        session->websocket_open = session->identity.enrolled = true;
        edge_ws_queue_capability_report(session, true);
    }
    expect_delivered(0, 0);
    start_collection(app);
    finish_collection(app);
    expect_delivered(0, 0);
    assert(*collected == 1U);
    assert(ev_timer_remaining(app->loop, &app->capabilities.timer) == 1.);

    /* The initial report must recover even if no further network event arrives. */
    network_ready = true;
    ev_run(app->loop, 0);
    expect_delivered(1, 1);
    assert(*collected == 2U && !seen_up[0] && !seen_up[1]);
    ev_run(app->loop, 0);
    assert(*collected == 2U); /* no reads while idle */

    /* A transaction beginning after fork must still suppress the snapshot. */
    link_up = true;
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    transaction_pending = true;
    finish_collection(app);
    edge_ws_network_inventory_changed(app);
    ev_run(app->loop, 0);
    expect_delivered(1, 1);
    assert(*collected == 3U);

    /* Superseded replies must not be sent even when the read succeeded. */
    transaction_pending = false;
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    link_up = false;
    edge_ws_network_inventory_changed(app);
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    expect_delivered(1, 1);
    start_collection(app);
    finish_collection(app);
    assert(*collected == 5U);
    expect_delivered(1, 1);

    blocked = true;
    link_up = true;
    edge_ws_network_inventory_changed(app);
    ev_run(app->loop, 0);
    expect_delivered(1, 2);
    assert(!seen_up[0] && seen_up[1]);
    const unsigned before_credit = *collected;
    ev_run(app->loop, 0);
    assert(*collected == before_credit);
    blocked = false;
    edge_ws_capability_transport_writable(&app->sessions[0]);
    ev_run(app->loop, 0);
    expect_delivered(2, 2);
    assert(seen_up[0] && *collected == before_credit + 1U);

    /* Events every 100 ms must not extend the last quiet window past 2 s. */
    for (elapsed_ms = 0; elapsed_ms <= 2000U; elapsed_ms += 100U)
        edge_ws_network_inventory_changed(app);
    const double remaining = ev_timer_remaining(app->loop, &app->capabilities.timer);
    assert(remaining > 0.09 && remaining < 0.11);
    ev_run(app->loop, 0);
    assert(*collected == before_credit + 2U);
    expect_delivered(2, 2); /* identical payloads do not send */

    /* Session-only updates can share the running read. */
    edge_session *first = &app->sessions[0];
    edge_ws_queue_capability_report(first, false);
    start_collection(app);
    first->reporting.vpn_capability_ready = true;
    strcpy(first->reporting.vpn_capability.public_key, "platform-key");
    edge_ws_vpn_capability_ready(first);
    ev_run(app->loop, 0);
    expect_delivered(3, 2);
    assert(seen_vpn[0] && !seen_vpn[1] && *collected == before_credit + 3U);

    edge_session *second = &app->sessions[1];
    link_up = false;
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    second->identity.enrolled = second->websocket_open = false;
    edge_ws_clear_report_snapshots(second);
    finish_collection(app);
    expect_delivered(4, 2);
    second->identity.enrolled = second->websocket_open = true;
    edge_ws_queue_capability_report(second, true);
    ev_run(app->loop, 0);
    expect_delivered(4, 3);
    assert(!seen_up[1]);

    network_ready = false;
    edge_ws_network_inventory_changed(app);
    struct ev_timer *timer = &app->capabilities.timer;
    const unsigned delays[] = {1, 2, 4, 8, 16, 30, 30};
    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        start_collection(app);
        finish_collection(app);
        edge_ws_network_inventory_changed(app);
        assert(ev_timer_remaining(app->loop, timer) == delays[i]);
    }
    expect_delivered(4, 3);
    edge_ws_clear_report_snapshots(first);
    assert(ev_is_active(timer));
    edge_ws_clear_report_snapshots(second);
    assert(!ev_is_active(timer));
    network_ready = true;
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    finish_collection(app);
    expect_delivered(5, 3);

    /* Bound a stuck read, then recover the forced (identical) report. */
    stalled = true;
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    edge_task *task = &app->capabilities.collection;
    assert(ev_is_active(&task->deadline));
    ev_invoke(app->loop, &task->deadline, EV_TIMER);
    finish_collection(app);
    assert(!edge_task_active(task) && ev_timer_remaining(app->loop, timer) == 1.);
    expect_delivered(5, 3);
    stalled = false;
    start_collection(app);
    finish_collection(app);
    expect_delivered(6, 3);

    /* Every read is invalidated. The force must still beat deduplication
     * on the second successful read, followed by the final link state. */
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    expect_delivered(6, 3);
    start_collection(app);
    link_up = true;
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    expect_delivered(7, 4);
    assert(!seen_up[0] && !seen_up[1]);
    start_collection(app);
    finish_collection(app);
    expect_delivered(8, 5);
    assert(seen_up[0] && seen_up[1] && !ev_is_active(timer));

    /* A pending transaction takes precedence even on the bounded retry. */
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    start_collection(app);
    transaction_pending = true;
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    expect_delivered(8, 5);
    assert(!ev_is_active(timer));
    transaction_pending = false;
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    finish_collection(app);
    expect_delivered(9, 5);

    /* Even a transaction ending before the retry's worker exits must
     * invalidate the read, not the outstanding forced delivery. */
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    edge_ws_network_inventory_changed(app);
    finish_collection(app);
    start_collection(app);
    edge_ws_reports_stop(app);
    assert(!edge_task_active(task) && !ev_is_active(timer));
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    finish_collection(app);
    expect_delivered(10, 5);
    network_job_checks(app);

    /* No callback may outlive the last recipient or the application. */
    stalled = true;
    edge_ws_clear_report_snapshots(second);
    edge_ws_queue_capability_report(first, true);
    start_collection(app);
    edge_ws_clear_report_snapshots(first);
    assert(!edge_task_active(task) && !ev_is_active(timer));
    edge_ws_network_inventory_changed(app);
    start_collection(app);
    edge_ws_reports_stop(app);
    assert(!edge_task_active(task) && !ev_is_active(timer));
    edge_ws_clear_report_snapshots(first);
    edge_ws_clear_report_snapshots(second);
    ev_loop_destroy(app->loop);
    munmap(collected, sizeof(*collected));
    free(app);
    puts("network capability snapshots wait for readiness and recover on real scheduling events");
}
