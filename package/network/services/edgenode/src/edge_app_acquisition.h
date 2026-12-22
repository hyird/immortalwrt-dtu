#pragma once

#include "edge_app.h"

struct edge_session;

typedef enum {
    EDGE_APPLY_OK,
    EDGE_APPLY_PENDING,
    EDGE_APPLY_CONFIG,
    EDGE_APPLY_RUNTIME,
    EDGE_APPLY_GATEWAY,
    EDGE_APPLY_IO_BUSY,
} edge_apply_result;

bool edge_app_acquisition_busy(const edge_app *app);
bool edge_app_commit_pending(const struct edge_session *session);
void edge_ws_config_complete(struct edge_session *session, uint64_t revision,
                             edge_apply_result result, const char *error);
edge_apply_result edge_app_apply(edge_app *app, struct edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size);
