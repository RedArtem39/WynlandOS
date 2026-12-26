/*
 * WynlandOS - Virtual Filesystem (VFS) Header
 *
 * The API surface the rest of the kernel programs against. Since the
 * ext2 migration this header is filesystem-neutral: the implementation
 * lives in drivers/fs/ext2.c (root filesystem) and drivers/fs/mbr.c
 * (partition discovery). The previous FAT32 implementation is kept
 * dormant as drivers/fs/vfs.c.dormant.
 */
#pragma once

#include <wynland/types.h>

#define MAX_FILENAME 256
#include <wynland/path.h>          /* MAX_PATH, PATH_BUF */

/* Open flags */
#define VFS_O_READ    0x01
#define VFS_O_WRITE   0x02
#define VFS_O_CREATE  0x04
#define VFS_O_APPEND  0x08
#define VFS_O_TRUNC   0x10
#define VFS_O_EXCL    0x20   /* with CREATE: only a file made now */
/* set by vfs_open_flags(): the file's inode is pinned while this VfsFile
   (and every copy kfile_get() made of it) is open, so an unlinked file
   stays readable and writable through its fds, as on Linux */
#define VFS_F_PINNED  0x80000000u
#define VFS_F_CREATED 0x02000000u  /* vfs_open_flags() made the file (for its caller, who clears it) */
#define VFS_F_TEARDOWN 0x00800000u /* closed by its process's end: a GPU client's own end is left for later */
#define VFS_F_REUSE   0x01000000u  /* a UDP socket: SO_REUSEADDR (its port may be shared) */
#define VFS_F_ROMNT   0x40000000u  /* opened on a read-only mount: no changes through it */
#define VFS_F_NBFLIGHT 0x20000000u /* an SCM_RIGHTS copy whose sender had O_NONBLOCK (cleared once installed) */
/* the sender's access mode (O_RDONLY 0, O_WRONLY 1, O_RDWR 2) + 1, in
   flight the same way: a read-only shared-memory fd stays read-only
   (Chromium's child processes check it with F_GETFL) */
#define VFS_F_ACCFLIGHT_SHIFT 26
#define VFS_F_ACCFLIGHT 0x0C000000u

/* Seek whence */
#define VFS_SEEK_SET  0
#define VFS_SEEK_CUR  1
#define VFS_SEEK_END  2

/* Device sentinels carried in VfsNode.first_cluster for synthetic
   nodes. Real files carry their ext2 inode number in this field; inode
   counts can never approach the sentinel range. kernel/syscall.c checks
   these directly in ~40 places -- do not renumber. */
#define DEV_FB0       0xFFFFFFF0
#define DEV_MICE      0xFFFFFFF1
#define DEV_TTY       0xFFFFFFF2
#define DEV_KBD       0xFFFFFFF3
#define DEV_NULL      0xFFFFFFFE
#define DEV_URANDOM   0xFFFFFFF8
#define DEV_ZERO      0xFFFFFFED
#define DEV_HW        0xFFFFFFAF   /* /dev/wynhw: raw PCI, BARs, DMA for user-space drivers (kernel/hwdev.c) */

typedef struct {
    char name[MAX_FILENAME];
    uint64_t size;
    bool is_dir;
    uint32_t first_cluster; /* real file: ext2 inode number; devices: DEV_* sentinel */
    bool readonly;          /* true iff no write bit at all in the ext2 mode */
    uint16_t mode;          /* ext2 i_mode & 07777 -- real permission bits */
    uint32_t uid;           /* ext2 i_uid -- real ownership */
    uint32_t gid;           /* ext2 i_gid */
    uint32_t mtime;         /* ext2 i_mtime (unix seconds) */
} VfsNode;

/* A file position shared by the fds of one open file (fork, dup, spawn
   inherit it -- one process's write moves the others' position, as on
   Linux). Regular ext2 files only; NULL until first shared. */
typedef struct VfsPos { uint32_t refs; uint64_t pos; } VfsPos;

/* the biggest file: what an inode's block pointers reach with 4 KB blocks */
#define VFS_MAX_FILE (4ULL << 40)

typedef struct {
    VfsNode  node;
    uint64_t offset;
    uint32_t current_cluster;        /* unused under ext2 (kept: ABI + syscall.c sentinels) */
    uint32_t current_cluster_offset; /* unused under ext2 */
    uint32_t flags;                  /* VFS_O_* flags */
    uint32_t dir_entry_sector;       /* unused under ext2 */
    uint32_t dir_entry_offset;       /* unused under ext2 */
    bool     dirty;
    struct KStr *path;               /* what it was opened as (readlink /proc/self/fd/N), or
                                        NULL; the wrapper holds a reference */
    VfsPos  *pos;                    /* shared position (regular files), or NULL */
    /* system calls working on this wrapper now (kernel/syscall.c
       fd_hold()), under the fd tables' lock. A close() meanwhile only
       marks it `closed`: the last of them closes it. */
    uint32_t users;
    bool     closed;
    bool     epolled;                /* in some epoll set (kernel/syscall.c epoll_forget()) */
} VfsFile;

/* File statistics */
typedef struct {
    char     name[MAX_FILENAME];
    uint64_t size;
    bool     is_dir;
    uint32_t first_cluster; /* consumers pass this on as st_ino */
    uint16_t create_time;   /* FAT-era fields, zeroed under ext2 */
    uint16_t create_date;
    uint16_t write_time;
    uint16_t write_date;
    uint8_t  attr;          /* low byte of the ext2 mode */
    uint16_t mode;          /* ext2 i_mode & 07777 */
    uint32_t uid;           /* ext2 i_uid */
    uint32_t gid;           /* ext2 i_gid */
    uint32_t mtime, atime, ctime; /* unix seconds */
    bool     is_link;       /* vfs_lstat(): the path names a symlink */
    bool     is_sock;       /* an AF_UNIX socket's name */
    bool     is_chr;        /* a character device node (/dev/null & co. on the disk) */
    uint32_t rdev;          /* its device number: major << 8 | minor */
    uint16_t nlink;         /* ext2 i_links_count */
} VfsStat;

/* ---- Core VFS API ---- */
bool vfs_init(void);

/* File operations */
VfsFile *vfs_open(const char *path);
VfsFile *vfs_open_flags(const char *path, uint32_t flags);
int      vfs_read(VfsFile *file, void *buf, uint32_t size);
int      vfs_write(VfsFile *file, const void *buf, uint32_t size);
void     vfs_close(VfsFile *file);
int      vfs_seek(VfsFile *file, int64_t offset, int whence);
uint64_t vfs_tell(VfsFile *file);

/* Directory operations */
bool vfs_readdir(const char *path, void (*callback)(VfsNode *node));
bool vfs_name_in_dir(uint32_t dir_inum, uint32_t child, char *name, uint32_t cap);
bool vfs_dir_path(uint32_t inum, char *out, uint32_t cap);
bool vfs_mkdir(const char *path);
int  vfs_getdents(VfsFile *file, void *dirp, uint32_t count); /* linux_dirent64 */

/* File management */
bool vfs_create(const char *path);
int vfs_delete(const char *path);        /* 0 or -errno */
int vfs_rename(const char *oldpath, const char *newpath, uint32_t flags);   /* 0 or -errno; flags: renameat2()'s */
bool vfs_fstat(const VfsFile *file, VfsStat *out);
bool vfs_stat(const char *path, VfsStat *out);
/* the last component not followed (lstat): is_link tells a symlink */
bool vfs_lstat(const char *path, VfsStat *out);
/* a symlink's target: its length, -1 no such path, -2 not a symlink */
int  vfs_readlink(const char *path, char *buf, uint32_t cap);
bool vfs_symlink(const char *target, const char *linkpath);
bool vfs_mksock(const char *path);
/* a hard link: 0, or -errno */
int  vfs_link(const char *oldpath, const char *newpath);
/* chown: uid/gid (uint32_t)-1 = unchanged; 0 or -errno */
int  vfs_chown(const char *path, uint32_t uid, uint32_t gid, bool nofollow);
int  vfs_fchown(VfsFile *file, uint32_t uid, uint32_t gid);
/* the owner/group/other permission bits of an inode as the caller sees them */
uint32_t vfs_perm_for(uint32_t i_uid, uint32_t i_gid, uint32_t i_mode);
void vfs_statfs(uint64_t *bsize, uint64_t *blocks, uint64_t *bfree, uint64_t *files, uint64_t *ffree);
int  vfs_utimes(const char *path, uint32_t atime, uint32_t mtime, bool nofollow);
int  vfs_futimes(VfsFile *file, uint32_t atime, uint32_t mtime);
/* absolute path of a directory inode (drivers/fs/ext2.c) */
bool vfs_dir_path(uint32_t inum, char *out, uint32_t cap);
bool vfs_set_readonly(const char *path); /* clears all write bits in i_mode */
bool vfs_chmod(const char *path, uint32_t mode); /* owner or root */
int  vfs_fchmod(VfsFile *file, uint32_t mode);
/* the mode of a node just made (open O_CREAT, mkdir): the same, told to no one (inotify) */
bool vfs_chmod_new(const char *path, uint32_t mode);
int  vfs_fchmod_new(VfsFile *file, uint32_t mode);
int  vfs_ftruncate(VfsFile *file, uint64_t len);  /* 0 ok, -1 error */   /* same, an open file: -1 not ext2, 0 EPERM, 1 ok */
bool vfs_may_access(const char *path, uint32_t want); /* 4 r, 2 w, 1 x; root always */

/* ---- ext2 mount diagnostics (shell disk_dump etc.) ---- */
uint32_t ext2_fs_block_size(void);
uint32_t ext2_fs_groups(void);
uint32_t ext2_fs_inodes_count(void);
uint32_t ext2_fs_blocks_count(void);
uint32_t ext2_fs_free_blocks(void);
uint32_t ext2_fs_free_inodes(void);
uint32_t ext2_fs_root_lba(void);
uint32_t ext2_fs_root_sectors(void);
