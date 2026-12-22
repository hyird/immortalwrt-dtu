#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "edge_app_internal.h"
#include "edge_ws_handlers.h"
#include "edge_firmware.h"
#include "edge_firmware_internal.h"
#include "edge_process.h"
#include "edge_sha256.h"
#include "edge_util.h"
#include "edge_ws_reports.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static bool blocked;
static unsigned delivered;
static unsigned verifying, reports;
static uint8_t expected_id = 3U;
static const char *expected_error = "source unavailable";
static enum { REJECT, KILL, STOP, HIDDEN, ORPHANED, HANDOFF, STALLED_WRITE } fault;
static pid_t main_pid;

ssize_t __real_pwrite(int fd, const void *data, size_t size, off_t offset);
ssize_t __wrap_pwrite(int fd, const void *data, size_t size, off_t offset) {
    assert(getpid() != main_pid);
    if (fault == STALLED_WRITE)
        raise(SIGSTOP);
    return __real_pwrite(fd, data, size, offset);
}

int __real_unlink(const char *path);
int __wrap_unlink(const char *path) {
    const int result = __real_unlink(path);
    if (result == 0 && (fault == HIDDEN || fault == ORPHANED) && !strcmp(path, OVERLAY_BINARY)) {
        assert(getpid() != main_pid);
        if (fault == ORPHANED) {
            const pid_t supervisor = getppid();
            assert(supervisor > 1 && supervisor != main_pid);
            assert(kill(supervisor, SIGKILL) == 0);
        }
        raise(SIGKILL);
    }
    return result;
}

bool edge_ws_send_status_report(edge_session *session) {
    assert(session->identity.enrolled);
    ++reports;
    return true;
}

/* Hold the real verifier in validation until the new session flushes
 * traffic. This fixture must never launch the host's sysupgrade. */
int __wrap_edge_process_run(const char *const argv[], int input, int output) {
    assert(input == -1 && output == -1 && !strcmp(argv[0], "sysupgrade") &&
           !strcmp(argv[1], "-T") && !strcmp(argv[2], FIRMWARE_IMAGE));
    assert(edge_firmware_wait_traffic_flush(3000U));
    return fault == REJECT ? 1 : 0;
}

int __wrap_edge_process_run_timeout(const char *const argv[], int input, int output,
                                    unsigned timeout_ms) {
    assert(fault == HANDOFF && input == -1 && output == -1 && timeout_ms);
    assert(!strcmp(argv[0], "sysupgrade") && !strcmp(argv[1], "-v") &&
           !strcmp(argv[2], FIRMWARE_IMAGE));
    assert(access(OVERLAY_BINARY, F_OK) != 0);
    raise(SIGKILL);
    return 1;
}

void edge_log_local_fault(const uint8_t platform[16], const uint8_t device[16], unsigned protocol,
                          edge_local_fault fault, unsigned reason) {
    (void)platform; (void)device; (void)protocol; (void)fault; (void)reason;
}

void edge_log_write(const char *level, const char *source, const char *message, const char *detail) {
    (void)level; (void)source; (void)message; (void)detail;
}

bool edge_ws_transport_send(edge_ws_transport *transport, const void *data, size_t size) {
    (void)transport;
    if (blocked)
        return false;
    iot_edge_v1_Envelope incoming = iot_edge_v1_Envelope_init_zero;
    assert(edge_protocol_decode(data, size, &incoming, NULL));
    assert(incoming.which_payload == iot_edge_v1_Envelope_firmware_update_result_tag);
    const iot_edge_v1_FirmwareUpdateResult *result = &incoming.payload.firmware_update_result;
    assert(result->request_id.size == 16U && result->request_id.bytes[0] == expected_id);
    assert(result->total_bytes == 100U);
    if (result->state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_VERIFYING) {
        ++verifying;
        assert(result->downloaded_bytes == 100U);
    } else if (result->state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FLASHING) {
        assert(fault == HANDOFF);
    } else {
        assert(result->state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
        assert(!strcmp(result->message, expected_error));
        ++delivered;
    }
    edge_protocol_release(&incoming);
    return true;
}

int main(void) {
    main_pid = getpid();
    char directory[] = "/tmp/edgenode-ws-firmware-XXXXXX";
    const int original = open(".", O_RDONLY | O_DIRECTORY);
    assert(original >= 0 && mkdtemp(directory) && chdir(directory) == 0);
    assert(setenv("PATH", ".", 1) == 0);
    edge_app *app = calloc(1U, sizeof(*app));
    assert(app);
    app->loop = ev_loop_new(0);
    assert(app->loop);
    edge_session *session = &app->sessions[0];
    const edge_platform_config config = {.id = {1U}};
    session->app = app;
    session->platform.config = &config;
    session->websocket_open = session->identity.enrolled = true;
    edge_ws_firmware_init(session);

    iot_edge_v1_FirmwareUpdateRequest request = iot_edge_v1_FirmwareUpdateRequest_init_zero;
    request.request_id.size = 16U;
    request.request_id.bytes[0] = 3U;
    request.sha256.size = 32U;
    request.size_bytes = 100U;
    assert(edge_firmware_start(config.id, &request, NULL, 0));
    iot_edge_v1_FirmwareChunk chunk = iot_edge_v1_FirmwareChunk_init_zero;
    chunk.request_id.size = 16U;
    memcpy(chunk.request_id.bytes, request.request_id.bytes, 16U);
    strcpy(chunk.error, "source unavailable");
    assert(edge_firmware_receive_chunk(config.id, &chunk, NULL, 0) == EDGE_FIRMWARE_CHUNK_FAILED);

    blocked = true;
    edge_ws_firmware_resume(session);
    assert(delivered == 0U && edge_firmware_has_status(config.id));
    session->websocket_open = session->identity.enrolled = false;
    blocked = false;
    edge_ws_firmware_writable(session);
    assert(delivered == 0U);
    session->websocket_open = session->identity.enrolled = true;
    edge_ws_firmware_resume(session);
    assert(delivered == 1U && !edge_firmware_has_status(config.id));

    chunk.error[0] = '\0';
    chunk.data.size = 100U;
    chunk.eof = true;
    assert(edge_sha256(chunk.data.bytes, chunk.data.size, request.sha256.bytes, 0) == 0);
    const int overlay = open(OVERLAY_BINARY, O_WRONLY | O_CREAT | O_EXCL, 0755);
    assert(overlay >= 0 && write(overlay, "current", 7) == 7 && close(overlay) == 0);
    const int notify = edge_firmware_notifications();
    assert(notify >= 0);
    for (unsigned i = REJECT; i <= HANDOFF; ++i) {
        fault = i;
        expected_id = (uint8_t)(4U + i);
        request.request_id.bytes[0] = chunk.request_id.bytes[0] = expected_id;
        request.keep_settings = i >= HIDDEN;
        expected_error = i == REJECT ? "sysupgrade rejected firmware during validation" :
                         i == STOP ? "firmware verification timed out" :
                                     "firmware worker exited unexpectedly";
        assert(edge_firmware_start(config.id, &request, NULL, 0));
        edge_ws_handle_firmware_chunk(session, &chunk);
        assert(verifying == i);
        ev_run(app->loop, EVRUN_ONCE);
        assert(verifying == i + 1U && !edge_firmware_has_status(config.id));
        const uint64_t deadline = edge_monotonic_ms() + 1000U;
        pid_t pid;
        while ((pid = edge_firmware_verifier(config.id, NULL)) < 0) {
            assert(edge_process_wait_readable(notify, deadline) == 1);
            (void)edge_firmware_status_changed(notify, config.id);
        }
        assert(pid > 0);
        const int pidfd = edge_process_pidfd_open(pid);
        assert(pidfd >= 0);
        /* Reload after claiming VERIFYING, with no further download calls. */
        edge_ws_firmware_stop(session);
        memset(&session->firmware, 0, sizeof(session->firmware));
        edge_ws_firmware_init(session);
        session->websocket_open = session->identity.enrolled = false;
        edge_ws_firmware_resume(session);
        assert(!ev_is_active(&session->firmware.timer));
        session->websocket_open = session->identity.enrolled = true;
        reports = 0U;
        edge_ws_firmware_resume(session);
        assert(reports == 1U && delivered == 1U + i);
        if (i == KILL) {
            assert(kill(pid, SIGKILL) == 0);
        } else if (i == STOP) {
            assert(kill(pid, SIGSTOP) == 0);
            edge_ws_firmware_stop(session);
            /* Even a reload with no active platform session has a deadline. */
            assert(edge_process_wait_readable(pidfd, edge_monotonic_ms() + 1500U) == 1);
            memset(&session->firmware, 0, sizeof(session->firmware));
            edge_ws_firmware_init(session);
            edge_ws_firmware_resume(session);
        } else {
            edge_ws_firmware_traffic_ack(session);
            assert(reports == 2U && !edge_firmware_wait_traffic_flush(0U));
            edge_ws_firmware_traffic_ack(session);
            assert(edge_firmware_wait_traffic_flush(0U));
        }
        if (i == HANDOFF) {
            assert(edge_process_wait_readable(pidfd, edge_monotonic_ms() + 1000U) == 1);
            assert(access(OVERLAY_BINARY, F_OK) != 0 && access(FIRMWARE_IMAGE, F_OK) == 0);
            assert(access("edgenode-overlay-backup", F_OK) == 0 && edge_firmware_lock_active());
            edge_ws_firmware_stop(session);
            memset(&session->firmware, 0, sizeof(session->firmware));
            edge_ws_firmware_init(session);
            edge_ws_firmware_resume(session);
            assert(!edge_firmware_start(config.id, &request, NULL, 0));
        }
        blocked = i == REJECT;
        ev_run(app->loop, 0);
        if (blocked) {
            assert(delivered == 1U && edge_firmware_has_status(config.id));
            assert(!edge_firmware_start(config.id, &request, NULL, 0));
            blocked = false;
            edge_ws_firmware_writable(session);
        }
        assert(delivered == 2U + i && verifying == 1U + i);
        const uint64_t finish = edge_monotonic_ms() + 1000U;
        while (edge_firmware_active()) {
            assert(edge_process_wait_readable(notify, finish) == 1);
            (void)edge_firmware_status_changed(notify, config.id);
        }
        assert(!edge_firmware_has_status(config.id));
        edge_ws_firmware_resume(session);
        assert(delivered == 2U + i && access(FIRMWARE_IMAGE, F_OK) != 0);
        assert(edge_process_wait_readable(pidfd, edge_monotonic_ms() + 1000U) == 1);
        close(pidfd);
        char restored[8] = {0};
        const int fd = open(OVERLAY_BINARY, O_RDONLY);
        assert(fd >= 0 && read(fd, restored, sizeof(restored)) == 7 && close(fd) == 0);
        assert(!strcmp(restored, "current") && access(OVERLAY_BINARY, X_OK) == 0);
        assert(access("edgenode-overlay-backup", F_OK) != 0);
    }
    close(notify);

    /* No second pull while the writer is stopped, including during a
     * reload. It must lose its credit and release the lock on timeout. */
    fault = STALLED_WRITE;
    expected_error = "firmware writer timed out";
    ++expected_id;
    request.request_id.bytes[0] = chunk.request_id.bytes[0] = expected_id;
    assert(edge_firmware_start(config.id, &request, NULL, 0));
    edge_ws_handle_firmware_chunk(session, &chunk);
    iot_edge_v1_FirmwareChunkRequest pull;
    assert(!edge_firmware_chunk_request(config.id, &pull, true));
    edge_ws_firmware_stop(session);
    ev_run(app->loop, 0);
    assert(!edge_firmware_active() && access(FIRMWARE_IMAGE, F_OK) != 0);
    memset(&session->firmware, 0, sizeof(session->firmware));
    edge_ws_firmware_init(session);
    edge_ws_firmware_resume(session);
    assert(delivered == HANDOFF + 3U && !edge_firmware_has_status(config.id));
    edge_ws_firmware_stop(session);
    assert(unlink(OVERLAY_BINARY) == 0);
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    ev_loop_destroy(app->loop);
    free(app);
    assert(unlink("firmware.lock") == 0 && fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
}
