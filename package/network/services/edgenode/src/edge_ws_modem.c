#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_async_job.h"
#include "edge_modem.h"
#include "edge_process.h"
#include "edge_util.h"
#include "log.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static edge_task_state modem_task_state(iot_edge_v1_ModemControlState state) {
    switch (state) {
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_ACCEPTED:
        return EDGE_TASK_ACCEPTED;
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_RUNNING:
        return EDGE_TASK_RUNNING;
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED:
        return EDGE_TASK_SUCCEEDED;
    case iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED:
        return EDGE_TASK_FAILED;
    default:
        return EDGE_TASK_UNKNOWN;
    }
}

static bool send_modem_result(edge_session *session, const uint8_t request_id[16],
                              iot_edge_v1_ModemControlAction action,
                              iot_edge_v1_ModemControlState state,
                              const char *message, const char *apn) {
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_modem_control_result_tag);
    if (!output)
        return false;
    edge_protocol_set_id(&output->payload.modem_control_result.request_id, request_id);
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
                          modem_task_state(state), summary);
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
    result.success = edge_modem_control(edge_ws_node_config(session)->modem_at_port, request,
                                        result.message, sizeof(result.message));
    (void)edge_job_send_reply(worker_fd, &result, sizeof(result));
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
    edge_async_job *job = &session->modem.job;
    if (job->pid > 0 || session->modem.result_pending) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "another modem operation is still pending", request->apn);
        return;
    }
    struct ev_loop *loop = edge_ws_loop(session);
    const pid_t parent = getpid();
    int worker_fd;
    const pid_t child = edge_job_fork(loop, job, &worker_fd);
    if (child < 0) {
        (void)send_modem_result(session, request_id, request->action,
                                iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED,
                                "cannot start modem worker", request->apn);
        return;
    }
    if (child == 0)
        modem_worker(session, parent, worker_fd, request);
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
    ev_child_set(&session->modem.child, child, 0);
    ev_child_start(loop, &session->modem.child);
    edge_timer_once(loop, &job->timer, 60.0);
}

void edge_ws_send_pending_modem_result(edge_session *session) {
    if (session->modem.result_pending && session->websocket_open && session->identity.enrolled &&
        send_modem_result(session, session->modem.result_request_id,
                          session->modem.result_action, session->modem.result_state,
                          session->modem.result_message, session->modem.result_apn))
        session->modem.result_pending = false;
}

static void read_modem_worker_result(struct ev_loop *loop, edge_session *session, bool reaped) {
    edge_ws_modem_state *modem = &session->modem;
    edge_modem_worker_result result;
    if (edge_job_receive(loop, &modem->job, &result, sizeof(result), reaped)) {
        memcpy(modem->result_request_id, result.request_id, sizeof(modem->result_request_id));
        modem->result_action = result.action;
        modem->result_state = result.success
            ? iot_edge_v1_ModemControlState_MODEM_CONTROL_SUCCEEDED
            : iot_edge_v1_ModemControlState_MODEM_CONTROL_FAILED;
        edge_copy_text(modem->result_message, sizeof(modem->result_message), result.message);
        edge_copy_text(modem->result_apn, sizeof(modem->result_apn), result.apn);
        modem->result_pending = true;
    } else if (reaped && !modem->job.received) {
        modem->result_pending = true;
    }
    edge_ws_send_pending_modem_result(session);
}

static void edge_ws_modem_io(struct ev_loop *loop, struct ev_io *watcher, int events) {
    (void)events;
    read_modem_worker_result(loop, watcher->data, false);
}

static void edge_ws_modem_child(struct ev_loop *loop, struct ev_child *watcher, int events) {
    (void)events;
    ev_child_stop(loop, watcher);
    read_modem_worker_result(loop, watcher->data, true);
}

static void edge_ws_modem_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    if (session->modem.job.pid > 0) {
        edge_copy_text(session->modem.result_message,
                  sizeof(session->modem.result_message),
                  "modem operation timed out");
        (void)kill(session->modem.job.pid, SIGKILL);
    }
}

void edge_ws_modem_init(edge_session *session) {
    edge_job_init(&session->modem.job, session, edge_ws_modem_io, edge_ws_modem_timer);
    ev_child_init(&session->modem.child, edge_ws_modem_child, 0, 0);
    session->modem.child.data = session;
}

void edge_ws_modem_stop(edge_session *session) {
    struct ev_loop *loop = edge_ws_loop(session);
    ev_child_stop(loop, &session->modem.child);
    edge_process_stop_child(&session->modem.job.pid, 0U, 25U);
    edge_job_stop_watchers(loop, &session->modem.job);
}
