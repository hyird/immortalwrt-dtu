#include "edge_spool_internal.h"
#include "edge_spool_files.h"
#include "edge_file.h"
#include <unistd.h>

#include <string.h>

#include "edge_util.h"

bool edge_spool_write(const char *directory, const char *name,
                      const uint8_t *data, size_t size) {
    spool_file file;
    if (!edge_spool_reserve(size) || !spool_file_open(&file, directory, name))
        return false;
    /* Runtime staging and outbox live in tmpfs. Only flash checkpoints
     * require fsync, a backup inode and directory durability. */
    const bool written = spool_file_write(&file, data, size);
    const bool closed = close(file.fd) == 0;
    return edge_file_publish(file.path, file.temporary, written && closed);
}

bool edge_spool_init(edge_spool *spool, const uint8_t platform_id[16],
                     size_t outbox_maximum_bytes) {
    if (spool == NULL || platform_id == NULL || outbox_maximum_bytes == 0U)
        return false;
    memset(spool, 0, sizeof(*spool));
    memcpy(spool->platform_id, platform_id, 16U);
    char uuid[37];
    edge_format_uuid_bytes(platform_id, uuid);
    if (!spool_mkdir(EDGE_SPOOL_ROOT) ||
        !spool_path(spool->directory, sizeof(spool->directory), EDGE_SPOOL_ROOT, uuid) ||
        !spool_mkdir(spool->directory) || !edge_spool_restore_config(spool, uuid) ||
        !edge_spool_restore_outbox(spool, outbox_maximum_bytes)) {
        edge_spool_free(spool);
        return false;
    }
    edge_spool_register(spool);
    return true;
}

void edge_spool_free(edge_spool *spool) {
    if (spool == NULL)
        return;
    edge_spool_unregister(spool);
    edge_memory_config_free(&spool->staging_config);
    edge_memory_config_free(&spool->active_config);
    edge_memory_outbox_free(&spool->outbox);
    memset(spool, 0, sizeof(*spool));
}
