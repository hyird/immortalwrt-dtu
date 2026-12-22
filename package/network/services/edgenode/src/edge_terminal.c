#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "edge_terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "edge_capability.h"
#include "edge_config.h"
#include "edge_process.h"
#include "edge_util.h"

typedef struct {
    bool active;
    int master;
    int startup_fd;
    pid_t child;
    int32_t exit_code;
    size_t drain_remaining;
    uint64_t kill_after_ms;
    bool kill_sent;
    uint8_t id[16];
    uint8_t pending_input[4096];
    size_t pending_input_size;
    size_t pending_input_offset;
    uint64_t pending_input_sequence;
    uint64_t last_input_sequence;
} terminal_state;

static terminal_state terminals[EDGE_MAX_PLATFORMS];

uint64_t edge_terminal_reap(void) {
    uint64_t next = 0;
    const uint64_t now = edge_monotonic_ms();
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index) {
        terminal_state *terminal = &terminals[index];
        if (terminal->active || terminal->child <= 0) continue;
        if (edge_process_reap_nonblock(&terminal->child)) {
            memset(terminal, 0, sizeof(*terminal));
        } else if (!terminal->kill_sent && now >= terminal->kill_after_ms) {
            (void)kill(terminal->child, SIGKILL);
            terminal->kill_sent = true;
        } else if (!terminal->kill_sent && (!next || terminal->kill_after_ms < next)) {
            next = terminal->kill_after_ms;
        }
    }
    return next;
}

static void terminate_later(terminal_state *terminal) {
    terminal->active = false;
    /* libev may already have reaped the shell. Never signal a recycled PID. */
    if (edge_process_reap_nonblock(&terminal->child)) {
        memset(terminal, 0, sizeof(*terminal));
        return;
    }
    (void)kill(terminal->child, SIGHUP);
    terminal->kill_after_ms = edge_monotonic_ms() + 100U;
    terminal->kill_sent = false;
}

static terminal_state *find_terminal(const uint8_t terminal_id[16]) {
    if (terminal_id == NULL)
        return NULL;
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index)
        if (terminals[index].active &&
            memcmp(terminals[index].id, terminal_id, 16U) == 0)
            return &terminals[index];
    return NULL;
}

static terminal_state *terminal_from_field(const void *field) {
    if (field == NULL)
        return NULL;
    pb_size_t size = 0U;
    memcpy(&size, field, sizeof(size));
    if (size != 16U)
        return NULL;
    terminal_state *terminal = find_terminal((const uint8_t *)field + sizeof(size));
    return terminal && terminal->startup_fd < 0 ? terminal : NULL;
}

static terminal_state *available_terminal(void) {
    edge_terminal_reap();
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index)
        if (!terminals[index].active && terminals[index].child <= 0)
            return &terminals[index];
    return NULL;
}

/* The child owns all PTY setup, including opening devpts. Pass the configured
 * master first; only a subsequent close-on-exec EOF completes the handshake. */
typedef union {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(sizeof(int))];
} terminal_control;

static void send_master(int channel, int master) {
    char ready = 'R';
    struct iovec part = {.iov_base = &ready, .iov_len = 1};
    terminal_control control = {0};
    struct msghdr message = {
        .msg_iov = &part, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    struct cmsghdr *item = CMSG_FIRSTHDR(&message);
    item->cmsg_level = SOL_SOCKET;
    item->cmsg_type = SCM_RIGHTS;
    item->cmsg_len = CMSG_LEN(sizeof(master));
    memcpy(CMSG_DATA(item), &master, sizeof(master));
    if (sendmsg(channel, &message, MSG_NOSIGNAL) != 1)
        _exit(126);
}

/* A daemon may have started with one or more standard streams closed. */
static int above_stdio(int fd) {
    if (fd > STDERR_FILENO)
        return fd;
    const int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (copy < 0)
        _exit(126);
    close(fd);
    return copy;
}

static _Noreturn void start_shell(int channel, pid_t parent,
                                  const iot_edge_v1_TerminalOpen *request) {
    edge_process_reset_signals();
    if (!edge_process_bind_parent(parent, SIGKILL, NULL))
        _exit(126);
    edge_process_close_inherited_fds(channel);
    channel = above_stdio(channel);
    if (!edge_capability_has_terminal()) {
        (void)send(channel, "U", 1, MSG_NOSIGNAL);
        _exit(126);
    }
    const struct winsize size = {
        .ws_row = (unsigned short)request->rows,
        .ws_col = (unsigned short)request->columns,
    };
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL) < 0)
        _exit(126);
    master = above_stdio(master);
    slave = above_stdio(slave);
    if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0 ||
        ioctl(slave, TIOCSWINSZ, &size) < 0 ||
        dup2(slave, STDIN_FILENO) < 0 || dup2(slave, STDOUT_FILENO) < 0 ||
        dup2(slave, STDERR_FILENO) < 0 || fcntl(master, F_SETFL, O_NONBLOCK) < 0 ||
        setenv("TERM", "xterm-256color", 1) < 0)
        _exit(126);
    close(slave);
    send_master(channel, master);
    close(master);
#ifdef EDGENODE_TERMINAL_TEST
    const char *shell = edge_terminal_test_shell();
#else
    const char *shell = "/bin/ash";
#endif
    execl(shell, "ash", "-l", (char *)NULL);
    (void)send(channel, "E", 1, MSG_NOSIGNAL);
    _exit(127);
}

pid_t edge_terminal_open(const iot_edge_v1_TerminalOpen *request, int *startup_fd,
                         char *error, size_t error_size) {
    if (!startup_fd || request == NULL || request->terminal_id.size != 16U ||
        request->columns < 20U || request->columns > 500U ||
        request->rows < 5U || request->rows > 200U) {
        edge_set_error(error, error_size, "terminal request is invalid");
        return -1;
    }
    if (find_terminal(request->terminal_id.bytes) != NULL) {
        edge_set_error(error, error_size, "terminal is already active");
        return -1;
    }
    terminal_state *terminal = available_terminal();
    if (terminal == NULL) {
        edge_set_error(error, error_size, "terminal capacity reached");
        return -1;
    }
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, channel)) {
        edge_set_error(error, error_size, "cannot create terminal channel");
        return -1;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child == 0)
        start_shell(channel[1], parent, request);
    close(channel[1]);
    if (child < 0) {
        close(channel[0]);
        edge_set_error(error, error_size, "cannot start terminal shell");
        return -1;
    }
    memset(terminal, 0, sizeof(*terminal));
    terminal->active = true;
    terminal->master = -1;
    terminal->startup_fd = channel[0];
    terminal->child = child;
    memcpy(terminal->id, request->terminal_id.bytes, sizeof(terminal->id));
    *startup_fd = channel[0];
    return child;
}

edge_terminal_open_result edge_terminal_finish_open(const uint8_t terminal_id[16],
                                                    char *error, size_t error_size) {
    terminal_state *terminal = find_terminal(terminal_id);
    if (!terminal || terminal->startup_fd < 0) {
        edge_set_error(error, error_size, "terminal is not opening");
        return EDGE_TERMINAL_OPEN_FAILED;
    }
    char status = 0;
    struct iovec part = {.iov_base = &status, .iov_len = 1};
    terminal_control control;
    struct msghdr message = {
        .msg_iov = &part, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    const ssize_t count = recvmsg(terminal->startup_fd, &message, MSG_CMSG_CLOEXEC);
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return EDGE_TERMINAL_OPEN_PENDING;
    if (count == 1 && status == 'R' && terminal->master < 0) {
        const struct cmsghdr *item = CMSG_FIRSTHDR(&message);
        if (item && item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_RIGHTS &&
            item->cmsg_len == CMSG_LEN(sizeof(int))) {
            memcpy(&terminal->master, CMSG_DATA(item), sizeof(int));
            return EDGE_TERMINAL_OPEN_PENDING;
        }
    }
    if (count == 0 && terminal->master >= 0 &&
        !edge_process_reap_nonblock(&terminal->child)) {
        close(terminal->startup_fd);
        terminal->startup_fd = -1;
        return EDGE_TERMINAL_OPEN_READY;
    }
    edge_set_error(error, error_size, status == 'U' ? "terminal PTY is unavailable" :
                   status == 'E' ? "cannot execute terminal shell" : "cannot open terminal pty");
    return EDGE_TERMINAL_OPEN_FAILED;
}

bool edge_terminal_child_exited(const uint8_t terminal_id[16], pid_t child, int status) {
    terminal_state *terminal = find_terminal(terminal_id);
    if (terminal == NULL || child <= 0 || terminal->child != child ||
        (!WIFEXITED(status) && !WIFSIGNALED(status)))
        return false;
    terminal->child = 0;
    terminal->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    terminal->pending_input_size = 0U;
    /* Allow more than the Linux PTY backlog, but don't let a continuously
     * writing descendant keep the session alive after its shell has exited. */
    terminal->drain_remaining = 64U * 1024U;
    return true;
}

edge_terminal_input_result edge_terminal_flush(const uint8_t terminal_id[16],
                                               uint64_t *acked_sequence) {
    if (acked_sequence != NULL)
        *acked_sequence = 0U;
    terminal_state *terminal = find_terminal(terminal_id);
    if (terminal == NULL || terminal->startup_fd >= 0)
        return EDGE_TERMINAL_INPUT_ERROR;
    if (terminal->pending_input_size == 0U)
        return EDGE_TERMINAL_INPUT_IDLE;
    /* Bound syscall attempts too: a signal storm must not monopolize the loop. */
    unsigned attempts = 0U;
    while (terminal->pending_input_offset < terminal->pending_input_size &&
           attempts++ < 4U) {
        const ssize_t size = write(
            terminal->master, terminal->pending_input + terminal->pending_input_offset,
            terminal->pending_input_size - terminal->pending_input_offset);
        if (size > 0) {
            terminal->pending_input_offset += (size_t)size;
            continue;
        }
        if (size < 0 && errno == EINTR)
            continue;
        if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return EDGE_TERMINAL_INPUT_PENDING;
        return EDGE_TERMINAL_INPUT_ERROR;
    }
    if (terminal->pending_input_offset < terminal->pending_input_size)
        return EDGE_TERMINAL_INPUT_PENDING;
    terminal->last_input_sequence = terminal->pending_input_sequence;
    terminal->pending_input_size = 0U;
    terminal->pending_input_offset = 0U;
    terminal->pending_input_sequence = 0U;
    if (acked_sequence != NULL)
        *acked_sequence = terminal->last_input_sequence;
    return EDGE_TERMINAL_INPUT_ACKED;
}

edge_terminal_input_result edge_terminal_write(
    const iot_edge_v1_TerminalData *request, uint64_t *acked_sequence) {
    if (acked_sequence != NULL)
        *acked_sequence = 0U;
    if (request == NULL)
        return EDGE_TERMINAL_INPUT_ERROR;
    terminal_state *terminal = terminal_from_field(&request->terminal_id);
    if (terminal == NULL || request->data.size == 0U ||
        request->data.size > sizeof(terminal->pending_input) ||
        request->sequence == 0U)
        return EDGE_TERMINAL_INPUT_ERROR;
    if (terminal->pending_input_size != 0U)
        return EDGE_TERMINAL_INPUT_ERROR;
    if (terminal->last_input_sequence == UINT64_MAX ||
        request->sequence != terminal->last_input_sequence + 1U)
        return EDGE_TERMINAL_INPUT_ERROR;
    memcpy(terminal->pending_input, request->data.bytes, request->data.size);
    terminal->pending_input_size = request->data.size;
    terminal->pending_input_offset = 0U;
    terminal->pending_input_sequence = request->sequence;
    return edge_terminal_flush(terminal->id, acked_sequence);
}

bool edge_terminal_resize(const iot_edge_v1_TerminalResize *request) {
    if (request == NULL)
        return false;
    terminal_state *terminal = terminal_from_field(&request->terminal_id);
    if (terminal == NULL || request->columns < 20U || request->columns > 500U ||
        request->rows < 5U || request->rows > 200U)
        return false;
    const struct winsize size = {
        .ws_row = (unsigned short)request->rows,
        .ws_col = (unsigned short)request->columns,
    };
    return ioctl(terminal->master, TIOCSWINSZ, &size) == 0;
}

void edge_terminal_close(const uint8_t terminal_id[16]) {
    terminal_state *terminal = find_terminal(terminal_id);
    if (terminal == NULL)
        return;
    if (terminal->startup_fd >= 0)
        close(terminal->startup_fd);
    if (terminal->master >= 0)
        close(terminal->master);
    terminal->master = -1;
    terminate_later(terminal);
}

int edge_terminal_fd(const uint8_t terminal_id[16]) {
    const terminal_state *terminal = find_terminal(terminal_id);
    return terminal != NULL && terminal->startup_fd < 0 ? terminal->master : -1;
}

bool edge_terminal_has_pending_input(const uint8_t terminal_id[16]) {
    const terminal_state *terminal = find_terminal(terminal_id);
    return terminal != NULL && terminal->pending_input_size != 0U;
}

#ifdef EDGENODE_TERMINAL_TEST
void edge_terminal_test_set_child(const uint8_t terminal_id[16], pid_t child) {
    terminal_state *terminal = find_terminal(terminal_id);
    if (terminal != NULL) terminal->child = child;
}
bool edge_terminal_test_attach(int master, const uint8_t terminal_id[16]) {
    if (master < 0 || terminal_id == NULL || find_terminal(terminal_id) != NULL)
        return false;
    terminal_state *terminal = available_terminal();
    if (terminal == NULL)
        return false;
    memset(terminal, 0, sizeof(*terminal));
    terminal->active = true;
    terminal->master = master;
    terminal->startup_fd = -1;
    terminal->child = -1;
    memcpy(terminal->id, terminal_id, sizeof(terminal->id));
    return true;
}
#endif

ssize_t edge_terminal_read(const uint8_t terminal_id[16], uint8_t *output, size_t capacity,
                           bool *closed, int32_t *exit_code) {
    if (closed != NULL)
        *closed = false;
    terminal_state *terminal = find_terminal(terminal_id);
    if (terminal == NULL || terminal->startup_fd >= 0 || output == NULL || capacity == 0U)
        return 0;
    if (terminal->child == 0 && capacity > terminal->drain_remaining)
        capacity = terminal->drain_remaining;
    const ssize_t size = capacity != 0U ? read(terminal->master, output, capacity) : 0;
    if (size > 0) {
        if (terminal->child == 0)
            terminal->drain_remaining -= (size_t)size;
        return size;
    }
    if (size < 0 && (errno == EINTR ||
                     (terminal->child != 0 && (errno == EAGAIN || errno == EWOULDBLOCK))))
        return 0;
    /* A normal PTY hangup can arrive before the child watcher runs. */
    if (terminal->child > 0) {
        int status;
        const pid_t waited = waitpid(terminal->child, &status, WNOHANG);
        if (waited > 0)
            edge_terminal_child_exited(terminal->id, waited, status);
    }
    if (closed != NULL)
        *closed = true;
    if (exit_code != NULL)
        *exit_code = terminal->exit_code;
    edge_terminal_close(terminal->id);
    return 0;
}
