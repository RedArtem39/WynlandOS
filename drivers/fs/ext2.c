/*
 * WynlandOS - ext2 filesystem driver (the root filesystem)
 *
 * Replaces FAT32 as what actually implements the VFS API surface
 * declared in <wynland/vfs.h>. Every kernel/syscall.c and kernel/main.c
 * call site stays untouched: same function names, same signatures --
 * only the implementation underneath changed.
 *
 * What this implements (real, spec-conformant ext2, verified against
 * images produced by the host's own mke2fs/debugfs/e2fsck):
 *   - superblock + block group descriptor table, multiple block groups
 *   - block/inode bitmaps with linear first-free allocation
 *   - inode read/write, direct + single-indirect + double-indirect
 *     block pointers (triple-indirect deliberately deferred: files
 *     >~4GB are far beyond anything this OS stores)
 *   - real directory entries (inode/rec_len/name_len/file_type/name),
 *     space-reusing insertion matching real ext2 conventions
 *   - fast symlinks (target stored inline in i_block[] when short,
 *     exactly what real mke2fs-created filesystems do)
 *   - real ownership: VfsNode.mode/.uid populated straight from the
 *     on-disk i_mode/i_uid; new files stamped with the creating
 *     process's uid
 *
 * Device files (/dev/fb0, /dev/tty, ...) piggyback on VfsNode.first_cluster
 * via sentinel values 0xFFFFFFF0+, exactly as the previous FAT32 driver
 * did -- those sentinels are checked directly in ~40 places across
 * kernel/syscall.c and remain collision-free against real inode numbers
 * by construction (a multi-GB volume has nowhere near 2^32-16 inodes).
 *
 * On-disk struct layouts were byte-verified against real mke2fs output
 * before being relied upon; _Static_asserts below make any future
 * packing mistake fail the build instead of silently misreading disk.
 */

#include <wynland/sandbox.h>
#include <wynland/virtio_gpu.h>
#include <wynland/virtgpu_drm.h>
#include <wynland/vfs.h>
#include <wynland/moddev.h>
#include <wynland/inotify.h>
#include <wynland/ahci.h>
#include <wynland/nvme.h>
#include <wynland/usb.h>
#include <wynland/heap.h>
#include <wynland/vma.h>
#include <wynland/types.h>
#include <wynland/boot_info.h>
#include <wynland/mbr.h>
#include <wynland/rtc.h>
#include <wynland/sched.h>
#include <wynland/process.h>

extern void serial_write_string(const char *str);
extern void serial_write_char(char c);

/* ---- the filesystem's locks -----------------------------------------------
   They sleep and nest; outermost first:
     g_fs_lock  the tree of names. Shared (FS_SHARED()): walking paths, stat,
                reading directories, reading and WRITING files. Exclusively
                (FS_GUARD()): what changes names, owners, modes, lengths, or
                frees blocks -- it is alone, and needs none of the next ones.
     g_ino[]    one file's contents and inode, by its number: shared to read,
                exclusively to write. Only with g_fs_lock held, never two.
     g_alloc    the bitmaps and the free counts.
     g_bc_fill[], g_flight: the block cache (below); a spinlock per slot for
                the bytes themselves.
     the disk's own (drivers/fs/ahci.c).
   It was one mutex for everything: a program writing kept all others from
   opening, looking up and reading whatever it was. */
#include <wynland/kmutex.h>
#include <wynland/krwlock.h>
#include <wynland/smp.h>
KRwLock g_fs_lock = KRWLOCK_INIT("filesystem");
static inline int fs_guard_begin(void) { krw_lock(&g_fs_lock); return 0; }
static inline void fs_guard_end(int *x) { (void)x; krw_unlock(&g_fs_lock); }
#define FS_GUARD() int _fs_guard __attribute__((cleanup(fs_guard_end), unused)) = fs_guard_begin()
static inline int fs_shared_begin(void) { krw_lock_shared(&g_fs_lock); return 0; }
static inline void fs_shared_end(int *x) { (void)x; krw_unlock_shared(&g_fs_lock); }
#define FS_SHARED() int _fs_guard __attribute__((cleanup(fs_shared_end), unused)) = fs_shared_begin()

#define INO_LOCKS 256
static KRwLock g_ino[INO_LOCKS] = { [0 ... INO_LOCKS - 1] = KRWLOCK_INIT("file") };
static inline KRwLock *ino_lock(uint32_t inum) { return &g_ino[(inum * 2654435761u >> 16) % INO_LOCKS]; }
static inline KRwLock *ino_shared_begin(uint32_t inum) { KRwLock *l = ino_lock(inum); krw_lock_shared(l); return l; }
static inline void ino_shared_end(KRwLock **l) { krw_unlock_shared(*l); }
static inline KRwLock *ino_excl_begin(uint32_t inum) { KRwLock *l = ino_lock(inum); krw_lock(l); return l; }
static inline void ino_excl_end(KRwLock **l) { krw_unlock(*l); }
#define INO_SHARED(i) KRwLock *_ino __attribute__((cleanup(ino_shared_end), unused)) = ino_shared_begin(i)
#define INO_EXCL(i) KRwLock *_ino __attribute__((cleanup(ino_excl_end), unused)) = ino_excl_begin(i)

static KMutex g_alloc = KMUTEX_INIT("ext2 bitmaps");
static inline int alloc_begin(void) { kmutex_lock(&g_alloc); return 0; }
static inline void alloc_end(int *x) { (void)x; kmutex_unlock(&g_alloc); }
#define ALLOC_GUARD() int _al __attribute__((cleanup(alloc_end), unused)) = alloc_begin()

/* A page fault on a file: what it reads and puts into the page cache is one
   step for the file's writers (kernel/vma.c) */
void ext2_hold_data(uint32_t inum) { krw_lock_shared(&g_fs_lock); krw_lock_shared(ino_lock(inum)); }
void ext2_drop_data(uint32_t inum) { krw_unlock_shared(ino_lock(inum)); krw_unlock_shared(&g_fs_lock); }

extern void uint_to_str(uint64_t val, char *buf);
extern void uint_to_hex(uint64_t val, char *buf);
extern int sata_port_num;

/* ============================================================
 * On-disk structures
 * ============================================================ */

#define EXT2_MAGIC 0xEF53

#define EXT2_ROOT_INO 2

/* superblock feature bits */
#define EXT2_FEAT_COMPAT_RESIZE_INODE 0x0010
#define EXT2_FEAT_INCOMPAT_FILETYPE   0x0002
#define EXT2_FEAT_ROCOMPAT_SPARSE_SUPER 0x0001
#define EXT2_FEAT_ROCOMPAT_LARGE_FILE   0x0002

/* what this driver accepts (mke2fs -t ext2 defaults, confirmed via
   dumpe2fs: {filetype, sparse_super, large_file}) */
#define EXT2_INCOMPAT_SUPPORTED   (EXT2_FEAT_INCOMPAT_FILETYPE)
#define EXT2_ROCOMPAT_SUPPORTED   (EXT2_FEAT_ROCOMPAT_SPARSE_SUPER | \
                                   EXT2_FEAT_ROCOMPAT_LARGE_FILE)
#define EXT2_COMPAT_IGNORED       (~0u)

/* i_mode file-type nibble */
#define EXT2_S_IFMT   0xF000
#define EXT2_S_IFREG  0x8000
#define EXT2_S_IFDIR  0x4000
#define EXT2_S_IFLNK  0xA000
#define EXT2_S_IFSOCK 0xC000
#define EXT2_FT_SOCK  6

/* directory entry file_type byte (FILETYPE feature) */
#define EXT2_FT_UNKNOWN 0
#define EXT2_FT_REG     1
#define EXT2_FT_DIR     2
#define EXT2_FT_LNK     7

/* linux_dirent64 d_type values */
#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8
#define DT_LNK     10

typedef struct {
    uint32_t s_inodes_count;        /* 0 */
    uint32_t s_blocks_count;        /* 4 */
    uint32_t s_r_blocks_count;      /* 8 */
    uint32_t s_free_blocks_count;   /* 12 */
    uint32_t s_free_inodes_count;   /* 16 */
    uint32_t s_first_data_block;    /* 20 */
    uint32_t s_log_block_size;      /* 24: blocksize = 1024 << this */
    uint32_t s_log_frag_size;       /* 28 */
    uint32_t s_blocks_per_group;    /* 32 */
    uint32_t s_frags_per_group;     /* 36 */
    uint32_t s_inodes_per_group;    /* 40 */
    uint32_t s_mtime;               /* 44 */
    uint32_t s_wtime;               /* 48 */
    uint16_t s_mnt_count;           /* 52 */
    uint16_t s_max_mnt_count;       /* 54 */
    uint16_t s_magic;               /* 56: 0xEF53 */
    uint16_t s_state;               /* 58 */
    uint16_t s_errors;              /* 60 */
    uint16_t s_minor_rev_level;     /* 62 */
    uint32_t s_lastcheck;           /* 64 */
    uint32_t s_checkinterval;       /* 68 */
    uint32_t s_creator_os;          /* 72 */
    uint32_t s_rev_level;           /* 76 */
    uint16_t s_def_resuid;          /* 80 */
    uint16_t s_def_resgid;          /* 82 */
    uint32_t s_first_ino;           /* 84 */
    uint16_t s_inode_size;          /* 88 */
    uint16_t s_block_group_nr;      /* 90 */
    uint32_t s_feature_compat;      /* 92 */
    uint32_t s_feature_incompat;    /* 96 */
    uint32_t s_feature_ro_compat;   /* 100 */
    uint8_t  s_uuid[16];            /* 104 */
    char     s_volume_name[16];     /* 120 */
    uint8_t  s_padding[1024 - 136]; /* 136..1023 */
} __attribute__((packed)) Ext2Superblock;

_Static_assert(sizeof(Ext2Superblock) == 1024, "Ext2Superblock must be exactly 1024 bytes");

typedef struct {
    uint32_t bg_block_bitmap;       /* 0 */
    uint32_t bg_inode_bitmap;       /* 4 */
    uint32_t bg_inode_table;        /* 8 */
    uint16_t bg_free_blocks_count;  /* 12 */
    uint16_t bg_free_inodes_count;  /* 14 */
    uint16_t bg_used_dirs_count;    /* 16 */
    uint16_t bg_pad;                /* 18 */
    uint8_t  bg_reserved[12];       /* 20..31 */
} __attribute__((packed)) Ext2GroupDesc;

_Static_assert(sizeof(Ext2GroupDesc) == 32, "Ext2GroupDesc must be exactly 32 bytes");

typedef struct {
    uint16_t i_mode;         /* 0 */
    uint16_t i_uid;          /* 2 */
    uint32_t i_size;         /* 4 (low 32 bits; high half is i_dir_acl) */
    uint32_t i_atime;        /* 8 */
    uint32_t i_ctime;        /* 12 */
    uint32_t i_mtime;        /* 16 */
    uint32_t i_dtime;        /* 20 */
    uint16_t i_gid;          /* 24 */
    uint16_t i_links_count;  /* 26 */
    uint32_t i_blocks;       /* 28: count of 512-byte sectors */
    uint32_t i_flags;        /* 32 */
    uint32_t i_osd1;         /* 36 */
    uint32_t i_block[15];    /* 40..99: 12 direct + 3 indirect pointers */
    uint32_t i_generation;   /* 100 */
    uint32_t i_file_acl;     /* 104 */
    uint32_t i_dir_acl;      /* 108 */
    uint32_t i_faddr;        /* 112 */
    uint8_t  i_osd2[12];     /* 116..127 */
} __attribute__((packed)) Ext2Inode;

_Static_assert(sizeof(Ext2Inode) == 128, "Ext2Inode must be exactly 128 bytes");

/* a file's size: 64 bits, the high half in i_dir_acl (regular files only) */
static uint64_t isize(const Ext2Inode *inode) {
    uint64_t hi = (inode->i_mode & 0xF000) == 0x8000 ? inode->i_dir_acl : 0;
    return hi << 32 | inode->i_size;
}
static void isize_set(Ext2Inode *inode, uint64_t size);

/* 8-byte directory entry header; the name bytes follow immediately */
typedef struct {
    uint32_t inode;
    uint16_t rec_len;   /* must be >= 8, 4-aligned, may span to block end */
    uint8_t  name_len;
    uint8_t  file_type;
} __attribute__((packed)) Ext2DirEntry;

_Static_assert(sizeof(Ext2DirEntry) == 8, "Ext2DirEntry header must be exactly 8 bytes");

/* ============================================================
 * Driver state (populated by ext2_init)
 * ============================================================ */

static Ext2Superblock  g_sb;
static Ext2GroupDesc  *g_group_desc = NULL;
static uint32_t        g_group_count = 0;
static uint32_t        g_block_size = 1024;
static uint32_t        g_sectors_per_block = 2;
static uint32_t        g_inodes_per_block = 0;
static uint32_t        g_inode_size = 128;

/* Device-file sentinels carried over verbatim from the FAT32 driver --
   checked directly by ~40 sites across kernel/syscall.c. */
#define DEV_FB0        0xFFFFFFF0
#define DEV_MICE       0xFFFFFFF1
#define DEV_TTY        0xFFFFFFF2
#define DEV_KBD        0xFFFFFFF3
#define DEV_NULL       0xFFFFFFFE
#define DEV_URANDOM    0xFFFFFFF8
#define DEV_DSP        0xFFFFFFC0   /* include/wynland/hda.h */
#define DEV_SYSRQ      0xFFFFFFB1   /* /proc/sysrq-trigger: "c" crashes the kernel on purpose */
#define DEV_BACKLIGHT  0xFFFFFFB2   /* /sys/class/backlight/intel_backlight/(actual_)brightness */
#define DEV_KMSG       0xFFFFFFB4   /* /dev/kmsg: root writes lines into the kernel log (a test's report -> the stick) */
#define DEV_BL_MAX     0xFFFFFFB3   /* .../max_brightness */
#define DEV_THERM      0xFFFFFFB5   /* /sys/class/thermal/thermal_zone0/temp: the CPU's (kernel/cputemp.c) */
#define DEV_THERM_TYPE 0xFFFFFFB6   /* .../type: "x86_pkg_temp" */
#define DEV_WIFI       0xFFFFFFB7   /* /dev/wifi: root's wifid <-> the Wi-Fi card (drivers/net/iwx.c) */
/* what the firmware says (drivers/acpi/uacpi/wynland_power.c) */
#define DEV_PS         0xFFFFFFB8   /* /sys/class/power_supply/<supply>/<attr>: the file's name is "<supply>/<attr>" */
#define DEV_ACPIEV     0xFFFFFFB9   /* /dev/acpi: the events, acpid's lines; a read waits */
#define DEV_LID        0xFFFFFFBA   /* /proc/acpi/button/lid/<LID>/state */
#define DEV_PROFILE    0xFFFFFFBB   /* /sys/firmware/acpi/platform_profile (read, write) */
#define DEV_PROFILES   0xFFFFFFBC   /* .../platform_profile_choices */
#define DEV_ACPITBL    0xFFFFFFBD   /* /sys/firmware/acpi/tables/<SIG>[n]: the firmware's table, its bytes */
#define DEV_ASUSWMI    0xFFFFFFBE   /* /sys/firmware/acpi/asus_wmi: "on"/"off"; "1" written brings it up */
#define DEV_USB0       0xFFFFFFB0   /* USB mass storage (drivers/usb); outside 0xFFFFFFF0+, whose
                                       0xFFFFFFF4.. are sysfs's PCI files */

/* ============================================================
 * Local string helpers (same conventions as every other driver)
 * ============================================================ */

static void str_copy(char *dst, const char *src) {
    while (*src) {
        *dst++ = *src++;
    }
    *dst = '\0';
}

static int str_compare(const char *s1, const char *s2) {
    while (*s1 && *s2 && *s1 == *s2) {
        s1++;
        s2++;
    }
    return *s1 - *s2;
}

static uint32_t str_len_local(const char *s) {
    uint32_t len = 0;
    while (*s++) len++;
    return len;
}

/* Splits "/a/b/c" -> parent="/a/b", name="c"; "/f" -> "/", "f";
   "f" -> "/", "f". Same semantics as the previous driver's helper.
   `name` holds MAX_FILENAME bytes: a longer last component fails (it was
   copied in whole, past the end of the caller's buffer). */
static bool split_path(const char *path, char *parent, char *name) {
    int last_slash = -1;
    int len = 0;
    while (path[len]) {
        if (path[len] == '/') last_slash = len;
        len++;
    }

    if (len == 0 || len >= MAX_PATH) return false;
    if (len - (last_slash + 1) >= MAX_FILENAME) return false;

    if (last_slash < 0) {
        str_copy(parent, "/");
        str_copy(name, path);
        return true;
    }

    if (last_slash == 0) {
        str_copy(parent, "/");
        str_copy(name, path + 1);
        return true;
    }

    for (int i = 0; i < last_slash; i++) {
        parent[i] = path[i];
    }
    parent[last_slash] = '\0';
    str_copy(name, path + last_slash + 1);
    return true;
}

/* ".", ".." and "" are not names to create, remove, rename or link:
   ".." in a chroot's root is the real parent's entry */
static bool dot_name(const char *b) {
    return !b[0] || (b[0] == '.' && (!b[1] || (b[1] == '.' && !b[2])));
}

static void print_u32(uint32_t v) {
    char buf[16];
    uint_to_str(v, buf);
    serial_write_string(buf);
}

static void print_hex32(uint32_t v) {
    char buf[16];
    uint_to_hex(v, buf);
    serial_write_string(buf);
}

/* Creating process's uid, falling back to root for the boot-time
   calls that happen before the scheduler/process subsystem exists
   (those really are root-owned bootstrap files). */
/* Set while the kernel itself writes on a user's behalf (/etc/shadow for
   `ary`): those writes are root's, whoever made the call. */
static bool as_root(const Thread *t) { return t && t->fs_as_root; }   /* (that thread only) */

static uint32_t current_uid_or_root(void) {
    Thread *t = sched_current();
    if (as_root(t)) return 0;
    if (t && t->proc) return t->proc->uid;
    return 0;
}

static uint32_t current_gid_or_root(void) {
    Thread *t = sched_current();
    if (as_root(t)) return 0;
    if (t && t->proc) return t->proc->gid;
    return 0;
}

/* The rwx bits that apply to the caller: the owner's, the group's (its
   effective group or a supplementary one), or everyone else's. Root: all. */
uint32_t vfs_perm_for(uint32_t i_uid, uint32_t i_gid, uint32_t i_mode) {
    uint32_t uid = current_uid_or_root();
    if (uid == 0) return 7;
    if (i_uid == uid) return (i_mode >> 6) & 7;
    Thread *t = sched_current();
    if (!as_root(t) && t && t->proc && process_in_group(t->proc, i_gid)) return (i_mode >> 3) & 7;
    return i_mode & 7;
}

/* Adding or removing a name in a directory needs write permission on the
   directory (root: always). There was no check at all: any user could
   create or delete files anywhere. */
static bool may_write_dir(const Ext2Inode *dir) {
    uint32_t uid = current_uid_or_root();
    if (uid == 0) return true;
    return (vfs_perm_for(dir->i_uid, dir->i_gid, dir->i_mode) & 3) == 3;   /* write + search */
}

/* In a sticky directory (/tmp) a name goes or is replaced only by the
   file's owner, the directory's, or root */
static bool sticky_denies(const Ext2Inode *dir, const Ext2Inode *victim) {
    uint32_t uid = current_uid_or_root();
    return (dir->i_mode & 01000) && uid && uid != victim->i_uid && uid != dir->i_uid;
}

/* ============================================================
 * Block-level I/O (partition-relative)
 * ============================================================ */

/* Block cache: metadata (directories, inode tables, bitmaps, indirect
   blocks) and small file reads. Every path lookup used to go to the disk
   for every block it touched -- creating /apps, /docs, /dev and two DRM
   nodes at boot took 9 s. Direct-mapped, slot memory allocated on first
   use. Multi-block runs of file data are read around it (big libraries
   would only flush it) and then patched with any dirty cached block.

   Write-back: a write only updates the cache and marks the block dirty;
   the flusher thread writes dirty blocks out once a second, with
   interrupts on between them, and sync()/fsync() do it at once. It was
   write-through -- every block written went to the disk synchronously
   with interrupts off, plus the bitmap, group descriptors and superblock
   each time: a 30 KB file cost ~40 disk writes and froze the system for a
   quarter of a second; Qt's caches stalled the desktop for seconds. A
   block rewritten many times between flushes now reaches the disk once. */
#define BCACHE_SLOTS 4096                    /* x 4 KB blocks = 16 MB at most */
typedef struct {
    uint32_t block;
    bool     valid;
    bool     dirty;      /* newer than the disk */
    bool     writing;    /* a copy of it is on its way to the disk (g_flight): the disk has the old one yet */
    uint32_t gen;        /* one more each time a block leaves the slot */
    uint8_t *data;
} BCacheSlot;
static BCacheSlot g_bcache[BCACHE_SLOTS];
static uint32_t g_dirty_blocks;              /* (atomic) */
static volatile bool g_sb_dirty;             /* these two: g_alloc's */
static volatile bool g_gdt_dirty;  /* the group descriptors: rewritten once a flush, not once a block */
static void ext2_write_gdt(void);

/* A slot's bytes and flags are under its spinlock. Which block it holds
   changes only with its fill mutex as well: whoever wants another block
   there writes the old one out and reads the new one, both without the
   spinlock. g_flight is held while blocks go to the disk, by the flush or
   by such a one: an older copy of a block never lands after a newer. */
#define BC_SPINS 256
#define BC_FILLS 16
static Spinlock g_bc_spin[BC_SPINS] = { [0 ... BC_SPINS - 1] = SPINLOCK_INIT("block cache") };
static KMutex g_bc_fill[BC_FILLS] = { [0 ... BC_FILLS - 1] = KMUTEX_INIT("block cache fill") };
static KMutex g_flight = KMUTEX_INIT("disk flush");
static uint32_t g_flight_errors;

static inline uint32_t bc_index(uint32_t block) { return (block * 2654435761u) % BCACHE_SLOTS; }
static inline Spinlock *bc_spin(uint32_t i) { return &g_bc_spin[i % BC_SPINS]; }
static inline uint32_t block_lba(uint32_t block) { return mbr_root_partition_lba() + block * g_sectors_per_block; }

/* the slot's spinlock held */
static inline void bc_mark(BCacheSlot *e) {
    if (!e->dirty) { e->dirty = true; __atomic_add_fetch(&g_dirty_blocks, 1, __ATOMIC_RELAXED); }
}
static inline void bc_unmark(BCacheSlot *e) {
    if (e->dirty) { e->dirty = false; __atomic_sub_fetch(&g_dirty_blocks, 1, __ATOMIC_RELAXED); }
}

/* A block number the filesystem does not have: a damaged table or inode.
   It never goes to the disk; the log says who asked. */
static bool block_bad(uint32_t block, const char *what, uint32_t where) {
    if (!g_sb.s_blocks_count || block < g_sb.s_blocks_count) return false;
    static uint32_t said;
    if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 16) {
        serial_write_string("ext2: no such block "); print_hex32(block);
        serial_write_string(" ("); serial_write_string(what);
        serial_write_string(" "); print_u32(where); serial_write_string(")\r\n");
    }
    return true;
}

/* The bytes, if the block is in the cache */
static bool bc_hit(uint32_t block, uint32_t off, void *buf, uint32_t len, bool write) {
    const uint32_t i = bc_index(block);
    BCacheSlot *e = &g_bcache[i];
    uint64_t f = spin_lock_irqsave(bc_spin(i));
    const bool hit = e->valid && e->block == block;
    if (hit && write) { memcpy(e->data + off, buf, len); bc_mark(e); }
    else if (hit) memcpy(buf, e->data + off, len);
    spin_unlock_irqrestore(bc_spin(i), f);
    return hit;
}

/* The slot emptied, its fill mutex held: a dirty block goes to the disk
   first. False: the disk refused it (it stays). */
static bool bc_empty(uint32_t i) {
    BCacheSlot *e = &g_bcache[i];
    Spinlock *s = bc_spin(i);
    for (;;) {
        uint64_t f = spin_lock_irqsave(s);
        const bool busy = e->valid && (e->dirty || e->writing);
        if (!busy && e->valid) { e->valid = false; e->gen++; }
        spin_unlock_irqrestore(s, f);
        if (!busy) return true;
        kmutex_lock(&g_flight);              /* (nothing is on its way now) */
        f = spin_lock_irqsave(s);
        const bool out = e->dirty;
        bc_unmark(e);
        spin_unlock_irqrestore(s, f);
        const bool ok = !out || ahci_write(block_lba(e->block), g_sectors_per_block, e->data);
        if (!ok) { f = spin_lock_irqsave(s); bc_mark(e); spin_unlock_irqrestore(s, f); }
        kmutex_unlock(&g_flight);
        if (!ok) return false;               /* (else once more: somebody may have written to it meanwhile) */
    }
}

/* Part of a block (or all of it) read or written, through the cache */
static bool bc_rw(uint32_t block, uint32_t off, void *buf, uint32_t len, bool write) {
    if (block_bad(block, write ? "write from" : "read from", (uint32_t)(uintptr_t)__builtin_return_address(0))) return false;
    if (bc_hit(block, off, buf, len, write)) return true;
    const uint32_t i = bc_index(block);
    BCacheSlot *e = &g_bcache[i];
    KMutex *fill = &g_bc_fill[i % BC_FILLS];
    const bool whole = len == g_block_size;
    kmutex_lock(fill);
    bool ok = bc_hit(block, off, buf, len, write);       /* somebody was quicker */
    if (!ok) {
        const bool mine = bc_empty(i) && (e->data || (e->data = (uint8_t *)kmalloc(g_block_size)) != NULL);
        if (mine) {
            ok = (write && whole) || ahci_read(block_lba(block), g_sectors_per_block, e->data);
            if (ok) {
                uint64_t f = spin_lock_irqsave(bc_spin(i));
                if (write) memcpy(e->data + off, buf, len);
                else memcpy(buf, e->data + off, len);
                e->block = block;
                e->valid = true;
                if (write) bc_mark(e);
                spin_unlock_irqrestore(bc_spin(i), f);
            }
        } else {                              /* no slot for it: straight to the disk */
            uint8_t *tmp = whole ? (uint8_t *)buf : (uint8_t *)kmalloc(g_block_size);
            if (tmp) {
                ok = (write && whole) || ahci_read(block_lba(block), g_sectors_per_block, tmp);
                if (ok && !whole) { if (write) memcpy(tmp + off, buf, len); else memcpy(buf, tmp + off, len); }
                if (ok && write) ok = ahci_write(block_lba(block), g_sectors_per_block, tmp);
                if (!whole) kfree(tmp);
            }
        }
    }
    kmutex_unlock(fill);
    return ok;
}
static bool ext2_read_block(uint32_t block, void *buf) { return bc_rw(block, 0, buf, g_block_size, false); }
static bool ext2_write_block(uint32_t block, const void *buf) { return bc_rw(block, 0, (void *)(uintptr_t)buf, g_block_size, true); }
static uint8_t *g_zeros;                     /* a block of them */
#define EXT2_RUN_BLOCKS 64
static uint8_t *g_run_buf;                   /* read_run()'s */

/* The superblock copy (free counts etc.) goes out with the next flush. */
static bool ext2_write_sb(void) {
    g_sb_dirty = true;
    return true;
}

/* Write every block dirty now, and the superblock, to the disk: the flusher
   thread's, and sync()'s. Neighbours go in one command. No lock of the
   filesystem's is held meanwhile: it was, and after a big delete everybody
   else's calls got through one by one between the commands for seconds. A block on its way is marked `writing`; two flushes take
   turns, so an older copy never lands after a newer one. False: the disk
   refused something. */
#define FLUSH_RUN 32
static bool bc_is_dirty(uint32_t block) {        /* (a look; sure only with g_flight held: nobody else cleans one) */
    const BCacheSlot *e = &g_bcache[bc_index(block)];
    return __atomic_load_n(&e->dirty, __ATOMIC_RELAXED) && e->valid && e->block == block;
}
bool ext2_flush(void) {
    uint8_t *tmp = (uint8_t *)kmalloc((uint64_t)FLUSH_RUN * g_block_size);
    if (!tmp) return false;
    const uint32_t errors = __atomic_load_n(&g_flight_errors, __ATOMIC_RELAXED);
    { ALLOC_GUARD(); if (g_gdt_dirty) { g_gdt_dirty = false; ext2_write_gdt(); } }
    for (uint32_t i = 0; i < BCACHE_SLOTS && __atomic_load_n(&g_dirty_blocks, __ATOMIC_RELAXED); i++) {
        if (!__atomic_load_n(&g_bcache[i].dirty, __ATOMIC_RELAXED)) continue;
        kmutex_lock(&g_flight);
        uint64_t f = spin_lock_irqsave(bc_spin(i));
        const bool there = g_bcache[i].valid && g_bcache[i].dirty;
        uint32_t first = g_bcache[i].block, n = 0;
        spin_unlock_irqrestore(bc_spin(i), f);
        if (there) {
            for (uint32_t k = 1; k < FLUSH_RUN && first && bc_is_dirty(first - 1); k++) first--;
            for (; n < FLUSH_RUN; n++) {
                const uint32_t w = bc_index(first + n);
                BCacheSlot *e = &g_bcache[w];
                f = spin_lock_irqsave(bc_spin(w));
                const bool take = e->valid && e->dirty && e->block == first + n;
                if (take) {
                    memcpy(tmp + (uint64_t)n * g_block_size, e->data, g_block_size);
                    bc_unmark(e);
                    e->writing = true;
                }
                spin_unlock_irqrestore(bc_spin(w), f);
                if (!take) break;
            }
        }
        const bool ok = !n || ahci_write(block_lba(first), n * g_sectors_per_block, tmp);
        if (!ok) __atomic_add_fetch(&g_flight_errors, 1, __ATOMIC_RELAXED);
        for (uint32_t k = 0; k < n; k++) {       /* (nobody else gives these slots away meanwhile) */
            const uint32_t w = bc_index(first + k);
            f = spin_lock_irqsave(bc_spin(w));
            g_bcache[w].writing = false;
            if (!ok) bc_mark(&g_bcache[w]);
            spin_unlock_irqrestore(bc_spin(w), f);
        }
        kmutex_unlock(&g_flight);
    }
    /* the superblock; and what another flush had under way has landed */
    kmutex_lock(&g_alloc);
    kmutex_lock(&g_flight);
    const bool sb = g_sb_dirty;
    if (sb) { g_sb_dirty = false; memcpy(tmp, &g_sb, 1024); }
    kmutex_unlock(&g_alloc);
    if (sb && !ahci_write(mbr_root_partition_lba() + 2, 2, tmp)) {
        g_sb_dirty = true;
        __atomic_add_fetch(&g_flight_errors, 1, __ATOMIC_RELAXED);
    }
    kmutex_unlock(&g_flight);
    kfree(tmp);
    return __atomic_load_n(&g_flight_errors, __ATOMIC_RELAXED) == errors;
}

bool ext2_has_dirty(void) { return __atomic_load_n(&g_dirty_blocks, __ATOMIC_RELAXED) || g_sb_dirty || g_gdt_dirty; }

/* the flusher kernel thread */
static void ext2_reap_orphans(void);

void ext2_flusher_thread(void *arg) {
    (void)arg;
    extern void shmap_flush_unmapped(void);
    for (;;) {
        sched_sleep_ms(1000);
        shmap_flush_unmapped();        /* before the orphans: it may let one go */
        sandbox_mnt_reap();            /* tmpfs directories nothing mounts any more */
        ext2_reap_orphans();
        if (ext2_has_dirty()) ext2_flush();
    }
}

/* Writes the whole group descriptor table back to disk. It starts in
   the block right after the superblock's own first-data block. */
static void ext2_write_gdt(void) {
    uint32_t gdt_block = g_sb.s_first_data_block + 1;
    uint32_t per_block = g_block_size / sizeof(Ext2GroupDesc);
    uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
    if (!buf) return;

    for (uint32_t base = 0; base < g_group_count; base += per_block) {
        uint32_t n = g_group_count - base;
        if (n > per_block) n = per_block;
        for (uint32_t i = 0; i < n; i++) {
            for (uint32_t b = 0; b < sizeof(Ext2GroupDesc); b++) {
                buf[i * sizeof(Ext2GroupDesc) + b] =
                    ((uint8_t *)&g_group_desc[base + i])[b];
            }
        }
        if (n < per_block) {
            /* preserve untouched tail bytes rather than scribbling the
               block with stack garbage: read-modify-write */
            uint8_t *full = (uint8_t *)kmalloc(g_block_size);
            if (full && ext2_read_block(gdt_block + base / per_block, full)) {
                for (uint32_t b = n * sizeof(Ext2GroupDesc); b < g_block_size; b++) {
                    buf[b] = full[b];
                }
            }
            if (full) kfree(full);
        }
        ext2_write_block(gdt_block + base / per_block, buf);
    }
    kfree(buf);
}

/* ============================================================
 * Mount
 * ============================================================ */

bool ext2_init(void) {
    FS_GUARD();
    if (mbr_root_partition_lba() == 0) {
        serial_write_string("ext2: no root partition located (mbr_init must run first)!\r\n");
        return false;
    }

    uint8_t sb_raw[1024];
    if (!ahci_read(mbr_root_partition_lba() + 2, 2, sb_raw)) {
        serial_write_string("ext2: failed to read superblock sectors!\r\n");
        return false;
    }
    for (int i = 0; i < 1024; i++) ((uint8_t *)&g_sb)[i] = sb_raw[i];

    if (g_sb.s_magic != EXT2_MAGIC) {
        serial_write_string("ext2: bad magic, not an ext2 filesystem!\r\n");
        return false;
    }

    if (g_sb.s_rev_level >= 1) {
        if (g_sb.s_feature_incompat & ~EXT2_INCOMPAT_SUPPORTED) {
            serial_write_string("ext2: unsupported incompat feature bits set, refusing to mount: 0x");
            print_hex32(g_sb.s_feature_incompat & ~EXT2_INCOMPAT_SUPPORTED);
            serial_write_string("\r\n");
            return false;
        }
        /* ro-compat bits we don't know are safe to ignore read-wise, but
           refusing loudly beats silently corrupting a volume that uses
           features this driver would violate on write (e.g. gdt_csum) */
        if (g_sb.s_feature_ro_compat & ~EXT2_ROCOMPAT_SUPPORTED) {
            serial_write_string("ext2: unsupported ro_compat feature bits set, refusing to mount: 0x");
            print_hex32(g_sb.s_feature_ro_compat & ~EXT2_ROCOMPAT_SUPPORTED);
            serial_write_string("\r\n");
            return false;
        }
        g_inode_size = g_sb.s_inode_size ? g_sb.s_inode_size : 128;
    } else {
        g_inode_size = 128;
    }

    g_block_size = 1024u << g_sb.s_log_block_size;
    g_sectors_per_block = g_block_size / 512;
    g_inodes_per_block = g_block_size / g_inode_size;

    g_zeros = (uint8_t *)kmalloc(g_block_size);
    if (!g_zeros) return false;
    memset(g_zeros, 0, g_block_size);
    if (!ahci_live()) {
        extern void *pmm_alloc_contiguous(uint32_t count);
        void *run = pmm_alloc_contiguous((EXT2_RUN_BLOCKS * g_block_size + 4095) / 4096);   /* one DMA */
        g_run_buf = run ? (uint8_t *)P2V((uint64_t)(uintptr_t)run) : NULL;
    }

    g_group_count = (g_sb.s_blocks_count - g_sb.s_first_data_block +
                     g_sb.s_blocks_per_group - 1) / g_sb.s_blocks_per_group;

    g_group_desc = (Ext2GroupDesc *)kmalloc(g_group_count * sizeof(Ext2GroupDesc));
    if (!g_group_desc) {
        serial_write_string("ext2: out of memory for group descriptor table!\r\n");
        return false;
    }

    uint32_t gdt_block = g_sb.s_first_data_block + 1;
    uint32_t per_block = g_block_size / sizeof(Ext2GroupDesc);
    uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
    if (!buf) {
        kfree(g_group_desc);
        g_group_desc = NULL;
        serial_write_string("ext2: out of memory for group descriptor table!\r\n");
        return false;
    }
    for (uint32_t g = 0; g < g_group_count; g++) {
        uint32_t blk = gdt_block + g / per_block;
        if (!ext2_read_block(blk, buf)) {
            kfree(buf);
            kfree(g_group_desc);
            g_group_desc = NULL;
            serial_write_string("ext2: failed to read group descriptor table!\r\n");
            return false;
        }
        for (uint32_t b = 0; b < sizeof(Ext2GroupDesc); b++) {
            ((uint8_t *)&g_group_desc[g])[b] =
                buf[(g % per_block) * sizeof(Ext2GroupDesc) + b];
        }
    }
    kfree(buf);

    serial_write_string("ext2: group 0 -- block_bitmap=");
    print_u32(g_group_desc[0].bg_block_bitmap);
    serial_write_string(" inode_bitmap=");
    print_u32(g_group_desc[0].bg_inode_bitmap);
    serial_write_string(" inode_table=");
    print_u32(g_group_desc[0].bg_inode_table);
    serial_write_string(" free_blocks=");
    print_u32(g_group_desc[0].bg_free_blocks_count);
    serial_write_string(" free_inodes=");
    print_u32(g_group_desc[0].bg_free_inodes_count);
    serial_write_string("\r\n");

    serial_write_string("ext2: mounted -- block_size=");
    print_u32(g_block_size);
    serial_write_string(" groups=");
    print_u32(g_group_count);
    serial_write_string(" inodes_count=");
    print_u32(g_sb.s_inodes_count);
    serial_write_string(" blocks_count=");
    print_u32(g_sb.s_blocks_count);
    serial_write_string(" inode_size=");
    print_u32(g_inode_size);
    serial_write_string("\r\n");

    return true;
}

/* ============================================================
 * Inode table I/O
 * ============================================================ */

static bool inode_place(uint32_t inum, uint32_t *block, uint32_t *off) {
    if (!g_group_desc || inum < EXT2_ROOT_INO || inum > g_sb.s_inodes_count || g_inode_size < sizeof(Ext2Inode)) return false;
    const uint32_t index = (inum - 1) % g_sb.s_inodes_per_group;
    *block = g_group_desc[(inum - 1) / g_sb.s_inodes_per_group].bg_inode_table + index / g_inodes_per_block;
    *off = (index % g_inodes_per_block) * g_inode_size;
    return true;
}

/* (whole, as it was at one moment: the cache's slot lock) */
bool ext2_read_inode(uint32_t inum, Ext2Inode *out) {
    uint32_t block, off;
    return inode_place(inum, &block, &off) && bc_rw(block, off, out, sizeof(Ext2Inode), false);
}

/* an inode's size now (-1: no such inode) -- MAP_SHARED writeback */
int64_t ext2_inode_size(uint32_t inum) {
    FS_SHARED();
    Ext2Inode inode;
    return ext2_read_inode(inum, &inode) ? (int64_t)isize(&inode) : -1;
}

bool ext2_write_inode(uint32_t inum, const Ext2Inode *in) {
    uint32_t block, off;
    return inode_place(inum, &block, &off) && bc_rw(block, off, (void *)(uintptr_t)in, sizeof(Ext2Inode), true);
}

/* ============================================================
 * Bitmap allocation (block + inode), linear first-free scan
 * ============================================================ */

/* A copy of the bitmap last used, for blocks and for inodes: nobody but the
   functions below changes one, in g_alloc. What they change goes into the
   block cache byte by byte. */
typedef struct { uint8_t *bits; uint32_t block; } Bitmap;
static Bitmap g_bm_blocks, g_bm_inodes;

static uint8_t *bitmap_get(Bitmap *b, uint32_t block) {
    if (b->bits && b->block == block) return b->bits;
    if (!b->bits && !(b->bits = (uint8_t *)kmalloc(g_block_size))) return NULL;
    b->block = 0;
    if (!ext2_read_block(block, b->bits)) return NULL;
    b->block = block;
    return b->bits;
}
static bool bitmap_flip(Bitmap *b, uint32_t bit) {
    b->bits[bit >> 3] ^= (uint8_t)(1u << (bit & 7));
    if (bc_rw(b->block, bit >> 3, &b->bits[bit >> 3], 1, true)) return true;
    b->block = 0;                            /* (read anew) */
    return false;
}

/* a set bit cleared; false: it was not set */
static bool bitmap_clear_bit(Bitmap *b, uint32_t block, uint32_t bit, uint32_t total_bits) {
    const uint8_t *bm = bitmap_get(b, block);
    return bm && bit < total_bits && ((bm[bit >> 3] >> (bit & 7)) & 1) && bitmap_flip(b, bit);
}

/* Claim the first clear bit in [first, nbits) of a bitmap block: one
   read, a byte-wise scan, one write. -1 if none is free. The allocators
   used to test bit by bit, each test copying the whole 4 KB bitmap into a
   fresh heap buffer -- finding block N cost N copies, hundreds of MB per
   allocation on a filled disk, all with interrupts off (seconds per
   write() of a growing file). */
static int64_t bitmap_claim_first(Bitmap *b, uint32_t bitmap_block, uint32_t first, uint32_t nbits)
{
    const uint8_t *bm = bitmap_get(b, bitmap_block);
    if (!bm) return -1;
    if (nbits > g_block_size * 8) nbits = g_block_size * 8;
    for (uint32_t bit = first; bit < nbits; ) {
        if ((bit & 63) == 0 && bit + 64 <= nbits && *(const uint64_t *)(const void *)(bm + (bit >> 3)) == ~0ULL) { bit += 64; continue; }
        if (!((bm[bit >> 3] >> (bit & 7)) & 1)) {
            return bitmap_flip(b, bit) ? (int64_t)bit : -1;
        }
        bit++;
    }
    return -1;
}

uint32_t ext2_alloc_block(void) {
    ALLOC_GUARD();
    if (!g_group_desc) return 0;

    for (uint32_t g = 0; g < g_group_count; g++) {
        if (g_group_desc[g].bg_free_blocks_count == 0) continue;
        /* Canonical ext2 block<->bitmap-bit mapping (verified against
           dumpe2fs's own "Group N: (Blocks X-Y)" output for 4K blocks):
           group G covers blocks [G*bpg .. (G+1)*bpg-1], and bit B of
           its bitmap IS block G*bpg+B. s_first_data_block (=1 here)
           only records that block 0 hosts the superblock -- adding it
           into the address math shifts every allocation one block up,
           which silently corrupts the filesystem while staying
           self-consistent for this driver alone. */
        uint32_t group_base = g * g_sb.s_blocks_per_group;
        uint32_t bits_this_group = g_sb.s_blocks_per_group;
        if (group_base + bits_this_group > g_sb.s_blocks_count)
            bits_this_group = g_sb.s_blocks_count - group_base;
        int64_t local = bitmap_claim_first(&g_bm_blocks, g_group_desc[g].bg_block_bitmap, 0, bits_this_group);
        if (local < 0) continue;
        uint32_t blk = group_base + (uint32_t)local;
        if (g_group_desc[g].bg_free_blocks_count > 0)
            g_group_desc[g].bg_free_blocks_count--;
        if (g_sb.s_free_blocks_count > 0)
            g_sb.s_free_blocks_count--;
        g_gdt_dirty = true;
        ext2_write_sb();
        return blk;
    }
    serial_write_string("ext2: out of disk blocks!\r\n");
    return 0;
}

void ext2_free_block(uint32_t block) {
    ALLOC_GUARD();
    if (!g_group_desc || block == 0) return;

    /* canonical mapping, mirror of ext2_alloc_block's */
    uint32_t g = block / g_sb.s_blocks_per_group;
    if (g >= g_group_count) return;
    uint32_t local = block % g_sb.s_blocks_per_group;

    if (!bitmap_clear_bit(&g_bm_blocks, g_group_desc[g].bg_block_bitmap, local, g_sb.s_blocks_per_group)) {
        return; /* wasn't set */
    }
    g_group_desc[g].bg_free_blocks_count++;
    g_sb.s_free_blocks_count++;
    g_gdt_dirty = true;
    ext2_write_sb();
}

uint32_t ext2_alloc_inode(void) {
    ALLOC_GUARD();
    if (!g_group_desc) return 0;

    for (uint32_t g = 0; g < g_group_count; g++) {
        if (g_group_desc[g].bg_free_inodes_count == 0) continue;
        /* inode numbers are 1-based within the whole fs; never below the root */
        uint32_t first = (g == 0) ? EXT2_ROOT_INO - 1 : 0;
        uint32_t nbits = g_sb.s_inodes_per_group;
        if (g * g_sb.s_inodes_per_group + nbits > g_sb.s_inodes_count)
            nbits = g_sb.s_inodes_count - g * g_sb.s_inodes_per_group;
        int64_t idx = bitmap_claim_first(&g_bm_inodes, g_group_desc[g].bg_inode_bitmap, first, nbits);
        if (idx < 0) continue;
        uint32_t inum = g * g_sb.s_inodes_per_group + (uint32_t)idx + 1;
        if (g_group_desc[g].bg_free_inodes_count > 0)
            g_group_desc[g].bg_free_inodes_count--;
        if (g_sb.s_free_inodes_count > 0)
            g_sb.s_free_inodes_count--;
        g_gdt_dirty = true;
        ext2_write_sb();
        return inum;
    }
    serial_write_string("ext2: out of free inodes!\r\n");
    return 0;
}

void ext2_free_inode(uint32_t inum) {
    ALLOC_GUARD();
    if (!g_group_desc || inum < EXT2_ROOT_INO) return;

    uint32_t g = (inum - 1) / g_sb.s_inodes_per_group;
    if (g >= g_group_count) return;
    uint32_t idx = (inum - 1) % g_sb.s_inodes_per_group;

    if (!bitmap_clear_bit(&g_bm_inodes, g_group_desc[g].bg_inode_bitmap, idx, g_sb.s_inodes_per_group)) {
        return;
    }
    g_group_desc[g].bg_free_inodes_count++;
    g_sb.s_free_inodes_count++;
    g_gdt_dirty = true;
    ext2_write_sb();
}

/* ============================================================
 * Block-pointer resolution (direct + single/double indirect)
 * ============================================================ */

/* Resolves a file's logical block index to its physical on-disk block
   number (0 = hole / failure). With allocate=true, missing pointers and
   the data block itself are allocated on the way down; freshly
   allocated *pointer* blocks are zeroed (mandatory -- garbage pointers
   would resolve to random disk blocks), while freshly allocated *data*
   blocks are not zeroed: a partial-block write landing entirely within
   a first-time-allocated block reads back whatever was already on that
   disk block for the untouched portion. Real-world callers here are all
   append-style sequential writes, so this hasn't mattered in practice;
   revisit if it ever does.
   NOTE: when allocation happens, the caller owns flushing the modified
   inode (the write path does exactly that via ext2_write_inode). */
/* where a block past the direct ones hangs: how many tables down (1..3, the
   first is i_block[11 + depth]) and the entry in each; 0: past the end */
static int block_path(uint32_t logical, uint32_t idx[3]) {
    const uint64_t ppb = g_block_size / 4;
    uint64_t rel = (uint64_t)logical - 12;
    if (rel < ppb) { idx[0] = (uint32_t)rel; return 1; }
    rel -= ppb;
    if (rel < ppb * ppb) { idx[0] = (uint32_t)(rel / ppb); idx[1] = (uint32_t)(rel % ppb); return 2; }
    rel -= ppb * ppb;
    if (rel >= ppb * ppb * ppb) return 0;
    idx[0] = (uint32_t)(rel / (ppb * ppb));
    idx[1] = (uint32_t)(rel / ppb % ppb);
    idx[2] = (uint32_t)(rel % ppb);
    return 3;
}

/* (with alloc: the inode's lock is held, or everything) */
uint32_t ext2_resolve_block(Ext2Inode *inode, uint32_t logical, bool alloc) {
    /* direct blocks [0..11] */
    if (logical < 12) {
        if (block_bad(inode->i_block[logical], "inode, entry", logical)) return 0;
        if (inode->i_block[logical]) return inode->i_block[logical];
        if (!alloc) return 0;
        uint32_t nb = ext2_alloc_block();
        if (!nb) return 0;
        inode->i_blocks += g_sectors_per_block;
        inode->i_block[logical] = nb;
        return nb;
    }

    uint32_t idx[3];
    int depth = block_path(logical, idx);
    uint32_t cur = depth ? inode->i_block[11 + depth] : 0;
    if (!depth || (!cur && !alloc)) return 0;
    if (!cur) {
        cur = ext2_alloc_block();
        if (!cur) return 0;
        if (!ext2_write_block(cur, g_zeros)) { ext2_free_block(cur); return 0; }
        inode->i_blocks += g_sectors_per_block;
        inode->i_block[11 + depth] = cur;
    }
    for (int l = 0; l < depth && cur; l++) {
        uint32_t next;
        if (!bc_rw(cur, idx[l] * 4, &next, 4, false) || block_bad(next, "table", cur)) return 0;
        if (!next && alloc && (next = ext2_alloc_block()) != 0) {
            /* (a new table starts empty) */
            if ((l + 1 < depth && !ext2_write_block(next, g_zeros)) || !bc_rw(cur, idx[l] * 4, &next, 4, true)) {
                ext2_free_block(next);
                return 0;
            }
            inode->i_blocks += g_sectors_per_block;
        }
        cur = next;
    }
    return cur;
}

/* ============================================================
 * File data read
 * ============================================================ */

/* Bounce buffer for multi-block DMA reads (physically contiguous): one
   user at a time. The live system's disk is RAM and needs none. */
static KMutex g_run_mutex = KMUTEX_INIT("read buffer");

/* `run` blocks of a file, one after another on the disk, into out */
static bool read_run(uint32_t phys, uint32_t run, uint8_t *out) {
    if (block_bad(phys + run - 1, "run of file blocks", run)) return false;
    /* The disk may be behind the cache. A block that leaves the cache while
       the disk is read was perhaps newer than what came from there: the
       slot's count says so, and it is read again. */
    uint32_t gen[EXT2_RUN_BLOCKS];
    for (uint32_t r = 0; r < run; r++) gen[r] = __atomic_load_n(&g_bcache[bc_index(phys + r)].gen, __ATOMIC_ACQUIRE);
    bool ok;
    if (ahci_live()) ok = ahci_read(block_lba(phys), run * g_sectors_per_block, out);
    else {
        kmutex_lock(&g_run_mutex);
        ok = ahci_read(block_lba(phys), run * g_sectors_per_block, g_run_buf);
        if (ok) memcpy(out, g_run_buf, (uint64_t)run * g_block_size);
        kmutex_unlock(&g_run_mutex);
    }
    for (uint32_t r = 0; r < run && ok; r++) {
        uint8_t *to = out + (uint64_t)r * g_block_size;
        if (bc_hit(phys + r, 0, to, g_block_size, false)) continue;
        if (__atomic_load_n(&g_bcache[bc_index(phys + r)].gen, __ATOMIC_ACQUIRE) != gen[r]) ok = ext2_read_block(phys + r, to);
    }
    return ok;
}

/* (the inode's lock is held, or everything; buf: the kernel's memory) */
uint32_t ext2_read_file_data(const Ext2Inode *inode, uint64_t offset, uint32_t len, void *buf) {
    if (!inode || !buf || len == 0) return 0;
    const uint64_t size = isize(inode);
    if (offset >= size) return 0;
    if (len > size - offset) len = (uint32_t)(size - offset);

    Ext2Inode *ino = (Ext2Inode *)(uintptr_t)inode;      /* (only looked at: no alloc) */
    const bool runs = g_run_buf || ahci_live();
    uint8_t *out = (uint8_t *)buf;
    uint32_t bytes_read = 0;

    while (bytes_read < len) {
        uint64_t abs_pos = offset + bytes_read;
        uint32_t logical_block = (uint32_t)(abs_pos / g_block_size);
        uint32_t block_offset = (uint32_t)(abs_pos % g_block_size);
        uint32_t chunk = g_block_size - block_offset;
        if (chunk > len - bytes_read) chunk = len - bytes_read;

        uint32_t phys_block = ext2_resolve_block(ino, logical_block, false);
        if (phys_block == 0) {
            /* A hole (sparse file -- debugfs `write`, which builds the
               image, stores all-zero blocks that way), NOT end of file:
               len is already clamped to i_size above. Treating it as EOF
               silently truncated every read spanning a hole; ld.so's
               whole-file first mmap of a large library then saw zeros
               where its .dynamic section is and crashed. */
            memset(out + bytes_read, 0, chunk);
            bytes_read += chunk;
            continue;
        }

        /* Whole blocks from a block boundary: extend over physically
           consecutive blocks and fetch the run with ONE disk command
           (it was one command per 4 KB block). */
        if (block_offset == 0 && runs && len - bytes_read >= 2 * g_block_size) {
            uint32_t want = (len - bytes_read) / g_block_size;
            if (want > EXT2_RUN_BLOCKS) want = EXT2_RUN_BLOCKS;
            uint32_t run = 1;
            while (run < want && ext2_resolve_block(ino, logical_block + run, false) == phys_block + run) run++;
            if (run > 1) {
                if (!read_run(phys_block, run, out + bytes_read)) break;
                bytes_read += run * g_block_size;
                continue;
            }
        }

        if (!bc_rw(phys_block, block_offset, out + bytes_read, chunk, false)) break;
        bytes_read += chunk;
    }

    return bytes_read;
}

/* ---------------- file data write ---------------- */

/* Extends the file as needed (allocating blocks via ext2_resolve_block's
   allocate=true path), updates i_size/i_blocks, and writes the inode
   back. */
static void isize_set(Ext2Inode *inode, uint64_t size) {
    inode->i_size = (uint32_t)size;
    if ((inode->i_mode & 0xF000) != 0x8000) return;
    inode->i_dir_acl = (uint32_t)(size >> 32);
    if (size >= (1ULL << 31) && !(g_sb.s_feature_ro_compat & EXT2_FEAT_ROCOMPAT_LARGE_FILE)) {
        ALLOC_GUARD();
        g_sb.s_feature_ro_compat |= EXT2_FEAT_ROCOMPAT_LARGE_FILE;
        ext2_write_sb();
    }
}

/* (the inode's lock is held exclusively, or everything; buf: the kernel's memory) */
uint32_t ext2_write_file_data(uint32_t inum, Ext2Inode *inode, uint64_t offset, uint32_t len, const void *buf) {
    pcache_drop_inode(inum);   /* mapped copies of the old contents (kernel/vma.c) */
    const uint8_t *in = (const uint8_t *)buf;
    uint32_t bytes_written = 0;

    while (bytes_written < len) {
        uint64_t abs_pos = offset + bytes_written;
        if (abs_pos >= VFS_MAX_FILE) break;
        uint32_t logical_block = (uint32_t)(abs_pos / g_block_size);
        uint32_t block_offset = (uint32_t)(abs_pos % g_block_size);
        uint32_t chunk = g_block_size - block_offset;
        if (chunk > len - bytes_written) chunk = len - bytes_written;

        /* a part of a block not there yet: the rest of it is zeros, not what
           a deleted file left on that place of the disk */
        const bool fresh = chunk != g_block_size && !ext2_resolve_block(inode, logical_block, false);
        uint32_t phys_block = ext2_resolve_block(inode, logical_block, true);
        if (phys_block == 0) break; /* out of space */

        if (fresh && !ext2_write_block(phys_block, g_zeros)) break;
        if (!bc_rw(phys_block, block_offset, (void *)(uintptr_t)(in + bytes_written), chunk, true)) break;

        bytes_written += chunk;
    }

    uint64_t new_end = offset + bytes_written;
    if (bytes_written && new_end > isize(inode)) isize_set(inode, new_end);
    /* i_blocks is kept exact by ext2_resolve_block(): every data and
       pointer block it allocates is counted there (this used to be a
       data-only estimate from i_size, which fsck flagged) */
    inode->i_mtime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(inum, inode);

    return bytes_written;
}

/* ============================================================
 * Directory entry lookup
 * ============================================================ */

/* Walks a directory inode's data blocks (direct + indirect via
   ext2_resolve_block) looking for `name`. Returns the matching inode
   number and file_type byte. Correct negative-lookup (name absent)
   is as important as the positive case -- callers rely on it to
   distinguish "doesn't exist" from "exists". */
bool ext2_dir_lookup(const Ext2Inode *dir, const char *name,
                     uint32_t *out_inum, uint8_t *out_type) {
    FS_SHARED();
    if (!g_group_desc || !dir || !name || !out_inum) return false;

    uint32_t nlen = str_len_local(name);
    if (nlen == 0 || nlen > 255) return false;

    uint32_t consumed = 0;
    uint8_t *block_buf = (uint8_t *)kmalloc(g_block_size);
    if (!block_buf) return false;

    for (uint32_t lb = 0; consumed < dir->i_size; lb++) {
        uint32_t phys = ext2_resolve_block((Ext2Inode *)dir, lb, false);
        if (!phys) break;
        if (!ext2_read_block(phys, block_buf)) break;
        consumed += g_block_size;

        uint32_t off = 0;
        while (off + sizeof(Ext2DirEntry) <= g_block_size) {
            Ext2DirEntry *ent = (Ext2DirEntry *)(block_buf + off);
            if (ent->rec_len < sizeof(Ext2DirEntry) ||
                off + ent->rec_len > g_block_size ||
                (ent->rec_len & 3)) {
                break; /* corrupt guard */
            }
            if (ent->inode != 0 && ent->name_len == nlen &&
                ent->name_len <= ent->rec_len - sizeof(Ext2DirEntry)) {
                const char *ename = (const char *)(block_buf + off + sizeof(Ext2DirEntry));
                bool match = true;
                for (uint32_t i = 0; i < nlen; i++) {
                    if (ename[i] != name[i]) { match = false; break; }
                }
                if (match) {
                    *out_inum = ent->inode;
                    if (out_type) *out_type = ent->file_type;
                    kfree(block_buf);
                    return true;
                }
            }
            off += ent->rec_len;
        }
    }

    kfree(block_buf);
    return false;
}

/* ---- name lookups, cached ------------------------------------------------
   (directory inode, name) -> inode, found or not. A path walk read every
   directory on the way block by block, each lookup again: Qt resolving
   QML imports (readlink and stat of every component, of paths that mostly
   do not exist) spent ~200 us per call there -- and with several cores
   the others waited for it. Any change to any
   directory (an entry added, removed, renamed) makes the whole cache
   stale at once: a new generation. */
#define DCACHE_SLOTS 4096
#define DCACHE_NAME  56
typedef struct {
    uint32_t gen;      /* g_dcache_gen when filled; 0: empty */
    uint32_t dir;
    uint32_t inum;     /* 0: the name is not there */
    uint8_t  type;
    uint8_t  len;
    char     name[DCACHE_NAME];
} DCacheEnt;
static DCacheEnt g_dcache[DCACHE_SLOTS];
#define DC_SPINS 256                    /* a slot's bytes; the generation changes only with everybody else out */
static Spinlock g_dc_spin[DC_SPINS] = { [0 ... DC_SPINS - 1] = SPINLOCK_INIT("name cache") };
static uint32_t g_dcache_gen = 1;

static void dcache_invalidate(void)
{
    if (++g_dcache_gen == 0) g_dcache_gen = 1;
}

/* the directory changers (wrappers at the end of this file) */
bool ext2_dir_add_entry(uint32_t dir_inum, Ext2Inode *dir,
                        const char *name, uint32_t child_inum, uint8_t child_type);
bool ext2_unlink(uint32_t dir_inum, Ext2Inode *dir, const char *name);

static bool ext2_dir_lookup_cached(uint32_t dir_inum, const Ext2Inode *dir, const char *name,
                                   uint32_t *out_inum, uint8_t *out_type)
{
    uint32_t len = str_len_local(name);
    if (!dir_inum || len == 0 || len >= DCACHE_NAME)
        return ext2_dir_lookup(dir, name, out_inum, out_type);
    uint32_t h = 2166136261u ^ dir_inum;                 /* FNV-1a */
    for (uint32_t k = 0; k < len; k++) h = (h ^ (uint8_t)name[k]) * 16777619u;
    DCacheEnt *e = &g_dcache[h % DCACHE_SLOTS];
    Spinlock *s = &g_dc_spin[h % DC_SPINS];
    uint64_t f = spin_lock_irqsave(s);
    uint32_t same = 0;
    if (e->gen == g_dcache_gen && e->dir == dir_inum && e->len == len)
        while (same < len && e->name[same] == name[same]) same++;
    if (same == len) {
        const uint32_t got = e->inum;
        if (got && out_type) *out_type = e->type;
        spin_unlock_irqrestore(s, f);
        if (got) *out_inum = got;
        return got != 0;
    }
    spin_unlock_irqrestore(s, f);
    uint32_t inum = 0;
    uint8_t type = 0;
    bool ok = ext2_dir_lookup(dir, name, &inum, &type);
    f = spin_lock_irqsave(s);
    e->gen = g_dcache_gen;
    e->dir = dir_inum;
    e->len = (uint8_t)len;
    memcpy(e->name, name, len);
    e->inum = ok ? inum : 0;
    e->type = type;
    spin_unlock_irqrestore(s, f);
    if (!ok) return false;
    *out_inum = inum;
    if (out_type) *out_type = type;
    return true;
}

/* The name under which directory `dir` lists inode `inum` (not "." or
   ".."); false if it does not. */
static bool ext2_dir_name_of(const Ext2Inode *dir, uint32_t inum, char *name, uint32_t cap) {
    uint8_t *blk = (uint8_t *)kmalloc(g_block_size);
    if (!blk) return false;
    bool found = false;
    for (uint32_t lb = 0; lb * g_block_size < dir->i_size && !found; lb++) {
        uint32_t phys = ext2_resolve_block((Ext2Inode *)dir, lb, false);
        if (!phys || !ext2_read_block(phys, blk)) break;
        uint32_t off = 0;
        while (off + sizeof(Ext2DirEntry) <= g_block_size) {
            Ext2DirEntry *ent = (Ext2DirEntry *)(blk + off);
            if (ent->rec_len < sizeof(Ext2DirEntry) || off + ent->rec_len > g_block_size || (ent->rec_len & 3)) break;
            const char *en = (const char *)(blk + off + sizeof(Ext2DirEntry));
            uint32_t nl = ent->name_len;
            bool dots = (nl == 1 && en[0] == '.') || (nl == 2 && en[0] == '.' && en[1] == '.');
            if (ent->inode == inum && !dots && nl < cap && nl <= ent->rec_len - sizeof(Ext2DirEntry)) {
                for (uint32_t i = 0; i < nl; i++) name[i] = en[i];
                name[nl] = 0;
                found = true;
                break;
            }
            off += ent->rec_len;
        }
    }
    kfree(blk);
    return found;
}

bool at_root(uint32_t ino);   /* below: the process's root, or what is mounted over it */

/* a device node's number (major << 8 | minor): ext2 keeps the old encoding
   in i_block[0], or the new one in i_block[1] */
static uint32_t ext2_rdev(const Ext2Inode *ip) {
    if (ip->i_block[0]) return ip->i_block[0] & 0xFFFF;
    uint32_t n = ip->i_block[1];
    return ((n >> 8) & 0xFFF) << 8 | ((n & 0xFF) | ((n >> 12) & 0xFFF00));
}

/* the name of inode `child` in directory `dir_inum` (mountinfo) */
bool vfs_name_in_dir(uint32_t dir_inum, uint32_t child, char *name, uint32_t cap) {
    FS_SHARED();
    Ext2Inode d;
    if (!ext2_read_inode(dir_inum, &d) || (d.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return false;
    return ext2_dir_name_of(&d, child, name, cap);
}

/* The absolute path of directory inode `inum`, found the way getcwd()
   did on old Unixes: up through "..", looking each name up in the
   parent. What getcwd() and the *at() calls' dirfds are resolved by.
   Relative to the calling process's root (chroot): a directory outside it
   has no path (false) -- a descriptor kept from before a chroot() leads
   nowhere. */
bool vfs_dir_path(uint32_t inum, char *out, uint32_t cap) {
    FS_SHARED();
    if (!g_group_desc || cap < 2) return false;
    PATH_BUF(tmp);
    uint32_t pos = MAX_PATH - 1;      /* built backwards from the end */
    tmp[pos] = 0;
    for (int depth = 0; !at_root(inum); depth++) {
        /* a mount's root is named by where it is mounted */
        uint32_t mp = mnt_up(inum);
        if (mp != inum) {
            if (depth > MAX_PATH) return false;
            inum = mp;
            continue;
        }
        if (inum == EXT2_ROOT_INO) return false;    /* reached the real root: outside */
        Ext2Inode dir, parent;
        uint32_t pinum;
        char name[MAX_FILENAME];
        if (depth > MAX_PATH || !ext2_read_inode(inum, &dir) || (dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return false;
        if (!ext2_dir_lookup(&dir, "..", &pinum, NULL) || !ext2_read_inode(pinum, &parent)) return false;
        if (!ext2_dir_name_of(&parent, inum, name, sizeof(name))) return false;
        uint32_t nl = str_len_local(name);
        if (nl + 1 > pos) return false;
        pos -= nl;
        for (uint32_t i = 0; i < nl; i++) tmp[pos + i] = name[i];
        tmp[--pos] = '/';
        inum = pinum;
    }
    if (tmp[pos] == 0) tmp[--pos] = '/';
    uint32_t len = MAX_PATH - 1 - pos;
    if (len + 1 > cap) return false;
    for (uint32_t i = 0; i <= len; i++) out[i] = tmp[pos + i];
    return true;
}

/* ============================================================
 * Directory entry insertion
 * ============================================================ */

static inline uint32_t dir_entry_min_len(uint32_t name_len) {
    uint32_t v = sizeof(Ext2DirEntry) + name_len;
    return (v + 3) & ~3u;
}

/* Adds a directory entry for `child_inum` named `name` into `dir`.
   Space strategy (matching the exact conventions observed in real
   mke2fs-created calibration images):
     1. a deleted entry (inode==0) whose rec_len fits -- reuse in place;
     2. a live donor entry with enough spare rec_len -- shrink the
        donor to its own minimum, insert into the freed slack;
     3. otherwise extend the last entry of a block that still has room
        to the end of that block, or append a brand-new directory data
        block.
   The parent's on-disk inode (i_size/i_mtime) is written back here so
   no caller has to remember to. */
static void dir_touch(uint32_t inum, Ext2Inode *dir);
static bool ext2_dir_add_entry_impl(uint32_t dir_inum, Ext2Inode *dir,
                        const char *name, uint32_t child_inum, uint8_t child_type) {
    if (!g_group_desc || !dir || !name) return false;

    uint32_t nlen = str_len_local(name);
    if (nlen == 0 || nlen > 255) return false;
    uint32_t needed = dir_entry_min_len(nlen);

    uint8_t *block_buf = (uint8_t *)kmalloc(g_block_size);
    if (!block_buf) return false;

    uint32_t consumed = 0;
    for (uint32_t lb = 0; consumed < dir->i_size; lb++) {
        uint32_t phys = ext2_resolve_block(dir, lb, false);
        if (!phys) break;
        if (!ext2_read_block(phys, block_buf)) break;
        consumed += g_block_size;

        uint32_t off = 0;
        while (off + sizeof(Ext2DirEntry) <= g_block_size) {
            Ext2DirEntry *ent = (Ext2DirEntry *)(block_buf + off);
            if (ent->rec_len < sizeof(Ext2DirEntry) ||
                off + ent->rec_len > g_block_size ||
                (ent->rec_len & 3)) {
                break;
            }

            if (ent->inode == 0 && ent->rec_len >= needed) {
                /* reuse a fully-deleted entry's space */
                ent->inode = child_inum;
                ent->file_type = child_type;
                ent->name_len = (uint8_t)nlen;
                /* keep its full rec_len: slack stays absorbed here */
                char *dst = (char *)(block_buf + off + sizeof(Ext2DirEntry));
                for (uint32_t i = 0; i < nlen; i++) dst[i] = name[i];
                bool ok = ext2_write_block(phys, block_buf);
                kfree(block_buf);
                if (ok) dir_touch(dir_inum, dir);
                return ok;
            }

            if (ent->inode != 0) {
                uint32_t my_min = dir_entry_min_len(ent->name_len);
                if (ent->rec_len - my_min >= needed) {
                    uint16_t slack = (uint16_t)(ent->rec_len - my_min);
                    ent->rec_len = (uint16_t)my_min;
                    uint8_t *ins = block_buf + off + my_min;
                    Ext2DirEntry *ne = (Ext2DirEntry *)ins;
                    ne->inode = child_inum;
                    ne->rec_len = slack;
                    ne->name_len = (uint8_t)nlen;
                    ne->file_type = child_type;
                    char *dst = (char *)(ins + sizeof(Ext2DirEntry));
                    for (uint32_t i = 0; i < nlen; i++) dst[i] = name[i];
                    bool ok = ext2_write_block(phys, block_buf);
                    kfree(block_buf);
                    if (ok) dir_touch(dir_inum, dir);
                    return ok;
                }
            }

            off += ent->rec_len;
        }
    }
    kfree(block_buf);

    /* No existing slack anywhere: append a new block to the directory. */
    if (dir->i_size % g_block_size != 0) return false; /* only append at block granularity */
    uint32_t new_lb = dir->i_size / g_block_size;
    uint32_t phys = ext2_resolve_block(dir, new_lb, true);
    if (!phys) return false;

    uint8_t *nb = (uint8_t *)kmalloc(g_block_size);
    if (!nb) return false;
    memset(nb, 0, g_block_size);
    Ext2DirEntry *ne = (Ext2DirEntry *)nb;
    ne->inode = child_inum;
    ne->rec_len = (uint16_t)g_block_size; /* sole entry absorbs the whole block */
    ne->name_len = (uint8_t)nlen;
    ne->file_type = child_type;
    char *dst = (char *)(nb + sizeof(Ext2DirEntry));
    for (uint32_t i = 0; i < nlen; i++) dst[i] = name[i];

    bool ok = ext2_write_block(phys, nb);
    kfree(nb);
    if (!ok) return false;

    dir->i_size += g_block_size;
    dir_touch(dir_inum, dir);
    return true;
}

/* ============================================================
 * mkdir
 * ============================================================ */

/* Creates a real subdirectory of `parent`: fresh inode (mode 0755,
   links_count=2), one data block holding the "." and ".." entries
   (exactly like mke2fs lays them out), entry insertion into the
   parent, parent's i_links_count bump for the new ".." back-pointer,
   and the group descriptor's own bg_used_dirs_count bookkeeping
   (skipping that last one is precisely what e2fsck flags as
   "Directories count wrong for group #0"). */
bool ext2_mkdir(uint32_t parent_inum, Ext2Inode *parent, const char *name) {
    FS_GUARD();
    if (!g_group_desc || !parent || !name) return false;
    if (!may_write_dir(parent)) return false;

    uint32_t exist_inum;
    uint8_t  exist_type;
    if (ext2_dir_lookup(parent, name, &exist_inum, &exist_type)) return false;

    uint32_t new_inum = ext2_alloc_inode();
    if (new_inum == 0) return false;

    Ext2Inode nd;
    memset(&nd, 0, sizeof(nd));
    nd.i_mode = EXT2_S_IFDIR | 0755;
    nd.i_links_count = 2; /* parent's entry + its own "." */
    nd.i_uid = (uint16_t)current_uid_or_root();
    nd.i_gid = (uint16_t)current_gid_or_root();
    uint32_t now = (uint32_t)rtc_get_unix_time();
    nd.i_atime = now;
    nd.i_ctime = now;
    nd.i_mtime = now;

    uint32_t data_blk = ext2_alloc_block();
    if (!data_blk) {
        ext2_free_inode(new_inum);
        return false;
    }
    nd.i_block[0] = data_blk;
    nd.i_size = g_block_size;
    nd.i_blocks = g_sectors_per_block;

    uint8_t *blk = (uint8_t *)kmalloc(g_block_size);
    if (!blk) {
        ext2_free_block(data_blk);
        ext2_free_inode(new_inum);
        return false;
    }
    memset(blk, 0, g_block_size);

    Ext2DirEntry *dot = (Ext2DirEntry *)blk;
    dot->inode = new_inum;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = EXT2_FT_DIR;
    blk[8] = '.';

    Ext2DirEntry *dotdot = (Ext2DirEntry *)(blk + 12);
    dotdot->inode = parent_inum;
    dotdot->rec_len = (uint16_t)(g_block_size - 12); /* ".." absorbs to block end */
    dotdot->name_len = 2;
    dotdot->file_type = EXT2_FT_DIR;
    blk[12 + 8] = '.';
    blk[12 + 9] = '.';

    bool ok = ext2_write_block(data_blk, blk);
    kfree(blk);
    if (!ok || !ext2_write_inode(new_inum, &nd)) {
        ext2_free_block(data_blk);
        ext2_free_inode(new_inum);
        return false;
    }

    if (!ext2_dir_add_entry(parent_inum, parent, name, new_inum, EXT2_FT_DIR)) {
        ext2_free_block(data_blk);
        ext2_free_inode(new_inum);
        return false;
    }

    parent->i_links_count++; /* the new subdirectory's ".." now points back here */
    ext2_write_inode(parent_inum, parent);

    uint32_t new_inode_group = (new_inum - 1) / g_sb.s_inodes_per_group;
    ALLOC_GUARD();
    g_group_desc[new_inode_group].bg_used_dirs_count++;
    g_gdt_dirty = true;

    return true;
}

/* ---------------- unlink (file delete) ---------------- */

/* The blocks of the file at logical index >= first under the table *slot,
   `depth` levels of tables deep, whose first entry is block `start`; the
   table itself too once it is empty. Freed blocks are taken off *blocks. */
static void free_tree(uint32_t *slot, int depth, uint64_t start, uint64_t first, uint32_t *blocks) {
    if (!*slot) return;
    if (depth == 0) {
        if (start < first) return;
        ext2_free_block(*slot);
        *slot = 0;
        *blocks -= g_sectors_per_block;
        return;
    }
    const uint32_t ppb = g_block_size / 4;
    uint64_t span = 1;                    /* blocks under one entry */
    for (int i = 1; i < depth; i++) span *= ppb;
    if (start + span * ppb <= first) return;                /* wholly kept */
    uint32_t *tbl = (uint32_t *)kmalloc(g_block_size);
    if (!tbl) return;
    if (ext2_read_block(*slot, tbl)) {
        bool any = false, changed = false;
        for (uint32_t i = 0; i < ppb; i++) {
            if (!tbl[i]) continue;
            if (start + (i + 1) * span > first) {
                free_tree(&tbl[i], depth - 1, start + i * span, first, blocks);
                changed = true;
            }
            if (tbl[i]) any = true;
        }
        if (!any) free_tree(slot, 0, 0, 0, blocks);
        else if (changed) ext2_write_block(*slot, tbl);
    }
    kfree(tbl);
}

/* Free the data blocks at logical index >= first (and the indirect blocks
   left empty), keeping i_blocks exact. */
static void ext2_free_blocks_from(Ext2Inode *inode, uint32_t first) {
    /* Only files, directories and long symlinks have blocks. In a short
       symlink i_block[] is the target's text, in a device node its number:
       taken for block numbers, "...-57" freed block 0x3735, whoever's it
       was, and a new file then wrote over inodes and tables. */
    const uint16_t type = inode->i_mode & EXT2_S_IFMT;
    if (type != EXT2_S_IFREG && type != EXT2_S_IFDIR && !(type == EXT2_S_IFLNK && inode->i_blocks)) return;
    const uint64_t ppb = g_block_size / 4;
    uint32_t blocks = inode->i_blocks;
    uint32_t top[15];
    memcpy(top, inode->i_block, sizeof top);
    for (uint32_t i = 0; i < 12; i++) free_tree(&top[i], 0, i, first, &blocks);
    free_tree(&top[12], 1, 12, first, &blocks);
    free_tree(&top[13], 2, 12 + ppb, first, &blocks);
    free_tree(&top[14], 3, 12 + ppb + ppb * ppb, first, &blocks);
    memcpy(inode->i_block, top, sizeof top);
    inode->i_blocks = blocks;
}

static void ext2_free_all_blocks(const Ext2Inode *inode) {
    Ext2Inode gone = *inode;
    ext2_free_blocks_from(&gone, 0);
}

/* Inodes held by lazy file mappings (kernel/vma.c VmaFile) and by open
   files (VFS_F_PINNED). Unlinking such a file removes its name only; the
   inode and its blocks stay until the last mapping or fd goes: the close()
   frees them, or for a mapping the flusher thread (its last unpin can
   happen in the scheduler's reaper, no place for disk I/O). Without this, a mapped file's inode was
   freed at unlink and could be reused: untouched pages of the old mapping
   then read another file; and a file created, unlinked and then sized
   through its fd (mkstemp + unlink, Qt's Wayland keymap) was already
   gone. */
typedef struct Pin { struct Pin *next; uint32_t inum, refs; bool orphan; } Pin;
#define PIN_BUCKETS 1024
static Pin *g_pins[PIN_BUCKETS];          /* as many as there are files in use (it was a table of 4096: a
                                             program saving files fast enough filled it with deleted
                                             ones, and nothing in the system could be opened) */
static uint32_t g_pins_idle;              /* orphans without a holder: work for the flusher */
static Spinlock g_pins_lock = SPINLOCK_INIT("inodes in use");

static Pin **pin_slot(uint32_t inum) {    /* (g_pins_lock held) */
    Pin **p = &g_pins[inum % PIN_BUCKETS];
    while (*p && (*p)->inum != inum) p = &(*p)->next;
    return p;
}

/* false: out of memory. (The inode cannot go meanwhile: the caller found it
   in this hold of g_fs_lock, or has it pinned already) */
bool ext2_pin_inode(uint32_t inum) {
    Pin *fresh = NULL;
    for (;;) {
        uint64_t f = spin_lock_irqsave(&g_pins_lock);
        Pin **slot = pin_slot(inum), *p = *slot;
        if (!p && fresh) { *slot = p = fresh; fresh = NULL; }
        if (p) {
            if (p->orphan && !p->refs) g_pins_idle--;
            p->refs++;
        }
        spin_unlock_irqrestore(&g_pins_lock, f);
        if (p) { if (fresh) kfree(fresh); return true; }
        fresh = (Pin *)kmalloc(sizeof(Pin));
        if (!fresh) return false;
        *fresh = (Pin){ .inum = inum };
    }
}

static void ext2_destroy_inode(uint32_t inum, Ext2Inode *inode);

/* a deleted file nobody holds: gone for good */
static void pin_reap(uint32_t inum) {
    FS_GUARD();
    uint64_t f = spin_lock_irqsave(&g_pins_lock);
    Pin **slot = pin_slot(inum), *p = *slot;
    if (p && p->orphan && !p->refs) { *slot = p->next; g_pins_idle--; }
    else p = NULL;                         /* (held again, or somebody else's done) */
    spin_unlock_irqrestore(&g_pins_lock, f);
    if (!p) return;
    kfree(p);
    Ext2Inode inode;
    if (ext2_read_inode(inum, &inode)) ext2_destroy_inode(inum, &inode);
}

/* now: a deleted file goes at once with its last holder (close()); else the
   flusher does it, for callers that should not wait for a disk */
static void unpin(uint32_t inum, bool now) {
    Pin *gone = NULL;
    bool reap = false;
    uint64_t f = spin_lock_irqsave(&g_pins_lock);
    Pin **slot = pin_slot(inum), *p = *slot;
    if (p && p->refs && !--p->refs) {
        if (!p->orphan) { *slot = p->next; gone = p; }
        else { g_pins_idle++; reap = true; }
    }
    spin_unlock_irqrestore(&g_pins_lock, f);
    if (gone) kfree(gone);
    if (reap && now && !krw_shared(&g_fs_lock)) pin_reap(inum);
}
void ext2_unpin_inode(uint32_t inum) { unpin(inum, false); }

/* the last name went: does somebody hold the inode yet? Then it goes with
   the last of them. */
static bool pin_orphan(uint32_t inum) {
    uint64_t f = spin_lock_irqsave(&g_pins_lock);
    Pin *p = *pin_slot(inum);
    if (p) p->orphan = true;
    spin_unlock_irqrestore(&g_pins_lock, f);
    return p != NULL;
}

/* flusher thread: free orphaned inodes nothing maps any more */
static void ext2_reap_orphans(void) {
    for (int b = 0; b < PIN_BUCKETS && __atomic_load_n(&g_pins_idle, __ATOMIC_RELAXED); ) {
        uint32_t inum = 0;
        uint64_t f = spin_lock_irqsave(&g_pins_lock);
        for (const Pin *p = g_pins[b]; p && !inum; p = p->next) if (p->orphan && !p->refs) inum = p->inum;
        spin_unlock_irqrestore(&g_pins_lock, f);
        if (inum) pin_reap(inum);
        else b++;
    }
}

/* The entry called `name` in dir, wherever it is (only the first twelve
   blocks were looked at: past 48 KB of names nothing could be removed, and a
   rename left two names for one inode). Its block is in buf, at block
   *blk; its offset there in *off, the one before it in *prev (~0: none). */
static bool dir_find(Ext2Inode *dir, const char *name, uint8_t *buf, uint32_t *blk, uint32_t *off, uint32_t *prev) {
    const uint32_t nl = str_len_local(name);
    for (uint32_t lb = 0; (uint64_t)lb * g_block_size < dir->i_size; lb++) {
        uint32_t phys = ext2_resolve_block(dir, lb, false);
        if (!phys || !ext2_read_block(phys, buf)) continue;
        uint32_t before = ~0u;
        for (uint32_t o = 0; o + sizeof(Ext2DirEntry) <= g_block_size; ) {
            const Ext2DirEntry *e = (const Ext2DirEntry *)(buf + o);
            if (e->rec_len < sizeof(Ext2DirEntry) || o + e->rec_len > g_block_size || (e->rec_len & 3)) break;
            if (e->inode && e->name_len == nl) {
                const char *nm = (const char *)(buf + o + sizeof(Ext2DirEntry));
                uint32_t k = 0;
                while (k < nl && nm[k] == name[k]) k++;
                if (k == nl) { *blk = phys; *off = o; *prev = before; return true; }
            }
            before = o;
            o += e->rec_len;
        }
    }
    return false;
}

static uint8_t mode_to_ft(uint16_t mode) {
    switch (mode & EXT2_S_IFMT) {
    case EXT2_S_IFREG: return EXT2_FT_REG;
    case EXT2_S_IFDIR: return EXT2_FT_DIR;
    case EXT2_S_IFLNK: return EXT2_FT_LNK;
    case EXT2_S_IFSOCK: return EXT2_FT_SOCK;
    case 0x2000: return 3;                /* a character device */
    case 0x6000: return 4;                /* a block device */
    case 0x1000: return 5;                /* a FIFO */
    }
    return EXT2_FT_UNKNOWN;
}

/* `name` in dir leads to inum from now on */
static bool dir_set(Ext2Inode *dir, const char *name, uint32_t inum, uint8_t ft) {
    uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
    if (!buf) return false;
    uint32_t blk, off, prev;
    bool ok = dir_find(dir, name, buf, &blk, &off, &prev);
    if (ok) {
        Ext2DirEntry *e = (Ext2DirEntry *)(buf + off);
        e->inode = inum;
        e->file_type = ft;
        ok = ext2_write_block(blk, buf);
    }
    kfree(buf);
    return ok;
}

/* `name` out of dir: its space goes to the entry before it, or stays an
   unused entry at the block's start. The inode it led to, 0: not there. */
static uint32_t dir_take(Ext2Inode *dir, const char *name) {
    uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
    if (!buf) return 0;
    uint32_t blk, off, prev, inum = 0;
    if (dir_find(dir, name, buf, &blk, &off, &prev)) {
        Ext2DirEntry *e = (Ext2DirEntry *)(buf + off);
        inum = e->inode;
        if (prev != ~0u) {
            Ext2DirEntry *b = (Ext2DirEntry *)(buf + prev);
            b->rec_len = (uint16_t)(b->rec_len + e->rec_len);
        } else e->inode = 0;
        if (!ext2_write_block(blk, buf)) inum = 0;
    }
    kfree(buf);
    return inum;
}

/* nothing in it but "." and ".." */
static bool dir_empty(Ext2Inode *dir) {
    uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
    if (!buf) return false;
    bool empty = true;
    for (uint32_t lb = 0; empty && (uint64_t)lb * g_block_size < dir->i_size; lb++) {
        uint32_t phys = ext2_resolve_block(dir, lb, false);
        if (!phys) continue;
        if (!ext2_read_block(phys, buf)) { empty = false; break; }
        for (uint32_t o = 0; o + sizeof(Ext2DirEntry) <= g_block_size; ) {
            const Ext2DirEntry *e = (const Ext2DirEntry *)(buf + o);
            if (e->rec_len < sizeof(Ext2DirEntry) || o + e->rec_len > g_block_size || (e->rec_len & 3)) break;
            const char *nm = (const char *)(buf + o + sizeof(Ext2DirEntry));
            bool dots = (e->name_len == 1 && nm[0] == '.') || (e->name_len == 2 && nm[0] == '.' && nm[1] == '.');
            if (e->inode && !dots) { empty = false; break; }
            o += e->rec_len;
        }
    }
    kfree(buf);
    return empty;
}

/* a directory's contents changed: its times say so (icon, font and plug-in
   caches look there for what is new) */
static void dir_touch(uint32_t inum, Ext2Inode *dir) {
    dir->i_mtime = dir->i_ctime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(inum, dir);
}

/* One name less leads to the inode; without any it goes, now or when the
   last who holds it (an open file, a mapping, a mount) lets go. An (empty)
   directory loses its own "." too: it is gone. */
static void drop_link(uint32_t inum, Ext2Inode *ip) {
    if (ip->i_links_count > 0) ip->i_links_count--;
    if ((ip->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        ip->i_links_count = 0;
        ALLOC_GUARD();
        uint32_t g = (inum - 1) / g_sb.s_inodes_per_group;
        if (g_group_desc[g].bg_used_dirs_count > 0) g_group_desc[g].bg_used_dirs_count--;
        g_gdt_dirty = true;
    }
    if (ip->i_links_count == 0 && !pin_orphan(inum)) { ext2_destroy_inode(inum, ip); return; }
    ip->i_ctime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(inum, ip);
}

/* (the directory's own checks are the caller's) */
static bool ext2_unlink_impl(uint32_t dir_inum, Ext2Inode *dir, const char *name) {
    uint32_t inum = dir_take(dir, name);
    if (!inum) return false;
    dir_touch(dir_inum, dir);
    Ext2Inode target;
    if (ext2_read_inode(inum, &target)) drop_link(inum, &target);
    return true;
}

/* Free an inode with no links left: its blocks, then the inode itself. */
static void ext2_destroy_inode(uint32_t found_inode, Ext2Inode *inode) {
    pcache_drop_inode(found_inode);
    Ext2Inode target = *inode;
    ext2_free_all_blocks(&target);
    /* Real bug found via independent e2fsck cross-check (see
       Phase 20 plan writeup): freeing the bitmap bit alone
       left the on-disk inode struct still looking like a
       real, populated file (nonzero i_links_count, real block
       pointers) -- e2fsck correctly flagged this as an
       "unattached inode" plus bitmap inconsistencies, since it
       trusts the inode table's own content over the bitmap.
       A real ext2 delete zeroes the inode and stamps i_dtime;
       do the same before releasing the bitmap bit. */
    Ext2Inode empty;
    memset(&empty, 0, sizeof(empty));
    empty.i_dtime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(found_inode, &empty);
    ext2_free_inode(found_inode);
}

/* ---------------- fast symlinks ---------------- */

/* Real ext2 optimization, reused here deliberately (not a shortcut):
   a symlink target shorter than the 60 bytes available across
   i_block[0..14] is stored inline in the inode itself, no data block
   allocated at all -- exactly matching what real mke2fs-created
   filesystems do, confirmed against the ext2 spec's own documented
   convention, not invented. Longer targets fall back to a normal
   single data block (this OS's own paths are always short). */
bool ext2_create_symlink(uint32_t dir_inum, Ext2Inode *dir, const char *name, const char *target) {
    FS_GUARD();
    if (!may_write_dir(dir)) return false;
    uint32_t target_len = 0;
    while (target[target_len]) target_len++;

    uint32_t new_inum = ext2_alloc_inode();
    if (new_inum == 0) return false;

    Ext2Inode link;
    memset(&link, 0, sizeof(link));
    link.i_mode = EXT2_S_IFLNK | 0777;
    link.i_links_count = 1;
    link.i_uid = (uint16_t)current_uid_or_root();
    link.i_gid = (uint16_t)current_gid_or_root();
    uint32_t now = (uint32_t)rtc_get_unix_time();
    link.i_atime = now;
    link.i_ctime = now;
    link.i_mtime = now;

    bool ok;
    if (target_len <= 59) {
        /* fast symlink: target bytes live inside i_block[] itself */
        uint8_t *inline_bytes = (uint8_t *)&link.i_block[0];
        for (uint32_t i = 0; i < target_len; i++) inline_bytes[i] = (uint8_t)target[i];
        link.i_size = target_len;
        link.i_blocks = 0;
        ok = ext2_write_inode(new_inum, &link);
    } else {
        if (target_len >= g_block_size) { ext2_free_inode(new_inum); return false; }
        uint32_t blk = ext2_alloc_block();
        if (!blk) { ext2_free_inode(new_inum); return false; }
        uint8_t *buf = (uint8_t *)kmalloc(g_block_size);
        if (!buf) { ext2_free_block(blk); ext2_free_inode(new_inum); return false; }
        memset(buf, 0, g_block_size);
        for (uint32_t i = 0; i < target_len; i++) buf[i] = (uint8_t)target[i];
        ok = ext2_write_block(blk, buf);
        kfree(buf);
        if (!ok) { ext2_free_block(blk); ext2_free_inode(new_inum); return false; }
        link.i_block[0] = blk;
        link.i_size = target_len;
        link.i_blocks = g_sectors_per_block;
        ok = ext2_write_inode(new_inum, &link);
    }
    if (!ok) {
        ext2_free_inode(new_inum);
        return false;
    }

    ok = ext2_dir_add_entry(dir_inum, dir, name, new_inum, EXT2_FT_LNK);
    if (!ok) {
        /* entry insertion failed: roll the inode back so we don't leak it */
        Ext2Inode empty;
        memset(&empty, 0, sizeof(empty));
        empty.i_dtime = (uint32_t)rtc_get_unix_time();
        ext2_write_inode(new_inum, &empty);
        ext2_free_inode(new_inum);
    }
    return ok;
}

/* Reads a symlink's target into buf (NUL-terminated). Returns the
   length copied, 0 on failure. */
uint32_t ext2_read_symlink(const Ext2Inode *link, char *buf, uint32_t bufsize) {
    FS_SHARED();
    if (!link || !buf || bufsize == 0) return 0;

    uint32_t len = link->i_size;
    if (len > bufsize - 1) len = bufsize - 1;
    if (len == 0) { buf[0] = '\0'; return 0; }

    if (link->i_blocks == 0) {
        const uint8_t *inline_bytes = (const uint8_t *)&link->i_block[0];
        for (uint32_t i = 0; i < len; i++) buf[i] = (char)inline_bytes[i];
        buf[len] = '\0';
        return len;
    }

    if (!link->i_block[0]) return 0;
    uint8_t *blk = (uint8_t *)kmalloc(g_block_size);
    if (!blk) return 0;
    if (!ext2_read_block(link->i_block[0], blk)) { kfree(blk); return 0; }
    for (uint32_t i = 0; i < len; i++) buf[i] = (char)blk[i];
    buf[len] = '\0';
    kfree(blk);
    return len;
}

/* ============================================================
 * Path lookup (with real symlink resolution)
 * ============================================================ */

#define EXT2_LOOKUP_MAX_LINKS 40      /* as Linux */

static int lookup_from(uint32_t start_inum, const char *path, uint32_t *out_inum, Ext2Inode *out_inode, const void *ctx);

/* the outcome of a lookup, 0 or -errno: kept for the system call's answer */
static bool looked(int err) {
    Thread *t = sched_current();
    if (t) t->lookup_err = err;
    return err == 0;
}

/* Absolute paths start at the calling process's root (chroot()); ".."
   there stays there, and absolute symlink targets start there too.
   Mounts (kernel/sandbox.c): a mountpoint is stepped through to what is
   mounted there, ".." at a mount's root leads to the mountpoint's
   directory; the mount the lookup ends in is left in the thread
   (lookup_mnt, lookup_ro: read-only). */
static bool ext2_lookup_path(const char *path, uint32_t *out_inum, Ext2Inode *out_inode) {
    if (!path || path[0] != '/') return looked(-2);
    const void *ctx = NULL;
    uint32_t start = mnt_enter(sandbox_lookup_root(), &ctx);
    if (!start) return looked(-2);
    return looked(lookup_from(start, path, out_inum, out_inode, ctx));
}

/* the process's root as lookups start at it: the root inode, or what is
   mounted over it -- ".." at either stays there */
bool at_root(uint32_t ino) {
    FS_SHARED();
    uint32_t r = sandbox_lookup_root();
    if (ino == r) return true;
    const void *c = NULL;
    return mnt_enter(r, &c) == ino;
}

/* may the caller look names up in this directory (search permission)?
   The kernel's own file work (the root password, tmpfs bookkeeping) may */
static bool may_search(const Ext2Inode *dir) {
    Thread *t = sched_current();
    if (!t || !t->proc || t->fs_real_root) return true;
    return (vfs_perm_for(dir->i_uid, dir->i_gid, dir->i_mode) & 1) != 0;
}

static void lookup_done(const void *ctx) {
    Thread *t = sched_current();
    if (t) { t->lookup_mnt = ctx; t->lookup_ro = mnt_ro(ctx); }
}

static void work_free(char **p) { if (*p) kfree(*p); }

/* `path` from the directory `start_inum`; 0 or -errno. A symlink's target
   goes before what is left of the path, in `work`, and the walk goes on
   (each link was a call of its own: a chain of them ate the stack). */
static int lookup_from(uint32_t start_inum, const char *path, uint32_t *out_inum, Ext2Inode *out_inode, const void *ctx) {
    char *work __attribute__((cleanup(work_free))) = NULL;
    int links = 0;
    if (!path || !out_inum) return -2;

    uint32_t cur_inum = start_inum;
    Ext2Inode cur;
    if (!ext2_read_inode(cur_inum, &cur)) return -5;

    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        char comp[MAX_FILENAME];
        uint32_t clen = 0;
        while (*p && *p != '/') {
            if (clen >= MAX_FILENAME - 1) return -36;     /* -ENAMETOOLONG (it was cut: another file's name) */
            comp[clen++] = *p++;
        }
        comp[clen] = '\0';
        bool last = true;
        for (const char *q = p; *q; q++) {
            if (*q != '/') { last = false; break; }
        }

        uint32_t next_inum;
        uint8_t  next_type;
        /* only a directory has entries: a regular file's bytes were read as
           ones -- a file holding a made-up entry for the real root led out
           of any chroot */
        if ((cur.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -20;
        /* search permission on every directory walked through (there was
           none: a 0700 home was open to anyone who knew a name in it) */
        if (!may_search(&cur)) return -13;
        /* ".." at the process's root (or what is mounted over it): the root */
        if (comp[0] == '.' && comp[1] == '.' && !comp[2] && at_root(cur_inum)) {
            if (last) {
                *out_inum = cur_inum;
                if (out_inode) *out_inode = cur;
                lookup_done(ctx);
                return 0;
            }
            continue;
        }
        /* ".." at a mount's root: the directory holding its mountpoint
           (the real parent of what is mounted could be anywhere) */
        uint32_t up;
        if (comp[0] == '.' && comp[1] == '.' && !comp[2] && mnt_leave(cur_inum, &ctx, &up)) {
            cur_inum = up;
            if (!ext2_read_inode(cur_inum, &cur)) return -5;
            if (last) {
                *out_inum = cur_inum;
                if (out_inode) *out_inode = cur;
                lookup_done(ctx);
                return 0;
            }
            continue;
        }
        if (!ext2_dir_lookup_cached(cur_inum, &cur, comp, &next_inum, &next_type)) return -2;
        next_inum = mnt_enter(next_inum, &ctx);       /* a mountpoint: what is mounted */
        if (!next_inum) return -40;                   /* too many mounts stacked there */

        Ext2Inode next;
        if (!ext2_read_inode(next_inum, &next)) return -5;

        if ((next.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK) {
            /* an absolute target starts from the root again, a relative one
               from the directory holding the link */
            if (++links > EXT2_LOOKUP_MAX_LINKS) return -40;     /* -ELOOP */
            PATH_BUF(target);
            uint32_t tl = ext2_read_symlink(&next, target, MAX_PATH), rl = str_len_local(p);
            if (!tl) return -2;
            if (tl + rl >= 2 * MAX_PATH) return -36;
            bool fresh = !work;
            if (fresh && !(work = (char *)kmalloc(2 * MAX_PATH))) return -12;
            /* (what is left may lie in `work` already: moved from its far end when it moves up) */
            if (fresh || p > work + tl) for (uint32_t i = 0; i <= rl; i++) work[tl + i] = p[i];
            else for (uint32_t i = rl + 1; i-- > 0; ) work[tl + i] = p[i];
            for (uint32_t i = 0; i < tl; i++) work[i] = target[i];
            p = work;
            if (target[0] == '/') {
                ctx = NULL;
                cur_inum = mnt_enter(sandbox_lookup_root(), &ctx);
                if (!cur_inum) return -2;
                if (!ext2_read_inode(cur_inum, &cur)) return -5;
            }
            continue;
        }

        cur_inum = next_inum;
        cur = next;

        if (last) {
            *out_inum = cur_inum;
            if (out_inode) *out_inode = cur;
            lookup_done(ctx);
            return 0;
        }
    }

    *out_inum = cur_inum;
    if (out_inode) *out_inode = cur;
    lookup_done(ctx);
    return 0;
}

/* the mount a path's directory lies in (link and rename stay inside one) */
static const void *dir_mount(const char *path) {
    PATH_BUF(dir);
    char base[MAX_FILENAME];
    uint32_t i;
    Ext2Inode n;
    if (!split_path(path, dir, base) || !ext2_lookup_path(dir, &i, &n)) return (const void *)1;
    return sched_current()->lookup_mnt;
}

/* Does a change at `path` fall on a read-only mount? (self: the path's
   own mount; else, or when it does not exist, its directory's) */
static bool ro_path(const char *path, bool self) {
    if (!mnt_any_ro()) return false;
    uint32_t i;
    Ext2Inode n;
    if (self && ext2_lookup_path(path, &i, &n)) return sched_current()->lookup_ro;
    PATH_BUF(dir);
    char base[MAX_FILENAME];
    if (!split_path(path, dir, base)) return false;
    if (ext2_lookup_path(dir, &i, &n)) return sched_current()->lookup_ro;
    return false;
}

/* Like ext2_lookup_path, but a symlink as the LAST component is not
   followed (lstat, readlink, unlink, rename, link). Trailing slashes are
   ignored. *out_parent gets the directory holding it. */
static bool ext2_lookup_nofollow(const char *path, uint32_t *out_inum, Ext2Inode *out_inode,
                                 uint32_t *out_parent) {
    PATH_BUF(p); PATH_BUF(dir);
    char base[MAX_FILENAME];
    uint32_t n = str_len_local(path);
    if (!n || path[0] != '/') return looked(-2);
    if (n >= MAX_PATH) return looked(-36);
    str_copy(p, path);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    if (!split_path(p, dir, base)) return looked(-36);
    if (!base[0] || !str_compare(base, ".") || !str_compare(base, "..")) {
        if (out_parent) *out_parent = 0;
        return ext2_lookup_path(p, out_inum, out_inode);
    }
    uint32_t dinum;
    Ext2Inode d;
    if (!ext2_lookup_path(dir, &dinum, &d)) return false;
    if ((d.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return looked(-20);
    if (!may_search(&d)) return looked(-13);
    if (!ext2_dir_lookup_cached(dinum, &d, base, out_inum, NULL)) return looked(-2);
    if (out_parent) *out_parent = dinum;
    return looked(ext2_read_inode(*out_inum, out_inode) ? 0 : -5);
}

/* ============================================================
 * VfsNode filling
 * ============================================================ */

static void fill_node_from_inode(VfsNode *node, uint32_t inum,
                                 const Ext2Inode *inode, const char *name) {
    str_copy(node->name, name);
    node->size = isize(inode);
    node->is_dir = ((inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    /* first_cluster keeps its historical role as "what identifies this
       node downstream": real files carry their ext2 inode number here.
       Device sentinels (0xFFFFFFF0+) live far above any possible inode. */
    node->first_cluster = inum;
    node->readonly = (inode->i_mode & 0222) == 0;
    node->mode = inode->i_mode & 07777;
    node->uid = inode->i_uid;
    node->gid = inode->i_gid;
    node->mtime = inode->i_mtime;
}

/* ============================================================
 * VFS API -- init
 * ============================================================ */

bool vfs_init(void) {
    FS_GUARD();
    ahci_init();

    if (sata_port_num == -1 && !nvme_ok() && !ahci_live()) {
        serial_write_string("VFS Error: AHCI not initialized, cannot init VFS!\r\n");
        return false;
    }

    /* Find the root partition first (the disk is a real MBR-partitioned
       image: ESP + ext2 root), then mount ext2 inside it. */
    mbr_init();
    {
        extern void swap_init(uint32_t lba, uint32_t sectors);
        if (!ahci_live() && mbr_swap_partition_sectors()) swap_init(mbr_swap_partition_lba(), mbr_swap_partition_sectors());
    }
    return ext2_init();
}

/* ============================================================
 * VFS API -- file open / close
 * ============================================================ */

VfsFile *vfs_open(const char *path) {
    FS_GUARD();
    return vfs_open_flags(path, VFS_O_READ);
}

static VfsFile *alloc_device_file(const char *name, uint64_t size,
                                  bool readonly, uint32_t sentinel, uint32_t flags) {
    VfsFile *file = (VfsFile *)kmalloc(sizeof(VfsFile)); if (file) memset(file, 0, sizeof(VfsFile));
    if (!file) return NULL;
    str_copy(file->node.name, name);
    file->node.size = size;
    file->node.is_dir = false;
    file->node.readonly = readonly;
    file->node.mode = 0666;
    file->node.uid = 0;
    file->node.first_cluster = sentinel;
    file->offset = 0;
    file->current_cluster = 0;
    file->current_cluster_offset = 0;
    file->flags = flags;
    file->dir_entry_sector = 0;
    file->dir_entry_offset = 0;
    file->dirty = false;
    return file;
}

/* The display server's devices -- the keyboard, the pointer, the
   framebuffer: whoever reads them sees every key typed and the screen --
   and the raw USB stick (/dev/usb0: every byte on it, the filesystem's
   permissions bypassed).
   Root's only (on the host): the login manager and init open them and
   hand the fds to the display server they start. */
bool vfs_display_device_denied(const char *path) {
    if (str_compare(path, "/dev/input/kbd") != 0 && str_compare(path, "/dev/input/mice") != 0 &&
        str_compare(path, "/dev/fb0") != 0 && str_compare(path, "/dev/usb0") != 0 &&
        str_compare(path, "/proc/sysrq-trigger") != 0 && str_compare(path, "/dev/kmsg") != 0 &&
        str_compare(path, "/dev/wifi") != 0) return false;
    Thread *t = sched_current();
    Process *p = t ? t->proc : NULL;
    return p && p->pid != 0 && !(p->uid == 0 && !p->userns);
}

/* While a program holds /dev/fb0 (wynvt, classic Zerp) the screen is its:
   the kernel console stops drawing its own text into the same pixels.
   Every fd's wrapper counts (open, kfile_get(), vfs_close()). */
static volatile int g_fb0_holders;
void fb0_hold(int delta)
{
    extern bool g_quiet_console;
    int n = __atomic_add_fetch(&g_fb0_holders, delta, __ATOMIC_ACQ_REL);
    for (int now; ; n = now) {                 /* (two at once: the later count is what stays) */
        __atomic_store_n(&g_quiet_console, n > 0, __ATOMIC_SEQ_CST);
        now = __atomic_load_n(&g_fb0_holders, __ATOMIC_SEQ_CST);
        if (now == n) break;
    }
}

/* The GPU's nodes: outside the filesystem's mutex -- nothing of the disk's,
   and opening one takes the driver's mutex, which closed a circle (GPU -> a
   fault -> filesystem -> GPU). NULL: another path. */
static VfsFile *open_drm(const char *path, uint32_t flags) {
    if (vfs_display_device_denied(path)) return NULL;
    /* DRM nodes (drivers/video/virtgpu_drm.c): ioctl/mmap-only devices */
    if (str_compare(path, "/dev/dri/renderD128") == 0) {
        VfsFile *f = alloc_device_file("renderD128", 0, false, DRM_DEV_RENDER, flags);
        /* the Intel GPU's when it is up (drivers/gpu/i915_uapi.c), else virtio-gpu's */
        extern bool i915_ready(void);
        extern uint32_t i915_open_client(void);
        if (f) f->current_cluster = i915_ready() ? i915_open_client() : drm_open_client();
        /* no room for another client: said, or Mesa takes the card for a plain screen and draws by the CPU */
        if (f && i915_ready() && !f->current_cluster) { kfree(f); return NULL; }
        return f;
    }
    if (str_compare(path, "/dev/dri/card0") == 0) {
        VfsFile *f = alloc_device_file("card0", 0, false, DRM_DEV_CARD, flags);
        extern uint32_t drm_open_card(void);
        if (f) f->current_cluster = drm_open_card();
        return f;
    }
    return NULL;
}

/* what may make a file or empty one is alone; other opens are not */
static inline KRwLock *fs_open_begin(uint32_t flags) {
    if (flags & (VFS_O_CREATE | VFS_O_TRUNC)) krw_lock(&g_fs_lock); else krw_lock_shared(&g_fs_lock);
    return &g_fs_lock;
}
static inline void fs_open_end(KRwLock **l) { krw_unlock_shared(*l); }     /* (either kind) */
#define FS_OPEN(flags) KRwLock *_fs_open __attribute__((cleanup(fs_open_end), unused)) = fs_open_begin(flags)

static VfsFile *vfs_open_flags_raw(const char *path, uint32_t flags) {
    FS_OPEN(flags);
    if (vfs_display_device_denied(path)) return NULL;
    /* Device nodes first -- exact or suffix match (handles relative
       paths), byte-identical behavior to the previous FAT32 driver. */
    if (str_compare(path, "/dev/fb0") == 0) {
        extern BootInfo *g_boot_info;
        VfsFile *f = alloc_device_file("fb0",
                                       g_boot_info ? (g_boot_info->fb_pitch * g_boot_info->fb_height) : 0,
                                       false, DEV_FB0, flags);
        if (f) fb0_hold(1);
        return f;
    }
    if (str_compare(path, "/dev/input/mice") == 0) {
        return alloc_device_file("mice", 0, false, DEV_MICE, flags);
    }
    if (str_compare(path, "/dev/input/kbd") == 0) {
        return alloc_device_file("kbd", 0, false, DEV_KBD, flags);
    }
    if (str_compare(path, "/proc/sysrq-trigger") == 0)
        return alloc_device_file("sysrq-trigger", 0, false, DEV_SYSRQ, flags);
    if (str_compare(path, "/dev/kmsg") == 0)
        return alloc_device_file("kmsg", 0, false, DEV_KMSG, flags);
    if (str_compare(path, "/dev/wynhw") == 0)          /* kernel/hwdev.c: root's, checked on use */
        return alloc_device_file("wynhw", 0, false, DEV_HW, flags);
    if (str_compare(path, "/dev/usb0") == 0) {
        if (!usb_storage_ready()) return NULL;
        uint64_t bytes = usb_storage_sectors() * usb_storage_sector_size();
        return alloc_device_file("usb0", bytes, false, DEV_USB0, flags);
    }
    if (str_compare(path, "/dev/tty") == 0) {
        return alloc_device_file("tty", 0, false, DEV_TTY, flags);
    }

    /* git-port regression fix carried over verbatim: git's own die()
       setup unconditionally opens /dev/null for redirects; with no
       device backing it at all that open() failed and whatever git did
       next hung indefinitely. Real /dev/null semantics: writes discard
       everything, reads always return EOF immediately (see the
       DEV_NULL branches in vfs_read/vfs_write below). */
    if (str_compare(path, "/dev/null") == 0) {
        return alloc_device_file("null", 0, false, DEV_NULL, flags);
    }

    /* the panel's backlight (drivers/gpu/i915_display.c), as Linux's sysfs
       shows it: brightness (read, write a number), actual_brightness,
       max_brightness. Not there without one. */
    if (str_compare(path, "/sys/class/backlight/intel_backlight/brightness") == 0 ||
        str_compare(path, "/sys/class/backlight/intel_backlight/actual_brightness") == 0 ||
        str_compare(path, "/sys/class/backlight/intel_backlight/max_brightness") == 0) {
        extern uint32_t i915_backlight_max(void);
        if (!i915_backlight_max()) return NULL;
        bool mx = path[37] == 'm';     /* ".../intel_backlight/" is 37 characters */
        return alloc_device_file(mx ? "max_brightness" : "brightness", 0, false, mx ? DEV_BL_MAX : DEV_BACKLIGHT, flags);
    }

    /* the firmware's power side (drivers/acpi/uacpi/wynland_power.c): the
       battery and the charger as Linux's power_supply class, the lid, the
       events, the platform profile. Each only there when the firmware has
       it (a desktop: no battery, no lid). */
    {
        const char *ps = "/sys/class/power_supply/";
        uint32_t i = 0;
        while (ps[i] && path[i] == ps[i]) i++;
        if (!ps[i]) {
            extern int acpi_ps_attr(const char *rel, char *out, int cap);
            char t[640];
            const char *rel = path + i;
            if (str_len_local(rel) >= MAX_FILENAME || acpi_ps_attr(rel, t, sizeof t) < 0) return NULL;
            return alloc_device_file(rel, 0, false, DEV_PS, flags);
        }
    }
    if (str_compare(path, "/dev/acpi") == 0) {
        extern uint64_t acpi_event_head(void);
        extern bool uacpi_ready(void);
        if (!uacpi_ready()) return NULL;
        VfsFile *f = alloc_device_file("acpi", 0, false, DEV_ACPIEV, flags);
        if (f) f->offset = acpi_event_head();      /* (only what comes after) */
        return f;
    }
    {
        const char *lp = "/proc/acpi/button/lid/";
        uint32_t i = 0;
        while (lp[i] && path[i] == lp[i]) i++;
        if (!lp[i]) {
            extern const char *acpi_lid_name(void);
            extern int acpi_lid_state(char *out, int cap);
            const char *nm = acpi_lid_name();
            uint32_t k = 0;
            while (nm[k] && path[i + k] == nm[k]) k++;
            char t[32];
            if (!nm[0] || nm[k] || str_compare(path + i + k, "/state") != 0 || acpi_lid_state(t, sizeof t) < 0) return NULL;
            return alloc_device_file("state", 0, false, DEV_LID, flags);
        }
    }
    {
        /* the firmware's tables, as Linux's (acpidump's, iasl's DSDT) */
        const char *tp = "/sys/firmware/acpi/tables/";
        uint32_t i = 0;
        while (tp[i] && path[i] == tp[i]) i++;
        if (!tp[i]) {
            extern long long acpi_table_size(const char *name);
            extern bool uacpi_ready(void);
            long long n;
            if (!uacpi_ready() || str_len_local(path + i) > 8 || (n = acpi_table_size(path + i)) < 0) return NULL;
            return alloc_device_file(path + i, (uint32_t)n, true, DEV_ACPITBL, flags);
        }
    }
    if (str_compare(path, "/sys/firmware/acpi/asus_wmi") == 0) {
        extern int acpi_asus_wmi_get(char *out, int cap);
        char t[48];
        if (acpi_asus_wmi_get(t, sizeof t) < 0) return NULL;
        return alloc_device_file("asus_wmi", 0, false, DEV_ASUSWMI, flags);
    }
    if (str_compare(path, "/sys/firmware/acpi/platform_profile") == 0 ||
        str_compare(path, "/sys/firmware/acpi/platform_profile_choices") == 0) {
        extern int acpi_platform_profile_get(char *out, int cap);
        char t[32];
        if (acpi_platform_profile_get(t, sizeof t) < 0) return NULL;
        bool ch = path[35] == '_';                  /* "/sys/firmware/acpi/platform_profile" is 35 characters */
        return alloc_device_file(ch ? "platform_profile_choices" : "platform_profile", 0, false, ch ? DEV_PROFILES : DEV_PROFILE, flags);
    }

    /* the CPU's temperature (kernel/cputemp.c) as Linux's first thermal
       zone: temp in millidegrees, type. Not there without a sensor. */
    if (str_compare(path, "/sys/class/thermal/thermal_zone0/temp") == 0 ||
        str_compare(path, "/sys/class/thermal/thermal_zone0/type") == 0) {
        extern bool cpu_temp_mdeg(int32_t *out);
        int32_t t;
        if (!cpu_temp_mdeg(&t)) return NULL;
        bool ty = path[33] == 't' && path[34] == 'y';   /* ".../thermal_zone0/" is 33 characters */
        return alloc_device_file(ty ? "type" : "temp", 0, false, ty ? DEV_THERM_TYPE : DEV_THERM, flags);
    }

    /* /dev/dsp: the HD Audio output (drivers/sound/hda.c), OSS style */
    if (str_compare(path, "/dev/dsp") == 0) {
        extern bool hda_present(void);
        extern void hda_dsp_open(void);
        if (!hda_present()) return NULL;
        hda_dsp_open();
        return alloc_device_file("dsp", 0, false, DEV_DSP, flags);
    }

    /* /dev/wifi: the Wi-Fi card's commands and events (root's: the keys go through it) */
    if (str_compare(path, "/dev/wifi") == 0) {
        extern bool iwx_dev_present(void);
        if (!iwx_dev_present()) return NULL;
        return alloc_device_file("wifi", 0, false, DEV_WIFI, flags);
    }

    if (str_compare(path, "/dev/zero") == 0) {
        return alloc_device_file("zero", 0, false, DEV_ZERO, flags);
    }

    /* Real /dev/urandom|/dev/random semantics for this driver v1:
       reads return zeros (getrandom syscall is the real entropy source
       elsewhere); writes silently succeed. */
    if (str_compare(path, "/dev/urandom") == 0 ||
        str_compare(path, "/dev/random")  == 0) {
        return alloc_device_file("urandom", 0, false, DEV_URANDOM, flags);
    }

    uint32_t inum;
    Ext2Inode inode;
    /* O_EXCL: the file is made here or not opened at all, decided under the
       lock (two programs both "made" one lock file); a link counts as there */
    const bool excl = (flags & VFS_O_EXCL) && (flags & VFS_O_CREATE);
    flags &= ~VFS_O_EXCL;
    bool created = false;
    bool found = excl ? ext2_lookup_nofollow(path, &inum, &inode, NULL) : ext2_lookup_path(path, &inum, &inode);
    if (found && excl) return NULL;
    /* a read-only mount: no writing, creating or truncating there */
    bool on_ro = found && sched_current()->lookup_ro;
    if ((flags & (VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC | VFS_O_APPEND)) &&
        (found ? on_ro : ro_path(path, false)))
        return NULL;

    if (!found) {
        if (flags & VFS_O_CREATE) {
            if (!vfs_create(path)) return NULL;
            created = true;
            found = ext2_lookup_path(path, &inum, &inode);
            if (!found) return NULL;
        } else {
            return NULL;
        }
    }

    bool is_dir = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if ((inode.i_mode & EXT2_S_IFMT) == 0x2000) {
        /* a character device node on the disk (bound into a sandbox under
           another path): the device of its number, whatever it is called;
           the rest -- /dev/full, and /dev/tty, whose terminal is the
           caller's (opened by its own name) -- read as empty and swallow
           writes */
        uint32_t rdev = ext2_rdev(&inode);
        if (rdev == ((1u << 8) | 5)) return alloc_device_file("zero", 0, false, DEV_ZERO, flags);
        if (rdev == ((1u << 8) | 8) || rdev == ((1u << 8) | 9))
            return alloc_device_file("urandom", 0, false, DEV_URANDOM, flags);
        return alloc_device_file("null", 0, false, DEV_NULL, flags);
    }
    if (is_dir && ((flags & VFS_O_WRITE) || (flags & VFS_O_CREATE) || (flags & VFS_O_TRUNC))) {
        return NULL; /* directories can only be opened read-only */
    }

    VfsFile *file = (VfsFile *)kmalloc(sizeof(VfsFile)); if (file) memset(file, 0, sizeof(VfsFile));
    if (!file) return NULL;

    PATH_BUF(dn);
    char bn[MAX_FILENAME];
    if (!split_path(path, dn, bn)) bn[0] = 0;
    fill_node_from_inode(&file->node, inum, &inode, bn);
    file->flags = flags;
    file->pos = NULL;
    /* current_cluster/current_cluster_offset go unused for this backend:
       ext2 block resolution takes an absolute byte offset directly
       (file->offset alone is sufficient state), unlike FAT32's mandatory
       cluster-chain cursor. */
    file->current_cluster = 0;
    file->current_cluster_offset = 0;
    file->dir_entry_sector = 0;
    file->dir_entry_offset = 0;
    file->dirty = false;
    if (on_ro) file->flags |= VFS_F_ROMNT;   /* fchmod, fchown, futimes, ftruncate refuse */
    if (created) file->flags |= VFS_F_CREATED;
    /* no pin, no open: unpinned, an unlink would free the inode under the
       fd and a new file could take it (a directory's as well: the fd of a
       removed one led to the next one made) */
    if (!ext2_pin_inode(inum)) { kfree(file); return NULL; }
    file->flags |= VFS_F_PINNED;

    if (flags & VFS_O_TRUNC) {
        pcache_drop_inode(inum);
        ext2_free_all_blocks(&inode);
        /* the contents go; the file's mode, owner and links stay (it was
           reset to 0644 owned by whoever truncated it) */
        uint16_t mode = inode.i_mode, uid = inode.i_uid, gid = inode.i_gid;
        uint16_t links = inode.i_links_count;
        memset(&inode, 0, sizeof(inode));
        inode.i_mode = mode;
        inode.i_links_count = links ? links : 1;
        inode.i_uid = uid;
        inode.i_gid = gid;
        inode.i_mtime = inode.i_ctime = inode.i_atime = (uint32_t)rtc_get_unix_time();
        ext2_write_inode(inum, &inode);
        file->node.size = 0;
        file->offset = 0;
    } else if (flags & VFS_O_APPEND) {
        file->offset = file->node.size;
    } else {
        file->offset = 0;
    }

    return file;
}

static void vfs_close_raw(VfsFile *file) {
    if (!file) return;
    kstr_put(file->path);
    file->path = NULL;
    if (file->node.first_cluster < 0xFFFFFF00u) {
        if (file->flags & VFS_F_PINNED) unpin(file->node.first_cluster, true);
        kfree(file);
        return;
    }
    if ((file->flags & VFS_F_PINNED) && file->node.first_cluster < 0xFFFFFF00u)
        ext2_unpin_inode(file->node.first_cluster);
    if (file->node.first_cluster == DEV_FB0) fb0_hold(-1);
    kfree(file);
}

/* ============================================================
 * VFS API -- read
 * ============================================================ */


/* ---- sysfs attributes of the DRM device, from the real PCI function ---- */

static uint32_t put_str(char *o, uint32_t n, uint32_t cap, const char *t)
{
    while (*t && n + 1 < cap) o[n++] = *t++;
    return n;
}

static uint32_t put_hex(char *o, uint32_t n, uint32_t cap, uint32_t v, int digits, bool upper)
{
    const char *d = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (int i = digits - 1; i >= 0 && n + 1 < cap; i--) o[n++] = d[(v >> (i * 4)) & 0xF];
    return n;
}

/* the DRM nodes are a loaded module's (nvidia.ko): its card, its name */
static VgpuPciInfo g_gpu_pci;
static const char *g_gpu_driver;
const char *g_gpu_driver_link;                        /* sysfs's link to it */
void gpu_identity(const VgpuPciInfo *pi, const char *driver, const char *link)
{
    g_gpu_pci = *pi;
    g_gpu_driver = driver;
    __atomic_store_n(&g_gpu_driver_link, link, __ATOMIC_RELEASE);
}

static uint32_t sysfs_drm_attr(uint32_t kind, char *o, uint32_t cap)
{
    VgpuPciInfo pi;
    extern bool i915_ready(void);
    extern uint32_t i915_device_id(void), i915_revision(void), i915_subsystem(void);
    const bool module = __atomic_load_n(&g_gpu_driver_link, __ATOMIC_ACQUIRE) != NULL;
    bool intel = !module && i915_ready();
    if (module) pi = g_gpu_pci;
    else if (intel) {                     /* the Intel GPU (drivers/gpu/i915.c): its own PCI identity */
        memset(&pi, 0, sizeof(pi));
        pi.vendor = 0x8086; pi.device = (uint16_t)i915_device_id(); pi.revision = (uint8_t)i915_revision();
        pi.subvendor = (uint16_t)i915_subsystem(); pi.subdevice = (uint16_t)(i915_subsystem() >> 16);
        pi.slot = 2; pi.class_code = 0x030000;
    } else if (!virtio_gpu_pci_info(&pi)) {
        memset(&pi, 0, sizeof(pi));
        pi.vendor = 0x1AF4; pi.device = 0x1050; pi.slot = 2;
        pi.subvendor = 0x1AF4; pi.subdevice = 0x1100; pi.class_code = 0x038000;
    }
    uint32_t n = 0;
    if (kind == 0xFFFFFFF4) {        /* vendor (and subsystem_vendor) */
        n = put_str(o, n, cap, "0x"); n = put_hex(o, n, cap, pi.vendor, 4, false);
    } else if (kind == 0xFFFFFFF5) { /* device (and subsystem_device) */
        n = put_str(o, n, cap, "0x"); n = put_hex(o, n, cap, pi.device, 4, false);
    } else if (kind == 0xFFFFFFEF) { /* revision */
        n = put_str(o, n, cap, "0x"); n = put_hex(o, n, cap, pi.revision, 2, false);
    } else {                         /* uevent of the PCI device */
        n = put_str(o, n, cap, "DRIVER=");
        n = put_str(o, n, cap, module ? g_gpu_driver : intel ? "i915" : "virtio-pci");
        n = put_str(o, n, cap, "\nPCI_CLASS=");
        n = put_hex(o, n, cap, pi.class_code, 5, true);
        n = put_str(o, n, cap, "\nPCI_ID=");
        n = put_hex(o, n, cap, pi.vendor, 4, true);   n = put_str(o, n, cap, ":");
        n = put_hex(o, n, cap, pi.device, 4, true);
        n = put_str(o, n, cap, "\nPCI_SUBSYS_ID=");
        n = put_hex(o, n, cap, pi.subvendor, 4, true); n = put_str(o, n, cap, ":");
        n = put_hex(o, n, cap, pi.subdevice, 4, true);
        n = put_str(o, n, cap, "\nPCI_SLOT_NAME=0000:");
        n = put_hex(o, n, cap, pi.bus, 2, false);  n = put_str(o, n, cap, ":");
        n = put_hex(o, n, cap, pi.slot, 2, false); n = put_str(o, n, cap, ".");
        n = put_hex(o, n, cap, pi.func, 1, false);
    }
    n = put_str(o, n, cap, "\n");
    return n;
}

#define IS_USER(p) ((uint64_t)(uintptr_t)(p) < 0x0000800000000000ULL)
int vfs_read(VfsFile *file, void *buf, uint32_t size) {
    if (!file || !buf || file->node.first_cluster == DEV_MODULE) return -1;
    if (IS_DRM_DEV(file->node.first_cluster)) return -1; /* ioctl/mmap only */
    if (file->node.first_cluster == DEV_DSP) return -1;  /* playback only */
    if (file->node.first_cluster == DEV_WIFI) {          /* one event per read, 0 when there is none */
        extern int iwx_dev_read(void *buf, uint32_t size);
        return iwx_dev_read(buf, size);
    }
    if (file->node.first_cluster == DEV_BACKLIGHT || file->node.first_cluster == DEV_BL_MAX) {
        extern uint32_t i915_backlight_max(void), i915_backlight_get(void);
        uint32_t v = file->node.first_cluster == DEV_BL_MAX ? i915_backlight_max() : i915_backlight_get();
        char t[16]; int n = 0, k = 0; char d[12];
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k) t[n++] = d[--k];
        t[n++] = '\n';
        if (file->offset >= (uint32_t)n) return 0;
        uint32_t c = (uint32_t)n - file->offset;
        if (c > size) c = size;
        memcpy(buf, t + file->offset, c);
        file->offset += c;
        return (int)c;
    }
    if (file->node.first_cluster == DEV_PS || file->node.first_cluster == DEV_LID ||
        file->node.first_cluster == DEV_PROFILE || file->node.first_cluster == DEV_PROFILES ||
        file->node.first_cluster == DEV_ASUSWMI) {
        /* the whole text made anew, the part from the offset given */
        extern int acpi_asus_wmi_get(char *out, int cap);
        extern int acpi_ps_attr(const char *rel, char *out, int cap);
        extern int acpi_lid_state(char *out, int cap);
        extern int acpi_platform_profile_get(char *out, int cap);
        extern int acpi_platform_profile_choices(char *out, int cap);
        char t[640];
        uint32_t fc = file->node.first_cluster;
        int n = fc == DEV_PS ? acpi_ps_attr(file->node.name, t, sizeof t)
              : fc == DEV_LID ? acpi_lid_state(t, sizeof t)
              : fc == DEV_PROFILE ? acpi_platform_profile_get(t, sizeof t)
              : fc == DEV_ASUSWMI ? acpi_asus_wmi_get(t, sizeof t)
              : acpi_platform_profile_choices(t, sizeof t);
        if (n < 0) return -1;
        if (file->offset >= (uint32_t)n) return 0;
        uint32_t c = (uint32_t)n - file->offset;
        if (c > size) c = size;
        memcpy(buf, t + file->offset, c);
        file->offset += c;
        return (int)c;
    }
    if (file->node.first_cluster == DEV_ACPITBL) {
        extern int acpi_table_read(const char *name, uint64_t off, char *buf, int size);
        int n = acpi_table_read(file->node.name, file->offset, (char *)buf, (int)size);
        if (n < 0) return -1;
        file->offset += (uint32_t)n;
        return n;
    }
    if (file->node.first_cluster == DEV_ACPIEV) {
        /* the next lines; none yet: wait (a signal ends it) */
        extern int acpi_event_read(uint64_t *pos, char *buf, int size);
        for (;;) {
            uint64_t pos = file->offset;
            int n = acpi_event_read(&pos, (char *)buf, (int)size);
            file->offset = pos;
            if (n > 0) return n;
            if (sched_dying() || signal_actionable(sched_current())) return -4; /* EINTR */
            sched_sleep_ms(50);
        }
    }
    if (file->node.first_cluster == DEV_THERM || file->node.first_cluster == DEV_THERM_TYPE) {
        extern bool cpu_temp_mdeg(int32_t *out);
        char t[24]; int n = 0;
        if (file->node.first_cluster == DEV_THERM_TYPE) {
            const char *ty = "x86_pkg_temp\n";
            while (ty[n]) { t[n] = ty[n]; n++; }
        } else {
            int32_t v = 0;
            if (!cpu_temp_mdeg(&v)) return -1;
            if (v < 0) { t[n++] = '-'; v = -v; }
            char d[12]; int k = 0;
            do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            while (k) t[n++] = d[--k];
            t[n++] = '\n';
        }
        if (file->offset >= (uint32_t)n) return 0;
        uint32_t c = (uint32_t)n - file->offset;
        if (c > size) c = size;
        memcpy(buf, t + file->offset, c);
        file->offset += c;
        return (int)c;
    }
    if (file->node.first_cluster == DEV_ZERO) { memset(buf, 0, size); return (int)size; }
    if (file->node.first_cluster == DEV_USB0) {
        uint64_t bytes = usb_storage_sectors() * usb_storage_sector_size();
        if (file->offset >= bytes) return 0;
        if (file->offset + size > bytes) size = (uint32_t)(bytes - file->offset);
        if (usb_storage_read_bytes(file->offset, buf, size) < 0) return -1;
        file->offset += size;
        return (int)size;
    }

    /* 0xFFFFFFEF too: the DRM device's PCI revision (below) -- it fell
       through to the inode reader and read as empty, and libdrm's
       drmGetDevice2(DRM_DEVICE_GET_PCI_REVISION) -- Mesa's Intel driver
       asks so -- failed */
    if (file->node.first_cluster >= 0xFFFFFFEF) {
        if (file->node.first_cluster == DEV_NULL) { /* always EOF */
            return 0;
        }
        if (file->node.first_cluster == DEV_URANDOM) {
            /* the kernel CSPRNG, as getrandom() (this returned zeros) */
            extern void random_bytes(void *buf, uint64_t len);
            random_bytes(buf, size);
            return (int)size;
        }
        if (file->node.first_cluster == DEV_FB0) {
            extern BootInfo *g_boot_info;
            if (!g_boot_info) return 0;
            uint32_t fb_size = g_boot_info->fb_pitch * g_boot_info->fb_height;
            if (file->offset >= fb_size) return 0;
            if (file->offset + size > fb_size) size = fb_size - file->offset;
            extern uint64_t fb_active_phys_addr(void);
            uint8_t *fb = (uint8_t *)P2V(fb_active_phys_addr());
            for (uint32_t i = 0; i < size; i++) ((uint8_t *)buf)[i] = fb[file->offset + i];
            file->offset += size;
            return (int)size;
        }
        if (file->node.first_cluster == DEV_MICE) {
            extern int mouse_read_queue(uint8_t *buf, int size);
            return mouse_read_queue((uint8_t *)buf, (int)size);
        }
        if (file->node.first_cluster == DEV_KBD) {
            extern int kbd_raw_read_queue(uint8_t *buf, int size);
            return kbd_raw_read_queue((uint8_t *)buf, (int)size);
        }
        if (file->node.first_cluster == DEV_TTY) return -1;   /* console_read()'s, kernel/syscall.c: it sleeps */
        /* PCI sysfs attributes of the DRM device (/sys/dev/char/226:N/device/
           vendor, device, revision, uevent) -- what libdrm's drmGetDevice2()
           parses. Generated from the real virtio-gpu PCI function; the old
           fixed strings claimed an Intel 8086:1111 and had no
           PCI_SLOT_NAME, so libdrm rejected every DRM node (-ENODEV) and
           Mesa's EGL gave up on the render device. */
        if (file->node.first_cluster == 0xFFFFFFF4 || file->node.first_cluster == 0xFFFFFFF5 ||
            file->node.first_cluster == 0xFFFFFFEF || file->node.first_cluster == 0xFFFFFFF6 ||
            file->node.first_cluster == 0xFFFFFFF7) {
            char val[256];
            uint32_t len = sysfs_drm_attr(file->node.first_cluster, val, sizeof(val));
            if (file->offset >= len) return 0;
            if (size > len - file->offset) size = len - file->offset;
            memcpy(buf, val + file->offset, size);
            file->offset += size;
            return (int)size;
        }
        return 0;
    }

    if (size && IS_USER(buf)) {           /* a program's memory (the ELF loader): not in the file's lock */
        uint8_t *kb = (uint8_t *)kmalloc(size < 65536 ? size : 65536);
        if (!kb) return -1;
        uint32_t done = 0;
        while (done < size) {
            uint32_t want = size - done < 65536 ? size - done : 65536;
            int n = vfs_read(file, kb, want);
            if (n <= 0) { if (!done && n < 0) { kfree(kb); return n; } break; }
            memcpy((uint8_t *)buf + done, kb, (uint32_t)n);
            done += (uint32_t)n;
            if ((uint32_t)n < want) break;
        }
        kfree(kb);
        return (int)done;
    }
    FS_SHARED();
    INO_SHARED(file->node.first_cluster);
    Ext2Inode inode;
    if (!ext2_read_inode(file->node.first_cluster, &inode)) return -1;
    uint32_t n = ext2_read_file_data(&inode, file->offset, size, buf);
    file->offset += n;
    return (int)n;
}

/* ============================================================
 * VFS API -- write
 * ============================================================ */

static int vfs_write_raw(VfsFile *file, const void *buf, uint32_t size) {
    if (!file || !buf) return -1;
    if (file->node.first_cluster == DEV_DSP) {
        extern int64_t hda_dsp_write(const void *buf, uint32_t len, const uint32_t *fmt);
        int64_t r = hda_dsp_write(buf, size, &file->current_cluster);   /* (its format: hda.c) */
        return r < 0 ? -1 : (int)r;
    }
    if (file->node.first_cluster == DEV_WIFI) {          /* one command per write */
        extern int iwx_dev_write(const void *buf, uint32_t len);
        return iwx_dev_write(buf, size);
    }
    if (IS_DRM_DEV(file->node.first_cluster) || file->node.first_cluster == DEV_MODULE) return -1; /* ioctl/mmap only */
    if (file->node.first_cluster == DEV_ZERO) return (int)size;
    if (file->node.first_cluster == DEV_BACKLIGHT) {      /* a number: the new level */
        extern void i915_backlight_set(uint32_t v);
        uint32_t v = 0; bool any = false;
        for (uint32_t i = 0; i < size; i++) {
            char ch = ((const char *)buf)[i];
            if (ch < '0' || ch > '9') { if (any) break; continue; }
            v = v * 10 + (uint32_t)(ch - '0'); any = true;
        }
        if (!any) return -1;
        i915_backlight_set(v);
        return (int)size;
    }
    if (file->node.first_cluster == DEV_BL_MAX) return -1;
    if (file->node.first_cluster == DEV_ASUSWMI) {        /* "1": ASUS's WMI brought up (root's) */
        extern int acpi_asus_wmi_set(const char *s, int len);
        return acpi_asus_wmi_set((const char *)buf, (int)size) == 0 ? (int)size : -22;
    }
    if (file->node.first_cluster == DEV_PROFILE) {        /* "low-power", "balanced", "performance" */
        extern int acpi_platform_profile_set(const char *s, int len);
        return acpi_platform_profile_set((const char *)buf, (int)size) == 0 ? (int)size : -22;
    }
    if (file->node.first_cluster == DEV_PS || file->node.first_cluster == DEV_LID ||
        file->node.first_cluster == DEV_PROFILES || file->node.first_cluster == DEV_ACPIEV ||
        file->node.first_cluster == DEV_ACPITBL) return -1;
    /* Linux's crash on request (root's): the panic path -- its screen, the
       boot log marked, the warm reset -- tried without waiting for a bug */
    /* the kernel log (and with it the stick's log, kernel/sticklog.c):
       without a network, test-wyn's reports come home this way */
    if (file->node.first_cluster == DEV_KMSG) {
        char line[257];
        for (uint32_t at = 0; at < size; at += 256) {
            uint32_t n = size - at < 256 ? size - at : 256;
            memcpy(line, (const char *)buf + at, n);
            line[n] = 0;
            for (uint32_t i = 0; i < n; i++) if (!line[i]) line[i] = ' ';
            serial_write_string(line);
        }
        return (int)size;
    }
    if (file->node.first_cluster == DEV_SYSRQ) {
        char k[16] = {0};
        uint32_t n = size < sizeof k - 1 ? size : (uint32_t)sizeof k - 1;
        if (n) memcpy(k, buf, n);                     /* (a kernel copy here) */
        if (n && k[0] == 'c') {
            serial_write_string("sysrq: a kernel crash, as asked\r\n");
            __asm__ volatile("ud2");
        }
        if (n && (k[0] == 'p' || k[0] == 'q')) {      /* kernel/profile.c */
            extern void prof_switch(bool on);
            prof_switch(k[0] == 'p');
        }
        if (n && k[0] == 'o') {                       /* off now: no program asked, no disk written */
            extern bool acpi_poweroff(void);
            serial_write_string("sysrq: power off, as asked\r\n");
            sched_sleep_ms(1500);                     /* (the log onto the stick) */
            acpi_poweroff();
        }
        return (int)size;
    }
    if (file->node.first_cluster == DEV_USB0) {
        uint64_t bytes = usb_storage_sectors() * usb_storage_sector_size();
        if (file->offset >= bytes) return 0;
        if (file->offset + size > bytes) size = (uint32_t)(bytes - file->offset);
        if (usb_storage_write_bytes(file->offset, buf, size) < 0) return -1;
        file->offset += size;
        return (int)size;
    }

    if (file->node.first_cluster >= 0xFFFFFFF0) {
        if (file->node.first_cluster == DEV_NULL) { /* discard everything */
            return (int)size;
        }
        if (file->node.first_cluster == DEV_URANDOM) { /* discard writes */
            return (int)size;
        }
        if (file->node.first_cluster == DEV_FB0) {
            extern BootInfo *g_boot_info;
            if (!g_boot_info) return 0;
            uint32_t fb_size = g_boot_info->fb_pitch * g_boot_info->fb_height;
            if (file->offset >= fb_size) return 0;
            if (file->offset + size > fb_size) size = fb_size - file->offset;
            file->offset += size;
            return (int)size;
        }
        if (file->node.first_cluster == DEV_TTY) {
            extern void console_write(const char *buf, uint64_t len);
            console_write((const char *)buf, size);
            return (int)size;
        }
        return -1; /* write not supported on stream-only devices like mice */
    }

    if (!(file->flags & VFS_O_WRITE)) return -1;
    if (size == 0) return 0;
    if (IS_USER(buf)) return -14;         /* (file_io() brings a kernel copy) */

    FS_SHARED();
    INO_EXCL(file->node.first_cluster);
    Ext2Inode inode;
    if (!ext2_read_inode(file->node.first_cluster, &inode)) return -1;
    /* O_APPEND: every write at the end as it is now (only open() used to
       go there: two writers of one log wrote over each other) */
    if (file->flags & VFS_O_APPEND) file->offset = isize(&inode);
    uint32_t n = ext2_write_file_data(file->node.first_cluster, &inode, file->offset, size, buf);
    file->offset += n;
    file->node.size = isize(&inode);
    /* nothing written: the disk is full. A 0 return made writers retry
       forever (leaf hung unpacking wine onto a full disk). */
    if (n == 0) return -28;   /* -ENOSPC */
    return (int)n;
}

/* ============================================================
 * VFS API -- seek / tell
 * ============================================================ */

/* Whoever reads, writes or seeks at an open file's position (and leaves a
   new one) holds this, outside the filesystem's own locks. */
#define POS_LOCKS 64
static KMutex g_pos[POS_LOCKS] = { [0 ... POS_LOCKS - 1] = KMUTEX_INIT("file position") };
KMutex *vfs_pos_mutex(const VfsFile *f) {
    const uint64_t a = (uint64_t)(uintptr_t)(f->pos ? (const void *)f->pos : (const void *)f);
    return &g_pos[(a >> 5 ^ a >> 11) % POS_LOCKS];
}
static inline void pos_unlock(KMutex **m) { kmutex_unlock(*m); }

/* A read or a write of a device's file: one at a time, for those whose
   drivers count on it; NULL for what has locks of its own or nothing to
   lock -- and for /dev/acpi, whose read waits. The stick and the Wi-Fi card
   apart: these take their time. */
KMutex *vfs_dev_mutex(const VfsFile *f) {
    static KMutex any = KMUTEX_INIT("device files"), usb = KMUTEX_INIT("usb0 file"), wifi = KMUTEX_INIT("wifi file");
    switch (f->node.first_cluster) {
    case DEV_NULL: case DEV_ZERO: case DEV_URANDOM: case DEV_TTY: case DEV_KMSG:
    case DEV_DSP: case DEV_ACPIEV: case DEV_MICE: case DEV_KBD: return NULL;
    case DEV_USB0: return &usb;
    case DEV_WIFI: return &wifi;
    }
    return &any;
}

int vfs_seek(VfsFile *file, int64_t offset, int whence) {
    if (!file) return -1;
    int64_t new_offset;
    switch (whence) {
        case VFS_SEEK_SET: new_offset = offset; break;
        case VFS_SEEK_CUR: new_offset = (int64_t)file->offset + offset; break;
        case VFS_SEEK_END: new_offset = (int64_t)file->node.size + offset; break;
        default: return -1;
    }
    if (new_offset < 0) return -1;
    file->offset = (uint64_t)new_offset;
    return 0;
}

uint64_t vfs_tell(VfsFile *file) {
    return file ? file->offset : 0;
}

/* ============================================================
 * VFS API -- create
 * ============================================================ */

static bool create_node(const char *path, uint16_t mode, uint8_t ft);

static bool vfs_create_raw(const char *path) {
    FS_GUARD();
    return create_node(path, EXT2_S_IFREG | 0644, EXT2_FT_REG);
}

/* the name of a bound AF_UNIX socket: an inode of its own type, as on Linux */
static bool vfs_mksock_raw(const char *path) {
    FS_GUARD();
    return create_node(path, EXT2_S_IFSOCK | 0755, EXT2_FT_SOCK);
}

static bool create_node(const char *path, uint16_t mode, uint8_t ft) {
    if (ro_path(path, false)) return false;   /* a read-only mount */
    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!split_path(path, dirname, basename)) return looked(-36);
    if (dot_name(basename)) return false;

    uint32_t dir_inum;
    Ext2Inode dir;
    if (!ext2_lookup_path(dirname, &dir_inum, &dir)) return false;
    if (!may_write_dir(&dir)) return false;

    uint32_t existing_inum; uint8_t existing_type;
    if (ext2_dir_lookup(&dir, basename, &existing_inum, &existing_type)) return false;

    uint32_t new_inum = ext2_alloc_inode();
    if (new_inum == 0) return false;

    Ext2Inode newf;
    memset(&newf, 0, sizeof(newf));
    newf.i_mode = mode;
    newf.i_links_count = 1;
    /* Real ownership: a file created by a uid-1000 process needs its own
       uid on the inode, or the very next SYS_open()'s owner check would
       deny the creator access to its own just-created file. Boot-time
       calls before the scheduler exists fall back to root -- correct,
       those really are root-owned bootstrap files. */
    newf.i_uid = (uint16_t)current_uid_or_root();
    newf.i_gid = (uint16_t)current_gid_or_root();
    uint32_t now = (uint32_t)rtc_get_unix_time();
    newf.i_atime = now;
    newf.i_ctime = now;
    newf.i_mtime = now;

    if (!ext2_write_inode(new_inum, &newf)) {
        ext2_free_inode(new_inum);
        return false;
    }

    if (!ext2_dir_add_entry(dir_inum, &dir, basename, new_inum, ft)) {
        ext2_free_inode(new_inum);
        return false;
    }

    return true;
}

/* Marks a file non-writable the real way: clears the mode bits that
   grant write access (owner+group+other), backed by SYS_open's real
   owner-vs-other enforcement. Replaces the old FAT32 single-attribute-
   bit hack with actual permission semantics. */
/* May the caller read (4) / write (2) / execute (1) an existing path?
   Owner bits for the owner, group bits for its groups, "other" bits for
   everyone else, root always. A path that doesn't exist answers true: creating it is
   the directory's business (may_write_dir). */
bool vfs_may_access(const char *path, uint32_t want) {
    FS_SHARED();
    uint32_t uid = current_uid_or_root();
    if (uid == 0 || !want) return true;
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_path(path, &inum, &inode)) return true;
    uint32_t have = vfs_perm_for(inode.i_uid, inode.i_gid, inode.i_mode);
    /* (no word on the log: an answer, not an event -- access(W_OK) asked
       thousands of times by a program polling its files filled the serial
       log) */
    return (have & want) == want;
}

/* chown: root may give a file to anyone; its owner may only move it to
   one of its own groups. A change by anyone clears setuid/setgid, as on
   Linux. */
static int chown_inode(uint32_t inum, Ext2Inode *inode, uint32_t uid, uint32_t gid) {
    uint32_t me = current_uid_or_root();
    if (me != 0) {
        if (inode->i_uid != me) return -1;                              /* -EPERM */
        if (uid != (uint32_t)-1 && uid != inode->i_uid) return -1;
        Thread *t = sched_current();
        if (gid != (uint32_t)-1 && !(t && t->proc && process_in_group(t->proc, gid))) return -1;
    }
    if (uid != (uint32_t)-1) inode->i_uid = (uint16_t)uid;
    if (gid != (uint32_t)-1) inode->i_gid = (uint16_t)gid;
    if ((inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFREG && (uid != (uint32_t)-1 || gid != (uint32_t)-1))
        inode->i_mode &= (uint16_t)~06000u;
    inode->i_ctime = (uint32_t)rtc_get_unix_time();
    return ext2_write_inode(inum, inode) ? 0 : -5;
}

static int vfs_chown_raw(const char *path, uint32_t uid, uint32_t gid, bool nofollow) {
    FS_GUARD();
    if (ro_path(path, !nofollow)) return -30;
    uint32_t inum;
    Ext2Inode inode;
    bool ok = nofollow ? ext2_lookup_nofollow(path, &inum, &inode, NULL) : ext2_lookup_path(path, &inum, &inode);
    if (!ok) return -2;
    return chown_inode(inum, &inode, uid, gid);
}

static int vfs_fchown_raw(VfsFile *file, uint32_t uid, uint32_t gid) {
    FS_GUARD();
    if (file && (file->flags & VFS_F_ROMNT)) return -30;   /* -EROFS: opened on a read-only mount */
    if (!file) return -9;
    uint32_t inum = file->node.first_cluster;
    if (inum == 0 || inum >= 0xFFFFFF00u) return 0;    /* devices, pipes: nothing kept */
    Ext2Inode inode;
    if (!ext2_read_inode(inum, &inode)) return -9;
    int r = chown_inode(inum, &inode, uid, gid);
    if (r == 0) { file->node.uid = inode.i_uid; file->node.gid = inode.i_gid; file->node.mode = inode.i_mode & 07777; }
    return r;
}

/* chmod: the owner or root; only the permission bits change */
static bool vfs_chmod_raw(const char *path, uint32_t mode) {
    FS_GUARD();
    if (ro_path(path, true)) return false;
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_path(path, &inum, &inode)) return false;
    uint32_t uid = current_uid_or_root();
    if (uid != 0 && inode.i_uid != uid) return false;
    inode.i_mode = (uint16_t)((inode.i_mode & ~07777u) | (mode & 07777u));
    inode.i_ctime = (uint32_t)rtc_get_unix_time();
    return ext2_write_inode(inum, &inode);
}

/* ftruncate(): the open file to `len` bytes -- shorter frees the blocks
   past it and zeroes the rest of the last one (so growing again reads
   zeros), longer leaves a hole. SQLite truncates its WAL and journals with
   it (it was ENOSYS: those operations failed). 0 ok, -1 error. */
static int vfs_ftruncate_raw(VfsFile *file, uint64_t len)
{
    FS_GUARD();
    if (file && (file->flags & VFS_F_ROMNT)) return -30;   /* -EROFS: opened on a read-only mount */
    if (!file) return -1;
    uint32_t inum = file->node.first_cluster;
    if (inum == 0 || inum >= 0xFFFFFF00u) return -1;
    Ext2Inode inode;
    if (!ext2_read_inode(inum, &inode)) return -1;
    if ((inode.i_mode & 0xF000) != 0x8000) return -1;          /* regular files only */
    pcache_drop_inode(inum);
    if (len < isize(&inode)) {
        uint32_t bs = g_block_size;
        ext2_free_blocks_from(&inode, (uint32_t)((len + bs - 1) / bs));
        if (len % bs) {
            uint32_t blk = ext2_resolve_block(&inode, (uint32_t)(len / bs), false);
            uint8_t *buf = blk ? (uint8_t *)kmalloc(bs) : NULL;
            if (buf && ext2_read_block(blk, buf)) {
                memset(buf + len % bs, 0, bs - len % bs);
                ext2_write_block(blk, buf);
            }
            if (buf) kfree(buf);
        }
    }
    isize_set(&inode, len);
    inode.i_mtime = inode.i_ctime = (uint32_t)rtc_get_unix_time();
    if (!ext2_write_inode(inum, &inode)) return -1;
    file->node.size = len;
    return 0;
}

/* fchmod(): the open file's inode, owner or root only. -1 not an ext2
   file, 0 not allowed, 1 done. */
static int vfs_fchmod_raw(VfsFile *file, uint32_t mode) {
    FS_GUARD();
    if (file && (file->flags & VFS_F_ROMNT)) return -30;   /* -EROFS: opened on a read-only mount */
    if (!file) return -1;
    uint32_t inum = file->node.first_cluster;
    if (inum == 0 || inum >= 0xFFFFFF00u) return -1;    /* device/socket/pipe sentinels */
    Ext2Inode inode;
    if (!ext2_read_inode(inum, &inode)) return -1;
    uint32_t uid = current_uid_or_root();
    if (uid != 0 && inode.i_uid != uid) return 0;
    inode.i_mode = (uint16_t)((inode.i_mode & ~07777u) | (mode & 07777u));
    inode.i_ctime = (uint32_t)rtc_get_unix_time();
    file->node.mode = (uint16_t)(inode.i_mode & 07777u);
    return ext2_write_inode(inum, &inode) ? 1 : -1;
}

bool vfs_set_readonly(const char *path) {
    FS_GUARD();
    if (ro_path(path, true)) return false;
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_path(path, &inum, &inode)) return false;

    inode.i_mode &= (uint16_t)~0222;
    inode.i_mtime = (uint32_t)rtc_get_unix_time();
    return ext2_write_inode(inum, &inode);
}

/* ============================================================
 * VFS API -- mkdir / delete
 * ============================================================ */

static bool vfs_mkdir_raw(const char *path) {
    FS_GUARD();
    if (ro_path(path, false)) return false;
    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!split_path(path, dirname, basename)) return looked(-36);
    if (dot_name(basename)) return false;

    uint32_t dir_inum;
    Ext2Inode dir;
    if (!ext2_lookup_path(dirname, &dir_inum, &dir)) return false;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return false;

    return ext2_mkdir(dir_inum, &dir, basename);
}

/* 0 or -errno */
static int vfs_delete_raw(const char *path) {
    FS_GUARD();
    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!path || str_compare(path, "/") == 0) return -16;      /* -EBUSY: never the root */
    if (!split_path(path, dirname, basename)) return -36;      /* -ENAMETOOLONG */
    if (dot_name(basename)) return -22;
    if (ro_path(path, false)) return -30;                      /* -EROFS */

    uint32_t inum, parent_inum;
    Ext2Inode inode, parent;
    /* a symlink is removed itself, never what it points to */
    if (!ext2_lookup_nofollow(path, &inum, &inode, NULL)) return -2;
    if (!ext2_lookup_path(dirname, &parent_inum, &parent)) return -2;
    if (!may_write_dir(&parent)) return -13;
    if (sticky_denies(&parent, &inode)) return -1;             /* -EPERM */
    if (mnt_is_point(inum)) return -16;                        /* something is mounted there */
    const bool is_dir = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (is_dir && !dir_empty(&inode)) return -39;              /* -ENOTEMPTY */

    if (!ext2_unlink(parent_inum, &parent, basename)) return -5;
    if (is_dir && parent.i_links_count > 2) {                  /* its ".." went */
        parent.i_links_count--;
        ext2_write_inode(parent_inum, &parent);
    }
    return 0;
}

/* ============================================================
 * VFS API -- stat
 * ============================================================ */

/* statfs(): the filesystem's size and what is free */
void vfs_statfs(uint64_t *bsize, uint64_t *blocks, uint64_t *bfree, uint64_t *files, uint64_t *ffree) {
    ALLOC_GUARD();
    *bsize = g_block_size;
    *blocks = g_sb.s_blocks_count;
    *bfree = g_sb.s_free_blocks_count;
    *files = g_sb.s_inodes_count;
    *ffree = g_sb.s_free_inodes_count;
}

/* utimensat(): set the access and modification times (unix seconds;
   ~0u leaves one as it is). The path's last symlink is followed unless
   nofollow. 0, or -errno. */
static int utimes_inode(uint32_t inum, Ext2Inode inode, uint32_t atime, uint32_t mtime);

static int vfs_utimes_raw(const char *path, uint32_t atime, uint32_t mtime, bool nofollow) {
    FS_GUARD();
    if (ro_path(path, !nofollow)) return -30;
    uint32_t inum;
    Ext2Inode inode;
    bool ok = nofollow ? ext2_lookup_nofollow(path, &inum, &inode, NULL)
                       : ext2_lookup_path(path, &inum, &inode);
    if (!ok) return -2;
    return utimes_inode(inum, inode, atime, mtime);
}

static int vfs_futimes_raw(VfsFile *file, uint32_t atime, uint32_t mtime) {
    FS_GUARD();
    if (file && (file->flags & VFS_F_ROMNT)) return -30;   /* -EROFS: opened on a read-only mount */
    Ext2Inode inode;
    if (!file || !ext2_read_inode(file->node.first_cluster, &inode)) return -9;   /* -EBADF */
    return utimes_inode(file->node.first_cluster, inode, atime, mtime);
}

static int utimes_inode(uint32_t inum, Ext2Inode inode, uint32_t atime, uint32_t mtime) {
    uint32_t uid = current_uid_or_root();
    if (uid != 0 && uid != inode.i_uid) return -1;     /* -EPERM */
    if (atime != ~0u) inode.i_atime = atime;
    if (mtime != ~0u) inode.i_mtime = mtime;
    inode.i_ctime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(inum, &inode);
    return 0;
}

static void fill_stat(VfsStat *out, const char *path, uint32_t inum, const Ext2Inode *ip);

/* /proc/PID and its files (kernel/procfs.c): no inodes -- a directory
   owned by the process's owner, read-only files of size 0 (as Linux's),
   exe a symlink. false: not such a path. */
static bool proc_pid_stat(const char *path, VfsStat *out, bool nofollow) {
    extern struct Process *procfs_target(const char *path, const char **rest);
    const char *rest = NULL;
    Process *p = procfs_target(path, &rest);
    if (!p || !rest) return false;
    /* (uid_map, gid_map, setgroups: kernel/sandbox.c -- Chromium writes
       "deny" to setgroups only if access() finds it, and without that its
       gid_map was refused: "No usable sandbox!") */
    static const char *const files[] = { "cmdline", "comm", "stat", "statm", "status",
                                         "uid_map", "gid_map", "setgroups", "mounts", "mountinfo",
                                         "oom_score_adj", "oom_adj", "oom_score" };
    extern int procfs_task_path(const struct Process *p, const char *rest, uint64_t *tid);
    extern const char *procfs_task_leaf(const struct Process *p, const char *rest);
    rest = procfs_task_leaf(p, rest);          /* task/TID/FILE: FILE */
    extern uint32_t procfs_threads(const struct Process *p, uint64_t *tids, uint32_t max);
    int task = procfs_task_path(p, rest, NULL);
    bool dir = !*rest || str_compare(rest, "fd") == 0 || str_compare(rest, "ns") == 0 || task;
    bool link = str_compare(rest, "exe") == 0;
    /* ns/user, ns/pid...: links to "user:[INODE]" (kernel/sandbox.c);
       followed, a file with that inode -- how programs tell whether two
       processes share a namespace (Chromium checks access() of ns/user) */
    uint32_t ns_ino = 0;
    if (rest[0] == 'n' && rest[1] == 's' && rest[2] == '/') {
        extern bool sandbox_ns_link(const char *name, char *out, uint32_t cap);
        char t[48];
        if (!sandbox_ns_link(rest + 3, t, sizeof(t))) return false;
        const char *q = t;
        while (*q && *q != '[') q++;
        if (*q) q++;
        while (*q >= '0' && *q <= '9') ns_ino = ns_ino * 10 + (uint32_t)(*q++ - '0');
        link = true;
    }
    bool file = false;
    for (uint32_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) if (str_compare(rest, files[i]) == 0) file = true;
    if (!dir && !link && !file) return false;
    memset(out, 0, sizeof(*out));
    str_copy(out->name, *rest ? rest : "proc");
    out->first_cluster = ns_ino && !nofollow ? ns_ino : 0x70000000u + (uint32_t)p->pid;
    out->is_dir = dir;
    out->is_link = link && nofollow;
    bool idmap = str_compare(rest, "uid_map") == 0 || str_compare(rest, "gid_map") == 0 ||
                 str_compare(rest, "setgroups") == 0 || str_compare(rest, "oom_score_adj") == 0 ||
                 str_compare(rest, "oom_adj") == 0;
    out->mode = dir ? 0555 : (link && (nofollow || !ns_ino)) ? 0777 : idmap ? 0644 : 0444;
    out->uid = p->uid;
    out->gid = p->gid;
    /* task: ".", "..", one per thread -- Chromium's "single-threaded" is 3 */
    out->nlink = task == 1 ? 2 + procfs_threads(p, NULL, 0) : dir ? 2 : 1;
    return true;
}

/* /sys/class/backlight/intel_backlight/...: in the image, but only there
   where the display driver found the panel's PWM */
static bool backlight_hidden(const char *path) {
    const char *pre = "/sys/class/backlight/intel_backlight";
    uint32_t i = 0;
    while (pre[i] && path[i] == pre[i]) i++;
    if (pre[i] || (path[i] && path[i] != '/')) return false;
    extern uint32_t i915_backlight_max(void);
    return i915_backlight_max() == 0;
}

/* /sys/class/power_supply/<X>...: in the image as BAT0 and AC0 (the usual
   names), but only there when the firmware's battery or charger is called
   so (drivers/acpi/uacpi/wynland_power.c) */
static bool supply_hidden(const char *path) {
    const char *pre = "/sys/class/power_supply/";
    uint32_t i = 0;
    while (pre[i] && path[i] == pre[i]) i++;
    if (pre[i] || !path[i]) return false;
    extern const char *acpi_ps_name(int i);
    for (int k = 0; k < 2; k++) {
        const char *nm = acpi_ps_name(k);
        uint32_t j = 0;
        while (nm[j] && path[i + j] == nm[j]) j++;
        if (nm[0] && !nm[j] && (path[i + j] == 0 || path[i + j] == '/')) return false;
    }
    return true;
}

/* a loaded module's device file (kernel/moddev.c): not on the disk */
static bool module_dev_stat(const char *path, VfsStat *out) {
    uint32_t rdev;
    if (moddev_is_text(path)) {                       /* its text in /proc */
        memset(out, 0, sizeof *out);
        out->mode = 0444;
        out->nlink = 1;
        out->first_cluster = 0x6FFFFFFFu;
        return true;
    }
    if (!moddev_path(path, &rdev)) return false;
    memset(out, 0, sizeof *out);
    out->mode = 0666;
    out->nlink = 1;
    out->is_chr = true;
    out->rdev = rdev;
    out->first_cluster = 0x70000000u + rdev;
    return true;
}

bool vfs_stat(const char *path, VfsStat *out) {
    FS_SHARED();
    if (!out) return false;
    if (proc_pid_stat(path, out, false) || module_dev_stat(path, out)) return true;
    if (backlight_hidden(path) || supply_hidden(path)) return false;
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_path(path, &inum, &inode)) return false;
    fill_stat(out, path, inum, &inode);
    return true;
}

bool vfs_lstat(const char *path, VfsStat *out) {
    FS_SHARED();
    if (!out) return false;
    if (proc_pid_stat(path, out, true) || module_dev_stat(path, out)) return true;
    if (backlight_hidden(path) || supply_hidden(path)) return false;
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_nofollow(path, &inum, &inode, NULL)) return false;
    /* a mountpoint shows what is mounted on it */
    const void *ctx = NULL;
    uint32_t m = mnt_enter(inum, &ctx);
    if (m != inum) {
        inum = m;
        if (!ext2_read_inode(inum, &inode)) return false;
    }
    fill_stat(out, path, inum, &inode);
    return true;
}

int vfs_readlink(const char *path, char *buf, uint32_t cap) {
    FS_SHARED();
    uint32_t inum;
    Ext2Inode inode;
    if (!ext2_lookup_nofollow(path, &inum, &inode, NULL)) return -1;
    if ((inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return -2;
    return (int)ext2_read_symlink(&inode, buf, cap);
}

static bool vfs_symlink_raw(const char *target, const char *linkpath) {
    FS_GUARD();
    if (ro_path(linkpath, false)) return false;
    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!split_path(linkpath, dirname, basename) || !basename[0]) return false;
    if (dot_name(basename)) return false;
    uint32_t dinum, x;
    Ext2Inode dir;
    if (!ext2_lookup_path(dirname, &dinum, &dir)) return false;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return false;
    if (ext2_dir_lookup(&dir, basename, &x, NULL)) return false;
    return ext2_create_symlink(dinum, &dir, basename, target);
}

static int vfs_link_raw(const char *oldpath, const char *newpath) {
    FS_GUARD();
    if (ro_path(newpath, false) || ro_path(oldpath, false)) return -30;   /* -EROFS */
    if (dir_mount(oldpath) != dir_mount(newpath)) return -18;            /* -EXDEV: another mount */
    uint32_t inum, dinum, x;
    Ext2Inode inode, dir;
    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!ext2_lookup_nofollow(oldpath, &inum, &inode, NULL)) return -2;           /* -ENOENT */
    if ((inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return -1;                    /* -EPERM */
    if (!split_path(newpath, dirname, basename) || !basename[0]) return -2;
    if (dot_name(basename)) return -2;
    if (!ext2_lookup_path(dirname, &dinum, &dir)) return -2;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -20;                     /* -ENOTDIR */
    if (ext2_dir_lookup(&dir, basename, &x, NULL)) return -17;                      /* -EEXIST */
    if (!may_write_dir(&dir)) return -13;
    if (inode.i_links_count >= 0xFFFF) return -31;                                  /* -EMLINK */
    uint8_t type = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK ? EXT2_FT_LNK : EXT2_FT_REG;
    if (!ext2_dir_add_entry(dinum, &dir, basename, inum, type)) return -28;         /* -ENOSPC */
    if (!ext2_read_inode(inum, &inode)) return -5;
    inode.i_links_count++;
    inode.i_ctime = (uint32_t)rtc_get_unix_time();
    ext2_write_inode(inum, &inode);
    return 0;
}

/* an open file's inode as it is now, whoever changed it (fstat; false: not
   a file of the disk's) */
bool vfs_fstat(const VfsFile *file, VfsStat *out) {
    const uint32_t inum = file->node.first_cluster;
    if (!inum || inum >= 0xFFFFFF00u) return false;
    FS_SHARED();
    Ext2Inode inode;
    if (!ext2_read_inode(inum, &inode)) return false;
    fill_stat(out, "/", inum, &inode);
    return true;
}

static void fill_stat(VfsStat *out, const char *path, uint32_t inum, const Ext2Inode *ip) {
    Ext2Inode inode = *ip;

    PATH_BUF(dirname);
    char basename[MAX_FILENAME];
    if (!split_path(path, dirname, basename)) basename[0] = 0;

    str_copy(out->name, basename);
    out->size = isize(&inode);
    out->is_dir = ((inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    out->first_cluster = inum; /* consumers use this as st_ino */
    /* VfsStat's FAT-era timestamp fields have no ext2 equivalent shape;
       zero them honestly rather than fake-encoding unix time into
       FAT bitfields. */
    out->create_time = 0;
    out->create_date = 0;
    out->write_time = 0;
    out->write_date = 0;
    out->attr = (uint8_t)(inode.i_mode & 0xFF); /* low mode byte for callers that peek */
    out->mode = (uint16_t)(inode.i_mode & 07777);
    out->uid = inode.i_uid;
    out->gid = inode.i_gid;
    out->mtime = inode.i_mtime;
    out->atime = inode.i_atime;
    out->ctime = inode.i_ctime;
    out->is_link = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK;
    out->is_sock = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFSOCK;
    out->is_chr = (inode.i_mode & EXT2_S_IFMT) == 0x2000;   /* S_IFCHR */
    out->rdev = out->is_chr ? ext2_rdev(&inode) : 0;
    out->nlink = inode.i_links_count;
}

/* ============================================================
 * VFS API -- readdir (callback form)
 * ============================================================ */

bool vfs_readdir(const char *path, void (*callback)(VfsNode *node)) {
    FS_SHARED();
    if (!callback) return false;

    uint32_t dir_inum;
    Ext2Inode dir;
    if (!ext2_lookup_path(path, &dir_inum, &dir)) return false;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return false;

    uint8_t *blk = (uint8_t *)kmalloc(g_block_size);
    if (!blk) return false;

    uint32_t consumed = 0;
    bool ok = true;
    for (uint32_t lb = 0; consumed < dir.i_size && ok; lb++) {
        uint32_t phys = ext2_resolve_block(&dir, lb, false);
        if (!phys) break;
        if (!ext2_read_block(phys, blk)) { ok = false; break; }
        consumed += g_block_size;

        uint32_t off = 0;
        while (off + sizeof(Ext2DirEntry) <= g_block_size) {
            Ext2DirEntry *ent = (Ext2DirEntry *)(blk + off);
            const char *nm = (const char *)(blk + off + sizeof(Ext2DirEntry));
            if (ent->rec_len < sizeof(Ext2DirEntry) ||
                off + ent->rec_len > g_block_size ||
                (ent->rec_len & 3)) break;
            off += ent->rec_len;

            if (ent->inode == 0) continue;
            bool is_dot = ent->name_len == 1 && nm[0] == '.';
            bool is_dotdot = ent->name_len == 2 && nm[0] == '.' && nm[1] == '.';
            if (is_dot || is_dotdot) continue;

            Ext2Inode child;
            if (!ext2_read_inode(ent->inode, &child)) continue;

            char namebuf[MAX_FILENAME];
            uint32_t nl = ent->name_len;
            if (nl > MAX_FILENAME - 1) nl = MAX_FILENAME - 1;
            for (uint32_t i = 0; i < nl; i++) namebuf[i] = nm[i];
            namebuf[nl] = '\0';

            VfsNode node;
            fill_node_from_inode(&node, ent->inode, &child, namebuf);
            callback(&node);
        }
    }

    kfree(blk);
    return ok;
}

/* ============================================================
 * VFS API -- rename
 * ============================================================ */

/* the directory `up` is `inum` or somewhere below it */
static bool dir_within(uint32_t up, uint32_t inum) {
    for (int n = 0; n < 4096; n++) {
        if (up == inum) return true;
        Ext2Inode ui;
        uint32_t parent;
        if (!ext2_read_inode(up, &ui) || !ext2_dir_lookup(&ui, "..", &parent, NULL) || parent == up) return false;
        up = parent;
    }
    return true;
}

/* links: a directory more or less below; its times too */
static void dir_moved(uint32_t inum, int links) {
    Ext2Inode d;
    if (!ext2_read_inode(inum, &d)) return;
    d.i_links_count = (uint16_t)(d.i_links_count + links);
    dir_touch(inum, &d);
}

/* rename, one step for everybody else: the mutex is held throughout, and a
   target that is replaced has its entry turned to the new inode in place --
   its name always leads to the old file or to the new one, also when
   something fails. (It was deleted first, in a step of its own: a save by
   rename, which is every program's, had a moment without the file, and a
   failure lost it.) flags: RENAME_NOREPLACE 1, RENAME_EXCHANGE 2.
   0 or -errno. */
static int vfs_rename_impl(const char *oldpath, const char *newpath, uint32_t flags) {
    PATH_BUF(old_dir);
    char old_base[MAX_FILENAME];
    PATH_BUF(new_dir);
    char new_base[MAX_FILENAME];
    if (!split_path(oldpath, old_dir, old_base) || !split_path(newpath, new_dir, new_base)) return -36;
    if (dot_name(old_base) || dot_name(new_base)) return -16;

    uint32_t od, nd, a, b = 0;                 /* the directories; the file moved, the one in its way */
    Ext2Inode odi, ndi, ai, bi;
    if (!ext2_lookup_path(old_dir, &od, &odi) || !ext2_lookup_path(new_dir, &nd, &ndi)) return -2;
    if ((odi.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR || (ndi.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -20;
    if (dir_mount(oldpath) != dir_mount(newpath)) return -18;                  /* -EXDEV: another mount */
    if (ro_path(oldpath, false) || ro_path(newpath, false)) return -30;        /* -EROFS */
    if (!ext2_dir_lookup(&odi, old_base, &a, NULL)) return -2;
    if (!ext2_read_inode(a, &ai)) return -5;
    const bool there = ext2_dir_lookup(&ndi, new_base, &b, NULL);
    if (there && !ext2_read_inode(b, &bi)) return -5;
    if (there && (flags & 1)) return -17;                                      /* -EEXIST */
    if (!there && (flags & 2)) return -2;
    if (!may_write_dir(&odi) || !may_write_dir(&ndi)) return -13;
    if (sticky_denies(&odi, &ai) || (there && sticky_denies(&ndi, &bi))) return -1;
    if (there && a == b) return 0;                    /* two names of one file: nothing to do (POSIX) */
    if (mnt_is_point(a) || (there && mnt_is_point(b))) return -16;             /* a mountpoint stays where it is */

    const bool adir = (ai.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    const bool bdir = there && (bi.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    /* a directory does not go into itself or below: it would hang there
       cut off from the tree */
    if (adir && dir_within(nd, a)) return -22;
    if (flags & 2) {
        if (bdir && dir_within(od, b)) return -22;
        if (!dir_set(&ndi, new_base, a, mode_to_ft(ai.i_mode))) return -5;
        if (!dir_set(&odi, old_base, b, mode_to_ft(bi.i_mode))) {
            dir_set(&ndi, new_base, b, mode_to_ft(bi.i_mode));
            return -5;
        }
        if (od != nd) {
            if (adir) dir_set(&ai, "..", nd, EXT2_FT_DIR);
            if (bdir) dir_set(&bi, "..", od, EXT2_FT_DIR);
        }
        dir_moved(od, od == nd ? 0 : (int)bdir - (int)adir);
        if (od != nd) dir_moved(nd, (int)adir - (int)bdir);
        return 0;
    }
    if (there) {
        if (bdir && !adir) return -21;                                         /* -EISDIR */
        if (!bdir && adir) return -20;                                         /* -ENOTDIR */
        if (bdir && !dir_empty(&bi)) return -39;                               /* -ENOTEMPTY */
        if (!dir_set(&ndi, new_base, a, mode_to_ft(ai.i_mode))) return -5;
    } else if (!ext2_dir_add_entry(nd, &ndi, new_base, a, mode_to_ft(ai.i_mode))) return -28;   /* -ENOSPC */
    if (od == nd) ext2_read_inode(od, &odi);          /* (it may have grown) */
    if (!dir_take(&odi, old_base)) {                  /* as it was, then */
        if (there) dir_set(&ndi, new_base, b, mode_to_ft(bi.i_mode));
        else dir_take(&ndi, new_base);
        return -5;
    }
    if (adir && od != nd) dir_set(&ai, "..", nd, EXT2_FT_DIR);
    if (od == nd) dir_moved(od, bdir ? -1 : 0);
    else {
        dir_moved(od, adir ? -1 : 0);
        dir_moved(nd, (adir ? 1 : 0) - (bdir ? 1 : 0));
    }
    if (there) drop_link(b, &bi);
    if (ext2_read_inode(a, &ai)) {
        ai.i_ctime = (uint32_t)rtc_get_unix_time();
        ext2_write_inode(a, &ai);
    }
    return 0;
}

/* ============================================================
 * VFS API -- getdents (linux_dirent64)
 * ============================================================ */

typedef struct {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;
    unsigned char  d_type;
    char           d_name[];
} linux_dirent64;

static uint8_t ext2_ft_to_dt(uint8_t ft) {
    switch (ft) {
        case EXT2_FT_REG: return DT_REG;
        case EXT2_FT_DIR: return DT_DIR;
        case EXT2_FT_LNK: return DT_LNK;
        default:          return DT_UNKNOWN;
    }
}

/*
 * vfs_getdents - Read directory entries in Linux dirent64 format.
 *
 * The stream cursor is file->offset interpreted as an absolute byte
 * position within the directory's data stream (logical_block *
 * block_size + intra_block_offset), so lseek() to a previously
 * returned d_off resumes exactly there -- same "offset is the cursor"
 * contract the FAT32 implementation had.
 */
int vfs_getdents(VfsFile *file, void *dirp, uint32_t count) {
    if (!file || !file->node.is_dir || !dirp) return -1;
    KMutex *pm __attribute__((cleanup(pos_unlock))) = vfs_pos_mutex(file);
    kmutex_lock(pm);
    FS_SHARED();

    /* Virtual DRM directory: /sys/dev/char/226:{0,128}/device/drm lists
       "card0" and "renderD128" (one PCI device, both its nodes, as on
       Linux: libdrm finds the render node of a card0 fd there, which Mesa
       names to Wayland clients) without any backing storage. Sentinels
       are created by kernel/syscall.c's SYS_open, not by this driver --
       but their read side lives here, same as before. */
    if (file->node.first_cluster == 0xFFFFFFF8 || file->node.first_cluster == 0xFFFFFFF9) {
        static const char *const names[2] = { "card0", "renderD128" };
        uint32_t done = 0;
        while (file->offset < 2) {
            const char *name = names[file->offset];
            uint32_t name_len = 0; while (name[name_len]) name_len++;
            uint32_t reclen = (24 + name_len + 1 + 7) & ~7u;
            if (done + reclen > count) break;
            linux_dirent64 *d = (linux_dirent64 *)((uint8_t *)dirp + done);
            d->d_ino = 0xFB0E + file->offset;
            d->d_off = file->offset + 1;
            d->d_reclen = (unsigned short)reclen;
            d->d_type = DT_DIR;
            for (uint32_t i = 0; i < name_len; i++) d->d_name[i] = name[i];
            d->d_name[name_len] = 0;
            done += reclen;
            file->offset++;
        }
        return (int)done;
    }

    Ext2Inode dir;
    if (!ext2_read_inode(file->node.first_cluster, &dir)) return -1;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -1;

    uint8_t *buf = (uint8_t *)dirp;
    uint64_t bytes_written = 0;

    uint8_t *blk = (uint8_t *)kmalloc(g_block_size);
    if (!blk) return -1;

    uint32_t cursor = file->offset;
    bool loaded = false;
    uint32_t cur_lb = 0xFFFFFFFF;

    while (cursor < dir.i_size) {
        uint32_t lb = cursor / g_block_size;
        uint32_t boff = cursor % g_block_size;

        if (!loaded || lb != cur_lb) {
            uint32_t phys = ext2_resolve_block(&dir, lb, false);
            if (!phys) break;
            if (!ext2_read_block(phys, blk)) break;
            loaded = true;
            cur_lb = lb;
            /* the place may lie inside an entry now (a name went or came
               since): on to the first one that starts at it or after */
            uint32_t o = 0;
            while (o < boff) {
                const Ext2DirEntry *e = (const Ext2DirEntry *)(blk + o);
                if (e->rec_len < sizeof(Ext2DirEntry) || (e->rec_len & 3)) { o = g_block_size; break; }
                o += e->rec_len;
            }
            if (o != boff) { cursor = lb * g_block_size + (o < g_block_size ? o : g_block_size); continue; }
        }
        if (boff + sizeof(Ext2DirEntry) > g_block_size) { cursor += g_block_size - boff; continue; }

        Ext2DirEntry *ent = (Ext2DirEntry *)(blk + boff);
        if (ent->rec_len < sizeof(Ext2DirEntry) ||
            boff + ent->rec_len > g_block_size ||
            (ent->rec_len & 3)) {
            break; /* corrupt guard */
        }

        uint32_t next_cursor = (boff + ent->rec_len) + (lb * g_block_size);

        if (ent->inode != 0) {
            uint32_t name_len = ent->name_len;
            if (name_len > ent->rec_len - sizeof(Ext2DirEntry)) name_len = ent->rec_len - sizeof(Ext2DirEntry);
            uint32_t reclen = (24 + name_len + 1 + 7) & ~7u; // align 8

            if (bytes_written + reclen > count) {
                if (bytes_written == 0) { kfree(blk); return -22; } /* even one entry doesn't fit: -EINVAL */
                break; /* user buffer is full */
            }

            linux_dirent64 *d = (linux_dirent64 *)(buf + bytes_written);
            d->d_ino = ent->inode;
            d->d_off = next_cursor;
            d->d_reclen = (unsigned short)reclen;
            d->d_type = ext2_ft_to_dt(ent->file_type);

            char *dst_name = d->d_name;
            const char *nm = (const char *)(blk + boff + sizeof(Ext2DirEntry));
            for (uint32_t k = 0; k < name_len; k++) {
                dst_name[k] = nm[k];
            }
            dst_name[name_len] = '\0';

            bytes_written += reclen;
        }

        cursor = next_cursor;
    }

    kfree(blk);
    file->offset = cursor;
    return (int)bytes_written;
}

/* ============================================================
 * Diagnostics accessors (shell disk_dump etc.)
 * ============================================================ */

uint32_t ext2_fs_block_size(void)   { return g_sb.s_log_block_size ? (1024u << g_sb.s_log_block_size) : 1024; }
uint32_t ext2_fs_groups(void)       { return g_group_count; }
uint32_t ext2_fs_inodes_count(void) { return g_sb.s_inodes_count; }
uint32_t ext2_fs_blocks_count(void) { return g_sb.s_blocks_count; }
uint32_t ext2_fs_free_blocks(void)  { return g_sb.s_free_blocks_count; }
uint32_t ext2_fs_free_inodes(void)  { return g_sb.s_free_inodes_count; }
uint32_t ext2_fs_root_lba(void)     { return mbr_root_partition_lba(); }
uint32_t ext2_fs_root_sectors(void) { return mbr_root_partition_sectors(); }

/* The functions that change directories: the name cache goes stale before
   (nothing caches the old state as new) and after (nor what a lookup saw
   while one of them waited for the disk) */
bool ext2_dir_add_entry(uint32_t dir_inum, Ext2Inode *dir,
                        const char *name, uint32_t child_inum, uint8_t child_type) {
    FS_GUARD();
    dcache_invalidate();
    bool r = ext2_dir_add_entry_impl(dir_inum, dir, name, child_inum, child_type);
    dcache_invalidate();
    return r;
}

bool ext2_unlink(uint32_t dir_inum, Ext2Inode *dir, const char *name) {
    FS_GUARD();
    dcache_invalidate();
    bool r = ext2_unlink_impl(dir_inum, dir, name);
    dcache_invalidate();
    return r;
}

static int vfs_rename_raw(const char *oldpath, const char *newpath, uint32_t flags) {
    FS_GUARD();
    dcache_invalidate();
    int r = vfs_rename_impl(oldpath, newpath, flags);
    dcache_invalidate();
    return r;
}

/* ============================================================
 * inotify: what the calls above did, told (kernel/inotify.c).
 * Each wrapper is the call under the filesystem lock (it nests), so
 * the inodes looked up before and after are the ones it touched.
 * Nothing at all happens while no one watches.
 * ============================================================ */

/* the directory a path is in, the inode it names, whether that is a
   directory, its links, and its last name */
typedef struct { uint32_t dir, inum, links; bool isdir; char name[MAX_FILENAME]; } InWhere;

static bool in_where(const char *path, bool follow, InWhere *w) {
    PATH_BUF(parent);
    Ext2Inode di, ci;
    memset(w, 0, sizeof(*w));
    if (!path || !path[0] || !split_path(path, parent, w->name)) return false;
    if (!ext2_lookup_path(parent, &w->dir, &di)) w->dir = 0;
    bool ok = follow ? ext2_lookup_path(path, &w->inum, &ci) : ext2_lookup_nofollow(path, &w->inum, &ci, NULL);
    if (!ok) { w->inum = 0; return w->dir != 0; }
    w->isdir = (ci.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    w->links = ci.i_links_count;
    return true;
}

static void in_path(const char *path, bool follow, uint32_t mask) {
    InWhere w;
    if (!in_where(path, follow, &w)) return;
    inotify_note(w.dir, w.inum, mask | (w.isdir ? IN_ISDIR : 0), 0, w.name);
}

/* an open file: its inode, and its directory found once from the path
   it was opened as (kept in dir_entry_sector, unused by ext2 files) */
static void in_file(VfsFile *f, uint32_t mask) {
    if (!f) return;
    uint32_t inum = f->node.first_cluster;
    if (!inum || inum >= 0xFFFFFF00u) return;
    const char *name = NULL;
    if (f->path) {
        const char *b = f->path->s;
        for (const char *q = f->path->s; *q; q++) if (*q == '/' && q[1]) b = q + 1;
        name = b;
        if (!f->dir_entry_sector) {
            InWhere w;
            if (in_where(f->path->s, true, &w) && w.inum == inum) f->dir_entry_sector = w.dir;
        }
    }
    char nm[MAX_FILENAME];
    uint32_t k = 0;
    if (name) for (; name[k] && name[k] != '/' && k < MAX_FILENAME - 1; k++) nm[k] = name[k];
    nm[k] = 0;
    /* no name known: only the inode's own watches hear of it */
    inotify_note(nm[0] ? f->dir_entry_sector : 0, inum, mask | (f->node.is_dir ? IN_ISDIR : 0), 0, nm);
}

VfsFile *vfs_open_flags(const char *path, uint32_t flags) {
    if (moddev_path(path, NULL)) { int64_t e; return moddev_open(path, flags, &e); }    /* a loaded module's (a card's DRM nodes too) */
    if (str_compare(path, "/dev/dri/renderD128") == 0 || str_compare(path, "/dev/dri/card0") == 0)
        return open_drm(path, flags);
    FS_OPEN(flags);
    VfsFile *f = vfs_open_flags_raw(path, flags);
    if (f && inotify_active() && f->node.first_cluster && f->node.first_cluster < 0xFFFFFF00u) {
        InWhere w;
        if (in_where(path, true, &w) && w.inum == f->node.first_cluster) {
            f->dir_entry_sector = w.dir;
            inotify_note(w.dir, w.inum, IN_OPEN | (w.isdir ? IN_ISDIR : 0), 0, w.name);
        }
    }
    return f;
}

void vfs_close(VfsFile *file) {
    if (file && inotify_active() && file->node.first_cluster && file->node.first_cluster < 0xFFFFFF00u) {
        FS_SHARED();
        in_file(file, (file->flags & VFS_O_WRITE) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
    }
    vfs_close_raw(file);
}

int vfs_write(VfsFile *file, const void *buf, uint32_t size) {
    int r = vfs_write_raw(file, buf, size);
    /* (files only: a write to the sound card waited here for whoever was
       writing to the disk -- the sound was gone for a second) */
    if (r > 0 && file->node.first_cluster < 0xFFFFFF00u && inotify_active()) { FS_SHARED(); in_file(file, IN_MODIFY); }
    return r;
}

int vfs_ftruncate(VfsFile *file, uint64_t len) {
    FS_GUARD();
    int r = vfs_ftruncate_raw(file, len);
    if (r == 0 && inotify_active()) in_file(file, IN_MODIFY);
    return r;
}

int vfs_fchown(VfsFile *file, uint32_t uid, uint32_t gid) {
    FS_GUARD();
    int r = vfs_fchown_raw(file, uid, gid);
    if (r == 0 && inotify_active()) in_file(file, IN_ATTRIB);
    return r;
}

int vfs_fchmod(VfsFile *file, uint32_t mode) {
    FS_GUARD();
    int r = vfs_fchmod_raw(file, mode);
    if (r == 1 && inotify_active()) in_file(file, IN_ATTRIB);
    return r;
}

int vfs_futimes(VfsFile *file, uint32_t atime, uint32_t mtime) {
    FS_GUARD();
    int r = vfs_futimes_raw(file, atime, mtime);
    if (r == 0 && inotify_active()) in_file(file, IN_ATTRIB);
    return r;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid, bool nofollow) {
    FS_GUARD();
    int r = vfs_chown_raw(path, uid, gid, nofollow);
    if (r == 0 && inotify_active()) in_path(path, !nofollow, IN_ATTRIB);
    return r;
}

bool vfs_chmod(const char *path, uint32_t mode) {
    FS_GUARD();
    bool r = vfs_chmod_raw(path, mode);
    if (r && inotify_active()) in_path(path, true, IN_ATTRIB);
    return r;
}

int vfs_utimes(const char *path, uint32_t atime, uint32_t mtime, bool nofollow) {
    FS_GUARD();
    int r = vfs_utimes_raw(path, atime, mtime, nofollow);
    if (r == 0 && inotify_active()) in_path(path, !nofollow, IN_ATTRIB);
    return r;
}

bool vfs_create(const char *path) {
    FS_GUARD();
    bool r = vfs_create_raw(path);
    if (r && inotify_active()) in_path(path, false, IN_CREATE);
    return r;
}

bool vfs_mksock(const char *path) {
    FS_GUARD();
    bool r = vfs_mksock_raw(path);
    if (r && inotify_active()) in_path(path, false, IN_CREATE);
    return r;
}

bool vfs_mkdir(const char *path) {
    FS_GUARD();
    bool r = vfs_mkdir_raw(path);
    if (r && inotify_active()) in_path(path, false, IN_CREATE);
    return r;
}

bool vfs_symlink(const char *target, const char *linkpath) {
    FS_GUARD();
    bool r = vfs_symlink_raw(target, linkpath);
    if (r && inotify_active()) in_path(linkpath, false, IN_CREATE);
    return r;
}

int vfs_link(const char *oldpath, const char *newpath) {
    FS_GUARD();
    int r = vfs_link_raw(oldpath, newpath);
    if (r == 0 && inotify_active()) {
        in_path(newpath, false, IN_CREATE);
        InWhere w;
        if (in_where(newpath, false, &w) && w.inum) inotify_note(0, w.inum, IN_ATTRIB, 0, NULL);   /* its link count */
    }
    return r;
}

int vfs_delete(const char *path) {
    FS_GUARD();
    InWhere w;
    bool watched = inotify_active() && in_where(path, false, &w) && w.inum;
    int r = vfs_delete_raw(path);
    if (!r && watched) {
        if (!w.isdir && w.links > 1) inotify_note(0, w.inum, IN_ATTRIB, 0, NULL);
        inotify_note(w.dir, w.inum, IN_DELETE | (w.isdir ? IN_ISDIR : 0), 0, w.name);
        if (w.isdir || w.links <= 1) inotify_note(0, w.inum, IN_DELETE_SELF, 0, NULL);
    }
    return r;
}

int vfs_rename(const char *oldpath, const char *newpath, uint32_t flags) {
    FS_GUARD();
    InWhere from, over;
    bool watched = inotify_active() && in_where(oldpath, false, &from) && from.inum;
    if (watched && !in_where(newpath, false, &over)) over.inum = 0;
    int r = vfs_rename_raw(oldpath, newpath, flags);
    if (!r && watched) {
        InWhere to;
        if (!in_where(newpath, false, &to)) { to.dir = 0; str_copy(to.name, from.name); }
        uint32_t c = inotify_cookie(), d = from.isdir ? IN_ISDIR : 0;
        inotify_note(from.dir, from.inum, IN_MOVED_FROM | d, c, from.name);
        inotify_note(to.dir, from.inum, IN_MOVED_TO | d, c, to.name);
        inotify_note(0, from.inum, IN_MOVE_SELF | d, 0, NULL);
        if (over.inum && over.inum != from.inum && (flags & 2)) {      /* exchanged: the other way too */
            c = inotify_cookie(); d = over.isdir ? IN_ISDIR : 0;
            inotify_note(to.dir, over.inum, IN_MOVED_FROM | d, c, to.name);
            inotify_note(from.dir, over.inum, IN_MOVED_TO | d, c, from.name);
            inotify_note(0, over.inum, IN_MOVE_SELF | d, 0, NULL);
        } else if (over.inum && over.inum != from.inum)   /* the one it replaced is gone */
            inotify_note(0, over.inum, IN_DELETE_SELF, 0, NULL);
    }
    return r;
}

bool vfs_chmod_new(const char *path, uint32_t mode) { return vfs_chmod_raw(path, mode); }
int  vfs_fchmod_new(VfsFile *file, uint32_t mode) { return vfs_fchmod_raw(file, mode); }
