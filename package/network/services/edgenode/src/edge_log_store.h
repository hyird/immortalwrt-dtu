#pragma once

#include <stdbool.h>
#include <stddef.h>

#define EDGE_LOG_MAX_FILE_BYTES (256U * 1024U)

typedef struct {
  const char *path, *lock_path;
  unsigned max_files;
  enum { EDGE_LOG_PRUNE_OLDEST, EDGE_LOG_SKIP_WRITE } low_space;
  bool check_rotation_source;
} edge_log_store;

extern const edge_log_store edge_log_current;
extern const edge_log_store edge_log_acquisition;

void edge_log_store_init(void);
bool edge_log_store_prepare(const edge_log_store *store);
bool edge_log_store_append(const edge_log_store *store, const char *line, size_t length);

/* Readers hold the shared lock across all generations, newest first. */
int edge_log_store_lock(const edge_log_store *store, int operation);
void edge_log_store_path(const edge_log_store *store, unsigned index, char *path, size_t size);
