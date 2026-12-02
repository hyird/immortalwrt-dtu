#undef NDEBUG
#include <assert.h>
#include "../src/edge_ws.c"

static edge_ws_app *application;
static bool blocked, delivered, other_delivered;

bool edge_ws_transport_send(edge_ws_transport *transport, const void *data, size_t size) {
    if (transport == &application->sessions[0].transport && blocked)
        return false;
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    const char *error = NULL;
    assert(edge_protocol_decode(data, size, &incoming, &error));
    assert(incoming.which_payload == iot_edge_v1_Envelope_capability_report_tag);
    if (incoming.payload.capability_report.has_vpn) {
        assert(!strcmp(incoming.payload.capability_report.vpn.public_key, "platform-key"));
        if (incoming.platform_id.bytes[0] == 1) {
            delivered = true;
            ev_break(application->loop, EVBREAK_ALL);
        } else {
            assert(incoming.platform_id.bytes[0] == 2);
            other_delivered = true;
        }
    }
    edge_protocol_release(&incoming);
    return true;
}
bool edge_capability_has_terminal(void) { return false; }
bool edge_capability_collect_network(iot_edge_v1_CapabilityReport *report, const char *name) {
    (void)report; (void)name;
    return true;
}
const edge_external_io_snapshot *edge_acquisition_io_capability(const edge_acquisition *acquisition) {
    (void)acquisition;
    return NULL;
}
void edge_ws_vpn_start(edge_ws_app *app) { (void)app; }
void edge_terminal_reap(void) {}
bool edge_status_write(const edge_status_snapshot *snapshot) { (void)snapshot; return true; }
void edge_process_report_progress(void) {}
void edge_log_local_fault(const uint8_t platform[16], const uint8_t device[16], unsigned protocol,
                           edge_local_fault fault, unsigned reason) {
    (void)platform; (void)device; (void)protocol; (void)fault; (void)reason;
}
void edge_log_write(const char *level, const char *source, const char *message, const char *detail) {
    (void)level; (void)source; (void)message; (void)detail;
}
static void release_backpressure(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop; (void)timer; (void)events;
    blocked = false;
}
static void timeout(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)timer; (void)events;
    ev_break(loop, EVBREAK_ALL);
}
int main(void) {
    edge_ws_app *app = calloc(1, sizeof(*app));
    assert(app);
    application = app;
    edge_app_config config = {.platform_count = 2};
    app->config = &config;
    app->loop = ev_default_loop(0);
    for (size_t i = 0; i < 2; ++i) {
        config.platforms[i].id[0] = (uint8_t)(i + 1);
        edge_ws_session *session = &app->sessions[i];
        session->app = app;
        session->config = &config.platforms[i];
        session->websocket_open = session->enrolled = true;
        assert(send_capability_report(session, true));
        session->vpn_capability_ready = session->vpn_capability_pending = true;
        session->vpn_capability.supports_vpn = true;
        strcpy(session->vpn_capability.public_key, "platform-key");
    }
    blocked = true;
    edge_ws_vpn_capability_ready(&app->sessions[0]);
    assert(app->sessions[0].vpn_capability_pending && !delivered);
    edge_ws_vpn_capability_ready(&app->sessions[1]);
    assert(other_delivered && !app->sessions[1].vpn_capability_pending);
    ev_timer release, limit;
    ev_timer_init(&release, release_backpressure, .05, 0);
    ev_timer_init(&limit, timeout, 1, 0);
    ev_timer_init(&app->status_timer, status_timer, .01, .01);
    ev_timer_start(app->loop, &release);
    ev_timer_start(app->loop, &limit);
    ev_timer_start(app->loop, &app->status_timer);
    ev_run(app->loop, 0);
    assert(delivered && !app->sessions[0].vpn_capability_pending);
    ev_timer_stop(app->loop, &release);
    ev_timer_stop(app->loop, &limit);
    ev_timer_stop(app->loop, &app->status_timer);
    for (size_t i = 0; i < 2; ++i)
        clear_report_snapshots(&app->sessions[i]);
    ev_loop_destroy(app->loop);
    free(app);
    puts("capability report survives platform backpressure and retries from the real status timer");
}
