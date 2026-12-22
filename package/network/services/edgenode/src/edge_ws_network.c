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

static const char saved_message[] = "network configuration saved locally and is being applied";
static const char confirmed_message[] = "network configuration confirmed";

static bool connected(const edge_session *session) {
    return session->websocket_open && session->identity.enrolled;
}

static void flush_results(edge_session *session) {
    if (!connected(session))
        return;
    edge_ws_network_delivery *delivery = &session->network_delivery;
    while (delivery->count) {
        edge_ws_network_result *result = &delivery->results[delivery->head];
        if (result->applying_pending) {
            if (!edge_ws_send_network_result(session, result->request_id, true, false, saved_message))
                return;
            result->applying_pending = false;
        }
        if (result == delivery->active)
            return;
        const char *message = result->confirmed ? confirmed_message :
            result->rolled_back ? "network configuration rolled back" :
                                  "network rollback failed; backup retained for recovery";
        if (!edge_ws_send_network_result(session, result->request_id, result->confirmed,
                                         result->rolled_back, message))
            return;
        delivery->head = (delivery->head + 1U) % EDGE_WS_NETWORK_RESULTS;
        --delivery->count;
    }
}

enum network_phase { APPLYING, CONFIRMED, ROLLED_BACK, ROLLBACK_FAILED };

static bool record_result(edge_session *session, const uint8_t id[16],
                          const uint8_t *owner, enum network_phase phase) {
    edge_ws_network_delivery *delivery = &session->network_delivery;
    edge_ws_network_result *result = delivery->active;
    if (result && !memcmp(result->request_id, id, 16U)) {
        /* A participant keeps its reserved slot across disconnects. */
        delivery->active = NULL;
    } else {
        if (!connected(session) && memcmp(owner, session->platform.config->id, 16U))
            return false;
        if (delivery->count == EDGE_WS_NETWORK_RESULTS)
            flush_results(session);
        if (delivery->count == EDGE_WS_NETWORK_RESULTS) {
            /* Never evict an earlier outcome or promise an applying phase
             * without room for its terminal result. Only this observer lags. */
            edge_ws_log_uuid_task(session, "network-report", id, EDGE_TASK_REJECTED,
                                  "network report queue full");
            return false;
        }
        const unsigned tail = (delivery->head + delivery->count) % EDGE_WS_NETWORK_RESULTS;
        result = &delivery->results[tail];
        memcpy(result->request_id, id, 16U);
        result->applying_pending = phase == APPLYING;
        ++delivery->count;
    }
    if (phase == APPLYING)
        delivery->active = result;
    result->confirmed = phase == CONFIRMED;
    result->rolled_back = phase == ROLLED_BACK;
    flush_results(session);
    return true;
}

static void broadcast_success(edge_session *owner, const uint8_t id[16], enum network_phase phase) {
    edge_app *app = owner->app;
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i)
        record_result(&edge_app_sessions(app)[i], id, owner->platform.config->id, phase);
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
        broadcast_success(session, request_id, CONFIRMED);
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

static bool report_rollback(edge_app *app, const uint8_t *expected_id, bool replacing) {
    /* The completion handler owns the outcome until it can correlate the ID. */
    if (edge_app_network_job(app))
        return false;
    edge_network_marker marker;
    bool restored;
    if (!edge_network_read_rollback(&marker, &restored))
        return false;
    /* The watchdog serializes markers. Transfer this outcome once per
     * recipient, even if unlink fails or nobody has transport credit yet. */
    bool known = false, recorded = false, sent = false;
    const size_t count = edge_app_settings(app)->platform_count;
    for (size_t i = 0; i < count; ++i) {
        edge_session *session = &edge_app_sessions(app)[i];
        edge_ws_network_delivery *delivery = &session->network_delivery;
        known |= delivery->rollback_recorded;
        if (!delivery->rollback_recorded)
            delivery->rollback_recorded = record_result(session, marker.request_id,
                marker.platform_id, restored ? ROLLED_BACK : ROLLBACK_FAILED);
        else
            flush_results(session);
        recorded |= delivery->rollback_recorded;
        sent |= delivery->rollback_recorded && !delivery->count;
    }
    if (!known && recorded)
        edge_ws_network_inventory_changed(app);
    /* Keep the watchdog copy while everyone is offline. Once one recipient
     * accepts it, or before the next change, replay belongs to the sessions.
     * Failed recovery still leaves the independent backup interlock intact. */
    if ((sent || (replacing && recorded)) && edge_network_ack_rollback(&marker, restored))
        for (size_t i = 0; i < count; ++i)
            edge_app_sessions(app)[i].network_delivery.rollback_recorded = false;
    /* A matching rollback supersedes the worker reply even while offline. */
    return expected_id && !memcmp(expected_id, marker.request_id, sizeof(marker.request_id));
}

bool edge_ws_report_network_rollback(edge_app *app, const uint8_t *expected_id) {
    return report_rollback(app, expected_id, false);
}

void edge_ws_network_writable(edge_session *session) {
    flush_results(session);
    if (session->network_delivery.rollback_recorded && !session->network_delivery.count)
        (void)edge_ws_report_network_rollback(session->app, NULL);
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

static void resume_pending_reports(edge_app *app) {
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i) {
        edge_session *session = &edge_app_sessions(app)[i];
        if (session->reporting.state != EDGE_CAPABILITY_IDLE)
            edge_ws_queue_capability_report(session, false);
    }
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
    if (!pending) {
        (void)edge_ws_report_network_rollback(app, NULL);
        /* A confirmed change can still have been pending at the first
         * inventory timer. Closing the transaction releases that request. */
        resume_pending_reports(app);
    }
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
    const bool rolled_back = edge_ws_report_network_rollback(app, job->request_id);
    const bool success = reply->activated && !rolled_back;
    const char *message = success ? saved_message :
                          reply->message[0] ? reply->message : "network configuration failed";
    if (success || rolled_back)
        edge_app_refresh_gateway(app);
    if (success) {
        broadcast_success(session, job->request_id, APPLYING);
        /* A reconnect during preparation changes the epoch, not the owner. */
        if (connected(session))
            edge_ws_arm_network_probe(session);
    } else if (!rolled_back && connected(session)) {
        edge_ws_send_network_result(session, job->request_id, false, false, message);
    }
    edge_ws_log_uuid_task(session, "network-config", job->request_id,
                          success ? EDGE_TASK_ACCEPTED : EDGE_TASK_REJECTED, message);
    /* A failed preparation can leave no future pending-file event. */
    if (!success)
        resume_pending_reports(app);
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

    /* Only the requester needs a guaranteed slot to start a change. */
    (void)report_rollback(app, NULL, true);
    flush_results(session);
    if (session->network_delivery.count == EDGE_WS_NETWORK_RESULTS) {
        edge_copy_text(message, sizeof(message), "previous network configuration reports are pending");
        goto rejected;
    }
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
    /* A short transaction may both start and finish during a single
     * collection. Keep the requests but never reuse that fork snapshot. */
    edge_ws_reports_stop(app);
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
