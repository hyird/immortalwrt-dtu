#include "edge_app_internal.h"
#include "edge_sha256.h"
#include "edge_spool_files.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "edge_ws_transport_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* Use the actual publication child, but hold its completion until after the
 * second connection has replayed the request. No scheduling race or sleep. */
static void check_receipts(bool fail) {
    edge_app_config config = {.platform_count = 1, .platforms = {{.id = {1}}}};
    edge_app *app = edge_app_create(EV_DEFAULT, &config);
    assert(app);
    edge_session *session = app->sessions;
    session->app = app;
    session->platform.config = app->config.platforms;
    edge_spool *spool = &session->platform.spool;
    assert(edge_spool_open(spool, session->platform.config->id, 4096));
    app->acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .context = app, .callbacks = edge_ws_acquisition_callbacks});
    assert(app->acquisition);
    session->websocket_open = session->identity.enrolled = true;
    session->identity.node_id[0] = 2;
    session->identity.epoch = session->connection_generation = 1;
    uint8_t digest[32];
    assert(!edge_sha256((const uint8_t *)"", 0, digest, 0));
    assert(edge_spool_config_begin(spool, 7, 0, digest));
    if (fail) {
        char path[256];
        assert(spool_path(path, sizeof(path), spool->directory, "staging/commit.pb"));
        assert(!mkdir(path, 0700));
    }
    iot_edge_v1_Envelope *input = &app->messages.inbound;
    input->which_payload = iot_edge_v1_Envelope_config_commit_tag;
    iot_edge_v1_ConfigCommit *commit = &input->payload.config_commit;
    commit->revision = 7;
    commit->sha256.size = sizeof(digest);
    memcpy(commit->sha256.bytes, digest, sizeof(digest));
    edge_ws_handle_config(session, input);
    assert(edge_task_active(&app->publication));
    const pid_t writer = app->publication.child.pid;

    edge_ws_bridge *bridge = calloc(1, sizeof(*bridge));
    assert(bridge);
    *bridge = (edge_ws_bridge){.loop = app->loop, .connected = true, .polling = true,
                              .fd = -1, .limit = EDGENODE_MAX_WS_MESSAGE};
    session->transport.worker = bridge;
    ++session->connection_generation;
    ++session->identity.epoch;
    /* Credit for frames already handed to IPC, not yet written to the wire. */
    bridge->queue.packets = fail ? EDGE_WS_QUEUE_PACKETS : 16;
    bridge->queue.bytes = fail ? EDGE_WS_QUEUE_PACKETS : EDGE_WS_QUEUE_LIMIT;
    commit->sha256.bytes[0] ^= 1;
    edge_ws_handle_config(session, input);
    commit->sha256.bytes[0] ^= 1;
    edge_ws_handle_config(session, input);
    assert(app->publication.child.pid == writer && app->commit_count == 1);
    while (edge_app_commit_pending(session))
        ev_run(app->loop, EVRUN_ONCE);
    assert(spool->active_config.revision == (fail ? 0U : 7U));
    edge_ws_clear_report_snapshots(session);

    *input = (iot_edge_v1_Envelope)iot_edge_v1_Envelope_init_zero;
    input->which_payload = iot_edge_v1_Envelope_modbus_gateway_request_tag;
    const uint8_t request_id[16] = {42};
    edge_protocol_set_id(&input->payload.modbus_gateway_request.request_id, request_id);
    edge_ws_handle_gateway_request(session, input);
    assert(!bridge->closing && !bridge->queue.head);
    bridge->queue = (edge_ws_queue){0};
    edge_ws_report_transport_writable(session);
    edge_ws_report_transport_writable(session);
    assert(bridge->queue.packets == 3 && !bridge->results.head);
    size_t index = 0;
    for (edge_ws_packet *p = bridge->queue.head; p; p = p->next, ++index) {
        const char *error = NULL;
        assert(edge_protocol_decode(p->bytes, p->size, input, &error));
        assert(input->session_epoch == session->identity.epoch);
        if (!index || (index == 1 && fail)) {
            assert(input->which_payload == iot_edge_v1_Envelope_config_rejected_tag);
            assert(input->payload.config_rejected.revision == 7);
            assert(!strcmp(input->payload.config_rejected.code,
                           index ? "config_commit_invalid" : "config_replay_conflict"));
        } else if (index == 1) {
            assert(input->which_payload == iot_edge_v1_Envelope_config_applied_tag);
            assert(input->payload.config_applied.revision == 7);
            assert(!memcmp(input->payload.config_applied.sha256.bytes, digest, sizeof(digest)));
        } else {
            assert(input->which_payload == iot_edge_v1_Envelope_modbus_gateway_result_tag);
            assert(input->payload.modbus_gateway_result.success);
            assert(edge_protocol_same_id(&input->payload.modbus_gateway_result.request_id, request_id));
        }
        edge_protocol_release(input);
    }
    assert(index == 3 && !edge_app_acquisition_busy(app));
    bridge->polling = false;
    edge_ws_transport_destroy(&session->transport);
    edge_app_destroy(app);
    assert(spool_remove_tree(EDGE_RUNTIME_DIR));
}

int main(void) {
    char directory[] = "/tmp/edge-receipts-XXXXXX";
    assert(mkdtemp(directory) && !chdir(directory));
    check_receipts(false);
    check_receipts(true);
    ev_default_destroy();
    assert(!chdir("/") && !rmdir(directory));
    puts("PASS: replay during publication and ordered configuration/gateway receipts");
}
