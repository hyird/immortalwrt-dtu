#pragma once

#include <errno.h>
#include <ev.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>
#include <unistd.h>
#include "edge_process.h"

static inline void edge_timer_once(struct ev_loop *loop, ev_timer *timer, ev_tstamp delay) {
    ev_timer_stop(loop, timer);
    ev_timer_set(timer, delay < 0.0 ? 0.0 : delay, 0.0);
    ev_timer_start(loop, timer);
}

/* The watcher owns the parent endpoint. Detached workers need only this
 * channel: they have no child to reap or deadline to enforce in this loop. */
static inline int edge_job_open_channel(ev_io *io) {
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) != 0)
        return -1;
    ev_io_set(io, sockets[0], EV_READ);
    return sockets[1];
}

static inline void edge_job_close_channel(struct ev_loop *loop, ev_io *io) {
    if (io->fd < 0)
        return;
    ev_io_stop(loop, io);
    close(io->fd);
    io->fd = -1;
}

static inline bool edge_job_send_reply(int fd, const void *reply, size_t size) {
    ssize_t sent;
    do {
        sent = send(fd, reply, size, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    close(fd);
    return sent == (ssize_t)size;
}

/* A transient failure leaves the channel open. After reap there won't be
 * another event, so make a bounded final attempt to drain the queued packet. */
static inline bool edge_job_read_reply(struct ev_loop *loop, ev_io *io, void *reply,
                                       size_t size, bool final) {
    unsigned attempts = final ? 4U : 1U;
    ssize_t count;
    do {
        count = recv(io->fd, reply, size, 0);
    } while (count < 0 && errno == EINTR && --attempts);
    if (!final && count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return false;
    edge_job_close_channel(loop, io);
    return count == (ssize_t)size;
}

typedef struct {
    ev_io io;
    ev_timer timer;
    ev_child child;
    pid_t pid;
    bool received;
} edge_async_job;

static inline void edge_job_init(edge_async_job *job, void *owner,
                                 void (*on_io)(struct ev_loop *, ev_io *, int),
                                 void (*on_timer)(struct ev_loop *, ev_timer *, int),
                                 void (*on_child)(struct ev_loop *, ev_child *, int)) {
    job->pid = 0;
    job->received = false;
    ev_io_init(&job->io, on_io, -1, EV_READ);
    job->io.data = owner;
    ev_timer_init(&job->timer, on_timer, 0.0, 0.0);
    job->timer.data = owner;
    ev_child_init(&job->child, on_child, 0, 0);
    job->child.data = owner;
}

/* Both sides establish the group before the caller can launch a helper or
 * cancel the job. The app's default loop owns SIGCHLD and reaps all children. */
static inline pid_t edge_job_fork(struct ev_loop *loop, edge_async_job *job, int *worker_fd) {
    *worker_fd = edge_job_open_channel(&job->io);
    if (*worker_fd < 0)
        return -1;
    const pid_t child = fork();
    if (child == 0) {
        close(job->io.fd);
        if (setpgid(0, 0) != 0 && getpgrp() != getpid())
            _exit(125);
        return 0;
    }
    close(*worker_fd);
    if (child < 0) {
        edge_job_close_channel(loop, &job->io);
        return -1;
    }
    (void)setpgid(child, child);
    job->pid = child;
    job->received = false;
    ev_child_set(&job->child, child, 0);
    ev_child_start(loop, &job->child);
    ev_io_start(loop, &job->io);
    return child;
}

/* Keep the outcome through exit or deadline, including when the channel
 * callback already delivered the only reply. */
static inline bool edge_job_receive(struct ev_loop *loop, edge_async_job *job,
                                    void *reply, size_t size, bool final) {
    if (final) {
        ev_child_stop(loop, &job->child);
        ev_timer_stop(loop, &job->timer);
        job->pid = 0;
    }
    if (job->io.fd < 0)
        return false;
    job->received = edge_job_read_reply(loop, &job->io, reply, size, final);
    return job->received;
}

/* SIGKILL is final for a timed-out job. Do not keep the session pending on
 * a task stuck in kernel I/O; libev still reaps it when it can exit. */
static inline void edge_job_kill(edge_async_job *job) {
    if (!edge_process_reap_nonblock(&job->pid))
        edge_process_kill_group(job->pid, SIGKILL);
}

static inline void edge_job_cancel(struct ev_loop *loop, edge_async_job *job) {
    ev_timer_stop(loop, &job->timer);
    ev_child_stop(loop, &job->child);
    edge_job_close_channel(loop, &job->io);
    edge_job_kill(job);
    job->pid = 0;
}
