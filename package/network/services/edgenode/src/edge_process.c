#include "edge_process.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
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

int edge_process_run_timeout(const char *const argv[], int stdin_fd, int stdout_fd,
                             unsigned timeout_ms) {
    if (argv == NULL || argv[0] == NULL)
        return -1;
    const pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        (void)setpgid(0, 0);
        if (stdin_fd >= 0 && dup2(stdin_fd, STDIN_FILENO) < 0)
            _exit(126);
        if (stdout_fd >= 0 && dup2(stdout_fd, STDOUT_FILENO) < 0)
            _exit(126);
        edge_process_close_inherited_fds(-1);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    (void)setpgid(child, child);
    int status = 0;
    const uint64_t deadline = edge_monotonic_ms() + timeout_ms;
    long sleep_ns = 1000000L;
    for (;;) {
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (waited < 0 && errno != EINTR)
            return -1;
        if (timeout_ms != 0U && edge_monotonic_ms() >= deadline)
            break;
        struct timespec pause = {.tv_sec = 0, .tv_nsec = sleep_ns};
        if (sleep_ns < 10000000L) {
            sleep_ns *= 2L;
            if (sleep_ns > 10000000L)
                sleep_ns = 10000000L;
        }
        while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {
        }
    }
    (void)kill(-child, SIGTERM);
    (void)kill(child, SIGTERM);
    const uint64_t kill_deadline = edge_monotonic_ms() + 1000U;
    while (edge_monotonic_ms() < kill_deadline) {
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child || (waited < 0 && errno == ECHILD))
            return -1;
        struct timespec pause = {.tv_sec = 0, .tv_nsec = 10000000L};
        while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {
        }
    }
    (void)kill(-child, SIGKILL);
    (void)kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return -1;
}

int edge_process_run(const char *const argv[], int stdin_fd, int stdout_fd) {
    return edge_process_run_timeout(argv, stdin_fd, stdout_fd, 30000U);
}

int edge_process_detach(void) {
    const pid_t intermediate = fork();
    if (intermediate < 0)
        return -1;
    if (intermediate == 0) {
        if (setsid() < 0)
            _exit(127);
        const pid_t worker = fork();
        if (worker < 0)
            _exit(127);
        if (worker > 0)
            _exit(0);
        return 0;
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(intermediate, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == intermediate && WIFEXITED(status) && WEXITSTATUS(status) == 0
               ? 1
               : -1;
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
    pid_t result;
    do {
        result = waitpid(*pid, NULL, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == *pid || (result < 0 && errno == ECHILD)) {
        *pid = 0;
        return true;
    }
    return false;
}

static bool wait_for_exit(pid_t *pid, unsigned grace_ms) {
    while (grace_ms) {
        if (edge_process_reap_nonblock(pid))
            return true;
        const unsigned step = grace_ms < 5U ? grace_ms : 5U;
        usleep(step * 1000U);
        grace_ms -= step;
    }
    return edge_process_reap_nonblock(pid);
}

void edge_process_stop_child(pid_t *pid, unsigned drain_ms, unsigned term_ms) {
    if (wait_for_exit(pid, drain_ms))
        return;
    if (term_ms) {
        (void)kill(*pid, SIGTERM);
        if (wait_for_exit(pid, term_ms))
            return;
    }
    (void)kill(*pid, SIGKILL);
    while (waitpid(*pid, NULL, 0) < 0 && errno == EINTR) {}
    *pid = 0;
}

void edge_process_kill_group(pid_t pid, int signal_number) {
    if (pid <= 0)
        return;
    (void)kill(-pid, signal_number);
    (void)kill(pid, signal_number);
}
