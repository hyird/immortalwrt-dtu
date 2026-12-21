#include "edge_ws_internal.h"

struct edge_ws_network_job {
    edge_ws_app *app;
    ev_io io;
    uint8_t platform_id[16];
    uint8_t request_id[16];
};

static void finish_network_job(edge_ws_network_job *job, const edge_network_job_reply *reply) {
    edge_ws_app *app = job->app;
    app->network_job = NULL;
    app->network_mutating = false;
    edge_ws_session *session = edge_ws_session_for_platform(app, job->platform_id);
    const bool connected = session && session->websocket_open && session->enrolled;
    const bool rolled_back = edge_ws_report_network_rollback(app, job->request_id);
    const bool success = reply->activated && !rolled_back;
    const char *message = success ? "network configuration saved locally and is being applied" :
                          reply->message[0] ? reply->message : "network configuration failed";
    if (success || rolled_back)
        edge_ws_gateway_network_changed(app, app->gateway_network_available);
    if (success) {
        edge_ws_broadcast_network_result(app, job->request_id, true, false, message);
        /* A reconnect during preparation changes the epoch, not the owner. */
        if (connected)
            edge_ws_arm_network_probe(session);
    } else if (!rolled_back && connected) {
        edge_ws_send_network_result(session, job->request_id, false, false, message);
    }
    if (session)
        edge_ws_log_uuid_task(session, "network-config", job->request_id,
                              success ? "accepted" : "rejected", message);
    /* A failed preparation can leave no future pending-file event. */
    if (!success)
        for (size_t i = 0; i < app->config->platform_count; ++i)
            if (app->sessions[i].capability_pending)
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

void edge_ws_handle_network_config(edge_ws_session *session,
                                   const iot_edge_v1_NetworkConfigRequest *request) {
    edge_ws_app *app = session->app;
    uint8_t request_id[16] = {0};
    if (request->request_id.size == 16U)
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    if (!edge_mutation_can_start_network(app, message, sizeof(message)))
        goto rejected;

    /* Consume a previous outcome before reserving the next transaction. */
    (void)edge_ws_report_network_rollback(app, NULL);
    edge_ws_network_job *job = calloc(1U, sizeof(*job));
    int sockets[2];
    if (!job || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) != 0) {
        free(job);
        safe_copy(message, sizeof(message), "cannot start network configuration worker");
        goto rejected;
    }
    const bool started = edge_network_start(request, app->config->wan_interface,
                                            session->config->id, sockets[1], message, sizeof(message));
    close(sockets[1]);
    if (!started) {
        close(sockets[0]);
        free(job);
        goto rejected;
    }
    job->app = app;
    memcpy(job->platform_id, session->config->id, sizeof(job->platform_id));
    memcpy(job->request_id, request_id, sizeof(job->request_id));
    ev_io_init(&job->io, network_job_io_cb, sockets[0], EV_READ);
    job->io.data = job;
    ev_io_start(app->loop, &job->io);
    app->network_job = job;
    app->network_mutating = true;
    return;

rejected:
    edge_ws_send_network_result(session, request_id, false, false, message);
    edge_ws_log_uuid_task(session, "network-config", request_id, "rejected", message);
}

void edge_ws_network_stop(edge_ws_app *app) {
    edge_ws_network_job *job = app->network_job;
    if (!job)
        return;
    /* The detached owner retains the pending lock and the rollback deadline. */
    ev_io_stop(app->loop, &job->io);
    close(job->io.fd);
    app->network_job = NULL;
    app->network_mutating = false;
    free(job);
}
