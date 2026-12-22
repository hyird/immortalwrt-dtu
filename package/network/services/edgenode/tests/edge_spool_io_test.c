#include "edge_protocol.h"
#include "edge_spool.h"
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

#ifdef __linux__
enum failure { NONE, OPEN_FILE, READ_FILE, FILE_BUFFER, DECODE_FIELD, CACHE_ENTRY };
static enum failure fault;
static size_t wire_size;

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
    if (fault == DECODE_FIELD) {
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
    require(!edge_spool_init(spool, platform, size * 2) && fault == NONE,
            "transient failure did not abort outbox recovery");
    require(edge_spool_init(spool, platform, size * 2), "retry outbox recovery");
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
    require(edge_spool_init(&spool, platform, a * 2), "initialize spool");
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
    require(edge_spool_init(&spool, platform, a * 2) && spool.outbox.count == 1 &&
            !edge_spool_outbox_ack(&spool, other), "malformed file blocked recovery");
    require(edge_spool_outbox_put(&spool, regular, normal, c), "save regular record");
    require(edge_spool_outbox_put_priority(&spool, two, second, b, true), "save second IO record");
    require(spool.outbox.count == 2 && !edge_spool_outbox_ack(&spool, regular), "priority did not evict only regular record");
    edge_spool_free(&spool);
    require(edge_spool_init(&spool, platform, 1), "restore reduced-limit spool");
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
    return 0;
}
