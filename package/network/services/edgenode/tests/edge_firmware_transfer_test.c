/* Exercise the real transfer, file lock and verifier with controlled tmpfs headroom. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edge_firmware.h"
#include "edge_firmware_internal.h"
#include "edge_process.h"
#include "edge_sha256.h"

static unsigned *available;
static bool charge_partial;
int __wrap_statvfs(const char *path, struct statvfs *fs) {
    assert(!strcmp(path, EDGE_FIRMWARE_DIRECTORY));
    *fs = (struct statvfs){.f_blocks = 100U, .f_bavail = *available, .f_frsize = 4096U};
    struct stat image;
    if (charge_partial && stat(FIRMWARE_IMAGE, &image) == 0 && image.st_size > 0)
        --fs->f_bavail;
    return 0;
}

static uint64_t fixture_now_ms = 1000U;
int __real_clock_gettime(clockid_t clock, struct timespec *value);
int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    if (clock != CLOCK_MONOTONIC)
        return __real_clock_gettime(clock, value);
    value->tv_sec = (time_t)(fixture_now_ms / 1000U);
    value->tv_nsec = (long)(fixture_now_ms % 1000U) * 1000000L;
    return 0;
}

static iot_edge_v1_FirmwareUpdateRequest update(unsigned id) {
    iot_edge_v1_FirmwareUpdateRequest request = iot_edge_v1_FirmwareUpdateRequest_init_zero;
    request.request_id.size = 16U;
    request.request_id.bytes[0] = (uint8_t)id;
    request.sha256.size = 32U;
    request.size_bytes = 12U;
    return request;
}

static iot_edge_v1_FirmwareChunk chunk(unsigned id, uint64_t offset) {
    iot_edge_v1_FirmwareChunk value = iot_edge_v1_FirmwareChunk_init_zero;
    value.request_id.size = 16U;
    value.request_id.bytes[0] = (uint8_t)id;
    value.offset = offset;
    value.data.size = 4U;
    memcpy(value.data.bytes, "data", 4U);
    value.eof = offset == 8U;
    return value;
}

static edge_firmware_chunk_result send_chunk(const uint8_t platform[16],
                                              const iot_edge_v1_FirmwareChunk *part) {
    assert(edge_firmware_receive_chunk(platform, part, NULL, 0) ==
           EDGE_FIRMWARE_CHUNK_WRITING);
    iot_edge_v1_FirmwareChunkRequest pull;
    assert(!edge_firmware_chunk_request(platform, &pull, true));
    /* A retransmission cannot consume a second credit even when the writer
     * has finished but its completion hasn't been dispatched yet. */
    assert(edge_firmware_receive_chunk(platform, part, NULL, 0) ==
           EDGE_FIRMWARE_CHUNK_WRITING);
    const int fd = edge_firmware_writer_fd(platform);
    assert(fd >= 0 && edge_process_wait_readable(fd, fixture_now_ms + 2000U) == 1);
    return edge_firmware_writer_ready(platform, fd, NULL);
}

static void failed_status(const uint8_t platform[16], uint64_t bytes) {
    iot_edge_v1_FirmwareUpdateResult status = iot_edge_v1_FirmwareUpdateResult_init_zero;
    assert(edge_firmware_read_status(platform, &status));
    assert(status.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
    assert(status.downloaded_bytes == bytes);
    assert(strstr(status.message, "timed out"));
    edge_firmware_ack_status(platform);
}

int main(void) {
    char directory[] = "/tmp/edgenode-firmware-transfer-XXXXXX";
    assert(mkdtemp(directory));
    const int original = open(".", O_RDONLY | O_DIRECTORY);
    assert(original >= 0 && chdir(directory) == 0);
    const uint8_t platform_a[16] = {1U}, platform_b[16] = {2U};
    iot_edge_v1_FirmwareUpdateRequest a = update(1U), b = update(2U);
    char error[257];

    const int protected = open("outbox-record", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(protected >= 0 && write(protected, "keep", 4) == 4);
    close(protected);
    available = mmap(NULL, sizeof(*available), PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(available != MAP_FAILED);
    *available = 25U;
    iot_edge_v1_FirmwareUpdateRequest large = a;
    large.size_bytes = 10U * 4096U + 1U;
    assert(!edge_firmware_start(platform_a, &large, error, sizeof(error)));
    assert(strstr(error, "space") && !edge_firmware_active());
    assert(access(FIRMWARE_IMAGE, F_OK) != 0 && !edge_firmware_has_status(platform_a));

    /* A real downloader exits without cleanup. Exactly one image fits:
     * 15 reserve + 4 metadata + 11 image blocks. The old file costs one. */
    iot_edge_v1_FirmwareChunk initial = chunk(1U, 0U);
    *available = 30U;
    charge_partial = true;
    const pid_t downloader = fork();
    assert(downloader >= 0);
    if (!downloader) {
        assert(edge_firmware_start(platform_a, &large, error, sizeof(error)));
        assert(send_chunk(platform_a, &initial) == EDGE_FIRMWARE_CHUNK_NEXT);
        _exit(0);
    }
    int exit_status;
    assert(waitpid(downloader, &exit_status, 0) == downloader);
    assert(WIFEXITED(exit_status) && WEXITSTATUS(exit_status) == 0);
    struct stat image;
    assert(stat(FIRMWARE_IMAGE, &image) == 0 && image.st_size == 4);
    assert(edge_firmware_start(platform_a, &large, error, sizeof(error)));
    assert(stat(FIRMWARE_IMAGE, &image) == 0 && image.st_size == 0);
    charge_partial = false;

    /* Another writer consumes the spare space after admission. No partial
     * image or lock survives and no unrelated outbox data is sacrificed. */
    *available = 100U;
    assert(send_chunk(platform_a, &initial) == EDGE_FIRMWARE_CHUNK_NEXT);
    *available = 20U;
    initial.offset = 4U;
    assert(send_chunk(platform_a, &initial) == EDGE_FIRMWARE_CHUNK_FAILED);
    assert(!edge_firmware_active());
    assert(access(FIRMWARE_IMAGE, F_OK) != 0);
    iot_edge_v1_FirmwareUpdateResult failure;
    assert(edge_firmware_read_status(platform_a, &failure));
    assert(failure.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
    assert(failure.downloaded_bytes == 4U && strstr(failure.message, "space"));
    edge_firmware_ack_status(platform_a);
    const int saved = open("outbox-record", O_RDONLY);
    char data[4];
    assert(saved >= 0 && read(saved, data, sizeof(data)) == 4 && !memcmp(data, "keep", 4));
    close(saved);
    assert(unlink("outbox-record") == 0);
    *available = 100U;
    assert(edge_firmware_start(platform_a, &a, error, sizeof(error)));
    assert(!edge_firmware_start(platform_b, &b, error, sizeof(error)));
    iot_edge_v1_FirmwareChunk first = chunk(1U, 0U);
    assert(send_chunk(platform_a, &first) == EDGE_FIRMWARE_CHUNK_NEXT);
    iot_edge_v1_FirmwareChunkRequest pull;
    assert(edge_firmware_chunk_request(platform_a, &pull, true) && pull.offset == 4U);
    assert(!edge_firmware_chunk_request(platform_a, &pull, false));
    assert(edge_firmware_deadline(platform_a, true) == fixture_now_ms + FIRMWARE_CHUNK_RETRY_MS);
    assert(edge_firmware_deadline(platform_a, false) ==
           fixture_now_ms + FIRMWARE_TRANSFER_TIMEOUT_MS);

    /* Re-enrollment reuses the real partial file, rather than restarting or deadlocking. */
    fixture_now_ms += FIRMWARE_CHUNK_RETRY_MS;
    assert(edge_firmware_start(platform_a, &a, error, sizeof(error)));
    assert(edge_firmware_chunk_request(platform_a, &pull, false) && pull.offset == 4U);
    assert(edge_firmware_receive_chunk(platform_a, &first, error, sizeof(error)) ==
           EDGE_FIRMWARE_CHUNK_WAIT);
    iot_edge_v1_FirmwareChunk gap = chunk(1U, 8U);
    assert(edge_firmware_receive_chunk(platform_a, &gap, error, sizeof(error)) ==
           EDGE_FIRMWARE_CHUNK_WAIT);
    assert(edge_firmware_chunk_request(platform_a, &pull, true) && pull.offset == 4U);
    fixture_now_ms += FIRMWARE_TRANSFER_TIMEOUT_MS - FIRMWARE_CHUNK_RETRY_MS - 1U;
    assert(edge_firmware_receiving(platform_a));
    /* Reload's cleanup child inherits a stale transfer snapshot and discards
     * its inherited transfer descriptors before polling the global lock. */
    int proceed[2];
    assert(pipe(proceed) == 0);
    const pid_t cleanup = fork();
    assert(cleanup >= 0);
    if (cleanup == 0) {
        edge_process_close_inherited_fds(proceed[0]);
        char ready;
        assert(edge_process_wait_readable(proceed[0], fixture_now_ms + 2000U) == 1);
        assert(read(proceed[0], &ready, 1) == 1);
        ++fixture_now_ms;
        assert(edge_firmware_lock_active() && access(FIRMWARE_IMAGE, F_OK) == 0);
        _exit(0);
    }
    close(proceed[0]);
    iot_edge_v1_FirmwareChunk second = chunk(1U, 4U);
    assert(send_chunk(platform_a, &second) == EDGE_FIRMWARE_CHUNK_NEXT);
    assert(write(proceed[1], "x", 1) == 1);
    close(proceed[1]);
    int status_code;
    const int cleanup_fd = edge_process_pidfd_open(cleanup);
    assert(cleanup_fd >= 0 && edge_process_wait_readable(cleanup_fd, fixture_now_ms + 2000U) == 1);
    close(cleanup_fd);
    assert(waitpid(cleanup, &status_code, WNOHANG) == cleanup);
    assert(WIFEXITED(status_code) && WEXITSTATUS(status_code) == 0);
    assert(edge_firmware_receiving(platform_a) && access(FIRMWARE_IMAGE, F_OK) == 0);

    iot_edge_v1_FirmwareUpdateResult progress;
    assert(edge_firmware_read_status(platform_a, &progress));
    assert(progress.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING &&
           progress.downloaded_bytes == 8U);

    /* No chunk-request call arrives while A is offline. Its lock must still expire. */
    fixture_now_ms += FIRMWARE_TRANSFER_TIMEOUT_MS;
    assert(!edge_firmware_receiving(platform_a));
    assert(!edge_firmware_active() && access(FIRMWARE_IMAGE, F_OK) != 0);
    assert(!edge_firmware_start(platform_a, &a, error, sizeof(error)));
    assert(edge_firmware_read_status(platform_a, &progress));
    assert(progress.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING &&
           progress.downloaded_bytes == 8U);
    edge_firmware_ack_status(platform_a);
    failed_status(platform_a, 8U);
    assert(edge_firmware_start(platform_b, &b, error, sizeof(error)));
    fixture_now_ms += FIRMWARE_TRANSFER_TIMEOUT_MS;
    assert(!edge_firmware_active());
    failed_status(platform_b, 0U);
    assert(edge_firmware_start(platform_a, &a, error, sizeof(error)));
    fixture_now_ms += FIRMWARE_TRANSFER_TIMEOUT_MS;
    assert(edge_firmware_start(platform_b, &b, error, sizeof(error)));
    failed_status(platform_a, 0U);

    /* The replacement transfer must reach its real verifier after lock recovery. */
    unsigned char digest[32];
    assert(edge_sha256((const unsigned char *)"datadatadata", 12U, digest, 0) == 0);
    assert(memcmp(digest, b.sha256.bytes, sizeof(digest)) != 0);
    const int notify = edge_firmware_notifications();
    assert(notify >= 0);
    for (uint64_t offset = 0U; offset < 12U; offset += 4U) {
        iot_edge_v1_FirmwareChunk value = chunk(2U, offset);
        assert(send_chunk(platform_b, &value) ==
               (offset == 8U ? EDGE_FIRMWARE_CHUNK_COMPLETE : EDGE_FIRMWARE_CHUNK_NEXT));
    }
    while (edge_firmware_active()) {
        assert(edge_process_wait_readable(notify, fixture_now_ms + 2000U) == 1);
        (void)edge_firmware_status_changed(notify, platform_b);
    }
    close(notify);
    assert(!edge_firmware_active());
    assert(edge_firmware_read_status(platform_b, &failure));
    assert(failure.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED);
    assert(!strcmp(failure.message, "firmware sha256 mismatch"));
    assert(failure.downloaded_bytes == 12U);
    edge_firmware_ack_status(platform_b);
    assert(!edge_firmware_read_status(platform_b, &failure));
    (void)waitpid(-1, NULL, WNOHANG);
    assert(access(FIRMWARE_IMAGE, F_OK) != 0);
    assert(unlink(FIRMWARE_LOCK) == 0);
    assert(munmap(available, sizeof(*available)) == 0);
    assert(fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
    puts("firmware reconnect, offline expiry, lock reuse and verifier recovery passed");
    return 0;
}
