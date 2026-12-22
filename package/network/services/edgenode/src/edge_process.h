#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* Publish main-loop progress for the independent service watchdog. */
void edge_process_report_progress(void);

/* The pidfd is owned by the caller; suitable for EV_READ even on non-default loops. */
int edge_process_pidfd_open(pid_t pid);

/* Isolated workers and final shutdown only. Wait for fd readiness (1), absolute
 * monotonic millisecond deadline (0), or error (-1). fd = -1 selects deadline only. */
int edge_process_wait_readable(int fd, uint64_t deadline_ms);

/* Worker-only commands, without a shell. Negative fds leave stdin/stdout unchanged. */
int edge_process_run(const char *const argv[], int stdin_fd, int stdout_fd);
int edge_process_run_timeout(const char *const argv[], int stdin_fd, int stdout_fd,
                             unsigned timeout_ms);

/* For supervised group leaders only. A deadline kills the whole job including
 * the caller, so no helper can outlive the job and keep changing resources. */
int edge_process_run_in_group(const char *const argv[], int input, int output,
                              bool merge_stderr, unsigned timeout_ms);

/* Closes every descriptor >= 3 except keep_fd in a forked worker. */
void edge_process_close_inherited_fds(int keep_fd);

/* Shared helpers for forked workers: reset inherited signal state, bind
 * child lifetime to its parent, reap without blocking, and signal a pgrp. */
void edge_process_reset_signals(void);
bool edge_process_bind_parent(pid_t parent, int pdeathsig, const char *comm_name);
bool edge_process_reap_nonblock(pid_t *pid);
/* Synchronous shutdown only: allow an optional IPC drain, then TERM and KILL.
 * A zero TERM grace skips TERM and kills immediately. */
void edge_process_stop_child(pid_t *pid, unsigned drain_ms, unsigned term_ms);
void edge_process_kill_group(pid_t pid, int signal_number);
