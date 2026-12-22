#define _GNU_SOURCE
#include "edge_app_services.h"
#include "edge_async_job.h"
#include "edge_ws_system.h"
#include "edge_paths.h"
#include "edge_mutation.h"
#include "edge_firmware_internal.h"
#include "edge_process.h"
#include "edge_util.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include "edge_syslog.h"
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
#ifndef VPN_JOB_TIMEOUT_MS
#define VPN_JOB_TIMEOUT_MS 60000U
#endif
#define VPN_QUEUE_TIMEOUT_MS 120000U
#define VPN_SAMPLE_TIMEOUT_MS 250U
#define VPN_MAX_RETRY_MS 300000U

typedef enum { VPN_RECOVER, VPN_APPLY, VPN_RESTORE, VPN_SHUTDOWN, VPN_CAPABILITY, VPN_SAMPLE } vpn_job;
typedef struct {
    edge_vpn_result result;
    bool busy, enabled, primed;
    uint64_t version, raw_rx, raw_tx, download, upload;
    iot_edge_v1_VpnCapabilities capability;
    char error[257];
} vpn_reply;
typedef struct {
    uint64_t at;
    unsigned delay_ms;
} vpn_retry;
typedef struct {
    bool apply, shutdown;
    uint64_t epoch, deadline, restore_deadline, sample_deadline;
    vpn_retry capability;
    iot_edge_v1_VpnConfigRequest request, desired;
} vpn_pending;

struct edge_ws_vpn_worker {
    edge_app *app;
    struct ev_loop *loop;
    edge_async_job active;
    ev_io mutation;
    bool recovered;
    uint64_t job_deadline;
    vpn_retry mutation_retry;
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
    edge_process_reset_signals();
    (void)signal(SIGALRM, job_alarm);
    if (tied_to_parent && !edge_process_bind_parent(parent, SIGKILL, "edgenode-vpn"))
        _exit(125);
    edge_process_close_inherited_fds(keep_fd);
    alarm((VPN_JOB_TIMEOUT_MS + 999U) / 1000U);
}

/* Subscribe before rechecking the condition. One notification invalidates
 * the snapshot; closing the descriptor releases the watch and queued events. */
static int watch_release(const char *path) {
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0 && inotify_add_watch(fd, path, IN_CLOSE_WRITE | IN_DELETE_SELF |
                                               IN_MOVE_SELF) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int job_lock(uint64_t deadline) {
    if (mkdir(EDGE_VPN_JOB_DIRECTORY, 0700) != 0 && errno != EEXIST)
        return -1;
    const int fd = open(EDGE_VPN_JOB_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0)
            return fd;
        if (errno != EWOULDBLOCK)
            break;
        const int notify = watch_release(EDGE_VPN_JOB_LOCK);
        if (notify < 0)
            break;
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            close(notify);
            return fd;
        }
        const int ready = edge_process_wait_readable(notify, deadline);
        close(notify);
        if (ready != 1)
            break;
    }
    close(fd);
    return -1;
}

/* OFD read locks survive fork and disappear on the last close. Only retiring
 * parents acquire them; jobs query without locking, so reservation never waits
 * for a normal job. A delayed old cleanup must finish before new work starts. */
static int reserve_cleanup(void) {
    if (mkdir(EDGE_VPN_JOB_DIRECTORY, 0700) != 0 && errno != EEXIST)
        return -1;
    int fd = open(EDGE_VPN_CLEANUP_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
    if (fd >= 0 && fcntl(fd, F_OFD_SETLK, &lock) == 0)
        return fd;
    if (fd >= 0)
        close(fd);
    return -1;
}

static bool cleanup_pending(void) {
    int fd = open(EDGE_VPN_CLEANUP_LOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return errno != ENOENT;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    const bool pending = fcntl(fd, F_OFD_GETLK, &lock) != 0 || lock.l_type != F_UNLCK;
    close(fd);
    return pending;
}

/* Retiring generations wait for global mutations. New jobs wait for all
 * retiring generations before taking the worker lock, never the reverse. */
static const char *barrier_path(bool retiring) {
    if (!retiring)
        return cleanup_pending() ? EDGE_VPN_CLEANUP_LOCK : NULL;
    if (edge_network_pending())
        return EDGE_NETWORK_PENDING_PATH;
    return edge_firmware_lock_active() ? FIRMWARE_LOCK : NULL;
}

static bool await_barrier(bool retiring, uint64_t deadline) {
    const char *path;
    while ((path = barrier_path(retiring)) != NULL) {
        const int notify = watch_release(path);
        if (notify < 0)
            return barrier_path(retiring) == NULL;
        const int ready = barrier_path(retiring) == path
            ? edge_process_wait_readable(notify, deadline) : 1;
        close(notify);
        if (ready != 1)
            return false;
    }
    return true;
}

bool edge_ws_vpn_mutating(const edge_app *app) {
    const edge_ws_vpn_worker *worker = edge_app_vpn_worker(app);
    return (worker && worker->active.pid > 0 && worker->job <= VPN_SHUTDOWN) ||
           cleanup_pending();
}

static void run_job(edge_ws_vpn_worker *worker, int fd, pid_t parent) {
    prepare_job(fd, true, parent);
    vpn_reply reply = {0};
    const uint64_t deadline = edge_monotonic_ms() + VPN_JOB_TIMEOUT_MS;
    int lock = await_barrier(false, deadline) ? job_lock(deadline) : -1;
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
    if (lock >= 0) {
        (void)flock(lock, LOCK_UN);
        close(lock);
    }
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

static void backoff(vpn_retry *retry, uint64_t now) {
    retry->delay_ms = retry->delay_ms ? retry->delay_ms * 2U : 5000U;
    if (retry->delay_ms > VPN_MAX_RETRY_MS)
        retry->delay_ms = VPN_MAX_RETRY_MS;
    retry->at = now + retry->delay_ms;
}

static void complete_sample(edge_ws_vpn_worker *worker, size_t slot) {
    vpn_pending *pending = &worker->pending[slot];
    if (pending->sample_deadline) {
        pending->sample_deadline = 0;
        edge_ws_vpn_sample_ready(&worker->sessions[slot]);
    }
}

static void recovered(edge_ws_vpn_worker *worker, uint64_t now) {
    worker->recovered = true;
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

/* ACK/report state belongs to the parent and may have advanced while
 * the job ran. Merge only newly observed counters, never its copy. */
static void merge_counters(edge_vpn_traffic *traffic, const vpn_reply *reply) {
    traffic->download += reply->download;
    traffic->upload += reply->upload;
    traffic->raw_rx = reply->raw_rx;
    traffic->raw_tx = reply->raw_tx;
    traffic->primed = reply->primed;
}

static void finish_job(edge_ws_vpn_worker *worker, uint64_t now) {
    const vpn_reply *reply = &worker->reply;
    const size_t slot = worker->slot;
    vpn_pending *pending = &worker->pending[slot];
    edge_session *session = &worker->sessions[slot];
    const bool received = worker->active.received;
    const bool busy = received && reply->busy;
    const edge_vpn_result result = received && !busy ? reply->result : EDGE_VPN_FAILED;
    /* Neither read-only operation can leave a half-applied tunnel. Never
     * tear down working VPNs because a key lookup or counter read stalled. */
    if (worker->job == VPN_CAPABILITY) {
        if (result == EDGE_VPN_APPLIED) {
            pending->capability = (vpn_retry){0};
            session->reporting.vpn_capability = reply->capability;
            session->reporting.vpn_capability_ready = true;
            edge_ws_vpn_capability_ready(session);
        } else {
            backoff(&pending->capability, now);
        }
        return;
    }
    if (worker->job == VPN_SAMPLE) {
        if (result == EDGE_VPN_APPLIED)
            merge_counters(&session->vpn.traffic, reply);
        complete_sample(worker, slot);
        return;
    }
    if (busy || (worker->job == VPN_RECOVER && result != EDGE_VPN_APPLIED)) {
        backoff(&worker->mutation_retry, now);
        return;
    }
    worker->mutation_retry = (vpn_retry){0};
    if (worker->job == VPN_RECOVER) {
        recovered(worker, now);
        return;
    }
    if (received) {
        merge_counters(&session->vpn.traffic, reply);
        session->vpn.enabled = reply->enabled;
        session->vpn.applied_version = reply->version;
    } else {
        /* A killed helper may have partially changed global firewall resources.
         * Recover under the same lock before accepting any further VPN work. */
        worker->recovered = false;
        worker->mutation_retry.at = now + 1000U;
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
            edge_syslog(LOG_WARNING, "cannot restore VPN for platform slot %zu: %s", slot,
                   received ? reply->error : "VPN worker timed out or exited");
        pending->restore_deadline = 0;
    } else if (worker->job == VPN_SHUTDOWN && received)
        pending->shutdown = false;
}

static void vpn_io_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)events;
    edge_ws_vpn_worker *worker = watcher->data;
    edge_job_receive(loop, &worker->active, &worker->reply, sizeof(worker->reply), false);
}

static void complete_job(edge_ws_vpn_worker *worker) {
    edge_job_receive(worker->loop, &worker->active, &worker->reply, sizeof(worker->reply), true);
    finish_job(worker, edge_monotonic_ms());
    vpn_schedule(worker);
}

static void vpn_child_cb(struct ev_loop *loop, ev_child *watcher, int events) {
    (void)events;
    edge_ws_vpn_worker *worker = watcher->data;
    if (!worker->app) {
        ev_child_stop(loop, watcher);
        free(worker);
        return;
    }
    complete_job(worker);
}

static void mutation_cb(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)events;
    edge_job_close_channel(loop, watcher);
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
        if (job == VPN_SAMPLE)
            complete_sample(worker, slot);
        else if (job == VPN_CAPABILITY)
            backoff(&worker->pending[slot].capability, now);
        else
            backoff(&worker->mutation_retry, now);
        return false;
    }
    edge_job_close_channel(worker->loop, &worker->mutation);
    worker->job_deadline = job == VPN_SAMPLE ? worker->pending[slot].sample_deadline
                                            : now + VPN_JOB_TIMEOUT_MS;
    return true;
}

static void consider_wake(uint64_t *earliest, uint64_t candidate) {
    if (candidate != 0U && candidate < *earliest)
        *earliest = candidate;
}

/* A report's budget includes queue time behind another platform's job.
 * Expiring a queued report must not kill or extend that unrelated job. */
static void arm_timer(edge_ws_vpn_worker *worker, uint64_t now) {
    const bool active = worker->active.pid > 0;
    uint64_t next_wake = active ? worker->job_deadline : UINT64_MAX;
    if (!active && worker->mutation_retry.at > now)
        consider_wake(&next_wake, worker->mutation_retry.at);
    for (size_t i = 0; i < worker->platform_count; ++i) {
        const vpn_pending *pending = &worker->pending[i];
        consider_wake(&next_wake, pending->sample_deadline);
        if (active)
            continue;
        if (pending->apply)
            consider_wake(&next_wake, pending->deadline);
        consider_wake(&next_wake, pending->restore_deadline);
        if (worker->recovered && !worker->sessions[i].reporting.vpn_capability_ready &&
            pending->capability.at > now)
            consider_wake(&next_wake, pending->capability.at);
    }
    if (next_wake == UINT64_MAX) {
        ev_timer_stop(worker->loop, &worker->active.timer);
    } else {
        const uint64_t delta = next_wake > now ? next_wake - now : 1U;
        edge_timer_once(worker->loop, &worker->active.timer, (ev_tstamp)delta / 1000.0);
    }
}

static bool mutations_busy(edge_ws_vpn_worker *worker, uint64_t now) {
    edge_job_close_channel(worker->loop, &worker->mutation);
    /* The network completion callback wakes us even if its preparation
     * failed before a pending file was created. */
    if (edge_app_network_job(worker->app))
        return true;
    const edge_mutation_result busy = edge_mutation_check(false, true, false);
    if (busy == EDGE_MUTATION_READY)
        return false;
    const int fd = watch_release(busy == EDGE_MUTATION_NETWORK_BUSY
                                     ? EDGE_NETWORK_PENDING_PATH : FIRMWARE_LOCK);
    if (fd >= 0) {
        ev_io_set(&worker->mutation, fd, EV_READ);
        ev_io_start(worker->loop, &worker->mutation);
    }
    if (edge_mutation_check(false, true, false) != busy)
        worker->mutation_retry.at = now + 1U;
    else if (fd < 0)
        backoff(&worker->mutation_retry, now);
    return true;
}

static void vpn_schedule(edge_ws_vpn_worker *worker) {
    const uint64_t now = edge_monotonic_ms();
    bool mutation = !worker->recovered;
    for (size_t i = 0; i < worker->platform_count; ++i) {
        vpn_pending *pending = &worker->pending[i];
        if (pending->sample_deadline &&
            (now >= pending->sample_deadline || !worker->sessions[i].vpn.enabled ||
             !worker->recovered))
            complete_sample(worker, i);
        if (worker->active.pid > 0)
            continue;
        if (pending->restore_deadline && now >= pending->restore_deadline)
            pending->restore_deadline = 0;
        if (pending->apply && now >= pending->deadline)
            complete_apply(worker, i, EDGE_VPN_FAILED, "VPN request queue timed out");
        mutation |= pending->shutdown || pending->apply || pending->restore_deadline;
    }
    if (worker->active.pid > 0) {
        arm_timer(worker, now);
        return;
    }
    if (!mutation) {
        edge_job_close_channel(worker->loop, &worker->mutation);
        worker->mutation_retry = (vpn_retry){0};
    }
    const bool mutations_blocked = mutation &&
        (now < worker->mutation_retry.at || mutations_busy(worker, now));
    if (!worker->recovered) {
        if (!mutations_blocked)
            start_job(worker, VPN_RECOVER, 0, now);
        arm_timer(worker, now);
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
            else if (priority == 2 && pending->sample_deadline)
                job = VPN_SAMPLE;
            else if (priority == 3 && !session->reporting.vpn_capability_ready &&
                     now >= pending->capability.at)
                job = VPN_CAPABILITY;
            else
                continue;
            if (job <= VPN_SHUTDOWN && mutations_blocked)
                continue;
            if (start_job(worker, job, slot, now)) {
                worker->next_slot = (slot + 1U) % worker->platform_count;
                arm_timer(worker, now);
                return;
            }
            if (job <= VPN_SHUTDOWN) {
                arm_timer(worker, now);
                return;
            }
        }
    }
    arm_timer(worker, now);
}

static void vpn_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_ws_vpn_worker *worker = timer->data;
    if (worker->active.pid > 0 && edge_monotonic_ms() >= worker->job_deadline) {
        edge_job_kill(&worker->active);
        complete_job(worker);
    } else {
        vpn_schedule(worker);
    }
}

void edge_ws_vpn_start(edge_app *app) {
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(app);
    if (worker) {
        if (!worker->active.pid)
            edge_timer_once(worker->loop, &worker->active.timer, 0.0);
        return;
    }
    worker = calloc(1, sizeof(*worker));
    if (!worker)
        return;
    worker->app = app;
    worker->sessions = edge_app_sessions(app);
    worker->platform_count = edge_app_settings(app)->platform_count;
    worker->loop = edge_app_loop(app);
    edge_job_init(&worker->active, worker, vpn_io_cb, vpn_timer, vpn_child_cb);
    ev_io_init(&worker->mutation, mutation_cb, -1, EV_READ);
    worker->mutation.data = worker;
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
    return true;
}

bool edge_ws_vpn_sample_pending(const edge_session *session) {
    const edge_ws_vpn_worker *worker = edge_app_vpn_worker(session->app);
    return worker && worker->pending[session - worker->sessions].sample_deadline;
}

bool edge_ws_vpn_request_sample(edge_session *session) {
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(session->app);
    if (!worker || !worker->recovered || !session->vpn.enabled)
        return false;
    vpn_pending *pending = &worker->pending[session - worker->sessions];
    if (pending->shutdown)
        return false;
    if (!pending->sample_deadline) {
        const uint64_t now = edge_monotonic_ms();
        pending->sample_deadline = now + VPN_SAMPLE_TIMEOUT_MS;
        if (worker->active.pid > 0)
            arm_timer(worker, now);
        else
            edge_timer_once(worker->loop, &worker->active.timer, 0.);
    }
    return true;
}

void edge_ws_vpn_disconnect(edge_session *session) {
    edge_ws_vpn_worker *worker = edge_app_vpn_worker(session->app);
    if (!worker)
        return;
    vpn_pending *pending = &worker->pending[session - worker->sessions];
    pending->desired.enabled = false;
    pending->restore_deadline = 0;
    if (pending->sample_deadline) {
        pending->sample_deadline = 0;
        if (worker->active.pid > 0)
            arm_timer(worker, edge_monotonic_ms());
    }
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
    edge_job_close_channel(worker->loop, &worker->mutation);
    edge_job_cancel(worker->loop, &worker->active);
    /* Reserve the generation barrier in the parent before fork. Locking only
     * in the cleanup child would allow a newer generation to apply first. */
    int barrier = reserve_cleanup();
    if (barrier >= 0) {
        const pid_t cleanup = fork();
        if (cleanup == 0) {
            if (setpgid(0, 0) != 0)
                _exit(125);
            prepare_job(barrier, false, 0);
            const uint64_t deadline = edge_monotonic_ms() + VPN_JOB_TIMEOUT_MS;
            if (!await_barrier(true, deadline))
                _exit(1);
            const int lock = job_lock(deadline);
            if (lock < 0)
                _exit(1);
            const bool recovered = edge_vpn_recover_resources();
            /* Publish release before IN_CLOSE_WRITE wakes the next owner. */
            (void)flock(lock, LOCK_UN);
            close(lock);
            struct flock release = {.l_type = F_UNLCK, .l_whence = SEEK_SET};
            (void)fcntl(barrier, F_OFD_SETLK, &release);
            close(barrier);
            _exit(recovered ? 0 : 1);
        }
        close(barrier);
        if (cleanup > 0) {
            worker->sessions = NULL;
            worker->app = NULL;
            ev_child_set(&worker->active.child, cleanup, 0);
            ev_child_start(worker->loop, &worker->active.child);
            return;
        }
    }
    edge_syslog(LOG_ERR, "cannot start VPN cleanup; next startup will recover resources");
    free(worker);
}
