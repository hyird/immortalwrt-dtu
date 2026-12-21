#include "edge_ws_internal.h"

#define EDGE_NETWORK_JOB_TIMEOUT_MS 120000U
#define EDGE_NETWORK_REAP_POLL_SEC 0.02

typedef struct {
    bool prepared;
    bool activated;
    char message[257];
} edge_network_job_reply;

struct edge_ws_network_job {
    edge_ws_app *app;
    struct ev_loop *loop;
    ev_io io;
    ev_timer timer;
    pid_t pid;
    int fd;
    bool received;
    bool killed;
    uint64_t deadline;
    uint64_t session_epoch;
    uint8_t platform_id[16];
    uint8_t request_id[16];
    edge_network_job_reply reply;
};

static void close_job_fd(edge_ws_network_job *job) {
    ev_io_stop(job->loop, &job->io);
    if (job->fd >= 0) {
        close(job->fd);
        job->fd = -1;
    }
}

static void arm_job_timer(edge_ws_network_job *job, ev_tstamp delay) {
    ev_timer_stop(job->loop, &job->timer);
    ev_timer_set(&job->timer, delay, 0.0);
    ev_timer_start(job->loop, &job->timer);
}

static void finish_network_job(edge_ws_network_job *job) {
    edge_ws_app *app = job->app;
    app->network_job = NULL;
    app->network_mutating = false;

    edge_ws_session *session = edge_ws_session_for_platform(app, job->platform_id);
    const bool same_session = session != NULL && session->websocket_open &&
                              session->enrolled &&
                              session->session_epoch == job->session_epoch;
    bool success = job->received && job->reply.prepared && job->reply.activated;
    char message[257] = {0};
    if (!job->received) {
        safe_copy(message, sizeof(message),
                  "network configuration worker timed out or exited");
    } else if (success) {
        safe_copy(message, sizeof(message),
                  "network configuration saved locally and is being applied");
    } else if (job->reply.message[0] != '\0') {
        safe_copy(message, sizeof(message), job->reply.message);
    } else {
        safe_copy(message, sizeof(message), "network configuration failed");
    }

    if (job->received && job->reply.prepared) {
        (void)edge_ws_report_network_rollback(app, NULL);
        edge_ws_gateway_network_changed(app, app->gateway_network_available);
    }
    const bool reported_rollback =
        !success && edge_ws_report_network_rollback(app, job->request_id);
    if (success)
        edge_ws_broadcast_network_result(app, job->request_id, true, false, message);
    else if (!reported_rollback && same_session)
        edge_ws_send_network_result(session, job->request_id, false, false, message);
    if (session != NULL)
        edge_ws_log_uuid_task(session, "network-config", job->request_id,
                              success ? "accepted" : "rejected", message);
    if (success && same_session)
        edge_ws_arm_network_probe(session);

    ev_timer_stop(job->loop, &job->timer);
    close_job_fd(job);
    free(job);
}

static void poll_network_job(edge_ws_network_job *job) {
    if (job->fd >= 0 && !job->received) {
        ssize_t count = recv(job->fd, &job->reply, sizeof(job->reply), 0);
        if (count == (ssize_t)sizeof(job->reply))
            job->received = true;
        if (count >= 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
            close_job_fd(job);
    }
    if (!edge_process_reap_nonblock(&job->pid)) {
        if (job->app == NULL) {
            arm_job_timer(job, EDGE_NETWORK_REAP_POLL_SEC);
            return;
        }
        const uint64_t now = monotonic_ms();
        if (now >= job->deadline && !job->killed) {
            edge_process_kill_group(job->pid, SIGKILL);
            job->killed = true;
        }
        arm_job_timer(job, job->fd < 0 ? EDGE_NETWORK_REAP_POLL_SEC : 0.1);
        return;
    }
    if (!job->received && job->fd >= 0) {
        ssize_t count;
        for (unsigned attempt = 0U; attempt < 4U; ++attempt) {
            count = recv(job->fd, &job->reply, sizeof(job->reply), 0);
            if (count >= 0 || errno != EINTR)
                break;
        }
        job->received = count == (ssize_t)sizeof(job->reply);
    }
    close_job_fd(job);
    if (job->app == NULL) {
        ev_timer_stop(job->loop, &job->timer);
        free(job);
        return;
    }
    finish_network_job(job);
}

static void network_job_io_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    poll_network_job(watcher->data);
}

static void network_job_timer_cb(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    poll_network_job(timer->data);
}

static void run_network_job(int fd, pid_t parent,
                            const iot_edge_v1_NetworkConfigRequest *request,
                            const char *wan_interface,
                            const uint8_t platform_id[16],
                            const uint8_t request_id[16]) {
    if (setpgid(0, 0) != 0 && getpgrp() != getpid())
        _exit(125);
    edge_process_reset_signals();
    if (!edge_process_bind_parent(parent, SIGKILL, "edgenode-net"))
        _exit(125);
    edge_process_close_inherited_fds(fd);

    edge_network_job_reply reply = {0};
    reply.prepared = edge_network_prepare(request, wan_interface,
                                          reply.message, sizeof(reply.message));
    if (reply.prepared) {
        reply.activated = edge_network_activate(request->rollback_timeout_sec,
                                                request->switch_mode,
                                                platform_id, request_id);
        if (!reply.activated)
            safe_copy(reply.message, sizeof(reply.message),
                      "could not activate network rollback watchdog");
    }
    ssize_t sent;
    do {
        sent = send(fd, &reply, sizeof(reply), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    close(fd);
    _exit(sent == (ssize_t)sizeof(reply) ? 0 : 1);
}

void edge_ws_handle_network_config(edge_ws_session *session,
                                   const iot_edge_v1_NetworkConfigRequest *request) {
    edge_ws_app *app = session->app;
    uint8_t request_id[16] = {0};
    if (request->request_id.size == 16U)
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    if (!edge_mutation_can_start_network(app, message, sizeof(message))) {
        edge_ws_send_network_result(session, request_id, false, false, message);
        edge_ws_log_uuid_task(session, "network-config", request_id, "rejected", message);
        return;
    }

    edge_ws_network_job *job = calloc(1U, sizeof(*job));
    int sockets[2] = {-1, -1};
    if (job == NULL ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) != 0) {
        free(job);
        safe_copy(message, sizeof(message), "cannot start network configuration worker");
        edge_ws_send_network_result(session, request_id, false, false, message);
        edge_ws_log_uuid_task(session, "network-config", request_id, "rejected", message);
        return;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child == 0) {
        close(sockets[0]);
        run_network_job(sockets[1], parent, request, app->config->wan_interface,
                        session->config->id, request_id);
    }
    close(sockets[1]);
    if (child < 0) {
        close(sockets[0]);
        free(job);
        safe_copy(message, sizeof(message), "cannot start network configuration worker");
        edge_ws_send_network_result(session, request_id, false, false, message);
        edge_ws_log_uuid_task(session, "network-config", request_id, "rejected", message);
        return;
    }
    (void)setpgid(child, child);
    job->app = app;
    job->loop = app->loop;
    job->pid = child;
    job->fd = sockets[0];
    job->deadline = monotonic_ms() + EDGE_NETWORK_JOB_TIMEOUT_MS;
    job->session_epoch = session->session_epoch;
    memcpy(job->platform_id, session->config->id, sizeof(job->platform_id));
    memcpy(job->request_id, request_id, sizeof(job->request_id));
    ev_io_init(&job->io, network_job_io_cb, job->fd, EV_READ);
    job->io.data = job;
    ev_io_start(app->loop, &job->io);
    ev_timer_init(&job->timer, network_job_timer_cb, 0.1, 0.0);
    job->timer.data = job;
    ev_timer_start(app->loop, &job->timer);
    app->network_job = job;
    app->network_mutating = true;
}

void edge_ws_network_stop(edge_ws_app *app) {
    edge_ws_network_job *job = app->network_job;
    if (job == NULL)
        return;
    app->network_job = NULL;
    app->network_mutating = false;
    job->app = NULL;
    close_job_fd(job);
    ev_timer_stop(job->loop, &job->timer);
    if (job->pid > 0 && !edge_process_reap_nonblock(&job->pid)) {
        edge_process_kill_group(job->pid, SIGKILL);
        for (unsigned attempt = 0U; attempt < 10U; ++attempt) {
            if (edge_process_reap_nonblock(&job->pid))
                break;
            usleep(2000U);
        }
    }
    free(job);
}
