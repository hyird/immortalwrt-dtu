#include "edge_network.h"

#include <errno.h>
#include <fcntl.h>
#include <ev.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <uci.h>

#include "edge_network_internal.h"
#include "edge_network_stage.h"
#include "edge_paths.h"
#include "edge_process.h"
#include "edge_util.h"

#define OWNER_NAME "network.owner"
#define OWNER_PATH EDGE_NETWORK_STATE_DIR "/" OWNER_NAME
#define STAGING_PATH EDGE_NETWORK_PENDING_PATH ".new"
#define NETWORK_FORMAT 0x4e01U
#define NETWORK_CONFIRMED UINT64_MAX
#define NETWORK_COMMITTING (UINT64_MAX - 1U)
#define NETWORK_RESTORED (UINT64_MAX - 2U)
#define NETWORK_FAILED (UINT64_MAX - 3U)
#define NETWORK_CHECK_MS 750U
#define NETWORK_RESTORE_ATTEMPTS 3U

typedef struct {
    edge_network_marker ids;
    uint64_t deadline_ms;
    bool switch_mode;
    uint16_t format;
    pid_t owner;
} edge_network_transaction;

static bool reload_network(bool switch_mode, bool restoring);
static bool restore_network(int guard, bool switch_mode, unsigned attempts);
static int take_ownership(void);
static bool set_deadline(int fd, uint64_t deadline);

bool edge_network_pending(void) {
    return access(EDGE_NETWORK_PENDING_PATH, F_OK) == 0;
}

static void edge_net_discard_backups(void) {
    unlink(EDGE_NETWORK_BACKUP_PATH);
    unlink(EDGE_DHCP_BACKUP_PATH);
    unlink(EDGE_MWAN3_BACKUP_PATH);
}

static bool edge_net_commit_package(struct uci_context *context, struct uci_package *package) {
    return !package || (uci_save(context, package) == UCI_OK &&
                        uci_commit(context, &package, false) == UCI_OK);
}

static bool validate_request(const iot_edge_v1_NetworkConfigRequest *request,
                             char *error, size_t error_size) {
    if (edge_network_pending()) {
        edge_net_set_error(error, error_size, "another network change is waiting for confirmation");
        return false;
    }
    if (access(EDGE_NETWORK_BACKUP_PATH, F_OK) == 0 || access(EDGE_DHCP_BACKUP_PATH, F_OK) == 0 ||
        access(EDGE_MWAN3_BACKUP_PATH, F_OK) == 0) {
        edge_net_set_error(error, error_size, "previous network backup requires recovery");
        return false;
    }
    /* The watchdog has only one slot per outcome. Don't overwrite a report
     * that could not be queued before this request. */
    edge_network_marker marker;
    bool restored;
    if (edge_network_read_rollback(&marker, &restored)) {
        edge_net_set_error(error, error_size, "previous network rollback report is pending");
        return false;
    }
    if (!request || request->request_id.size != 16U) {
        edge_net_set_error(error, error_size, "network request ID must be 16 bytes");
        return false;
    }
    if (request->rollback_timeout_sec < 30U || request->rollback_timeout_sec > 300U) {
        edge_net_set_error(error, error_size, "rollback timeout must be between 30 and 300 seconds");
        return false;
    }
    if ((unsigned)request->uplink_preference >=
        sizeof(edge_net_uplink_policies) / sizeof(edge_net_uplink_policies[0])) {
        edge_net_set_error(error, error_size, "uplink preference is invalid");
        return false;
    }
    const bool managed = request->switch_mode || request->uplink_preference != 0;
    if (managed && request->interfaces_count) {
        edge_net_set_error(error, error_size,
                           "managed networking cannot be combined with manual interface edits");
        return false;
    }
    return true;
}

static bool prepare_request(const iot_edge_v1_NetworkConfigRequest *request,
                            const char *protected_device_name, int guard, int pending,
                            char *error, size_t error_size) {
    const bool managed = request->switch_mode || request->uplink_preference != 0;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *network = NULL;
    if (!context || uci_load(context, "network", &network) != UCI_OK) {
        edge_net_set_error(error, error_size, "cannot read UCI network configuration");
        if (context)
            uci_free_context(context);
        return false;
    }

    edge_net_changes changes;
    const edge_net_stage_result stage = managed
        ? edge_net_stage_managed(context, network, request, protected_device_name,
                                 &changes, error, error_size)
        : edge_net_stage_interfaces(context, network, request, protected_device_name,
                                    &changes, error, error_size);
    bool ok = false;
    switch (stage) {
    case EDGE_NET_STAGE_INVALID:
        break;
    case EDGE_NET_STAGE_ABORT:
        edge_net_discard_backups();
        break;
    case EDGE_NET_STAGE_READY:
        /* Persist the recovery boundary before even the first UCI delta. */
        if (pending >= 0 && !set_deadline(pending, NETWORK_COMMITTING))
            break;
        ok = edge_net_commit_package(context, changes.network) &&
             edge_net_commit_package(context, changes.dhcp) &&
             edge_net_commit_package(context, changes.mwan3);
        if (ok)
            break;
        /* fall through */
    case EDGE_NET_STAGE_REJECTED:
        /* Supervised recovery belongs to the detached owner, even if this
         * writer dies. A direct caller must restore before returning. */
        if (pending < 0) {
            if (!restore_network(guard, request->switch_mode, 1U)) {
                edge_net_set_error(error, error_size,
                    "UCI rejected the network configuration; rollback failed, backup retained");
                break;
            }
            edge_net_discard_backups();
        }
        edge_net_set_error(error, error_size, "UCI rejected the network configuration");
        break;
    }
    uci_free_context(context);
    return ok;
}

bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size) {
    const int guard = take_ownership();
    if (guard < 0) {
        edge_net_set_error(error, error_size, "cannot reserve network configuration");
        return false;
    }
    const bool ok = validate_request(request, error, error_size) &&
                    prepare_request(request, protected_device_name, guard, -1, error, error_size);
    close(guard);
    return ok;
}

static bool restore_package(const char *name, const char *backup) {
    FILE *input = fopen(backup, "r");
    if (input == NULL)
        return false;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool restored = context != NULL &&
                    uci_import(context, input, name, &package, true) == UCI_OK &&
                    package != NULL && !ferror(input);
    const bool closed = fclose(input) == 0;
    /* Imported packages have no path or delta backing. Overwrite commit assigns
     * the configured path and writes the complete backup, rather than merging
     * the rejected transaction's changes back into it. */
    if (restored && closed)
        restored = uci_commit(context, &package, true) == UCI_OK;
    else
        restored = false;
    if (package != NULL) {
        uci_unload(context, package);
        package = NULL;
    }
    if (restored) {
        /* A failed prepare commit can leave saved deltas. Drop those too, or
         * the next UCI load would reapply the rejected configuration. */
        struct uci_ptr ptr = {.package = name};
        restored = uci_revert(context, &ptr) == UCI_OK;
        if (ptr.p != NULL)
            uci_unload(context, ptr.p);
    }
    if (context != NULL)
        uci_free_context(context);
    return restored;
}

static bool restore_network_once(bool switch_mode) {
    bool restored = true;
    if (access(EDGE_NETWORK_BACKUP_PATH, F_OK) == 0)
        restored &= restore_package("network", EDGE_NETWORK_BACKUP_PATH);
    if (access(EDGE_DHCP_BACKUP_PATH, F_OK) == 0)
        restored &= restore_package("dhcp", EDGE_DHCP_BACKUP_PATH);
    if (access(EDGE_MWAN3_BACKUP_PATH, F_OK) == 0)
        restored &= restore_package("mwan3", EDGE_MWAN3_BACKUP_PATH);
    return restored && reload_network(switch_mode, true);
}

static bool run_reload(const char *const argv[], bool restoring) {
    /* The rollback writer leads a process group. Its outer deadline must
     * terminate service scripts as well as the process waiting for them. */
    return restoring ? edge_process_run_in_group(argv, -1, -1, false, 30000U) == 0
                     : edge_process_run(argv, -1, -1) == 0;
}

static bool reload_network(bool switch_mode, bool restoring) {
    const bool reload_mwan3 = access(EDGE_MWAN3_BACKUP_PATH, F_OK) == 0;
    const char *mode = reload_mwan3 ? (restoring ? "restore-managed-mwan3" : "defer-managed-mwan3") :
                       switch_mode ? "edgenode-switch" : NULL;
    const char *network[] = {"/etc/init.d/network", "reload", mode, NULL};
    if (access(EDGE_NETWORK_BACKUP_PATH, F_OK) == 0 && !run_reload(network, restoring))
        return false;
    if (access(EDGE_DHCP_BACKUP_PATH, F_OK) == 0) {
        const char *dnsmasq[] = {"/etc/init.d/dnsmasq", "reload", NULL};
        const char *odhcpd[] = {"/etc/init.d/odhcpd", "reload", NULL};
        if (!run_reload(dnsmasq, restoring) ||
            (access(odhcpd[0], X_OK) == 0 && !run_reload(odhcpd, restoring)))
            return false;
    }
    const char *mwan3[] = {MWAN3_SERVICE, "reload", NULL};
    return !reload_mwan3 || run_reload(mwan3, restoring);
}

static bool write_marker(const char *path, const edge_network_marker *marker) {
    const int output = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (output < 0)
        return false;
    const bool written = edge_write_all(output, marker, sizeof(*marker));
    close(output);
    return written;
}

static bool read_marker(const char *path, edge_network_marker *marker) {
    const int input = open(path, O_RDONLY | O_CLOEXEC);
    if (input < 0)
        return false;
    const bool read_ok = read(input, marker, sizeof(*marker)) ==
                         (ssize_t)sizeof(*marker);
    close(input);
    return read_ok;
}

/* Process locks are released by exit before IN_CLOSE_WRITE. The owner and
 * its writer hold different bytes of a persistent inode. A replacement must
 * acquire both, even if the writer is still exiting after its parent died. */
static bool lock_range(int fd, off_t start, off_t length, short type) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET,
                         .l_start = start, .l_len = length};
    return fcntl(fd, F_SETLK, &lock) == 0;
}

static int take_ownership(void) {
    const int fd = open(OWNER_PATH, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 && !lock_range(fd, 0, 2, F_WRLCK)) {
        close(fd);
        errno = EBUSY;
        return -1;
    }
    return fd;
}

static pid_t fork_writer(int guard) {
    if (!lock_range(guard, 1, 1, F_UNLCK))
        return -1;
    const pid_t parent = getpid();
    const pid_t writer = fork();
    if (!writer) {
        edge_process_reset_signals();
        /* Check parent identity AFTER taking the writer lock. A new owner
         * either excludes this writer or must wait for its exit. */
        if (setpgid(0, 0) != 0 || !lock_range(guard, 1, 1, F_WRLCK) ||
            !edge_process_bind_parent(parent, SIGKILL, "edge-net-write"))
            _exit(1);
    }
    return writer;
}

static bool writer_succeeded(pid_t writer, uint64_t deadline) {
    if (writer < 0)
        return false;
    const int pidfd = edge_process_pidfd_open(writer);
    const bool ready = pidfd >= 0 && edge_process_wait_readable(pidfd, deadline) == 1 &&
                       edge_monotonic_ms() < deadline;
    if (!ready) {
        edge_process_kill_group(writer, SIGKILL);
        if (pidfd >= 0)
            (void)edge_process_wait_readable(pidfd,
                edge_monotonic_ms() + EDGE_NETWORK_WRITER_EXIT_MS);
    }
    if (pidfd >= 0)
        close(pidfd);
    int status;
    return waitpid(writer, &status, WNOHANG) == writer && ready &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool restore_network(int guard, bool switch_mode, unsigned attempts) {
    /* Direct activation can fail during the byte-0 handoff. Reclaim it
     * before releasing byte 1, so there is never an unowned transaction. */
    if (!lock_range(guard, 0, 1, F_WRLCK))
        return false;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (attempt && edge_process_wait_readable(-1, edge_monotonic_ms() + 1000U) < 0)
            break;
        const uint64_t deadline = edge_monotonic_ms() + EDGE_NETWORK_WRITER_TIMEOUT_MS;
        const pid_t writer = fork_writer(guard);
        if (!writer) {
            edge_process_close_inherited_fds(guard);
            _exit(restore_network_once(switch_mode) ? 0 : 1);
        }
        if (writer_succeeded(writer, deadline))
            return true;
        /* SIGKILL is not proof of exit. Never retry over a live writer. */
        if (!lock_range(guard, 1, 1, F_WRLCK))
            break;
    }
    return false;
}

static bool set_deadline(int fd, uint64_t deadline) {
    return edge_pwrite_all(fd, &deadline, sizeof(deadline),
                           offsetof(edge_network_transaction, deadline_ms));
}

static bool read_transaction(int fd, edge_network_transaction *transaction) {
    struct stat status;
    return pread(fd, transaction, sizeof(*transaction), 0) == (ssize_t)sizeof(*transaction) &&
           transaction->format == NETWORK_FORMAT && fstat(fd, &status) == 0 &&
           status.st_nlink && status.st_size == (off_t)sizeof(*transaction);
}

static int reserve_transaction(const edge_network_transaction *transaction) {
    /* Publish a complete record without ever replacing someone else's
     * reservation. Only the owner can touch the unpublished staging link. */
    (void)unlink(STAGING_PATH);
    const int fd = open(STAGING_PATH, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    const bool reserved = edge_write_all(fd, transaction, sizeof(*transaction)) &&
                          link(STAGING_PATH, EDGE_NETWORK_PENDING_PATH) == 0;
    int error = errno;
    close(fd);
    (void)unlink(STAGING_PATH);
    if (reserved) {
        /* Directory inotify reports the name used to open a file. Publish
         * subsequent phase writes through the pending name, not staging. */
        const int pending = open(EDGE_NETWORK_PENDING_PATH, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (pending >= 0)
            return pending;
        error = errno;
        (void)unlink(EDGE_NETWORK_PENDING_PATH);
    }
    errno = error;
    return -1;
}

static bool finish_rollback(const edge_network_marker *marker, bool restored) {
    if (restored)
        edge_net_discard_backups();
    const bool reported = write_marker(
        restored ? EDGE_NETWORK_ROLLED_BACK_PATH : EDGE_NETWORK_ROLLBACK_FAILED_PATH, marker);
    /* Failed recovery must not gate other mutations forever. The retained
     * backup independently prevents another network apply from replacing it. */
    unlink(EDGE_NETWORK_PENDING_PATH);
    return restored && reported;
}

/* Serialize the final decision with confirmation, never with a ubus query.
 * If a confirmer owns this short lock, its close will wake the guard. */
static bool settle_transaction(int guard, int fd) {
    edge_network_transaction transaction;
    if (!lock_range(fd, 0, 0, F_WRLCK) || !read_transaction(fd, &transaction))
        return false;
    const uint64_t state = transaction.deadline_ms;
    if (!state || state == NETWORK_CONFIRMED) {
        /* No UCI save started, or the platform already accepted this change. */
        edge_net_discard_backups();
        return unlink(EDGE_NETWORK_PENDING_PATH) == 0;
    }
    bool restored = state == NETWORK_RESTORED;
    if (!restored && state != NETWORK_FAILED) {
        if (!set_deadline(fd, NETWORK_COMMITTING))
            return false;
        (void)lock_range(fd, 0, 0, F_UNLCK);
        restored = restore_network(guard, transaction.switch_mode, NETWORK_RESTORE_ATTEMPTS);
        /* A takeover during cleanup must not re-apply half-deleted backups. */
        if (!set_deadline(fd, restored ? NETWORK_RESTORED : NETWORK_FAILED))
            return false;
    }
    /* Even after the grace deadline, an uninterruptible writer may still
     * own byte 1. Its close wakes recovery to publish the recorded outcome. */
    return lock_range(guard, 1, 1, F_WRLCK) && finish_rollback(&transaction.ids, restored);
}

static void confirmation_window(int fd, uint32_t timeout_sec) {
    const uint64_t started_ms = edge_monotonic_ms();
    const uint64_t deadline = started_ms + (uint64_t)timeout_sec * 1000U;
    const pid_t owner = getpid();
    if (!started_ms || !edge_pwrite_all(fd, &owner, sizeof(owner),
                                        offsetof(edge_network_transaction, owner)) ||
        !set_deadline(fd, deadline))
        return;
    const int events = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (events < 0)
        return;
    /* Arm before re-reading: a confirmation in the setup gap is either
     * already visible or will make the descriptor readable. */
    edge_network_transaction current;
    if (inotify_add_watch(events, EDGE_NETWORK_PENDING_PATH, IN_MODIFY) >= 0 &&
        read_transaction(fd, &current) && current.deadline_ms == deadline)
        (void)edge_process_wait_readable(events, deadline);
    close(events);
}

static _Noreturn void watch_transaction(int guard, int fd, bool switch_mode, uint32_t timeout_sec) {
    /* Allow the saved notification to leave before disrupting connectivity. */
    if (edge_process_wait_readable(-1, edge_monotonic_ms() + 1000U) == 0 &&
        reload_network(switch_mode, false))
        confirmation_window(fd, timeout_sec);
    _exit(settle_transaction(guard, fd) ? 0 : 1);
}

bool edge_network_activate(uint32_t rollback_timeout_sec,
                           bool switch_mode,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]) {
    if (rollback_timeout_sec < 30U || rollback_timeout_sec > 300U ||
        platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction = {.switch_mode = switch_mode, .format = NETWORK_FORMAT,
                                            .deadline_ms = NETWORK_COMMITTING};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request_id, 16U);
    const int guard = take_ownership();
    if (guard < 0)
        return false;
    const int fd = reserve_transaction(&transaction);
    if (fd < 0) {
        if (errno != EEXIST && !edge_network_pending())
            (void)finish_rollback(&transaction.ids, restore_network(guard, switch_mode, 1U));
        close(guard);
        return false;
    }
    /* This direct API already committed. Protect the handoff with byte 1;
     * if the parent exits first, a competing takeover can only roll back. */
    const pid_t worker = lock_range(guard, 0, 1, F_UNLCK) ? fork() : -1;
    if (worker < 0) {
        const bool restored = restore_network(guard, switch_mode, 1U);
        if (lock_range(guard, 1, 1, F_WRLCK))
            (void)finish_rollback(&transaction.ids, restored);
        else
            (void)set_deadline(fd, NETWORK_FAILED);
    }
    if (!worker) {
        edge_process_reset_signals();
        (void)setsid();
        if (!lock_range(guard, 0, 1, F_WRLCK))
            _exit(1);
        edge_process_close_inherited_fds(guard);
        const int pending = open(EDGE_NETWORK_PENDING_PATH, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        edge_network_transaction current;
        if (pending < 0 || !read_transaction(pending, &current) ||
            memcmp(&current.ids, &transaction.ids, sizeof(current.ids)))
            _exit(1);
        watch_transaction(guard, pending, switch_mode, rollback_timeout_sec);
    }
    close(fd);
    close(guard);
    return worker > 0;
}

static bool prepare_supervised(const iot_edge_v1_NetworkConfigRequest *request,
                               const char *protected_name, int guard, int fd, int notify_fd,
                               edge_network_job_reply *reply) {
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, channel) != 0)
        return false;
    const uint64_t deadline = edge_monotonic_ms() + EDGE_NETWORK_WRITER_TIMEOUT_MS;
    const pid_t writer = fork_writer(guard);
    if (!writer) {
        close(channel[0]);
        close(notify_fd);
        reply->activated = prepare_request(request, protected_name, guard, fd,
                                           reply->message, sizeof(reply->message));
        _exit(send(channel[1], reply, sizeof(*reply), MSG_NOSIGNAL) == (ssize_t)sizeof(*reply)
                  ? 0 : 1);
    }
    close(channel[1]);
    const bool received = writer_succeeded(writer, deadline) &&
        recv(channel[0], reply, sizeof(*reply), MSG_DONTWAIT) == (ssize_t)sizeof(*reply);
    close(channel[0]);
    return received;
}

bool edge_network_start(const iot_edge_v1_NetworkConfigRequest *request,
                        const char *protected_device_name, const uint8_t platform_id[16],
                        int notify_fd, char *error, size_t error_size) {
    if (!validate_request(request, error, error_size))
        return false;
    /* The default libev loop reaps direct children. No synchronous double
     * fork: this session leader survives both reloads and daemon exits. */
    const pid_t owner = fork();
    if (owner < 0)
        edge_net_set_error(error, error_size, "cannot start network rollback watchdog");
    if (owner != 0)
        return owner > 0;

    edge_process_reset_signals();
    (void)setsid();
    edge_process_close_inherited_fds(notify_fd);
    edge_network_transaction transaction = {.switch_mode = request->switch_mode,
                                            .format = NETWORK_FORMAT};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request->request_id.bytes, 16U);
    edge_network_job_reply reply = {0};
    const int guard = take_ownership();
    const int fd = guard >= 0 && validate_request(request, reply.message, sizeof(reply.message))
                 ? reserve_transaction(&transaction) : -1;
    if (fd < 0) {
        if (!reply.message[0])
            edge_net_set_error(reply.message, sizeof(reply.message), "cannot reserve network configuration");
    } else {
        char unused;
        if (recv(notify_fd, &unused, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
            unlink(EDGE_NETWORK_PENDING_PATH);
            _exit(1);
        }
        if (!prepare_supervised(request, protected_device_name, guard, fd, notify_fd, &reply))
            reply = (edge_network_job_reply){.message = "network configuration worker timed out or exited"};
        if (!reply.activated && lock_range(guard, 1, 1, F_WRLCK))
            (void)settle_transaction(guard, fd);
    }
    (void)send(notify_fd, &reply, sizeof(reply), MSG_NOSIGNAL | MSG_DONTWAIT);
    close(notify_fd);
    if (!reply.activated)
        _exit(1);
    watch_transaction(guard, fd, transaction.switch_mode, request->rollback_timeout_sec);
}

static struct {
    ev_io io;
    ev_timer retry;
    void (*changed)(void *context);
    void *context;
} guard_watch;

static bool unlocked(int fd) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    return fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type == F_UNLCK;
}

static void recover_pending(struct ev_loop *loop) {
    if (!edge_network_pending())
        return;
    /* Read-only probes cannot generate their own IN_CLOSE_WRITE events. */
    const int guard = open(OWNER_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (guard < 0)
        return;
    const bool orphan = unlocked(guard);
    close(guard);
    if (!orphan)
        return;
    const int input = open(EDGE_NETWORK_PENDING_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (input < 0)
        return;
    edge_network_transaction transaction;
    const bool eligible = unlocked(input) && read_transaction(input, &transaction);
    close(input);
    if (!eligible)
        return;
    const pid_t child = fork();
    if (child < 0) {
        ev_timer_stop(loop, &guard_watch.retry);
        ev_timer_set(&guard_watch.retry, 1., 0.);
        ev_timer_start(loop, &guard_watch.retry);
        return;
    }
    if (child)
        return;
    edge_process_reset_signals();
    (void)setsid();
    edge_process_close_inherited_fds(-1);
    const int ownership = take_ownership();
    if (ownership < 0)
        _exit(1);
    const int fd = open(EDGE_NETWORK_PENDING_PATH, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        _exit(1);
    /* The previous owner may have died immediately after link(). */
    (void)unlink(STAGING_PATH);
    _exit(settle_transaction(ownership, fd) ? 0 : 1);
}

static void retry_recovery(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)timer;
    (void)events;
    recover_pending(loop);
}

static void guard_event(struct ev_loop *loop, ev_io *io, int events) {
    (void)events;
    _Alignas(struct inotify_event) char buffer[4096];
    const ssize_t count = read(io->fd, buffer, sizeof(buffer));
    bool check_owner = false, changed = false;
    for (ssize_t pos = 0; pos + (ssize_t)sizeof(struct inotify_event) <= count;) {
        const struct inotify_event *event = (const void *)(buffer + pos);
        if (event->mask & IN_Q_OVERFLOW)
            changed = check_owner = true;
        if (event->len && !strcmp(event->name, EDGE_NETWORK_PENDING_NAME)) {
            changed |= (event->mask & (IN_MODIFY | IN_DELETE)) != 0;
            check_owner |= (event->mask & IN_CLOSE_WRITE) != 0;
        }
        if (event->len && !strcmp(event->name, OWNER_NAME))
            check_owner = true;
        pos += (ssize_t)(sizeof(*event) + event->len);
    }
    if (check_owner)
        recover_pending(loop);
    if (changed && guard_watch.changed)
        guard_watch.changed(guard_watch.context);
}

bool edge_network_guard_start(struct ev_loop *loop) {
    /* Supervision starts before the spool, including on a direct cold start. */
    if (mkdir(EDGE_NETWORK_STATE_DIR, 0700) != 0 && errno != EEXIST)
        return false;
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return false;
    if (inotify_add_watch(fd, EDGE_NETWORK_STATE_DIR,
                          IN_ONLYDIR | IN_DONT_FOLLOW | IN_CLOSE_WRITE | IN_DELETE | IN_MODIFY) < 0) {
        close(fd);
        return false;
    }
    ev_io_init(&guard_watch.io, guard_event, fd, EV_READ);
    ev_timer_init(&guard_watch.retry, retry_recovery, 0., 0.);
    ev_io_start(loop, &guard_watch.io);
    recover_pending(loop);
    return true;
}

void edge_network_guard_notify(void (*changed)(void *context), void *context) {
    guard_watch.changed = changed;
    guard_watch.context = context;
}

void edge_network_guard_stop(struct ev_loop *loop) {
    if (ev_is_active(&guard_watch.io)) {
        ev_io_stop(loop, &guard_watch.io);
        close(guard_watch.io.fd);
    }
    ev_timer_stop(loop, &guard_watch.retry);
    edge_network_guard_notify(NULL, NULL);
}

struct edge_network_check {
    struct edge_network_check **slot;
    ev_child child;
    ev_timer timer;
    uint64_t deadline;
    edge_network_transaction expected;
    int fd;
    bool confirm, changed;
    edge_network_checked done;
    void *context;
};

static bool open_window(const edge_network_transaction *transaction) {
    const uint64_t now = edge_monotonic_ms();
    return now && transaction->deadline_ms > now && transaction->deadline_ms < NETWORK_FAILED;
}

static bool still_owned(pid_t owner) {
    const int fd = open(OWNER_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    const bool active = fcntl(fd, F_GETLK, &lock) == 0 &&
                        lock.l_type == F_WRLCK && lock.l_pid == owner;
    close(fd);
    return active;
}

static bool complete_check(int fd, const edge_network_transaction *expected, bool confirm) {
    edge_network_transaction current;
    return lock_range(fd, 0, 0, confirm ? F_WRLCK : F_RDLCK) &&
           read_transaction(fd, &current) && open_window(&current) &&
           current.owner == expected->owner && still_owned(current.owner) &&
           current.deadline_ms == expected->deadline_ms && current.switch_mode == expected->switch_mode &&
           !memcmp(&current.ids, &expected->ids, sizeof(current.ids)) &&
           (!confirm || set_deadline(fd, NETWORK_CONFIRMED));
}

void edge_network_check_cancel(struct ev_loop *loop, struct edge_network_check **slot) {
    struct edge_network_check *check = *slot;
    if (!check)
        return;
    if (ev_is_active(&check->child)) {
        ev_child_stop(loop, &check->child);
        (void)kill(check->child.pid, SIGKILL);
    }
    ev_timer_stop(loop, &check->timer);
    close(check->fd);
    *slot = NULL;
    free(check);
}

static void finish_check(struct ev_loop *loop, struct edge_network_check *check,
                         bool ready, bool failed) {
    const bool confirmed = check->confirm;
    const bool valid = ready && complete_check(check->fd, &check->expected, confirmed);
    const edge_network_marker ids = check->expected.ids;
    edge_network_checked done = check->done;
    void *context = check->context;
    const bool retry = failed || check->changed;
    edge_network_check_cancel(loop, check->slot);
    if (valid || retry)
        done(context, valid ? ids.request_id : NULL, confirmed);
}

static void management_result(struct ev_loop *loop, ev_child *child, int events) {
    (void)events;
    struct edge_network_check *check = child->data;
    ev_child_stop(loop, child);
    const bool failed = !WIFEXITED(child->rstatus) || edge_monotonic_ms() >= check->deadline;
    finish_check(loop, check, !failed && WEXITSTATUS(child->rstatus) == 0, failed);
}

static void management_timeout(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)events;
    finish_check(loop, timer->data, false, true);
}

void edge_network_check_start(struct ev_loop *loop, struct edge_network_check **slot,
                              const uint8_t platform_id[16], const uint8_t *confirm_id,
                              edge_network_checked done, void *context) {
    if (*slot) {
        (*slot)->changed = true;
        return;
    }
    const bool confirm = confirm_id != NULL;
    const int fd = open(EDGE_NETWORK_PENDING_PATH, (confirm ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return;
    edge_network_transaction transaction;
    if (!read_transaction(fd, &transaction) || !open_window(&transaction) ||
        memcmp(transaction.ids.platform_id, platform_id, 16U) ||
        (confirm && memcmp(transaction.ids.request_id, confirm_id, 16U))) {
        close(fd);
        return;
    }
    if (!transaction.switch_mode) {
        const bool ok = complete_check(fd, &transaction, confirm);
        close(fd);
        if (ok)
            done(context, transaction.ids.request_id, confirm);
        return;
    }
    /* Pin the inode, not the lock. Only the parent can admit a ping or
     * commit a pong, after checking the same linked transaction again. */
    struct edge_network_check *check = malloc(sizeof(*check));
    const pid_t parent = getpid();
    const uint64_t deadline = edge_monotonic_ms() + NETWORK_CHECK_MS;
    const pid_t worker = check ? fork() : -1;
    if (worker < 0) {
        close(fd);
        free(check);
        done(context, NULL, confirm);
        return;
    }
    if (!worker) {
        edge_process_reset_signals();
        if (!edge_process_bind_parent(parent, SIGKILL, "edge-net-check"))
            _exit(2);
        edge_process_close_inherited_fds(-1);
        _exit(edge_net_switch_management_ready() ? 0 : 1);
    }
    *slot = check;
    check->slot = slot;
    check->context = context;
    check->done = done;
    check->confirm = confirm;
    check->changed = false;
    check->fd = fd;
    check->expected = transaction;
    check->deadline = deadline < transaction.deadline_ms ? deadline : transaction.deadline_ms;
    const uint64_t now = edge_monotonic_ms();
    const uint64_t remaining = now < check->deadline ? check->deadline - now : 0;
    ev_timer_init(&check->timer, management_timeout, (ev_tstamp)remaining / 1000., 0.);
    ev_child_init(&check->child, management_result, worker, 0);
    check->child.data = check->timer.data = check;
    ev_child_start(loop, &check->child);
    ev_timer_start(loop, &check->timer);
}

bool edge_network_read_rollback(edge_network_marker *marker, bool *restored) {
    if (!marker || !restored || edge_network_pending())
        return false;
    *restored = read_marker(EDGE_NETWORK_ROLLED_BACK_PATH, marker);
    return *restored || read_marker(EDGE_NETWORK_ROLLBACK_FAILED_PATH, marker);
}

bool edge_network_ack_rollback(const edge_network_marker *marker, bool restored) {
    const char *path = restored ? EDGE_NETWORK_ROLLED_BACK_PATH : EDGE_NETWORK_ROLLBACK_FAILED_PATH;
    edge_network_marker current;
    return marker && !edge_network_pending() && read_marker(path, &current) &&
           !memcmp(&current, marker, sizeof(current)) && unlink(path) == 0;
}
