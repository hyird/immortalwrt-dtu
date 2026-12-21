#include "edge_terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edge_capability.h"
#include "edge_config.h"
#include "edge_process.h"

typedef struct {
    bool active;
    int master;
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

static uint64_t terminal_now_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0U;
    return (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
}

void edge_terminal_reap(void) {
    const uint64_t now = terminal_now_ms();
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index) {
        terminal_state *terminal = &terminals[index];
        if (terminal->active || terminal->child <= 0) continue;
        const pid_t waited = waitpid(terminal->child, NULL, WNOHANG);
        if (waited == terminal->child || (waited < 0 && errno == ECHILD)) {
            memset(terminal, 0, sizeof(*terminal));
        } else if (waited == 0 && !terminal->kill_sent && now >= terminal->kill_after_ms) {
            (void)kill(terminal->child, SIGKILL);
            terminal->kill_sent = true;
        }
    }
}

static void terminate_later(terminal_state *terminal) {
    terminal->active = false;
    if (terminal->child > 0) {
        /* libev may already have reaped the shell before disconnect/stop
         * cancels its pending callback. Never signal a recycled PID. */
        const pid_t waited = waitpid(terminal->child, NULL, WNOHANG);
        if (waited == terminal->child || (waited < 0 && errno == ECHILD)) {
            memset(terminal, 0, sizeof(*terminal));
            return;
        }
        if (waited == 0)
            (void)kill(terminal->child, SIGHUP);
        terminal->kill_after_ms = terminal_now_ms() + 100U;
        terminal->kill_sent = false;
    } else {
        memset(terminal, 0, sizeof(*terminal));
    }
}

static void set_error(char *output, size_t capacity, const char *message) {
    if (output != NULL && capacity != 0U)
        snprintf(output, capacity, "%s", message);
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
    return find_terminal((const uint8_t *)field + sizeof(size));
}

static terminal_state *available_terminal(void) {
    edge_terminal_reap();
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index)
        if (!terminals[index].active && terminals[index].child <= 0)
            return &terminals[index];
    return NULL;
}

pid_t edge_terminal_open(const iot_edge_v1_TerminalOpen *request,
                         char *error, size_t error_size) {
    if (!edge_capability_has_terminal()) {
        set_error(error, error_size, "terminal PTY is unavailable");
        return -1;
    }
    if (request == NULL || request->terminal_id.size != 16U ||
        request->columns < 20U || request->columns > 500U ||
        request->rows < 5U || request->rows > 200U) {
        set_error(error, error_size, "terminal request is invalid");
        return -1;
    }
    if (find_terminal(request->terminal_id.bytes) != NULL) {
        set_error(error, error_size, "terminal is already active");
        return -1;
    }
    terminal_state *terminal = available_terminal();
    if (terminal == NULL) {
        set_error(error, error_size, "terminal capacity reached");
        return -1;
    }
    struct winsize size = {
        .ws_row = (unsigned short)request->rows,
        .ws_col = (unsigned short)request->columns,
    };
    int master = -1;
    const pid_t child = forkpty(&master, NULL, NULL, &size);
    if (child < 0) {
        set_error(error, error_size, "cannot open terminal pty");
        return -1;
    }
    if (child == 0) {
        edge_process_close_inherited_fds(-1);
        setenv("TERM", "xterm-256color", 1);
        execl("/bin/ash", "ash", "-l", (char *)NULL);
        _exit(127);
    }
    const int flags = fcntl(master, F_GETFL, 0);
    if (flags < 0 || fcntl(master, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(master);
        memset(terminal, 0, sizeof(*terminal));
        terminal->child = child;
        terminate_later(terminal);
        set_error(error, error_size, "cannot configure terminal pty");
        return -1;
    }
    memset(terminal, 0, sizeof(*terminal));
    terminal->active = true;
    terminal->master = master;
    terminal->child = child;
    memcpy(terminal->id, request->terminal_id.bytes, sizeof(terminal->id));
    return child;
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
    if (terminal == NULL)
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
    close(terminal->master);
    terminal->master = -1;
    terminate_later(terminal);
}

int edge_terminal_fd(const uint8_t terminal_id[16]) {
    const terminal_state *terminal = find_terminal(terminal_id);
    return terminal != NULL ? terminal->master : -1;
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
    if (terminal == NULL || output == NULL || capacity == 0U)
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
