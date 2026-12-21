#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_modem.h"
#include "edge_process.h"
#include "edge_util.h"
#include "log.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *modem_state_name(iot_edge_v1_ModemControlState state) {
    switch (state) {
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED:
        return "accepted";
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_RUNNING:
        return "running";
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED:
        return "succeeded";
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

static bool send_modem_result(edge_session *session, const uint8_t request_id[16],
                              iot_edge_v1_ModemControlAction action,
                              iot_edge_v1_ModemControlState state,
                              const char *message, const char *apn) {
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_modem_control_result_tag;
    edge_protocol_set_bytes(&output->payload.modem_control_result.request_id,
                            sizeof(output->payload.modem_control_result.request_id.bytes),
                            request_id, 16U);
    output->payload.modem_control_result.action = action;
    output->payload.modem_control_result.state = state;
    edge_copy_text(output->payload.modem_control_result.message,
              sizeof(output->payload.modem_control_result.message), message);
    edge_copy_text(output->payload.modem_control_result.apn,
              sizeof(output->payload.modem_control_result.apn), apn);
    const bool sent = edge_ws_send_envelope(session, output);
    if (state == iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_MODEM, (unsigned)action);
    if (!sent)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_MODEM, 100U);
    char summary[160];
    snprintf(summary, sizeof(summary), "action=%d message=%s",
             (int)action, message != NULL ? message : "");
    edge_ws_log_uuid_task(session, "modem-control", request_id,
                          modem_state_name(state), summary);
    return sent;
}

typedef struct {
    uint8_t request_id[16];
    iot_edge_v1_ModemControlAction action;
    bool success;
    char message[257];
    char apn[101];
} edge_modem_worker_result;

static void modem_worker(edge_session *session, pid_t parent, int worker_fd,
                         const iot_edge_v1_ModemControlRequest *request) {
    edge_process_reset_signals();
    if (!edge_process_bind_parent(parent, SIGTERM, "edgenode-modem"))
        _exit(EXIT_FAILURE);
    edge_process_close_inherited_fds(worker_fd);
    edge_modem_worker_result result = {0};
    memcpy(result.request_id, request->request_id.bytes, sizeof(result.request_id));
    result.action = request->action;
    edge_copy_text(result.apn, sizeof(result.apn), request->apn);
    result.success = edge_modem_control(session->app->config->modem_at_port, request,
                                        result.message, sizeof(result.message));
    for (;;) {
        const ssize_t sent = send(worker_fd, &result, sizeof(result), MSG_NOSIGNAL);
        if (sent == (ssize_t)sizeof(result))
            break;
        if (sent < 0 && errno == EINTR)
            continue;
        break;
    }
    close(worker_fd);
    _exit(result.success ? EXIT_SUCCESS : EXIT_FAILURE);
}

void edge_ws_handle_modem_control(edge_session *session,
                                  const iot_edge_v1_ModemControlRequest *request) {
    uint8_t request_id[16] = {0};
    if (request->request_id.size != 16U) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "invalid modem request id", request->apn);
        return;
    }
    memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    if (!edge_modem_validate_control(request, message, sizeof(message))) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                message, request->apn);
        return;
    }
    if (session->modem.worker_pid > 0 || session->modem.result_pending) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "another modem operation is still pending", request->apn);
        return;
    }
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK,
                   0, sockets) != 0) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "cannot start modem worker", request->apn);
        return;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0) {
        close(sockets[0]);
        close(sockets[1]);
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "cannot start modem worker", request->apn);
        return;
    }
    if (child == 0) {
        close(sockets[0]);
        modem_worker(session, parent, sockets[1], request);
    }
    close(sockets[1]);
    session->modem.worker_pid = child;
    session->modem.worker_fd = sockets[0];
    session->modem.result_received = false;
    memcpy(session->modem.result_request_id, request_id,
           sizeof(session->modem.result_request_id));
    session->modem.result_action = request->action;
    session->modem.result_state =
        iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED;
    edge_copy_text(session->modem.result_message,
              sizeof(session->modem.result_message),
              "modem worker exited before returning a result");
    edge_copy_text(session->modem.result_apn, sizeof(session->modem.result_apn),
              request->apn);
    (void)send_modem_result(session, request_id, request->action,
                            iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED,
                            "modem control accepted", request->apn);
    ev_io_stop(session->app->loop, &session->modem.io);
    ev_io_set(&session->modem.io, session->modem.worker_fd, EV_READ);
    ev_io_start(session->app->loop, &session->modem.io);
    ev_child_stop(session->app->loop, &session->modem.child);
    ev_child_set(&session->modem.child, child, 0);
    ev_child_start(session->app->loop, &session->modem.child);
    ev_timer_stop(session->app->loop, &session->modem.timer);
    ev_timer_set(&session->modem.timer, 60.0, 0.0);
    ev_timer_start(session->app->loop, &session->modem.timer);
}

void edge_ws_send_pending_modem_result(edge_session *session) {
    if (session->modem.result_pending && session->websocket_open && session->enrolled &&
        send_modem_result(session, session->modem.result_request_id,
                          session->modem.result_action, session->modem.result_state,
                          session->modem.result_message, session->modem.result_apn))
        session->modem.result_pending = false;
}

static void close_modem_io(edge_session *session) {
    if (session->modem.worker_fd < 0)
        return;
    ev_io_stop(session->app->loop, &session->modem.io);
    close(session->modem.worker_fd);
    session->modem.worker_fd = -1;
}

static void read_modem_worker_result(edge_session *session) {
    if (session->modem.worker_fd >= 0) {
        edge_modem_worker_result result;
        const ssize_t size = recv(session->modem.worker_fd, &result, sizeof(result), 0);
        if (size == (ssize_t)sizeof(result)) {
            memcpy(session->modem.result_request_id, result.request_id,
                   sizeof(session->modem.result_request_id));
            session->modem.result_action = result.action;
            session->modem.result_state =
                result.success
                    ? iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED
                    : iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED;
            edge_copy_text(session->modem.result_message,
                      sizeof(session->modem.result_message), result.message);
            edge_copy_text(session->modem.result_apn, sizeof(session->modem.result_apn),
                      result.apn);
            session->modem.result_received = true;
            session->modem.result_pending = true;
            close_modem_io(session);
        } else if (size == 0 ||
                   (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                    errno != EINTR)) {
            close_modem_io(session);
        }
    }
}

static void edge_ws_modem_io(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    edge_session *session = watcher->data;
    read_modem_worker_result(session);
    edge_ws_send_pending_modem_result(session);
}

static void edge_ws_modem_child(struct ev_loop *loop, struct ev_child *watcher, int events) {
    (void)loop;
    (void)events;
    edge_session *session = watcher->data;
    ev_child_stop(session->app->loop, &session->modem.child);
    ev_timer_stop(session->app->loop, &session->modem.timer);
    read_modem_worker_result(session);
    session->modem.worker_pid = 0;
    close_modem_io(session);
    if (!session->modem.result_received)
        session->modem.result_pending = true;
    edge_ws_send_pending_modem_result(session);
}

static void edge_ws_modem_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    ev_timer_stop(session->app->loop, &session->modem.timer);
    if (session->modem.worker_pid > 0) {
        edge_copy_text(session->modem.result_message,
                  sizeof(session->modem.result_message),
                  "modem operation timed out");
        (void)kill(session->modem.worker_pid, SIGKILL);
    }
}

void edge_ws_modem_init(edge_session *session) {
    session->modem.worker_fd = -1;
    ev_timer_init(&session->modem.timer, edge_ws_modem_timer, 0.0, 0.0);
    session->modem.timer.data = session;
    ev_io_init(&session->modem.io, edge_ws_modem_io, 0, EV_READ);
    session->modem.io.data = session;
    ev_child_init(&session->modem.child, edge_ws_modem_child, 0, 0);
    session->modem.child.data = session;
}

void edge_ws_modem_stop(edge_session *session) {
    ev_timer_stop(session->app->loop, &session->modem.timer);
    ev_child_stop(session->app->loop, &session->modem.child);
    if (session->modem.worker_pid > 0) {
        (void)kill(session->modem.worker_pid, SIGTERM);
        for (unsigned attempt = 0U; attempt < 5U; ++attempt) {
            if (edge_process_reap_nonblock(&session->modem.worker_pid))
                break;
            usleep(5000U);
        }
        if (session->modem.worker_pid > 0) {
            (void)kill(session->modem.worker_pid, SIGKILL);
            while (waitpid(session->modem.worker_pid, NULL, 0) < 0 &&
                   errno == EINTR) {
            }
            session->modem.worker_pid = 0;
        }
    }
    close_modem_io(session);
}
