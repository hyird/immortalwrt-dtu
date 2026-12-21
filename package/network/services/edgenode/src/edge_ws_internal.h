#pragma once

#include "edge_app_internal.h"

void edge_ws_log_uuid_task(const edge_session *session, const char *type,
                           const uint8_t id[16], const char *state,
                           const char *summary);
bool edge_ws_init_envelope(edge_session *session,
                           iot_edge_v1_Envelope *envelope);
bool edge_ws_send_envelope(edge_session *session,
                           iot_edge_v1_Envelope *envelope);
void edge_ws_receive(void *user, void *data, size_t size, bool binary);
