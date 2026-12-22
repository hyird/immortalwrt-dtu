#pragma once

#include "edge_config.h"
#include "edge_runtime_config.h"
#include "edge_spool.h"

/* Retained across connection attempts and session epochs. */
typedef struct {
    const edge_platform_config *config;
    edge_spool spool;
    edge_runtime_config runtime_config;
} edge_platform;

bool edge_platform_open(edge_platform *platform, const edge_platform_config *config,
                        const edge_checkpoint *checkpoint);
void edge_platform_close(edge_platform *platform);
