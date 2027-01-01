/*
 * WynlandOS - device files of loaded modules (kernel/moddev.c)
 *
 * A module (kernel/module.c) gives a path and a device number, and the
 * functions behind it; open(), ioctl(), poll(), mmap(), close(), fork() and
 * passing over a socket work on it as on any file. Text files in /proc too.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/waitqueue.h>
#include <wynland/vfs.h>

#define DEV_MODULE 0xFFFFFFAEu   /* VfsNode.first_cluster; VfsFile.current_cluster: the open file's number */

typedef struct ModDevOps {
    /* *file: the open file's own; 0 or -errno */
    int64_t (*open)(void *dev, void **file);
    /* the last fd is gone. can_sleep false: the process is ending, or a
       driver let go of it with its locks held -- not here and now then */
    void (*release)(void *file, bool can_sleep);
    int64_t (*ioctl)(void *file, uint32_t request, uint64_t arg);
    /* POLLIN.. now; *wq: what wakes the caller up otherwise */
    uint32_t (*poll)(void *file, WaitQueue **wq);
    /* the page table entries of `pages` pages from `offset` on: address,
       PAGE_WRITE, the cache's bits -- and PAGE_SHARED_REF with a reference
       taken, for a frame that counts them. Before the address space's lock
       is taken. 0 or -errno (then nothing is held) */
    int64_t (*mmap)(void *file, uint64_t offset, uint64_t pages, uint32_t prot, uint64_t *pte);
    /* the bytes read or -errno; waits itself unless nonblock */
    int64_t (*read)(void *file, uint64_t ubuf, uint64_t len, bool nonblock);
} ModDevOps;

/* rdev: major << 8 | minor. false: no room */
bool moddev_add(const char *path, uint32_t rdev, const ModDevOps *ops, void *dev);
bool moddev_text(const char *path, int (*text)(char *out, size_t cap));
/* a file of these ops without a path (a shared buffer, a fence), as a number
   of the calling process; size: what lseek() to its end says. The number, or
   -errno (then `file` is still the caller's) */
int moddev_fd(const ModDevOps *ops, const char *name, void *file, uint64_t size, bool cloexec);

/* ---- for the rest of the kernel ---- */
bool moddev_is_text(const char *path);
bool moddev_path(const char *path, uint32_t *rdev);          /* a device's */
VfsFile *moddev_open(const char *path, uint32_t flags, int64_t *err);
int  moddev_read_text(const char *path, char *out, size_t cap);   /* its length, -1: no such file */
void moddev_get(uint32_t no);
void moddev_put(uint32_t no, bool can_sleep);
int64_t  moddev_ioctl(uint32_t no, uint32_t request, uint64_t arg);
uint32_t moddev_poll(uint32_t no, WaitQueue **wq);
int64_t  moddev_read(uint32_t no, uint64_t ubuf, uint64_t len, bool nonblock);
uint32_t moddev_rdev(uint32_t no);
/* entries for mmap(), kfree() them; NULL: *err */
uint64_t *moddev_mmap(uint32_t no, uint64_t offset, uint64_t pages, uint32_t prot, int64_t *err);
void moddev_unpin(uint64_t *pte, uint64_t pages);            /* mapped after all not */
/* f is one of these ops' files: its own, else NULL */
void *moddev_file(const VfsFile *f, const ModDevOps *ops);
