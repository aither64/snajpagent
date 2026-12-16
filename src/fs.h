/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAJPAGENT_FS_H
#define SNAJPAGENT_FS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <limits.h>

#include "base.h"

#if defined(__OpenBSD__) || defined(__NetBSD__)
#include <fcntl.h>
#endif

#if (defined(__FreeBSD__) && __FreeBSD__ < 8) ||                                                   \
    ((defined(__OpenBSD__) || defined(__NetBSD__)) && !defined(AT_FDCWD))
#define SNAG_LEGACY_BSD_AT 1
#include <fcntl.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#ifdef _WIN32
#define SNAG_NAME_MAX_BYTES (255u * 4u)
#else
#define SNAG_NAME_MAX_BYTES NAME_MAX
#endif
#ifdef _WIN32
typedef struct {
    uint64_t st_dev, st_ino, st_nlink, st_rdev;
    int64_t st_size, st_mtime;
    unsigned int st_mode, mtime_nsec;
} snag_file_info;

#ifndef S_IFLNK
#define S_IFLNK 0120000
#define S_ISLNK(mode) (((mode) & S_IFMT) == S_IFLNK)
#endif
#else
typedef struct stat snag_file_info;
#endif

int snag_fstat(int fd, snag_file_info *out);
/* Compare identity, size, mode and available write/change stamps, ignoring
 * access time. This supplements the caller's locking and content validation. */
bool snag_file_unchanged(const snag_file_info *before, const snag_file_info *after);
int snag_stat(const char *path, snag_file_info *out);
/* 0 usable directory, positive errno unavailable, -1 probe infrastructure error.
 * POSIX metadata probes are killed and reaped after one second. */
int snag_cwd_probe(const char *path);
int snag_lstat(const char *path, snag_file_info *out);
int snag_lstat_at(int dirfd, const char *path, snag_file_info *out);
int snag_unlink_at(int dirfd, const char *path, bool directory);
int snag_rename_at(int from_dir, const char *from, int to_dir, const char *to);
int snag_link_at(int from_dir, const char *from, int to_dir, const char *to);
/* Exclusively create an ordinary output file using native default permissions. */
int snag_create_output_at(int dirfd, const char *path);
int snag_open_read(const char *path, bool directory);
/* No symlinks at any path component; only regular files and directories. */
int snag_open_inspect_at(int parent, const char *name);
int snag_open_inspect_path(const char *cwd, const char *path);
/* Same no-symlink traversal, with ownership and permission queries enabled. */
int snag_open_inspect_security_path(const char *cwd, const char *path);
int snag_open_secret_file(const char *path);
int snag_dup_read(int fd);
int snag_open_read_at(int dirfd, const char *path, bool directory);
/* Also permit querying native ownership/permissions; callers decide privacy. */
int snag_open_read_security_at(int dirfd, const char *path, bool directory);
/* Exclusive-create a new journal, or append to an existing private journal. */
int snag_open_private_append_at(int dirfd, const char *path, bool create);
/* Preserve contents; tighten only the current effective owner's history file. */
int snag_open_history(const char *path);
/* Exclusive whole-file lock, released by close. Busy nonblocking locks use EAGAIN. */
int snag_lock_file(int fd, bool wait);
int64_t snag_seek(int fd, int64_t offset, int whence);
int snag_truncate(int fd, int64_t size);
ssize_t snag_pread(int fd, void *buffer, size_t size, int64_t offset);
struct snag_directory_lock {
    int fd; /* Initialize to -1; the caller retains descriptor ownership. */
#ifdef _WIN32
    void *mutex;
#endif
};
int snag_directory_lock_acquire(int fd, struct snag_directory_lock *lock);
int snag_directory_lock_release(struct snag_directory_lock *lock);
void snag_path_slashes(char *path);

/* Initialize to zero before capture; release after the replacement finishes. */
struct snag_permissions {
#ifdef _WIN32
    void *native;
    bool readonly;
#else
    mode_t mode;
#endif
};
int snag_permissions_capture(int fd, struct snag_permissions *out);
int snag_permissions_apply(int fd, const struct snag_permissions *permissions);
/* Returns 1 for equal, 0 for changed, -1 for an inspection error. */
int snag_permissions_match(int fd, const struct snag_permissions *permissions);
void snag_permissions_free(struct snag_permissions *permissions);

struct snag_directory;
/* Open takes ownership on success; fd remains usable until stream close. */
struct snag_directory *snag_directory_open(int fd);
/* Borrowed UTF-8 name; NULL with errno=0 means EOF, otherwise an error. */
const char *snag_directory_next(struct snag_directory *dir);
int snag_directory_close(struct snag_directory *dir);

#endif
