#include "edge_firmware.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#include "edge_file.h"
#include "edge_firmware_internal.h"
#include "edge_firmware_policy.h"
#include "edge_firmware_stream.h"
#include "edge_process.h"
#include "edge_sha256.h"
#include "edge_spool_space.h"
#include "edge_util.h"

#define OVERLAY_BINARY "/overlay/upper/usr/sbin/edgenode"
#define OVERLAY_BINARY_BACKUP EDGE_FIRMWARE_DIRECTORY "/edgenode-overlay-backup"
#define FIRMWARE_STATUS_MAGIC 0x45444745U
#define FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS 120000U
#define FIRMWARE_MAX_SIZE (128U * 1024U * 1024U)
#define FIRMWARE_TRAFFIC_FLUSHED EDGE_FIRMWARE_DIRECTORY "/firmware-traffic-flushed"
#define FIRMWARE_TRAFFIC_FLUSH_TIMEOUT_MS 10000U
#define FIRMWARE_VERIFYING EDGE_FIRMWARE_DIRECTORY "/firmware.verifying"
#define FIRMWARE_FLASH_DELAY_MS 2000U
#define FIRMWARE_UPGRADE_TIMEOUT_MS 300000U

/* Independent of the latest deliverable snapshot. ACKing VERIFYING must
 * never forget who owns a verifier that survives a session replacement. */
typedef struct {
    uint8_t platform_id[16];
    uint8_t request_id[16];
    uint64_t size;
    uint64_t handoff_ms;
    pid_t pid;
} firmware_verifier;

typedef struct {
    uint32_t magic;
    uint8_t request_id[16];
    uint32_t state;
    uint64_t downloaded_bytes;
    uint64_t total_bytes;
    uint32_t progress_percent;
    char message[257];
} firmware_status;

typedef struct {
    int image_fd;
    int lock_fd;
    uint8_t platform_id[16];
    iot_edge_v1_FirmwareUpdateRequest request;
    uint64_t offset;
    uint64_t last_request_ms;
    uint64_t last_progress_ms;
} firmware_transfer;

/* The lock, not the image descriptor, identifies a live transfer: the image
 * is closed before the verifier inherits the lock. */
static firmware_transfer transfer = {.image_fd = -1, .lock_fd = -1};

static void expire_transfer(void);

static void reset_transfer(void) {
    memset(&transfer, 0, sizeof(transfer));
    transfer.image_fd = -1;
    transfer.lock_fd = -1;
}

/* Charge the entire remaining image, rounding the file size rather than
 * each chunk. Keep room for a claimed, current and staged status and owner.
 * Work in blocks so large statvfs values cannot overflow a byte product. */
static bool firmware_space(uint64_t total, uint64_t offset) {
    struct statvfs fs;
    if (statvfs(EDGE_FIRMWARE_DIRECTORY, &fs) != 0 || !fs.f_blocks)
        return false;
    const uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (!unit)
        return false;
    const uint64_t reserve = edge_tmpfs_reserved_blocks(fs.f_blocks);
    const uint64_t needed = (total - 1U) / unit + 1U -
        (offset ? (offset - 1U) / unit + 1U : 0U);
    return fs.f_bavail >= reserve && fs.f_bavail - reserve >= needed + 4U;
}

static void status_path(const uint8_t platform_id[16], char output[96]) {
    char hex_id[33];
    edge_bytes_to_hex(platform_id, 16U, hex_id, sizeof(hex_id));
    snprintf(output, 96U, EDGE_FIRMWARE_DIRECTORY "/firmware-%s.status", hex_id);
}

static void claimed_status_path(const uint8_t platform_id[16], char output[104]) {
    char path[96];
    status_path(platform_id, path);
    snprintf(output, 104U, "%s.send", path);
}

static bool read_status_record(int input, firmware_status *value) {
    ssize_t size;
    do {
        size = read(input, value, sizeof(*value));
    } while (size < 0 && errno == EINTR);
    close(input);
    return size == (ssize_t)sizeof(*value) && value->magic == FIRMWARE_STATUS_MAGIC;
}

static bool failed_status_exists(const char *path) {
    const int input = open(path, O_RDONLY | O_CLOEXEC);
    firmware_status value;
    return input >= 0 && read_status_record(input, &value) &&
           value.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED;
}

static bool write_status(const firmware_transfer *job,
                         iot_edge_v1_FirmwareUpdateState state, const char *message) {
    const uint64_t downloaded_bytes = job->offset;
    const uint64_t total_bytes = job->request.size_bytes;
    char path[96];
    char temporary[104];
    status_path(job->platform_id, path);
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    firmware_status value;
    memset(&value, 0, sizeof(value));
    value.magic = FIRMWARE_STATUS_MAGIC;
    memcpy(value.request_id, job->request.request_id.bytes, sizeof(value.request_id));
    value.state = (uint32_t)state;
    value.downloaded_bytes = downloaded_bytes;
    value.total_bytes = total_bytes;
    value.progress_percent =
        total_bytes == 0U
            ? 0U
            : (uint32_t)(downloaded_bytes >= total_bytes
                             ? 100U
                             : (downloaded_bytes * 100U) / total_bytes);
    snprintf(value.message, sizeof(value.message), "%s", message != NULL ? message : "");
    return edge_file_write_atomic(path, temporary, &value, sizeof(value), false);
}

static bool read_verifier(firmware_verifier *owner) {
    const int fd = open(FIRMWARE_VERIFYING, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n;
    do {
        n = read(fd, owner, sizeof(*owner));
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n == (ssize_t)sizeof(*owner))
        return true;
    errno = EIO;
    return false;
}

/* Called only under the global transfer lock. Recheck both snapshots here:
 * a real failure can be published between the notification and worker exit.
 * Do not acknowledge it while the marker could still synthesize another. */
static bool finish_verifier(uint64_t *handoff_ms) {
    firmware_verifier owner;
    if (!read_verifier(&owner))
        return errno == ENOENT;
    char path[96], claimed[104];
    status_path(owner.platform_id, path);
    claimed_status_path(owner.platform_id, claimed);
    if (!failed_status_exists(path) && !failed_status_exists(claimed)) {
        /* OpenWrt stage2 can kill the verifier before opening the image.
         * Preserve the original worst-case handoff window even on reload. */
        if (owner.handoff_ms > edge_monotonic_ms()) {
            if (handoff_ms)
                *handoff_ms = owner.handoff_ms;
            return false;
        }
        firmware_transfer job = {.offset = owner.size};
        memcpy(job.platform_id, owner.platform_id, 16U);
        memcpy(job.request.request_id.bytes, owner.request_id, 16U);
        job.request.size_bytes = owner.size;
        unlink(FIRMWARE_IMAGE);
        if (!write_status(&job, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED,
                          "firmware worker exited unexpectedly"))
            return false;
    }
    return unlink(FIRMWARE_VERIFYING) == 0;
}

pid_t edge_firmware_verifier(const uint8_t platform_id[16], uint64_t *handoff_ms) {
    if (handoff_ms)
        *handoff_ms = 0U;
    firmware_verifier owner;
    if (!read_verifier(&owner) || memcmp(owner.platform_id, platform_id, 16U) != 0)
        return 0;
    const int lock = open(FIRMWARE_LOCK, O_RDONLY | O_CLOEXEC);
    if (lock >= 0) {
        if (flock(lock, LOCK_EX | LOCK_NB) == 0) {
            const bool done = finish_verifier(handoff_ms);
            close(lock);
            return done ? 0 : -1;
        }
        close(lock);
    }
    return owner.pid;
}

static int firmware_watch(uint32_t mask) {
    const int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd >= 0 && inotify_add_watch(fd, EDGE_FIRMWARE_DIRECTORY, mask) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int edge_firmware_notifications(void) {
    return firmware_watch(IN_MOVED_TO | IN_CLOSE_WRITE);
}

/* The directory also holds unrelated runtime files. Do not probe a
 * firmware path on every heartbeat, log rotation or outbox publication. */
static bool firmware_event(int fd, const char *path, uint32_t mask) {
    _Alignas(struct inotify_event) char buffer[1024];
    const ssize_t size = read(fd, buffer, sizeof(buffer));
    const char *name = strrchr(path, '/') + 1;
    for (ssize_t pos = 0; pos < size; ) {
        const struct inotify_event *event = (const void *)(buffer + pos);
        if ((event->mask & IN_Q_OVERFLOW) ||
            ((event->mask & mask) && !strcmp(event->name, name)) ||
            ((event->mask & IN_CLOSE_WRITE) && !strcmp(event->name, "firmware.lock")))
            return true;
        pos += sizeof(*event) + event->len;
    }
    return false;
}

bool edge_firmware_status_changed(int fd, const uint8_t platform_id[16]) {
    char path[96];
    status_path(platform_id, path);
    return firmware_event(fd, path, IN_MOVED_TO);
}

static bool sha256_file(const char *path, uint8_t output[32]) {
    FILE *input = fopen(path, "rb");
    if (input == NULL)
        return false;
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    bool ok = edge_sha256_starts(&context, 0) == 0;
    uint8_t buffer[4096];
    while (ok) {
        const size_t size = fread(buffer, 1U, sizeof(buffer), input);
        if (size != 0U && edge_sha256_update(&context, buffer, size) != 0)
            ok = false;
        if (size < sizeof(buffer)) {
            if (ferror(input) != 0)
                ok = false;
            break;
        }
    }
    if (ok)
        ok = edge_sha256_finish(&context, output) == 0;
    mbedtls_sha256_free(&context);
    fclose(input);
    return ok;
}

static bool copy_file(const char *source, const char *destination, mode_t mode) {
    const int input = open(source, O_RDONLY);
    if (input < 0)
        return errno == ENOENT;
    const int output = open(destination, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (output < 0) {
        close(input);
        return false;
    }
    bool ok = true;
    uint8_t buffer[4096];
    while (ok) {
        const ssize_t size = read(input, buffer, sizeof(buffer));
        if (size == 0)
            break;
        if (size < 0) {
            ok = errno == EINTR;
            continue;
        }
        ok = edge_write_all(output, buffer, (size_t)size);
    }
    ok = edge_file_seal(output, ok);
    close(input);
    if (!ok)
        unlink(destination);
    return ok;
}

static bool hide_overlay_binary(void) {
    unlink(OVERLAY_BINARY_BACKUP);
    if (access(OVERLAY_BINARY, F_OK) != 0)
        return errno == ENOENT;
    if (!copy_file(OVERLAY_BINARY, OVERLAY_BINARY_BACKUP, 0700))
        return false;
    if (unlink(OVERLAY_BINARY) == 0)
        return true;
    unlink(OVERLAY_BINARY_BACKUP);
    return false;
}

static void restore_overlay_binary(void) {
    if (access(OVERLAY_BINARY_BACKUP, F_OK) != 0)
        return;
    if (copy_file(OVERLAY_BINARY_BACKUP, OVERLAY_BINARY, 0755))
        unlink(OVERLAY_BINARY_BACKUP);
}

static _Noreturn void child_failure(const firmware_transfer *job, const char *message) {
    unlink(FIRMWARE_IMAGE);
    (void)write_status(job, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED, message);
    close(job->lock_fd);
    _exit(1);
}

static _Noreturn void firmware_child(const firmware_transfer *job) {
    const iot_edge_v1_FirmwareUpdateRequest *request = &job->request;
    struct stat info;
    if (stat(FIRMWARE_IMAGE, &info) != 0 || info.st_size < 0 ||
        (uint64_t)info.st_size != request->size_bytes)
        child_failure(job, "firmware size mismatch");
    uint8_t actual[32];
    if (!sha256_file(FIRMWARE_IMAGE, actual) ||
        memcmp(actual, request->sha256.bytes, sizeof(actual)) != 0)
        child_failure(job, "firmware sha256 mismatch");
    const char *validate[] = {"sysupgrade", "-T", FIRMWARE_IMAGE, NULL};
    if (edge_process_run(validate, -1, -1) != 0)
        child_failure(job, "sysupgrade rejected firmware during validation");
    (void)edge_firmware_wait_traffic_flush(FIRMWARE_TRAFFIC_FLUSH_TIMEOUT_MS);
    firmware_verifier owner;
    if (!read_verifier(&owner))
        child_failure(job, "cannot read firmware verification state");
    owner.pid = getpid();
    owner.handoff_ms = edge_monotonic_ms() + FIRMWARE_FLASH_DELAY_MS +
        FIRMWARE_UPGRADE_TIMEOUT_MS + FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS;
    if (!edge_file_write_atomic(FIRMWARE_VERIFYING, FIRMWARE_VERIFYING ".tmp",
                                &owner, sizeof(owner), false))
        child_failure(job, "cannot persist firmware handoff state");
    if (request->keep_settings && !hide_overlay_binary())
        child_failure(job, "cannot prepare overlay binary replacement");
    (void)write_status(job, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FLASHING,
                       "firmware verified; sysupgrade is starting");
    (void)edge_process_wait_readable(-1, edge_monotonic_ms() + FIRMWARE_FLASH_DELAY_MS);
    const char *upgrade_keep[] = {"sysupgrade", "-v", FIRMWARE_IMAGE, NULL};
    const char *upgrade_clean[] = {"sysupgrade", "-v", "-n", FIRMWARE_IMAGE, NULL};
    const int upgrade_status = edge_process_run_timeout(
        request->keep_settings ? upgrade_keep : upgrade_clean, -1, -1, FIRMWARE_UPGRADE_TIMEOUT_MS);
    if (edge_firmware_sysupgrade_may_have_handed_off(upgrade_status)) {
        /*
         * A successful OpenWrt handoff replaces procd and disconnects the ubus
         * client that sysupgrade is waiting on. The sysupgrade wrapper may
         * therefore return or be killed by stage2 before stage2 opens the image.
         * Keep both the image and the hidden overlay binary in place until stage2
         * kills this old process during the normal reboot path. Only exec failure
         * proves that no handoff could have started; otherwise the grace period
         * expires before the ordinary failure cleanup below.
         */
        (void)edge_process_wait_readable(-1, edge_monotonic_ms() +
                                             FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS);
    }
    if (request->keep_settings)
        restore_overlay_binary();
    child_failure(job, upgrade_status == 127
                           ? "sysupgrade command not found"
                           : "sysupgrade handoff did not reboot the device");
}

bool edge_firmware_start(const uint8_t platform_id[16],
                         const iot_edge_v1_FirmwareUpdateRequest *request,
                         char *error, size_t error_size) {
    expire_transfer();
    if (platform_id == NULL || request == NULL || request->request_id.size != 16U ||
        request->sha256.size != 32U || request->size_bytes == 0U ||
        request->size_bytes > FIRMWARE_MAX_SIZE || request->download_url[0] != '\0') {
        edge_set_error(error, error_size, "firmware request is invalid");
        return false;
    }
    if (transfer.lock_fd >= 0) {
        if (memcmp(transfer.platform_id, platform_id, 16U) == 0 &&
            memcmp(transfer.request.request_id.bytes, request->request_id.bytes, 16U) == 0 &&
            memcmp(transfer.request.sha256.bytes, request->sha256.bytes, 32U) == 0 &&
            transfer.request.size_bytes == request->size_bytes &&
            transfer.request.keep_settings == request->keep_settings) {
            edge_set_error(error, error_size, "firmware WS transfer resumed");
            return true;
        }
        edge_set_error(error, error_size, "another firmware update is active");
        return false;
    }
    const int lock = open(FIRMWARE_LOCK, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        if (lock >= 0)
            close(lock);
        edge_set_error(error, error_size, "another firmware update is active");
        return false;
    }
    char path[96], claimed[104];
    status_path(platform_id, path);
    claimed_status_path(platform_id, claimed);
    if (!finish_verifier(NULL) || failed_status_exists(claimed) || failed_status_exists(path)) {
        close(lock);
        edge_set_error(error, error_size, "previous firmware result is awaiting delivery");
        return false;
    }
    if (!firmware_space(request->size_bytes, 0U)) {
        close(lock);
        edge_set_error(error, error_size, "insufficient free space for firmware update");
        return false;
    }
    edge_firmware_clear_traffic_flush();
    unlink(FIRMWARE_IMAGE);
    const int image = open(FIRMWARE_IMAGE, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (image < 0) {
        (void)flock(lock, LOCK_UN);
        close(lock);
        edge_set_error(error, error_size, "cannot create firmware image");
        return false;
    }
    transfer.image_fd = image;
    transfer.lock_fd = lock;
    memcpy(transfer.platform_id, platform_id, 16U);
    transfer.request = *request;
    transfer.last_progress_ms = edge_monotonic_ms();
    if (!write_status(&transfer, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING,
                      "receiving firmware over WebSocket")) {
        close(image);
        (void)flock(lock, LOCK_UN);
        close(lock);
        unlink(FIRMWARE_IMAGE);
        reset_transfer();
        edge_set_error(error, error_size, "cannot persist firmware transfer state");
        return false;
    }
    unlink(claimed);
    edge_set_error(error, error_size, "firmware WS transfer initialized");
    return true;
}

static edge_firmware_chunk_result fail_transfer(const char *message,
                                                char *error,
                                                size_t error_size) {
    edge_set_error(error, error_size, message);
    if (transfer.image_fd >= 0)
        close(transfer.image_fd);
    unlink(FIRMWARE_IMAGE);
    (void)write_status(&transfer, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED,
                       message);
    (void)flock(transfer.lock_fd, LOCK_UN);
    close(transfer.lock_fd);
    reset_transfer();
    return EDGE_FIRMWARE_CHUNK_FAILED;
}

/* Expiry must also run while the initiating platform is disconnected. */
static void expire_transfer(void) {
    if (transfer.lock_fd < 0)
        return;
    const uint64_t now = edge_monotonic_ms();
    if (now != 0U && transfer.last_progress_ms != 0U &&
        now >= transfer.last_progress_ms &&
        now - transfer.last_progress_ms >= FIRMWARE_TRANSFER_TIMEOUT_MS)
        (void)fail_transfer("firmware WS transfer timed out", NULL, 0U);
}

bool edge_firmware_receiving(const uint8_t platform_id[16]) {
    expire_transfer();
    return platform_id != NULL && transfer.lock_fd >= 0 &&
           memcmp(transfer.platform_id, platform_id, 16U) == 0;
}

uint64_t edge_firmware_deadline(const uint8_t platform_id[16], bool enrolled) {
    if (!edge_firmware_receiving(platform_id))
        return 0U;
    const uint64_t expiry = transfer.last_progress_ms + FIRMWARE_TRANSFER_TIMEOUT_MS;
    const uint64_t retry = transfer.last_request_ms + FIRMWARE_CHUNK_RETRY_MS;
    return enrolled && retry < expiry ? retry : expiry;
}

bool edge_firmware_chunk_request(const uint8_t platform_id[16],
                                 iot_edge_v1_FirmwareChunkRequest *request,
                                 bool force) {
    if (!edge_firmware_receiving(platform_id) || request == NULL)
        return false;
    const uint64_t now = edge_monotonic_ms();
    if (!edge_firmware_stream_request_due(now, transfer.last_request_ms,
            FIRMWARE_CHUNK_RETRY_MS, force))
        return false;
    memset(request, 0, sizeof(*request));
    request->request_id.size = 16U;
    memcpy(request->request_id.bytes, transfer.request.request_id.bytes, 16U);
    request->offset = transfer.offset;
    transfer.last_request_ms = now;
    return true;
}

edge_firmware_chunk_result edge_firmware_receive_chunk(
    const uint8_t platform_id[16], const iot_edge_v1_FirmwareChunk *chunk,
    char *error, size_t error_size) {
    if (!edge_firmware_receiving(platform_id)) {
        edge_set_error(error, error_size, "no firmware WS transfer is receiving");
        return EDGE_FIRMWARE_CHUNK_FAILED;
    }
    if (chunk == NULL || chunk->request_id.size != 16U ||
        memcmp(chunk->request_id.bytes, transfer.request.request_id.bytes, 16U) != 0)
        return fail_transfer("firmware WS chunk identity mismatch", error, error_size);
    if (chunk->error[0] != '\0')
        return fail_transfer(chunk->error, error, error_size);
    const edge_firmware_stream_decision decision = edge_firmware_stream_evaluate(
        transfer.offset, transfer.request.size_bytes, chunk->offset,
        chunk->data.size, sizeof(chunk->data.bytes), chunk->eof);
    if (decision == EDGE_FIRMWARE_STREAM_INVALID)
        return fail_transfer("firmware WS chunk bounds are invalid", error, error_size);
    if (decision == EDGE_FIRMWARE_STREAM_DUPLICATE) {
        edge_set_error(error, error_size, "duplicate firmware WS chunk ignored");
        return EDGE_FIRMWARE_CHUNK_WAIT;
    }
    if (decision == EDGE_FIRMWARE_STREAM_GAP) {
        edge_set_error(error, error_size, "firmware WS chunk gap; retrying");
        return EDGE_FIRMWARE_CHUNK_WAIT;
    }
    const uint64_t next_offset = transfer.offset + chunk->data.size;

    if (!firmware_space(transfer.request.size_bytes, transfer.offset))
        return fail_transfer("insufficient free space for firmware update", error, error_size);
    if (!edge_pwrite_all(transfer.image_fd, chunk->data.bytes, chunk->data.size,
                         (off_t)transfer.offset))
        return fail_transfer("cannot write firmware WS chunk", error, error_size);
    transfer.offset = next_offset;
    transfer.last_progress_ms = edge_monotonic_ms();
    if (decision == EDGE_FIRMWARE_STREAM_ACCEPT) {
        (void)write_status(&transfer, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_DOWNLOADING,
                           "receiving firmware over WebSocket");
        edge_set_error(error, error_size, "firmware WS chunk accepted");
        return EDGE_FIRMWARE_CHUNK_NEXT;
    }
    /* The image is in tmpfs and is read back in full by the verifier. */
    const bool sealed = close(transfer.image_fd) == 0;
    transfer.image_fd = -1;
    if (!sealed)
        return fail_transfer("cannot flush firmware image", error, error_size);
    firmware_verifier owner = {.size = transfer.offset, .pid = -1};
    memcpy(owner.platform_id, platform_id, 16U);
    memcpy(owner.request_id, transfer.request.request_id.bytes, 16U);
    if (!edge_file_write_atomic(FIRMWARE_VERIFYING, FIRMWARE_VERIFYING ".tmp",
                                &owner, sizeof(owner), false))
        return fail_transfer("cannot persist firmware verification state", error, error_size);
    if (!write_status(&transfer, iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_VERIFYING,
                      "verifying firmware sha256")) {
        unlink(FIRMWARE_VERIFYING);
        return fail_transfer("cannot persist firmware progress", error, error_size);
    }

    /* A direct child survives reload and is reaped by libev. Never wait on
     * an intermediate process in the WebSocket receive path. */
    const pid_t worker = fork();
    if (worker < 0) {
        unlink(FIRMWARE_VERIFYING);
        return fail_transfer("cannot start firmware verification worker", error, error_size);
    }
    if (worker == 0) {
        edge_process_reset_signals();
        edge_process_close_inherited_fds(transfer.lock_fd);
        if (setsid() < 0)
            child_failure(&transfer, "cannot isolate firmware verification worker");
        firmware_child(&transfer);
    }
    const int fd = open(FIRMWARE_VERIFYING, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)edge_pwrite_all(fd, &worker, sizeof(worker), offsetof(firmware_verifier, pid));
        close(fd);
    }
    /* LOCK_UN here would also release the verifier's inherited lock. */
    close(transfer.lock_fd);
    reset_transfer();
    edge_set_error(error, error_size, "firmware WS transfer completed");
    return EDGE_FIRMWARE_CHUNK_COMPLETE;
}

bool edge_firmware_read_status(const uint8_t platform_id[16],
                               iot_edge_v1_FirmwareUpdateResult *result) {
    if (platform_id == NULL || result == NULL)
        return false;
    const bool verifying = edge_firmware_verifier(platform_id, NULL) != 0;
    char path[96], claimed[104];
    claimed_status_path(platform_id, claimed);
    int input = open(claimed, O_RDONLY | O_CLOEXEC);
    if (input < 0 && errno == ENOENT) {
        status_path(platform_id, path);
        /* Claim the snapshot atomically. A child can publish the next status
         * while we send this one, without our acknowledgement deleting it. */
        if (rename(path, claimed) == 0)
            input = open(claimed, O_RDONLY | O_CLOEXEC);
    }
    if (input < 0)
        return false;
    firmware_status value;
    if (!read_status_record(input, &value)) {
        unlink(claimed);
        return false;
    }
    if (verifying && value.state == iot_edge_v1_FirmwareUpdateState_FIRMWARE_UPDATE_FAILED)
        return false;
    memset(result, 0, sizeof(*result));
    result->request_id.size = 16U;
    memcpy(result->request_id.bytes, value.request_id, 16U);
    result->state = (iot_edge_v1_FirmwareUpdateState)value.state;
    result->downloaded_bytes = value.downloaded_bytes;
    result->total_bytes = value.total_bytes;
    result->progress_percent = value.progress_percent;
    snprintf(result->message, sizeof(result->message), "%s", value.message);
    return true;
}

void edge_firmware_ack_status(const uint8_t platform_id[16]) {
    char claimed[104];
    claimed_status_path(platform_id, claimed);
    unlink(claimed);
}

bool edge_firmware_active(void) {
    expire_transfer();
    return transfer.lock_fd >= 0 || edge_firmware_lock_active();
}

bool edge_firmware_lock_active(void) {
    const int lock = open(FIRMWARE_LOCK, O_RDONLY | O_CLOEXEC);
    if (lock < 0)
        return errno != ENOENT;
    firmware_verifier owner;
    const bool active = flock(lock, LOCK_EX | LOCK_NB) != 0 ||
        (read_verifier(&owner) && owner.handoff_ms > edge_monotonic_ms());
    close(lock);
    return active;
}

bool edge_firmware_has_status(const uint8_t platform_id[16]) {
    if (platform_id == NULL)
        return false;
    char path[96], claimed[104];
    status_path(platform_id, path);
    claimed_status_path(platform_id, claimed);
    return access(path, F_OK) == 0 || access(claimed, F_OK) == 0;
}

void edge_firmware_clear_traffic_flush(void) {
    unlink(FIRMWARE_TRAFFIC_FLUSHED);
}

void edge_firmware_mark_traffic_flushed(void) {
    const int output = open(FIRMWARE_TRAFFIC_FLUSHED, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (output >= 0)
        close(output);
}

bool edge_firmware_wait_traffic_flush(uint32_t timeout_ms) {
    if (timeout_ms == 0U)
        return access(FIRMWARE_TRAFFIC_FLUSHED, F_OK) == 0;
    const uint64_t deadline = edge_monotonic_ms() + timeout_ms;
    /* Subscribe before checking, including an ACK immediately after fork. */
    const int fd = firmware_watch(IN_CREATE);
    bool flushed = access(FIRMWARE_TRAFFIC_FLUSHED, F_OK) == 0;
    while (!flushed && fd >= 0 && edge_process_wait_readable(fd, deadline) > 0) {
        if (firmware_event(fd, FIRMWARE_TRAFFIC_FLUSHED, IN_CREATE))
            flushed = access(FIRMWARE_TRAFFIC_FLUSHED, F_OK) == 0;
    }
    if (fd >= 0)
        close(fd);
    return flushed;
}
