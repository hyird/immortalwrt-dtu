#define _GNU_SOURCE

#include "edge_external_io_job.h"
#include "edge_process.h"
#include "edge_util.h"

#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    edge_external_io_job *job;
    edge_external_io_permit_write permit;
    void *context;
} write_guard;

static bool mark_started(void *context) {
    const write_guard *guard = context;
    const uint8_t marker = 1U;
    /* A killed helper may have sent the request but no final reply. Publish
     * the uncertainty boundary before allowing any physical write. */
    return edge_monotonic_ms() < guard->job->deadline_ms && guard->permit(guard->context) &&
        send(guard->job->fd, &marker, sizeof(marker), MSG_NOSIGNAL) == sizeof(marker);
}

static bool start_job(edge_external_io_job *job, const char *socket_path, bool observe,
                      const char *channel, bool value,
                      edge_external_io_permit_write permit, void *context) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair) != 0)
        return false;
    job->deadline_ms = edge_monotonic_ms() + EDGE_EXTERNAL_IO_DEADLINE_MS;
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (!pid) {
        if (!edge_process_bind_parent(parent, SIGKILL, NULL)) _exit(1);
        edge_process_reset_signals();
        close(pair[0]);
        edge_process_close_inherited_fds(pair[1]);
        job->fd = pair[1];
        if (observe) {
            edge_external_io_observe(socket_path, pair[1]);
            _exit(1);
        }
        edge_external_io_reply reply = {0};
        if (channel) {
            write_guard guard = {job, permit, context};
            reply.success = edge_external_io_write(socket_path, channel, value, mark_started,
                                                   &guard, &reply.started, &reply.actual);
        } else {
            reply.success = edge_external_io_read(socket_path, &reply.snapshot);
        }
        _exit(send(pair[1], &reply, sizeof(reply), MSG_NOSIGNAL) == sizeof(reply) ? 0 : 1);
    }
    close(pair[1]);
    if (pid < 0) {
        close(pair[0]);
        return false;
    }
    job->fd = pair[0];
    job->pid = pid;
    return true;
}

bool edge_external_io_start(edge_external_io_job *job, const char *socket_path,
                            const char *channel, bool value,
                            edge_external_io_permit_write permit, void *context) {
    return start_job(job, socket_path, false, channel, value, permit, context);
}

bool edge_external_io_watch_start(edge_external_io_job *job, const char *socket_path) {
    return start_job(job, socket_path, true, NULL, false, NULL, NULL);
}

bool edge_external_io_collect(edge_external_io_job *job, edge_external_io_reply *reply) {
    if (!edge_process_reap_nonblock(&job->pid))
        return false;
    ssize_t n = recv(job->fd, reply, sizeof(*reply), 0);
    const bool started = n == 1;
    if (started)
        n = recv(job->fd, reply, sizeof(*reply), 0);
    if (n != (ssize_t)sizeof(*reply))
        *reply = (edge_external_io_reply){.started = started};
    close(job->fd);
    job->fd = -1;
    return true;
}

void edge_external_io_cancel(edge_external_io_job *job) {
    if (job->pid > 0) {
        (void)kill(job->pid, SIGKILL);
        job->deadline_ms = UINT64_MAX;
    }
}
