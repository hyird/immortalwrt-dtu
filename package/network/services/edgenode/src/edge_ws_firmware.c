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
    ev_timer_stop(edge_ws_loop(session), &session->firmware.timer);
    session->firmware.fallback_step = 0U;
}

static void set_deadline(struct ev_loop *loop, ev_timer *timer, uint64_t deadline) {
    ev_timer_stop(loop, timer);
    if (deadline) {
        const uint64_t now = edge_monotonic_ms();
        ev_timer_set(timer, deadline > now ? (ev_tstamp)(deadline - now) / 1000. : 0., 0.);
        ev_timer_start(loop, timer);
    }
}

/* Like the one global transfer itself, these watchers outlive the app. The
 * loop is process-owned. Dropping a session suspends pulls, not the write
 * deadline, response handling or offline expiry. */
static struct {
    edge_session *session;
    uint8_t id[16];
    ev_io writer;
    ev_timer deadline;
} download;

static void deliver_status(edge_session *session);
static void watch_fd(edge_session *session, ev_io *watcher, int fd);
static void writer_ready(struct ev_loop *loop, ev_io *io, int events);
static void download_timer(struct ev_loop *loop, ev_timer *timer, int events);

static void arm_download(struct ev_loop *loop) {
    ev_io_stop(loop, &download.writer);
    const int fd = edge_firmware_writer_fd(download.id);
    if (fd >= 0) {
        ev_io_set(&download.writer, fd, EV_READ);
        ev_io_start(loop, &download.writer);
    }
    const uint64_t deadline = edge_firmware_deadline(download.id,
        download.session && download.session->identity.enrolled);
    set_deadline(loop, &download.deadline, deadline);
    if (fd < 0 && !deadline)
        download.session = NULL;
}

static void attach_download(edge_session *session) {
    const uint8_t *id = session->platform.config->id;
    if (!edge_firmware_receiving(id))
        return;
    /* Starting this transfer can itself expire the old one before its
     * timer runs. Hand off the old result before replacing its watcher. */
    if (download.session && download.session != session)
        deliver_status(download.session);
    struct ev_loop *loop = edge_ws_loop(session);
    ev_io_stop(loop, &download.writer);
    ev_timer_stop(loop, &download.deadline);
    ev_io_init(&download.writer, writer_ready, -1, EV_READ);
    ev_timer_init(&download.deadline, download_timer, 0., 0.);
    memcpy(download.id, id, sizeof(download.id));
    download.session = session;
    arm_download(loop);
}

static void queue_progress(edge_session *session, ev_tstamp delay) {
    ev_timer *progress = &session->firmware.progress;
    if (!ev_is_active(progress)) {
        ev_timer_set(progress, delay, 0.);
        ev_timer_start(edge_ws_loop(session), progress);
    }
}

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
        attach_download(session);
        queue_progress(session, 0.25);
    }
}

static void flush_firmware_traffic(edge_session *session) {
    if (session->firmware.traffic_reports_left)
        (void)edge_ws_send_status_report(session);
    else
        edge_firmware_mark_traffic_flushed();
}

void edge_ws_handle_firmware_chunk(edge_session *session,
                                  const iot_edge_v1_FirmwareChunk *chunk) {
    char message[257] = {0};
    const edge_firmware_chunk_result result = edge_firmware_receive_chunk(
        session->platform.config->id, chunk, message, sizeof(message));
    if (result == EDGE_FIRMWARE_CHUNK_WAIT)
        (void)send_firmware_chunk_request(session, false);
    if (download.session == session)
        arm_download(edge_ws_loop(session));
    else
        attach_download(session);
    if (result == EDGE_FIRMWARE_CHUNK_FAILED)
        observe_verifier(session, false);
}

static void writer_ready(struct ev_loop *loop, ev_io *io, int events) {
    (void)events;
    edge_session *session = download.session;
    ev_io_stop(loop, io);
    pid_t supervisor = -1;
    const edge_firmware_chunk_result result =
        edge_firmware_writer_ready(download.id, io->fd, &supervisor);
    if (session && result == EDGE_FIRMWARE_CHUNK_COMPLETE)
        watch_fd(session, &session->firmware.worker, edge_process_pidfd_open(supervisor));
    if (session && result == EDGE_FIRMWARE_CHUNK_NEXT) {
        if (session->identity.enrolled)
            (void)send_firmware_chunk_request(session, true);
        queue_progress(session, 0.5);
    }
    arm_download(loop);
    if (session && (result == EDGE_FIRMWARE_CHUNK_COMPLETE || result == EDGE_FIRMWARE_CHUNK_FAILED))
        observe_verifier(session, result == EDGE_FIRMWARE_CHUNK_COMPLETE);
}

static void download_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)timer;
    (void)events;
    edge_session *session = download.session;
    if (session && session->identity.enrolled)
        (void)send_firmware_chunk_request(session, false);
    arm_download(loop);
    if (session && !download.session)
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

/* A reload can lose the supervisor pidfd before the worker publishes a
 * PID. If neither subscription is possible, reconcile at preflight expiry
 * and at the outer handoff/restore limit. Never poll an unkillable owner. */
static void guard_verifier(edge_session *session) {
    static const uint32_t limits[] = {
        FIRMWARE_VERIFY_TIMEOUT_MS,
        FIRMWARE_UPGRADE_TIMEOUT_MS + FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS +
            FIRMWARE_RESTORE_TIMEOUT_MS + 3U * FIRMWARE_KILL_GRACE_MS
    };
    edge_ws_firmware *fw = &session->firmware;
    if (ev_is_active(&fw->notify) || ev_is_active(&fw->worker) || ev_is_active(&fw->timer) ||
        fw->fallback_step >= sizeof(limits) / sizeof(limits[0]))
        return;
    ev_timer_set(&fw->timer, limits[fw->fallback_step++] / 1000., 0.);
    ev_timer_start(edge_ws_loop(session), &fw->timer);
}

static void observe_verifier(edge_session *session, bool resume_traffic) {
    const uint8_t *id = session->platform.config->id;
    edge_ws_firmware *fw = &session->firmware;
    uint64_t handoff_ms;
    pid_t pid = edge_firmware_verifier(id, &handoff_ms);
    if (pid && !handoff_ms && !ev_is_active(&fw->notify)) {
        watch_fd(session, &fw->notify, edge_firmware_notifications());
        /* Close the subscribe/reconcile race even before the verifier has
         * published its PID or after a supervisor-only recovery. */
        pid = edge_firmware_verifier(id, &handoff_ms);
    }
    if (handoff_ms) {
        stop_verifier_watch(session);
        fw->traffic_reports_left = 0U;
        set_deadline(edge_ws_loop(session), &fw->timer, handoff_ms);
    } else if (pid != 0) {
        /* Subscribe before claiming the snapshot. A pidfd also wakes us
         * on SIGKILL, which produces no terminal publication. */
        if (resume_traffic && pid > 0 && !ev_is_active(&fw->worker))
            watch_fd(session, &fw->worker, edge_process_pidfd_open(pid));
        guard_verifier(session);
        if (resume_traffic && session->identity.enrolled && !edge_firmware_wait_traffic_flush(0U)) {
            /* ACK any outstanding sample first, then report final bytes.
             * Re-enrollment must reissue a lost, unacknowledged report. */
            if (!fw->traffic_reports_left)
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
    if (timer == &session->firmware.timer)
        observe_verifier(session, false);
    else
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
    attach_download(session);
    observe_verifier(session, true);
}

void edge_ws_firmware_writable(edge_session *session) {
    if (session->firmware.delivery_pending)
        deliver_status(session);
}

void edge_ws_firmware_stop(edge_session *session) {
    if (download.session == session) {
        download.session = NULL;
        arm_download(edge_ws_loop(session));
    }
    ev_timer_stop(edge_ws_loop(session), &session->firmware.progress);
    stop_verifier_watch(session);
}
