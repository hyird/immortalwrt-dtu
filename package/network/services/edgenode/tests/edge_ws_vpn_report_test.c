#undef NDEBUG
#include <assert.h>
#include <time.h>

static unsigned elapsed_ms;
static int fixture_clock_gettime(clockid_t clock, struct timespec *value) {
    if (clock != CLOCK_MONOTONIC)
        return clock_gettime(clock, value);
    value->tv_sec = elapsed_ms / 1000U;
    value->tv_nsec = (long)(elapsed_ms % 1000U) * 1000000L;
    return 0;
}
#define clock_gettime fixture_clock_gettime
#include "../src/edge_ws.c"
#undef clock_gettime

static edge_ws_app *application;
static bool blocked, network_ready, transaction_pending, link_up;
static unsigned collected, delivered[2];
static bool seen_up[2], seen_vpn[2];

bool edge_ws_transport_send(edge_ws_transport *transport, const void *data, size_t size) {
    if (transport == &application->sessions[0].transport && blocked)
        return false;
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    const char *error = NULL;
    assert(edge_protocol_decode(data, size, &incoming, &error));
    assert(incoming.which_payload == iot_edge_v1_Envelope_capability_report_tag);
    const unsigned slot = incoming.platform_id.bytes[0] - 1U;
    assert(slot < 2U && transport == &application->sessions[slot].transport);
    const iot_edge_v1_CapabilityReport *report = &incoming.payload.capability_report;
    assert(report->interfaces_count == 1U && !strcmp(report->interfaces[0].name, "eth0.2"));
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
    ++collected;
    if (!network_ready)
        return false;
    report->interfaces_count = 1U;
    strcpy(report->interfaces[0].name, "eth0.2");
    report->interfaces[0].up = link_up;
    return true;
}
const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition) {
    (void)acquisition;
    return NULL;
}
bool edge_network_pending(void) { return transaction_pending; }
void edge_log_local_fault(const uint8_t platform[16], const uint8_t device[16], unsigned protocol,
                           edge_local_fault fault, unsigned reason) {
    (void)platform; (void)device; (void)protocol; (void)fault; (void)reason;
}
void edge_log_write(const char *level, const char *source, const char *message, const char *detail) {
    (void)level; (void)source; (void)message; (void)detail;
}
static void expect_delivered(unsigned first, unsigned second) {
    assert(delivered[0] == first && delivered[1] == second);
}
int main(void) {
    edge_ws_app *app = calloc(1, sizeof(*app));
    assert(app);
    application = app;
    edge_app_config config = {.platform_count = 2};
    app->config = &config;
    app->loop = ev_loop_new(0);
    assert(app->loop);
    ev_timer_init(&app->capability_timer, capability_report_timer, 0., 0.);
    app->capability_timer.data = app;
    for (size_t i = 0; i < 2; ++i) {
        config.platforms[i].id[0] = (uint8_t)(i + 1);
        edge_ws_session *session = &app->sessions[i];
        session->app = app;
        session->config = &config.platforms[i];
        session->websocket_open = session->enrolled = true;
        queue_capability_report(session, true);
    }
    expect_delivered(0, 0);
    ev_run(app->loop, EVRUN_ONCE);
    expect_delivered(0, 0);
    assert(collected == 1U);
    assert(ev_timer_remaining(app->loop, &app->capability_timer) == 1.);

    /* The initial report must recover even if no further network event arrives. */
    network_ready = true;
    ev_run(app->loop, 0);
    expect_delivered(1, 1);
    assert(collected == 2U && !seen_up[0] && !seen_up[1]);
    ev_run(app->loop, 0);
    assert(collected == 2U); /* no reads while idle */

    transaction_pending = true;
    link_up = true;
    network_inventory_changed(app);
    ev_run(app->loop, 0);
    expect_delivered(1, 1);
    assert(collected == 2U);

    transaction_pending = false;
    blocked = true;
    network_inventory_changed(app);
    ev_run(app->loop, 0);
    expect_delivered(1, 2);
    assert(!seen_up[0] && seen_up[1]);
    const unsigned before_credit = collected;
    ev_run(app->loop, 0);
    assert(collected == before_credit);
    blocked = false;
    capability_transport_writable(&app->sessions[0]);
    ev_run(app->loop, 0);
    expect_delivered(2, 2);
    assert(seen_up[0] && collected == before_credit + 1U);

    /* Events every 100 ms must not extend the last quiet window past 2 s. */
    for (elapsed_ms = 0; elapsed_ms <= 2000U; elapsed_ms += 100U)
        network_inventory_changed(app);
    const double remaining = ev_timer_remaining(app->loop, &app->capability_timer);
    assert(remaining > 0.09 && remaining < 0.11);
    ev_run(app->loop, 0);
    assert(collected == before_credit + 2U);
    expect_delivered(2, 2); /* identical payloads do not send */

    edge_ws_session *first = &app->sessions[0];
    first->vpn_capability_ready = true;
    strcpy(first->vpn_capability.public_key, "platform-key");
    edge_ws_vpn_capability_ready(first);
    ev_run(app->loop, 0);
    expect_delivered(3, 2);
    assert(seen_vpn[0] && !seen_vpn[1]);

    edge_ws_session *second = &app->sessions[1];
    second->enrolled = second->websocket_open = false;
    clear_report_snapshots(second);
    link_up = false;
    network_inventory_changed(app);
    ev_run(app->loop, 0);
    expect_delivered(4, 2);
    second->enrolled = second->websocket_open = true;
    queue_capability_report(second, true);
    ev_run(app->loop, 0);
    expect_delivered(4, 3);
    assert(!seen_up[1]);

    network_ready = false;
    network_inventory_changed(app);
    struct ev_timer *timer = &app->capability_timer;
    const unsigned delays[] = {1, 2, 4, 8, 16, 30, 30};
    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        /* Expire the scheduled one-shot without waiting out the backoff. */
        assert(ev_is_active(timer));
        ev_timer_stop(app->loop, timer);
        ev_invoke(app->loop, timer, EV_TIMER);
        network_inventory_changed(app);
        assert(ev_timer_remaining(app->loop, timer) == delays[i]);
    }
    expect_delivered(4, 3);
    clear_report_snapshots(first);
    assert(ev_is_active(timer));
    clear_report_snapshots(second);
    assert(!ev_is_active(timer));
    network_ready = true;
    queue_capability_report(first, true);
    ev_run(app->loop, 0);
    expect_delivered(5, 3);
    clear_report_snapshots(first);
    ev_loop_destroy(app->loop);
    free(app);
    puts("network capability snapshots wait for readiness and recover on real scheduling events");
}
