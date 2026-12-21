#include "edge_ws_internal.h"
#include "edge_ws_system.h"
#include "edge_ws_reports.h"
#include "edge_network.h"
#include "edge_util.h"
#include "log.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct edge_ws_network_job {
    edge_session *session;
    ev_io io;
    uint8_t request_id[16];
};

static void edge_ws_send_network_result(edge_session *session,
                                 const uint8_t request_id[16], bool success,
                                 bool rolled_back, const char *message) {
    if (!success || rolled_back)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK_CONFIG,
                             rolled_back ? 2U : 1U);
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_network_config_result_tag;
    edge_protocol_set_bytes(&output->payload.network_config_result.request_id,
                            sizeof(output->payload.network_config_result.request_id.bytes),
                            request_id, 16U);
    output->payload.network_config_result.success = success;
    output->payload.network_config_result.rolled_back = rolled_back;
    edge_copy_text(output->payload.network_config_result.message,
              sizeof(output->payload.network_config_result.message), message);
    edge_ws_send_envelope(session, output);
}

static void edge_ws_broadcast_network_result(edge_app *app,
                                      const uint8_t request_id[16], bool success,
                                      bool rolled_back, const char *message) {
    for (size_t index = 0U; index < app->config->platform_count; ++index) {
        edge_session *session = &app->sessions[index];
        if (session->websocket_open && session->enrolled)
            edge_ws_send_network_result(session, request_id, success, rolled_back, message);
    }
}

void edge_ws_arm_network_probe(edge_session *session) {
    session->network_probe.nonce = 0U;
    ev_timer_stop(session->app->loop, &session->network_probe.timer);
    ev_timer_set(&session->network_probe.timer, 0., 1.);
    ev_timer_start(session->app->loop, &session->network_probe.timer);
}

void edge_ws_network_pong(edge_session *session, uint64_t nonce) {
    if (!nonce || nonce != session->network_probe.nonce)
        return;
    const uint8_t *request_id = session->network_probe.request_id;
    if (!edge_network_confirm(session->platform.config->id, request_id))
        return;
    session->network_probe.nonce = 0U;
    ev_timer_stop(session->app->loop, &session->network_probe.timer);
    edge_ws_broadcast_network_result(session->app, request_id, true, false,
                                     "network configuration confirmed");
    edge_ws_network_inventory_changed(session->app);
}

bool edge_ws_report_network_rollback(edge_app *app, const uint8_t *expected_id) {
    /* The completion handler owns the outcome until it can correlate the ID. */
    if (app->network_job)
        return false;
    uint8_t owner_platform_id[16];
    uint8_t request_id[16];
    bool restored;
    if (!edge_network_take_rollback(owner_platform_id, request_id, &restored))
        return false;
    (void)owner_platform_id;
    edge_ws_broadcast_network_result(app, request_id, false, restored,
        restored ? "network configuration rolled back"
                 : "network rollback failed; backup retained for recovery");
    edge_ws_network_inventory_changed(app);
    return expected_id != NULL && memcmp(expected_id, request_id, sizeof(request_id)) == 0;
}

static void network_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_session *session = timer->data;
    if (!session->websocket_open || !session->enrolled) {
        session->network_probe.nonce = 0U;
        ev_timer_stop(loop, timer);
        return;
    }
    if (!edge_network_pending()) {
        session->network_probe.nonce = 0U;
        ev_timer_stop(loop, timer);
        (void)edge_ws_report_network_rollback(session->app, NULL);
        return;
    }
    uint8_t request_id[16];
    if (!edge_network_probe_ready(session->platform.config->id, request_id))
        return;
    iot_edge_v1_Envelope *envelope = &session->app->envelope;
    if (!edge_ws_init_envelope(session, envelope))
        return;
    envelope->which_payload = iot_edge_v1_Envelope_ping_tag;
    if (session->network_probe.nonce == 0U ||
        memcmp(session->network_probe.request_id, request_id, sizeof(request_id)) != 0) {
        session->network_probe.nonce = session->sequence;
        memcpy(session->network_probe.request_id, request_id, sizeof(request_id));
    }
    envelope->payload.ping.nonce = session->network_probe.nonce;
    (void)edge_ws_send_envelope(session, envelope);
}

void edge_ws_network_probe_init(edge_session *session) {
    ev_timer_init(&session->network_probe.timer, network_timer, 0., 1.);
    session->network_probe.timer.data = session;
}

static void finish_network_job(edge_ws_network_job *job, const edge_network_job_reply *reply) {
    edge_session *session = job->session;
    edge_app *app = session->app;
    app->network_job = NULL;
    const bool connected = session->websocket_open && session->enrolled;
    const bool rolled_back = edge_ws_report_network_rollback(app, job->request_id);
    const bool success = reply->activated && !rolled_back;
    const char *message = success ? "network configuration saved locally and is being applied" :
                          reply->message[0] ? reply->message : "network configuration failed";
    if (success || rolled_back)
        edge_gateway_network_changed(app, app->gateway.network_available);
    if (success) {
        edge_ws_broadcast_network_result(app, job->request_id, true, false, message);
        /* A reconnect during preparation changes the epoch, not the owner. */
        if (connected)
            edge_ws_arm_network_probe(session);
    } else if (!rolled_back && connected) {
        edge_ws_send_network_result(session, job->request_id, false, false, message);
    }
    edge_ws_log_uuid_task(session, "network-config", job->request_id,
                          success ? "accepted" : "rejected", message);
    /* A failed preparation can leave no future pending-file event. */
    if (!success)
        for (size_t i = 0; i < app->config->platform_count; ++i)
            if (app->sessions[i].capability_state != EDGE_CAPABILITY_IDLE)
                edge_ws_queue_capability_report(&app->sessions[i], false);
    free(job);
}

static void network_job_io_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)events;
    edge_network_job_reply reply;
    const ssize_t count = recv(watcher->fd, &reply, sizeof(reply), 0);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return;
    if (count != (ssize_t)sizeof(reply))
        reply = (edge_network_job_reply){.message = "network configuration worker exited"};
    ev_io_stop(loop, watcher);
    close(watcher->fd);
    finish_network_job(watcher->data, &reply);
}

void edge_ws_handle_network_config(edge_session *session,
                                   const iot_edge_v1_NetworkConfigRequest *request) {
    edge_app *app = session->app;
    uint8_t request_id[16] = {0};
    if (request->request_id.size == 16U)
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    const char *conflict = edge_ws_mutation_error(app, true);
    if (conflict) {
        edge_copy_text(message, sizeof(message), conflict);
        goto rejected;
    }

    /* Consume a previous outcome before reserving the next transaction. */
    (void)edge_ws_report_network_rollback(app, NULL);
    edge_ws_network_job *job = calloc(1U, sizeof(*job));
    int sockets[2];
    if (!job || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) != 0) {
        free(job);
        edge_copy_text(message, sizeof(message), "cannot start network configuration worker");
        goto rejected;
    }
    const bool started = edge_network_start(request, app->config->wan_interface,
                                            session->platform.config->id, sockets[1], message, sizeof(message));
    close(sockets[1]);
    if (!started) {
        close(sockets[0]);
        free(job);
        goto rejected;
    }
    /* Sessions survive reconnects; app shutdown cancels this watcher first. */
    job->session = session;
    memcpy(job->request_id, request_id, sizeof(job->request_id));
    ev_io_init(&job->io, network_job_io_cb, sockets[0], EV_READ);
    job->io.data = job;
    ev_io_start(app->loop, &job->io);
    app->network_job = job;
    return;

rejected:
    edge_ws_send_network_result(session, request_id, false, false, message);
    edge_ws_log_uuid_task(session, "network-config", request_id, "rejected", message);
}

void edge_ws_network_stop(edge_app *app) {
    edge_ws_network_job *job = app->network_job;
    if (!job)
        return;
    /* The detached owner retains the pending lock and the rollback deadline. */
    ev_io_stop(app->loop, &job->io);
    close(job->io.fd);
    app->network_job = NULL;
    free(job);
}
