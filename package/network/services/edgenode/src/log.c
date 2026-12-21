#include "log.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "edge_log_store.h"
#include "edge_paths.h"
#include "edge_util.h"

#define EDGE_LOCAL_FAULT_CACHE_SIZE 128U
#define EDGE_LOCAL_FAULT_REPEAT_MS 60000LL
#define EDGE_LOG_LEVEL_PATH EDGE_LOG_ROOT "/log-level"
#define EDGE_LOG_LEVEL_TEMP EDGE_LOG_ROOT "/log-level.tmp"
#define EDGE_LOG_LEASE_MS 300000LL

static struct {
  int threshold;
  char level[9];
  int64_t deadline_ms, refresh_ms;
  bool ready;
} lease = {.threshold = 4, .level = "silent"};

static void set_lease(const char *level, int rank, int64_t deadline) {
  edge_copy_text(lease.level, sizeof(lease.level), level);
  lease.threshold = rank;
  lease.deadline_ms = deadline;
}

static void silence_logs(void) {
  set_lease("silent", 4, 0);
}

static int level_rank(const char *level) {
  static const char *const levels[] = {"debug", "info", "warn", "error", "silent"};
  if (level != NULL)
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i)
      if (strcmp(level, levels[i]) == 0)
        return (int)i;
  return -1;
}

void edge_log_init(void) {
  silence_logs();
  lease.refresh_ms = 0;
  /* A process restart must not restore an earlier diagnostic lease. */
  lease.ready = unlink(EDGE_LOG_LEVEL_PATH) == 0 || errno == ENOENT;
  (void)unlink(EDGE_LOG_LEVEL_TEMP);
  edge_log_store_init();
}

bool edge_log_set_level(const char *level) {
  const int rank = level_rank(level);
  if (rank < 0)
    return false;
  const int64_t now = edge_monotonic_ms_signed();
  if (now < 0 || !edge_log_store_prepare(&edge_log_current))
    return false;
  const int64_t deadline = rank == 4 ? 0 : now + EDGE_LOG_LEASE_MS;
  /* The main process writes; forked acquisition workers read the same lease.
   * Rename prevents readers from observing a partially written setting. */
  FILE *output = fopen(EDGE_LOG_LEVEL_TEMP, "w");
  if (output == NULL)
    return false;
  bool saved = fprintf(output, "%s %" PRId64 "\n", level, deadline) > 0;
  if (fclose(output) != 0)
    saved = false;
  if (!saved || rename(EDGE_LOG_LEVEL_TEMP, EDGE_LOG_LEVEL_PATH) != 0) {
    (void)unlink(EDGE_LOG_LEVEL_TEMP);
    return false;
  }
  set_lease(level, rank, deadline);
  lease.refresh_ms = now + 1000;
  lease.ready = true;
  return true;
}

static void refresh_log_level(void) {
  const int64_t now = edge_monotonic_ms_signed();
  if (now < 0 || !lease.ready) {
    silence_logs();
    return;
  }
  /* Local tmpfs only, at most once per second per process; no network traffic. */
  if (now >= lease.refresh_ms) {
    char level[9];
    int64_t deadline = 0;
    FILE *input = fopen(EDGE_LOG_LEVEL_PATH, "r");
    const int rank = input != NULL &&
        fscanf(input, "%8s %" SCNd64, level, &deadline) == 2 ? level_rank(level) : -1;
    if (input != NULL)
      fclose(input);
    if (rank >= 0 && deadline > now && deadline - now <= EDGE_LOG_LEASE_MS)
      set_lease(level, rank, deadline);
    else
      silence_logs();
    lease.refresh_ms = now + 1000;
  }
  /* Check on every access, including before each write, even while offline. */
  if (lease.deadline_ms <= now)
    silence_logs();
}

const char *edge_log_level(void) {
  refresh_log_level();
  return lease.level;
}

bool edge_log_enabled(const char *level) {
  refresh_log_level();
  const int rank = level_rank(level);
  /* Unrecognized record levels have always used the info threshold. */
  return rank < 4 && (rank < 0 ? 1 : rank) >= lease.threshold;
}

typedef struct {
  uint8_t platform[16], device[16];
  unsigned protocol, fault, reason;
  int64_t written_at_ms;
} local_fault_entry;
static local_fault_entry local_faults[EDGE_LOCAL_FAULT_CACHE_SIZE];
static unsigned next_local_fault;

static void hex_id(const uint8_t id[16], char output[33]) {
  edge_bytes_to_hex(id, 16U, output, 33U);
}

static bool write_local_event(const uint8_t platform_id[16],
                              const uint8_t device_id[16], unsigned protocol,
                              const char *event, unsigned value,
                              unsigned points, unsigned frames) {
  if (!edge_log_store_prepare(&edge_log_acquisition))
    return false;
  static const uint8_t unknown_id[16] = {0};
  char platform[33], device[33], line[208];
  hex_id(platform_id != NULL ? platform_id : unknown_id, platform);
  hex_id(device_id != NULL ? device_id : unknown_id, device);
  const int length = snprintf(line, sizeof(line),
      "%" PRId64 "\t%s\t%s\t%u\t%s\t%u\t%u\t%u\n",
      edge_realtime_ms(), platform, device, protocol, event, value, points, frames);
  if (length < 0 || (size_t)length >= sizeof(line))
    return false;
  return edge_log_store_append(&edge_log_acquisition, line, (size_t)length);
}

void edge_log_local_io(const uint8_t platform_id[16], const uint8_t device_id[16],
                       unsigned protocol, const char *operation, unsigned result) {
  const char *event = "io-other";
  if (operation != NULL) {
    if (strcmp(operation, "connect") == 0) event = "io-connect";
    else if (strcmp(operation, "s7-cotp") == 0) event = "io-cotp";
    else if (strcmp(operation, "s7-setup") == 0) event = "io-setup";
    else if (strcmp(operation, "handshake") == 0) event = "io-handshake";
    else if (strcmp(operation, "read") == 0) event = "io-read";
  }
  write_local_event(platform_id, device_id, protocol, event, result, 0U, 0U);
}

void edge_log_local_report(const uint8_t platform_id[16], const uint8_t device_id[16],
                           unsigned protocol, edge_local_report_result result,
                           unsigned points, unsigned frames) {
  write_local_event(platform_id, device_id, protocol,
                    result == EDGE_LOCAL_REPORT_QUEUED ? "report-queued" : "report-failed",
                    (unsigned)result, points, frames);
}

void edge_log_local_config(const uint8_t platform_id[16], const uint8_t device_id[16],
                           unsigned protocol, unsigned transport,
                           unsigned scan_ms, unsigned report_sec) {
  write_local_event(platform_id, device_id, protocol, "config-applied", scan_ms,
                    report_sec, transport);
}

void edge_log_local_fault(const uint8_t platform_id[16], const uint8_t device_id[16],
                          unsigned protocol, edge_local_fault fault, unsigned reason) {
  static const char *const events[] = {
      "invalid", "sample-incomplete", "sl651-frame", "sl651-buffer",
      "sl651-report", "worker-encode", "worker-send", "parent-decode",
      "parent-outbox", "outbox-corrupt", "outbox-send", "command-failed",
      "network-failed", "config-failed", "outbox-evicted",
      "protocol-decode", "capture-failed", "dtu-failed", "vpn-failed",
      "firmware-failed", "modem-failed", "network-config-failed"};
  if ((unsigned)fault == 0U || (unsigned)fault >= sizeof(events) / sizeof(events[0]))
    return;
  static const uint8_t unknown_id[16] = {0};
  const uint8_t *platform = platform_id != NULL ? platform_id : unknown_id;
  const uint8_t *device = device_id != NULL ? device_id : unknown_id;
  const int64_t now = edge_monotonic_ms_signed();
  if (now <= 0) {
    (void)write_local_event(platform, device, protocol, events[(unsigned)fault],
                            reason, 0U, 0U);
    return;
  }
  for (unsigned index = 0U; index < EDGE_LOCAL_FAULT_CACHE_SIZE; ++index) {
    local_fault_entry *entry = &local_faults[index];
    if (entry->written_at_ms == 0 || entry->protocol != protocol ||
        entry->fault != (unsigned)fault || entry->reason != reason ||
        memcmp(entry->platform, platform, 16U) || memcmp(entry->device, device, 16U))
      continue;
    if (now >= entry->written_at_ms &&
        now - entry->written_at_ms < EDGE_LOCAL_FAULT_REPEAT_MS)
      return;
    if (write_local_event(platform, device, protocol, events[(unsigned)fault],
                          reason, 0U, 0U))
      entry->written_at_ms = now;
    return;
  }
  if (!write_local_event(platform, device, protocol, events[(unsigned)fault],
                         reason, 0U, 0U))
    return;
  local_fault_entry *entry = &local_faults[next_local_fault++ % EDGE_LOCAL_FAULT_CACHE_SIZE];
  memcpy(entry->platform, platform, 16U);
  memcpy(entry->device, device, 16U);
  entry->protocol = protocol;
  entry->fault = (unsigned)fault;
  entry->reason = reason;
  entry->written_at_ms = now;
}
