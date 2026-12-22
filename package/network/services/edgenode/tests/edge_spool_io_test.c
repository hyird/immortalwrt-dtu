#include "edge_protocol.h"
#include "edge_spool.h"
#include "edge_util.h"
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void require(bool ok, const char *reason) {
    if (!ok) { fprintf(stderr, "%s\n", reason); exit(1); }
}

static bool restore(edge_spool *spool, const uint8_t platform[16], size_t maximum) {
    if (!edge_spool_open(spool, platform, maximum)) return false;
    edge_restore_result result;
    do {
        const size_t before = spool->outbox.count;
        result = edge_spool_restore_step(spool);
        require(spool->outbox.count - before <= 16U, "unbounded backlog batch");
    } while (result == EDGE_RESTORE_MORE);
    if (result == EDGE_RESTORE_DONE) return true;
    edge_spool_free(spool);
    return false;
}

#ifdef __linux__
enum failure { NONE, OPEN_FILE, READ_FILE, FILE_BUFFER, DECODE_FIELD, CACHE_ENTRY };
static enum failure fault;
static size_t wire_size;

static struct {
    edge_spool *active;
    size_t goal, reads;
    char cold[232];
    bool scheduled;
} pressure;

static size_t remaining(void) {
    return pressure.active[0].outbox.count + pressure.active[1].outbox.count +
        (access(pressure.cold, F_OK) == 0);
}

int __real_statvfs(const char *path, struct statvfs *usage);
int __wrap_statvfs(const char *path, struct statvfs *usage) {
    if (!pressure.active || strcmp(path, EDGE_SPOOL_ROOT)) return __real_statvfs(path, usage);
    /* Each small file consumes a block. Leave exactly the required reserve
     * once the target number of live records remains. */
    *usage = (struct statvfs){.f_blocks = 1000, .f_frsize = 4096,
                              .f_bavail = 150U + pressure.goal - remaining()};
    return 0;
}

struct dirent *__real_readdir(DIR *dir);
struct dirent *__wrap_readdir(DIR *dir) {
    if (pressure.active) ++pressure.reads;
    return __real_readdir(dir);
}

static void schedule(void *context) {
    *(bool *)context = true;
}

static void drain_steps(edge_spool *owner) {
    for (unsigned step = 0U; pressure.scheduled && step < 64U; ++step) {
        const size_t before = remaining(), reads = pressure.reads;
        pressure.scheduled = false;
        edge_spool_maintenance_step(owner);
        require(before - remaining() <= 8U, "an eviction turn monopolized the loop");
        require(pressure.reads - reads <= 32U, "a directory scan monopolized the loop");
    }
    require(!pressure.scheduled, "maintenance spun without reclaimable space");
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...) {
    if (fault == OPEN_FILE && strstr(path, "/outbox/") != NULL) {
        fault = NONE;
        errno = EMFILE;
        return -1;
    }
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return __real_open(path, flags, mode);
    }
    return __real_open(path, flags);
}

ssize_t __real_read(int fd, void *buffer, size_t size);
ssize_t __wrap_read(int fd, void *buffer, size_t size) {
    if (fault == READ_FILE && size == wire_size) {
        fault = NONE;
        errno = EIO;
        return -1;
    }
    return __real_read(fd, buffer, size);
}

void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if ((fault == FILE_BUFFER && size == wire_size) ||
        (fault == CACHE_ENTRY && size == sizeof(edge_memory_message) + wire_size)) {
        fault = NONE;
        errno = ENOMEM;
        return NULL;
    }
    return __real_malloc(size);
}

void *__real_realloc(void *ptr, size_t size);
void *__wrap_realloc(void *ptr, size_t size) {
    if (fault == DECODE_FIELD && size >= sizeof(iot_edge_v1_TelemetryValue)) {
        fault = NONE;
        /* Exercise nanopb's error reporting without relying on errno. */
        return NULL;
    }
    return __real_realloc(ptr, size);
}

static void retry_restore(edge_spool *spool, const uint8_t platform[16], const uint8_t id[16],
                          const uint8_t *wire, size_t size, enum failure failure) {
    edge_spool_free(spool);
    wire_size = size;
    fault = failure;
    require(!restore(spool, platform, size * 2) && fault == NONE,
            "transient failure did not abort outbox recovery");
    require(restore(spool, platform, size * 2), "retry outbox recovery");
    const edge_memory_message *saved = edge_spool_outbox_first(spool);
    require(saved && !memcmp(saved->message_id, id, 16) && saved->payload_size == size &&
            !memcmp(saved->payload, wire, size), "transient failure lost or changed message");
}
#endif

static size_t record_wire(const uint8_t platform[16], const uint8_t id[16],
                          iot_edge_v1_Protocol protocol, uint64_t sequence, uint8_t *wire) {
    const uint8_t random[10] = {2};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform, NULL, 1, sequence, sequence, random), "init envelope");
    envelope.which_payload = iot_edge_v1_Envelope_telemetry_batch_tag;
    envelope.payload.telemetry_batch.records_count = 1;
    iot_edge_v1_TelemetryRecord *record = &envelope.payload.telemetry_batch.records[0];
    record->record_id.size = 16; memcpy(record->record_id.bytes, id, 16);
    record->protocol = protocol;
    iot_edge_v1_TelemetryValue value = iot_edge_v1_TelemetryValue_init_zero;
    strcpy(value.element_id, "point");
    record->values_count = 1;
    record->values = &value;
    record->configuration_sha256.size = 32;
    memset(record->configuration_sha256.bytes, 0xa5, 32);
    size_t size = 0; const char *error = NULL;
    require(edge_protocol_encode(&envelope, wire, EDGENODE_MAX_WS_MESSAGE, &size, &error), "encode record");
    return size;
}

#ifdef __linux__
static void seed(edge_spool *spool, uint8_t index, bool priority, char *path) {
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE], id[16] = {index};
    const size_t size = record_wire(spool->platform_id, id, priority
        ? iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO : iot_edge_v1_Protocol_PROTOCOL_MODBUS, index, wire);
    require(edge_spool_outbox_put_priority(spool, id, wire, size, priority) == EDGE_SPOOL_INSERTED,
            "seed pressure record");
    char hex[33];
    edge_bytes_to_hex(id, sizeof(id), hex, sizeof(hex));
    snprintf(path, 232U, "%s/outbox/%s.pb", spool->directory, hex);
    struct timespec times[2] = {{.tv_sec = index}, {.tv_sec = index}};
    require(utimensat(AT_FDCWD, path, times, 0) == 0, "set deterministic outbox age");
}

static void check_pressure(void) {
    /* Never expose another test's spool to synthetic global pressure. */
    char tmp[] = "pressure.XXXXXX";
    int cwd = open(".", O_DIRECTORY | O_RDONLY);
    require(cwd >= 0 && mkdtemp(tmp) && !chdir(tmp), "isolate pressure test");
    edge_spool spools[3];
    for (unsigned i = 0; i < 3U; ++i) {
        const uint8_t platform[16] = {(uint8_t)(i + 1U)};
        require(restore(&spools[i], platform, 65536U), "init pressure platform");
    }
    char path[232], protected_path[232], directory[192];
    seed(&spools[0], 1U, true, path);
    seed(&spools[2], 2U, true, protected_path);
    seed(&spools[2], 3U, false, pressure.cold);
    snprintf(directory, sizeof(directory), "%s", spools[2].directory);
    edge_spool_free(&spools[2]);
    for (unsigned i = 4; i < 140; ++i)
        seed(&spools[i % 2U], (uint8_t)i, false, path);

    edge_spool_free(&spools[1]);
    const uint8_t second[16] = {2};
    require(edge_spool_open(&spools[1], second, 65536U) &&
            edge_spool_restore_step(&spools[1]) == EDGE_RESTORE_MORE &&
            spools[1].outbox.count && spools[1].outbox.count <= 16U,
            "backlog did not yield to the event loop");
    edge_spool_free(&spools[1]);
    require(restore(&spools[1], second, 65536U) && spools[1].outbox.count == 68U,
            "interrupted recovery changed the backlog");
    pressure.active = spools;
    pressure.goal = 75U;
    edge_spool_set_maintenance(&spools[0], schedule, &pressure.scheduled);
    uint8_t extra[16] = {200}, data[] = {0};
    require(!edge_spool_outbox_put(&spools[1], extra, data, sizeof(data)) &&
            !edge_spool_maintain(&spools[0]) && pressure.scheduled && !pressure.reads,
            "ordinary write/heartbeat must defer global maintenance");
    /* Classification of an inactive platform must not guess priorities or
     * run past a temporarily unreadable candidate. */
    fault = DECODE_FIELD;
    drain_steps(&spools[0]);
    require(fault == NONE && remaining() == 138U && !access(protected_path, F_OK),
            "transient cold classification lost or skipped a candidate");
    require(!edge_spool_outbox_put(&spools[1], extra, data, sizeof(data)) && pressure.scheduled,
            "new admission did not resume paused maintenance");
    drain_steps(&spools[0]);
    require(remaining() == 74U && access(pressure.cold, F_OK) != 0,
            "reserve did not account for the pending write and oldest cold message");
    require(pressure.reads < 200U, "repeated full scans under tmpfs pressure");
    require(!access(protected_path, F_OK) && edge_memory_outbox_first(&spools[0].outbox)->priority,
            "pressure evicted an external IO record");
    for (unsigned i = 4; i < 140; ++i) {
        uint8_t id[16] = {(uint8_t)i};
        require((edge_memory_outbox_find(&spools[i % 2U].outbox, id) != NULL) == (i >= 67U),
                "global eviction did not preserve youngest telemetry across platforms");
    }
    /* Replace the next candidate after indexing. Its new protected wire must
     * survive even though it has the same ID and length as the old file. */
    const uint8_t replaced[16] = {67U};
    require(edge_spool_outbox_ack(&spools[1], replaced), "ack pending eviction candidate");
    pressure.goal = 76U;
    seed(&spools[1], 67U, true, path);
    pressure.goal = 2U;
    size_t previous = pressure.reads;
    require(!edge_spool_maintain(&spools[0]), "second low-space trigger");
    drain_steps(&spools[0]);
    require(remaining() == 2U && !access(path, F_OK) && !access(protected_path, F_OK) &&
            pressure.reads == previous, "stale index deleted a replacement or rescanned the backlog");
    pressure.goal = 0;
    require(!edge_spool_maintain(&spools[0]), "protected-only pressure");
    drain_steps(&spools[0]);
    require(remaining() == 2U, "protected-only spool was evicted");
    pressure.active = NULL;
    const uint8_t first[16] = {1};
    require(edge_spool_outbox_ack(&spools[0], first) && edge_spool_outbox_ack(&spools[1], replaced) &&
            !unlink(protected_path), "remove pressure records");
    /* A reduced platform limit can also require many evictions. The rejected
     * admission must not consume its ID while room is being made. */
    for (unsigned i = 1U; i <= 20U; ++i) seed(&spools[0], (uint8_t)i, false, path);
    spools[0].outbox.maximum_bytes = 1U;
    require(!edge_spool_outbox_put(&spools[0], extra, data, sizeof(data)) &&
            pressure.scheduled && spools[0].outbox.count >= 12U,
            "local limit evicted the entire backlog inline");
    for (unsigned i = 0; pressure.scheduled && i < 5U; ++i) {
        const size_t before = spools[0].outbox.count;
        pressure.scheduled = false;
        edge_spool_maintenance_step(&spools[0]);
        require(before - spools[0].outbox.count <= 8U, "unbounded platform cleanup");
    }
    require(!pressure.scheduled && !spools[0].outbox.count &&
            edge_spool_outbox_put(&spools[0], extra, data, sizeof(data)) &&
            edge_spool_outbox_ack(&spools[0], extra), "local admission did not recover");
    for (unsigned i = 0; i < 3U; ++i) {
        const char *platform = i == 2U ? directory : spools[i].directory;
        snprintf(path, sizeof(path), "%s/outbox", platform);
        require(!rmdir(path) && !rmdir(platform), "remove pressure platform");
        edge_spool_free(&spools[i]);
    }
    require(!rmdir(EDGE_SPOOL_ROOT) && !fchdir(cwd) && !close(cwd) && !rmdir(tmp),
            "remove pressure fixture");
}
#endif

int main(void) {
    uint8_t platform[16] = {0}, one[16] = {1}, two[16] = {2}, regular[16] = {3}, other[16] = {4};
    unsigned pid = (unsigned)getpid(); memcpy(platform, &pid, sizeof(pid));
    uint8_t first[EDGENODE_MAX_WS_MESSAGE], second[EDGENODE_MAX_WS_MESSAGE], normal[EDGENODE_MAX_WS_MESSAGE], retry[EDGENODE_MAX_WS_MESSAGE];
    size_t a = record_wire(platform, one, iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO, 1, first);
    size_t b = record_wire(platform, two, iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO, 1, second);
    size_t c = record_wire(platform, regular, iot_edge_v1_Protocol_PROTOCOL_MODBUS, 1, normal);
    size_t retry_size = record_wire(platform, one, iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO, 2, retry);
    require(a == b && b == c, "unexpected record sizes");
    edge_spool spool;
    require(restore(&spool, platform, a * 2), "initialize spool");
#ifdef __linux__
    require(edge_spool_outbox_put(&spool, regular, normal, c), "save regular for recovery");
    retry_restore(&spool, platform, regular, normal, c, CACHE_ENTRY);
    require(edge_spool_outbox_ack(&spool, regular), "ack restored regular record");
#endif
    require(edge_spool_outbox_put_priority(&spool, one, first, a, true), "save first IO record");
#ifdef __linux__
    retry_restore(&spool, platform, one, first, a, OPEN_FILE);
    retry_restore(&spool, platform, one, first, a, READ_FILE);
    retry_restore(&spool, platform, one, first, a, FILE_BUFFER);
    retry_restore(&spool, platform, one, first, a, DECODE_FIELD);
#endif
    const uint8_t malformed[] = {0};
    require(edge_spool_outbox_put(&spool, other, malformed, sizeof(malformed)), "seed malformed file");
    edge_spool_free(&spool);
    require(restore(&spool, platform, a * 2) && spool.outbox.count == 1 &&
            !edge_spool_outbox_ack(&spool, other), "malformed file blocked recovery");
    require(edge_spool_outbox_put(&spool, regular, normal, c), "save regular record");
    require(edge_spool_outbox_put_priority(&spool, two, second, b, true), "save second IO record");
    require(spool.outbox.count == 2 && !edge_spool_outbox_ack(&spool, regular), "priority did not evict only regular record");
    edge_spool_free(&spool);
    require(restore(&spool, platform, 1), "restore reduced-limit spool");
    require(spool.outbox.count == 2, "protected backlog lost on restart");
    const edge_memory_message *saved = edge_spool_outbox_first(&spool);
    /* Directory enumeration order is not an outbox identity guarantee. */
    while (saved != NULL && memcmp(saved->message_id, one, 16) != 0)
        saved = saved->next;
    require(saved != NULL && saved->payload_size == a && memcmp(saved->payload, first, a) == 0,
            "restored sample changed its original configuration identity");
    require(edge_spool_outbox_put_priority(&spool, one, retry, retry_size, true), "same payload in a new envelope rejected after limit reduction");
    require(!edge_spool_outbox_put_priority(&spool, one, second, b, true), "conflicting duplicate accepted");
    require(!edge_spool_outbox_put_priority(&spool, other, first, a, true), "new message exceeded reduced limit");
    require(edge_spool_outbox_ack(&spool, one) && edge_spool_outbox_ack(&spool, two), "ack protected records");
    char directory[160], outbox[192]; snprintf(directory, sizeof(directory), "%s", spool.directory);
    edge_spool_free(&spool);
    snprintf(outbox, sizeof(outbox), "%s/outbox", directory);
    require(rmdir(outbox) == 0 && rmdir(directory) == 0, "clean test spool");
#ifdef __linux__
    check_pressure();
#endif
    return 0;
}
