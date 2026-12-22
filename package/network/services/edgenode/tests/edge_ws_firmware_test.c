#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>

#include "edge_app_internal.h"
#include "edge_ws_handlers.h"
#include "edge_firmware.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static bool blocked;
static unsigned delivered;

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
    assert(result->request_id.size == 16U && result->request_id.bytes[0] == 3U);
    assert(result->state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
    assert(result->total_bytes == 100U && !strcmp(result->message, "source unavailable"));
    edge_protocol_release(&incoming);
    ++delivered;
    return true;
}

int main(void) {
    char directory[] = "/tmp/edgenode-ws-firmware-XXXXXX";
    const int original = open(".", O_RDONLY | O_DIRECTORY);
    assert(original >= 0 && mkdtemp(directory) && chdir(directory) == 0);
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
    ev_timer_set(&session->firmware.timer, 0., .5);
    ev_timer_start(app->loop, &session->firmware.timer);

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
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(delivered == 0U && ev_is_active(&session->firmware.timer));
    session->websocket_open = session->identity.enrolled = false;
    blocked = false;
    ev_invoke(app->loop, &session->firmware.timer, EV_TIMER);
    assert(delivered == 0U);
    session->websocket_open = session->identity.enrolled = true;
    ev_invoke(app->loop, &session->firmware.timer, EV_TIMER);
    assert(delivered == 1U && !ev_is_active(&session->firmware.timer));
    assert(!edge_firmware_has_status(config.id));

    ev_loop_destroy(app->loop);
    free(app);
    assert(unlink("firmware.lock") == 0 && fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
}
