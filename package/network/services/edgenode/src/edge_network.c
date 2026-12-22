#include "edge_network.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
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

#define NETWORK_CONFIRMED UINT64_MAX
#define NETWORK_RESTORE_ATTEMPTS 3U

typedef struct {
    edge_network_marker ids;
    uint64_t deadline_ms;
    bool switch_mode;
} edge_network_transaction;

static bool reload_network(bool switch_mode, bool restoring);
static bool restore_network_once(bool switch_mode);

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
                            const char *protected_device_name, int guard_fd,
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
        /* No save (including UCI deltas) until the owner knows all backups are complete. */
        if (guard_fd >= 0 && send(guard_fd, "C", 1, MSG_NOSIGNAL) != 1)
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
        if (guard_fd < 0) {
            if (!restore_network_once(request->switch_mode)) {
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
    return validate_request(request, error, error_size) &&
           prepare_request(request, protected_device_name, -1, error, error_size);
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

static bool reload_network(bool switch_mode, bool restoring) {
    const bool reload_mwan3 = access(EDGE_MWAN3_BACKUP_PATH, F_OK) == 0;
    const char *mode = reload_mwan3 ? (restoring ? "restore-managed-mwan3" : "defer-managed-mwan3") :
                       switch_mode ? "edgenode-switch" : NULL;
    const char *network[] = {"/etc/init.d/network", "reload", mode, NULL};
    if (access(EDGE_NETWORK_BACKUP_PATH, F_OK) == 0 && edge_process_run(network, -1, -1) != 0)
        return false;
    if (access(EDGE_DHCP_BACKUP_PATH, F_OK) == 0) {
        const char *dnsmasq[] = {"/etc/init.d/dnsmasq", "reload", NULL};
        const char *odhcpd[] = {"/etc/init.d/odhcpd", "reload", NULL};
        if (edge_process_run(dnsmasq, -1, -1) != 0 ||
            (access(odhcpd[0], X_OK) == 0 && edge_process_run(odhcpd, -1, -1) != 0))
            return false;
    }
    const char *mwan3[] = {MWAN3_SERVICE, "reload", NULL};
    return !reload_mwan3 || edge_process_run(mwan3, -1, -1) == 0;
}

static bool restore_network(bool switch_mode) {
    for (unsigned attempt = 0U; attempt < NETWORK_RESTORE_ATTEMPTS; ++attempt) {
        if (attempt != 0U)
            sleep(1U);
        if (restore_network_once(switch_mode))
            return true;
    }
    return false;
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

static bool pending_lock(int fd, int operation) {
    int result;
    do {
        result = flock(fd, operation);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool set_deadline(int fd, uint64_t deadline) {
    return edge_pwrite_all(fd, &deadline, sizeof(deadline),
                           offsetof(edge_network_transaction, deadline_ms));
}

/* The detached worker keeps the pending inode across daemon reloads/stops.
 * Its exclusive lock is released only while accepting confirmation. */
static bool wait_for_confirmation(int fd, uint32_t timeout_sec) {
    const uint64_t started_ms = edge_monotonic_ms();
    const uint64_t deadline = started_ms + (uint64_t)timeout_sec * 1000U;
    if (!started_ms || !set_deadline(fd, deadline))
        return false;
    for (;;) {
        (void)pending_lock(fd, LOCK_UN);
        sleep(1U);
        if (!pending_lock(fd, LOCK_EX))
            return false;

        uint64_t state;
        if (pread(fd, &state, sizeof(state),
                  offsetof(edge_network_transaction, deadline_ms)) ==
                (ssize_t)sizeof(state) && state == NETWORK_CONFIRMED)
            return true;
        const uint64_t now_ms = edge_monotonic_ms();
        if (!now_ms || now_ms >= deadline)
            return false;
    }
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

static int reserve_transaction(const edge_network_transaction *transaction) {
    const int fd = open(EDGE_NETWORK_PENDING_PATH, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (!pending_lock(fd, LOCK_EX) || !edge_write_all(fd, transaction, sizeof(*transaction))) {
        unlink(EDGE_NETWORK_PENDING_PATH);
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}

static _Noreturn void watch_transaction(int fd, const edge_network_transaction *transaction,
                                        uint32_t timeout_sec) {
    sleep(1U);
    if (reload_network(transaction->switch_mode, false) && wait_for_confirmation(fd, timeout_sec)) {
        edge_net_discard_backups();
        unlink(EDGE_NETWORK_PENDING_PATH);
        _exit(0);
    }
    _exit(finish_rollback(&transaction->ids, restore_network(transaction->switch_mode)) ? 0 : 1);
}

bool edge_network_activate(uint32_t rollback_timeout_sec,
                           bool switch_mode,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]) {
    if (rollback_timeout_sec < 30U || rollback_timeout_sec > 300U ||
        platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction = {.switch_mode = switch_mode};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request_id, 16U);
    const int fd = reserve_transaction(&transaction);
    if (fd < 0) {
        if (errno != EEXIST)
            (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
        return false;
    }
    const int worker = edge_process_detach();
    if (worker < 0)
        (void)finish_rollback(&transaction.ids, restore_network_once(switch_mode));
    if (worker == 0) {
        edge_process_close_inherited_fds(fd);
        watch_transaction(fd, &transaction, rollback_timeout_sec);
    }
    close(fd);
    return worker > 0;
}

/* Only the writer is subject to the preparation timeout. The detached owner
 * survives daemon reload, closes the transaction and performs any recovery. */
static bool prepare_supervised(const iot_edge_v1_NetworkConfigRequest *request,
                               const char *protected_name, edge_network_job_reply *reply) {
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel) != 0)
        return false;
    const pid_t writer = fork();
    if (writer == 0) {
        close(channel[0]);
        edge_process_close_inherited_fds(channel[1]);
        reply->activated = prepare_request(request, protected_name, channel[1],
                                           reply->message, sizeof(reply->message));
        _exit(send(channel[1], reply, sizeof(*reply), MSG_NOSIGNAL) == (ssize_t)sizeof(*reply)
                  ? 0 : 1);
    }
    close(channel[1]);
    bool committing = false;
    if (writer > 0) {
        const uint64_t deadline = edge_monotonic_ms() + 120000U;
        struct pollfd event = {.fd = channel[0], .events = POLLIN};
        for (;;) {
            const uint64_t now = edge_monotonic_ms();
            const int ready = now < deadline ? poll(&event, 1, (int)(deadline - now)) : 0;
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0) {
                (void)kill(writer, SIGKILL);
                break;
            }
            const ssize_t size = recv(channel[0], reply, sizeof(*reply), 0);
            if (size == 1) {
                committing = true;
                *reply = (edge_network_job_reply){0};
                continue;
            }
            if (size != (ssize_t)sizeof(*reply))
                *reply = (edge_network_job_reply){0};
            break;
        }
        while (waitpid(writer, NULL, 0) < 0 && errno == EINTR) {}
        /* The first save can race the timeout between poll and kill. */
        char phase;
        if (!committing && recv(channel[0], &phase, 1, MSG_DONTWAIT) == 1 && phase == 'C')
            committing = true;
    }
    close(channel[0]);
    return committing;
}

bool edge_network_start(const iot_edge_v1_NetworkConfigRequest *request,
                        const char *protected_device_name, const uint8_t platform_id[16],
                        int notify_fd, char *error, size_t error_size) {
    if (!validate_request(request, error, error_size))
        return false;
    const int owner = edge_process_detach();
    if (owner < 0)
        edge_net_set_error(error, error_size, "cannot start network rollback watchdog");
    if (owner != 0)
        return owner > 0;

    edge_process_reset_signals();
    edge_process_close_inherited_fds(notify_fd);
    edge_network_transaction transaction = {.switch_mode = request->switch_mode};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request->request_id.bytes, 16U);
    edge_network_job_reply reply = {0};
    const int fd = reserve_transaction(&transaction);
    if (fd < 0) {
        edge_net_set_error(reply.message, sizeof(reply.message), "cannot reserve network configuration");
    } else {
        /* If stop won the race before reservation, a replacement daemon may
         * already have admitted another mutation. Do not start new writes. */
        char unused;
        if (recv(notify_fd, &unused, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
            unlink(EDGE_NETWORK_PENDING_PATH);
            _exit(1);
        }
        const bool committing = prepare_supervised(request, protected_device_name, &reply);
        if (!reply.activated) {
            if (committing)
                (void)finish_rollback(&transaction.ids, restore_network(request->switch_mode));
            else {
                edge_net_discard_backups();
                unlink(EDGE_NETWORK_PENDING_PATH);
            }
            if (!reply.message[0])
                edge_net_set_error(reply.message, sizeof(reply.message),
                                   "network configuration worker timed out or exited");
        }
    }
    ssize_t sent;
    do {
        sent = send(notify_fd, &reply, sizeof(reply), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    close(notify_fd);
    if (!reply.activated)
        _exit(1);
    watch_transaction(fd, &transaction, request->rollback_timeout_sec);
}

static int open_confirmation(const uint8_t platform_id[16],
                             edge_network_transaction *transaction) {
    const int fd = open(EDGE_NETWORK_PENDING_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat status;
    if (pending_lock(fd, LOCK_EX | LOCK_NB) &&
        read(fd, transaction, sizeof(*transaction)) == (ssize_t)sizeof(*transaction) &&
        transaction->deadline_ms != NETWORK_CONFIRMED &&
        memcmp(transaction->ids.platform_id, platform_id, 16U) == 0 &&
        fstat(fd, &status) == 0 && status.st_nlink != 0) {
        if (transaction->switch_mode && !edge_net_switch_management_ready()) {
            close(fd);
            return -1;
        }
        const uint64_t now_ms = edge_monotonic_ms();
        if (now_ms && now_ms < transaction->deadline_ms)
            return fd;
    }
    close(fd);
    return -1;
}

bool edge_network_probe_ready(const uint8_t platform_id[16], uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    memcpy(request_id, transaction.ids.request_id, 16U);
    close(fd);
    return true;
}

bool edge_network_confirm(const uint8_t platform_id[16], const uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    const bool confirmed = memcmp(transaction.ids.request_id, request_id, 16U) == 0 &&
                           set_deadline(fd, NETWORK_CONFIRMED);
    close(fd);
    return confirmed;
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
