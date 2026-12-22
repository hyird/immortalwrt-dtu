#define _GNU_SOURCE
#include "edge_app_services.h"
#include "edge_async_job.h"
#include "edge_ws_system.h"
#include "edge_paths.h"
#include "edge_mutation.h"
#include "edge_process.h"
#include "edge_util.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

#ifndef EDGE_VPN_JOB_DIRECTORY
#define EDGE_VPN_JOB_DIRECTORY EDGE_RUNTIME_DIR
#endif
#ifndef EDGE_VPN_CLEANUP_LOCK
#define EDGE_VPN_CLEANUP_LOCK EDGE_VPN_JOB_DIRECTORY "/vpn-cleanup.lock"
#endif
#ifndef EDGE_VPN_JOB_LOCK
#define EDGE_VPN_JOB_LOCK EDGE_VPN_JOB_DIRECTORY "/vpn-worker.lock"
#endif
#define VPN_JOB_TIMEOUT_MS 60000U
#define VPN_QUEUE_TIMEOUT_MS 120000U
#define VPN_ACTIVE_CHECK_SEC 0.05
#define VPN_REAP_POLL_SEC 0.02

typedef enum { VPN_RECOVER, VPN_APPLY, VPN_RESTORE, VPN_SHUTDOWN, VPN_CAPABILITY, VPN_SAMPLE } vpn_job;
typedef struct {
    edge_vpn_result result;
    bool busy, enabled, primed;
    uint64_t version, raw_rx, raw_tx, download, upload;
    iot_edge_v1_VpnCapabilities capability;
    char error[257];
} vpn_reply;
typedef struct {
    bool apply, shutdown;
    uint64_t epoch, deadline, restore_deadline, capability_at, sample_at;
    iot_edge_v1_VpnConfigRequest request, desired;
} vpn_pending;

struct edge_ws_vpn_worker {
    edge_app *app;
    struct ev_loop *loop;
    edge_async_job active;
    pid_t cleanup_pid;
    bool recovered, killed;
    uint64_t deadline, retry_at;
    size_t slot, next_slot, platform_count;
    edge_session *sessions;
    vpn_job job;
    vpn_reply reply;
    vpn_pending pending[EDGE_MAX_PLATFORMS];
};

static void vpn_schedule(edge_ws_vpn_worker *worker);

static void job_alarm(int signal_number) {
    (void)signal_number;
    (void)kill(0, SIGKILL);
    _exit(124);
}

static void prepare_job(int keep_fd, bool tied_to_parent, pid_t parent) {
    if (setpgid(0, 0) != 0 && getpgrp() != getpid())
        _exit(125);
    edge_process_reset_signals();
    (void)signal(SIGALRM, job_alarm);
    if (tied_to_parent && !edge_process_bind_parent(parent, SIGKILL, "edgenode-vpn"))
        _exit(125);
    edge_process_close_inherited_fds(keep_fd);
    alarm(VPN_JOB_TIMEOUT_MS / 1000U);
}

static int job_lock(void) {
    if (mkdir(EDGE_VPN_JOB_DIRECTORY, 0700) != 0 && errno != EEXIST)
        return -1;
    int fd = open(EDGE_VPN_JOB_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* OFD read locks survive fork and disappear on the last close. Only retiring
 * parents acquire them; jobs query without locking, so reservation never waits
 * for a normal job. A delayed old cleanup must finish before new work starts. */
static int open_cleanup_lock(void) {
    return open(EDGE_VPN_CLEANUP_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
}

static int reserve_cleanup(void) {
    int fd = open_cleanup_lock();
    struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
    if (fd >= 0 && fcntl(fd, F_OFD_SETLK, &lock) == 0)
        return fd;
    if (fd >= 0)
        close(fd);
    return -1;
}

static bool cleanup_pending(void) {
    int fd = open_cleanup_lock();
    if (fd < 0)
        return true;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    const bool pending = fcntl(fd, F_OFD_GETLK, &lock) != 0 || lock.l_type != F_UNLCK;
    close(fd);
    return pending;
}

bool edge_ws_vpn_mutating(const edge_app *app) {
    const edge_ws_vpn_worker *worker = edge_app_vpn_worker(app);
    return (worker && worker->active.pid > 0 && worker->job <= VPN_SHUTDOWN) ||
           cleanup_pending();
}

static void run_job(edge_ws_vpn_worker *worker, int fd, pid_t parent) {
    prepare_job(fd, true, parent);
    vpn_reply reply = {0};
    int lock = job_lock();
    if (lock >= 0 && cleanup_pending()) {
        close(lock);
        lock = -1;
    }
    if (lock < 0) {
        reply.busy = true;
    } else if (worker->job == VPN_RECOVER) {
        reply.result = edge_vpn_recover_resources() ? EDGE_VPN_APPLIED : EDGE_VPN_FAILED;
    } else {
        edge_vpn_session *session = &worker->sessions[worker->slot].vpn;
        const uint64_t before_rx = session->traffic.download;
        const uint64_t before_tx = session->traffic.upload;
        switch (worker->job) {
        case VPN_APPLY:
        case VPN_RESTORE: {
            const vpn_pending *pending = &worker->pending[worker->slot];
            const iot_edge_v1_VpnConfigRequest *request = worker->job == VPN_APPLY
                ? &pending->request : &pending->desired;
            reply.result = edge_vpn_apply(session, request, reply.error, sizeof(reply.error));
            break;
        }
        case VPN_SHUTDOWN:
            edge_vpn_shutdown(session);
            reply.result = EDGE_VPN_APPLIED;
            break;
        case VPN_CAPABILITY:
            reply.result = edge_vpn_collect_capability(session, &reply.capability)
                               ? EDGE_VPN_APPLIED : EDGE_VPN_FAILED;
            break;
        case VPN_SAMPLE:
            reply.result = edge_vpn_refresh(session) ? EDGE_VPN_APPLIED : EDGE_VPN_FAILED;
            break;
        case VPN_RECOVER:
            break;
        }
        reply.enabled = session->enabled;
        reply.version = session->applied_version;
        reply.primed = session->traffic.primed;
        reply.raw_rx = session->traffic.raw_rx;
        reply.raw_tx = session->traffic.raw_tx;
        reply.download = session->traffic.download - before_rx;
        reply.upload = session->traffic.upload - before_tx;
    }
    if (lock >= 0)
        close(lock);
    _exit(edge_job_send_reply(fd, &reply, sizeof(reply)) ? 0 : 1);
}

static void complete_apply(edge_ws_vpn_worker *worker, size_t slot,
                           edge_vpn_result result, const char *error) {
    vpn_pending *pending = &worker->pending[slot];
    edge_session *session = &worker->sessions[slot];
    pending->apply = false;
    if (!session->identity.enrolled || session->identity.epoch != pending->epoch)
        return;
    if (result == EDGE_VPN_APPLIED && !pending->shutdown) {
        if (pending->request.enabled)
            pending->desired = pending->request;
        else
            pending->desired.enabled = false;
        pending->restore_deadline = 0;
    }
    edge_ws_vpn_completed(session, &pending->request, result, error);
}

static void finish_job(edge_ws_vpn_worker *worker, uint64_t now) {
    vpn_reply *reply = &worker->reply;
    const bool received = worker->active.received;
    const edge_vpn_result result = received ? reply->result : EDGE_VPN_FAILED;
    if (received && reply->busy) {
        worker->retry_at = now + 500U;
        return;
    }
    if (worker->job == VPN_RECOVER) {
        worker->recovered = result == EDGE_VPN_APPLIED;
        worker->retry_at = now + (worker->recovered ? 0U : 5000U);
        if (worker->recovered) {
            for (size_t i = 0; i < worker->platform_count; ++i) {
                edge_session *session = &worker->sessions[i];
                vpn_pending *pending = &worker->pending[i];
                /* Cleanup removes working tunnels even when a replacement is
                 * queued. Keep restoration independent of that request. */
                if (!pending->desired.enabled || !session->identity.enrolled)
                    pending->restore_deadline = 0;
                else if (session->vpn.enabled)
                    pending->restore_deadline = now + VPN_QUEUE_TIMEOUT_MS;
                session->vpn.enabled = false;
                session->vpn.traffic.primed = false;
                pending->shutdown = false;
            }
        }
        return;
    }
    size_t slot = worker->slot;
    vpn_pending *pending = &worker->pending[slot];
    edge_session *session = &worker->sessions[slot];
    if (received) {
        if (worker->job == VPN_CAPABILITY) {
            pending->capability_at = now + 5000U;
            if (result == EDGE_VPN_APPLIED) {
                session->reporting.vpn_capability = reply->capability;
                session->reporting.vpn_capability_ready = true;
                edge_ws_vpn_capability_ready(session);
            }
        } else {
            /* ACK/report state belongs to the parent and may have advanced while
             * the job ran. Merge only newly observed counters, never its copy. */
            session->vpn.traffic.download += reply->download;
            session->vpn.traffic.upload += reply->upload;
            session->vpn.traffic.raw_rx = reply->raw_rx;
            session->vpn.traffic.raw_tx = reply->raw_tx;
            session->vpn.traffic.primed = reply->primed;
            session->vpn.enabled = reply->enabled;
            session->vpn.applied_version = reply->version;
        }
    } else {
        /* A killed helper may have partially changed global firewall resources.
         * Recover under the same lock before accepting any further VPN work. */
        worker->recovered = false;
        worker->retry_at = now + 1000U;
    }
    if (worker->job == VPN_APPLY) {
        /* A rejected replacement must not strand a tunnel removed by global
         * recovery or by a partially applied replacement. */
        if (received && result != EDGE_VPN_APPLIED && !session->vpn.enabled &&
            pending->desired.enabled && session->identity.enrolled && !pending->restore_deadline)
            pending->restore_deadline = now + VPN_QUEUE_TIMEOUT_MS;
        complete_apply(worker, slot, result,
                       received ? reply->error : "VPN worker timed out or exited");
    } else if (worker->job == VPN_RESTORE) {
        if (pending->restore_deadline && result != EDGE_VPN_APPLIED)
            syslog(LOG_WARNING, "cannot restore VPN for platform slot %zu: %s", slot,
                   received ? reply->error : "VPN worker timed out or exited");
        pending->restore_deadline = 0;
    } else if (worker->job == VPN_SHUTDOWN && received)
        pending->shutdown = false;
    else if (worker->job == VPN_SAMPLE)
        pending->sample_at = now + 10000U;
}

static void vpn_io_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    vpn_schedule(watcher->data);
}

static bool start_job(edge_ws_vpn_worker *worker, vpn_job job, size_t slot,
                      uint64_t now) {
    worker->job = job;
    worker->slot = slot;
    const pid_t parent = getpid();
    int fd;
    const pid_t child = edge_job_fork(worker->loop, &worker->active, &fd);
    if (child == 0)
        run_job(worker, fd, parent);
    if (child < 0) {
        worker->retry_at = now + 1000U;
        return false;
    }
    (void)setpgid(child, child);
    worker->deadline = now + VPN_JOB_TIMEOUT_MS;
    worker->killed = false;
    edge_timer_once(worker->loop, &worker->active.timer, VPN_ACTIVE_CHECK_SEC);
    return true;
}

static void consider_wake(uint64_t *earliest, uint64_t candidate) {
    if (candidate != 0U && candidate < *earliest)
        *earliest = candidate;
}

static void arm_idle_timer(edge_ws_vpn_worker *worker, uint64_t now, bool mutations_blocked) {
    uint64_t next_wake = UINT64_MAX;
    if (worker->retry_at > now)
        consider_wake(&next_wake, worker->retry_at);
    if (!worker->recovered) {
        if (mutations_blocked)
            consider_wake(&next_wake, now + 100U);
    } else {
        for (size_t i = 0; i < worker->platform_count; ++i) {
            const vpn_pending *pending = &worker->pending[i];
            const edge_session *session = &worker->sessions[i];
            if (pending->apply)
                consider_wake(&next_wake, pending->deadline);
            if (pending->restore_deadline)
                consider_wake(&next_wake, pending->restore_deadline);
            if (mutations_blocked && (pending->shutdown || pending->apply || pending->restore_deadline))
                consider_wake(&next_wake, now + 100U);
            if (!session->reporting.vpn_capability_ready && pending->capability_at > now)
                consider_wake(&next_wake, pending->capability_at);
            if (session->vpn.enabled && pending->sample_at > now)
                consider_wake(&next_wake, pending->sample_at);
        }
    }
    if (next_wake == UINT64_MAX) {
        ev_timer_stop(worker->loop, &worker->active.timer);
    } else {
        const uint64_t delta = next_wake > now ? next_wake - now : 1U;
        edge_timer_once(worker->loop, &worker->active.timer, (ev_tstamp)delta / 1000.0);
    }
}

static void vpn_schedule(edge_ws_vpn_worker *worker) {
    edge_async_job *active = &worker->active;
    if (worker->app == NULL) {
        bool done = edge_process_reap_nonblock(&active->pid);
        done = edge_process_reap_nonblock(&worker->cleanup_pid) && done;
        if (done)
            free(worker);
        else
            edge_timer_once(worker->loop, &active->timer, VPN_REAP_POLL_SEC);
        return;
    }
    const uint64_t now = edge_monotonic_ms();
    if (active->pid > 0) {
        edge_job_receive(worker->loop, active, &worker->reply, sizeof(worker->reply), false);
        if (!edge_process_reap_nonblock(&active->pid)) {
            if (now >= worker->deadline && !worker->killed) {
                edge_process_kill_group(active->pid, SIGKILL);
                worker->killed = true;
            }
            edge_timer_once(worker->loop, &active->timer,
                            active->io.fd < 0 ? VPN_REAP_POLL_SEC : VPN_ACTIVE_CHECK_SEC);
            return;
        }
        /* The child can finish between the first recv and waitpid. */
        edge_job_receive(worker->loop, active, &worker->reply, sizeof(worker->reply), true);
        finish_job(worker, now);
    }
    for (size_t i = 0; i < worker->platform_count; ++i) {
        vpn_pending *pending = &worker->pending[i];
        if (pending->restore_deadline && now >= pending->restore_deadline)
            pending->restore_deadline = 0;
        if (pending->apply && now >= pending->deadline)
            complete_apply(worker, i, EDGE_VPN_FAILED, "VPN request queue timed out");
    }
    const bool mutations_blocked = edge_mutation_check(edge_app_network_job(worker->app) != NULL, true, false) != EDGE_MUTATION_READY;
    if (now < worker->retry_at) {
        arm_idle_timer(worker, now, mutations_blocked);
        return;
    }
    if (!worker->recovered) {
        if (mutations_blocked || !start_job(worker, VPN_RECOVER, 0, now))
            arm_idle_timer(worker, now, mutations_blocked);
        return;
    }
    /* Mutations precede optional sampling. Round-robin platforms prevent a
     * stream of requests on one connection from monopolizing VPN service. */
    for (unsigned priority = 0; priority < 4; ++priority) {
        for (size_t n = 0; n < worker->platform_count; ++n) {
            size_t slot = (worker->next_slot + n) % worker->platform_count;
            vpn_pending *pending = &worker->pending[slot];
            edge_session *session = &worker->sessions[slot];
            vpn_job job;
            if (priority == 0 && pending->shutdown)
                job = VPN_SHUTDOWN;
            else if (priority == 1 && pending->apply)
                job = VPN_APPLY;
            else if (priority == 1 && pending->restore_deadline)
                job = VPN_RESTORE;
            else if (priority == 2 && !session->reporting.vpn_capability_ready && now >= pending->capability_at)
                job = VPN_CAPABILITY;
            else if (priority == 3 && session->vpn.enabled && now >= pending->sample_at)
                job = VPN_SAMPLE;
            else
                continue;
            if (job <= VPN_SHUTDOWN && mutations_blocked)
                continue;
            if (start_job(worker, job, slot, now)) {
                worker->next_slot = (slot + 1U) % worker->platform_count;
                return;
            }
            arm_idle_timer(worker, now, mutations_blocked);
            return;
        }
    }
    arm_idle_timer(worker, now, mutations_blocked);
}

static void vpn_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    vpn_schedule(timer->data);
}

void edge_ws_vpn_start(edge_app *app) {
    if (edge_app_vpn_worker(app))
        return;
    edge_ws_vpn_worker *worker = calloc(1, sizeof(*worker));
    if (!worker)
        return;
    worker->app = app;
    worker->sessions = edge_app_sessions(app);
    worker->platform_count = edge_app_settings(app)->platform_count;
    worker->loop = edge_app_loop(app);
    edge_job_init(&worker->active, worker, vpn_io_cb, vpn_timer);
    edge_app_set_vpn_worker(app, worker);
    edge_timer_once(worker->loop, &worker->active.timer, 0.0);
}

bool edge_ws_vpn_submit(edge_session *session,
                        const iot_edge_v1_VpnConfigRequest *request) {
    edge_ws_vpn_start(session->app);
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(session->app);
    if (!worker)
        return false;
    vpn_pending *pending = &worker->pending[session - worker->sessions];
    if (pending->apply)
        return false;
    pending->request = *request;
    pending->epoch = session->identity.epoch;
    pending->deadline = edge_monotonic_ms() + VPN_QUEUE_TIMEOUT_MS;
    pending->apply = true;
    if (worker->active.pid <= 0)
        edge_timer_once(worker->loop, &worker->active.timer, 0.0);
    return true;
}

void edge_ws_vpn_disconnect(edge_session *session) {
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(session->app);
    if (!worker)
        return;
    vpn_pending *pending = &worker->pending[session - worker->sessions];
    pending->desired.enabled = false;
    pending->restore_deadline = 0;
    pending->shutdown = true;
    /* Do not erase an in-flight request while its forked snapshot is running. */
    if (!(worker->active.pid > 0 && worker->job == VPN_APPLY &&
          &worker->pending[worker->slot] == pending))
        pending->apply = false;
    if (worker->active.pid <= 0)
        edge_timer_once(worker->loop, &worker->active.timer, 0.0);
}

void edge_ws_vpn_stop(edge_app *app) {
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(app);
    if (!worker)
        return;
    edge_app_set_vpn_worker(app, NULL);
    if (!edge_process_reap_nonblock(&worker->active.pid))
        edge_process_kill_group(worker->active.pid, SIGKILL);
    edge_job_stop_watchers(worker->loop, &worker->active);
    /* Reserve the generation barrier in the parent before fork. Locking only
     * in the cleanup child would allow a newer generation to apply first. */
    int barrier = reserve_cleanup();
    if (barrier >= 0) {
        worker->cleanup_pid = fork();
        if (worker->cleanup_pid == 0) {
            prepare_job(barrier, false, 0);
            /* The reservation also excludes new global changes in the parent;
             * leave an existing network/firmware operation undisturbed. */
            while (edge_mutation_cross_process_busy())
                usleep(100000U);
            int lock;
            while ((lock = job_lock()) < 0)
                usleep(10000U);
            (void)edge_vpn_recover_resources();
            close(lock);
            close(barrier);
            _exit(0);
        }
        if (worker->cleanup_pid > 0)
            (void)setpgid(worker->cleanup_pid, worker->cleanup_pid);
        close(barrier);
    } else {
        syslog(LOG_ERR, "cannot reserve VPN cleanup; next startup will recover resources");
    }
    worker->sessions = NULL;
    worker->app = NULL;
    edge_timer_once(worker->loop, &worker->active.timer, VPN_REAP_POLL_SEC);
}
