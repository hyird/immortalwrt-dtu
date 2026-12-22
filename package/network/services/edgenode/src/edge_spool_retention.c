#include "edge_spool_internal.h"
#include "edge_spool_files.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <syslog.h>
#include <unistd.h>

#include "edge_config.h"
#include "edge_util.h"

#define EDGE_TMPFS_MIN_FREE_PERCENT 15U
#define EDGE_MAX_ACTIVE_SPOOLS (EDGE_MAX_PLATFORMS * 2U)

static edge_spool *active_spools[EDGE_MAX_ACTIVE_SPOOLS];

void edge_spool_register(edge_spool *spool) {
    if (spool == NULL)
        return;
    for (size_t index = 0U; index < EDGE_MAX_ACTIVE_SPOOLS; ++index) {
        if (active_spools[index] == spool)
            return;
    }
    for (size_t index = 0U; index < EDGE_MAX_ACTIVE_SPOOLS; ++index) {
        if (active_spools[index] == NULL) {
            active_spools[index] = spool;
            return;
        }
    }
}

void edge_spool_unregister(edge_spool *spool) {
    if (spool == NULL)
        return;
    for (size_t index = 0U; index < EDGE_MAX_ACTIVE_SPOOLS; ++index) {
        if (active_spools[index] == spool)
            active_spools[index] = NULL;
    }
}

static edge_spool *find_active_spool(const uint8_t platform_id[16]) {
    if (platform_id == NULL)
        return NULL;
    for (size_t index = 0U; index < EDGE_MAX_ACTIVE_SPOOLS; ++index) {
        edge_spool *spool = active_spools[index];
        if (spool != NULL && memcmp(spool->platform_id, platform_id, 16U) == 0)
            return spool;
    }
    return NULL;
}

static bool protected_outbox_message(const char *path) {
    size_t size = 0;
    uint8_t *bytes = spool_read_file(path, EDGENODE_MAX_WS_MESSAGE, &size, NULL);
    iot_edge_v1_Envelope *envelope = calloc(1, sizeof(*envelope));
    const char *error = NULL;
    bool protected = true;
    if (bytes && envelope && edge_protocol_decode(bytes, size, envelope, &error))
        protected = edge_protocol_outbox_priority(envelope);
    if (envelope) edge_protocol_release(envelope);
    free(envelope);
    free(bytes);
    return protected;
}

static bool is_protected_candidate(const edge_spool *spool, const char *entry_name,
                                   const char *path, off_t file_size) {
    uint8_t message_id[16];
    if (spool != NULL && edge_spool_parse_id(entry_name, message_id)) {
        const edge_memory_message *cached =
            edge_memory_outbox_find(&spool->outbox, message_id);
        if (cached != NULL && cached->payload_size == (size_t)file_size)
            return cached->priority;
    }
    return protected_outbox_message(path);
}

static bool find_oldest_outbox(char *output, size_t capacity) {
    DIR *root = opendir(EDGE_SPOOL_ROOT);
    if (root == NULL)
        return false;
    bool found = false;
    time_t oldest = 0;
    struct dirent *platform;
    while ((platform = readdir(root)) != NULL) {
        if (platform->d_name[0] == '.')
            continue;
        char platform_path[192];
        char outbox_path[224];
        if (!spool_path(platform_path, sizeof(platform_path), EDGE_SPOOL_ROOT,
                       platform->d_name) ||
            !spool_path(outbox_path, sizeof(outbox_path), platform_path, "outbox"))
            continue;
        uint8_t platform_id[16];
        const edge_spool *spool =
            edge_parse_uuid_bytes(platform->d_name, platform_id)
                ? find_active_spool(platform_id)
                : NULL;
        DIR *outbox = opendir(outbox_path);
        if (outbox == NULL)
            continue;
        struct dirent *entry;
        while ((entry = readdir(outbox)) != NULL) {
            if (entry->d_name[0] == '.')
                continue;
            char candidate[256];
            struct stat info;
            if (!spool_path(candidate, sizeof(candidate), outbox_path, entry->d_name) ||
                lstat(candidate, &info) != 0 || !S_ISREG(info.st_mode) ||
                is_protected_candidate(spool, entry->d_name, candidate, info.st_size))
                continue;
            if (!found || info.st_mtime < oldest) {
                const size_t length = strlen(candidate);
                if (length >= capacity)
                    continue;
                memcpy(output, candidate, length + 1U);
                oldest = info.st_mtime;
                found = true;
            }
        }
        closedir(outbox);
    }
    closedir(root);
    return found;
}

bool edge_spool_reserve(size_t incoming_bytes) {
    for (;;) {
        struct statvfs usage;
        if (statvfs(EDGE_SPOOL_ROOT, &usage) != 0 || usage.f_blocks == 0U)
            return false;
        const uint64_t block_size = usage.f_frsize != 0U ? usage.f_frsize : usage.f_bsize;
        const uint64_t total = (uint64_t)usage.f_blocks * block_size;
        const uint64_t available = (uint64_t)usage.f_bavail * block_size;
        const uint64_t reserve = (total * EDGE_TMPFS_MIN_FREE_PERCENT + 99U) / 100U;
        if (available >= reserve && available - reserve >= incoming_bytes)
            return true;
        char oldest[256];
        if (!find_oldest_outbox(oldest, sizeof(oldest)) || unlink(oldest) != 0) {
            syslog(LOG_ERR, "tmpfs has less than 15%% reserve and no outbox record can be removed");
            return false;
        }
        syslog(LOG_WARNING, "tmpfs reserve below 15%%; removed oldest outbox message: %s",
               oldest);
    }
}

bool edge_spool_maintain(edge_spool *spool) {
    if (spool == NULL || !edge_spool_reserve(0U))
        return false;
    (void)edge_spool_outbox_first(spool);
    return true;
}
