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

typedef enum {
    EDGE_TASK_UNKNOWN,
    EDGE_TASK_ACCEPTED,
    EDGE_TASK_RUNNING,
    EDGE_TASK_SUCCEEDED,
    EDGE_TASK_READBACK_MISMATCH,
    EDGE_TASK_DEVICE_OFFLINE,
    EDGE_TASK_TIMED_OUT,
    EDGE_TASK_REJECTED,
    EDGE_TASK_FAILED,
    EDGE_TASK_RECEIVING,
    EDGE_TASK_VERIFYING,
    EDGE_TASK_FLASHING,
} edge_task_state;

void edge_ws_log_uuid_task(const edge_session *session, const char *type,
                           const uint8_t id[16], edge_task_state state,
                           const char *summary);
iot_edge_v1_Envelope *edge_ws_begin_message(edge_session *session, pb_size_t tag);
iot_edge_v1_Envelope *edge_ws_begin_reply(edge_session *session, pb_size_t tag,
                                         const iot_edge_v1_Envelope *input);
bool edge_ws_send_envelope(edge_session *session,
                           iot_edge_v1_Envelope *envelope);
/* Configuration and gateway receipts may be deferred, never re-executed. */
void edge_ws_send_result(edge_session *session, const iot_edge_v1_Envelope *envelope);
bool edge_ws_send_wire(edge_session *session, const uint8_t *wire, size_t size, pb_size_t tag);
bool edge_ws_admit(const edge_session *session, const iot_edge_v1_Envelope *envelope);
void edge_ws_outbox_sent(edge_session *session);
void edge_ws_receive(void *user, void *data, size_t size, bool binary);
