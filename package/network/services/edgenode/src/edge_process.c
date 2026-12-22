#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "edge_process.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edge_paths.h"
#include "edge_util.h"

void edge_process_report_progress(void) {
    FILE *health = fopen(EDGE_LOOP_HEALTH_TMP_PATH, "w");
    if (health == NULL)
        return;
    const bool written = fprintf(health, "%ld %llu\n", (long)getpid(),
                                 (unsigned long long)edge_monotonic_ms()) > 0;
    const bool closed = fclose(health) == 0;
    if (written && closed)
        (void)rename(EDGE_LOOP_HEALTH_TMP_PATH, EDGE_LOOP_HEALTH_PATH);
}

int edge_process_pidfd_open(pid_t pid) {
    return (int)syscall(SYS_pidfd_open, pid, 0U);
}

int edge_process_wait_readable(int fd, uint64_t deadline_ms) {
    struct pollfd input = {.fd = fd, .events = POLLIN};
    for (;;) {
        const uint64_t now = edge_monotonic_ms();
        if (now >= deadline_ms)
            return 0;
        const uint64_t left = deadline_ms - now;
        const struct timespec timeout = {
            .tv_sec = (time_t)(left / 1000U),
            .tv_nsec = (long)(left % 1000U) * 1000000L,
        };
        const int result = ppoll(&input, 1, &timeout, NULL);
        if (result < 0 && errno == EINTR)
            continue;
        if (result > 0 && (input.revents & POLLNVAL)) {
            errno = EBADF;
            return -1;
        }
        return result;
    }
}

static pid_t reap_ready(pid_t child, int *status) {
    pid_t waited;
    do {
        waited = waitpid(child, status, WNOHANG);
    } while (waited < 0 && errno == EINTR);
    return waited;
}

static int run_command(const char *const argv[], int input, int output,
                       bool merge_stderr, unsigned timeout_ms, bool in_group) {
    const pid_t parent = getpid();
    if (!argv || !argv[0] || (in_group && getpgrp() != parent))
        return -1;
    const uint64_t deadline = edge_monotonic_ms() + (timeout_ms ? timeout_ms : 30000U);
    const pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        edge_process_reset_signals();
        (void)signal(SIGPIPE, SIG_DFL);
        if ((!in_group && setpgid(0, 0) != 0) ||
            !edge_process_bind_parent(parent, SIGKILL, NULL) ||
            (input >= 0 && dup2(input, STDIN_FILENO) < 0) ||
            (output >= 0 && dup2(output, STDOUT_FILENO) < 0) ||
            (merge_stderr && dup2(STDOUT_FILENO, STDERR_FILENO) < 0))
            _exit(126);
        edge_process_close_inherited_fds(-1);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    if (!in_group)
        (void)setpgid(child, child);
    const int fd = edge_process_pidfd_open(child);
    if (fd >= 0 && edge_process_wait_readable(fd, deadline) == 1) {
        close(fd);
        int status;
        return reap_ready(child, &status) == child && WIFEXITED(status)
                   ? WEXITSTATUS(status) : -1;
    }
    if (in_group) {
        (void)kill(0, SIGKILL);
        _exit(124);
    }
    if (fd >= 0) {
        edge_process_kill_group(child, SIGTERM);
        (void)edge_process_wait_readable(fd, edge_monotonic_ms() + 1000U);
    }
    /* Keep the leader unreaped until KILL: it may have exited on TERM while
     * a grandchild ignored it. The zombie pins the process group identity. */
    edge_process_kill_group(child, SIGKILL);
    if (fd >= 0) {
        (void)edge_process_wait_readable(fd, edge_monotonic_ms() + 1000U);
        close(fd);
    }
    (void)reap_ready(child, NULL);
    return -1;
}

int edge_process_run_in_group(const char *const argv[], int input, int output,
                              bool merge_stderr, unsigned timeout_ms) {
    return run_command(argv, input, output, merge_stderr, timeout_ms, true);
}

int edge_process_run_timeout(const char *const argv[], int input, int output,
                             unsigned timeout_ms) {
    return run_command(argv, input, output, false, timeout_ms, false);
}

int edge_process_run(const char *const argv[], int stdin_fd, int stdout_fd) {
    return edge_process_run_timeout(argv, stdin_fd, stdout_fd, 30000U);
}

void edge_process_close_inherited_fds(int keep_fd) {
    DIR *directory = opendir("/proc/self/fd");
    if (directory != NULL) {
        const int directory_fd = dirfd(directory);
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            char *end = NULL;
            errno = 0;
            const long value = strtol(entry->d_name, &end, 10);
            if (errno != 0 || end == entry->d_name || *end != '\0' || value < 3L ||
                value == keep_fd || value == directory_fd)
                continue;
            close((int)value);
        }
        closedir(directory);
        return;
    }
    long maximum = sysconf(_SC_OPEN_MAX);
    if (maximum < 0L || maximum > 65536L)
        maximum = 65536L;
    for (int fd = 3; fd < (int)maximum; ++fd)
        if (fd != keep_fd)
            close(fd);
}

void edge_process_reset_signals(void) {
    (void)signal(SIGTERM, SIG_DFL);
    (void)signal(SIGINT, SIG_DFL);
    (void)signal(SIGHUP, SIG_DFL);
    (void)signal(SIGCHLD, SIG_DFL);
    (void)signal(SIGALRM, SIG_DFL);
    (void)signal(SIGPIPE, SIG_IGN);
    sigset_t mask;
    sigemptyset(&mask);
    (void)sigprocmask(SIG_SETMASK, &mask, NULL);
}

bool edge_process_bind_parent(pid_t parent, int pdeathsig, const char *comm_name) {
    if (parent > 0 && pdeathsig > 0) {
        if (prctl(PR_SET_PDEATHSIG, pdeathsig) != 0 || getppid() != parent)
            return false;
    }
    if (comm_name != NULL && comm_name[0] != '\0')
        (void)prctl(PR_SET_NAME, comm_name, 0, 0, 0);
    return true;
}

bool edge_process_reap_nonblock(pid_t *pid) {
    if (pid == NULL || *pid <= 0)
        return true;
    const pid_t result = reap_ready(*pid, NULL);
    if (result == *pid || (result < 0 && errno == ECHILD)) {
        *pid = 0;
        return true;
    }
    return false;
}

static bool exited(int fd, unsigned grace_ms) {
    return fd >= 0 && grace_ms &&
           edge_process_wait_readable(fd, edge_monotonic_ms() + grace_ms) == 1;
}

void edge_process_stop_child(pid_t *pid, unsigned drain_ms, unsigned term_ms) {
    if (edge_process_reap_nonblock(pid))
        return;
    const int fd = edge_process_pidfd_open(*pid);
    if (!exited(fd, drain_ms)) {
        if (term_ms)
            (void)kill(*pid, SIGTERM);
        if (!exited(fd, term_ms)) {
            (void)kill(*pid, SIGKILL);
            (void)exited(fd, 1000U);
        }
    }
    if (fd >= 0)
        close(fd);
    (void)edge_process_reap_nonblock(pid);
}

void edge_process_kill_group(pid_t pid, int signal_number) {
    if (pid <= 0)
        return;
    (void)kill(-pid, signal_number);
    (void)kill(pid, signal_number);
}
