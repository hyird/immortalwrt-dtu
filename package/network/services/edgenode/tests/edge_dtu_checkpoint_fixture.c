#include "edge_protocol.h"
#include "edge_spool.h"
#include "edge.pb.h"
#include "edge_util.h"
#include "edge_sha256.h"
#include <pb_encode.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

static void require(bool ok, const char *reason) {
    if (!ok) { fprintf(stderr, "%s\n", reason); exit(1); }
}

enum interruption { NONE, PROMOTED, PUBLISHED };
static enum interruption interrupt;
static bool fail_alloc;

void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size) {
    if (fail_alloc && size == sizeof(edge_memory_config_item)) {
        fail_alloc = false;
        errno = ENOMEM;
        return NULL;
    }
    return __real_calloc(count, size);
}

int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to) {
    int result = __real_rename(from, to);
    if (!result && ((interrupt == PROMOTED && strstr(from, "/staging") && strstr(to, "/active")) ||
                    (interrupt == PUBLISHED && !strncmp(to, EDGE_DTU_CONFIG_ROOT "/",
                                                         sizeof(EDGE_DTU_CONFIG_ROOT)))))
        _exit(74); /* Neither the writer nor its supervisor can do cleanup. */
    return result;
}

static bool rollback_called, fail_rollback;

static bool resolve(const char *directory, bool rollback) {
    (void)directory;
    rollback_called = rollback;
    return !rollback || !fail_rollback;
}

static void check_replay(const edge_spool *spool, uint64_t revision, const uint8_t digest[32],
                         edge_config_replay expected) {
    iot_edge_v1_Envelope envelope = iot_edge_v1_Envelope_init_zero;
    envelope.which_payload = iot_edge_v1_Envelope_config_commit_tag;
    envelope.payload.config_commit.revision = revision;
    envelope.payload.config_commit.sha256.size = 32;
    memcpy(envelope.payload.config_commit.sha256.bytes, digest, 32);
    require(edge_protocol_config_replay(&envelope, spool->active_config.revision,
                                        spool->active_config.digest) == expected,
            "replayed commit had the wrong disposition");
}

static void sign_item(iot_edge_v1_ConfigItem *item, uint8_t wire[EDGENODE_MAX_WS_MESSAGE]) {
    item->sha256.size = 0;
    pb_ostream_t output = pb_ostream_from_buffer(wire, EDGENODE_MAX_WS_MESSAGE);
    require(pb_encode(&output, iot_edge_v1_ConfigItem_fields, item), "encode failed");
    require(!edge_sha256(wire, output.bytes_written, item->sha256.bytes, 0), "hash failed");
    item->sha256.size = 32;
}

static bool commit_snapshot(edge_spool *spool, uint64_t revision, const uint8_t digest[32]) {
    return edge_spool_config_persist(spool, revision, digest) &&
           edge_memory_config_commit(&spool->active_config, &spool->staging_config, revision, digest);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    uint8_t id[16] = {1};
    edge_spool spool;
    edge_checkpoint *checkpoint = malloc(sizeof(*checkpoint));
    require(checkpoint != NULL, "cannot allocate checkpoint");
    const char *action = argv[1];
    const bool emfile = !strcmp(action, "emfile");
    fail_alloc = !strcmp(action, "enomem");
    fail_rollback = !strcmp(action, "rollback_failure");
    if (emfile || fail_alloc || fail_rollback) {
        struct rlimit original;
        if (emfile) {
            require(!getrlimit(RLIMIT_NOFILE, &original), "cannot read descriptor limit");
            struct rlimit limit = original;
            limit.rlim_cur = 0;
            require(!setrlimit(RLIMIT_NOFILE, &limit), "cannot exhaust descriptors");
        }
        const bool restored = edge_spool_read_checkpoint(id, checkpoint, resolve);
        if (emfile)
            require(!setrlimit(RLIMIT_NOFILE, &original), "cannot restore descriptor limit");
        require(!restored && !fail_alloc && rollback_called == fail_rollback,
                "failed restore mutated the snapshot");
        free(checkpoint);
        return 0;
    }
    require(edge_spool_read_checkpoint(id, checkpoint, resolve), "snapshot recovery failed");
    require(rollback_called == !strcmp(action, "rolled_back"), "wrong gateway recovery decision");
    require(edge_spool_open(&spool, id, 4096), "spool initialization failed");
    require(edge_spool_restore_checkpoint(&spool, checkpoint), "checkpoint restore failed");
    free(checkpoint);
    uint64_t revision = strtoull(argv[2], NULL, 10);
    if (!strcmp(action, "read") || !strcmp(action, "rolled_back")) {
        require(spool.active_config.revision == revision, "checkpoint revision differs");
        edge_spool_free(&spool);
        return 0;
    }
    const bool empty = !strcmp(action, "empty") || !strcmp(action, "interrupt_empty");
    iot_edge_v1_ConfigItem item = iot_edge_v1_ConfigItem_init_zero;
    item.revision = revision;
    item.kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DTU;
    item.which_item = iot_edge_v1_ConfigItem_dtu_tag;
    item.item.dtu.channel_id.size = 16;
    item.item.dtu.enabled = true;
    item.item.dtu.south_mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    snprintf(item.item.dtu.name, sizeof(item.item.dtu.name), "test");
    snprintf(item.item.dtu.south_host, sizeof(item.item.dtu.south_host), "127.0.0.1");
    snprintf(item.item.dtu.north_host, sizeof(item.item.dtu.north_host), "127.0.0.1");
    item.item.dtu.south_port = 5000;
    item.item.dtu.north_port = 9000;
    item.item.dtu.max_clients = 3;
    item.item.dtu.queue_bytes = 4096;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE], digest[32];
    sign_item(&item, wire);
    require(!edge_sha256(item.sha256.bytes, empty ? 0 : 32, digest, 0), "snapshot hash failed");
    if (!strcmp(action, "ack")) {
        check_replay(&spool, revision, digest, EDGE_CONFIG_REPLAY_ACK);
        edge_spool_free(&spool);
        return 0;
    }
    check_replay(&spool, revision, digest, EDGE_CONFIG_NOT_REPLAY);
    require(edge_spool_config_begin(&spool, revision, empty ? 0 : 1, digest), "begin failed");
    const uint64_t previous = spool.active_config.revision;
    if (!empty) {
        require(!edge_spool_config_valid(&spool, revision, digest), "incomplete snapshot accepted");
        item.sha256.bytes[0] ^= 1U;
        require(!edge_spool_config_put(&spool, &item, wire, sizeof(wire)), "corrupt item accepted");
        item.sha256.bytes[0] ^= 1U;
        require(edge_spool_config_put(&spool, &item, wire, sizeof(wire)), "put failed");
        require(edge_spool_config_valid(&spool, revision, digest), "valid item not ready");

        /* A replacement can be internally valid but differ from ConfigBegin. */
        ++item.item.dtu.north_port;
        sign_item(&item, wire);
        require(edge_spool_config_put(&spool, &item, wire, sizeof(wire)), "replacement failed");
        require(!edge_spool_config_valid(&spool, revision, digest), "stale preflight accepted");
        require(!commit_snapshot(&spool, revision, digest), "unexpected snapshot accepted");
        --item.item.dtu.north_port;
        sign_item(&item, wire);
        require(edge_spool_config_put(&spool, &item, wire, sizeof(wire)), "correction failed");
    }
    require(!edge_spool_config_valid(&spool, revision + 1, digest), "wrong revision accepted");
    digest[0] ^= 1U;
    require(!edge_spool_config_valid(&spool, revision, digest), "wrong commit digest accepted");
    require(!commit_snapshot(&spool, revision, digest), "corrupt digest accepted");
    digest[0] ^= 1U;
    require(edge_spool_config_valid(&spool, revision, digest), "snapshot not ready after correction");
    require(spool.active_config.revision == previous, "preflight changed active config");
    if (!strcmp(action, "interrupt") || !strcmp(action, "interrupt_empty"))
        interrupt = PROMOTED;
    else if (!strcmp(action, "published"))
        interrupt = PUBLISHED;
    bool committed = commit_snapshot(&spool, revision, digest);
    const bool retry_publish = !strcmp(argv[1], "retry_publish");
    const bool retry = !strcmp(argv[1], "retry") || retry_publish;
    require(committed == (strcmp(argv[1], "reject") != 0 && !retry), "unexpected commit result");
    if (!committed)
        require(spool.active_config.revision == previous &&
                edge_spool_config_valid(&spool, revision, digest),
                "failed checkpoint changed active config or lost staging");
    if (retry) {
        if (retry_publish) {
            char uuid[37], path[192];
            edge_format_uuid_bytes(id, uuid);
            snprintf(path, sizeof(path), "%s/%s", EDGE_DTU_CONFIG_ROOT, uuid);
            require(remove(path) == 0, "cannot unblock checkpoint publication");
        } else {
            require(remove(EDGE_DTU_CONFIG_ROOT) == 0, "cannot unblock checkpoint directory");
        }
        require(commit_snapshot(&spool, revision, digest), "checkpoint retry failed");
    }
    edge_spool_free(&spool);
    return 0;
}
