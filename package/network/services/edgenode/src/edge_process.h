#pragma once

#include <stdbool.h>
#include <sys/types.h>

/* Publish main-loop progress for the independent service watchdog. */
void edge_process_report_progress(void);

/* Runs argv without a shell. Negative file descriptors keep stdin/stdout unchanged. */
int edge_process_run(const char *const argv[], int stdin_fd, int stdout_fd);
int edge_process_run_timeout(const char *const argv[], int stdin_fd, int stdout_fd,
                             unsigned timeout_ms);

/*
 * Double-forks a detached worker. Returns 1 in the original parent, 0 in the
 * detached worker, and -1 on failure. The short-lived intermediate child is
 * always reaped before the parent returns.
 */
int edge_process_detach(void);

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
