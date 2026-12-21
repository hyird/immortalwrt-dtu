#pragma once

#include "edge_ws.h"
#include "edge_protocol.h"

/* One workspace per application loop. Dispatch and outbox replay can nest
 * inside a send, so each path borrows a distinct envelope. */
typedef struct {
    iot_edge_v1_Envelope inbound, outbound, outbox;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
} edge_ws_buffers;

#define EDGE_WS_SEND_HIGH_WATER (64U * 1024U)

struct ev_loop *edge_ws_loop(const edge_session *session);
const edge_app_config *edge_ws_node_config(const edge_session *session);
edge_ws_buffers *edge_ws_workspace(edge_session *session);

void edge_ws_log_uuid_task(const edge_session *session, const char *type,
                           const uint8_t id[16], const char *state,
                           const char *summary);
iot_edge_v1_Envelope *edge_ws_begin_message(edge_session *session, pb_size_t tag);
iot_edge_v1_Envelope *edge_ws_begin_reply(edge_session *session, pb_size_t tag,
                                         const iot_edge_v1_Envelope *input);
bool edge_ws_send_envelope(edge_session *session,
                           iot_edge_v1_Envelope *envelope);
void edge_ws_receive(void *user, void *data, size_t size, bool binary);
