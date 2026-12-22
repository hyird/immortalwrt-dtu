#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>

#include "edge_process.h"
#include "edge_terminal.h"
#include "edge_util.h"

bool edge_capability_has_terminal(void) {
    return true;
}

static bool fail_exec, pipe_producer;

const char *edge_terminal_test_shell(void) {
    if (fail_exec)
        return "/proc/self/exe/not-a-program";
    if (pipe_producer) {
        if (setenv("EDGENODE_TEST_PIPE_PRODUCER", "1", 1) < 0)
            _exit(126);
        return "/proc/self/exe";
    }
    /* The parent has the PTY now, but exec has not yet happened. */
    raise(SIGSTOP);
    return "/proc/self/exe";
}

static int shell_main(void) {
    if (getenv("EDGENODE_TEST_PIPE_PRODUCER")) {
        int stream[2];
        if (pipe(stream) < 0 || write(STDOUT_FILENO, "tail", 4) != 4)
            return 3;
        close(stream[0]);
        /* A producer whose reader left must die here, not run past EPIPE. */
        (void)write(stream[1], "X", 1);
        return 4;
    }
    struct winsize size;
    const char *term = getenv("TERM");
    if (!term || strcmp(term, "xterm-256color") != 0 ||
        tcgetpgrp(STDIN_FILENO) != getpgrp() || !isatty(STDOUT_FILENO) ||
        !isatty(STDERR_FILENO) || ioctl(STDIN_FILENO, TIOCGWINSZ, &size) != 0 ||
        size.ws_row != 31U || size.ws_col != 89U || write(STDOUT_FILENO, "R", 1) != 1)
        return 1;
    char byte;
    return read(STDIN_FILENO, &byte, 1) == 1 && byte == 'x' ? 0 : 2;
}

static void require(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "edge terminal test failed: %s\n", message);
        exit(1);
    }
}

static iot_edge_v1_TerminalData request(const uint8_t terminal_id[16],
                                        uint64_t sequence, const char *data) {
    iot_edge_v1_TerminalData value = iot_edge_v1_TerminalData_init_zero;
    value.terminal_id.size = 16U;
    memcpy(value.terminal_id.bytes, terminal_id, 16U);
    value.sequence = sequence;
    value.data.size = strlen(data);
    memcpy(value.data.bytes, data, value.data.size);
    return value;
}

static size_t fill_pipe(int fd) {
    uint8_t filler[4096];
    memset(filler, 0x5a, sizeof(filler));
    size_t total = 0U;
    for (;;) {
        const ssize_t written = write(fd, filler, sizeof(filler));
        if (written > 0) {
            total += (size_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        require(written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
                "pipe did not reach nonblocking backpressure");
        return total;
    }
}

static void drain_exact(int fd, size_t size) {
    uint8_t buffer[4096];
    size_t offset = 0U;
    while (offset < size) {
        const size_t wanted = size - offset < sizeof(buffer) ? size - offset
                                                             : sizeof(buffer);
        const ssize_t received = read(fd, buffer, wanted);
        if (received > 0) {
            offset += (size_t)received;
            continue;
        }
        if (received < 0 && errno == EINTR)
            continue;
        require(false, "could not drain the filled pipe");
    }
}

static void read_exact(int fd, const char *expected) {
    uint8_t buffer[64];
    const size_t expected_size = strlen(expected);
    size_t offset = 0U;
    while (offset < expected_size) {
        const ssize_t received = read(fd, buffer + offset, expected_size - offset);
        if (received > 0) {
            offset += (size_t)received;
            continue;
        }
        if (received < 0 && errno == EINTR)
            continue;
        require(false, "could not read acknowledged terminal input");
    }
    require(memcmp(buffer, expected, expected_size) == 0,
            "acknowledged terminal input changed bytes");
}

static void test_open(const uint8_t id[16], const uint8_t other[16]) {
    iot_edge_v1_TerminalOpen open = iot_edge_v1_TerminalOpen_init_zero;
    open.terminal_id.size = 16U;
    memcpy(open.terminal_id.bytes, id, 16U);
    open.rows = 31U;
    open.columns = 89U;
    int fd, second_fd, status;
    char error[129];
    const pid_t shell = edge_terminal_open(&open, &fd, error, sizeof(error));
    require(shell > 0 && waitpid(shell, &status, WUNTRACED) == shell && WIFSTOPPED(status),
            "shell did not reach pre-exec barrier");
    require((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0 &&
                edge_terminal_finish_open(id, error, sizeof(error)) == EDGE_TERMINAL_OPEN_PENDING &&
                edge_terminal_finish_open(id, error, sizeof(error)) == EDGE_TERMINAL_OPEN_PENDING,
            "PTY setup without exec completed the open");
    iot_edge_v1_TerminalData input = request(id, 1, "x\n");
    require(edge_terminal_fd(id) == -1 &&
                edge_terminal_write(&input, NULL) == EDGE_TERMINAL_INPUT_ERROR &&
                edge_terminal_open(&open, &second_fd, error, sizeof(error)) < 0,
            "opening terminal exposed its PTY or allowed duplicate reservation");

    /* A second session can fail at exec while the first remains suspended.
     * Deliver the exit notification first, before draining either message. */
    memcpy(open.terminal_id.bytes, other, 16U);
    fail_exec = true;
    const pid_t failed = edge_terminal_open(&open, &second_fd, error, sizeof(error));
    fail_exec = false;
    require(failed > 0 && waitpid(failed, &status, 0) == failed &&
                edge_terminal_child_exited(other, failed, status),
            "parallel shell failure was lost");
    require(edge_terminal_finish_open(other, error, sizeof(error)) == EDGE_TERMINAL_OPEN_PENDING &&
                edge_terminal_finish_open(other, error, sizeof(error)) == EDGE_TERMINAL_OPEN_FAILED &&
                strstr(error, "execute") != NULL && edge_terminal_fd(other) < 0,
            "exec failure after descriptor transfer reported success");
    edge_terminal_close(other);
    require(fcntl(second_fd, F_GETFD) < 0 && errno == EBADF, "failed startup channel leaked");

    require(kill(shell, SIGCONT) == 0, "cannot release pre-exec barrier");
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    require(poll(&ready, 1, 2000) == 1 &&
                edge_terminal_finish_open(id, error, sizeof(error)) == EDGE_TERMINAL_OPEN_READY,
            "exec did not complete the open");
    require(fcntl(fd, F_GETFD) < 0 && errno == EBADF, "successful startup channel leaked");
    const int master = edge_terminal_fd(id);
    require(master >= 0 && (fcntl(master, F_GETFL) & O_NONBLOCK) != 0 &&
                (fcntl(master, F_GETFD) & FD_CLOEXEC) != 0,
            "opened terminal is blocking or inheritable");
    ready.fd = master;
    require(poll(&ready, 1, 2000) == 1, "no output from executed shell");
    read_exact(master, "R");
    require(edge_terminal_write(&input, NULL) == EDGE_TERMINAL_INPUT_ACKED &&
                waitpid(shell, &status, 0) == shell && WIFEXITED(status) &&
                WEXITSTATUS(status) == 0 && edge_terminal_child_exited(id, shell, status),
            "executed shell did not receive input on its controlling PTY");
    edge_terminal_close(id);

    const pid_t cancelled = edge_terminal_open(&open, &fd, error, sizeof(error));
    require(cancelled > 0 && waitpid(cancelled, &status, WUNTRACED) == cancelled &&
                WIFSTOPPED(status) &&
                edge_terminal_finish_open(other, error, sizeof(error)) == EDGE_TERMINAL_OPEN_PENDING,
            "cannot suspend terminal for cancellation");
    edge_terminal_close(other);
    require(fcntl(fd, F_GETFD) < 0 && errno == EBADF && edge_terminal_fd(other) == -1,
            "cancelled startup retained its channel");
    /* Closing the master can deliver HUP and CONT fast enough for close's
     * WNOHANG check to collect the child before we get here. */
    pid_t waited = waitpid(cancelled, &status, WNOHANG);
    if (waited == 0) {
        require(kill(cancelled, SIGCONT) == 0, "cannot resume cancelled shell");
        waited = waitpid(cancelled, &status, 0);
    }
    require((waited < 0 && errno == ECHILD) ||
                (waited == cancelled && WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP),
            "cancelling startup did not hang up the shell");
    edge_terminal_reap();
}

static void test_fast_producer(const uint8_t id[16]) {
    iot_edge_v1_TerminalOpen open = iot_edge_v1_TerminalOpen_init_zero;
    open.terminal_id.size = 16U;
    memcpy(open.terminal_id.bytes, id, 16U);
    open.rows = 31U;
    open.columns = 89U;
    int fd, status;
    char error[129];
    void (*previous)(int) = signal(SIGPIPE, SIG_IGN);
    require(previous != SIG_ERR, "cannot set daemon SIGPIPE disposition");
    pipe_producer = true;
    const pid_t shell = edge_terminal_open(&open, &fd, error, sizeof(error));
    pipe_producer = false;
    require(signal(SIGPIPE, previous) == SIG_IGN, "terminal changed daemon SIGPIPE disposition");
    require(shell > 0, "cannot start producer");
    const int pidfd = edge_process_pidfd_open(shell);
    require(pidfd >= 0 && edge_process_wait_readable(pidfd, edge_monotonic_ms() + 2000U) == 1,
            "pipe producer kept running after reader exit");
    close(pidfd);
    /* Let the startup and PTY callbacks run before delivering SIGCHLD. */
    require(edge_terminal_finish_open(id, error, sizeof(error)) == EDGE_TERMINAL_OPEN_PENDING &&
                edge_terminal_finish_open(id, error, sizeof(error)) == EDGE_TERMINAL_OPEN_READY,
            "fast shell exit mistaken for an exec failure");
    read_exact(edge_terminal_fd(id), "tail");
    bool closed;
    int32_t exit_code;
    uint8_t byte;
    require(edge_terminal_read(id, &byte, 1, &closed, &exit_code) == EDGE_TERMINAL_WAIT_EXIT &&
                !closed, "PTY hangup discarded the pending shell status");
    require(waitpid(shell, &status, WNOHANG) == shell && WIFSIGNALED(status) &&
                WTERMSIG(status) == SIGPIPE && edge_terminal_child_exited(id, shell, status),
            "login shell inherited ignored SIGPIPE");
    require(edge_terminal_read(id, &byte, 1, &closed, &exit_code) == 0 &&
                closed && exit_code == -1, "signal exit reported success");
}

static void test_inherited_slave(const uint8_t id[16], const char *tail) {
    int master, slave;
    require(openpty(&master, &slave, NULL, NULL, NULL) == 0, "cannot open PTY");
    const int flags = fcntl(master, F_GETFL, 0);
    require(flags >= 0 && fcntl(master, F_SETFL, flags | O_NONBLOCK) == 0,
            "cannot make PTY nonblocking");
    require(edge_terminal_test_attach(master, id), "cannot reopen terminal");
    const size_t length = strlen(tail);
    const pid_t shell = fork();
    require(shell >= 0, "cannot fork PTY child");
    if (shell == 0) {
        close(master);
        raise(SIGSTOP);
        if (length && write(slave, tail, length) != (ssize_t)length)
            _exit(1);
        _exit(37);
    }
    /* Keep a copy of the slave, as a silent background job would. */
    edge_terminal_test_set_child(id, shell);
    int status;
    require(waitpid(shell, &status, WUNTRACED) == shell && WIFSTOPPED(status),
            "shell did not stop");
    require(kill(shell, SIGCONT) == 0, "cannot resume shell");
    require(!edge_terminal_child_exited(id, shell, status), "stop closed the terminal");
    require(waitpid(shell, &status, 0) == shell, "cannot collect shell exit");
    require(edge_terminal_child_exited(id, shell, status), "shell exit was ignored");

    bool closed = false;
    int32_t exit_code = -1;
    uint8_t byte;
    struct pollfd pfd = {.fd = master, .events = POLLIN};
    for (size_t i = 0; i < length; ++i) {
        require(poll(&pfd, 1, 1000) == 1, "missing final PTY output");
        require(edge_terminal_read(id, &byte, 1, &closed, &exit_code) == 1 &&
                    !closed && byte == (uint8_t)tail[i],
                "shell exit truncated final output");
    }
    require(poll(&pfd, 1, 0) == 0, "retained slave did not keep the PTY idle");
    require(edge_terminal_read(id, &byte, 1, &closed, &exit_code) == 0 &&
                closed && exit_code == 37 && edge_terminal_fd(id) == -1,
            "idle PTY did not close with the shell's exit status");
    close(slave);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "-l") == 0)
        return shell_main();
    alarm(10);
    int pipes[2];
    require(pipe(pipes) == 0, "cannot create test pipe");
    const int flags = fcntl(pipes[1], F_GETFL, 0);
    require(flags >= 0 && fcntl(pipes[1], F_SETFL, flags | O_NONBLOCK) == 0,
            "cannot make test pipe nonblocking");
    int other_pipes[2];
    require(pipe(other_pipes) == 0, "cannot create second test pipe");
    const int other_flags = fcntl(other_pipes[1], F_GETFL, 0);
    require(other_flags >= 0 &&
                fcntl(other_pipes[1], F_SETFL, other_flags | O_NONBLOCK) == 0,
            "cannot make second test pipe nonblocking");

    const uint8_t terminal_id[16] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
    };
    const uint8_t other_terminal_id[16] = {
        0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
        0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20,
    };
    require(edge_terminal_test_attach(pipes[1], terminal_id),
            "cannot attach test terminal");
    require(edge_terminal_fd(terminal_id) == pipes[1],
            "edge_terminal_fd did not return attached fd");
    require(!edge_terminal_has_pending_input(terminal_id),
            "fresh terminal reported pending input");
    require(edge_terminal_test_attach(other_pipes[1], other_terminal_id),
            "cannot attach concurrent test terminal");
    require(!edge_terminal_test_attach(other_pipes[1], other_terminal_id),
            "duplicate concurrent terminal id was accepted");

    const size_t filled = fill_pipe(pipes[1]);
    iot_edge_v1_TerminalData first = request(terminal_id, 1U, "first");
    uint64_t acked = 0U;
    require(edge_terminal_write(&first, &acked) == EDGE_TERMINAL_INPUT_PENDING &&
                acked == 0U,
            "backpressured input was acknowledged before reaching the PTY");
    require(edge_terminal_has_pending_input(terminal_id),
            "backpressured terminal did not report pending input");

    iot_edge_v1_TerminalData other = request(other_terminal_id, 1U, "other");
    require(edge_terminal_write(&other, &acked) == EDGE_TERMINAL_INPUT_ACKED &&
                acked == 1U,
            "concurrent terminal input was blocked by another terminal");
    read_exact(other_pipes[0], "other");
    require(edge_terminal_flush(terminal_id, &acked) == EDGE_TERMINAL_INPUT_PENDING &&
                acked == 0U,
            "still-full terminal did not remain independently paused");

    drain_exact(pipes[0], filled);
    require(edge_terminal_flush(terminal_id, &acked) == EDGE_TERMINAL_INPUT_ACKED &&
                acked == 1U,
            "flushed input did not acknowledge its sequence");
    require(!edge_terminal_has_pending_input(terminal_id),
            "flushed terminal still reported pending input");
    read_exact(pipes[0], "first");

    acked = 0U;
    require(edge_terminal_write(&first, &acked) == EDGE_TERMINAL_INPUT_ERROR,
            "duplicate terminal input was accepted");
    iot_edge_v1_TerminalData skipped = request(terminal_id, 3U, "skipped");
    require(edge_terminal_write(&skipped, &acked) == EDGE_TERMINAL_INPUT_ERROR,
            "out-of-order terminal input was accepted");

    iot_edge_v1_TerminalData second = request(terminal_id, 2U, "second");
    require(edge_terminal_write(&second, &acked) == EDGE_TERMINAL_INPUT_ACKED &&
                acked == 2U,
            "next terminal input was not acknowledged");
    read_exact(pipes[0], "second");

    edge_terminal_close(terminal_id);
    require(edge_terminal_fd(terminal_id) == -1 &&
                !edge_terminal_has_pending_input(terminal_id),
            "closed terminal retained fd or pending input state");
    edge_terminal_close(other_terminal_id);
    close(pipes[0]);
    close(other_pipes[0]);
    test_open(terminal_id, other_terminal_id);
    test_fast_producer(terminal_id);
    test_inherited_slave(terminal_id, "tail");
    test_inherited_slave(terminal_id, "");
    /* A shell that ignores HUP must not hold up the event loop on close. */
    int ready[2], transport[2];
    require(pipe(ready) == 0 && pipe(transport) == 0, "cleanup pipes");
    const pid_t stubborn = fork();
    require(stubborn >= 0, "cleanup fork");
    if (stubborn == 0) {
        signal(SIGHUP, SIG_IGN);
        close(ready[0]);
        (void)write(ready[1], "R", 1);
        for (;;) pause();
    }
    close(ready[1]);
    char ready_byte;
    require(read(ready[0], &ready_byte, 1) == 1, "child ready");
    close(ready[0]);
    require(edge_terminal_test_attach(transport[1], terminal_id), "cleanup attach");
    edge_terminal_test_set_child(terminal_id, stubborn);
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    edge_terminal_close(terminal_id);
    clock_gettime(CLOCK_MONOTONIC, &after);
    const double elapsed = (double)(after.tv_sec - before.tv_sec) +
                           (double)(after.tv_nsec - before.tv_nsec) / 1e9;
    require(elapsed < 0.08, "terminal close blocked waiting for child");
    require(kill(stubborn, 0) == 0, "HUP-resistant child was not retained");
    const int stubborn_fd = edge_process_pidfd_open(stubborn);
    require(stubborn_fd >= 0, "cannot watch stubborn child");
    const uint64_t deadline = edge_terminal_reap();
    if (deadline)
        require(edge_process_wait_readable(stubborn_fd, deadline) == 0,
                "child exited before grace expired");
    edge_terminal_reap();
    require(edge_process_wait_readable(stubborn_fd, edge_monotonic_ms() + 1000U) == 1,
            "child survived escalation");
    close(stubborn_fd);
    edge_terminal_reap();
    errno = 0;
    require(waitpid(stubborn, NULL, WNOHANG) < 0 && errno == ECHILD,
            "deferred child was not reaped");
    close(transport[0]);
    int reused[2];
    require(pipe(reused) == 0 && edge_terminal_test_attach(reused[1], terminal_id),
            "reaped slot could not be reused");
    edge_terminal_close(terminal_id);
    close(reused[0]);
    puts("edge terminal tests passed");
    return 0;
}
