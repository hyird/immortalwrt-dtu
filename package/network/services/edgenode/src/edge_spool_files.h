#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool spool_path(char *output, size_t capacity, const char *left, const char *right);
bool spool_mkdir(const char *path);
bool spool_sync_directory(const char *path);
bool spool_remove_tree(const char *path);
/* On failure, invalid distinguishes a known bad file from a failed read. */
uint8_t *spool_read_file(const char *path, size_t maximum, size_t *size, bool *invalid);
typedef enum {
    SPOOL_READ_OK,
    SPOOL_READ_MISSING,
    SPOOL_READ_INVALID,
    SPOOL_READ_RETRY,
} spool_read_result;

spool_read_result spool_read_bounded(const char *path, uint8_t *data, size_t maximum, size_t *size);

/* The directory must outlive the temporary file. Publish consumes a sealed
 * file; discard also accepts a file still open after an interrupted write. */
typedef struct {
    const char *directory;
    char path[256];
    char temporary[288];
    int fd;
} spool_file;

bool spool_file_open(spool_file *file, const char *directory, const char *name);
bool spool_file_write(spool_file *file, const uint8_t *data, size_t size);
bool spool_file_seal(spool_file *file);
bool spool_file_publish(const spool_file *file);
void spool_file_discard(spool_file *file);
