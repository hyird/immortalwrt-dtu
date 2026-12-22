#pragma once

#include "edge_config.h"

struct ev_loop;
typedef struct edge_app edge_app;

edge_app *edge_app_create(struct ev_loop *loop, const edge_app_config *config);
void edge_app_start(edge_app *app);
/* Stop accepting new commits. Only in-flight writers and their recovery
 * callbacks must finish before the application can be destroyed. */
bool edge_app_draining(edge_app *app);
void edge_app_destroy(edge_app *app);
