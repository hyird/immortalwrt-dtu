#pragma once

#include "edge_firmware.h"
#include "edge_paths.h"
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#define FIRMWARE_IMAGE EDGE_FIRMWARE_DIRECTORY "/firmware.bin"
#define FIRMWARE_LOCK EDGE_FIRMWARE_DIRECTORY "/firmware.lock"
#define FIRMWARE_CHUNK_RETRY_MS 5000U
#define FIRMWARE_TRANSFER_TIMEOUT_MS 1800000U
#ifndef FIRMWARE_VERIFY_TIMEOUT_MS
#define FIRMWARE_VERIFY_TIMEOUT_MS 120000U
#endif
#ifndef FIRMWARE_UPGRADE_TIMEOUT_MS
#define FIRMWARE_UPGRADE_TIMEOUT_MS 300000U
#endif
#ifndef FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS
#define FIRMWARE_SYSUPGRADE_HANDOFF_GRACE_MS 120000U
#endif
#define FIRMWARE_RESTORE_TIMEOUT_MS 30000U
#define FIRMWARE_KILL_GRACE_MS 2000U

/* Absolute deadline for the current pull or offline expiry; zero when idle. */
uint64_t edge_firmware_deadline(const uint8_t platform_id[16], bool enrolled);
/* A single credited packet is owned by the writer until its reply. The
 * event loop borrows this descriptor until dispatch or expiry. */
int edge_firmware_writer_fd(const uint8_t platform_id[16]);
/* On completion, the direct child's PID is available before the verifier
 * has published its own and remains observable through final cleanup. */
edge_firmware_chunk_result edge_firmware_writer_ready(const uint8_t platform_id[16], int fd,
                                                       pid_t *supervisor);
/* Zero after reconciliation, PID while live, negative if no PID is available.
 * A killed sysupgrade owner can leave an outstanding handoff deadline. */
pid_t edge_firmware_verifier(const uint8_t platform_id[16], uint64_t *handoff_ms);
int edge_firmware_notifications(void);
bool edge_firmware_status_changed(int fd, const uint8_t platform_id[16]);
