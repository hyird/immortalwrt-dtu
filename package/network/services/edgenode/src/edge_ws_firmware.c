#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_ws_system.h"
#include "edge_ws_reports.h"
#include "edge_firmware.h"
#include "edge_firmware_internal.h"
#include "edge_process.h"
#include "edge_util.h"
#include "log.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static edge_task_state firmware_task_state(iot_edge_v1_FirmwareUpdateState state) {
    switch (state) {
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_ACCEPTED:
        return EDGE_TASK_ACCEPTED;
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING:
        return EDGE_TASK_RECEIVING;
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_VERIFYING:
        return EDGE_TASK_VERIFYING;
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FLASHING:
        return EDGE_TASK_FLASHING;
    case iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED:
        return EDGE_TASK_FAILED;
    default:
        return EDGE_TASK_UNKNOWN;
    }
}

static bool send_firmware_result(edge_session *session, const uint8_t request_id[16],
                                 iot_edge_v1_FirmwareUpdateState state,
                                 const char *message, uint64_t downloaded_bytes,
                                 uint64_t total_bytes, uint32_t progress_percent) {
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_firmware_update_result_tag);
    if (!output) {
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 2U);
        return false;
    }
    edge_protocol_set_id(&output->payload.firmware_update_result.request_id, request_id);
    output->payload.firmware_update_result.state = state;
    edge_copy_text(output->payload.firmware_update_result.message,
              sizeof(output->payload.firmware_update_result.message), message);
    output->payload.firmware_update_result.downloaded_bytes = downloaded_bytes;
    output->payload.firmware_update_result.total_bytes = total_bytes;
    output->payload.firmware_update_result.progress_percent = progress_percent;
    if (!edge_ws_send_envelope(session, output)) {
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 3U);
        return false;
    }
    if (state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_FIRMWARE, 1U);
    return true;
}

static bool send_firmware_chunk_request(edge_session *session, bool force) {
    iot_edge_v1_FirmwareChunkRequest request =
        iot_edge_v1_FirmwareChunkRequest_init_zero;
    if (!edge_firmware_chunk_request(session->platform.config->id, &request, force))
        return false;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_firmware_chunk_request_tag);
    if (!output)
        return false;
    output->payload.firmware_chunk_request = request;
    return edge_ws_send_envelope(session, output);
}

static void close_watcher(edge_session *session, ev_io *watcher) {
    if (!ev_is_active(watcher))
        return;
    ev_io_stop(edge_ws_loop(session), watcher);
    close(watcher->fd);
}

static void stop_verifier_watch(edge_session *session) {
    close_watcher(session, &session->firmware.notify);
    close_watcher(session, &session->firmware.worker);
}

static void set_deadline(edge_session *session, uint64_t deadline) {
    ev_timer *timer = &session->firmware.timer;
    ev_timer_stop(edge_ws_loop(session), timer);
    if (deadline) {
        const uint64_t now = edge_monotonic_ms();
        ev_timer_set(timer, deadline > now ? (ev_tstamp)(deadline - now) / 1000. : 0., 0.);
        ev_timer_start(edge_ws_loop(session), timer);
    }
}

static void arm_deadline(edge_session *session) {
    set_deadline(session, edge_firmware_deadline(session->platform.config->id,
                                                 session->identity.enrolled));
}

static void queue_progress(edge_session *session, ev_tstamp delay) {
    ev_timer *progress = &session->firmware.progress;
    if (!ev_is_active(progress)) {
        ev_timer_set(progress, delay, 0.);
        ev_timer_start(edge_ws_loop(session), progress);
    }
}

static void deliver_status(edge_session *session);
static void observe_verifier(edge_session *session, bool resume_traffic);

void edge_ws_handle_firmware_update(edge_session *session,
                                   const iot_edge_v1_FirmwareUpdateRequest *request) {
    uint8_t request_id[16] = {0};
    const uint64_t total_bytes = request->size_bytes;
    if (request->request_id.size == 16U)
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    char message[257] = {0};
    const char *conflict = edge_ws_mutation_error(session->app, false);
    if (conflict)
        edge_copy_text(message, sizeof(message), conflict);
    const bool accepted = !conflict &&
        edge_firmware_start(session->platform.config->id, request, message, sizeof(message));
    send_firmware_result(
        session, request_id,
        accepted ? iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_ACCEPTED
                 : iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED,
        accepted ? "firmware update accepted" : message, 0U, total_bytes, 0U);
    char summary[160];
    snprintf(summary, sizeof(summary), "bytes=%" PRIu64 " %.120s",
             total_bytes, accepted ? "transport=ws" : message);
    edge_ws_log_uuid_task(session, "firmware-update", request_id,
                          accepted ? EDGE_TASK_ACCEPTED : EDGE_TASK_REJECTED, summary);
    if (accepted) {
        stop_verifier_watch(session);
        session->firmware.traffic_reports_left = 0U;
        (void)send_firmware_chunk_request(session, true);
        arm_deadline(session);
        queue_progress(session, 0.25);
    }
}

static void flush_firmware_traffic(edge_session *session) {
    if (session->firmware.traffic_reports_left && edge_ws_send_status_report(session))
        return;
    session->firmware.traffic_reports_left = 0U;
    edge_firmware_mark_traffic_flushed();
}

void edge_ws_handle_firmware_chunk(edge_session *session,
                                  const iot_edge_v1_FirmwareChunk *chunk) {
    char message[257] = {0};
    const edge_firmware_chunk_result result = edge_firmware_receive_chunk(
        session->platform.config->id, chunk, message, sizeof(message));
    if (result == EDGE_FIRMWARE_CHUNK_NEXT || result == EDGE_FIRMWARE_CHUNK_WAIT)
        (void)send_firmware_chunk_request(session, result == EDGE_FIRMWARE_CHUNK_NEXT);
    arm_deadline(session);
    if (result == EDGE_FIRMWARE_CHUNK_NEXT)
        queue_progress(session, 0.5);
    else if (result == EDGE_FIRMWARE_CHUNK_COMPLETE)
        observe_verifier(session, true);
    else if (result == EDGE_FIRMWARE_CHUNK_FAILED)
        observe_verifier(session, false);
}

void edge_ws_firmware_traffic_ack(edge_session *session) {
    if (session->firmware.traffic_reports_left) {
        if (edge_firmware_verifier(session->platform.config->id, NULL) == 0) {
            session->firmware.traffic_reports_left = 0U;
            deliver_status(session);
            return;
        }
        --session->firmware.traffic_reports_left;
        flush_firmware_traffic(session);
    }
}

static bool deliver_snapshot(edge_session *session) {
    iot_edge_v1_FirmwareUpdateResult result;
    if (!edge_firmware_read_status(session->platform.config->id, &result))
        return false;
    const uint8_t *request_id = result.request_id.bytes;
    const iot_edge_v1_FirmwareUpdateState state = result.state;
    const char *message = result.message;
    if (!send_firmware_result(session, request_id, state, message,
                              result.downloaded_bytes, result.total_bytes,
                              result.progress_percent)) {
        session->firmware.delivery_pending = true;
        return false;
    }
    edge_firmware_ack_status(session->platform.config->id);
    char summary[160];
    snprintf(summary, sizeof(summary), "progress=%u bytes=%" PRIu64 "/%" PRIu64
             " message=%.80s", result.progress_percent, result.downloaded_bytes,
             result.total_bytes, message);
    edge_ws_log_uuid_task(session, "firmware-update", request_id,
                          firmware_task_state(state), summary);
    if (state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED) {
        stop_verifier_watch(session);
        session->firmware.traffic_reports_left = 0U;
        return false;
    }
    return true;
}

static void deliver_status(edge_session *session) {
    ev_timer_stop(edge_ws_loop(session), &session->firmware.progress);
    session->firmware.delivery_pending = false;
    if (!session->identity.enrolled)
        return;
    /* There can be a claimed snapshot and a newer publication. The latter
     * may already have arrived while transport credit was exhausted. */
    if (deliver_snapshot(session))
        (void)deliver_snapshot(session);
}

static void watch_fd(edge_session *session, ev_io *watcher, int fd) {
    if (fd >= 0) {
        ev_io_set(watcher, fd, EV_READ);
        ev_io_start(edge_ws_loop(session), watcher);
    }
}

static void observe_verifier(edge_session *session, bool resume_traffic) {
    const uint8_t *id = session->platform.config->id;
    edge_ws_firmware *fw = &session->firmware;
    uint64_t handoff_ms;
    const pid_t pid = edge_firmware_verifier(id, &handoff_ms);
    if (handoff_ms) {
        stop_verifier_watch(session);
        fw->traffic_reports_left = 0U;
        set_deadline(session, handoff_ms);
    } else if (pid != 0) {
        /* Subscribe before claiming the snapshot. A pidfd also wakes us
         * on SIGKILL, which produces no terminal publication. */
        if (!ev_is_active(&fw->notify))
            watch_fd(session, &fw->notify, edge_firmware_notifications());
        if (resume_traffic && pid > 0 && !ev_is_active(&fw->worker))
            watch_fd(session, &fw->worker, edge_process_pidfd_open(pid));
        if (resume_traffic && session->identity.enrolled && !fw->traffic_reports_left &&
            !edge_firmware_wait_traffic_flush(0U)) {
            /* ACK any outstanding sample first, then report final bytes. */
            fw->traffic_reports_left = 2U;
            flush_firmware_traffic(session);
        }
    } else {
        stop_verifier_watch(session);
        fw->traffic_reports_left = 0U;
    }
    deliver_status(session);
}

static void firmware_event(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    edge_session *session = watcher->data;
    if (watcher == &session->firmware.worker)
        close_watcher(session, watcher);
    else if (!edge_firmware_status_changed(watcher->fd, session->platform.config->id))
        return;
    observe_verifier(session, false);
}

static void firmware_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    if (timer == &session->firmware.timer) {
        if (session->identity.enrolled)
            (void)send_firmware_chunk_request(session, false);
        arm_deadline(session);
        if (!ev_is_active(timer))
            observe_verifier(session, false);
        return;
    }
    deliver_status(session);
}

void edge_ws_firmware_init(edge_session *session) {
    edge_ws_firmware *fw = &session->firmware;
    ev_timer_init(&fw->timer, firmware_timer, 0., 0.);
    ev_timer_init(&fw->progress, firmware_timer, 0., 0.);
    ev_io_init(&fw->notify, firmware_event, -1, EV_READ);
    ev_io_init(&fw->worker, firmware_event, -1, EV_READ);
    fw->timer.data = fw->progress.data = fw->notify.data = fw->worker.data = session;
}

void edge_ws_firmware_resume(edge_session *session) {
    if (session->identity.enrolled)
        (void)send_firmware_chunk_request(session, false);
    arm_deadline(session);
    observe_verifier(session, true);
}

void edge_ws_firmware_writable(edge_session *session) {
    if (session->firmware.delivery_pending)
        deliver_status(session);
}

void edge_ws_firmware_stop(edge_session *session) {
    ev_timer_stop(edge_ws_loop(session), &session->firmware.timer);
    ev_timer_stop(edge_ws_loop(session), &session->firmware.progress);
    stop_verifier_watch(session);
}
