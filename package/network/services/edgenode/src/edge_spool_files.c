#include "edge_spool_files.h"
#include "edge_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "edge_syslog.h"
#include <unistd.h>

bool spool_path(char *output, size_t capacity, const char *left, const char *right) {
    const int result = snprintf(output, capacity, "%s/%s", left, right);
    return result > 0 && (size_t)result < capacity;
}

bool spool_mkdir(const char *path) {
    if (mkdir(path, 0700) == 0)
        return true;
    struct stat info;
    return errno == EEXIST && stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

bool spool_sync_directory(const char *path) {
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

bool spool_file_open(spool_file *file, const char *directory, const char *name) {
    if (!spool_path(file->path, sizeof(file->path), directory, name) ||
        !edge_file_pid_path(file->temporary, sizeof(file->temporary), file->path))
        return false;
    file->directory = directory;
    file->fd = open(file->temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    return file->fd >= 0;
}

bool spool_file_write(spool_file *file, const uint8_t *data, size_t size) {
    return edge_write_all(file->fd, data, size);
}

bool spool_file_seal(spool_file *file) {
    const bool sealed = edge_file_seal(file->fd, true);
    file->fd = -1;
    return sealed;
}

void spool_file_discard(spool_file *file) {
    if (file->fd >= 0)
        close(file->fd);
    unlink(file->temporary);
}

bool spool_file_publish(const spool_file *file) {
    /* Keep the previous inode until the rename is durable. A failed directory
     * fsync must not leave a rejected checkpoint visible on restart. */
    char previous[sizeof(file->path) + sizeof(".previous")];
    snprintf(previous, sizeof(previous), "%s.previous", file->path);
    bool replacing = false;
    if (access(file->path, F_OK) == 0) {
        if ((unlink(previous) != 0 && errno != ENOENT) || link(file->path, previous) != 0) {
            unlink(file->temporary);
            return false;
        }
        replacing = true;
    } else if (errno != ENOENT) {
        unlink(file->temporary);
        return false;
    }
    if (!edge_file_publish(file->path, file->temporary, true)) {
        if (replacing)
            unlink(previous);
        return false;
    }
    if (!spool_sync_directory(file->directory)) {
        if ((replacing ? rename(previous, file->path) : unlink(file->path)) != 0)
            edge_syslog(LOG_ERR, "cannot restore spool file %s", file->path);
        spool_sync_directory(file->directory);
        return false;
    }
    if (replacing)
        unlink(previous);
    return true;
}

static spool_read_result file_size(const char *path, size_t maximum, size_t *size) {
    struct stat info;
    if (lstat(path, &info) != 0) {
        if (errno == ENOENT) return SPOOL_READ_MISSING;
        return errno == ENOTDIR ? SPOOL_READ_INVALID : SPOOL_READ_RETRY;
    }
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || (uint64_t)info.st_size > maximum)
        return SPOOL_READ_INVALID;
    *size = (size_t)info.st_size;
    return SPOOL_READ_OK;
}

static bool read_into(const char *path, uint8_t *data, size_t size) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    size_t offset = 0U;
    while (offset < size) {
        const ssize_t count = read(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) break;
        offset += (size_t)count;
    }
    close(fd);
    return offset == size;
}

spool_read_result spool_read_bounded(const char *path, uint8_t *data, size_t maximum, size_t *size) {
    size_t length;
    *size = 0;
    const spool_read_result result = file_size(path, maximum, &length);
    if (result != SPOOL_READ_OK)
        return result;
    if (!read_into(path, data, length))
        return SPOOL_READ_RETRY;
    *size = length;
    return SPOOL_READ_OK;
}

uint8_t *spool_read_file(const char *path, size_t maximum, size_t *size, bool *invalid) {
    size_t length;
    *size = 0;
    const spool_read_result result = file_size(path, maximum, &length);
    if (invalid)
        *invalid = result == SPOOL_READ_INVALID;
    if (result != SPOOL_READ_OK)
        return NULL;
    uint8_t *data = malloc(length);
    if (!data || !read_into(path, data, length)) {
        free(data);
        return NULL;
    }
    *size = length;
    return data;
}

bool spool_remove_tree(const char *path) {
    /* A damaged snapshot root is not necessarily a directory. Treat it
     * exactly like a child, including never following a symbolic link. */
    struct stat info;
    if (lstat(path, &info))
        return errno == ENOENT;
    if (!S_ISDIR(info.st_mode))
        return unlink(path) == 0;
    DIR *directory = opendir(path);
    if (directory == NULL)
        return false;
    bool ok = true;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[256];
        if (!spool_path(child, sizeof(child), path, entry->d_name) || !spool_remove_tree(child))
            ok = false;
    }
    closedir(directory);
    return rmdir(path) == 0 && ok;
}
