#include "edge_spool_internal.h"
#include "edge_spool_files.h"
#include "edge_spool_space.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include "edge_syslog.h"
#include <unistd.h>

#include "edge_config.h"
#include "edge_util.h"

#define EDGE_MAX_ACTIVE_SPOOLS (EDGE_MAX_PLATFORMS * 2U)
#define SCAN_BUDGET 32U
#define PAGE_ENTRIES 64U

/* A pressure episode indexes names, never payloads or pointers into sessions.
 * Keep the unconsumed suffix across small admissions at the reserve boundary.
 * A new generation is scanned only after the old one drains. */
typedef struct {
    uint8_t platform[16], id[16];
    struct timespec modified;
    ino_t inode;
} candidate;

static struct {
    DIR *root, *directory;
    char path[224];
    uint8_t platform[16];
    candidate **pages;
    size_t count, capacity, incoming;
    bool pending, complete, additions, discarding;
} retention;
static edge_spool *active_spools[EDGE_MAX_ACTIVE_SPOOLS];

static void close_scan(void) {
    if (retention.directory) closedir(retention.directory);
    if (retention.root) closedir(retention.root);
    retention.directory = retention.root = NULL;
}

static void discard_index(size_t budget) {
    close_scan();
    retention.complete = false;
    while (retention.count && budget--) {
        const size_t page = (retention.count - 1U) / PAGE_ENTRIES;
        free(retention.pages[page]);
        retention.count = page * PAGE_ENTRIES;
    }
    retention.discarding = retention.count != 0U;
    if (!retention.discarding) {
        free(retention.pages);
        retention.pages = NULL;
        retention.capacity = 0U;
    }
}

static edge_spool *owner(void) {
    for (size_t i = 0; i < EDGE_MAX_ACTIVE_SPOOLS; ++i)
        if (active_spools[i] && active_spools[i]->schedule) return active_spools[i];
    return NULL;
}

static void schedule_global(void) {
    if (!retention.pending && !retention.discarding) return;
    edge_spool *spool = owner();
    if (spool) spool->schedule(spool->context);
}

void edge_spool_set_maintenance(edge_spool *spool, void (*schedule)(void *), void *context) {
    spool->schedule = schedule;
    spool->context = context;
    if (schedule && (spool->pending_room || spool->resume_delivery)) schedule(context);
    schedule_global();
}

void edge_spool_register(edge_spool *spool) {
    for (size_t i = 0; i < EDGE_MAX_ACTIVE_SPOOLS; ++i) {
        if (!active_spools[i]) {
            active_spools[i] = spool;
            return;
        }
    }
}

void edge_spool_unregister(edge_spool *spool) {
    bool live = false;
    for (size_t i = 0; i < EDGE_MAX_ACTIVE_SPOOLS; ++i) {
        if (active_spools[i] == spool) active_spools[i] = NULL;
        if (active_spools[i]) live = true;
    }
    if (!live) {
        discard_index(SIZE_MAX);
        memset(&retention, 0, sizeof(retention));
    } else schedule_global();
}

void edge_spool_regular_added(void) {
    retention.additions = true;
}

static bool older(const struct timespec *a, const struct timespec *b) {
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

/* Page the min-heap so growing it never requires a second copy of all IDs. */
static candidate *at(size_t index) {
    return &retention.pages[index / PAGE_ENTRIES][index % PAGE_ENTRIES];
}

static bool insert(const candidate *entry) {
    size_t pos = retention.count;
    if (pos % PAGE_ENTRIES == 0U) {
        const size_t page = pos / PAGE_ENTRIES;
        if (page == retention.capacity) {
            size_t capacity = page ? page * 2U : 8U;
            candidate **pages = realloc(retention.pages, capacity * sizeof(*pages));
            if (!pages) return false;
            retention.pages = pages;
            retention.capacity = capacity;
        }
        retention.pages[page] = malloc(PAGE_ENTRIES * sizeof(*entry));
        if (!retention.pages[page]) return false;
    }
    ++retention.count;
    while (pos) {
        const size_t parent = (pos - 1U) / 2U;
        if (!older(&entry->modified, &at(parent)->modified)) break;
        *at(pos) = *at(parent);
        pos = parent;
    }
    *at(pos) = *entry;
    return true;
}

static void remove_oldest(void) {
    size_t pos = 0U;
    const size_t count = --retention.count;
    const candidate *last = at(count);
    while (pos < count / 2U) {
        size_t child = pos * 2U + 1U;
        if (child + 1U < count && older(&at(child + 1U)->modified, &at(child)->modified))
            ++child;
        if (!older(&at(child)->modified, &last->modified)) break;
        *at(pos) = *at(child);
        pos = child;
    }
    if (pos != count) *at(pos) = *last;
    if (count % PAGE_ENTRIES == 0U) free(retention.pages[count / PAGE_ENTRIES]);
}

/* Scan one directory entry, including skipped entries, per unit of work.
 * A failed/incomplete scan never authorizes out-of-order deletion. */
static bool scan_one(void) {
    if (!retention.root) {
        retention.root = opendir(EDGE_SPOOL_ROOT);
        if (!retention.root) return false;
        retention.additions = false;
    }
    errno = 0;
    const struct dirent *entry = readdir(retention.directory ? retention.directory : retention.root);
    if (!entry) {
        if (errno) return false;
        if (retention.directory) {
            closedir(retention.directory);
            retention.directory = NULL;
        } else {
            close_scan();
            retention.complete = true;
        }
        return true;
    }
    if (!retention.directory) {
        if (!edge_parse_uuid_bytes(entry->d_name, retention.platform)) return true;
        char platform[192];
        if (!spool_path(platform, sizeof(platform), EDGE_SPOOL_ROOT, entry->d_name) ||
            !spool_path(retention.path, sizeof(retention.path), platform, "outbox")) return false;
        retention.directory = opendir(retention.path);
        return retention.directory || errno == ENOENT;
    }
    candidate item;
    if (!edge_spool_parse_id(entry->d_name, item.id)) return true;
    char path[256];
    struct stat info;
    if (!spool_path(path, sizeof(path), retention.path, entry->d_name)) return false;
    if (lstat(path, &info) != 0) return errno == ENOENT;
    if (!S_ISREG(info.st_mode)) return true;
    memcpy(item.platform, retention.platform, sizeof(item.platform));
    item.modified = info.st_mtim;
    item.inode = info.st_ino;
    return insert(&item);
}

typedef enum { KEEP, REMOVE, DEFER } decision;

static decision classify(const candidate *item, const char *path, off_t size) {
    bool known = false;
    for (size_t i = 0; i < EDGE_MAX_ACTIVE_SPOOLS; ++i) {
        const edge_spool *spool = active_spools[i];
        if (!spool || memcmp(spool->platform_id, item->platform, 16U)) continue;
        const edge_memory_message *cached = edge_memory_outbox_find(&spool->outbox, item->id);
        if (!cached || cached->payload_size != (size_t)size) continue;
        /* Reload may temporarily have two live sessions for this platform. */
        if (cached->priority) return KEEP;
        known = true;
    }
    if (known) return REMOVE;
    /* Inactive platforms have no cache. Decode only at the heap root. */
    size_t length;
    bool invalid;
    uint8_t *bytes = spool_read_file(path, EDGENODE_MAX_WS_MESSAGE, &length, &invalid);
    if (!bytes) return invalid ? KEEP : DEFER;
    iot_edge_v1_Envelope *envelope = malloc(sizeof(*envelope));
    decision action = DEFER;
    if (envelope) {
        const edge_outbox_decode_result result = edge_protocol_decode_outbox(bytes, length, envelope, NULL);
        if (result == EDGE_OUTBOX_DECODE_OK) {
            action = edge_protocol_outbox_priority(envelope) ? KEEP : REMOVE;
            edge_protocol_release(envelope);
        } else if (result == EDGE_OUTBOX_DECODE_INVALID) {
            action = KEEP;
        }
        free(envelope);
    }
    free(bytes);
    return action;
}

static bool evict_one(const candidate *item) {
    char uuid[37], platform[192], directory[224], name[36], path[256];
    edge_format_uuid_bytes(item->platform, uuid);
    edge_spool_id_name(item->id, name);
    if (!spool_path(platform, sizeof(platform), EDGE_SPOOL_ROOT, uuid) ||
        !spool_path(directory, sizeof(directory), platform, "outbox") ||
        !spool_path(path, sizeof(path), directory, name)) return false;
    /* A delayed candidate may have been ACKed, evicted locally, or replaced. */
    struct stat info;
    if (lstat(path, &info) != 0) return errno == ENOENT;
    if (!S_ISREG(info.st_mode) || info.st_ino != item->inode ||
        info.st_mtim.tv_sec != item->modified.tv_sec ||
        info.st_mtim.tv_nsec != item->modified.tv_nsec) return true;
    const decision action = classify(item, path, info.st_size);
    if (action != REMOVE) return action == KEEP;
    if (unlink(path) != 0 && errno != ENOENT) return false;
    for (size_t i = 0; i < EDGE_MAX_ACTIVE_SPOOLS; ++i) {
        edge_spool *spool = active_spools[i];
        if (!spool || memcmp(spool->platform_id, item->platform, 16U)) continue;
        const size_t flights = spool->outbox.in_flight;
        (void)edge_memory_outbox_ack(&spool->outbox, item->id);
        if (flights != spool->outbox.in_flight) edge_spool_resume_delivery(spool);
    }
    return true;
}

typedef enum { SPACE_UNKNOWN, SPACE_LOW, SPACE_READY, SPACE_RECOVERED } space_state;

static space_state space_for(size_t incoming) {
    struct statvfs usage;
    if (statvfs(EDGE_SPOOL_ROOT, &usage) != 0 || !usage.f_blocks) return SPACE_UNKNOWN;
    uint64_t unit = usage.f_frsize ? usage.f_frsize : usage.f_bsize;
    if (!unit) return SPACE_UNKNOWN;
    const uint64_t blocks = usage.f_blocks;
    const uint64_t reserve = edge_tmpfs_reserved_blocks(blocks);
    const uint64_t needed = incoming / unit + (incoming % unit != 0U);
    if (needed > blocks - reserve) return SPACE_UNKNOWN;
    if (usage.f_bavail < reserve + needed) return SPACE_LOW;
    const uint64_t spare = usage.f_bavail - reserve - needed;
    return spare >= (EDGENODE_MAX_WS_MESSAGE - 1U) / unit + 1U ? SPACE_RECOVERED : SPACE_READY;
}

bool edge_spool_reserve(size_t incoming_bytes) {
    const space_state state = space_for(incoming_bytes);
    if (state == SPACE_LOW && (!retention.complete || retention.count || retention.additions)) {
        retention.pending = true;
        if (incoming_bytes > retention.incoming) retention.incoming = incoming_bytes;
        schedule_global();
    } else if (state == SPACE_RECOVERED && !retention.pending && retention.count) {
        /* Release idle snapshots once new messages no longer need eviction. */
        retention.discarding = true;
        schedule_global();
    }
    return state == SPACE_READY || state == SPACE_RECOVERED;
}

static void maintain_global(void) {
    space_state state = space_for(retention.incoming);
    if (state == SPACE_LOW && !retention.complete) {
        for (unsigned i = 0; i < SCAN_BUDGET && !retention.complete; ++i) {
            if (!scan_one()) {
                retention.pending = false;
                retention.incoming = 0U;
                discard_index(EDGE_SPOOL_EVICTION_BUDGET);
                edge_syslog(LOG_ERR, "cannot index tmpfs outbox for retention");
                return;
            }
        }
        if (!retention.complete) return;
    }
    for (unsigned i = 0; i < EDGE_SPOOL_EVICTION_BUDGET && state == SPACE_LOW &&
         retention.count; ++i) {
        if (!evict_one(at(0))) {
            edge_syslog(LOG_ERR, "cannot remove oldest tmpfs outbox message");
            state = SPACE_UNKNOWN;
            break;
        }
        remove_oldest();
        state = space_for(retention.incoming);
    }
    if (!retention.count && retention.additions) retention.complete = false;
    if (state == SPACE_LOW && (retention.count || !retention.complete)) return;
    retention.pending = false;
    retention.incoming = 0U;
    if (retention.root || state == SPACE_RECOVERED) discard_index(EDGE_SPOOL_EVICTION_BUDGET);
    if (state == SPACE_LOW)
        edge_syslog(LOG_WARNING, "tmpfs below 15%% reserve; no more evictable outbox messages");
}

void edge_spool_maintenance_step(edge_spool *spool) {
    const edge_spool *worker = owner();
    if (spool->pending_room) {
        (void)edge_spool_make_room(spool, spool->pending_room);
    } else if (!worker || spool == worker) {
        if (retention.discarding) discard_index(EDGE_SPOOL_EVICTION_BUDGET);
        else if (retention.pending) maintain_global();
    }
    schedule_global();
}

bool edge_spool_maintain(edge_spool *spool) {
    return spool && edge_spool_reserve(0U);
}
