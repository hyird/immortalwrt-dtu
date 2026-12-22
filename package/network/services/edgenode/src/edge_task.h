#pragma once

#include "edge_async_job.h"
#include <sys/mman.h>
#include <sys/wait.h>

/* A one-shot job has no streaming channel. The child reads a fork snapshot,
 * writes only plain data to the shared result and publishes it by exiting.
 * Only the default loop owns SIGCHLD. Zero-initialize before first use. */
typedef struct {
    ev_child child;
    ev_timer deadline;
    void *context, *reply;
    size_t size;
    void (*done)(void *, bool, const void *);
} edge_task;

static inline bool edge_task_active(const edge_task *task) {
    return ev_is_active(&task->child);
}

static inline void edge_task_finish(struct ev_loop *loop, edge_task *task,
                                    bool success, bool notify) {
    ev_timer_stop(loop, &task->deadline);
    ev_child_stop(loop, &task->child);
    void *reply = task->reply;
    const size_t size = task->size;
    /* Completion may destroy the owner or start another task in this slot. */
    if (notify) task->done(task->context, success, reply);
    if (size) munmap(reply, size);
}

static inline void edge_task_exited(struct ev_loop *loop, ev_child *child, int events) {
    (void)events;
    edge_task_finish(loop, child->data, WIFEXITED(child->rstatus) && !WEXITSTATUS(child->rstatus), true);
}

static inline void edge_task_abort(struct ev_loop *loop, edge_task *task, bool notify) {
    if (notify) {
        /* A timed-out writer must have exited before recovery touches its
         * paths. Keep the child watcher; a completed commit may already be
         * waiting for SIGCHLD delivery. */
        if (!ev_is_pending(&task->child))
            (void)kill(task->child.pid, SIGKILL);
        return;
    }
    pid_t pid = task->child.pid;
    edge_process_stop_child(&pid);
    edge_task_finish(loop, task, false, false);
}

static inline void edge_task_expired(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)events;
    edge_task_abort(loop, timer->data, true);
}

static inline void edge_task_cancel(struct ev_loop *loop, edge_task *task) {
    if (edge_task_active(task)) edge_task_abort(loop, task, false);
}

static inline bool edge_task_start(struct ev_loop *loop, edge_task *task, const char *name,
                                   double timeout_sec, bool (*run)(void *, void *),
                                   void (*done)(void *, bool, const void *),
                                   void *context, size_t reply_size) {
    if (edge_task_active(task)) return false;
    void *reply = reply_size ? mmap(NULL, reply_size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0) : NULL;
    if (reply == MAP_FAILED) return false;
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (!pid) {
        edge_process_reset_signals();
        if (!edge_process_bind_parent(parent, SIGKILL, name)) _exit(125);
        edge_process_close_inherited_fds(-1);
        _exit(run(context, reply) ? 0 : 1);
    }
    if (pid < 0) {
        if (reply_size) munmap(reply, reply_size);
        return false;
    }
    /* A long-lived acquisition child forked during completion must not pin
     * a checkpoint or a map after the application releases the result. */
#ifdef MADV_DONTFORK
    if (reply_size) (void)madvise(reply, reply_size, MADV_DONTFORK);
#endif
    task->reply = reply;
    task->size = reply_size;
    task->context = context;
    task->done = done;
    ev_child_init(&task->child, edge_task_exited, pid, 0);
    ev_timer_init(&task->deadline, edge_task_expired, timeout_sec, 0.);
    task->child.data = task->deadline.data = task;
    ev_child_start(loop, &task->child);
    ev_timer_start(loop, &task->deadline);
    return true;
}
