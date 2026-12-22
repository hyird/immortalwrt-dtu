#include "edge_log_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "edge_paths.h"

#define EDGE_LOG_DIR EDGE_LOG_ROOT "/logs"
#define EDGE_LOG_FREE_PERCENT 20U

const edge_log_store edge_log_current = {
    .path = EDGE_LOG_DIR "/current.log",
    .lock_path = EDGE_LOG_DIR "/current.lock",
    .max_files = 16U,
    .low_space = EDGE_LOG_PRUNE_OLDEST,
    .check_rotation_source = true,
};

const edge_log_store edge_log_acquisition = {
    .path = EDGE_LOG_DIR "/acquisition.log",
    .lock_path = EDGE_LOG_DIR "/acquisition.lock",
    .max_files = 4U,
    .low_space = EDGE_LOG_SKIP_WRITE,
};

void edge_log_store_path(const edge_log_store *store, unsigned index, char *path, size_t size) {
  if (index == 0U)
    snprintf(path, size, "%s", store->path);
  else
    snprintf(path, size, "%s.%u", store->path, index);
}

static bool tmpfs_has_reserve(void) {
  struct statvfs fs;
  if (statvfs(EDGE_LOG_SPACE_PATH, &fs) != 0 || fs.f_blocks == 0U)
    return true;
  const unsigned long long available =
      (unsigned long long)fs.f_bavail * (unsigned long long)fs.f_frsize;
  const unsigned long long total =
      (unsigned long long)fs.f_blocks * (unsigned long long)fs.f_frsize;
  return available * 100ULL >= total * EDGE_LOG_FREE_PERCENT;
}

static bool ensure_directory(const char *path) {
  return mkdir(path, 0700) == 0 || errno == EEXIST;
}

bool edge_log_store_prepare(const edge_log_store *store) {
  return ensure_directory(EDGE_LOG_ROOT) && ensure_directory(EDGE_LOG_DIR) &&
         (store->low_space != EDGE_LOG_SKIP_WRITE || tmpfs_has_reserve());
}

static bool remove_oldest_log(const edge_log_store *store) {
  for (unsigned index = store->max_files - 1U; index > 0U; --index) {
    char path[128];
    edge_log_store_path(store, index, path, sizeof(path));
    if (access(path, F_OK) == 0) {
      (void)unlink(path);
      return true;
    }
  }
  if (access(store->path, F_OK) == 0) {
    FILE *output = fopen(store->path, "w");
    if (output != NULL) {
      fclose(output);
      return true;
    }
  }
  return false;
}

static void enforce_space_reserve(const edge_log_store *store) {
  if (store->low_space != EDGE_LOG_PRUNE_OLDEST)
    return;
  for (unsigned attempt = 0U; attempt < store->max_files + 1U; ++attempt)
    if (tmpfs_has_reserve() || !remove_oldest_log(store))
      break;
}

void edge_log_store_init(void) {
  if (edge_log_store_prepare(&edge_log_current))
    enforce_space_reserve(&edge_log_current);
}

static void rotate_logs(const edge_log_store *store) {
  char first[128], second[128];
  char *to = first, *from = second;
  edge_log_store_path(store, store->max_files - 1U, to, sizeof(first));
  (void)unlink(to);
  for (unsigned index = store->max_files - 1U; index > 0U; --index) {
    const char *source = store->path;
    if (index > 1U) {
      edge_log_store_path(store, index - 1U, from, sizeof(second));
      source = from;
    }
    if (!store->check_rotation_source || access(source, F_OK) == 0)
      (void)rename(source, to);
    char *swap = to;
    to = from;
    from = swap;
  }
}

int edge_log_store_lock(const edge_log_store *store, int operation) {
  const int lock = open(store->lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  /* A stopped writer must never stall the watchdog or platform sessions. */
  if (lock >= 0 && flock(lock, operation | LOCK_NB) != 0) {
    (void)close(lock);
    return -1;
  }
  return lock;
}

/* The main process and forked worker share each journal. Hold its lock across
 * both rotation checks and the single write that keeps a record intact. */
bool edge_log_store_append(const edge_log_store *store, const char *line, size_t length) {
  const int lock = edge_log_store_lock(store, LOCK_EX);
  if (lock < 0)
    return false;
  struct stat info;
  if (stat(store->path, &info) == 0 && (unsigned long)info.st_size >= EDGE_LOG_MAX_FILE_BYTES)
    rotate_logs(store);
  enforce_space_reserve(store);
  const int fd = open(store->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
  bool written = false;
  if (fd >= 0) {
    (void)fchmod(fd, 0600);
    written = write(fd, line, length) == (ssize_t)length;
    const bool needs_rotate = fstat(fd, &info) == 0 &&
                              (unsigned long)info.st_size >= EDGE_LOG_MAX_FILE_BYTES;
    (void)close(fd);
    if (needs_rotate) {
      rotate_logs(store);
      enforce_space_reserve(store);
    }
  }
  (void)close(lock);
  return written;
}
