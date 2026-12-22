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
    } else {
        assert(result->state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
        assert(!strcmp(result->message, expected_error));
        ++delivered;
    }
    edge_protocol_release(&incoming);
    return true;
}

int main(void) {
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
    for (unsigned i = 0; i < 2U; ++i) {
        expected_id = (uint8_t)(4U + i);
        request.request_id.bytes[0] = chunk.request_id.bytes[0] = expected_id;
        expected_error = i ? "firmware worker exited unexpectedly" :
                             "sysupgrade rejected firmware during validation";
        assert(edge_firmware_start(config.id, &request, NULL, 0));
        edge_ws_handle_firmware_chunk(session, &chunk);
        assert(verifying == i + 1U && !edge_firmware_has_status(config.id));
        const pid_t pid = edge_firmware_verifier(config.id, NULL);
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
        if (i) {
            assert(kill(pid, SIGKILL) == 0);
        } else {
            edge_ws_firmware_traffic_ack(session);
            assert(reports == 2U && !edge_firmware_wait_traffic_flush(0U));
            edge_ws_firmware_traffic_ack(session);
            assert(edge_firmware_wait_traffic_flush(0U));
        }
        blocked = i == 0U;
        ev_run(app->loop, 0);
        if (blocked) {
            assert(delivered == 1U && edge_firmware_has_status(config.id));
            assert(!edge_firmware_start(config.id, &request, NULL, 0));
            blocked = false;
            edge_ws_firmware_writable(session);
        }
        assert(delivered == 2U + i && verifying == 1U + i);
        assert(!edge_firmware_has_status(config.id) && !edge_firmware_active());
        edge_ws_firmware_resume(session);
        assert(delivered == 2U + i && access(FIRMWARE_IMAGE, F_OK) != 0);
        assert(edge_process_wait_readable(pidfd, edge_monotonic_ms() + 1000U) == 1);
        close(pidfd);
        assert(waitpid(pid, NULL, WNOHANG) == pid);
    }
    edge_ws_firmware_stop(session);
    ev_loop_destroy(app->loop);
    free(app);
    assert(unlink("firmware.lock") == 0 && fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
}
