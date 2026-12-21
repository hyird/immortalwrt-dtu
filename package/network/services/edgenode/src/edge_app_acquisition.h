#pragma once

#include "edge_app.h"

struct edge_session;

typedef enum {
    EDGE_APPLY_OK,
    EDGE_APPLY_CONFIG,
    EDGE_APPLY_RUNTIME,
    EDGE_APPLY_GATEWAY,
    EDGE_APPLY_IO_BUSY,
} edge_apply_result;

edge_apply_result edge_app_apply(edge_app *app, struct edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size);
