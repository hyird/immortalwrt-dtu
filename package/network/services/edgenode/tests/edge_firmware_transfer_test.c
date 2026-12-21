/* Exercise the real transfer, file lock and verifier; only elapsed time is injected. */
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edge_firmware.h"
#include "edge_firmware_internal.h"
#include "edge_process.h"
#include "edge_sha256.h"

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
    assert(edge_firmware_start(platform_a, &a, error, sizeof(error)));
    assert(!edge_firmware_start(platform_b, &b, error, sizeof(error)));
    iot_edge_v1_FirmwareChunk first = chunk(1U, 0U);
    assert(edge_firmware_receive_chunk(platform_a, &first, error, sizeof(error)) ==
           EDGE_FIRMWARE_CHUNK_NEXT);
    iot_edge_v1_FirmwareChunkRequest pull;
    assert(edge_firmware_chunk_request(platform_a, &pull, true) && pull.offset == 4U);
    assert(!edge_firmware_chunk_request(platform_a, &pull, false));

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
        assert(read(proceed[0], &ready, 1) == 1);
        ++fixture_now_ms;
        assert(edge_firmware_lock_active() && access(FIRMWARE_IMAGE, F_OK) == 0);
        _exit(0);
    }
    close(proceed[0]);
    iot_edge_v1_FirmwareChunk second = chunk(1U, 4U);
    assert(edge_firmware_receive_chunk(platform_a, &second, error, sizeof(error)) ==
           EDGE_FIRMWARE_CHUNK_NEXT);
    assert(write(proceed[1], "x", 1) == 1);
    close(proceed[1]);
    int status_code;
    assert(waitpid(cleanup, &status_code, 0) == cleanup);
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
    for (uint64_t offset = 0U; offset < 12U; offset += 4U) {
        iot_edge_v1_FirmwareChunk value = chunk(2U, offset);
        assert(edge_firmware_receive_chunk(platform_b, &value, error, sizeof(error)) ==
               (offset == 8U ? EDGE_FIRMWARE_CHUNK_COMPLETE : EDGE_FIRMWARE_CHUNK_NEXT));
    }
    bool verified = false;
    for (unsigned tick = 0U; tick < 1000U; ++tick) {
        iot_edge_v1_FirmwareUpdateResult status = iot_edge_v1_FirmwareUpdateResult_init_zero;
        if (edge_firmware_read_status(platform_b, &status)) {
            if (status.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED) {
                assert(!strcmp(status.message, "firmware sha256 mismatch"));
                assert(status.downloaded_bytes == 12U);
                verified = true;
            }
            edge_firmware_ack_status(platform_b);
        }
        if (verified && !edge_firmware_active()) break;
        usleep(5000);
    }
    assert(verified && !edge_firmware_active());
    assert(access(FIRMWARE_IMAGE, F_OK) != 0);
    assert(unlink(FIRMWARE_LOCK) == 0);
    assert(fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
    puts("firmware reconnect, offline expiry, lock reuse and verifier recovery passed");
    return 0;
}
