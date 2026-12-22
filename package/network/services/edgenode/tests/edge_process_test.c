#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "edge_process.h"

static uint64_t monotonic_ms(void) {
    struct timespec value;
    assert(clock_gettime(CLOCK_MONOTONIC, &value) == 0);
    return (uint64_t)value.tv_sec * 1000U + (uint64_t)value.tv_nsec / 1000000U;
}

static volatile sig_atomic_t interrupted;

static void alarm_received(int signo) {
    (void)signo;
    interrupted = 1;
}

static void test_interrupted_deadline(void) {
    int channel[2];
    assert(pipe(channel) == 0);
    assert(signal(SIGALRM, alarm_received) != SIG_ERR);
    struct itimerval alarm = {.it_value = {.tv_usec = 10000}};
    assert(setitimer(ITIMER_REAL, &alarm, NULL) == 0);
    uint64_t deadline = monotonic_ms() + 100U;
    assert(edge_process_wait_readable(channel[0], deadline) == 0);
    assert(interrupted && monotonic_ms() >= deadline);
    close(channel[1]);
    assert(edge_process_wait_readable(channel[0], monotonic_ms() + 500U) == 1);
    close(channel[0]);
}

static void test_stopped_child(void) {
    /* Even if TERM arrives before the child runs, it cannot preempt KILL. */
    assert(signal(SIGTERM, SIG_IGN) != SIG_ERR);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        raise(SIGSTOP);
        _exit(1);
    }
    assert(signal(SIGTERM, SIG_DFL) != SIG_ERR);
    const int pidfd = edge_process_pidfd_open(child);
    assert(pidfd >= 0);
    const uint64_t started = monotonic_ms();
    edge_process_stop_child(&child, 20U, 20U);
    const uint64_t elapsed = monotonic_ms() - started;
    assert(child == 0 && elapsed >= 40U && elapsed < 1000U);
    assert(edge_process_wait_readable(pidfd, monotonic_ms() + 500U) == 1);
    close(pidfd);
}

static void test_descendant_ignores_term(void) {
    int output[2];
    assert(pipe(output) == 0);
    const char *const command[] = {
        "sh", "-c", "(trap '' TERM; echo ready; exec sleep 10) & wait", NULL,
    };
    assert(edge_process_run_timeout(command, -1, output[1], 250U) == -1);
    close(output[1]);
    char line[32];
    assert(read(output[0], line, sizeof(line)) == 6 && !memcmp(line, "ready\n", 6));
    /* The leader exits on TERM, but the descendant still owns stdout until
     * killed. EOF proves the command deadline applied to the whole group. */
    assert(edge_process_wait_readable(output[0], monotonic_ms() + 500U) == 1);
    assert(read(output[0], line, sizeof(line)) == 0);
    close(output[0]);
}

int main(void) {
    test_interrupted_deadline();
    test_stopped_child();
    test_descendant_ignores_term();

    const char *exit_seven[] = {"sh", "-c", "exit 7", NULL};
    assert(edge_process_run(exit_seven, -1, -1) == 7);

    const char *terminated[] = {"sh", "-c", "kill -TERM $$", NULL};
    assert(edge_process_run(terminated, -1, -1) == -1);

    int descriptors[2];
    assert(pipe(descriptors) == 0);
    assert(dup2(descriptors[0], 9) == 9);
    close(descriptors[0]);
    close(descriptors[1]);
    const char *closed_fds[] = {"sh", "-c", "test ! -e /proc/self/fd/9", NULL};
    assert(edge_process_run(closed_fds, -1, -1) == 0);
    close(9);

    const char *sleeper[] = {"sh", "-c", "sleep 10", NULL};
    const uint64_t started = monotonic_ms();
    assert(edge_process_run_timeout(sleeper, -1, -1, 100U) == -1);
    const uint64_t elapsed = monotonic_ms() - started;
    assert(elapsed >= 100U && elapsed < 2000U);
    return 0;
}
