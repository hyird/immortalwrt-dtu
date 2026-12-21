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
#include <sys/wait.h>
#include <time.h>

#include "edge_terminal.h"

bool edge_capability_has_terminal(void) {
    return true;
}

void edge_process_close_inherited_fds(int keep_fd) {
    (void)keep_fd;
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

int main(void) {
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
    for (unsigned tick = 0; tick < 100; ++tick) {
        edge_terminal_reap();
        usleep(5000);
    }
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
