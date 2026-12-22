#include "edge_platform.h"
#include "log.h"
#include "edge_syslog.h"

bool edge_platform_open(edge_platform *platform, const edge_platform_config *config,
                        const edge_checkpoint *checkpoint) {
    platform->config = config;
    if (!edge_spool_open(&platform->spool, config->id, config->outbox_max_bytes) ||
        !edge_spool_restore_checkpoint(&platform->spool, checkpoint))
        return false;
    const edge_memory_config_set *active = &platform->spool.active_config;
    char error[256];
    if (!active->revision || edge_runtime_config_load(&platform->runtime_config, active,
                                                       error, sizeof(error)))
        return true;
    edge_syslog(LOG_ERR, "platform %s active config rejected: %s", config->name, error);
    edge_log_local_fault(config->id, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 5U);
    return false;
}

void edge_platform_close(edge_platform *platform) {
    edge_runtime_config_free(&platform->runtime_config);
    edge_spool_free(&platform->spool);
}
