#include "edge_spool_files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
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
    if (!spool_path(file->path, sizeof(file->path), directory, name))
        return false;
    const int n = snprintf(file->temporary, sizeof(file->temporary), "%s.tmp.%ld",
                           file->path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(file->temporary))
        return false;
    file->directory = directory;
    file->fd = open(file->temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    return file->fd >= 0;
}

bool spool_file_write(spool_file *file, const uint8_t *data, size_t size) {
    while (size != 0U) {
        const ssize_t count = write(file->fd, data, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        data += count;
        size -= (size_t)count;
    }
    return true;
}

bool spool_file_seal(spool_file *file) {
    const bool synced = fsync(file->fd) == 0;
    const bool closed = close(file->fd) == 0;
    file->fd = -1;
    return synced && closed;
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
    }
    if (rename(file->temporary, file->path) != 0) {
        if (replacing)
            unlink(previous);
        unlink(file->temporary);
        return false;
    }
    if (!spool_sync_directory(file->directory)) {
        if ((replacing ? rename(previous, file->path) : unlink(file->path)) != 0)
            syslog(LOG_ERR, "cannot restore spool file %s", file->path);
        spool_sync_directory(file->directory);
        return false;
    }
    if (replacing)
        unlink(previous);
    return true;
}

uint8_t *spool_read_file(const char *path, size_t maximum, size_t *size) {
    *size = 0U;
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        (uint64_t)info.st_size > maximum)
        return NULL;
    uint8_t *data = malloc((size_t)info.st_size);
    if (data == NULL)
        return NULL;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        free(data);
        return NULL;
    }
    size_t offset = 0U;
    while (offset < (size_t)info.st_size) {
        const ssize_t count = read(fd, data + offset, (size_t)info.st_size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            close(fd);
            free(data);
            return NULL;
        }
        offset += (size_t)count;
    }
    close(fd);
    *size = offset;
    return data;
}

bool spool_remove_tree(const char *path) {
    DIR *directory = opendir(path);
    if (directory == NULL)
        return errno == ENOENT;
    bool ok = true;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[256];
        struct stat info;
        if (!spool_path(child, sizeof(child), path, entry->d_name) || lstat(child, &info) != 0) {
            ok = false;
            continue;
        }
        if (S_ISDIR(info.st_mode))
            ok = spool_remove_tree(child) && ok;
        else
            ok = unlink(child) == 0 && ok;
    }
    closedir(directory);
    return rmdir(path) == 0 && ok;
}
