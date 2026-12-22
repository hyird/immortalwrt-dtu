#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "edge.pb.h"

/* Returns the shell PID to watch for exit, or -1 on failure. */
pid_t edge_terminal_open(const iot_edge_v1_TerminalOpen *request,
                         char *error, size_t error_size);
/* Record the watcher's wait status before draining the remaining PTY output. */
bool edge_terminal_child_exited(const uint8_t terminal_id[16], pid_t child, int status);

typedef enum {
    EDGE_TERMINAL_INPUT_ERROR = -1,
    EDGE_TERMINAL_INPUT_IDLE = 0,
    EDGE_TERMINAL_INPUT_PENDING = 1,
    EDGE_TERMINAL_INPUT_ACKED = 2,
} edge_terminal_input_result;

/*
 * Accepts exactly one sequenced input frame at a time. ACKED is returned only
 * after every byte reached the PTY; PENDING must be retried with flush.
 */
edge_terminal_input_result edge_terminal_write(
    const iot_edge_v1_TerminalData *request, uint64_t *acked_sequence);
edge_terminal_input_result edge_terminal_flush(const uint8_t terminal_id[16],
                                               uint64_t *acked_sequence);
bool edge_terminal_resize(const iot_edge_v1_TerminalResize *request);
void edge_terminal_close(const uint8_t terminal_id[16]);
/* Earliest remaining HUP grace deadline, or zero when no escalation is due. */
uint64_t edge_terminal_reap(void);

/* Nonblocking. After shell exit, keep reading until closed, even without EOF. */
ssize_t edge_terminal_read(const uint8_t terminal_id[16], uint8_t *output, size_t capacity,
                           bool *closed, int32_t *exit_code);
/* Returns the active PTY master descriptor for event-driven I/O, or -1. */
int edge_terminal_fd(const uint8_t terminal_id[16]);
bool edge_terminal_has_pending_input(const uint8_t terminal_id[16]);

#ifdef EDGENODE_TERMINAL_TEST
/* Takes ownership of master. */
bool edge_terminal_test_attach(int master, const uint8_t terminal_id[16]);
void edge_terminal_test_set_child(const uint8_t terminal_id[16], pid_t child);
#endif
