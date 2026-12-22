#include "edge_app_services.h"
#include "edge_async_job.h"
#include "edge_ws_system.h"
#include "edge_ws_reports.h"
#include "edge_network.h"
#include "edge_network_internal.h"
#include "edge_util.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct edge_ws_network_job {
    edge_session *session;
    ev_io io;
    uint8_t request_id[16];
};

static bool edge_ws_send_network_result(edge_session *session,
                                        const uint8_t request_id[16], bool success,
                                        bool rolled_back, const char *message) {
    if (!success || rolled_back)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_NETWORK_CONFIG,
                             rolled_back ? 2U : 1U);
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_network_config_result_tag);
    if (!output)
        return false;
    edge_protocol_set_id(&output->payload.network_config_result.request_id, request_id);
    output->payload.network_config_result.success = success;
    output->payload.network_config_result.rolled_back = rolled_back;
    edge_copy_text(output->payload.network_config_result.message,
              sizeof(output->payload.network_config_result.message), message);
    return edge_ws_send_envelope(session, output);
}

static bool edge_ws_broadcast_network_result(edge_app *app,
                                             const uint8_t request_id[16], bool success,
                                             bool rolled_back, const char *message) {
    bool queued = false;
    for (size_t index = 0U; index < edge_app_settings(app)->platform_count; ++index) {
        edge_session *session = &edge_app_sessions(app)[index];
        if (session->websocket_open && session->identity.enrolled)
            queued |= edge_ws_send_network_result(session, request_id, success, rolled_back, message);
    }
    return queued;
}

void edge_ws_network_disarm(edge_session *session) {
    session->network_probe.nonce = 0U;
    ev_timer_stop(edge_ws_loop(session), &session->network_probe.timer);
    edge_network_check_cancel(edge_ws_loop(session), &session->network_probe.check);
}

void edge_ws_arm_network_probe(edge_session *session) {
    edge_ws_network_disarm(session);
    edge_timer_once(edge_ws_loop(session), &session->network_probe.timer, 0.);
}

static void network_checked(void *context, const uint8_t *request_id, bool confirmed) {
    edge_session *session = context;
    if (request_id && confirmed) {
        edge_ws_network_disarm(session);
        edge_ws_broadcast_network_result(session->app, request_id, true, false,
                                         "network configuration confirmed");
        edge_ws_network_inventory_changed(session->app);
        return;
    }
    /* Retransmit a protocol ping after one second, or retry a failed
     * lookup. A pending reload or missing lease waits for a change event. */
    edge_timer_once(edge_ws_loop(session), &session->network_probe.timer, 1.);
    if (!request_id)
        return;
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_ping_tag);
    if (!envelope)
        return;
    if (!session->network_probe.nonce ||
        memcmp(session->network_probe.request_id, request_id, 16U) != 0) {
        session->network_probe.nonce = session->sequence;
        memcpy(session->network_probe.request_id, request_id, 16U);
    }
    envelope->payload.ping.nonce = session->network_probe.nonce;
    (void)edge_ws_send_envelope(session, envelope);
}

void edge_ws_network_pong(edge_session *session, uint64_t nonce) {
    if (!nonce || nonce != session->network_probe.nonce)
        return;
    /* The lease must still be valid at pong, not merely at ping. */
    edge_ws_network_disarm(session);
    edge_network_check_start(edge_ws_loop(session), &session->network_probe.check,
        session->platform.config->id, session->network_probe.request_id, network_checked, session);
}

bool edge_ws_report_network_rollback(edge_app *app, const uint8_t *expected_id) {
    /* The completion handler owns the outcome until it can correlate the ID. */
    if (edge_app_network_job(app))
        return false;
    edge_network_marker marker;
    bool restored;
    if (!edge_network_read_rollback(&marker, &restored))
        return false;
    if (edge_ws_broadcast_network_result(app, marker.request_id, false, restored,
            restored ? "network configuration rolled back"
                     : "network rollback failed; backup retained for recovery")) {
        (void)edge_network_ack_rollback(&marker, restored);
        edge_ws_network_inventory_changed(app);
    }
    /* A matching rollback supersedes the worker reply even while offline. */
    return expected_id && !memcmp(expected_id, marker.request_id, sizeof(marker.request_id));
}

static void network_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_session *session = timer->data;
    if (!session->websocket_open || !session->identity.enrolled)
        return;
    edge_network_check_start(loop, &session->network_probe.check, session->platform.config->id,
                             NULL, network_checked, session);
}

void edge_ws_network_probe_init(edge_session *session) {
    ev_timer_init(&session->network_probe.timer, network_timer, 0., 0.);
    session->network_probe.timer.data = session;
}

static void transaction_changed(void *context) {
    edge_app *app = context;
    const bool pending = edge_network_pending();
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i) {
        edge_session *session = &edge_app_sessions(app)[i];
        if (!pending)
            edge_ws_network_disarm(session);
        else if (session->websocket_open && session->identity.enrolled &&
                 !ev_is_active(&session->network_probe.timer))
            edge_timer_once(edge_app_loop(app), &session->network_probe.timer, 0.);
    }
    if (!pending)
        (void)edge_ws_report_network_rollback(app, NULL);
}

void edge_ws_network_start(edge_app *app) {
    edge_network_guard_notify(transaction_changed, app);
}

void edge_ws_network_changed(void *context) {
    edge_ws_network_inventory_changed(context);
    if (edge_network_pending())
        transaction_changed(context);
}

static void finish_network_job(edge_ws_network_job *job, const edge_network_job_reply *reply) {
    edge_session *session = job->session;
    edge_app *app = session->app;
    edge_app_set_network_job(app, NULL);
    if (edge_app_vpn_worker(app))
        edge_ws_vpn_start(app);
    const bool connected = session->websocket_open && session->identity.enrolled;
    const bool rolled_back = edge_ws_report_network_rollback(app, job->request_id);
    const bool success = reply->activated && !rolled_back;
    const char *message = success ? "network configuration saved locally and is being applied" :
                          reply->message[0] ? reply->message : "network configuration failed";
    if (success || rolled_back)
        edge_app_refresh_gateway(app);
    if (success) {
        edge_ws_broadcast_network_result(app, job->request_id, true, false, message);
        /* A reconnect during preparation changes the epoch, not the owner. */
        if (connected)
            edge_ws_arm_network_probe(session);
    } else if (!rolled_back && connected) {
        edge_ws_send_network_result(session, job->request_id, false, false, message);
    }
    edge_ws_log_uuid_task(session, "network-config", job->request_id,
                          success ? EDGE_TASK_ACCEPTED : EDGE_TASK_REJECTED, message);
    /* A failed preparation can leave no future pending-file event. */
    if (!success)
        for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i)
            if (edge_app_sessions(app)[i].reporting.state != EDGE_CAPABILITY_IDLE)
                edge_ws_queue_capability_report(&edge_app_sessions(app)[i], false);
    free(job);
}

static void network_job_io_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)events;
    edge_network_job_reply reply;
    if (!edge_job_read_reply(loop, watcher, &reply, sizeof(reply), false)) {
        if (watcher->fd >= 0)
            return;
        reply = (edge_network_job_reply){.message = "network configuration worker exited"};
    }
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
    edge_ws_network_job *job = malloc(sizeof(*job));
    if (job)
        ev_io_init(&job->io, network_job_io_cb, -1, EV_READ);
    int worker_fd;
    if (!job || (worker_fd = edge_job_open_channel(&job->io)) < 0) {
        free(job);
        edge_copy_text(message, sizeof(message), "cannot start network configuration worker");
        goto rejected;
    }
    const bool started = edge_network_start(request, edge_app_settings(app)->wan_interface,
                                            session->platform.config->id, worker_fd,
                                            message, sizeof(message));
    close(worker_fd);
    if (!started) {
        edge_job_close_channel(edge_app_loop(app), &job->io);
        free(job);
        goto rejected;
    }
    /* Sessions survive reconnects; app shutdown cancels this watcher first. */
    job->session = session;
    memcpy(job->request_id, request_id, sizeof(job->request_id));
    job->io.data = job;
    ev_io_start(edge_app_loop(app), &job->io);
    edge_app_set_network_job(app, job);
    return;

rejected:
    edge_ws_send_network_result(session, request_id, false, false, message);
    edge_ws_log_uuid_task(session, "network-config", request_id, EDGE_TASK_REJECTED, message);
}

void edge_ws_network_stop(edge_app *app) {
    edge_network_guard_notify(NULL, NULL);
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i)
        edge_ws_network_disarm(&edge_app_sessions(app)[i]);
    edge_ws_network_job *job = edge_app_network_job(app);
    if (!job)
        return;
    /* The detached owner retains the pending lock and the rollback deadline. */
    edge_job_close_channel(edge_app_loop(app), &job->io);
    edge_app_set_network_job(app, NULL);
    free(job);
}
