#include <wynland/lockdep.h>
#include <wynland/types.h>
#include "sysargs32.h"
#include <wynland/sched.h>
#include <wynland/vfs.h>
#include <wynland/random.h>
#include <wynland/hda.h>
#include <wynland/vmm.h>
#include <wynland/smp.h>
#include <wynland/spinlock.h>
#include <wynland/kmutex.h>
#include <wynland/swap.h>
#include <wynland/pmm.h>
#include <wynland/boot_info.h>
#include <wynland/heap.h>
#include <wynland/process.h>
#include <wynland/tcp.h>
#include <wynland/udpsock.h>
#include <wynland/futex.h>
#include <wynland/signal.h>
#include <wynland/rtc.h>
#include <wynland/elf.h>
#include <wynland/waitqueue.h>
#include <wynland/usercopy.h>
#include <wynland/virtgpu_drm.h>
#include <wynland/i915.h>
#include <wynland/mouse.h>

/* the pointer stream's owner (SYS_mouse_events: the display server) */
static uint64_t mouse_owner_pid = 0;
#include <wynland/kfile.h>
#include <wynland/inotify.h>
#include <wynland/unix_socket.h>
#include <wynland/tty.h>
#include <wynland/sandbox.h>

extern uint64_t timer_get_ticks(void);

/* Magic first_cluster sentinels for real AF_INET sockets (distinct from
   the pre-existing 0xFFFFFFF8 AF_UNIX mock, which stays untouched for
   callers like libwayland). current_cluster holds the TCP
   connection-table / UDP-socket-table slot index. For TCP it's set to
   TCP_FD_NOT_CONNECTED right after socket() until connect() succeeds;
   for UDP the slot is allocated immediately in socket() since UDP has
   no handshake. */
#define SOCK_FD_TCP             0xFFFFFFE8
#define SOCK_FD_UDP             0xFFFFFFE7
#define TCP_FD_NOT_CONNECTED    0xFFFFFFFF

/* Standard Linux ABI layout, used by connect()/sendto()/recvfrom() for
   both TCP and UDP sockets. */
struct linux_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;   // network byte order
    uint32_t sin_addr;   // network byte order
    uint8_t  sin_zero[8];
};

/* PTYs live in kernel/tty.c (include/wynland/tty.h); fds carry
   PTY_FD_MASTER / PTY_FD_SLAVE with the PTY's index in current_cluster. */

/* Real musl termios flag values (bits/termios.h) -- defined locally
   since the kernel doesn't include musl's own headers. */
#define T_ICRNL   0000400
#define T_IXON    0002000
#define T_OPOST   0000001
#define T_ONLCR   0000004
#define T_CS8     0000060
#define T_CREAD   0000200
#define T_CLOCAL  0004000
#define T_ISIG    0000001
#define T_ICANON  0000002
#define T_ECHO    0000010
#define T_ECHOE   0000020
#define T_ECHOK   0000040
#define T_IEXTEN  0100000

#define EPOLLIN  0x00000001
#define EPOLLPRI 0x00000002
#define EPOLLOUT 0x00000004
#define EPOLLERR 0x00000008
#define EPOLLHUP 0x00000010

#define POLLIN  0x0001
#define POLLPRI 0x0002
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

/*
 * Linux x86_64 stat structure (from asm-generic/stat.h)
 * Must match the exact layout that musl / glibc expects.
 */
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    uint64_t st_atime_sec;
    uint64_t st_atime_nsec;
    uint64_t st_mtime_sec;
    uint64_t st_mtime_nsec;
    uint64_t st_ctime_sec;
    uint64_t st_ctime_nsec;
    int64_t  __unused[3];
};

/* Linux file mode constants */
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFDIR  0040000
#define S_IFCHR  0020000

/* fcntl commands */
#define F_DUPFD   0
#define F_GETFD   1
#define F_SETFD   2
#define F_GETFL   3

/* What open()/openat() record for a new fd: the access mode, O_APPEND and
   O_NONBLOCK (F_GETFL reports them; glibc's fdopen() checks the access
   mode against its "w"/"r") and O_CLOEXEC. */
static void fd_set_open_flags(uint32_t *fd_flags, uint32_t *fd_oflags, int fd, int linux_flags)
{
    fd_oflags[fd] = (uint32_t)linux_flags & (3u | 02000u /* O_APPEND */ | 04000u /* O_NONBLOCK */);
    fd_flags[fd]  = (linux_flags & 02000000) ? FD_CLOEXEC : 0;
}
#define F_SETFL   4

/* Linux O_flags for fcntl */
#define LINUX_O_RDONLY    0
#define LINUX_O_WRONLY    1
#define LINUX_O_RDWR      2
#define LINUX_O_NONBLOCK  04000

typedef struct {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rdx;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t rip;
    uint64_t rflags;
    uint64_t rsp;
} SyscallRegs;

#define MSR_EFER       0xC0000080
#define MSR_STAR       0xC0000081
#define MSR_LSTAR      0xC0000082
#define MSR_SFMASK     0xC0000084
/* RFLAGS bits cleared on syscall entry (Linux's set): TF, IF, DF (kernel
   code -- rep movs, memcpy -- assumes the direction flag clear; user code
   may leave it set), IOPL, NT, AC. The user's come back with sysret. */
#define SYSCALL_RFLAGS_MASK 0x47700ULL

#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif

void syscall_entry(void);
void serial_write_string(const char *str);
void uint_to_hex(uint64_t val, char *buf);
void uint_to_str(uint64_t val, char *buf);

static void str_copy(char *dst, const char *src) {
    while (*src) {
        *dst++ = *src++;
    }
    *dst = '\0';
}

static int __attribute__((unused)) str_compare(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

/* every pipe and eventfd of the system. 256 ran out: eventfds in flight
   (SCM_RIGHTS from a thread ahead of its reader -- Chromium's Mojo, PipeWire)
   each hold an entry until received, and Linux has no such small limit */
#define MAX_PIPES 16384
/* argv/envp a program gets: these were 8 and 16, and everything past
   them was dropped without a word */
#define ARG_STR_MAX    (128 * 1024)   /* one argv/envp string, with its end: as Linux */
#define ARG_TOTAL_MAX  (2ULL << 20)    /* all of them and their pointers: a quarter of the stack, as Linux */
#define PIPE_BUF_SIZE 4096     /* a write up to this goes in whole (POSIX PIPE_BUF) */
#define PIPE_CAP      65536    /* what a pipe holds, as Linux: it was 4 KB, a switch of threads for each */
/* Bound on how many struct iovec entries SYS_readv/SYS_writev will copy
   into a kernel-side array in one call -- real Linux's own IOV_MAX is
   1024; 64 comfortably covers every real caller here (this OS has no
   scatter/gather-heavy workload) while keeping the on-stack copy small. */
#define IOV_MAX_LOCAL 64

typedef struct {
    uint8_t *buffer;    /* PIPE_CAP bytes, behind this struct (eventfd: none) */
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    /* Phase 22d: real blocking. Zero-initialized by kmalloc+memset at
       creation, same as every other field here -- an empty WaitQueue is
       just a NULL head. */
    WaitQueue read_wq;  /* readers block here while count == 0 */
    WaitQueue write_wq; /* writers block here while count == PIPE_BUF_SIZE */
    /* Open fds on each end (pipe() only; eventfd leaves is_pipe 0). With no
       writer left, an empty pipe reads as EOF; with no reader, a write is
       EPIPE + SIGPIPE. kfile_get()/kfile_close() keep the counts. */
    bool     is_pipe;
    uint32_t readers;
    uint32_t writers;
    /* eventfd: a 64-bit counter, not bytes. It used to be a pipe of 8-byte
       records: GLib's wakeups (one write each, drained once per loop pass)
       filled it, and the writing thread -- WebKit's main thread -- slept
       on itself. */
    bool     found_full;     /* a write found no room: epoll (edge) reports the next room again */
    bool     is_eventfd;
    bool     ev_semaphore;   /* EFD_SEMAPHORE: read takes 1, not all */
    uint64_t evcount;
    /* Outside the big kernel lock (read()/write() on a pipe or eventfd, see
       pipe_fast() below): the buffer, counter and readers/writers are under
       `lock`; `users` counts the reads and writes in progress, which hold
       the KPipe (not the fd: it may be closed meanwhile). The last close
       with users left only marks it `dead`; the last user frees it. */
    Spinlock lock;
    uint32_t users;
    bool     dead;
} KPipe;

#define EVENTFD_MAX 0xFFFFFFFFFFFFFFFEULL

static KPipe *g_pipes[MAX_PIPES];
/* g_pipes[] slots, and the users/readers/writers counts of each KPipe
   (readers/writers also under the KPipe's lock: a reader sleeping for data
   must see the last writer go). Order: g_pipe_lock -> KPipe.lock. */
static Spinlock g_pipe_lock = SPINLOCK_INIT("pipes");
/* A reader of fd tables outside the big lock (pipe_fast()) looks a slot up
   and takes what it needs under this; whoever empties a slot does so before
   kfile_close(), which passes through this lock before freeing the wrapper
   -- a reader that saw the old pointer is done with it by then. */
static Spinlock g_fdtab_lock = SPINLOCK_INIT("fd tables");
uint64_t fdtab_lock(void) { return spin_lock_irqsave(&g_fdtab_lock); }
void fdtab_unlock(uint64_t flags) { spin_unlock_irqrestore(&g_fdtab_lock, flags); }

/* Shared-memory segments -- Zerp's pixel transport. Mirrors the KPipe/
   g_pipes[] pattern exactly: a fixed global table, fd sentinel dispatch,
   index stored in VfsFile.current_cluster (same convention as pipes,
   syscall.c's pipe/pipe2 handler below). Unlike a pipe, the *same*
   physical pages get mapped into more than one process's PML4 (see the
   SYS_mmap branch below) -- true zero-copy, no kernel-side data movement
   after creation. */
#define MAX_SHM_SEGMENTS 64
typedef struct {
    uint64_t phys_addr;
    uint32_t size;
    int      refcount;
} ShmSegment;
static ShmSegment g_shm_segments[MAX_SHM_SEGMENTS];

/* Phase 22d: real blocking pipe I/O. Neither end tracks "peer closed" (see
   SYS_close's own comment on this pipe/PTY-wide accepted gap -- proper
   refcounting needs the fd-inheritance loop in process.c to know about
   pipe-specific bumping, deliberately deferred), so an unbounded block
   here could wedge a thread forever if its only peer closes without ever
   writing again. Retrying the wait in bounded ~2s slices (independent of
   the real, immediate wake pipe_write()/pipe_read() below fire on every
   actual data change) keeps this a genuine sleep -- not a spin -- while
   still bounding the worst case instead of trading one failure mode
   (busy-loop) for a strictly worse one (unkillable hang). */
#define PIPE_WAIT_RETRY_TICKS 200

/* A signal that will be delivered (unblocked, or SIGKILL) is pending on
   the current thread: a sleep must end with -EINTR. */
static bool sleep_interrupted(void) {
    Thread *t = sched_current();
    return signal_actionable(t);
}

/* ppoll()/pselect6() with a signal mask: it is in place while they wait.
   0 when there is none, 1 when it was set, -errno. A wait that ends with
   -EINTR leaves the old mask for the signal delivery to put back (after
   the handler, as rt_sigsuspend); any other end puts it back now. */
static int64_t wait_mask_begin(uint64_t uset, uint64_t size) {
    if (!uset) return 0;
    if (size != 8) return -22;
    uint64_t m;
    if (copy_from_user(&m, (const void *)uset, 8) != 0) return -14;
    Thread *t = sched_current();
    t->sig_saved_mask = t->sig_mask;
    t->sig_restore_mask = true;
    signal_set_mask(m);
    return 1;
}

static void wait_mask_end(int64_t result) {
    Thread *t = sched_current();
    if (result == -4 || !t->sig_restore_mask) return;
    t->sig_restore_mask = false;
    signal_set_mask(t->sig_saved_mask);
}

/* -EINTR for an interrupted sleep; the remaining time goes to the user's
   rem timespec when one was given. */
static uint64_t sleep_until(uint64_t end, uint64_t rem_uaddr) {
    /* By the exact clock, the one programs measure with: the timer's ticks
       come late and in bunches, and a sleep counted in them ended up to
       20 ms early. The ticks only wake it to look. */
    for (uint64_t now; (now = sched_clock_ns()) < end; ) {
        if (sleep_interrupted()) {
            if (rem_uaddr) {
                uint64_t left = end - now;
                struct { int64_t tv_sec, tv_nsec; } r = { (int64_t)(left / 1000000000ULL), (int64_t)(left % 1000000000ULL) };
                copy_to_user((void *)rem_uaddr, &r, sizeof(r));
            }
            return (uint64_t)-4; /* -EINTR */
        }
        sched_sleep_ms_intr((end - now + 999999) / 1000000);
    }
    return 0;
}

extern uint64_t timer_get_ms(void);

/* The pipe's buffer and counter are under pipe->lock; user memory is
   copied outside it (a copy may fault, and a fault may sleep), through a
   bounce buffer of one pipe's size. */

/* Write up to PIPE_BUF_SIZE bytes of the user's `ubuf`. POSIX PIPE_BUF
   atomicity: a write of <= PIPE_BUF_SIZE bytes waits until it fits WHOLE.
   Writing whatever fits would split fixed-size records (Zerp's 20-byte
   messages don't divide 4096) and desync every reader that parses them.
   Larger writes may still be split. Bytes written, -EPIPE (no reader
   left), -EAGAIN (nonblock, no room), -EFAULT, -EINTR (dying). */
static int64_t pipe_write(KPipe *pipe, uint64_t ubuf, uint32_t size, bool nonblock) {
    uint8_t bounce[PIPE_BUF_SIZE];
    uint32_t len = size > PIPE_BUF_SIZE ? PIPE_BUF_SIZE : size;
    if (copy_from_user(bounce, (const void *)ubuf, len) != 0) return -14;
    uint32_t need = size <= PIPE_BUF_SIZE ? size : 1;
    uint64_t f = spin_lock_irqsave(&pipe->lock);
    while (PIPE_CAP - pipe->count < need) {
        if (pipe->is_pipe && pipe->readers == 0) { spin_unlock_irqrestore(&pipe->lock, f); return -32; }
        pipe->found_full = true;
        if (nonblock) { spin_unlock_irqrestore(&pipe->lock, f); return -11; }
        if (sched_dying() || sleep_interrupted()) { spin_unlock_irqrestore(&pipe->lock, f); return -4; }
        waitqueue_wait_locked(&pipe->write_wq, timer_get_ms() + PIPE_WAIT_RETRY_TICKS * 10, &pipe->lock);
        spin_lock(&pipe->lock);
    }
    if (pipe->is_pipe && pipe->readers == 0) { spin_unlock_irqrestore(&pipe->lock, f); return -32; }
    uint32_t written = 0;
    while (written < len && pipe->count < PIPE_CAP) {
        uint32_t n = len - written;
        if (n > PIPE_CAP - pipe->count) n = PIPE_CAP - pipe->count;
        if (n > PIPE_CAP - pipe->tail) n = PIPE_CAP - pipe->tail;
        memcpy(pipe->buffer + pipe->tail, bounce + written, n);
        pipe->tail = (pipe->tail + n) % PIPE_CAP;
        pipe->count += n;
        written += n;
    }
    spin_unlock_irqrestore(&pipe->lock, f);
    if (written > 0) {
        waitqueue_wake_all(&pipe->read_wq);
        waitqueue_wake_all(&g_poll_any_wq);
    }
    return written;
}

/* Read up to `size` bytes into the user's `ubuf`. Bytes read, 0 at EOF (no
   writer left), -EAGAIN (nonblock, empty), -EFAULT (what was taken is
   lost, as on Linux), -EINTR (dying). */
static int64_t pipe_read(KPipe *pipe, uint64_t ubuf, uint32_t size, bool nonblock) {
    uint8_t bounce[PIPE_BUF_SIZE];
    if (size > PIPE_BUF_SIZE) size = PIPE_BUF_SIZE;
    uint64_t f = spin_lock_irqsave(&pipe->lock);
    while (pipe->count == 0) {
        if (pipe->is_pipe && pipe->writers == 0) { spin_unlock_irqrestore(&pipe->lock, f); return 0; } /* EOF */
        if (nonblock) { spin_unlock_irqrestore(&pipe->lock, f); return -11; }
        if (sched_dying() || sleep_interrupted()) { spin_unlock_irqrestore(&pipe->lock, f); return -4; }
        waitqueue_wait_locked(&pipe->read_wq, timer_get_ms() + PIPE_WAIT_RETRY_TICKS * 10, &pipe->lock);
        spin_lock(&pipe->lock);
    }
    uint32_t read_bytes = 0;
    while (read_bytes < size && pipe->count > 0) {
        uint32_t n = size - read_bytes;
        if (n > pipe->count) n = pipe->count;
        if (n > PIPE_CAP - pipe->head) n = PIPE_CAP - pipe->head;
        memcpy(bounce + read_bytes, pipe->buffer + pipe->head, n);
        pipe->head = (pipe->head + n) % PIPE_CAP;
        pipe->count -= n;
        read_bytes += n;
    }
    spin_unlock_irqrestore(&pipe->lock, f);
    if (read_bytes > 0) {
        waitqueue_wake_all(&pipe->write_wq);
        waitqueue_wake_all(&g_poll_any_wq);
    }
    if (read_bytes && copy_to_user((void *)ubuf, bounce, read_bytes) != 0) return -14;
    return read_bytes;
}

/* eventfd: read takes the counter (or 1 of it, EFD_SEMAPHORE), 8 bytes */
static int64_t eventfd_read(KPipe *kp, uint64_t ubuf, uint64_t len, bool nonblock) {
    if (len < 8) return -22;                 /* -EINVAL */
    uint64_t f = spin_lock_irqsave(&kp->lock);
    while (kp->evcount == 0) {
        if (nonblock) { spin_unlock_irqrestore(&kp->lock, f); return -11; } /* -EAGAIN */
        if (sched_dying() || sleep_interrupted()) { spin_unlock_irqrestore(&kp->lock, f); return -4; }
        waitqueue_wait_locked(&kp->read_wq, timer_get_ms() + PIPE_WAIT_RETRY_TICKS * 10, &kp->lock);
        spin_lock(&kp->lock);
    }
    uint64_t v = kp->ev_semaphore ? 1 : kp->evcount;
    kp->evcount -= v;
    spin_unlock_irqrestore(&kp->lock, f);
    waitqueue_wake_all(&kp->write_wq);
    waitqueue_wake_all(&g_poll_any_wq);
    if (copy_to_user((void *)ubuf, &v, 8) != 0) return -14;
    return 8;
}

/* eventfd: write adds to the counter; blocks only at the very top */
static int64_t eventfd_write(KPipe *kp, uint64_t ubuf, uint64_t len, bool nonblock) {
    uint64_t v;
    if (len < 8) return -22;                 /* -EINVAL */
    if (copy_from_user(&v, (const void *)ubuf, 8) != 0) return -14;
    if (v == 0xFFFFFFFFFFFFFFFFULL) return -22;
    uint64_t f = spin_lock_irqsave(&kp->lock);
    while (EVENTFD_MAX - kp->evcount < v) {
        if (nonblock) { spin_unlock_irqrestore(&kp->lock, f); return -11; } /* -EAGAIN */
        if (sched_dying() || sleep_interrupted()) { spin_unlock_irqrestore(&kp->lock, f); return -4; }
        waitqueue_wait_locked(&kp->write_wq, timer_get_ms() + PIPE_WAIT_RETRY_TICKS * 10, &kp->lock);
        spin_lock(&kp->lock);
    }
    kp->evcount += v;
    spin_unlock_irqrestore(&kp->lock, f);
    if (v) {
        waitqueue_wake_all(&kp->read_wq);
        waitqueue_wake_all(&g_poll_any_wq);
    }
    return 8;
}

/* One read()/write() on a pipe end or an eventfd, KPipe held (see users) */
static int64_t kpipe_io(KPipe *kp, uint32_t kind, bool is_write, uint64_t ubuf, uint64_t len, bool nonblock) {
    if (kp->is_eventfd) {
        if (kind != 0xFFFFFFFC) return -9;
        return is_write ? eventfd_write(kp, ubuf, len, nonblock) : eventfd_read(kp, ubuf, len, nonblock);
    }
    if (is_write ? kind != 0xFFFFFFFB : kind != 0xFFFFFFFA) return -9;   /* the wrong end: -EBADF */
    uint32_t n = len > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)len;
    if (!is_write) {
        if (!n) return 0;
        int64_t got = pipe_read(kp, ubuf, n, nonblock);
        /* a longer read: what else is there already, without waiting */
        while (got > 0 && got % PIPE_BUF_SIZE == 0 && (uint64_t)got < n) {
            int64_t more = pipe_read(kp, ubuf + (uint64_t)got, n - (uint32_t)got, true);
            if (more <= 0) break;
            got += more;
        }
        return got;
    }
    if (n == 0) return 0;
    /* A blocking write writes it all, as Linux's: pipe_write() takes at
       most a buffer's worth, and the rest was returned as a short write --
       wine's requests to its server are longer ("wine client error:
       partial write 4096"). Nonblocking: what fits. */
    uint64_t done = 0;
    for (;;) {
        int64_t w = pipe_write(kp, ubuf + done, n - (uint32_t)done, nonblock);
        if (w < 0) {
            if (w == -32) signal_raise_current(13 /* SIGPIPE */);
            return done ? (int64_t)done : w;
        }
        done += (uint64_t)w;
        if (done >= n || w == 0) return (int64_t)done;
    }
}

/* Done with a KPipe taken by pipe_fast(): the last user of a closed one frees it */
static void kpipe_put(KPipe *kp) {
    uint64_t f = spin_lock_irqsave(&g_pipe_lock);
    bool gone = --kp->users == 0 && kp->dead;
    spin_unlock_irqrestore(&g_pipe_lock, f);
    if (gone) kfree(kp);
}

/* read()/write() on a pipe or an eventfd, outside the big kernel lock
   (kernel/syscall.c syscall_lock()): the fd is looked up and its KPipe
   taken under g_fdtab_lock -- nothing else of the fd table is touched.
   Returns false for any other kind of fd (the caller takes the big lock). */
static bool pipe_fast(bool is_write, uint64_t fd, uint64_t ubuf, uint64_t len, int64_t *out) {
    Process *proc = sched_current()->proc;
    if (!proc || fd >= MAX_OPEN_FILES) return false;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *vf = proc->fd_table[fd];
    uint32_t kind = vf ? vf->node.first_cluster : 0;
    if (!vf || (kind != 0xFFFFFFFA && kind != 0xFFFFFFFB && kind != 0xFFFFFFFC) ||
        vf->current_cluster >= MAX_PIPES) {
        spin_unlock_irqrestore(&g_fdtab_lock, f);
        return false;
    }
    bool nonblock = (proc->fd_oflags[fd] & LINUX_O_NONBLOCK) != 0;
    spin_lock(&g_pipe_lock);
    KPipe *kp = g_pipes[vf->current_cluster];
    if (kp) kp->users++;
    spin_unlock(&g_pipe_lock);
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    if (!kp) return false;
    *out = kpipe_io(kp, kind, is_write, ubuf, len, nonblock);
    kpipe_put(kp);
    return true;
}

extern BootInfo *g_boot_info;
extern uint32_t term_bg_color;
void console_print_char(BootInfo *info, char c, uint32_t fg, uint32_t bg);

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void wrmsr(uint32_t msr, uint64_t value) {
    uint32_t low = value & 0xFFFFFFFF;
    uint32_t high = value >> 32;
    __asm__ volatile("wrmsr" :: "a"(low), "d"(high), "c"(msr));
}

extern void *kmalloc(size_t size);
extern void kfree(void *ptr);

/* fd_table/fd_flags/fd_oflags used to be file-scope globals here, shared by
   every thread regardless of process. Now they live in Process (see
   include/wynland/process.h) -- each syscall_dispatcher() call shadows the
   names locally with the *current process's* arrays (see below), so the
   ~80 existing `fd_table[...]`-style call sites throughout this file are
   unchanged; only helpers declared outside syscall_dispatcher (like
   get_free_fd()) need the table passed in explicitly. */

/* ---- process lifecycle helpers (wait4/waitid/kill/exit_group) ---- */


#define LNX_ECHILD 10
#define LNX_EINTR  4
#define LNX_ESRCH  3
#define LNX_EPERM  1
#define LNX_EINVAL 22

/* Does child `c` of `caller` match a wait4()-style pid selector? */
static bool wait_matches(Process *caller, Process *c, int64_t pid)
{
    if (c->ppid != caller->pid || c->reaped || c == caller) return false;
    if (pid > 0)   return c->pid == (uint64_t)pid;
    if (pid == -1) return true;
    if (pid == 0)  return c->pgid == caller->pgid;
    return c->pgid == (uint64_t)(-pid);
}

/* Find (and unless !consume, reap) an exited child matching `pid`.
   Returns its pid, 0 for WNOHANG-and-none-yet, or -errno. Sleeps on the
   caller's child_wq otherwise; a deliverable signal interrupts (-EINTR). */
static int64_t do_wait(int64_t pid, bool nohang, bool consume, Process **found)
{
    extern uint64_t timer_get_ms(void);
    Process *caller = sched_current()->proc;
    for (;;) {
        uint64_t seq = waitqueue_seq();       /* (a child that ends after the look below is not slept through) */
        bool have_child = false;
        for (Process *c = process_list_head(); c; c = c->next) {
            if (!wait_matches(caller, c, pid)) continue;
            have_child = true;
            if (__atomic_load_n(&c->exited, __ATOMIC_ACQUIRE)) {
                /* (two threads may wait for it: one gets it) */
                uint64_t f = tasks_lock();
                bool mine = !c->reaped;
                if (mine && consume) c->reaped = true;
                tasks_unlock(f);
                if (!mine) continue;
                *found = c;
                return (int64_t)c->pid;
            }
        }
        if (!have_child) return -LNX_ECHILD;
        if (nohang) return 0;
        Thread *t = sched_current();
        if (signal_actionable(t) || sched_dying()) return -LNX_EINTR;
        waitqueue_wait_ms_seq(&caller->child_wq, timer_get_ms() + 1000, seq);
    }
}

/* May the caller signal `p`? root, or same uid (the real-uid rule). */
bool may_signal(Process *p)
{
    Process *me = sched_current()->proc;
    /* as Linux: our real or effective id is its real or saved one -- so a
       user can end the setuid program they started (ary at its prompt) */
    return me->uid == 0 || me->uid == p->ruid || me->uid == p->suid ||
           me->ruid == p->ruid || me->ruid == p->suid;
}

/* what kill() says of its sender */
static SigInfoK sender_info(int code)
{
    Process *me = sched_current()->proc;
    SigInfoK i = { .code = code, .pid = me->pid, .uid = me->ruid };
    return i;
}

/* Deliver `sig` to process `p`; sig 0 = existence check only. */
static int64_t signal_process(Process *p, int sig, const SigInfoK *i)
{
    if (p->pid == 0) return -LNX_EPERM;
    if (!may_signal(p)) return -LNX_EPERM;
    return signal_send(p, sig, i);   /* zombies exist until reaped; sig 0 only asks */
}

extern uint64_t timer_get_ms(void);

/* the ITIMER_REAL left as {interval, value} timevals */
static void itimer_get(Process *p, int64_t out[4])
{
    uint64_t now = sched_clock_ns(), at = p->alarm_at_ns, every = p->alarm_every_ns;
    uint64_t left = at > now ? (at - now + 999) / 1000 : at ? 1 : 0;
    out[0] = (int64_t)(every / 1000000000); out[1] = (int64_t)(every % 1000000000 / 1000);
    out[2] = (int64_t)(left / 1000000);     out[3] = (int64_t)(left % 1000000);
}

/* ---- ITIMER_REAL ------------------------------------------------------
   One thread sends the SIGALRMs, asleep until the next is due; out of the
   big lock (a process's alarm is under its signal lock). */
static Spinlock g_itimer_lock = SPINLOCK_INIT("itimer");
static WaitQueue g_itimer_wq;
static bool g_itimer_kick;

void itimer_thread(void *arg)
{
    (void)arg;
    bkl_drop();
    for (;;) {
        uint64_t f = spin_lock_irqsave(&g_itimer_lock);
        g_itimer_kick = false;
        spin_unlock_irqrestore(&g_itimer_lock, f);

        uint64_t next = 0, now = sched_clock_ns();
        for (Process *p = process_list_head(); p; p = p->next) {
            uint64_t at = __atomic_load_n(&p->alarm_at_ns, __ATOMIC_RELAXED);
            if (!at || p->exited) continue;
            if (at <= now) {
                f = spin_lock_irqsave(&p->siglock);
                at = p->alarm_at_ns;
                bool due = at && at <= now;
                if (due) {
                    uint64_t every = p->alarm_every_ns;     /* from when it was due: it does not drift */
                    p->alarm_at_ns = at = every ? at + every * ((now - at) / every + 1) : 0;
                }
                spin_unlock_irqrestore(&p->siglock, f);
                if (due) {
                    f = tasks_lock();
                    signal_send_locked(p, 14 /* SIGALRM */, NULL);
                    tasks_unlock(f);
                }
            }
            if (at && (!next || at < next)) next = at;
        }

        uint64_t until = SCHED_NO_DEADLINE;
        if (next) {
            now = sched_clock_ns();
            until = timer_get_ms() + (next > now ? (next - now + 999999) / 1000000 : 0);
        }
        f = spin_lock_irqsave(&g_itimer_lock);
        if (g_itimer_kick) spin_unlock_irqrestore(&g_itimer_lock, f);
        else waitqueue_wait_locked(&g_itimer_wq, until, &g_itimer_lock);
        if (f & 0x200) __asm__ volatile("sti");
    }
}

static void itimer_set(Process *p, uint64_t in_ns, uint64_t every_ns, int64_t was[4])
{
    uint64_t now = sched_clock_ns(), f = spin_lock_irqsave(&p->siglock);
    itimer_get(p, was);
    p->alarm_every_ns = every_ns;
    p->alarm_at_ns = in_ns ? now + in_ns : 0;
    spin_unlock_irqrestore(&p->siglock, f);
    if (!in_ns) return;
    f = spin_lock_irqsave(&g_itimer_lock);
    g_itimer_kick = true;
    spin_unlock_irqrestore(&g_itimer_lock, f);
    waitqueue_wake_all(&g_itimer_wq);
}

/* Unmap one user page and drop what the mapping owned: a private frame is
   freed; a shared one (PAGE_SHARED_MAP: fb0, SHM, DRM BO) is left to its
   owner, except that a mapping holding its own reference
   (PAGE_SHARED_REF: memfd) releases it. */
static void user_unmap_page(PageTable *pml4, uint64_t va)
{
    if (pte_swapped(vmm_get_pte_raw(pml4, va))) {   /* in swap: the slot goes */
        vmm_unmap_page(pml4, va);
        return;
    }
    uint64_t pte = vmm_get_pte(pml4, va);
    if (!pte) return;
    /* only the process's own pages: the kernel has mappings in the user
       half too (the virtio-gpu queues), shared with every process */
    if (!(pte & PAGE_USER)) return;
    vmm_unmap_page(pml4, va);
    if (!(pte & PAGE_SHARED_MAP) || (pte & PAGE_SHARED_REF))
        vmm_free_page_after_flush((void *)(uintptr_t)(pte & PAGE_ADDR_MASK));
}

/* The part of the address space a process may map, unmap and protect
   itself: the lower half, which holds nothing of the kernel's (include/
   wynland/memlayout.h), minus the first 64 KB (Linux's mmap_min_addr: a
   NULL dereference stays a fault). Above 2^47 is the canonical hole. */
#define USER_MAP_MIN     0x0000000000010000ULL
#define USER_MAP_MAX     0x0000800000000000ULL
#define USER_MAP_LEN_MAX (64ULL << 40)   /* one mapping, at most: programs reserve terabytes (V8, Wine, sanitizers) */
#define MLOCK_USER_MAX   (pmm_get_total_memory() / 8)   /* RLIMIT_MEMLOCK */
#define USER_MAP_RW_MAX  (64ULL << 30)   /* writable memory asked for at once, without MAP_NORESERVE */

static bool user_map_range_ok(uint64_t addr, uint64_t len)
{
    if (addr & (PAGE_SIZE - 1)) return false;
    if (len == 0 || len > USER_MAP_MAX) return false;
    uint64_t end = addr + len;
    return end > addr && addr >= USER_MAP_MIN && end <= USER_MAP_MAX;
}

/* Unmap every page in [addr, end) the process has, skipping the empty
   parts of the page tables whole. Caller checked the range. */
static void user_unmap_range(PageTable *pml4, uint64_t addr, uint64_t end)
{
    vmm_tlb_batch_begin();      /* other cores running this process: one flush */
    for (uint64_t a = vmm_next_mapped(pml4, addr, end); a < end;
         a = vmm_next_mapped(pml4, a + PAGE_SIZE, end))
        user_unmap_page(pml4, a);
    vmm_tlb_batch_end();
}

/* Does [addr, end) contain a page that isn't the process's own? The
   kernel keeps mappings in the user half too (the virtio-gpu queues). */
static bool range_has_kernel_pages(PageTable *pml4, uint64_t addr, uint64_t end)
{
    for (uint64_t a = vmm_next_mapped(pml4, addr, end); a < end;
         a = vmm_next_mapped(pml4, a + PAGE_SIZE, end))
        if (!pte_swapped(vmm_get_pte_raw(pml4, a)) && !(vmm_get_pte(pml4, a) & PAGE_USER)) return true;
    return false;
}

/* nothing of the process's in [a, end): no region recorded, no page mapped
   (an mmap() address hint is taken only then) */
static bool mmap_range_free(Process *p, PageTable *pml4, uint64_t a, uint64_t end)
{
    for (VMA *v = p->vma_list; v; v = v->next)
        if (v->start < end && v->end > a) return false;
    return vmm_next_mapped(pml4, a, end) >= end;
}

/* mmap() address slots, one PML4-sized region (1 TB here) per kind of
   mapping and 64 TB for the big anonymous ones; addresses come from a
   per-process bump pointer. At the slot's end it starts over and takes the
   ranges that are free again: a program that ran for days used to get
   -ENOMEM for good. 0: no such range. */
enum { MMAP_SLOT_FB, MMAP_SLOT_SHM, MMAP_SLOT_ANON, MMAP_SLOT_MEMFD, MMAP_SLOT_DRM, MMAP_SLOT_DMABUF, MMAP_SLOT_BIG };
static const uint64_t mmap_slot_base[7] = {
    0x610000000000ULL, 0x620000000000ULL, 0x630000000000ULL,
    0x640000000000ULL, 0x650000000000ULL, 0x660000000000ULL,
    0x100000000000ULL,
};
#define MMAP_SLOT_SIZE 0x010000000000ULL

static uint64_t mmap_bump(int slot, uint64_t size)
{
    Process *p = sched_current()->proc;
    if (slot == MMAP_SLOT_ANON && size > (16ULL << 30)) slot = MMAP_SLOT_BIG;
    const uint64_t base = mmap_slot_base[slot];
    const uint64_t end = base + (slot == MMAP_SLOT_BIG ? 64 * MMAP_SLOT_SIZE : MMAP_SLOT_SIZE);
    uint64_t cur = p->mmap_next[slot] ? p->mmap_next[slot] : base;
    if (!size || size > end - base) return 0;
    /* (the big ones' range takes mmap() hints too: never simply free) */
    bool look = slot == MMAP_SLOT_BIG || (p->mmap_wrapped >> slot & 1);
    if (!look && size <= end - cur) {
        p->mmap_next[slot] = cur + size;
        return cur;
    }
    PageTable *pml4 = vmm_get_current_pml4();
    for (int round = 0; round < 2; round++) {
        while (size <= end - cur) {
            uint64_t past = 0;                     /* the end of what is in the way */
            for (VMA *v = p->vma_list; v; v = v->next)
                if (v->start < cur + size && v->end > cur && v->end > past) past = v->end;
            if (!past) {
                uint64_t a = vmm_next_mapped(pml4, cur, cur + size);
                if (a >= cur + size) { p->mmap_next[slot] = cur + size; return cur; }
                past = a + PAGE_SIZE;
            }
            if (past >= end) break;
            cur = (past + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        }
        cur = base;
        p->mmap_wrapped |= (uint8_t)(1u << slot);
    }
    return 0;
}

/* Per-call tracing of open/openat/mkdir/pipe/eventfd/ioctl on the serial
   console. Off unless built with SYSCALL_TRACE=1: every line is written
   with interrupts off, a byte at a time, and Qt opens thousands of files
   at startup -- the trace alone stalled the system for seconds. */
#ifndef SYSCALL_TRACE
#define SYSCALL_TRACE 0
#endif
static inline void trace_str(const char *s)
{
    if (SYSCALL_TRACE) serial_write_string(s);
}

/* The lowest free fd, as POSIX wants (the close(0); dup(fd) idiom). An
   unopened 0-2 is the console, so it is free only once the process has
   closed it (Process.std_closed). */
static int get_free_fd(VfsFile **fd_table) {
    Process *p = sched_current()->proc;
    for (int i = 0; i < 3; i++)
        if (p->fd_table == fd_table && fd_table[i] == NULL && (p->std_closed & (1u << i))) return i;
    for (int i = 3; i < MAX_OPEN_FILES; i++) {
        if (fd_table[i] == NULL) {
            return i;
        }
    }
    return -1;
}

/* The fd number an open() took with get_free_fd() before opening the file,
   at the moment the file goes in: still free -- or, when another thread of
   the process took it meanwhile, the next free one. Opening can sleep on
   the filesystem's mutex, which gives the big kernel lock back: a second
   open() then found the same number free, both stored their files there,
   and both threads read one file (a parallel download's packages, PNGs
   decoded at once, came out as another file's bytes). -1: none free. */
static int fd_claim(VfsFile **fd_table, int hint) {
    if (hint >= 0 && hint < MAX_OPEN_FILES && fd_table[hint] == NULL) return hint;
    return get_free_fd(fd_table);
}

static VfsFile *fd_hold(Process *p, uint64_t fd);
static void fd_release(VfsFile *vf);
static VfsFile *fd_file(VfsFile **table, uint64_t fd);
static void fd_unhold(VfsFile **f) { fd_release(*f); }
static VfsFile *fd_hold_more(VfsFile *f) {
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    f->users++;
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    return f;
}
#define HELD __attribute__((cleanup(fd_unhold)))      /* a file from fd_hold(), let go where its name ends */

/* The current process's descriptors change under g_fdtab_lock, each in one
   step: open() and close() run outside the big lock, two threads at once. */

/* f takes a free number (`hint`, if it is one still); -1: none is */
static int fd_put(VfsFile **fd_table, int hint, VfsFile *f) {
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    int fd = fd_claim(fd_table, hint);
    if (fd >= 0) {
        fd_table[fd] = f;
        Thread *t = sched_current();
        if (t->fresh_n < 2) t->fresh_fd[t->fresh_n++] = (uint16_t)fd;   /* (its flags come after) */
    }
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    return fd;
}

/* fd's file leaves the table, the caller's to close; NULL: another thread took it first */
static void epoll_forget(VfsFile **fd_table, VfsFile *f);
static VfsFile *fd_take(Process *p, uint64_t fd) {
    if (fd >= MAX_OPEN_FILES) return NULL;
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *f = p->fd_table[fd];
    if (f) {
        p->fd_table[fd] = NULL;
        /* The next open()/socket() reusing this number must not inherit
           this fd's O_NONBLOCK or FD_CLOEXEC (only some creators set them). */
        p->fd_oflags[fd] = 0;
        p->fd_flags[fd] = 0;
        if (fd <= 2) p->std_closed |= (uint8_t)(1u << fd);
        epoll_forget(p->fd_table, f);
    }
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    return f;
}

/* what fd is of, when its file is of the kind `fc`; 0: it is not */
static uint32_t fd_object(Process *p, int fd, uint32_t fc) {
    if (fd < 0 || fd >= MAX_OPEN_FILES) return 0;
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *f = p->fd_table[fd];
    uint32_t r = f && f->node.first_cluster == fc ? f->current_cluster : 0;
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    return r;
}

/* is fd 0-2 the console (never opened, never closed)? */
static bool std_console(Process *p, uint64_t fd) {
    return fd <= 2 && p->fd_table[fd] == NULL && !(p->std_closed & (1u << fd));
}

/* An unopened 0-2 made a real open file of the console (/dev/tty, which
   reads and writes the same), for what needs one: dup() and fcntl() of it
   -- a shell saving stdout around `> /dev/null` and putting it back. */
static void std_materialize(Process *p, uint64_t fd) {
    if (!std_console(p, fd)) return;
    const bool big = bkl_take();
    VfsFile *f = vfs_open_flags("/dev/tty", 0x01 | 0x02);
    if (big) bkl_drop();
    if (!f) return;
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    bool put = std_console(p, fd);          /* (not another thread's meanwhile) */
    if (put) {
        p->fd_table[fd] = f;
        p->fd_flags[fd] = 0;
        p->fd_oflags[fd] = fd == 0 ? LINUX_O_RDONLY : LINUX_O_WRONLY;
    }
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    if (!put) vfs_close(f);
    /* the call under way began with "no file" there (fd_hold()) */
    Thread *t = sched_current();
    for (int i = 0; i < t->held_n; i++) if (t->held_no[i] == fd && !t->held_file[i]) t->held_no[i] = ~0ULL;
}

/* dma-buf (PRIME) fds for drivers/video/virtgpu_drm.c */
int drm_install_prime_fd(uint32_t idx, uint64_t size, bool cloexec)
{
    Process *p = sched_current()->proc;
    int fd = get_free_fd(p->fd_table);
    if (fd < 0) return -24; /* -EMFILE */
    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!f) return -12;
    memset(f, 0, sizeof(VfsFile));
    str_copy(f->node.name, "dmabuf");
    f->node.first_cluster = DRM_PRIME_FD;
    f->current_cluster = idx;
    f->node.size = (uint32_t)size;   /* lseek(SEEK_END) gives the buffer's size, as on Linux */
    if ((fd = fd_put(p->fd_table, fd, f)) < 0) { kfile_close(f); return -24; }
    p->fd_flags[fd] = cloexec ? 1 : 0;
    p->fd_oflags[fd] = LINUX_O_RDWR;
    return fd;
}

/* sync_file fds (a GPU fence): drivers/gpu/i915_uapi.c's sync files */
int drm_install_sync_fd(uint32_t idx, bool cloexec)
{
    Process *p = sched_current()->proc;
    int fd = get_free_fd(p->fd_table);
    if (fd < 0) return -24; /* -EMFILE */
    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!f) return -12;
    memset(f, 0, sizeof(VfsFile));
    str_copy(f->node.name, "sync_file");
    f->node.first_cluster = DRM_SYNC_FD;
    f->current_cluster = idx;
    if ((fd = fd_put(p->fd_table, fd, f)) < 0) { kfile_close(f); return -24; }
    p->fd_flags[fd] = cloexec ? 1 : 0;
    p->fd_oflags[fd] = LINUX_O_RDWR;
    return fd;
}

uint32_t drm_sync_fd_idx(int fd)
{
    Process *p = sched_current()->proc;
    return fd_object(p, fd, DRM_SYNC_FD);
}

uint32_t drm_prime_fd_bo(int fd)
{
    Process *p = sched_current()->proc;
    return fd_object(p, fd, DRM_PRIME_FD);
}

/* A program's argv or envp in the kernel's memory. s is NULL when the caller
   gave no array; else NULL-terminated, with room for a few more. */
typedef struct { char **s; int n, cap; } ArgList;
#define ARGLIST_SPARE 12              /* "#!": 4 levels of 2 more each */

static void arglist_free(ArgList *l) {
    for (int i = 0; i < l->n; i++) kfree(l->s[i]);
    if (l->s) kfree(l->s);
    l->s = NULL;
    l->n = l->cap = 0;
}

/* The user's NULL-terminated array of strings. *used counts what argv and
   envp take together: too much is an error the caller sees (-E2BIG), as on
   Linux -- what did not fit used to be left out without a word. */
static int64_t arglist_copy(ArgList *l, uint64_t uarray, uint64_t *used) {
    memset(l, 0, sizeof *l);
    if (!uarray) return 0;
    char *tmp = (char *)kmalloc(ARG_STR_MAX);
    if (!tmp) return -12;
    int64_t err = 0;
    for (;;) {
        if (l->n + ARGLIST_SPARE >= l->cap) {
            int ncap = l->cap ? l->cap * 2 : 64;
            char **ns = (char **)kmalloc((uint64_t)ncap * sizeof(char *));
            if (!ns) { err = -12; break; }
            if (l->n) memcpy(ns, l->s, (uint64_t)l->n * sizeof(char *));
            if (l->s) kfree(l->s);
            l->s = ns;
            l->cap = ncap;
        }
        l->s[l->n] = NULL;
        uint64_t u = 0;
        if (copy_from_user(&u, (const void *)(uarray + (uint64_t)l->n * 8), 8) != 0) { err = -14; break; }
        if (!u) break;
        int64_t len = strncpy_from_user(tmp, (const void *)u, ARG_STR_MAX);
        if (len < 0) { err = len == -36 ? -7 : len; break; }           /* -E2BIG */
        *used += (uint64_t)len + 1 + 8;
        if (*used > ARG_TOTAL_MAX) { err = -7; break; }
        char *b = (char *)kmalloc((uint64_t)len + 1);
        if (!b) { err = -12; break; }
        memcpy(b, tmp, (uint64_t)len + 1);
        l->s[l->n++] = b;
    }
    kfree(tmp);
    if (err) arglist_free(l);
    return err;
}

/* owner and times of a path's inode */
static void stat_fill_owner(struct linux_stat *st, const VfsStat *vst) {
    st->st_uid = vst->uid;
    st->st_gid = vst->gid;
    st->st_atime_sec = vst->atime;
    st->st_mtime_sec = vst->mtime;
    st->st_ctime_sec = vst->ctime;
}

/* an open file's size now (its own copy is as old as its last write) */
static int64_t file_size_now(VfsFile *f) {
    VfsStat now;
    if (vfs_fstat(f, &now) && !now.is_dir) f->node.size = now.size;
    return (int64_t)f->node.size;
}

/* Helper: fill a linux_stat structure from a VFS file descriptor */
static void fill_stat_from_fd(struct linux_stat *st, VfsFile *file) {
    memset(st, 0, sizeof(*st));
    st->st_dev     = 1;          /* Synthetic device number */
    st->st_ino     = (uint64_t)file->node.first_cluster;
    st->st_nlink   = 1;
    st->st_uid     = 0;
    st->st_gid     = 0;
    st->st_blksize = 4096;

    /* real files: the inode's own owner, permission bits and time
       (device sentinels below override) */
    const uint32_t perm = file->node.first_cluster < 0xFFFFFF00u && file->node.mode ? file->node.mode : 0;
    if (file->node.is_dir) {
        st->st_mode = S_IFDIR | (perm ? perm : 0755);
        st->st_size = 0;
    } else {
        st->st_mode = S_IFREG | (perm ? perm : 0644);
        st->st_size = (int64_t)file->node.size;
    }
    if (perm) {
        st->st_uid = file->node.uid;
        st->st_gid = file->node.gid;
        st->st_mtime_sec = st->st_ctime_sec = st->st_atime_sec = file->node.mtime;
    }
    /* as the inode is now: another program may have written to the file, or
       this one through another fd (SQLite took an old size for the truth) */
    VfsStat now;
    if (vfs_fstat(file, &now)) {
        st->st_mode = (now.is_dir ? S_IFDIR : S_IFREG) | now.mode;
        st->st_size = (int64_t)now.size;
        st->st_nlink = now.nlink;
        st->st_uid = now.uid;
        st->st_gid = now.gid;
        st->st_atime_sec = now.atime;
        st->st_mtime_sec = now.mtime;
        st->st_ctime_sec = now.ctime;
    }
    st->st_blocks = (st->st_size + 511) / 512;

    if (file->node.first_cluster == PTY_FD_MASTER || file->node.first_cluster == PTY_FD_SLAVE) {
        /* /dev/ptmx is (5,2); /dev/pts/N is (136,N) -- what ttyname()
           compares against stat("/dev/pts/N") */
        bool m = file->node.first_cluster == PTY_FD_MASTER;
        st->st_mode = S_IFCHR | (m ? 0666 : 0620);
        st->st_size = 0;
        st->st_rdev = m ? ((5u << 8) | 2u) : ((136u << 8) | (file->current_cluster & 0xFF));
        st->st_ino  = m ? 0x50000002ULL : 0x40000000ULL + file->current_cluster;
        st->st_dev  = m ? 1 : 2;
        st->st_blocks = 0;
        return;
    }
    if (file->node.first_cluster == USOCK_FD) {
        st->st_mode = 0140000 /* S_IFSOCK */ | 0777;
        st->st_size = 0;
        st->st_ino  = 0x10000000ULL + file->current_cluster;
    } else if (file->node.first_cluster == MEMFD_FD) {
        st->st_mode = S_IFREG | 0600;
        st->st_size = (int64_t)memfd_size((int)file->current_cluster);
        st->st_ino  = 0x20000000ULL + file->current_cluster;
    } else if (file->node.first_cluster == TIMERFD_FD || file->node.first_cluster == INOTIFY_FD) {
        st->st_mode = 0600; /* anon inode */
        st->st_size = 0;
        st->st_ino  = (file->node.first_cluster == TIMERFD_FD ? 0x30000000ULL : 0x38000000ULL) + file->current_cluster;
    }
    st->st_blocks = (st->st_size + 511) / 512;

    uint32_t fc = file->node.first_cluster;
    if (fc == 0xFFFFFFFA || fc == 0xFFFFFFFB) {          /* pipe ends: not seekable files */
        st->st_mode = 0010000 /* S_IFIFO */ | 0600;
        st->st_size = 0; st->st_blocks = 0;
        st->st_ino = 0x60000000ULL + file->current_cluster;
    } else if (fc == SOCK_FD_TCP || fc == SOCK_FD_UDP) {
        st->st_mode = 0140000 /* S_IFSOCK */ | 0777;
        st->st_size = 0; st->st_blocks = 0;
    } else if (fc == 0xFFFFFFFC) {                        /* eventfd: an anonymous inode */
        st->st_mode = 0600;
        st->st_size = 0; st->st_blocks = 0;
    } else if (fc == DEV_NULL || fc == DEV_URANDOM || fc == 0xFFFFFFED /* /dev/zero */ || fc == DEV_TTY) {
        st->st_mode = S_IFCHR | 0666;
        st->st_size = 0; st->st_blocks = 0;
        st->st_rdev = fc == DEV_NULL ? ((1u << 8) | 3u) : fc == DEV_URANDOM ? ((1u << 8) | 9u)
                    : fc == DEV_TTY ? ((5u << 8) | 0u) : ((1u << 8) | 5u);
    } else if (file->node.first_cluster == 0xFFFFFFF0) {
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = ((uint64_t)29 << 8) | 0; /* major 29, minor 0 */
    } else if (file->node.first_cluster == DRM_DEV_RENDER) {
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = ((uint64_t)226 << 8) | 128;
    } else if (file->node.first_cluster == DRM_DEV_CARD) {
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = ((uint64_t)226 << 8) | 0;
    } else if (str_compare(file->node.name, "renderd1") == 0) {
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = ((uint64_t)226 << 8) | 128;
    } else if (str_compare(file->node.name, "card0") == 0) {
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = ((uint64_t)226 << 8) | 0;
    }
}

/* stat of /proc/PID/fd/N: followed, the open file's own (as fstat() on it);
   not followed, a symlink. 1: not such a path. Chromium's zygote stats
   every entry of /proc/self/fd to find directories left open. */
uint64_t syscall_dispatcher(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, SyscallRegs *regs);
/* stdin/stdout/stderr that were never opened: the console */
static void fill_stat_console(struct linux_stat *st) {
    memset(st, 0, sizeof(*st));
    st->st_mode    = S_IFCHR | 0666;
    st->st_blksize = 4096;
    st->st_rdev    = ((uint64_t)5 << 8) | 0;
}
static int64_t proc_fd_stat(const char *path, bool nofollow, struct linux_stat *st) {
    const char *rest = NULL;
    Process *p = procfs_target(path, &rest);
    if (!p || !rest || rest[0] != 'f' || rest[1] != 'd' || rest[2] != '/') return 1;
    const char *q = rest + 3;
    if (*q < '0' || *q > '9') return -2;
    uint64_t n = 0;
    while (*q >= '0' && *q <= '9') { n = n * 10 + (uint64_t)(*q - '0'); if (n >= MAX_OPEN_FILES) return -2; q++; }
    if (*q) return -2;
    Process *me = sched_current()->proc;
    if (p != me && me->uid != 0 && me->uid != p->uid) return -13;
    VfsFile *f HELD = p == me || !p->exited ? fd_hold(p, n) : NULL;
    if (!f && !std_console(p, n)) return -2;
    if (nofollow) {
        memset(st, 0, sizeof(*st));
        st->st_dev = 2; st->st_ino = 0x71000000ULL + n; st->st_nlink = 1;
        st->st_mode = 0120000 | 0700;                 /* S_IFLNK */
        st->st_uid = p->uid; st->st_gid = p->gid; st->st_blksize = 4096;
        return 0;
    }
    if (f) fill_stat_from_fd(st, f); else fill_stat_console(st);
    return 0;
}

/* a character device node on the disk: S_IFCHR, its device number */
static void stat_chr(struct linux_stat *st, const VfsStat *v) {
    st->st_mode = S_IFCHR | (v->mode ? v->mode : 0666);
    st->st_size = 0;
    st->st_rdev = v->rdev;
}

typedef struct {
    SyscallRegs regs;
} CloneArg;

void clone_child_entry(void *arg) {
    CloneArg *ca = (CloneArg *)arg;
    extern void thread_enter_user_mode_clone(void *regs);
    thread_enter_user_mode_clone(&ca->regs);
}

/* Bound on how many struct wl_pollfd entries SYS_poll/SYS_ppoll will copy
   into a kernel-side array in one call. */
#define POLL_MAX_LOCAL 64           /* more of them: on the heap */

struct wl_pollfd { int fd; short events; short revents; };

/* epoll: an instance belongs to its file (EPOLL_FD, current_cluster =
   slot), counted like the other kernel objects (kfile_get/kfile_close):
   dup'd and inherited fds share it, the last close frees it. (Instances
   were looked up by fd NUMBER in one global table -- two processes with
   an epoll on the same fd number shared one -- and never freed.) The
   watched fds are numbers in the fd table of whoever waits, as on Linux
   for a single process. */
/* Chromium keeps one epoll per message-loop thread in every process:
   a few tabs already need hundreds. An instance is allocated on create
   and freed with its last holder. */
#define MAX_EPOLL_INSTANCES 4096
#define MAX_EPOLL_WATCHES 16384        /* fds in one set (the array grows) */
#define MAX_EPOLL_EVENTS 64            /* reported per epoll_wait */
#define EPOLLONESHOT_ (1u << 30)
#define EPOLLET_      (1u << 31)

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

struct epoll_event {
    uint32_t events;
    uint64_t data;
} __attribute__((packed));

typedef struct {
    int refs;                       /* the instance is freed at 0 */
    uint32_t idx;                   /* its slot in epoll_instances[] */
    struct EpollWatch {
        int target_fd;
        VfsFile *target_file;       /* the file it was added for (epoll_forget()) */
        struct epoll_event ev;
        bool armed;                 /* EPOLLONESHOT: false once reported, until MOD */
        bool out_reported;          /* EPOLLET: EPOLLOUT already said, until it drops */
    } *watches;
    int num_watches, cap_watches;
} EpollInstance;

static EpollInstance *epoll_instances[MAX_EPOLL_INSTANCES];
/* The instances' table, their counts and lists of watches change in the
   big lock and under this; epoll_fast() looks at them under this alone.
   (g_fdtab_lock -> g_epoll_lock -> the timers', the Unix sockets') */
static Spinlock g_epoll_lock = SPINLOCK_INIT("epoll");

static void epoll_unref(uint32_t i) {
    if (i >= MAX_EPOLL_INSTANCES) return;
    uint64_t f = spin_lock_irqsave(&g_epoll_lock);
    EpollInstance *e = epoll_instances[i];
    bool last = e && --e->refs <= 0;
    if (last) epoll_instances[i] = NULL;
    spin_unlock_irqrestore(&g_epoll_lock, f);
    if (!last) return;
    if (e->watches) kfree(e->watches);
    kfree(e);
}
static void epoll_ref(uint32_t i) {
    uint64_t f = spin_lock_irqsave(&g_epoll_lock);
    if (i < MAX_EPOLL_INSTANCES && epoll_instances[i]) epoll_instances[i]->refs++;
    spin_unlock_irqrestore(&g_epoll_lock, f);
}

static EpollInstance *epoll_of(VfsFile *f) {
    if (!f || f->node.first_cluster != EPOLL_FD || f->current_cluster >= MAX_EPOLL_INSTANCES) return NULL;
    EpollInstance *e = epoll_instances[f->current_cluster];
    return e && e->refs > 0 ? e : NULL;
}

static EpollInstance *get_epoll_instance(VfsFile **fd_table, int fd) {
    if (fd < 0 || fd >= MAX_OPEN_FILES) return NULL;
    return epoll_of(fd_file(fd_table, (uint64_t)fd));
}

/* close(fd): as on Linux, its registrations leave every epoll set of the
   process (unless another fd still holds the same file). They stayed: a
   new fd with the number got EEXIST from EPOLL_CTL_ADD -- dbus-daemon
   then turned away every client that got that number. */
static void epoll_forget(VfsFile **fd_table, VfsFile *f) {
    /* (g_fdtab_lock held: the number is not free before its registrations
       are gone -- its next file would get EEXIST) */
    if (!f->epolled) return;                              /* in no set: most files */
    /* another fd of this process on the same object (dup() copies the
       wrapper): the object stays open, its registrations too */
    for (int j = 0; j < MAX_OPEN_FILES; j++) {
        const VfsFile *g = fd_table[j];
        if (g && g != f && g->node.first_cluster == f->node.first_cluster && g->current_cluster == f->current_cluster) return;
    }
    /* by file, not number: a set shared with a fork() child holds the
       parent's files (the child has copies), untouched by its closes */
    spin_lock(&g_epoll_lock);
    for (int i = 0; i < MAX_EPOLL_INSTANCES; i++) {
        EpollInstance *inst = epoll_instances[i];
        for (int w = 0; inst && w < inst->num_watches; ) {
            if (inst->watches[w].target_file == f) inst->watches[w] = inst->watches[--inst->num_watches];
            else w++;
        }
    }
    f->epolled = false;
    spin_unlock(&g_epoll_lock);
}

static int do_poll(VfsFile **fd_table, struct wl_pollfd *fds, uint64_t nfds, int64_t timeout_ms);

/* One pass over an instance's watches, never sleeping (syscalls run with
   interrupts off: it is atomic). Fills events (up to max) and returns how
   many are ready; with events NULL it only says whether any is, changing
   nothing. The set is read afresh each time, so a waiter sees watches
   added or changed while it slept.
   - EPOLLERR/EPOLLHUP are reported whatever the mask asks, as on Linux.
   - EPOLLONESHOT: a reported watch is disarmed until EPOLL_CTL_MOD.
   - EPOLLET reports EPOLLOUT once per rise (a socket is nearly always
     writable: level-triggered it woke the waiter in a loop); EPOLLIN stays
     level-triggered -- a spurious wakeup costs an EAGAIN, a missed one
     hangs the program.
   - Watched fds are numbers in the waiter's fd table; one that is not
     open there is skipped (a forked child that closed its copy must not
     take the parent's watch away). */
/* watch i has `rev` (poll's bits): its event into the list if it is one
   to report now; false: the list is full */
static bool epoll_report(EpollInstance *inst, int i, uint32_t rev, struct epoll_event *events, int max, int *count) {
    struct EpollWatch *w = &inst->watches[i];
    uint32_t want = w->ev.events, ev = rev & 0x2000;
    if (rev & 0x0001) ev |= EPOLLIN;
    if ((rev & 0x0004) && !((want & EPOLLET_) && w->out_reported)) ev |= EPOLLOUT;
    if (rev & (0x0008 | 0x0020)) ev |= EPOLLERR;
    if (rev & 0x0010) ev |= EPOLLHUP;
    if (!ev) return true;
    if (!events) { *count = 1; return false; }
    if (*count >= max) return false;
    /* (once: a waiter outside the big lock may be at the same watch) */
    if ((want & EPOLLONESHOT_) && !__atomic_exchange_n(&w->armed, false, __ATOMIC_ACQ_REL)) return true;
    events[*count].events = ev;
    events[*count].data = w->ev.data;
    ++*count;
    if (ev & EPOLLOUT) w->out_reported = true;
    return true;
}

static bool epoll_watch(EpollInstance *inst, int i, struct EpollWatch *out) {
    uint64_t fl = spin_lock_irqsave(&g_epoll_lock);
    const bool ok = i < inst->num_watches;
    if (ok) *out = inst->watches[i];
    spin_unlock_irqrestore(&g_epoll_lock, fl);
    return ok;
}

static int epoll_depth;
static int epoll_collect(EpollInstance *inst, VfsFile **fd_table, struct epoll_event *events, int max) {
    if (epoll_depth >= 5) return 0;            /* nested epolls, as deep as Linux allows */
    epoll_depth++;
    int count = 0;
    struct EpollWatch now;
    for (int i = 0; epoll_watch(inst, i, &now); i++) {
        if (!now.armed) continue;
        int t = now.target_fd;
        VfsFile *tf HELD = fd_hold(sched_current()->proc, (uint64_t)t);
        if (!tf) continue;
        uint32_t want = now.ev.events;
        struct wl_pollfd one = { t, 0, 0 };
        if (want & EPOLLIN) one.events |= 0x0001;
        if (want & EPOLLOUT) one.events |= 0x0004;
        one.events |= want & 0x2000;                /* EPOLLRDHUP */
        if (do_poll(fd_table, &one, 1, 0) < 0) continue;
        bool rose = !(one.revents & 0x0004);        /* it dropped: the next rise counts */
        /* (it dropped and rose between two looks: a send() that found no
           room, and the acknowledgement right after) */
        if ((want & EPOLLET_) && events && tf->node.first_cluster == SOCK_FD_TCP &&
            tcp_sock_edge((int)tf->current_cluster)) rose = true;
        if ((want & EPOLLET_) && events && tf->node.first_cluster == 0xFFFFFFFB && (one.revents & 0x0004)) {
            KPipe *kp = tf->current_cluster < MAX_PIPES ? g_pipes[tf->current_cluster] : NULL;
            if (kp && __atomic_exchange_n(&kp->found_full, false, __ATOMIC_ACQ_REL)) rose = true;
        }
        /* still that watch? Another thread's close() moves the list: what is
           ready would be told of (and disarm) the watch that took its place */
        uint64_t fl = spin_lock_irqsave(&g_epoll_lock);
        const struct EpollWatch *w = &inst->watches[i];
        const bool same = i < inst->num_watches && w->target_fd == t && w->target_file == now.target_file;
        if (same && rose) inst->watches[i].out_reported = false;
        const bool more = !same || epoll_report(inst, i, (uint32_t)(uint16_t)one.revents, events, max, &count);
        spin_unlock_irqrestore(&g_epoll_lock, fl);
        if (!same) i--;                             /* (whichever is here now) */
        if (!more) break;
    }
    epoll_depth--;
    return count;
}

/* signalfd: the signals a file takes, and which of them wait for the
   calling thread (pending while blocked, as signalfd users block them) */
static uint64_t sigfd_mask(const VfsFile *f) {
    return (uint64_t)f->current_cluster | ((uint64_t)f->current_cluster_offset << 32);
}
static uint64_t sigfd_pending(const VfsFile *f) {
    return signal_pending(sigfd_mask(f));
}

/* poll() on an epoll fd: readable when one of its watches is ready (the
   Wayland server's event loop is an epoll the toolkit polls) */
static bool epoll_file_ready(VfsFile *f, VfsFile **fd_table) {
    EpollInstance *inst = epoll_of(f);
    return inst && epoll_collect(inst, fd_table, NULL, 0) > 0;
}

/* the earliest expiry (ms) of a timerfd an epoll set watches, nested sets
   too; 0: none. Nothing wakes a waiter when a timerfd expires, so the
   wait must not sleep past it: epoll_wait used to nap its 50 ms instead --
   PipeWire's data loop, on a ~21 ms timer, played its sound 3-4x slow. */
extern uint32_t timerfd_poll(int idx, WaitQueue **wq, uint64_t *wake_ms);
static uint64_t epoll_next_timer(EpollInstance *inst, VfsFile **fd_table, int depth) {
    uint64_t best = 0;
    if (depth >= 5) return 0;
    struct EpollWatch now;
    for (int i = 0; epoll_watch(inst, i, &now); i++) {
        if (!now.armed) continue;
        int t = now.target_fd;
        VfsFile *f HELD = fd_hold(sched_current()->proc, (uint64_t)t);
        if (!f) continue;
        uint64_t w = 0;
        if (f->node.first_cluster == TIMERFD_FD) { WaitQueue *wq; timerfd_poll((int)f->current_cluster, &wq, &w); }
        else if (f->node.first_cluster == EPOLL_FD) { EpollInstance *in = epoll_of(f); if (in) w = epoll_next_timer(in, fd_table, depth + 1); }
        if (w && (!best || w < best)) best = w;
    }
    return best;
}

extern uint64_t timer_get_ms(void);

/* Poll `nfds` KERNEL-owned wl_pollfd entries for readiness, genuinely
   blocking (not spinning) until at least one is ready or `timeout_ms`
   elapses (-1 = block forever, 0 = one immediate check, >0 = real tick
   budget). Shared by SYS_poll/SYS_ppoll (case 7/271 below, which copy the
   user-supplied array in/out around this) and SYS_epoll_wait (case
   232/281, whose own pfds array is a local kernel stack buffer that was
   NEVER user memory -- it used to reach this same loop via a recursive
   syscall_dispatcher(7, (uint64_t)pfds, ...) call, which broke the moment
   case 7 started validating a1 as a genuine user pointer, since a kernel
   stack address is never PAGE_USER). Takes fd_table explicitly since it's
   a local in the calling syscall_dispatcher() invocation (per-process,
   see the top of that function), not a global this can reach on its own. */
/* send(), write() on a TCP or UDP socket: all of the ways in. MSG_* flags
   as recv() and send() have them. */
enum { MSGF_PEEK = 2, MSGF_TRUNC = 0x20, MSGF_DONTWAIT = 0x40, MSGF_NOSIGNAL = 0x4000 };
static int64_t inet_send(const VfsFile *f, uint32_t oflags, uint64_t buf, uint64_t len, uint32_t flags,
                         uint32_t ip, uint16_t port) {
    bool nonblock = (oflags & LINUX_O_NONBLOCK) || (flags & MSGF_DONTWAIT);
    if (f->node.first_cluster == SOCK_FD_TCP) {
        if (f->current_cluster == TCP_FD_NOT_CONNECTED) return -32;   /* -EPIPE, as on Linux */
        int64_t r = tcp_sock_send((int)f->current_cluster, (const void *)buf, len, nonblock);
        if (r == -32 && !(flags & MSGF_NOSIGNAL)) signal_raise_current(13 /* SIGPIPE */);
        return r;
    }
    if (len > UDP_MAX_PAYLOAD) return -90;                            /* -EMSGSIZE */
    uint8_t k[UDP_MAX_PAYLOAD];
    if (len && copy_in_any(k, (const void *)buf, len) != 0) return -14;
    return udp_socket_sendto((int)f->current_cluster, k, (uint32_t)len, ip, port);
}
static int64_t inet_recv(const VfsFile *f, uint32_t oflags, uint64_t buf, uint64_t len, uint32_t flags,
                         uint32_t *ip, uint16_t *port, uint32_t *full) {
    bool nonblock = (oflags & LINUX_O_NONBLOCK) || (flags & MSGF_DONTWAIT), peek = (flags & MSGF_PEEK) != 0;
    if (f->node.first_cluster == SOCK_FD_TCP) {
        if (f->current_cluster == TCP_FD_NOT_CONNECTED) return -107;  /* -ENOTCONN */
        return tcp_sock_recv((int)f->current_cluster, (void *)buf, len, nonblock, peek);
    }
    return udp_socket_recvfrom((int)f->current_cluster, (void *)buf, len > 65536 ? 65536 : (uint32_t)len,
                               ip, port, nonblock, peek, full);
}
static bool is_inet_fd(const VfsFile *f) {
    return f && (f->node.first_cluster == SOCK_FD_TCP || f->node.first_cluster == SOCK_FD_UDP);
}


/* /proc/self/maps, generated from the process's VMA list into a memfd
   (read with the ordinary memfd read path). glibc's pthread_getattr_np()
   finds the main thread's stack in it -- Qt's QML engine sizes its JS
   stack limit from that and refused to run any JS without it. */
static int proc_maps_memfd(Process *pr) {
    int mi = memfd_new("maps");
    if (mi < 0) return mi;
    __attribute__((cleanup(kmutex_unlock_at))) KMutex *mm = pr->mm;
    kmutex_lock(mm);
    char line[96];
    uint64_t off = 0;
    /* In address order, as Linux's, and the main stack's line last -- on
       Linux it is the highest mapping, here it is not (0x6000.., ld.so at
       0x7000..). glibc's pthread_getattr_np() stops reading at the stack's
       line and fclose() lseek()s over what is left in its buffer: glycin's
       sandbox forbids lseek, its image loaders died of SIGSYS (GTK 3
       programs aborted on their first icon). The VMA list is unsorted:
       each round takes the next start above the last. */
    uint64_t last = 0;
    bool any = false, stack_done = false;
    for (;;) {
        VMA *v = NULL;
        for (VMA *c = pr->vma_list; c; c = c->next) {
            if ((c->flags & VMA_GUARD) || c->start == 0x600000000000ULL) continue;
            if (any && c->start <= last) continue;
            if (!v || c->start < v->start) v = c;
        }
        if (!v && !stack_done) {
            stack_done = true;
            for (VMA *c = pr->vma_list; c; c = c->next)
                if (!(c->flags & VMA_GUARD) && c->start == 0x600000000000ULL) { v = c; break; }
        }
        if (!v) break;
        if (v->start != 0x600000000000ULL) { last = v->start; any = true; }
        int k = 0;
        for (int sh = 44; sh >= 0; sh -= 4) line[k++] = "0123456789abcdef"[(v->start >> sh) & 0xF];
        line[k++] = '-';
        for (int sh = 44; sh >= 0; sh -= 4) line[k++] = "0123456789abcdef"[(v->end >> sh) & 0xF];
        line[k++] = ' ';
        line[k++] = (v->prot & VMA_PROT_READ) ? 'r' : '-';
        line[k++] = (v->prot & VMA_PROT_WRITE) ? 'w' : '-';
        line[k++] = (v->prot & VMA_PROT_EXEC) ? 'x' : '-';
        line[k++] = 'p';
        const char *rest = " 00000000 00:00 0";
        while (*rest) line[k++] = *rest++;
        if (v->start == 0x600000000000ULL) { /* elf.c's main thread stack */
            const char *st = "                          [stack]";
            while (*st) line[k++] = *st++;
        }
        line[k++] = '\n';
        memfd_pwrite(mi, off, line, (uint64_t)k);
        off += (uint64_t)k;
    }
    return mi;
}

/* /proc/sys values programs read (bubblewrap the overflow ids and the
   user namespace limit): the text, or NULL */
static const char *proc_sys_text(const char *path) {
    static const struct { const char *p, *t; } k[] = {
        { "/proc/sys/kernel/overflowuid", "65534\n" },
        { "/proc/sys/kernel/overflowgid", "65534\n" },
        { "/proc/sys/user/max_user_namespaces", "1024\n" },
        { "/proc/sys/user/max_pid_namespaces", "1024\n" },
        { "/proc/sys/user/max_mnt_namespaces", "1024\n" },
        { "/proc/sys/user/max_net_namespaces", "1024\n" },
        { "/proc/sys/kernel/unprivileged_userns_clone", "1\n" },
        { "/proc/sys/kernel/apparmor_restrict_unprivileged_userns", "0\n" },
        { "/proc/sys/kernel/pid_max", "4194304\n" },
        { "/proc/sys/kernel/ngroups_max", "32\n" },
        { "/proc/sys/fs/nr_open", "128\n" },
        /* kernel/inotify.c's limits (Chromium's file watcher reads them) */
        { "/proc/sys/fs/inotify/max_user_watches", "1024\n" },
        { "/proc/sys/fs/inotify/max_user_instances", "128\n" },
        { "/proc/sys/fs/inotify/max_queued_events", "16384\n" },
        /* the DRM nodes' own uevent: libdrm's drmGetDeviceNameFromFd2()
           takes DEVNAME from it (Mesa names the device to Wayland clients) */
        { "/sys/dev/char/226:0/uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n" },
        { "/sys/dev/char/226:128/uevent", "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\nDEVTYPE=drm_minor\n" },
    };
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
        if (str_compare(path, k[i].p) == 0) return k[i].t;
    return NULL;
}

/* /proc/meminfo, cpuinfo, stat, uptime, loadavg and the CPU lists in
   /sys/devices/system/cpu: made when opened (what fastfetch, top and the
   Boehm GC in w3m read; glibc's get_nprocs(), which sizes the thread pools
   of Qt, WebKit, GStreamer and make -j, counts the cores here). */
typedef struct { char *b; uint32_t n, cap; } PText;
static void pt_s(PText *t, const char *s) { while (*s && t->n + 1 < t->cap) t->b[t->n++] = *s++; }
static void pt_u(PText *t, uint64_t v) { char d[24]; uint_to_str(v, d); pt_s(t, d); }
static void pt_kv(PText *t, const char *k, uint64_t kb) { pt_s(t, k); pt_u(t, kb); pt_s(t, " kB\n"); }
static void pt_cs(PText *t, uint64_t cs) { pt_u(t, cs / 100); pt_s(t, cs % 100 < 10 ? ".0" : "."); pt_u(t, cs % 100); }

static bool path_is_under(const char *path, const char *dir) {
    while (*dir) if (*path++ != *dir++) return false;
    return true;
}

static void cpuid4(uint32_t leaf, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

static bool proc_info_text(const char *path, PText *t) {
    uint64_t ms = timer_get_ms(), cs = ms / 10;
    if (str_compare(path, "/proc/meminfo") == 0) {
        uint64_t total = pmm_get_total_memory() / 1024, free = pmm_get_free_memory() / 1024;
        pt_kv(t, "MemTotal:       ", total);
        pt_kv(t, "MemFree:        ", free);
        /* the file cache counts as free: it goes when RAM is wanted (the
           shell's meter showed up to a quarter of the RAM too much) */
        extern uint32_t pcache_unused_pages(void);
        uint64_t cached = (uint64_t)pcache_pages() * 4;
        pt_kv(t, "MemAvailable:   ", free + (uint64_t)pcache_unused_pages() * 4);
        pt_kv(t, "Buffers:        ", 0);
        pt_kv(t, "Cached:         ", cached);
        pt_kv(t, "SwapCached:     ", 0);
        pt_kv(t, "Shmem:          ", 0);
        pt_kv(t, "SReclaimable:   ", 0);
        uint64_t st, sf;
        swap_stats(&st, &sf);
        pt_kv(t, "SwapTotal:      ", st / 1024);
        pt_kv(t, "SwapFree:       ", sf / 1024);
        return true;
    }
    if (str_compare(path, "/proc/cpuinfo") == 0) {
        uint32_t r[4], v[4], brand[13] = {0};
        cpuid4(0, v);
        char vendor[13];
        memcpy(vendor, &v[1], 4); memcpy(vendor + 4, &v[3], 4); memcpy(vendor + 8, &v[2], 4);
        vendor[12] = 0;
        cpuid4(1, r);
        uint32_t fam = (r[0] >> 8) & 0xF, model = (r[0] >> 4) & 0xF, step = r[0] & 0xF;
        if (fam == 0xF) fam += (r[0] >> 20) & 0xFF;
        if (fam >= 6) model |= ((r[0] >> 16) & 0xF) << 4;
        uint32_t ecx1 = r[2], edx1 = r[3];
        cpuid4(0x80000000, v);
        if (v[0] >= 0x80000004) for (uint32_t i = 0; i < 3; i++) cpuid4(0x80000002 + i, &brand[i * 4]);
        const char *name = (const char *)brand;
        while (*name == ' ') name++;
        uint32_t ebx7 = 0;
        cpuid4(0, v);
        if (v[0] >= 7) { cpuid4(7, v); ebx7 = v[1]; }
        for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
        pt_s(t, "processor\t: "); pt_u(t, cpu);
        pt_s(t, "\nvendor_id\t: "); pt_s(t, vendor);
        pt_s(t, "\ncpu family\t: "); pt_u(t, fam);
        pt_s(t, "\nmodel\t\t: "); pt_u(t, model);
        pt_s(t, "\nmodel name\t: "); pt_s(t, *name ? name : "unknown");
        pt_s(t, "\nstepping\t: "); pt_u(t, step);
        pt_s(t, "\nphysical id\t: 0\nsiblings\t: "); pt_u(t, g_cpu_count);
        pt_s(t, "\ncore id\t\t: "); pt_u(t, cpu);
        pt_s(t, "\ncpu cores\t: "); pt_u(t, g_cpu_count);
        pt_s(t, "\napicid\t\t: "); pt_u(t, g_cpus[cpu].apic_id);
        pt_s(t, "\nflags\t\t:");
        static const struct { uint8_t reg, bit; const char *n; } fl[] = {
            { 0, 0, "fpu" }, { 0, 4, "tsc" }, { 0, 15, "cmov" }, { 0, 23, "mmx" }, { 0, 25, "sse" },
            { 0, 26, "sse2" }, { 1, 0, "pni" }, { 1, 9, "ssse3" }, { 1, 12, "fma" }, { 1, 19, "sse4_1" },
            { 1, 20, "sse4_2" }, { 1, 23, "popcnt" }, { 1, 25, "aes" }, { 1, 28, "avx" },
            { 2, 3, "bmi1" }, { 2, 5, "avx2" }, { 2, 8, "bmi2" }, { 2, 16, "avx512f" },
        };
        for (unsigned i = 0; i < sizeof(fl) / sizeof(fl[0]); i++) {
            uint32_t reg = fl[i].reg == 0 ? edx1 : fl[i].reg == 1 ? ecx1 : ebx7;
            if (reg & (1u << fl[i].bit)) { pt_s(t, " "); pt_s(t, fl[i].n); }
        }
        pt_s(t, "\n\n");
        }
        return true;
    }
    if (str_compare(path, "/proc/stat") == 0) {
        /* user nice system idle ...: each core's ticks (kernel/irq.c
           tick_account, 1 kHz) in USER_HZ (100), and their sum */
        uint64_t su = 0, ss = 0, si = 0;
        for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
            su += g_cpus[cpu].ticks_user; ss += g_cpus[cpu].ticks_sys; si += g_cpus[cpu].ticks_idle;
        }
        pt_s(t, "cpu  "); pt_u(t, su / 10); pt_s(t, " 0 "); pt_u(t, ss / 10); pt_s(t, " "); pt_u(t, si / 10); pt_s(t, " 0 0 0 0 0 0\n");
        for (uint32_t cpu = 0; cpu < g_cpu_count; cpu++) {
            pt_s(t, "cpu"); pt_u(t, cpu); pt_s(t, " "); pt_u(t, g_cpus[cpu].ticks_user / 10); pt_s(t, " 0 ");
            pt_u(t, g_cpus[cpu].ticks_sys / 10); pt_s(t, " "); pt_u(t, g_cpus[cpu].ticks_idle / 10); pt_s(t, " 0 0 0 0 0 0\n");
        }
        pt_s(t, "intr 0\nctxt 0\nbtime "); pt_u(t, rtc_get_unix_time() - ms / 1000);
        pt_s(t, "\nprocesses 0\nprocs_running 1\nprocs_blocked 0\n");
        return true;
    }
    if (str_compare(path, "/sys/devices/system/cpu/online") == 0 ||
        str_compare(path, "/sys/devices/system/cpu/possible") == 0 ||
        str_compare(path, "/sys/devices/system/cpu/present") == 0) {
        pt_s(t, "0");
        if (g_cpu_count > 1) { pt_s(t, "-"); pt_u(t, g_cpu_count - 1); }
        pt_s(t, "\n");
        return true;
    }
    if (str_compare(path, "/proc/uptime") == 0) {
        pt_cs(t, cs); pt_s(t, " "); pt_cs(t, cs); pt_s(t, "\n");
        return true;
    }
    if (str_compare(path, "/proc/loadavg") == 0) {
        pt_s(t, "0.00 0.00 0.00 1/1 1\n");
        return true;
    }
    return false;
}

static int proc_text_memfd(const char *t) {
    int mi = memfd_new("procsys");
    if (mi < 0) return mi;
    uint64_t n = 0;
    while (t[n]) n++;
    memfd_pwrite(mi, 0, t, n);
    return mi;
}

/* /proc/self/mounts and friends: the one filesystem there is (df, mount,
   findmnt read these) */
static int proc_mounts_memfd(bool mountinfo) {
    int mi = memfd_new("mounts");
    if (mi < 0) return mi;
    /* the caller's mounts (kernel/sandbox.c) */
    char *t = (char *)kmalloc(8192);
    if (!t) { memfd_unref(mi); return -12; }
    uint32_t n = sandbox_mountinfo(t, 8192, mountinfo);
    memfd_pwrite(mi, 0, t, n);
    kfree(t);
    return mi;
}

/* A path argument of a syscall, made absolute: relative paths are taken
   from the working directory or, for the *at() calls, from the directory
   open on dirfd (AT_FDCWD = the working directory). Not normalized: the
   ext2 lookup walks real "." and ".." entries, so "l/../x" through a
   symlink l still means what it means on Linux. Returns 0 or -errno;
   "" is -ENOENT (AT_EMPTY_PATH is the caller's business). */
#define AT_FDCWD_ (-100)

/* /proc's files are recognised by their path ("/proc/self/fd/3"), not
   found on the disk. A path that reaches the system's /proc directory
   another way -- through a mount, after pivot_root: bubblewrap reads
   "/oldroot/proc/self/fd/7" -- is the same file: rewritten to "/proc/..." */
/* the inode of the system's /proc directory (0 if there is none) */
static bool path_is_under(const char *path, const char *dir);
static uint32_t proc_inode(void) {
    static uint32_t proc_ino;
    if (!proc_ino) {
        VfsStat st;
        sandbox_real_root(true);
        if (vfs_stat("/proc", &st)) proc_ino = st.first_cluster;
        sandbox_real_root(false);
    }
    return proc_ino;
}

/* path with every symlink in it resolved (and . and .. folded), as Linux's
   /proc/PID/exe names the file that runs: Firefox started as /usr/bin/firefox
   (-> ../lib/firefox/firefox) looks for firefox-bin and its libraries
   beside readlink("/proc/self/exe"), and found /usr/bin ("Exec failed with
   error: No such file or directory"). Left as it is if it cannot be done. */
static void exe_realpath(char *path) {
    if (path[0] != '/') return;
    PATH_BUF(out); PATH_BUF(rest); PATH_BUF(tmp); PATH_BUF(target);
    uint32_t ol = 0, hops = 0;
    out[0] = 0;
    str_copy(rest, path + 1);
    const char *r = rest;
    while (*r) {
        while (*r == '/') r++;
        if (!*r) break;
        uint32_t n = 0;
        while (r[n] && r[n] != '/') n++;
        if (n == 1 && r[0] == '.') { r += n; continue; }
        if (n == 2 && r[0] == '.' && r[1] == '.') {
            while (ol && out[ol - 1] != '/') ol--;
            if (ol) ol--;
            out[ol] = 0;
            r += n;
            continue;
        }
        if (ol + 1 + n >= MAX_PATH) return;
        out[ol++] = '/';
        memcpy(out + ol, r, n);
        ol += n;
        out[ol] = 0;
        r += n;
        int tl = vfs_readlink(out, target, MAX_PATH - 1);
        if (tl <= 0) continue;                      /* not a link: keep it */
        if (++hops > 40) return;                    /* a loop */
        target[tl] = 0;
        /* the link's target, then what was left after it */
        uint32_t tn = 0;
        for (const char *q = target; *q && tn < MAX_PATH - 1; q++) tmp[tn++] = *q;
        for (const char *q = r; *q && tn < MAX_PATH - 1; q++) tmp[tn++] = *q;
        if (tn >= MAX_PATH - 1) return;
        tmp[tn] = 0;
        if (target[0] == '/') ol = 0;               /* absolute: from the root */
        else { while (ol && out[ol - 1] != '/') ol--; if (ol) ol--; }   /* relative: beside the link */
        out[ol] = 0;
        str_copy(rest, tmp);
        r = rest;
    }
    if (!ol) { out[0] = '/'; out[1] = 0; }
    str_copy(path, out);
}

static void proc_canonical(char *path) {
    uint32_t proc_ino = proc_inode();
    if (!proc_ino) return;
    for (uint32_t i = 1; path[i]; i++) {
        if (path[i] != '/' || path[i + 1] != 'p' || path[i + 2] != 'r' || path[i + 3] != 'o' ||
            path[i + 4] != 'c' || (path[i + 5] != '/' && path[i + 5] != 0)) continue;
        /* nothing that leaves /proc again ("/x/proc/../home/u/file" would
           lose its mount context) */
        bool dotdot = false;
        for (uint32_t k = i + 5; path[k] && !dotdot; k++)
            if (path[k] == '/' && path[k + 1] == '.' && path[k + 2] == '.' && (path[k + 3] == '/' || !path[k + 3]))
                dotdot = true;
        if (dotdot) return;
        PATH_BUF(prefix);
        memcpy(prefix, path, i + 5);
        prefix[i + 5] = 0;
        VfsStat st;
        if (!vfs_stat(prefix, &st) || st.first_cluster != proc_ino) continue;
        uint32_t k = 0;
        while (path[i + k]) { path[k] = path[i + k]; k++; }
        path[k] = 0;
        return;
    }
}

static int64_t user_path_at_raw(int dirfd, uint64_t up, char *out);

/* "dir/" names dir: mkdir and rmdir take it so on Linux (git makes
   .git/hooks/ that way). "/" stays. */
static void strip_trailing_slashes(char *p)
{
    size_t n = 0;
    while (p[n]) n++;
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
}

/* /proc/PID/root (and below it): the process's root directory -- here
   always "/", there are no chroots. PipeWire looks for /proc/PID/root/
   .flatpak-info to tell sandboxed clients apart; without the directory it
   took every client for a Flatpak and waited for portal permissions that
   never came. */
static void proc_root_path(char *path) {
    const char *leaf = NULL;
    if (!procfs_target(path, &leaf) || !leaf) return;
    if (!(leaf[0] == 'r' && leaf[1] == 'o' && leaf[2] == 'o' && leaf[3] == 't' && (leaf[4] == 0 || leaf[4] == '/'))) return;
    PATH_BUF(t);
    const char *q = leaf + 4;
    int k = 0;
    t[k++] = '/';
    while (*q == '/') q++;
    while (*q && k < MAX_PATH - 1) t[k++] = *q++;
    t[k] = 0;
    str_copy(path, t);
}

/* /dev/null and its like: nothing behind them, no lock needed at all */
static bool plain_dev(uint32_t fc) { return fc == DEV_NULL || fc == DEV_ZERO || fc == DEV_URANDOM; }
static bool plain_dev_path(const char *path) {
    return str_compare(path, "/dev/null") == 0 || str_compare(path, "/dev/zero") == 0 ||
           str_compare(path, "/dev/urandom") == 0 || str_compare(path, "/dev/random") == 0;
}

/* A name the disk alone answers for. The others -- /proc (wherever it is
   mounted), /sys, /dev, the file the kernel makes up -- look at processes,
   drivers and terminals (path_big()). */
static bool path_on_disk(const char *path) {
    if (plain_dev_path(path)) return true;
    if (path_is_under(path, "/dev/") || path_is_under(path, "/sys") || str_compare(path, "/etc/mtab") == 0) return false;
    for (const char *q = path; *q; q++)
        if (q[0] == '/' && q[1] == 'p' && q[2] == 'r' && q[3] == 'o' && q[4] == 'c' && (q[5] == '/' || !q[5])) return false;
    return true;
}

/* Of those, the names whose answers come from what is still the big lock's:
   drivers and terminals. /proc looks at processes, which have locks of
   their own. */
static bool path_big(const char *path) {
    return !path_is_under(path, "/proc") || path_is_under(path, "/proc/acpi") ||
           path_is_under(path, "/proc/sysrq") || path_is_under(path, "/proc/sys/kernel/wx");
}

/* The path a system call names, in the kernel's memory; the big lock is
   taken here when it is one that needs it (path_big()). */
static int64_t user_path_at(int dirfd, uint64_t up, char *out) {
    int64_t r = user_path_at_raw(dirfd, up, out);
    if (r == 0 && !path_on_disk(out)) {
        proc_canonical(out);
        proc_root_path(out);
        if (!path_on_disk(out) && path_big(out)) bkl_lock();
    }
    return r;
}

/* what is looked up and what is then done with it: one step for the others */
extern KRwLock g_fs_lock;                       /* drivers/fs/ext2.c */
extern KMutex *vfs_pos_mutex(const VfsFile *f);
static inline int fs_step_begin(void) { krw_lock(&g_fs_lock); return 0; }
static inline void fs_step_end(int *x) { (void)x; krw_unlock(&g_fs_lock); }
#define FS_STEP() int _fs_step __attribute__((cleanup(fs_step_end), unused)) = fs_step_begin()

static int64_t user_path_at_raw(int dirfd, uint64_t up, char *out) {
    PATH_BUF(rel);
    if (!up) return -14;
    int64_t n = strncpy_from_user(rel, (const void *)up, MAX_PATH);
    if (n < 0) return n;                      /* -EFAULT, -ENAMETOOLONG */
    if (!rel[0]) return -2;
    if (rel[0] == '/') { str_copy(out, rel); return 0; }
    Process *pr = sched_current()->proc;
    PATH_BUF(base);
    bool procdir = false;                    /* (dirfd is held: fd_args()) */
    if (dirfd == AT_FDCWD_) {
        KStr *cwd = kstr_read(&pr->cwd);
        str_copy(base, cwd ? cwd->s : "/");
        kstr_put(cwd);
    } else {
        VfsFile *df = dirfd < 0 || dirfd >= MAX_OPEN_FILES ? NULL : fd_file(pr->fd_table, (uint64_t)dirfd);
        if (!df) return -9;                                                          /* -EBADF */
        procdir = df->node.first_cluster == PROCDIR_FD;
        if (!df->node.is_dir) return -20;                                            /* -ENOTDIR */
        if (df->node.first_cluster == PROCDIR_FD) str_copy(base, df->node.name);      /* /proc/PID */
        else if (!vfs_dir_path(df->node.first_cluster, base, MAX_PATH)) {
            /* a directory outside our root leads nowhere -- but the system's
               /proc, opened before a pivot_root (bubblewrap's proc_fd), is
               only ever the virtual /proc */
            if (df->node.first_cluster != proc_inode()) return -2;
            str_copy(base, "/proc");
        }
    }
    uint64_t bl = 0, rl = 0;
    while (base[bl]) bl++;
    while (rel[rl]) rl++;
    if (bl + 1 + rl + 1 > MAX_PATH) return -36;                                      /* -ENAMETOOLONG */
    memcpy(out, base, bl);
    if (bl == 0 || out[bl - 1] != '/') out[bl++] = '/';
    memcpy(out + bl, rel, rl + 1);
    /* under a /proc directory fd: "." parts and a trailing '/' folded --
       /proc is known by its path, and "/proc/." after a chroot() into an
       empty directory (Chromium's renderers: openat(proc_fd, ".")) was
       looked for on the disk, where there is no /proc any more */
    if (procdir) {
        uint64_t w = 0;
        for (uint64_t r = 0; out[r]; ) {
            if (out[r] == '/' && out[r + 1] == '.' && (out[r + 2] == '/' || !out[r + 2])) { r += 2; continue; }
            if (out[r] == '/' && out[r + 1] == '/') { r++; continue; }
            out[w++] = out[r++];
        }
        while (w > 1 && out[w - 1] == '/') w--;
        out[w] = 0;
    }
    return 0;
}

/* A new fd on one side of PTY idx (a reference on it); -errno. Opening a
   slave may make it the caller's controlling terminal. */
static int pty_new_fd(VfsFile **fd_table, uint32_t *fd_flags, uint32_t *fd_oflags, int idx, bool master, int linux_flags) {
    int fd = get_free_fd(fd_table);
    if (fd < 0) return -24;                      /* -EMFILE */
    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!f) return -12;
    memset(f, 0, sizeof(VfsFile));
    str_copy(f->node.name, master ? "ptmx" : "pts");
    f->node.first_cluster = master ? PTY_FD_MASTER : PTY_FD_SLAVE;
    f->current_cluster = (uint32_t)idx;
    pty_ref(idx, master);
    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return -24; }
    fd_set_open_flags(fd_flags, fd_oflags, fd, (linux_flags & ~3) | LINUX_O_RDWR);
    if (!master) pty_open_slave(idx, sched_current()->proc, (linux_flags & 0400) != 0 /* O_NOCTTY */);
    return fd;
}

/* /dev/ptmx (a new PTY's master), /dev/pts/N (its slave), /dev/tty (the
   caller's terminal, when that is a PTY): an fd, or -errno; 1 when the
   path is none of these */
/* /proc/self/{uid_map,gid_map,setgroups} (kernel/sandbox.c): an fd, or 1
   when the path is none of them */
static int64_t open_sandbox_proc(const char *path, int linux_flags, VfsFile **fd_table, uint32_t *fd_flags, uint32_t *fd_oflags) {
    uint64_t gpid = 0;
    int kind = sandbox_proc_file(path, &gpid);
    bool proc_root = str_compare(path, "/proc") == 0 || str_compare(path, "/proc/") == 0;
    if (!kind && (proc_root || sandbox_proc_dir(path))) {
        /* /proc/self, /proc/PID (of our pid namespace), their ns/: a
           directory to open files of with openat() (bubblewrap writes its
           child's uid_map this way) */
        int fd = get_free_fd(fd_table);
        if (fd < 0) return -24;
        VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
        if (!f) return -12;
        memset(f, 0, sizeof(VfsFile));
        str_copy(f->node.name, path);
        f->node.first_cluster = PROCDIR_FD;
        f->node.is_dir = true;
        f->node.mode = 0555;
        if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return -24; }
        fd_set_open_flags(fd_flags, fd_oflags, fd, linux_flags & ~3);
        return fd;
    }
    if (!kind) return 1;
    int fd = get_free_fd(fd_table);
    if (fd < 0) return -24;                      /* -EMFILE */
    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!f) return -12;
    memset(f, 0, sizeof(VfsFile));
    str_copy(f->node.name, kind == 1 ? "uid_map" : kind == 2 ? "gid_map" : "setgroups");
    f->node.first_cluster = PROCNS_FD;
    f->node.mode = 0644;
    f->current_cluster = (uint32_t)kind;
    f->dir_entry_sector = (uint32_t)gpid;      /* whose (unused by these files otherwise) */
    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return -24; }
    fd_set_open_flags(fd_flags, fd_oflags, fd, linux_flags);
    return fd;
}

static int64_t open_tty_path(const char *path, int linux_flags, VfsFile **fd_table, uint32_t *fd_flags, uint32_t *fd_oflags) {
    if (str_compare(path, "/dev/ptmx") == 0 || str_compare(path, "/dev/pts/ptmx") == 0) {
        int idx = pty_alloc();
        if (idx < 0) return idx;
        int fd = pty_new_fd(fd_table, fd_flags, fd_oflags, idx, true, linux_flags);
        if (fd < 0) { pty_ref(idx, true); pty_unref(idx, true); }
        return fd;
    }
    if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        path[5] == 'p' && path[6] == 't' && path[7] == 's' && path[8] == '/' && path[9] >= '0' && path[9] <= '9') {
        int idx = 0;
        const char *q = path + 9;
        while (*q >= '0' && *q <= '9') idx = idx * 10 + (*q++ - '0');
        if (*q || !pty_exists(idx)) return -2;
        return pty_new_fd(fd_table, fd_flags, fd_oflags, idx, false, linux_flags);
    }
    if (str_compare(path, "/dev/tty") == 0) {
        int idx = pty_ctty(sched_current()->proc);
        if (idx >= 0) return pty_new_fd(fd_table, fd_flags, fd_oflags, idx, false, linux_flags | 0400);
        return 1;   /* no PTY: the console device, as before */
    }
    return 1;
}

static bool path_begins(const char *path, const char *with) {
    while (*with) if (*path++ != *with++) return false;
    return true;
}

/* Why creating `path` failed: its directory is missing (-ENOENT), not a
   directory (-ENOTDIR) or not writable for the caller (-EACCES). */
static int64_t create_errno(const char *path) {
    PATH_BUF(dir);
    int n = 0, last = 0;
    while (path[n] && n < MAX_PATH - 1) { dir[n] = path[n]; if (path[n] == '/') last = n; n++; }
    dir[last ? last : 1] = 0;
    if (n - (last + 1) >= MAX_FILENAME) return -36;    /* -ENAMETOOLONG */
    VfsStat st;
    if (!vfs_stat(dir, &st)) return -2;
    if (!st.is_dir) return -20;
    if (!vfs_may_access(dir, 2 | 1)) return -13;
    {   /* a full disk is ENOSPC (mkdir said "Input/output error") */
        extern void vfs_statfs(uint64_t *bsize, uint64_t *blocks, uint64_t *bfree, uint64_t *files, uint64_t *ffree);
        uint64_t bs, bl, bf, fi, ff;
        vfs_statfs(&bs, &bl, &bf, &fi, &ff);
        if (bf == 0 || ff == 0) return -28;
    }
    return -5;   /* -EIO: the filesystem said no */
}

/* the umask in force (022 until umask() is called) */
static uint32_t proc_umask(const Process *p) {
    return p->umask_set ? p->umask : 022;
}

/* What vfs_open_flags() does not know about, checked before it: O_EXCL,
   O_DIRECTORY, and directories are not opened for writing. 0 or -errno. */
static int64_t open_precheck(const char *path, int linux_flags) {
    extern bool vfs_display_device_denied(const char *path);
    if (vfs_display_device_denied(path)) return -13; /* -EACCES */
    if (linux_flags & (3 | 01000)) {                            /* /proc/PID/exe: a running program's file */
        extern struct Process *procfs_target(const char *path, const char **rest);
        const char *rest = NULL;
        if (procfs_target(path, &rest) && rest && str_compare(rest, "exe") == 0) return -26;   /* -ETXTBSY */
    }
    VfsStat st;
    bool exists = vfs_stat(path, &st);
    if ((linux_flags & 0100) && (linux_flags & 0200) && (exists || vfs_lstat(path, &st))) return -17; /* -EEXIST */
    if (!exists) return 0;
    if ((linux_flags & 0200000) && !st.is_dir) return -20;      /* O_DIRECTORY: -ENOTDIR */
    if (st.is_dir && (linux_flags & 3)) return -21;             /* -EISDIR */
    if ((linux_flags & (3 | 01000)) && process_exe_busy(st.first_cluster)) return -26;   /* a program running: -ETXTBSY */
    return 0;
}

/* an opened file's path, for readlink("/proc/self/fd/N") */
static void remember_path(VfsFile *f, const char *path) {
    uint32_t n = 0;
    while (path[n]) n++;
    KStr *was = f->path;
    f->path = kstr_new(path, n);
    kstr_put(was);
}

/* readlink() for paths no mock above claimed: /proc/self/exe is the running
   image; anything else is read from the ext2 symlink (-EINVAL for an
   existing path that is not one, as on Linux). It used to be -ENOENT for everything, so glibc's
   realpath() decided every path was missing (Qt then found no QML
   modules, no plugins). */
static uint64_t readlink_fallback(const char *path, uint64_t ubuf, uint64_t bufsiz) {
    /* sysfs's GPU (the DRM nodes' device, PCI 0000:00:02.0): libdrm's
       drmGetDevices2() -- Chromium's and Electron's own copy -- takes the bus
       from realpath(".../device/subsystem") and the device's files from
       realpath(".../device"). glibc's realpath() readlinks every component:
       each one here is there (-EINVAL: not a link) but for the two links;
       ENOENT on /sys/dev/char/226:128 made it find no GPU, and Chromium drew
       without one. */
    {
        static const char *const there[] = { "/sys", "/sys/dev", "/sys/dev/char", "/sys/dev/char/226:0", "/sys/dev/char/226:128",
            "/sys/devices", "/sys/devices/pci0000:00", "/sys/devices/pci0000:00/0000:00:02.0",
            "/sys/devices/pci0000:00/0000:00:02.0/drm", "/sys/devices/pci0000:00/0000:00:02.0/drm/card0",
            "/sys/devices/pci0000:00/0000:00:02.0/drm/renderD128", "/sys/devices/pci0000:00/0000:00:02.0/uevent",
            "/sys/devices/pci0000:00/0000:00:02.0/vendor", "/sys/devices/pci0000:00/0000:00:02.0/device",
            "/sys/devices/pci0000:00/0000:00:02.0/subsystem_vendor", "/sys/devices/pci0000:00/0000:00:02.0/subsystem_device",
            "/sys/devices/pci0000:00/0000:00:02.0/revision", "/sys/bus", "/sys/bus/pci", "/sys/bus/pci/drivers",
            "/sys/bus/pci/drivers/i915", "/sys/bus/pci/drivers/virtio-pci", NULL };
        for (int k = 0; there[k]; k++)
            if (str_compare(path, there[k]) == 0) return (uint64_t)-22;   /* -EINVAL */
        if (str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/subsystem") == 0) {
            static const char t[] = "../../../bus/pci";
            uint64_t n = sizeof t - 1;
            if (n > bufsiz) n = bufsiz;
            if (copy_to_user((void *)ubuf, t, n) != 0) return (uint64_t)-14;
            return n;
        }
    }
    const char *fdp = "/proc/self/fd/";
    int pl = 0;
    while (fdp[pl] && path[pl] == fdp[pl]) pl++;
    if (!fdp[pl] && path[pl] >= '0' && path[pl] <= '9') {
        Process *pr = sched_current()->proc;
        int fd = 0;
        const char *q = path + pl;
        while (*q >= '0' && *q <= '9') {
            fd = fd * 10 + (*q++ - '0');
            if (fd >= MAX_OPEN_FILES) return (uint64_t)-2;   /* it overflowed into a negative index */
        }
        VfsFile *f HELD = *q ? NULL : fd_hold(pr, (uint64_t)fd);
        if (!f) return (uint64_t)-2;
        PATH_BUF(t);
        uint32_t fc = f->node.first_cluster;

        if (fc == PTY_FD_SLAVE) {
            str_copy(t, "/dev/pts/");
            char num[16];
            uint_to_str(f->current_cluster, num);
            int k = 9;
            for (int m = 0; num[m]; m++) t[k++] = num[m];
            t[k] = 0;
        } else if (fc == PTY_FD_MASTER) {
            str_copy(t, "/dev/ptmx");
        } else if (f->node.is_dir && fc < 0xFFFFFF00u && vfs_dir_path(fc, t, MAX_PATH)) {
            /* a directory: its path */
        } else if (f->path) {
            str_copy(t, f->path->s);         /* a file: what it was opened as */
        } else {
            return (uint64_t)-2;   /* names of other fds are not kept */
        }
        uint64_t len = 0;
        while (t[len]) len++;
        if (len > bufsiz) len = bufsiz;
        if (copy_to_user((void *)ubuf, t, len) != 0) return (uint64_t)-14;
        return len;
    }
    if (path[0] == '/' && path[1] == 'p' && path[2] == 'r' && path[3] == 'o' && path[4] == 'c' &&
        path[5] == '/' && path[6] == 's' && path[7] == 'e' && path[8] == 'l' && path[9] == 'f' &&
        path[10] == '/' && path[11] == 'n' && path[12] == 's' && path[13] == '/') {
        char t[64];
        if (!sandbox_ns_link(path + 14, t, sizeof(t))) return (uint64_t)-2;
        uint64_t len = 0;
        while (t[len]) len++;
        if (len > bufsiz) len = bufsiz;
        if (copy_to_user((void *)ubuf, t, len) != 0) return (uint64_t)-14;
        return len;
    }
    /* /proc/self: the reader's PID (its namespace's) */
    if (str_compare(path, "/proc/self") == 0) {
        char t[24];
        uint_to_str(pid_to_ns(sched_current()->proc->pid, sched_current()->proc), t);
        uint64_t len = 0;
        while (t[len]) len++;
        if (len > bufsiz) len = bufsiz;
        if (copy_to_user((void *)ubuf, t, len) != 0) return (uint64_t)-14;
        return len;
    }
    /* /proc/PID/exe (self too): the image it runs -- another user's
       process only for root, as on Linux */
    {
        const char *rest = NULL;
        Process *pr = procfs_target(path, &rest);
        if (pr && rest && str_compare(rest, "exe") == 0) {
            Process *me = sched_current()->proc;
            if (pr != me && me->uid != 0 && me->uid != pr->uid) return (uint64_t)-13;   /* -EACCES */
            KStr *exe = kstr_read(&pr->exe);
            if (!exe) return (uint64_t)-2;
            uint64_t len = exe->len < bufsiz ? exe->len : bufsiz;
            if (copy_to_user((void *)ubuf, exe->s, len) != 0) len = (uint64_t)-14;
            kstr_put(exe);
            return len;
        }
        /* the process's directory, or a file or directory in it: there,
           but not a symlink. glibc's realpath() readlinks every component
           of /proc/self/exe -- "/proc/597" said ENOENT and it gave up
           (wine finds ntdll.so from realpath("/proc/self/exe")). */
        if (pr && rest) {
            static const char *const plain[] = { "", "fd", "fdinfo", "ns", "task", "stat", "status", "statm",
                "cmdline", "comm", "environ", "maps", "smaps", "mounts", "mountinfo", "limits", "cgroup",
                "auxv", "attr", "io", "oom_score_adj", "loginuid", "sessionid", "uid_map", "gid_map",
                "setgroups", "mem", "pagemap", "wchan", "personality", "schedstat", "net", NULL };
            for (int k = 0; plain[k]; k++)
                if (str_compare(rest, plain[k]) == 0) return (uint64_t)-22;   /* -EINVAL */
        }
    }
    PATH_BUF(target);
    int n = vfs_readlink(path, target, MAX_PATH);
    if (n == -1) return (uint64_t)-2;                /* -ENOENT */
    if (n < 0) return (uint64_t)-22;                 /* -EINVAL: not a symlink */
    if ((uint64_t)n > bufsiz) n = (int)bufsiz;
    if (copy_to_user((void *)ubuf, target, (uint64_t)n) != 0) return (uint64_t)-14;
    return (uint64_t)n;
}

static int do_poll(VfsFile **fd_table, struct wl_pollfd *fds, uint64_t nfds, int64_t timeout_ms) {
    /* Deadline and sleeps both on the 1 kHz clock: a timeout expires
       neither early nor up to a 100 Hz tick late. */
    uint64_t deadline_ms = (timeout_ms < 0) ? SCHED_NO_DEADLINE : timer_get_ms() + (uint64_t)timeout_ms;
    { extern void stall_report(void); stall_report(); }   /* (what the stall watchdog caught: kernel/stallwatch.c) */

    for (;;) {
        /* read before looking: a wake-up after the look (from a pipe
           written outside the big lock) keeps the sleep below from starting */
        uint64_t seq = waitqueue_seq();
        if (fds) {
            for (uint64_t i = 0; i < nfds; i++) fds[i].revents = 0;
        }

        int ready = 0;
        VfsFile *kept HELD = NULL;   /* the one file, held while we sleep on its queue: another thread may close it (as Linux) */
        WaitQueue *single_wq = NULL; /* only meaningful when nfds == 1 and that one fd isn't ready yet */
        uint64_t timer_wake_ms = 0;  /* earliest watched timerfd expiry; nothing wakes us for it */

        for (uint64_t i = 0; i < nfds; i++) {
            int fd = fds[i].fd;
            if (fd < 0 && fds) continue;   /* poll(): a negative fd is ignored */
            VfsFile *file HELD = fd < 0 ? NULL : fd_hold(sched_current()->proc, (uint64_t)fd);
            if (!file) {
                if (fds) fds[i].revents = 0x0020; // POLLNVAL
                ready++;
                continue;
            }
            if (nfds == 1 && timeout_ms != 0) kept = fd_hold_more(file);
            if (file->node.first_cluster == DRM_SYNC_FD) {
                /* a GPU fence: readable once signaled */
                extern bool i915_syncfile_ready(uint32_t i, WaitQueue **wq);
                WaitQueue *wq = NULL;
                if (i915_syncfile_ready(file->current_cluster, &wq)) {
                    if (fds && (fds[i].events & 0x0001)) { fds[i].revents |= 0x0001; ready++; }
                } else {
                    single_wq = wq;
                }
                continue;
            }
            if (IS_DRM_DEV(file->node.first_cluster)) {
                /* readable = a page-flip event is waiting */
                if (drm_poll_ready(file->current_cluster)) {
                    if (fds && (fds[i].events & 0x0001)) { fds[i].revents |= 0x0001; ready++; }
                } else {
                    single_wq = drm_event_wq(file->current_cluster);
                }
                if (fds && (fds[i].events & 0x0004)) { fds[i].revents |= 0x0004; ready++; }
                continue;
            }

            if (file->node.first_cluster == 0xFFFFFFFA || // Pipe Read
                file->node.first_cluster == 0xFFFFFFFC)   // Eventfd
            {
                int p_idx = file->current_cluster;
                if (p_idx >= 0 && p_idx < MAX_PIPES && g_pipes[p_idx] != NULL) {
                    KPipe *p = g_pipes[p_idx];
                    if (p->is_eventfd) {
                        bool r = p->evcount > 0, w = p->evcount < EVENTFD_MAX;
                        if (fds && r && (fds[i].events & 0x0001)) { fds[i].revents |= 0x0001; ready++; }
                        else if (fds && w && (fds[i].events & 0x0004)) { fds[i].revents |= 0x0004; ready++; }
                        else single_wq = &p->read_wq;
                        if (fds && r && w && (fds[i].events & 0x0004)) fds[i].revents |= 0x0004;
                        continue;
                    }
                    if (p->count == 0 && p->is_pipe && p->writers == 0) {
                        if (fds) fds[i].revents |= 0x0010 | (fds[i].events & 0x0001); // POLLHUP (+POLLIN: read gives EOF)
                        ready++;
                    } else if (p->count > 0) {
                        if (fds && (fds[i].events & 0x0001)) { // POLLIN
                            fds[i].revents |= 0x0001;
                            ready++;
                        }
                    } else {
                        single_wq = &p->read_wq;
                    }
                }
            }
            else if (file->node.first_cluster == 0xFFFFFFFB) { // Pipe Write
                uint32_t pw = file->current_cluster;
                if (pw < MAX_PIPES && g_pipes[pw] && g_pipes[pw]->is_pipe && g_pipes[pw]->readers == 0) {
                    if (fds) fds[i].revents |= 0x0008; // POLLERR
                    ready++;
                } else if (pw < MAX_PIPES && g_pipes[pw] && g_pipes[pw]->is_pipe &&
                           PIPE_CAP - g_pipes[pw]->count < PIPE_BUF_SIZE) {
                    /* full: it said "writable", and a program that waits
                       for room went round at 100 % of a core */
                    single_wq = &g_pipes[pw]->write_wq;
                } else if (fds && (fds[i].events & 0x0004)) { // POLLOUT
                    fds[i].revents |= 0x0004;
                    ready++;
                }
            }
            else if (file->node.first_cluster == PTY_FD_MASTER || file->node.first_cluster == PTY_FD_SLAVE) {
                WaitQueue *wq = NULL;
                uint32_t rev = pty_poll((int)file->current_cluster, file->node.first_cluster == PTY_FD_MASTER,
                                        fds ? (uint32_t)(uint16_t)fds[i].events : 0, &wq);
                if (rev) {
                    if (fds) fds[i].revents |= (int16_t)rev;
                    ready++;
                } else {
                    single_wq = wq;
                }
            }
            else if (file->node.first_cluster == USOCK_FD || file->node.first_cluster == TIMERFD_FD) {
                WaitQueue *wq = NULL;
                uint32_t want = fds ? (uint32_t)(uint16_t)fds[i].events : 0;
                uint32_t rev;
                if (file->node.first_cluster == USOCK_FD) {
                    rev = usock_poll((int)file->current_cluster, want, &wq);
                } else {
                    uint64_t w = 0;
                    rev = timerfd_poll((int)file->current_cluster, &wq, &w) & (want | UPOLLERR | UPOLLHUP);
                    if (w && (timer_wake_ms == 0 || w < timer_wake_ms)) timer_wake_ms = w;
                }
                if (rev) {
                    if (fds) fds[i].revents |= (short)rev;
                    ready++;
                } else {
                    single_wq = wq;
                }
            }
            else if (file->node.first_cluster == SOCK_FD_UDP) {
                /* readable only with a datagram queued ("always readable"
                   sent glibc's resolver into empty reads); always writable */
                short ev = fds ? fds[i].events : 0;
                short rev = (short)(ev & 0x0004);
                if (udp_socket_readable((int)file->current_cluster)) rev |= (short)(ev & 0x0001);
                if (fds) fds[i].revents |= rev;
                if (rev) ready++;
                else single_wq = udp_socket_wq((int)file->current_cluster);
            }
            else if (file->node.first_cluster == SOCK_FD_TCP) {
                /* Real readiness: "always readable" made a non-blocking
                   client (curl: poll(socket, eventfd) then read) fall into
                   a blocking recv once the server went quiet -- forever. */
                short ev = fds ? fds[i].events : 0;
                WaitQueue *wq = NULL;
                uint32_t is = file->current_cluster == TCP_FD_NOT_CONNECTED ? 0x0004   /* unconnected: writable (connect) */
                            : tcp_sock_poll((int)file->current_cluster, &wq);
                short rev = (short)(is & ((uint32_t)(uint16_t)ev | 0x0008 | 0x0010));  /* (ERR and HUP always) */
                if (rev) {
                    if (fds) fds[i].revents |= rev;
                    ready++;
                } else single_wq = wq;
            }
            else if (file->node.first_cluster == INOTIFY_FD) {
                /* readable with events queued; kernel/inotify.c wakes g_poll_any_wq */
                if (inotify_readable((int)file->current_cluster) && fds && (fds[i].events & 0x0001)) {
                    fds[i].revents |= 0x0001; ready++;
                }
            }
            else if (file->node.first_cluster == NETLINK_FD) {
                short ev = fds ? fds[i].events : 0;
                short rev = (short)(ev & 0x0004);
                if (netlink_readable((int)file->current_cluster)) rev |= (short)(ev & 0x0001);
                if (fds) fds[i].revents |= rev;
                if (rev) ready++;
            }
            else if (file->node.first_cluster == SIGNALFD_FD) {
                /* readable with one of its signals pending; nothing wakes us
                   for it directly: the g_poll_any_wq nap below */
                if (sigfd_pending(file) && fds && (fds[i].events & 0x0001)) { fds[i].revents |= 0x0001; ready++; }
            }
            else if (file->node.first_cluster == EPOLL_FD) {
                /* readable while one of its watches is; nothing wakes us
                   for it directly: the g_poll_any_wq nap below */
                if (epoll_file_ready(file, fd_table)) {
                    if (fds && (fds[i].events & 0x0001)) { fds[i].revents |= 0x0001; ready++; }
                } else {
                    EpollInstance *in = epoll_of(file);
                    uint64_t w = in ? epoll_next_timer(in, fd_table, 0) : 0;
                    if (w && (timer_wake_ms == 0 || w < timer_wake_ms)) timer_wake_ms = w;
                }
            }
            else {
                // Regular files/devices/sockets are always readable/writable
                // (real socket readiness lands in Phase 22d's net_poll wiring).
                if (fds) {
                    if (fds[i].events & 0x0001) fds[i].revents |= 0x0001;
                    if (fds[i].events & 0x0004) fds[i].revents |= 0x0004;
                }
                ready++;
            }
        }

        if (ready > 0) return ready;
        if (timeout_ms == 0) return 0; // caller asked for an immediate check only

        uint64_t now_ms = timer_get_ms();
        if (deadline_ms != SCHED_NO_DEADLINE && now_ms >= deadline_ms) return 0; // real timeout

        /* A watched timerfd can't wake us itself: never sleep past it. */
        uint64_t sleep_until = deadline_ms;
        if (timer_wake_ms && (sleep_until == SCHED_NO_DEADLINE || timer_wake_ms < sleep_until))
            sleep_until = timer_wake_ms;

        /* Genuinely sleep instead of spinning. Single watched fd
           with a real wait queue -> wake instantly on data via
           waitqueue_wake_all(). Several fds: sleep on g_poll_any_wq,
           which every pipe/socket/timerfd state change also wakes, so
           those still wake us immediately; the ~50ms cap remains for
           sources that don't signal it yet (TCP, PTYs). */
        if (sched_dying() || sleep_interrupted()) return -LNX_EINTR;
        if (single_wq && nfds == 1) {
            waitqueue_wait_ms_seq(single_wq, sleep_until, seq);
        } else {
            uint64_t nap_deadline = now_ms + 50;
            if (sleep_until != SCHED_NO_DEADLINE && nap_deadline > sleep_until) nap_deadline = sleep_until;
            waitqueue_wait_ms_seq(&g_poll_any_wq, nap_deadline, seq);
            uint64_t woke = timer_get_ms();
            if (sleep_until != SCHED_NO_DEADLINE && sleep_until == nap_deadline && woke > nap_deadline) {
                extern void lag_poll_late(uint64_t late_ms);
                lag_poll_late(woke - nap_deadline);   /* (kernel/lagtrace.c) */
            }
        }
    }
}

/* See the declaration in include/wynland/process.h for the full contract.
   Lives here (not process.c) because it needs this file's pipe/PTY/socket/
   SHM tables to give each fd type the same real cleanup a live close()
   would -- mirrors SYS_close's own per-sentinel handling below, but can't
   just call it: SYS_close operates on sched_current()'s process via
   syscall_dispatcher()'s local fd_table/fd_flags/fd_oflags shadows (top of
   this function), and a process being torn down here is never the
   currently-running one (see kernel/sched.c's cleanup loop, and
   process_spawn()'s own failure path, kernel/process.c). */
/* A new wrapper copied from another now references the same object
   (include/wynland/kfile.h). */
/* the position of a regular file's open file description, shared from now
   on by every copy of the wrapper (fork, dup, spawn): sh's "( a; b ) > f"
   had each process write from its own offset 0, over the others */
void kfile_share_pos(VfsFile *f) {
    if (!f || f->node.first_cluster >= 0xFFFFFF00u || f->node.is_dir || f->pos) return;
    VfsPos *p = (VfsPos *)kmalloc(sizeof(VfsPos));
    if (!p) return;                       /* (each copy keeps its own then) */
    p->refs = 1;
    p->pos = f->offset;
    VfsPos *none = NULL;                  /* (two dup()s of it at once) */
    if (!__atomic_compare_exchange_n(&f->pos, &none, p, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) kfree(p);
}

static inline void pos_load(VfsFile *f) {
    if (f->node.first_cluster < 0xFFFFFF00u && f->pos) f->offset = f->pos->pos;
}
static inline void pos_store(VfsFile *f) {
    if (f->node.first_cluster < 0xFFFFFF00u && f->pos) f->pos->pos = f->offset;
}

/* A GPU file's reference may take the driver's mutex: i915's does,
   virtio-gpu's does not -- so it is said for both, or the check of the
   locks' order (kernel/lockdep.c) sees nothing in QEMU of what deadlocks
   on the hardware. */
static bool gpu_file(uint32_t fc) { return IS_DRM_DEV(fc) || fc == DRM_PRIME_FD || fc == DRM_SYNC_FD; }

/* What an fd is of has a lock of its own for its count of fds: all but the
   video driver's, the terminals, netlink, SHM segments, the odd devices.
   `last`: its end too (a TCP connection's sends packets). */
static bool kobj_own_lock(uint32_t fc, bool last) {
    return fc < 0xFFFFFF00u || plain_dev(fc) || fc == USOCK_FD || fc == MEMFD_FD || fc == TIMERFD_FD ||
           fc == INOTIFY_FD || fc == EPOLL_FD || fc == SIGNALFD_FD || fc == DRM_SYNC_FD || fc == SOCK_FD_UDP ||
           (fc == SOCK_FD_TCP && !last) || fc == 0xFFFFFFFA || fc == 0xFFFFFFFB || fc == 0xFFFFFFFC;
}

static void kfile_get_obj(VfsFile *f);
void kfile_get(VfsFile *f) {
    const bool big = !kobj_own_lock(f->node.first_cluster, false) && bkl_take();
    kfile_get_obj(f);
    if (big) bkl_drop();
}

static void kfile_get_obj(VfsFile *f) {
    kstr_get(f->path);
    f->users = 0; f->closed = false; f->epolled = false;      /* the original's, copied along */
    uint32_t fc = f->node.first_cluster;
    if (gpu_file(fc)) { lockdep_enter("drm"); lockdep_leave("drm"); }
    if (fc < 0xFFFFFF00u && f->pos) __atomic_add_fetch(&f->pos->refs, 1, __ATOMIC_RELAXED);
    if (fc == USOCK_FD) usock_ref((int)f->current_cluster);
    /* (not counted before: a forked child's exit closed its parent's
       connections, and the next one opened took their place) */
    else if (fc == SOCK_FD_TCP) { if (f->current_cluster != TCP_FD_NOT_CONNECTED) tcp_ref((int)f->current_cluster); }
    else if (fc == SOCK_FD_UDP) udp_socket_ref((int)f->current_cluster);
    else if (fc == MEMFD_FD) memfd_ref((int)f->current_cluster);
    else if (fc == TIMERFD_FD) timerfd_ref((int)f->current_cluster);
    else if (fc == EPOLL_FD) epoll_ref(f->current_cluster);
    else if (fc == NETLINK_FD) netlink_ref((int)f->current_cluster);
    else if (fc == INOTIFY_FD) inotify_ref((int)f->current_cluster);
    else if ((f->flags & VFS_F_PINNED) && fc < 0xFFFFFF00u) {   /* an ext2 file: one more holder */
        /* the inode already has a slot (the original's): this only counts */
        extern bool ext2_pin_inode(uint32_t inum);
        if (!ext2_pin_inode(fc)) f->flags &= ~VFS_F_PINNED;
    }
    else if (fc == DRM_PRIME_FD) drm_prime_get(f->current_cluster);
    else if (fc == DRM_SYNC_FD) { extern void i915_syncfile_get(uint32_t i); i915_syncfile_get(f->current_cluster); }
    else if (IS_DRM_DEV(fc)) drm_client_ref(f->current_cluster);
    else if ((fc == 0xFFFFFFFA || fc == 0xFFFFFFFB) && f->current_cluster < MAX_PIPES &&
             g_pipes[f->current_cluster]) {
        uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
        KPipe *kp = g_pipes[f->current_cluster];
        spin_lock(&kp->lock);
        if (fc == 0xFFFFFFFA) kp->readers++; else kp->writers++;
        spin_unlock(&kp->lock);
        spin_unlock_irqrestore(&g_pipe_lock, pf);
    }
    else if (fc == 0xFFFFFFFC && f->current_cluster < MAX_PIPES && g_pipes[f->current_cluster] &&
             g_pipes[f->current_cluster]->is_eventfd) {
        uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
        g_pipes[f->current_cluster]->readers++;     /* an eventfd: its fds (see kfile_close()) */
        spin_unlock_irqrestore(&g_pipe_lock, pf);
    }
    else if (fc == PTY_FD_MASTER || fc == PTY_FD_SLAVE) pty_ref((int)f->current_cluster, fc == PTY_FD_MASTER);
    else if (fc == 0xFFFFFFF0) { extern void fb0_hold(int delta); fb0_hold(1); }   /* /dev/fb0 (ext2.c) */
    else if (fc == 0xFFFFFFFD) { /* SHM segment: keep close()'s decrement balanced */
        int seg_idx = (int)f->current_cluster;
        if (seg_idx >= 0 && seg_idx < MAX_SHM_SEGMENTS) g_shm_segments[seg_idx].refcount++;
    }
}

VfsFile *kfile_dup(const VfsFile *f) {
    VfsFile *copy = (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!copy) return NULL;
    kfile_share_pos((VfsFile *)f);
    *copy = *f;
    kfile_get(copy);
    return copy;
}

/* Drop one fd's wrapper: the per-type cleanup SYS_close, process teardown
   and discarded SCM_RIGHTS fds all share. Frees f. */
/* flock(): advisory whole-file locks as Linux's -- shared or exclusive,
   held by the open file, dropped with it. Every flock used to succeed:
   two PipeWire daemons both "held" pipewire-0.lock. ext2 files only. */
#define MAX_FLOCKS 8192
static struct { uint32_t ino; VfsFile *owner; bool ex; } g_flocks[MAX_FLOCKS];
static int g_flock_hw;                /* the ones in use are below this index */
static Spinlock g_flock_lock = SPINLOCK_INIT("flock");
static void flock_drop(VfsFile *f) {
    uint64_t fl = spin_lock_irqsave(&g_flock_lock);
    for (int i = 0; i < g_flock_hw; i++) if (g_flocks[i].owner == f) g_flocks[i].owner = NULL;
    while (g_flock_hw && !g_flocks[g_flock_hw - 1].owner) g_flock_hw--;
    spin_unlock_irqrestore(&g_flock_lock, fl);
}
static int flock_try(uint32_t ino, VfsFile *f, bool ex) {
    uint64_t fl = spin_lock_irqsave(&g_flock_lock);
    int mine = -1, freei = -1;
    for (int i = 0; i < g_flock_hw; i++) {
        if (!g_flocks[i].owner) { if (freei < 0) freei = i; continue; }
        if (g_flocks[i].ino != ino) continue;
        if (g_flocks[i].owner == f) { mine = i; continue; }
        if (ex || g_flocks[i].ex) { spin_unlock_irqrestore(&g_flock_lock, fl); return -11; }
    }
    if (mine < 0) mine = freei;
    if (mine < 0 && g_flock_hw < MAX_FLOCKS) mine = g_flock_hw++;
    if (mine < 0) { spin_unlock_irqrestore(&g_flock_lock, fl); return -37; }   /* -ENOLCK */
    g_flocks[mine].ino = ino; g_flocks[mine].owner = f; g_flocks[mine].ex = ex;
    spin_unlock_irqrestore(&g_flock_lock, fl);
    return 0;
}

/* fcntl's record locks, as Linux's: byte ranges, read (shared) or write
   (exclusive), held by a process (F_SETLK, released by any close of the
   file by that process) or by the open file (F_OFD_SETLK). F_GETLK says
   which lock would conflict. They used to be stubs -- every F_SETLK won,
   F_GETLK always "unlocked": Quickshell, which tells a live instance by
   its instance.lock, found none, and `quickshell ipc` reached nothing.
   A lock whose process has exited is no longer held. ext2 files only. */
#define MAX_PLOCKS 8192
#define PL_EOF ((int64_t)0x7FFFFFFFFFFFFFFFLL)
typedef struct { bool used; uint32_t ino; int64_t s, e; int16_t type; uint64_t pid; VfsFile *ofd; } PLock;
static PLock g_plocks[MAX_PLOCKS];
static int g_plock_hw;                /* the ones in use are below this index */
static Spinlock g_plock_lock = SPINLOCK_INIT("plock");
struct k_flock { int16_t l_type, l_whence; int32_t pad; int64_t l_start, l_len; int32_t l_pid, pad2; };

static int plock_slot(void) {
    for (int i = 0; i < g_plock_hw; i++) if (!g_plocks[i].used) return i;
    return g_plock_hw < MAX_PLOCKS ? g_plock_hw++ : -1;
}
static void plock_trim(void) { while (g_plock_hw && !g_plocks[g_plock_hw - 1].used) g_plock_hw--; }
static bool plock_alive(const PLock *l) {
    if (l->ofd) return true;
    Process *p = process_find_by_pid(l->pid);
    return p && !p->exited;
}
static bool plock_mine(const PLock *l, uint64_t pid, VfsFile *ofd) { return ofd ? l->ofd == ofd : (!l->ofd && l->pid == pid); }
/* the owner's locks over [s, e) go (split where they stick out) */
static void plock_clear(uint32_t ino, int64_t s, int64_t e, uint64_t pid, VfsFile *ofd) {
    for (int i = 0; i < g_plock_hw; i++) {
        PLock *l = &g_plocks[i];
        if (!l->used || l->ino != ino || !plock_mine(l, pid, ofd) || l->e <= s || l->s >= e) continue;
        if (l->s < s && l->e > e) {                    /* it covers the range: two pieces */
            int j = plock_slot();                      /* (there is one: plock_fcntl()) */
            if (j >= 0) { g_plocks[j] = *l; g_plocks[j].s = e; }
            l->e = s;
        } else if (l->s < s) l->e = s;
        else if (l->e > e) l->s = e;
        else l->used = false;
    }
}
static PLock *plock_conflict(uint32_t ino, int64_t s, int64_t e, int16_t type, uint64_t pid, VfsFile *ofd) {
    for (int i = 0; i < g_plock_hw; i++) {
        PLock *l = &g_plocks[i];
        if (!l->used || l->ino != ino || plock_mine(l, pid, ofd) || l->e <= s || l->s >= e) continue;
        if (!plock_alive(l)) { l->used = false; continue; }
        if (type == 1 /* F_WRLCK */ || l->type == 1) return l;
    }
    return NULL;
}
static void plock_drop_file(VfsFile *f) {
    uint64_t fl = spin_lock_irqsave(&g_plock_lock);
    Thread *t = sched_current();
    uint64_t pid = t && t->proc ? t->proc->pid : 0;
    uint32_t ino = f->node.first_cluster;
    for (int i = 0; i < g_plock_hw; i++) {
        PLock *l = &g_plocks[i];
        if (l->used && (l->ofd == f || (!l->ofd && l->ino == ino && l->pid == pid))) l->used = false;
    }
    plock_trim();
    spin_unlock_irqrestore(&g_plock_lock, fl);
}
/* F_GETLK / F_SETLK / F_SETLKW and their OFD forms: 0 or -errno */
static int64_t plock_fcntl(VfsFile *f, int cmd, uint64_t arg) {
    struct k_flock fk;
    if (!arg || copy_from_user(&fk, (const void *)arg, sizeof fk) != 0) return -14;
    uint32_t ino = f->node.first_cluster;
    if (ino >= 0xFFFFFF00u) {                          /* not a file on disk: nothing conflicts */
        if (cmd == 5 || cmd == 36) { fk.l_type = 2; if (copy_to_user((void *)arg, &fk, sizeof fk) != 0) return -14; }
        return 0;
    }
    if (fk.l_type < 0 || fk.l_type > 2) return -22;
    int64_t base = fk.l_whence == 0 ? 0 : fk.l_whence == 1 ? (int64_t)f->offset : fk.l_whence == 2 ? file_size_now(f) : -1;
    if (base < 0) return -22;
    int64_t s = base + fk.l_start, e = fk.l_len == 0 ? PL_EOF : s + fk.l_len;
    if (fk.l_len < 0) { e = s; s += fk.l_len; }
    if (s < 0) return -22;
    const bool ofd = cmd >= 36;
    Thread *t = sched_current();
    const uint64_t pid = t && t->proc ? t->proc->pid : 0;
    VfsFile *owner = ofd ? f : NULL;
    for (;;) {
        uint64_t fl = spin_lock_irqsave(&g_plock_lock);
        PLock *c = fk.l_type == 2 ? NULL : plock_conflict(ino, s, e, fk.l_type, pid, owner);
        if (cmd == 5 || cmd == 36) {                   /* F_GETLK: the one in the way, or F_UNLCK */
            if (c) {
                fk.l_type = c->type; fk.l_whence = 0; fk.l_start = c->s;
                fk.l_len = c->e == PL_EOF ? 0 : c->e - c->s;
                fk.l_pid = c->ofd ? -1 : (int32_t)pid_to_ns(c->pid, t->proc);
            } else fk.l_type = 2;
            spin_unlock_irqrestore(&g_plock_lock, fl);
            return copy_to_user((void *)arg, &fk, sizeof fk) != 0 ? -14 : 0;
        }
        if (!c) {
            /* room for a split and the new one before anything changes: a
               lock that could not be replaced used to be lost */
            int64_t r = 0, room = MAX_PLOCKS - g_plock_hw;
            for (int i = 0; room < 2 && i < g_plock_hw; i++) room += !g_plocks[i].used;
            if (room < 2) r = -37;                     /* -ENOLCK */
            else plock_clear(ino, s, e, pid, owner);
            if (!r && fk.l_type != 2) {
                int i = plock_slot();
                if (i < 0) r = -37;
                else g_plocks[i] = (PLock){ true, ino, s, e, fk.l_type, pid, owner };
            }
            plock_trim();
            spin_unlock_irqrestore(&g_plock_lock, fl);
            return r;
        }
        spin_unlock_irqrestore(&g_plock_lock, fl);
        if (cmd == 6 || cmd == 37) return -11;         /* F_SETLK: -EAGAIN */
        if (sleep_interrupted()) return -4;            /* F_SETLKW: wait, a signal ends it */
        sched_sleep_ms(10);
    }
}

/* The open files a system call works on stay for as long as it runs: a
   close() (dup2, exit) by another thread meanwhile takes the fd away at
   once, the file goes when the last call on it returns -- as on Linux. The
   wrapper was freed under a read() asleep on the filesystem's mutex. */
/* What fd means to the system call under way: the file held for it since
   the call began -- not what another thread's close() and open() have put
   under that number meanwhile (nothing holds that one) -- else the table's. */
static VfsFile *fd_file(VfsFile **table, uint64_t fd) {
    Thread *t = sched_current();
    for (int i = 0; i < t->held_n; i++) if (t->held_no[i] == fd) return t->held_file[i];
    return table[fd];
}

static VfsFile *fd_hold(Process *p, uint64_t fd) {
    if (!p || fd >= MAX_OPEN_FILES) return NULL;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *vf = p == sched_current()->proc ? fd_file(p->fd_table, fd) : p->fd_table[fd];
    if (vf) vf->users++;
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    return vf;
}

static void fd_release(VfsFile *vf) {
    if (!vf) return;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    bool last = --vf->users == 0 && vf->closed;
    if (last) vf->closed = false;
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    if (last) kfile_close(vf);
}

void fd_held_drop(Thread *t) {
    while (t->held_n) fd_release(t->held_file[--t->held_n]);
}

/* fork(): the parent's files, each a wrapper of the child's own with one
   position for both. As they are at one moment: one another thread is only
   just opening is not there yet (its close-on-exec flag may still come). */
static void fork_files(Process *child, Process *parent) {
    const bool many = parent->thread_count > 1;
    uint64_t tf = tasks_lock();
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        VfsFile *vf = parent->fd_table[i];
        bool fresh = false;
        for (Thread *t = vf && many ? parent->threads : NULL; t && !fresh; t = t->proc_next)
            for (int k = 0; k < t->fresh_n; k++) if (t->fresh_fd[k] == i) fresh = true;
        if (!vf || fresh) continue;
        vf->users++;
        child->fd_table[i]  = vf;                    /* (held, not the child's yet) */
        child->fd_flags[i]  = parent->fd_flags[i];
        child->fd_oflags[i] = parent->fd_oflags[i];
    }
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    tasks_unlock(tf);
    bool room = true;                                /* (none left: the child gets what there is) */
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        VfsFile *vf = child->fd_table[i];
        if (!vf) continue;
        VfsFile *copy = room ? kfile_dup(vf) : NULL;
        if (!copy) room = false;
        child->fd_table[i] = copy;
        fd_release(vf);
    }
}

/* a copy of fd's wrapper (dup, fork, SCM_RIGHTS); NULL: no such fd, or no memory (*err) */
static VfsFile *fd_dup(Process *p, uint64_t fd, int64_t *err) {
    VfsFile *f = fd_hold(p, fd);
    if (!f) { *err = -9; return NULL; }                  /* -EBADF */
    VfsFile *copy = kfile_dup(f);
    fd_release(f);
    *err = copy ? 0 : -12;                               /* -ENOMEM */
    return copy;
}

VfsFile *kfile_dup_fd(Process *p, uint64_t fd, int64_t *err) { return fd_dup(p, fd, err); }

/* mmap() of a GPU buffer (a DRM node's offset, a dma-buf): its frames, each
   with a reference; 0: not such a file, or no such buffer */
static uint64_t gpu_pin(const VfsFile *f, uint64_t len, uint64_t offset) {
    uint64_t phys = 0;
    if (len == 0 || len > USER_MAP_LEN_MAX) return 0;
    len = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (f->node.first_cluster == DRM_PRIME_FD) return drm_prime_mmap_lookup(f->current_cluster, offset, len, &phys) ? 0 : phys;
    if (IS_DRM_DEV(f->node.first_cluster)) return drm_mmap_lookup(f->current_cluster, offset, len, &phys) ? 0 : phys;
    return 0;
}

/* which arguments of system call num are fds it may sleep on: bit 0 a1,
   bit 2 a3, bit 4 a5 (not close() and dup: they take the fd away) */
static uint32_t fd_args(uint64_t num) {
    switch (num) {
        case 0: case 1: case 5: case 8: case 16: case 17: case 18: case 19: case 20:
        case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50: case 51:
        case 52: case 54: case 55: case 72: case 73: case 74: case 75: case 77: case 78:
        case 81: case 91: case 93: case 138: case 187: case 217: case 221: case 232: case 254: case 255: case 282: case 289:
        case 257: case 258: case 259: case 260: case 261: case 262: case 263:
        case 267: case 268: case 269: case 277: case 280: case 281: case 285: case 286: case 287:
        case 288: case 295: case 296: case 299: case 306: case 307: case 327: case 328: case 332:
        case 437: case 439: case 441:
            return 1;
        case 40: return 1 | 2;                             /* sendfile(out, in, ...) */
        case 233: case 264: case 265: case 275: case 316: case 326:  /* epoll_ctl renameat linkat splice copy_file_range */
            return 1 | 4;
        case 266: return 2;                                /* symlinkat(target, dirfd, path) */
        case 9: return 16;                                 /* mmap */
    }
    return 0;
}

static void kfile_close_obj(VfsFile *f);
void kfile_close(VfsFile *f) {
    {   /* in use by a system call: its fd_release() comes here again */
        uint64_t uf = spin_lock_irqsave(&g_fdtab_lock);
        bool busy = f->users > 0;
        if (busy) f->closed = true;
        spin_unlock_irqrestore(&g_fdtab_lock, uf);
        if (busy) return;
    }
    const bool big = !kobj_own_lock(f->node.first_cluster, true) && bkl_take();
    kfile_close_obj(f);
    if (big) bkl_drop();
}

static void kfile_close_obj(VfsFile *f) {
    if (f->node.first_cluster < 0xFFFFFF00u && f->pos && __atomic_sub_fetch(&f->pos->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(f->pos);
    f->pos = NULL;
    if (f->node.first_cluster >= 0xFFFFFF00u) { kstr_put(f->path); f->path = NULL; }   /* (a file's: vfs_close(), which tells inotify) */
    flock_drop(f);
    plock_drop_file(f);
    /* the slot is empty already: a lock-free reader that saw f is past
       g_fdtab_lock (and done with f) once this gets it */
    { uint64_t bf = spin_lock_irqsave(&g_fdtab_lock); spin_unlock_irqrestore(&g_fdtab_lock, bf); }
    uint32_t fc = f->node.first_cluster;
    if (gpu_file(fc)) { lockdep_enter("drm"); lockdep_leave("drm"); }
    /* a DRM fd is a reference to its client, however it goes: close() let
       it go itself, before the fd was out of the table (an ioctl running on
       it kept a freed client), and exec's close-on-exec not at all */
    if (IS_DRM_DEV(fc)) drm_release(f->current_cluster, 0, true);
    if (fc == SOCK_FD_TCP) {
        if (f->current_cluster != TCP_FD_NOT_CONNECTED) tcp_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == SOCK_FD_UDP) {
        udp_socket_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == 0xFFFFFFFD) { /* SHM segment */
        int seg_idx = (int)f->current_cluster;
        if (seg_idx >= 0 && seg_idx < MAX_SHM_SEGMENTS && g_shm_segments[seg_idx].refcount > 0) {
            g_shm_segments[seg_idx].refcount--;
        }
        kfree(f);
    } else if (fc == USOCK_FD) {
        int idx = (int)f->current_cluster;
        kfree(f);             /* first: teardown may recurse into in-flight fds */
        usock_unref(idx);
    } else if (fc == MEMFD_FD) {
        memfd_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == TIMERFD_FD) {
        timerfd_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == NETLINK_FD) {
        netlink_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == INOTIFY_FD) {
        inotify_unref((int)f->current_cluster);
        kfree(f);
    } else if (fc == EPOLL_FD) {
        epoll_unref(f->current_cluster);
        kfree(f);
    } else if (fc == DRM_PRIME_FD) {
        drm_prime_put(f->current_cluster); /* never sleeps: BO freed later */
        kfree(f);

    } else if (fc == DRM_SYNC_FD) {
        extern void i915_syncfile_put(uint32_t i);
        i915_syncfile_put(f->current_cluster);
        kfree(f);
    } else if ((fc == 0xFFFFFFFA || fc == 0xFFFFFFFB) && f->current_cluster < MAX_PIPES &&
               g_pipes[f->current_cluster] && g_pipes[f->current_cluster]->is_pipe) {
        uint32_t idx = f->current_cluster;
        uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
        KPipe *kp = g_pipes[idx];
        spin_lock(&kp->lock);
        if (fc == 0xFFFFFFFA) { if (kp->readers) kp->readers--; }
        else                  { if (kp->writers) kp->writers--; }
        spin_unlock(&kp->lock);
        if (kp->readers == 0 && kp->writers == 0) { g_pipes[idx] = NULL; kp->dead = true; }
        kp->users++;                     /* (held over the wakes: the other end may close at the same moment, and free it) */
        spin_unlock_irqrestore(&g_pipe_lock, pf);
        kfree(f);
        /* last writer gone: blocked readers see EOF; last reader gone:
           blocked writers see EPIPE; poll() re-evaluates */
        waitqueue_wake_all(&kp->read_wq);
        waitqueue_wake_all(&kp->write_wq);
        waitqueue_wake_all(&g_poll_any_wq);
        kpipe_put(kp);
    } else if (fc == PTY_FD_MASTER || fc == PTY_FD_SLAVE) {
        int idx = (int)f->current_cluster;
        kfree(f);
        pty_unref(idx, fc == PTY_FD_MASTER);
    } else if (fc == 0xFFFFFFFC && f->current_cluster < MAX_PIPES && g_pipes[f->current_cluster] &&
               g_pipes[f->current_cluster]->is_eventfd) {
        /* an eventfd: `readers` counts its fds; the last one frees it. It
           was never freed: GLib, fish, WebKit and Qt make eventfds all the
           time, and the 256-entry table ran out ("Too many open files in
           system") */
        uint32_t idx = f->current_cluster;
        uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
        KPipe *kp = g_pipes[idx];
        if (kp->readers) kp->readers--;
        bool free_now = false;
        if (kp->readers == 0) {
            g_pipes[idx] = NULL;
            if (kp->users) kp->dead = true;
            else free_now = true;
        }
        spin_unlock_irqrestore(&g_pipe_lock, pf);
        kfree(f);
        if (free_now) kfree(kp);
    } else if (fc == 0xFFFFFFFA || fc == 0xFFFFFFFB || fc == 0xFFFFFFFC) {
        /* what is left of the old sentinels: only the wrapper to free */
        kfree(f);
    } else {
        vfs_close(f); /* frees f itself */
    }
}

static bool is_kobj_fd(const VfsFile *f) {
    uint32_t fc = f->node.first_cluster;
    return fc == USOCK_FD || fc == MEMFD_FD || fc == TIMERFD_FD || fc == NETLINK_FD || fc == INOTIFY_FD;
}

/* read()/write()/readv()/writev() on sockets, memfds and timerfds. The
   iovecs hold user pointers the caller already validated (read) or
   prepared (write). A socket gets the whole vector as ONE send/recv, so
   writev() on a seqpacket socket is one message. fds that arrive with a
   plain read() are closed, as on Linux. */
/* a netlink socket's next reply datagram into a user buffer (flags:
   MSG_PEEK 2, MSG_TRUNC 0x20 -- the datagram's whole length returned).
   The slot is held while waiting (a close by another thread frees the
   file, not the slot), and the user buffer is written with copy_to_user
   (it may have been unmapped meanwhile). *trunc: it did not all fit. */
static int64_t netlink_read_user(VfsFile *f, uint32_t oflags, uint8_t *ubase, uint64_t ulen,
                                 int flags, bool *trunc) {
    bool nonblock = (oflags & LINUX_O_NONBLOCK) != 0 || (flags & 0x40 /* MSG_DONTWAIT */);
    int slot = (int)f->current_cluster;
    netlink_ref(slot);
    int64_t r;
    for (;;) {
        if (netlink_readable(slot)) {
            uint32_t want = ulen < 65536 ? (uint32_t)ulen : 65536, full = 0;
            uint8_t *kb = want ? (uint8_t *)kmalloc(want) : NULL;
            if (want && !kb) { r = -12; break; }
            r = netlink_recv(slot, kb, want, flags, &full);
            if (r > 0 && copy_to_user(ubase, kb, (uint64_t)r) != 0) r = -14;
            if (kb) kfree(kb);
            if (r >= 0) {
                if (trunc) *trunc = full > (uint32_t)r;
                if (flags & 0x20) r = full;
            }
            if (r == -11 && !nonblock) continue;
            break;
        }
        if (nonblock) { r = -11; break; }                      /* -EAGAIN */
        if (sched_dying() || sleep_interrupted()) { r = -LNX_EINTR; break; }
        waitqueue_wait_ms(&g_poll_any_wq, timer_get_ms() + 50);
    }
    netlink_unref(slot);
    return r;
}

static int64_t kobj_readv(VfsFile *f, uint32_t oflags, const UIoVecW *iov, int iovcnt) {
    uint32_t fc = f->node.first_cluster;
    bool nonblock = (oflags & LINUX_O_NONBLOCK) != 0;
    if (fc == USOCK_FD) {
        VfsFile *fds[USOCK_MAX_MSG_FDS];
        uint32_t nfds = 0;
        int mflags = 0;
        int64_t r = usock_recv((int)f->current_cluster, iov, iovcnt, 0, nonblock,
                               fds, USOCK_MAX_MSG_FDS, &nfds, &mflags, NULL, NULL);
        for (uint32_t i = 0; i < nfds; i++) kfile_close(fds[i]);
        return r;
    }
    if (fc == MEMFD_FD) {
        int64_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            int64_t r = memfd_pread((int)f->current_cluster, f->offset, iov[i].base, iov[i].len);
            if (r < 0) return total ? total : r;
            f->offset += (uint64_t)r;
            total += r;
            if ((uint64_t)r < iov[i].len) break;
        }
        return total;
    }
    if (fc == TIMERFD_FD) {
        if (iovcnt < 1 || iov[0].len < 8) return -22; /* -EINVAL */
        uint64_t count = 0;
        int64_t r = timerfd_read((int)f->current_cluster, &count, nonblock);
        if (r < 0) return r;
        memcpy(iov[0].base, &count, 8);
        return 8;
    }
    if (fc == NETLINK_FD) {
        if (iovcnt < 1) return 0;
        return netlink_read_user(f, oflags, iov[0].base, iov[0].len, 0, NULL);
    }
    if (fc == INOTIFY_FD) {
        /* whole events into the first iovec; blocks for the first one */
        if (iovcnt < 1) return -22;
        int slot = (int)f->current_cluster;
        uint32_t cap = iov[0].len < 16384 ? (uint32_t)iov[0].len : 16384;
        uint8_t *kb = (uint8_t *)kmalloc(cap ? cap : 1);
        if (!kb) return -12;
        inotify_ref(slot);
        int64_t r;
        for (;;) {
            r = inotify_read(slot, kb, cap);
            if (r != 0) break;
            if (nonblock) { r = -11; break; }                      /* -EAGAIN */
            if (sched_dying() || sleep_interrupted()) { r = -LNX_EINTR; break; }
            waitqueue_wait_ms(&g_poll_any_wq, timer_get_ms() + 50);
        }
        inotify_unref(slot);
        if (r > 0 && copy_to_user(iov[0].base, kb, (uint64_t)r) != 0) r = -14;
        kfree(kb);
        return r;
    }
    return -9;
}

/* /proc/PID/oom_score_adj and oom_adj, opened for writing: a memfd copy
   tagged in fields regular files use and these do not (dir_entry_offset:
   which file, dir_entry_sector: whose) */
#define OOM_ADJ_TAG     0x0A0D0001u
#define OOM_ADJ_TAG_OLD 0x0A0D0002u

/* a write to /proc/PID/oom_score_adj (or oom_adj): a decimal number into
   the process, checked as Linux does -- out of range EINVAL, lowering it
   below what it was only for root (EACCES) */
static int64_t oom_adj_write(VfsFile *f, const UIoVecR *iov, int iovcnt) {
    char b[24];
    uint32_t n = 0;
    for (int i = 0; i < iovcnt && n < sizeof(b) - 1; i++) {
        uint64_t c = iov[i].len < sizeof(b) - 1 - n ? iov[i].len : sizeof(b) - 1 - n;
        if (c && copy_from_user(b + n, iov[i].base, c) != 0) return -14;   /* EFAULT */
        n += (uint32_t)c;
    }
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) total += (int64_t)iov[i].len;
    b[n] = 0;
    uint32_t k = 0;
    while (b[k] == ' ' || b[k] == '\t') k++;
    bool neg = false;
    if (b[k] == '-' || b[k] == '+') neg = b[k++] == '-';
    if (b[k] < '0' || b[k] > '9') return -22;
    int64_t v = 0;
    while (b[k] >= '0' && b[k] <= '9' && v < 100000) v = v * 10 + (b[k++] - '0');
    while (b[k] == ' ' || b[k] == '\t' || b[k] == '\n') k++;
    if (b[k]) return -22;
    if (neg) v = -v;
    if (f->dir_entry_offset == OOM_ADJ_TAG_OLD) {
        if (v < -17 || v > 15) return -22;
        v = v == 15 ? 1000 : v * 1000 / 17;
        if (v < -1000) v = -1000;
    } else if (v < -1000 || v > 1000) return -22;
    Process *t = process_find_by_pid(f->dir_entry_sector);
    if (!t || t->exited) return -3;                                       /* ESRCH */
    Process *me = sched_current()->proc;
    if (v < t->oom_score_adj && me->uid != 0) return -13;                 /* EACCES */
    t->oom_score_adj = (int16_t)v;
    f->offset += (uint32_t)total;
    return total;
}

static int64_t kobj_writev(VfsFile *f, uint32_t oflags, const UIoVecR *iov, int iovcnt) {
    uint32_t fc = f->node.first_cluster;
    bool nonblock = (oflags & LINUX_O_NONBLOCK) != 0;
    if (fc == MEMFD_FD && (f->dir_entry_offset == OOM_ADJ_TAG || f->dir_entry_offset == OOM_ADJ_TAG_OLD))
        return oom_adj_write(f, iov, iovcnt);
    if (fc == USOCK_FD) {
        return usock_send((int)f->current_cluster, iov, iovcnt, NULL, 0, 0, nonblock, NULL, 0);
    }
    if (fc == MEMFD_FD) {
        int64_t total = 0;
        for (int i = 0; i < iovcnt; i++) {
            uint64_t off = (oflags & 02000 /* O_APPEND */) ? memfd_size((int)f->current_cluster) : f->offset;
            int64_t r = memfd_pwrite((int)f->current_cluster, off, iov[i].base, iov[i].len);
            if (r < 0) return total ? total : r;
            f->offset = off + (uint64_t)r;
            total += r;
        }
        return total;
    }
    if (fc == TIMERFD_FD || fc == INOTIFY_FD) return -22; /* -EINVAL */
    if (fc == NETLINK_FD) {
        uint8_t kb[2048];
        uint32_t n = 0;
        for (int i = 0; i < iovcnt && n < sizeof(kb); i++) {
            uint64_t c = iov[i].len < sizeof(kb) - n ? iov[i].len : sizeof(kb) - n;
            memcpy(kb + n, iov[i].base, c);
            n += (uint32_t)c;
        }
        int64_t r = netlink_send((int)f->current_cluster, kb, n);
        waitqueue_wake_all(&g_poll_any_wq);
        return r;
    }
    return -9;
}

/* Store a u32 into ANOTHER process's user memory (a fork child that hasn't
   run yet). A COW-shared page is split first so the write lands only in
   that process. Used for clone()'s CLONE_CHILD_SETTID on the fork path. */
static bool poke_user_u32_mm(Process *q, uint64_t va, uint32_t val);
static bool poke_user_u32(Process *q, uint64_t va, uint32_t val) {
    KMutex *mm = q->mm;
    kmutex_lock(mm);                          /* (it may be running already) */
    bool ok = poke_user_u32_mm(q, va, val);
    kmutex_unlock(mm);
    return ok;
}
static bool poke_user_u32_mm(Process *q, uint64_t va, uint32_t val) {
    PageTable *pml4 = q->pml4;
    if (!pml4) return false;
    if ((va & 3) || !va) return false;
    uint64_t page = va & ~(PAGE_SIZE - 1);
    if (pte_swapped(vmm_get_pte_raw(pml4, page))) vma_fault_in(q, page, VMA_PROT_WRITE);   /* in swap (the parent's was): back first */
    uint64_t flags = vmm_get_page_flags(pml4, page);
    uint64_t phys = vmm_get_phys(pml4, page);
    if (!(flags & PAGE_PRESENT) || !(flags & PAGE_USER) || !phys) return false;
    phys &= ~(PAGE_SIZE - 1);
    if (flags & PAGE_COW) {
        void *np = pmm_alloc_page();
        if (!np) return false;
        memcpy(P2V((uint64_t)(uintptr_t)np), P2V(phys), PAGE_SIZE);
        if (!vmm_map_page(pml4, page, (uint64_t)(uintptr_t)np, PAGE_USER | PAGE_WRITE | PAGE_NX)) { pmm_free_page(np); return false; }
        pmm_free_page((void *)(uintptr_t)phys); /* drop this process's share */
        phys = (uint64_t)(uintptr_t)np;
    } else if (!(flags & PAGE_WRITE)) {
        return false;
    }
    *(uint32_t *)P2V(phys + (va & (PAGE_SIZE - 1))) = val;
    return true;
}

/* ---- AF_UNIX syscall glue helpers ---- */

#define SOCK_NONBLOCK_FLAG 04000
#define SOCK_CLOEXEC_FLAG  02000000

/* Wrap socket slot `s` in a new fd. On failure the slot's reference is
   dropped and a negative errno returned. */
static int64_t install_usock(VfsFile **fd_table, uint32_t *fd_flags, uint32_t *fd_oflags,
                             int s, uint32_t sflags) {
    int fd = get_free_fd(fd_table);
    VfsFile *f = (fd < 0) ? NULL : (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!f) {
        usock_unref(s);
        return fd < 0 ? -24 /* EMFILE */ : -12 /* ENOMEM */;
    }
    memset(f, 0, sizeof(VfsFile));
    str_copy(f->node.name, "socket");
    f->node.first_cluster = USOCK_FD;
    f->current_cluster = (uint32_t)s;
    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return -24 /* EMFILE */; }
    fd_flags[fd]  = (sflags & SOCK_CLOEXEC_FLAG) ? FD_CLOEXEC : 0;
    fd_oflags[fd] = LINUX_O_RDWR | (sflags & SOCK_NONBLOCK_FLAG);
    return fd;
}

static bool fd_is_usock(VfsFile **fd_table, uint64_t fd) {
    (void)fd_table;
    VfsFile *f HELD = fd_hold(sched_current()->proc, fd);
    return f && f->node.first_cluster == USOCK_FD;
}

/* struct sockaddr_un from user memory -> name bytes (sun_path, abstract
   names keep their leading NUL). */
static int64_t sun_from_user(uint64_t uaddr, uint64_t alen, char *name, uint32_t *nlen) {
    uint8_t buf[2 + 108];
    if (!uaddr) return -14;              /* EFAULT */
    if (alen < 2 || alen > sizeof(buf)) return -22; /* EINVAL */
    if (copy_from_user(buf, (const void *)uaddr, alen) != 0) return -14;
    if ((buf[0] | (buf[1] << 8)) != 1 /* AF_UNIX */) return -97; /* EAFNOSUPPORT */
    *nlen = (uint32_t)alen - 2;
    memcpy(name, buf + 2, *nlen);
    /* a relative filesystem name is the working directory's: made
       absolute, so bind() and connect() from elsewhere name one socket */
    if (*nlen && name[0] && name[0] != '/') {
        KStr *kept = kstr_read(&sched_current()->proc->cwd);
        const char *cwd = kept ? kept->s : "/";
        uint32_t rl = 0, cl = 0;
        while (rl < *nlen && name[rl]) rl++;
        while (cwd[cl]) cl++;
        if (cl + 1 + rl < 108) {
            char tmp[108];
            memcpy(tmp, cwd, cl);
            if (cwd[cl - 1] != '/') tmp[cl++] = '/';
            memcpy(tmp + cl, name, rl);
            *nlen = cl + rl;
            memcpy(name, tmp, *nlen);
        }
        kstr_put(kept);
    }
    return 0;
}

/* name bytes -> struct sockaddr_un at uaddr, with *ulen (socklen_t) in/out
   semantics: copy at most the caller's size, report the real size. */
/* ---- TCP over loopback (127.0.0.0/8, 0.0.0.0, our own address) ----------
   Not through the IP stack, which only ever connected outward (no listen,
   no accept, no 127.0.0.1): a local TCP listener is a stream Unix socket
   named "\0inet:PORT" in the kernel, a local connect() one bound to
   "\0inet:EPHEMERAL" and connected to it. Reads, writes, poll, epoll,
   shutdown are the Unix socket's; its names come out as IPv4 addresses
   (sun_to_user()). Node's servers (http.createServer, dev servers), and
   later Chromium's and Electron's local ones, need it. */
static bool inet_name(const char *name, uint32_t nlen, uint16_t *port) {
    static const char pre[] = "\0inet:";
    if (nlen < 7) return false;
    for (int i = 0; i < 6; i++) if (name[i] != pre[i]) return false;
    uint32_t v = 0;
    for (uint32_t i = 6; i < nlen; i++) {
        if (name[i] < '0' || name[i] > '9') return false;
        v = v * 10 + (uint32_t)(name[i] - '0');
    }
    if (v > 65535) return false;
    if (port) *port = (uint16_t)v;
    return true;
}

static uint32_t inet_make_name(char *out, uint16_t port) {
    static const char pre[] = "\0inet:";
    uint32_t n = 0;
    for (; n < 6; n++) out[n] = pre[n];
    char d[8]; int k = 0;
    do { d[k++] = (char)('0' + port % 10); port /= 10; } while (port);
    while (k) out[n++] = d[--k];
    return n;
}

static bool inet_is_local(uint32_t ip_be) {
    extern uint32_t net_get_ip(void);
    uint32_t me = net_get_ip();
    return ip_be == 0 || (ip_be & 0xFF) == 127 || (me && ip_be == me);
}

/* the TCP fd f becomes a loopback socket bound to `port` (0: a free
   ephemeral one) */
static int64_t tcp_make_local(VfsFile *f, uint16_t port) {
    static uint16_t next_port = 40000;
    int us = usock_create(USOCK_STREAM);
    if (us < 0) return us;
    char name[16];
    int64_t r = -98;   /* -EADDRINUSE */
    if (port) {
        r = usock_bind(us, name, inet_make_name(name, port));
    } else {
        for (int tries = 0; tries < 20000 && r == -98; tries++) {
            uint16_t p = next_port++;
            if (next_port >= 61000) next_port = 40000;
            r = usock_bind(us, name, inet_make_name(name, p));
        }
    }
    if (r < 0) { usock_unref(us); return r; }
    f->node.first_cluster = USOCK_FD;
    f->current_cluster = (uint32_t)us;
    return 0;
}

static int64_t sun_to_user(uint64_t uaddr, uint64_t ulenp, const char *name, uint32_t nlen) {
    if (!uaddr || !ulenp) return 0;
    uint32_t have;
    if (copy_from_user(&have, (const void *)ulenp, sizeof(have)) != 0) return -14;
    uint16_t iport;
    if (inet_name(name, nlen, &iport)) {      /* a loopback TCP socket: IPv4 */
        struct linux_sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = 2;                      /* AF_INET */
        sin.sin_port = (uint16_t)((iport >> 8) | (iport << 8));
        sin.sin_addr = 0x0100007F;               /* 127.0.0.1 */
        uint32_t real = sizeof(sin);
        uint32_t c = real < have ? real : have;
        if (c && copy_to_user((void *)uaddr, &sin, c) != 0) return -14;
        if (copy_to_user((void *)ulenp, &real, sizeof(real)) != 0) return -14;
        return 0;
    }
    uint8_t buf[2 + 108 + 1];
    memset(buf, 0, sizeof(buf));
    buf[0] = 1; /* AF_UNIX */
    memcpy(buf + 2, name, nlen);
    uint32_t real = 2 + nlen + ((nlen > 0 && name[0] != '\0') ? 1 : 0); /* fs names include their NUL */
    uint32_t n = real < have ? real : have;
    if (n && copy_to_user((void *)uaddr, buf, n) != 0) return -14;
    if (copy_to_user((void *)ulenp, &real, sizeof(real)) != 0) return -14;
    return 0;
}

struct linux_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    uint32_t pad1;
};
struct linux_cmsghdr { uint64_t cmsg_len; int32_t cmsg_level; int32_t cmsg_type; };
#define CMSG_ALIGN8(n) (((n) + 7) & ~7ULL)
#define SCM_RIGHTS_TYPE 1
#define SOL_SOCKET_LVL  1
#define MSG_CTRL_MAX    4096

/* ---- Unix sockets outside the big kernel lock ---------------------------
   send/recv on a Unix socket (kernel/unix_socket.c has its own lock) run
   without the big lock: the fd is looked up and the socket held under
   g_fdtab_lock (see pipe_fast()), and the socket code copies user memory
   itself. What needs the fd table -- passing fds (SCM_RIGHTS) both ways --
   or the filesystem -- a destination name -- takes the big lock there. */

/* ioctl() on a DRM node without the big kernel lock: the per-frame ones
   (drivers/video/virtgpu_drm.c: drm_fast_ok(), under the driver's own
   mutex). The client is held across the call (a close() meanwhile on
   another thread frees it only after). false: not one of those. */
static bool drm_fast(uint64_t fd, uint64_t request, uint64_t argp, int64_t *out) {
    extern bool drm_fast_ok(uint64_t request);
    extern bool drm_fast_take(uint32_t slot);
    extern bool i915_fast_ok(uint64_t request);
    extern bool i915_fast_take(uint32_t slot);
    Process *proc = sched_current()->proc;
    if (!proc || fd >= MAX_OPEN_FILES || ((request >> 8) & 0xFF) != 'd') return false;
    uint32_t slot = 0;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *vf = proc->fd_table[fd];
    if (vf && IS_DRM_DEV(vf->node.first_cluster)) {
        uint32_t s = vf->current_cluster;
        bool ok = (s & I915_CLIENT_BIT) ? i915_fast_ok(request) && i915_fast_take(s)    /* the Intel GPU's render node */
                                        : drm_fast_ok(request) && drm_fast_take(s);      /* virtio-gpu */
        if (ok) slot = s;
    }
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    if (!slot) return false;
    uint32_t s = slot;
    *out = drm_ioctl(&s, request, argp);
    drm_release(slot, proc->pid, true);
    return *out != I915_NEEDS_BKL;   /* (that one: again, with the big lock) */
}

/* write() and ioctl() on /dev/dsp without the big kernel lock: the sound
   driver has its own. The file is held by the dispatcher (fd_hold()). */
static bool dsp_fast(bool is_write, uint64_t fd, uint64_t a2, uint64_t a3, int64_t *out) {
    Thread *t = sched_current();
    if (!t->held_n || t->held_no[0] != fd) return false;
    VfsFile *f = t->held_file[0];
    if (!f || f->node.first_cluster != DEV_DSP) return false;
    if (!is_write) *out = hda_dsp_ioctl(a2, a3, &f->current_cluster);
    else if (a3 && !user_probe_read(a2, a3)) *out = -14;   /* -EFAULT */
    else *out = a3 ? hda_dsp_write((const void *)a2, a3 > 0x7FFFF000ull ? 0x7FFFF000u : (uint32_t)a3, &f->current_cluster) : 0;
    return true;
}

/* read() on a timerfd without it: likewise */
static bool timer_read_fast(uint64_t fd, uint64_t ubuf, uint64_t len, int64_t *out) {
    Thread *t = sched_current();
    if (!t->held_n || t->held_no[0] != fd) return false;
    VfsFile *f = t->held_file[0];
    if (!f || f->node.first_cluster != TIMERFD_FD) return false;
    uint64_t count = 0;
    if (len < 8) { *out = -22; return true; }
    if (!user_probe_write(ubuf, 8)) { *out = -14; return true; }
    *out = timerfd_read((int)f->current_cluster, &count, (t->proc->fd_oflags[fd] & LINUX_O_NONBLOCK) != 0);
    if (*out == 8 && copy_to_user((void *)ubuf, &count, 8) != 0) *out = -14;
    return true;
}

/* epoll_wait() without the big lock, for a set of eventfds, pipes to read,
   timers and Unix sockets only -- a sound server's loop, which has 20 ms for each
   piece and waited here behind whoever was in the kernel. false: something
   else is watched (what to wait for is left in *tmo), the big lock's way. */
static bool epoll_fast(uint64_t epfd, uint64_t uev, int max, uint64_t *tmo, int64_t *out) {
    Thread *t = sched_current();
    Process *proc = t->proc;
    if (!proc || !t->held_n || t->held_no[0] != epfd || max <= 0) return false;
    VfsFile *ef = t->held_file[0];
    if (!ef || ef->node.first_cluster != EPOLL_FD || ef->current_cluster >= MAX_EPOLL_INSTANCES) return false;
    if (max > MAX_EPOLL_EVENTS) max = MAX_EPOLL_EVENTS;
    int timeout = (int)(int32_t)*tmo;
    uint64_t deadline = timeout < 0 ? SCHED_NO_DEADLINE : timer_get_ms() + (uint64_t)timeout;
    struct epoll_event ev[MAX_EPOLL_EVENTS];
    for (;;) {
        uint64_t seq = waitqueue_seq(), wake = 0;
        int count = 0;
        bool mine = true;
        uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
        spin_lock(&g_epoll_lock);
        EpollInstance *in = epoll_instances[ef->current_cluster];   /* (alive: its file is held) */
        if (!in || in->num_watches > 64) mine = false;
        /* first whether all are ours: nothing is reported (and lost) before */
        for (int pass = 0; mine && pass < 2; pass++)
            for (int i = 0; i < in->num_watches; i++) {
                struct EpollWatch *w = &in->watches[i];
                if (!w->armed || w->target_fd < 0 || w->target_fd >= MAX_OPEN_FILES) continue;
                VfsFile *vf = proc->fd_table[w->target_fd];
                if (!vf) continue;
                uint32_t fc = vf->node.first_cluster;
                KPipe *kp = (fc == 0xFFFFFFFA || fc == 0xFFFFFFFC) && vf->current_cluster < MAX_PIPES ? g_pipes[vf->current_cluster] : NULL;
                if (!pass) {
                    if (!kp && fc != TIMERFD_FD && fc != USOCK_FD) { mine = false; break; }
                    continue;
                }
                uint32_t rev = 0;
                if (fc == TIMERFD_FD) {
                    WaitQueue *wq; uint64_t at = 0;
                    rev = timerfd_poll((int)vf->current_cluster, &wq, &at);
                    if (at && (!wake || at < wake)) wake = at;
                } else if (fc == USOCK_FD) {
                    WaitQueue *wq;
                    rev = usock_poll((int)vf->current_cluster, w->ev.events & (0x0001 | 0x0004 | 0x2000), &wq);
                } else if (kp->is_eventfd) {
                    uint64_t n = __atomic_load_n(&kp->evcount, __ATOMIC_ACQUIRE);
                    if (n) rev |= 0x0001;
                    if (n < EVENTFD_MAX) rev |= 0x0004;
                } else {
                    if (__atomic_load_n(&kp->count, __ATOMIC_ACQUIRE)) rev |= 0x0001;
                    else if (kp->is_pipe && !__atomic_load_n(&kp->writers, __ATOMIC_ACQUIRE)) rev |= 0x0011;
                }
                if (!(w->ev.events & EPOLLIN)) rev &= ~0x0001u;
                if (!(w->ev.events & EPOLLOUT)) rev &= ~0x0004u;
                if (!(rev & 0x0004)) w->out_reported = false;   /* it dropped: the next rise counts */
                if (!epoll_report(in, i, rev, ev, max, &count)) break;
            }
        spin_unlock(&g_epoll_lock);
        spin_unlock_irqrestore(&g_fdtab_lock, f);
        uint64_t now = timer_get_ms();
        if (!mine) {
            if (timeout > 0) *tmo = deadline > now ? deadline - now : 0;
            return false;
        }
        if (count) { *out = copy_to_user((void *)uev, ev, (uint64_t)count * sizeof(ev[0])) != 0 ? -14 : count; return true; }
        if (deadline != SCHED_NO_DEADLINE && now >= deadline) { *out = 0; return true; }
        if (sched_dying() || sleep_interrupted()) { *out = -LNX_EINTR; return true; }
        /* every change of these, and every epoll_ctl, wakes this queue */
        uint64_t nap = now + 50;
        if (deadline < nap && deadline != SCHED_NO_DEADLINE) nap = deadline;
        if (wake && wake < nap) nap = wake;
        waitqueue_wait_ms_seq(&g_poll_any_wq, nap, seq);
    }
}

/* fd's Unix socket, held (usock_ref()); false: no such fd or not one */
static bool usock_fd_take(uint64_t fd, int *idx, uint32_t *oflags) {
    Process *proc = sched_current()->proc;
    if (!proc || fd >= MAX_OPEN_FILES) return false;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *vf = proc->fd_table[fd];
    bool ok = vf && vf->node.first_cluster == USOCK_FD;
    if (ok) {
        *idx = (int)vf->current_cluster;
        *oflags = proc->fd_oflags[fd];
        usock_ref(*idx);
    }
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    return ok;
}

/* received fds with nowhere to go (a plain read): closed */
static void usock_drop_fds(VfsFile **fds, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) kfile_close(fds[i]);
}

/* read()/write()/sendto() without an address/recvfrom() on a Unix socket */
static int64_t usock_rw(int idx, uint32_t oflags, bool is_write, uint64_t ubuf, uint64_t len,
                        int flags, uint64_t src_addr, uint64_t src_lenp) {
    bool nonblock = (oflags & LINUX_O_NONBLOCK) != 0;
    if (is_write) {
        UIoVecR v = { (const uint8_t *)ubuf, len };
        return usock_send(idx, &v, 1, NULL, 0, flags, nonblock, NULL, 0);
    }
    UIoVecW v = { (uint8_t *)ubuf, len };
    VfsFile *fds[USOCK_MAX_MSG_FDS];
    uint32_t nfds = 0; int mflags = 0;
    char src[108]; uint32_t srclen = 0;
    int64_t n = usock_recv(idx, &v, 1, flags, nonblock, fds, USOCK_MAX_MSG_FDS, &nfds, &mflags, src, &srclen);
    usock_drop_fds(fds, nfds);   /* no cmsg buffer: discarded, as on Linux */
    if (n >= 0 && src_addr) {
        int64_t r = sun_to_user(src_addr, src_lenp, src, srclen);
        if (r < 0) return r;
    }
    return n;
}

typedef struct { uint64_t base, len; } UKIov;

static int64_t usock_sendmsg_v(int idx, uint32_t oflags, uint64_t umh, int flags, UKIov *kiov, UIoVecR *v, uint64_t vmax) {
    Process *proc = sched_current()->proc;
    struct linux_msghdr mh;
    if (!umh || copy_from_user(&mh, (const void *)umh, sizeof(mh)) != 0) return -14;
    if (mh.msg_iovlen > vmax) return -22; // EINVAL

    int iovcnt = (int)mh.msg_iovlen;
    if (iovcnt > 0 && copy_from_user(kiov, (const void *)mh.msg_iov, (uint64_t)iovcnt * sizeof(kiov[0])) != 0)
        return -14;
    for (int i = 0; i < iovcnt; i++) {
        v[i].base = (const uint8_t *)kiov[i].base;   /* copied by the socket code */
        v[i].len = kiov[i].len;
    }

    /* SCM_RIGHTS: each passed fd becomes an in-flight copy of its
       wrapper (holding its own object reference) until the receiver
       installs it or the message is dropped. */
    VfsFile *fds[USOCK_MAX_MSG_FDS];
    uint32_t nfds = 0;
    if (mh.msg_control && mh.msg_controllen >= sizeof(struct linux_cmsghdr)) {
        if (mh.msg_controllen > MSG_CTRL_MAX) return -105; // ENOBUFS
        uint8_t ctrl[MSG_CTRL_MAX];
        if (copy_from_user(ctrl, (const void *)mh.msg_control, mh.msg_controllen) != 0) return -14;
        uint64_t off = 0;
        while (off + sizeof(struct linux_cmsghdr) <= mh.msg_controllen) {
            struct linux_cmsghdr ch;
            memcpy(&ch, ctrl + off, sizeof(ch));
            if (ch.cmsg_len < sizeof(ch) || off + ch.cmsg_len > mh.msg_controllen) break;
            if (ch.cmsg_level == SOL_SOCKET_LVL && ch.cmsg_type == SCM_RIGHTS_TYPE) {
                uint64_t n = (ch.cmsg_len - sizeof(ch)) / sizeof(int);
                for (uint64_t k = 0; k < n; k++) {
                    int pfd;
                    memcpy(&pfd, ctrl + off + sizeof(ch) + k * sizeof(int), sizeof(int));
                    VfsFile *copy = NULL;
                    int64_t err = 0;
                    /* an unopened 0-2 is the console all the same: a real
                       file of it to pass (Wine hands a console program's
                       stdin/stdout/stderr to its server this way -- EBADF
                       here and "wine cmd" died: "sendmsg: Bad file
                       descriptor", while GUI programs ran) */
                    if (pfd >= 0 && pfd <= 2) std_materialize(proc, (uint64_t)pfd);
                    if (nfds >= USOCK_MAX_MSG_FDS) err = -22;           /* EINVAL (SCM_MAX_FD) */
                    else if (pfd < 0) err = -9;                         /* EBADF */
                    else copy = fd_dup(proc, (uint64_t)pfd, &err);
                    /* O_NONBLOCK belongs to the open file and travels with it
                       (Linux): here it lives in the fd slot, so it rides along
                       on the copy. Lost, PipeWire's client read its
                       non-blocking eventfd "to clear it" and slept forever. */
                    if (copy) {
                        copy->flags &= ~(VFS_F_NBFLIGHT | VFS_F_ACCFLIGHT);
                        if (proc->fd_oflags[pfd] & LINUX_O_NONBLOCK) copy->flags |= VFS_F_NBFLIGHT;
                        /* the access mode of a file or memfd (shared memory): our
                           eventfds, sockets and timerfds carry none (0 = "read
                           only") and stay read-write on arrival, as before */
                        uint32_t fc = copy->node.first_cluster;
                        if ((fc == MEMFD_FD || fc < 0xF0000000u) && (proc->fd_oflags[pfd] & 3u) != 3u)
                            copy->flags |= ((proc->fd_oflags[pfd] & 3u) + 1u) << VFS_F_ACCFLIGHT_SHIFT;
                    }
                    if (err) {
                        for (uint32_t j = 0; j < nfds; j++) kfile_close(fds[j]);
                        return err;
                    }
                    fds[nfds++] = copy;
                }
            }
            /* SCM_CREDENTIALS and others: accepted and ignored */
            off += CMSG_ALIGN8(ch.cmsg_len);
        }
    }

    char name[108]; uint32_t nlen = 0;
    if (mh.msg_name && mh.msg_namelen) {
        bkl_lock();   /* the name is the filesystem's (and the cwd's) */
        int64_t r = sun_from_user(mh.msg_name, mh.msg_namelen, name, &nlen);
        if (r < 0) { for (uint32_t j = 0; j < nfds; j++) kfile_close(fds[j]); return r; }
    }
    return usock_send(idx, v, iovcnt, fds, nfds, flags, (oflags & LINUX_O_NONBLOCK) != 0,
                      nlen ? name : NULL, nlen);
}
static int64_t usock_sendmsg(int idx, uint32_t oflags, uint64_t umh, int flags) {
    struct linux_msghdr mh;
    if (!umh || copy_from_user(&mh, (const void *)umh, sizeof(mh)) != 0) return -14;
    if (mh.msg_iovlen > 1024) return -90;                /* -EMSGSIZE */
    if (mh.msg_iovlen <= IOV_MAX_LOCAL) {
        UKIov k[IOV_MAX_LOCAL];
        UIoVecR v[IOV_MAX_LOCAL];
        return usock_sendmsg_v(idx, oflags, umh, flags, k, v, IOV_MAX_LOCAL);
    }
    UKIov *k = (UKIov *)kmalloc(1024 * (sizeof(UKIov) + sizeof(UIoVecR)));
    if (!k) return -12;
    int64_t r = usock_sendmsg_v(idx, oflags, umh, flags, k, (UIoVecR *)(k + 1024), 1024);
    kfree(k);
    return r;
}

static int64_t usock_recvmsg_v(int idx, uint32_t oflags, uint64_t umh, int flags, UKIov *kiov, UIoVecW *v, uint64_t vmax) {
    Process *proc = sched_current()->proc;
    struct linux_msghdr mh;
    if (!umh || copy_from_user(&mh, (const void *)umh, sizeof(mh)) != 0) return -14;
    if (mh.msg_iovlen > vmax) return -22; // EINVAL

    int iovcnt = (int)mh.msg_iovlen;
    if (iovcnt > 0 && copy_from_user(kiov, (const void *)mh.msg_iov, (uint64_t)iovcnt * sizeof(kiov[0])) != 0)
        return -14;
    for (int i = 0; i < iovcnt; i++) {
        v[i].base = (uint8_t *)kiov[i].base;         /* copied by the socket code */
        v[i].len = kiov[i].len;
    }
    /* How many fds fit in the caller's control buffer: the rest are
       closed by usock_recv() and MSG_CTRUNC is reported. */
    /* SO_PASSCRED: room for SCM_CREDENTIALS (a header and 12 bytes) first */
    const bool passcred = usock_passcred(idx, NULL);
    const uint64_t cred_space = CMSG_ALIGN8(sizeof(struct linux_cmsghdr) + 12);
    uint64_t ctl_room = mh.msg_control ? mh.msg_controllen : 0;
    if (passcred) ctl_room = ctl_room > cred_space ? ctl_room - cred_space : 0;
    uint32_t fd_cap = 0;
    if (ctl_room >= sizeof(struct linux_cmsghdr) + sizeof(int)) {
        fd_cap = (uint32_t)((ctl_room - sizeof(struct linux_cmsghdr)) / sizeof(int));
        if (fd_cap > USOCK_MAX_MSG_FDS) fd_cap = USOCK_MAX_MSG_FDS;
    }
    VfsFile *fds[USOCK_MAX_MSG_FDS];
    uint32_t nfds = 0; int mflags = 0;
    char src[108]; uint32_t srclen = 0;
    int64_t n = usock_recv(idx, v, iovcnt, flags, (oflags & LINUX_O_NONBLOCK) != 0,
                           fds, fd_cap, &nfds, &mflags, src, &srclen);
    if (n < 0) return n;

    /* Install received fds into this process's table. */
    int newfds[USOCK_MAX_MSG_FDS];
    uint32_t ninst = 0;
    for (uint32_t i = 0; i < nfds; i++) {
        /* the fd and its flags in one step: another thread may be forking */
        uint32_t acc = (fds[i]->flags & VFS_F_ACCFLIGHT) >> VFS_F_ACCFLIGHT_SHIFT;
        const uint32_t of = (acc ? (acc - 1) & 3u : LINUX_O_RDWR) | ((fds[i]->flags & VFS_F_NBFLIGHT) ? LINUX_O_NONBLOCK : 0);
        fds[i]->flags &= ~(VFS_F_NBFLIGHT | VFS_F_ACCFLIGHT);
        uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
        int nfd = fd_claim(proc->fd_table, -1);
        if (nfd >= 0) {
            proc->fd_flags[nfd]  = ((uint32_t)flags & UMSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0;
            proc->fd_oflags[nfd] = of;
            proc->fd_table[nfd] = fds[i];
        }
        spin_unlock_irqrestore(&g_fdtab_lock, fl);
        if (nfd < 0) { kfile_close(fds[i]); mflags |= UMSG_CTRUNC; continue; }
        newfds[ninst++] = nfd;
    }
    uint64_t ctl_used = 0;
    if (ninst > 0) {
        uint8_t cb[sizeof(struct linux_cmsghdr) + USOCK_MAX_MSG_FDS * sizeof(int)];
        struct linux_cmsghdr ch;
        ch.cmsg_len = sizeof(ch) + ninst * sizeof(int);
        ch.cmsg_level = SOL_SOCKET_LVL;
        ch.cmsg_type = SCM_RIGHTS_TYPE;
        memcpy(cb, &ch, sizeof(ch));
        memcpy(cb + sizeof(ch), newfds, ninst * sizeof(int));
        if (copy_to_user((void *)mh.msg_control, cb, ch.cmsg_len) != 0) return -14;
        ctl_used = CMSG_ALIGN8(ch.cmsg_len);
        if (ctl_used > mh.msg_controllen) ctl_used = mh.msg_controllen;
    }
    /* the sender's pid (in our pid namespace), uid, gid -- after the fds */
    struct UCred sc;
    if (passcred && n > 0 && usock_passcred(idx, &sc)) {
        if (mh.msg_control && mh.msg_controllen >= ctl_used + sizeof(struct linux_cmsghdr) + 12) {
            uint8_t cb[sizeof(struct linux_cmsghdr) + 12];
            struct linux_cmsghdr ch;
            ch.cmsg_len = sizeof(ch) + 12;
            ch.cmsg_level = SOL_SOCKET_LVL;
            ch.cmsg_type = 2;                                  /* SCM_CREDENTIALS */
            int32_t cr[3];
            cr[0] = sc.pid > 0 ? (int32_t)pid_to_ns((uint64_t)sc.pid, proc) : 0;
            cr[1] = (int32_t)uid_to_ns(proc, sc.uid);
            cr[2] = (int32_t)gid_to_ns(proc, sc.gid);
            memcpy(cb, &ch, sizeof(ch));
            memcpy(cb + sizeof(ch), cr, 12);
            if (copy_to_user((uint8_t *)mh.msg_control + ctl_used, cb, ch.cmsg_len) != 0) return -14;
            ctl_used += CMSG_ALIGN8(ch.cmsg_len);
            if (ctl_used > mh.msg_controllen) ctl_used = mh.msg_controllen;
        } else {
            mflags |= UMSG_CTRUNC;
        }
    }
    mh.msg_controllen = ctl_used;
    mh.msg_flags = mflags;
    if (mh.msg_name && mh.msg_namelen) {
        uint32_t real = srclen ? 2 + srclen + (src[0] ? 1 : 0) : 0;
        if (real) {
            uint8_t sa[2 + 108 + 1];
            memset(sa, 0, sizeof(sa));
            sa[0] = 1;
            memcpy(sa + 2, src, srclen);
            uint32_t c = real < mh.msg_namelen ? real : mh.msg_namelen;
            if (copy_to_user((void *)mh.msg_name, sa, c) != 0) return -14;
        }
        mh.msg_namelen = real;
    }
    if (copy_to_user((void *)umh, &mh, sizeof(mh)) != 0) return -14;
    return n;
}
static int64_t usock_recvmsg(int idx, uint32_t oflags, uint64_t umh, int flags) {
    struct linux_msghdr mh;
    if (!umh || copy_from_user(&mh, (const void *)umh, sizeof(mh)) != 0) return -14;
    if (mh.msg_iovlen > 1024) return -90;                /* -EMSGSIZE */
    if (mh.msg_iovlen <= IOV_MAX_LOCAL) {
        UKIov k[IOV_MAX_LOCAL];
        UIoVecW v[IOV_MAX_LOCAL];
        return usock_recvmsg_v(idx, oflags, umh, flags, k, v, IOV_MAX_LOCAL);
    }
    UKIov *k = (UKIov *)kmalloc(1024 * (sizeof(UKIov) + sizeof(UIoVecW)));
    if (!k) return -12;
    int64_t r = usock_recvmsg_v(idx, oflags, umh, flags, k, (UIoVecW *)(k + 1024), 1024);
    kfree(k);
    return r;
}

/* what a name is: stat(), lstat(), newfstatat(), statx() */
static int64_t stat_path(int dirfd, uint64_t up, uint32_t flags, struct linux_stat *user_stat) {
    PATH_BUF(path);
    int64_t pe = user_path_at(dirfd, up, path);
    if (pe < 0) return pe;
    {
        VfsFile tf;
        memset(&tf, 0, sizeof(tf));
        bool is_tty = false;
        if (str_compare(path, "/dev/ptmx") == 0) {
            tf.node.first_cluster = PTY_FD_MASTER;
            is_tty = true;
        } else if (str_compare(path, "/dev/pts") == 0 || str_compare(path, "/dev/pts/") == 0) {
            memset(user_stat, 0, sizeof(*user_stat));
            user_stat->st_dev = 2; user_stat->st_ino = 1; user_stat->st_nlink = 2;
            user_stat->st_mode = S_IFDIR | 0755; user_stat->st_blksize = 4096;
            return 0;
        } else if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
                   path[5] == 'p' && path[6] == 't' && path[7] == 's' && path[8] == '/') {
            int idx = 0;
            const char *q = path + 9;
            if (*q < '0' || *q > '9') return -2;
            while (*q >= '0' && *q <= '9') idx = idx * 10 + (*q++ - '0');
            if (*q || !pty_exists(idx)) return -2;
            tf.node.first_cluster = PTY_FD_SLAVE;
            tf.current_cluster = (uint32_t)idx;
            is_tty = true;
        }
        if (is_tty) { fill_stat_from_fd(user_stat, &tf); return 0; }
    }
    {
        int64_t pr = proc_fd_stat(path, (flags & 0x100) != 0, user_stat);
        if (pr != 1) return pr;
    }
    VfsStat vst;
    if (!((flags & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? vfs_lstat(path, &vst) : vfs_stat(path, &vst))) {
        // MOCK /sys/dev/char/... for libdrm
        if (str_compare(path, "/sys/dev/char/226:0/device/drm") == 0 ||
            str_compare(path, "/sys/dev/char/226:128/device/drm") == 0 ||
            str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0") == 0 ||
            str_compare(path, "/sys/devices/pci0000:00") == 0) {
            memset(user_stat, 0, sizeof(*user_stat));
            user_stat->st_dev     = 1;
            user_stat->st_ino     = 9999;
            user_stat->st_nlink   = 1;
            user_stat->st_blksize = 4096;
            user_stat->st_mode = S_IFDIR | 0755;
            user_stat->st_blocks = 1;
            return 0;
        }
        return -2; /* -ENOENT */
    }
    memset(user_stat, 0, sizeof(*user_stat));
    user_stat->st_dev     = 1;
    user_stat->st_ino     = (uint64_t)vst.first_cluster;
    user_stat->st_nlink   = vst.nlink ? vst.nlink : 1;
    user_stat->st_blksize = 4096;
    stat_fill_owner(user_stat, &vst);
    if (vst.is_dir) {
        user_stat->st_mode = S_IFDIR | (vst.mode ? vst.mode : 0755);
    } else {
        user_stat->st_mode = S_IFREG | (vst.mode ? vst.mode : 0644);
        user_stat->st_size = (int64_t)vst.size;
        if (vst.is_chr) stat_chr(user_stat, &vst);   /* /dev/null & co. */
        
        if (str_compare(path, "/dev/dri/renderD128") == 0 || 
            str_compare(path, "/dev/dri/card0") == 0 ||
            str_compare(vst.name, "renderd1") == 0 ||
            str_compare(vst.name, "card0") == 0) {
            user_stat->st_mode = S_IFCHR | 0666;
            if (str_compare(path, "/dev/dri/card0") == 0 || str_compare(vst.name, "card0") == 0) {
                user_stat->st_rdev = ((uint64_t)226 << 8) | 0; /* major 226, minor 0 */
            } else {
                user_stat->st_rdev = ((uint64_t)226 << 8) | 128; /* major 226, minor 128 */
            }
        }
    }
    if (vst.is_link) user_stat->st_mode = S_IFLNK | 0777;   /* size: the target's length */
    if (vst.is_sock) { user_stat->st_mode = 0140000 /* S_IFSOCK */ | (vst.mode ? vst.mode : 0755); user_stat->st_size = 0; }
    user_stat->st_blocks = (user_stat->st_size + 511) / 512;
    return 0;
}

/* open(): the file `path`, by the caller's rights, under a free number
   (`hint`, if it is one still) */
static int64_t open_file(const char *path, int linux_flags, uint32_t vfs_flags, uint32_t mode, int hint) {
    Process *proc = sched_current()->proc;
    if ((linux_flags & 0300) == 0300) vfs_flags |= VFS_O_EXCL;
    VfsFile *file;
    {
        /* what is checked is what is opened. (Not for a device: a GPU node's
           open takes the driver's mutex, and that comes first.) */
        const bool step = path_on_disk(path);
        if (plain_dev_path(path)) vfs_flags &= ~(VFS_O_CREATE | VFS_O_TRUNC);         /* "> /dev/null" */
        const bool alone = vfs_flags & (VFS_O_CREATE | VFS_O_TRUNC);     /* (as vfs_open_flags() will want it) */
        if (step) { if (alone) krw_lock(&g_fs_lock); else krw_lock_shared(&g_fs_lock); }
        int64_t r = open_precheck(path, linux_flags);
        /* before opening: O_TRUNC acts inside vfs_open_flags() */
        if (r >= 0 && !vfs_may_access(path, ((vfs_flags & 0x01) ? 4u : 0u) | ((vfs_flags & 0x1A) ? 2u : 0u))) r = -13;   /* -EACCES */
        file = r < 0 ? NULL : vfs_open_flags(path, vfs_flags);
        if (file && (file->flags & VFS_F_CREATED)) {
            file->flags &= ~VFS_F_CREATED;
            vfs_fchmod_new(file, (mode & 07777) & ~proc_umask(proc));
        }
        if (!file && r >= 0) {
            VfsStat there;             /* somebody was quicker: -EEXIST */
            if ((vfs_flags & VFS_O_EXCL) && vfs_lstat(path, &there)) r = -17;
            else r = (vfs_flags & 0x04) ? create_errno(path) : -2;
        }
        if (step) krw_unlock_shared(&g_fs_lock);          /* (either kind) */
        if (!file) return r;
    }
    remember_path(file, path);
    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
    int fd = fd_claim(proc->fd_table, hint);
    if (fd >= 0) {
        fd_set_open_flags(proc->fd_flags, proc->fd_oflags, fd, linux_flags);
        proc->fd_table[fd] = file;
    }
    spin_unlock_irqrestore(&g_fdtab_lock, fl);
    if (fd < 0) { kfile_close(file); return -24; }   /* -EMFILE */
    return fd;
}

/* read()/write() on an ext2 file: through a kernel buffer, outside the big
   lock. The filesystem's locks are held for each piece's disk work: it
   touches no user memory there. The copies to and from the
   user are made outside them: one may fault, and a fault that waits
   for another lock of the process's (its memory) while everybody else
   waits for the disk is a deadlock. The file stays: fd_hold(). */
#define FILE_RW_CHUNK (128 * 1024)
#define AT_POS (~0ULL)
/* at: where in the file; AT_POS: at its position, which moves on */
static int64_t file_io(VfsFile *f, bool is_write, uint64_t ubuf, uint64_t len, uint64_t at) {
    if (len == 0) return is_write && at == AT_POS ? vfs_write(f, (const void *)ubuf, 0) : 0;
    const bool disk = f->node.first_cluster < 0xFFFFFF00u;   /* (else a device's node) */
    if (at != AT_POS) {
        if ((int64_t)at < 0) return -22;                     /* -EINVAL */
        if (at >= VFS_MAX_FILE) return is_write ? -27 : 0;   /* -EFBIG; past the end */
    }
    uint64_t cap = len < FILE_RW_CHUNK ? len : FILE_RW_CHUNK;
    uint8_t *kb = (uint8_t *)kmalloc(cap);
    /* pread and pwrite leave the position alone: they work on a copy */
    VfsFile *w = at == AT_POS ? f : (VfsFile *)kmalloc(sizeof(VfsFile));
    if (!kb || !w) { if (kb) kfree(kb); if (w && w != f) kfree(w); return -12; }
    Thread *t = sched_current();
    int64_t total = 0;
    const bool had = disk && bkl_drop();
    uint64_t since = sched_clock_ns();
    while ((uint64_t)total < len) {
        uint32_t n = (uint32_t)(len - (uint64_t)total < cap ? len - (uint64_t)total : cap);
        int r;
        if (total && !had && disk) {          /* system calls run with interrupts off: a long one lets others in */
            __asm__ volatile("sti; nop; cli" ::: "memory");
            if (sched_clock_ns() - since > 4000000) { sched_yield(); since = sched_clock_ns(); }
            if (sched_dying()) break;
        }
        if (is_write && copy_from_user(kb, (const void *)(ubuf + (uint64_t)total), n) != 0) { if (!total) total = -14; break; }
        KMutex *pm = disk && w == f ? vfs_pos_mutex(f) : NULL;
        if (pm) kmutex_lock(pm);
        if (w == f) pos_load(f);              /* the open file's position (another process may have moved it) */
        else { *w = *f; w->pos = NULL; w->offset = at + (uint64_t)total; }
        t->fs_unlocked = disk;
        r = is_write ? vfs_write(w, kb, n) : (int)vfs_read(w, kb, n);
        t->fs_unlocked = false;
        if (w == f) pos_store(f);
        else if (is_write) { f->node.size = w->node.size; f->dirty = w->dirty; }
        if (pm) kmutex_unlock(pm);
        if (r < 0) { if (!total) total = r; break; }
        if (!is_write && r > 0 && copy_to_user((void *)(ubuf + (uint64_t)total), kb, (uint64_t)r) != 0) { if (!total) total = -14; break; }
        total += r;
        if ((uint32_t)r < n) break;
    }
    if (w != f) kfree(w);
    kfree(kb);
    bkl_retake(had);
    return total;
}
static int64_t file_rw(VfsFile *f, bool is_write, uint64_t ubuf, uint64_t len) { return file_io(f, is_write, ubuf, len, AT_POS); }
static int64_t file_prw(VfsFile *f, bool is_write, uint64_t ubuf, uint64_t len, uint64_t at) { return file_io(f, is_write, ubuf, len, at); }

/* for the big lock's profile: what a read()/write() is on (Thread.prof_sub) */
static bool std_console(Process *p, uint64_t fd);
/* The file of a system call's fd, when it is one on the disk: what is done
   to it needs the filesystem's mutex, not the big lock. NULL: the usual way. */
static VfsFile *disk_file(uint64_t fd) {
    Thread *t = sched_current();
    if (!t->held_n || t->held_no[0] != fd) return NULL;
    VfsFile *f = t->held_file[0];
    return f && f->node.first_cluster && f->node.first_cluster < 0xFFFFFF00u ? f : NULL;
}

/* getrandom(), read() of /dev/urandom: the kernel's CSPRNG (kernel/random.c,
   its own lock), outside the big lock */
static int64_t random_to_user(uint64_t ubuf, uint64_t len) {
    if (len > 0x7FFFF000ull) len = 0x7FFFF000ull;
    uint8_t few[256], *kb = few;
    uint64_t cap = sizeof few, done = 0;
    if (len > cap) {
        kb = (uint8_t *)kmalloc(16384);
        if (kb) cap = 16384; else kb = few;
    }
    const bool had = bkl_drop();
    uint64_t since = sched_clock_ns();
    while (done < len) {
        uint64_t n = len - done < cap ? len - done : cap;
        random_bytes(kb, n);
        if (copy_to_user((void *)(ubuf + done), kb, n) != 0) { if (!done) done = (uint64_t)-14; break; }
        done += n;
        if (done >= len) break;
        __asm__ volatile("sti; nop; cli" ::: "memory");      /* (interrupts are off in a system call) */
        if (sched_clock_ns() - since > 4000000) { sched_yield(); since = sched_clock_ns(); }
        if (sleep_interrupted()) break;                      /* a signal: what there is */
    }
    memset(kb, 0, len < cap ? len : cap);
    if (kb != few) kfree(kb);
    bkl_retake(had);
    return (int64_t)done;
}
static bool random_fast(uint64_t fd, uint64_t ubuf, uint64_t len, int64_t *out) {
    Thread *t = sched_current();
    if (!t->held_n || t->held_no[0] != fd) return false;
    const VfsFile *f = t->held_file[0];
    if (!f || f->node.first_cluster != DEV_URANDOM) return false;
    *out = random_to_user(ubuf, len);
    return true;
}

static bool null_fast(uint64_t fd, uint64_t len, int64_t *out) {      /* a write to one of them */
    Thread *t = sched_current();
    if (!t->held_n || t->held_no[0] != fd || !t->held_file[0]) return false;
    if (!plain_dev(((const VfsFile *)t->held_file[0])->node.first_cluster)) return false;
    if ((t->proc->fd_oflags[fd] & 3) == 0) return false;               /* (opened to read: the usual answer) */
    *out = (int64_t)(len < 0x7FFFF000 ? len : 0x7FFFF000);
    return true;
}

static bool file_fast(bool is_write, uint64_t fd, uint64_t ubuf, uint64_t len, uint64_t at, int64_t *out) {
    VfsFile *f = disk_file(fd);
    if (!f) return false;
    if (!is_write && f->node.is_dir) *out = -21;            /* -EISDIR */
    else *out = file_io(f, is_write, ubuf, len, at);
    return true;
}

/* readv, writev: the pieces one after another, to the first short one */
static bool file_fast_v(bool is_write, uint64_t fd, uint64_t uvec, uint64_t cnt, int64_t *out) {
    if (!disk_file(fd)) return false;
    if ((int)cnt < 0 || (int)cnt > 1024) { *out = -22; return true; }
    int64_t total = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        struct { uint64_t base, len; } v;
        int64_t r = -14;
        if (copy_from_user(&v, (const void *)(uvec + i * 16), 16) == 0) {
            if (!v.base || !v.len) continue;
            file_fast(is_write, fd, v.base, v.len, AT_POS, &r);
        }
        if (r < 0) { if (!total) total = r; break; }
        total += r;
        if ((uint64_t)r < v.len) break;
    }
    *out = total;
    return true;
}

static uint8_t rw_kind(Process *p, uint64_t fd) {
    if (fd <= 2 && std_console(p, fd)) return 1;
    VfsFile *f HELD = fd_hold(p, fd);
    if (!f) return 5;
    uint32_t fc = f->node.first_cluster;
    if (fc == PTY_FD_MASTER || fc == PTY_FD_SLAVE) return 3;
    if (fc == SOCK_FD_TCP || fc == SOCK_FD_UDP) return 4;
    if (fc < 0xFFFFFF00u) return 2;
    return 5;
}

/* read() from the console -- stdin not redirected, or /dev/tty without a
   terminal: a line from the keyboard or the serial port. It waits asleep:
   it used to spin on sched_yield() with the big lock held, so a program
   that asked something where nobody could answer (ary's password, from a
   service) stopped the whole machine. */
static int64_t console_read(uint64_t ubuf, uint64_t len, bool nonblock, bool echo) {
    extern bool keyboard_has_scancode(void);
    extern uint8_t keyboard_pop_scancode(void);
    extern bool serial_received(void);
    extern char serial_read_char(void);
    extern const char scancode_to_ascii_lower[59];
    uint64_t n = 0;
    while (n < len) {
        char ch = 0;
        if (keyboard_has_scancode()) {
            uint8_t sc = keyboard_pop_scancode();
            if (sc < 59) ch = scancode_to_ascii_lower[sc];
        } else if (serial_received()) {
            ch = serial_read_char();
        } else {
            if (nonblock) return n ? (int64_t)n : -11;   /* -EAGAIN */
            if (sched_dying() || sleep_interrupted()) return n ? (int64_t)n : -LNX_EINTR;
            sched_sleep_ms_intr(10);
            continue;
        }
        if (!ch) continue;
        if (ch == '\r') ch = '\n';
        if (copy_to_user((void *)(ubuf + n), &ch, 1) != 0) return n ? (int64_t)n : -14;
        n++;
        if (echo && g_boot_info) console_print_char(g_boot_info, ch, 0x00FFFFFF, term_bg_color);
        if (ch == '\n') break;
    }
    return (int64_t)n;
}

/* write() to the console -- stdout/stderr not redirected, or /dev/tty --
   outside the big lock: the console has its own (kernel/main.c
   console_write()). false: not the console. */
static bool console_fast(uint64_t fd, uint64_t ubuf, uint64_t len, int64_t *out) {
    Process *p = sched_current()->proc;
    if (!p || fd >= MAX_OPEN_FILES) return false;
    bool cons;
    uint64_t f = spin_lock_irqsave(&g_fdtab_lock);
    VfsFile *vf = p->fd_table[fd];
    cons = vf ? vf->node.first_cluster == DEV_TTY : std_console(p, fd);
    spin_unlock_irqrestore(&g_fdtab_lock, f);
    if (!cons) return false;
    extern void console_write(const char *buf, uint64_t len);
    char kb[256];
    uint64_t done = 0;
    while (done < len) {
        uint64_t n = len - done < sizeof(kb) ? len - done : sizeof(kb);
        if (copy_from_user(kb, (const void *)(ubuf + done), n) != 0) {
            *out = done ? (int64_t)done : -14;
            return true;
        }
        console_write(kb, n);
        done += n;
    }
    *out = (int64_t)len;
    return true;
}

/* syscall_dispatch()'s first look: a Unix socket's send/recv here, outside
   the big lock. false: not one (the caller takes the big lock). */
static bool usock_fast(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5, SyscallRegs *regs, int64_t *out) {
    int idx; uint32_t of;
    if (num == 44 && a5) return false;               /* sendto() with an address: the big lock */
    if (!usock_fd_take(a1, &idx, &of)) return false;
    switch (num) {
    case 0:  *out = usock_rw(idx, of, false, a2, a3, 0, 0, 0); break;
    case 1:  *out = usock_rw(idx, of, true, a2, a3, 0, 0, 0); break;
    case 44: *out = usock_rw(idx, of, true, a2, a3, (int)a4, 0, 0); break;
    case 45: *out = usock_rw(idx, of, false, a2, a3, (int)a4, a5, regs->r9); break;
    case 46: *out = usock_sendmsg(idx, of, a2, (int)a3); break;
    default: *out = usock_recvmsg(idx, of, a2, (int)a3); break;   /* 47 */
    }
    usock_unref(idx);
    return true;
}

void process_teardown(Process *proc) {
    if (!proc || proc->pid == 0) return; /* never tear down the kernel process */
    sandbox_teardown(proc);

    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);   /* (somebody may be looking: /proc/PID/fd) */
        VfsFile *f = proc->fd_table[i];
        proc->fd_table[i] = NULL;
        spin_unlock_irqrestore(&g_fdtab_lock, fl);
        if (!f) continue;
        if (IS_DRM_DEV(f->node.first_cluster)) {
            /* can't wait for the host from here: deferred to the next ioctl */
            const bool big = bkl_take();
            drm_release(f->current_cluster, proc->pid, false);
            f->current_cluster = 0;   /* (done: not again in kfile_close()) */
            if (big) bkl_drop();
        }
        kfile_close(f);
    }
    process_files_free(proc);
    kstr_set(&proc->cwd, NULL);
    kstr_set(&proc->exe, NULL);
    kstr_set(&proc->args, NULL);

    /* taken out of the process under its memory's lock: whoever looks at
       another process's (/proc/PID, the swap) finds it or not. The walk that
       frees it needs none: it is nobody's by then. */
    KMutex *mm = process_mm_lock(proc);
    vma_free_list(proc);

    /* Real address-space teardown: walks the actual page tables (never a
       side list -- see vmm_destroy_process_pml4()'s own comment) freeing
       every leaf frame and private page-table page this process owns,
       then the PML4 root itself. Never touches the kernel half every
       process's PML4 shares. */
    PageTable *gone = proc->vfork_shared ? NULL : proc->pml4;   /* (a vfork child's: its parent's) */
    proc->pml4 = NULL;
    kmutex_unlock(mm);
    if (gone) vmm_destroy_process_pml4(gone);
}

bool g_syscall_trace = false;

volatile uint64_t g_last_syscall;   /* for the latency report in kernel/irq.c */
static uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, SyscallRegs *regs);

/* the calls that take a path: "not there" from them says why, when the last
   lookup knows (a name too long, a loop of links, a file where a directory
   should be, a directory that may not be searched) */
static bool takes_path(uint64_t num) {
    switch (num) {
    case 2: case 4: case 6: case 21: case 59: case 76: case 80: case 82: case 83: case 84: case 85: case 86: case 87:
    case 88: case 89: case 90: case 92: case 94: case 132: case 137: case 161: case 165: case 166: case 235: case 254:
    case 257: case 258: case 260: case 261: case 262: case 263: case 264: case 265: case 266: case 267: case 268:
    case 269: case 280: case 316: case 332: case 437: case 439:
        return true;
    }
    return false;
}

/* boot.cfg "strace=NAME": every syscall of the programs called NAME on
   the serial log, "[strace pid] nr(a1, a2, a3) = result" (debugging) */
static char g_strace_name[32];
static int g_strace_state;   /* 0 not read yet, 1 off, 2 on */
/* "strace=NAME:fail": only the calls with a path that fail -- what a
   program looked for and did not find (a whole Chromium's trace floods the
   network log) */
static bool g_strace_fail;

static void strace_config(void) {
    g_strace_state = 1;
    char cfg[512] = {0};
    VfsFile *cf = vfs_open("/etc/wynland/boot.cfg");
    if (!cf) return;
    vfs_read(cf, cfg, sizeof(cfg) - 1);
    vfs_close(cf);
    for (int i = 0; cfg[i]; i++) {
        if ((i == 0 || cfg[i - 1] == '\n') && cfg[i] == 's' && cfg[i + 1] == 't' && cfg[i + 2] == 'r' && cfg[i + 3] == 'a' && cfg[i + 4] == 'c' && cfg[i + 5] == 'e' && cfg[i + 6] == '=') {
            int k = 0;
            for (const char *q = cfg + i + 7; *q && *q != '\n' && *q != '\r' && *q != ':' && k < 31; q++) g_strace_name[k++] = *q;
            g_strace_name[k] = 0;
            const char *c = cfg + i + 7 + k;
            g_strace_fail = c[0] == ':' && c[1] == 'f' && c[2] == 'a' && c[3] == 'i' && c[4] == 'l';
            if (k) g_strace_state = 2;
        }
    }
}

static bool strace_wants(Process *p) {
    if (!p) return false;
    const char *b = p->exe_path;
    for (const char *q = p->exe_path; *q; q++) if (*q == '/') b = q + 1;
    return str_compare(b, g_strace_name) == 0;
}

/* one line, written at once: the lines of several cores' traced
   processes used to interleave mid-line in the log */
static void sl_s(char *l, uint32_t *n, const char *s) { while (*s && *n < 250) l[(*n)++] = *s++; }
static void strace_line(uint64_t pid, uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t r) {
    if (g_strace_fail && !((int64_t)r < 0 && (int64_t)r > -4096 && r != (uint64_t)-1000)) return;
    char l[256], b[24];
    uint32_t n = 0;
    sl_s(l, &n, "[strace ");
    uint_to_str(pid, b); sl_s(l, &n, b);
    sl_s(l, &n, "/"); uint_to_str(sched_current()->id, b); sl_s(l, &n, b);
    sl_s(l, &n, " "); uint_to_str(sched_clock_ns() / 1000000, b); sl_s(l, &n, b);   /* when, ms */
    sl_s(l, &n, "] ");
    uint_to_str(num, b); sl_s(l, &n, b);
    sl_s(l, &n, "(");
    uint_to_hex(a1, b); sl_s(l, &n, b);
    sl_s(l, &n, ", ");
    uint_to_hex(a2, b); sl_s(l, &n, b);
    sl_s(l, &n, ", ");
    uint_to_hex(a3, b); sl_s(l, &n, b);
    sl_s(l, &n, ") = ");
    if ((int64_t)r < 0 && (int64_t)r > -4096) { sl_s(l, &n, "-"); uint_to_str((uint64_t)-(int64_t)r, b); }
    else uint_to_hex(r, b);
    sl_s(l, &n, b);
    /* the path, for the calls that take one (open, stat, access, exec...) */
    uint64_t pa = 0;
    switch (num) {
    case 2: case 4: case 6: case 21: case 59: case 76: case 80: case 82: case 83: case 84:
    case 85: case 86: case 87: case 88: case 89: case 90: case 92: case 133: case 137: case 161:
        pa = a1; break;
    case 257: case 258: case 259: case 260: case 262: case 263: case 266: case 267: case 268:
    case 269: case 280: case 322: case 332: case 437: case 439:
        pa = a2; break;
    }
    if (g_strace_fail && !pa) return;
    if (pa) {
        char s[96];
        if (strncpy_from_user(s, (const void *)pa, sizeof(s) - 1) > 0) {
            s[sizeof(s) - 1] = 0;
            sl_s(l, &n, " \"");
            sl_s(l, &n, s);
            sl_s(l, &n, "\"");
        }
    }
    l[n++] = '\n';
    l[n] = 0;
    serial_write_string(l);
}

/* ---- syscalls outside the big kernel lock -------------------------------
   kernel/syscall_entry.asm calls syscall_lock() before the dispatch: the
   big lock (include/wynland/smp.h), except for the calls below, which touch
   nothing of its: the clocks, sleeping, yielding. Their user memory goes
   through copies that do not look at page tables (kernel/usercopy.c); a
   helper that needs the lock after all takes it (and the thread keeps it
   until it leaves the kernel). A process under seccomp the same: its
   filters run without the lock, a filter's kill or trap takes it (every
   futex and message of Chromium's twenty processes went through the one
   lock). The first syscall of all takes it (the strace setting is read
   from a file). */
static bool g_lockfree[512];

/* the real-time priority any user's program may take: what rtkit gives a
   desktop's sound server on Linux (nobody can hold the machine with it:
   kernel/sched.c, 95 % of a second at most) */
#define RT_PRIO_USER 20
#define NICE_USER    (-11)     /* and the lowest nice: what PipeWire and the PulseAudio of old ask for */

static void lockfree_init(void)
{
    static const uint16_t nrs[] = {
        24,   /* sched_yield */
        35,   /* nanosleep */
        96,   /* gettimeofday */
        201,  /* time */
        202,  /* futex (its own lock: kernel/futex.c) */
        16,   /* ioctl: a DRM node's per-frame ones (drm_fast(), the
                 driver's own mutex); anything else takes the big lock */
        0,    /* read, write: on a pipe or an eventfd (pipe_fast()) */
        1,    /*   or a Unix socket (usock_fast()); anything else takes */
        44,   /*   the big lock there -- so do sendto, recvfrom, sendmsg, */
        45,   /*   recvmsg on other sockets */
        46,
        47,
        5, 8, 17, 18, 19, 20, 262,   /* fstat, lseek, pread, pwrite, readv, writev, newfstatat(fd, ""): on a file */
        318,          /* getrandom */
        74, 75, 306,  /*   (disk_file()), as read and write; fsync, fdatasync, syncfs */
        /* names: the filesystem's mutex; one in /proc, /sys, /dev takes the big lock in user_path_at() */
        2, 85, 257, 437, 3,              /*   open, creat, openat, openat2; close */
        4, 6, 332, 21, 269, 439,         /*   stat, lstat, statx, access, faccessat(2) */
        89, 267, 217,                    /*   readlink(at), getdents64 */
        83, 258, 84, 87, 263,            /*   mkdir(at), rmdir, unlink(at) */
        82, 264, 316,                    /*   rename, renameat(2) */
        86, 265, 88, 266,                /*   link(at), symlink(at) */
        76, 90, 91, 268,                 /*   truncate, chmod, fchmod, fchmodat */
        92, 93, 94, 260,                 /*   chown, fchown, lchown, fchownat */
        132, 235, 280,                   /*   utime, utimes, utimensat */
        137, 138,                        /*   statfs, fstatfs */
        79, 80, 81, 95,                  /*   getcwd, chdir, fchdir, umask */
        228,  /* clock_gettime */
        229,  /* clock_getres */
        230,  /* clock_nanosleep */
        232,  /* epoll_wait, epoll_pwait: eventfds, pipes, timers, Unix */
        281,  /*   sockets (epoll_fast()); anything else takes the big lock there */
        286,  /* timerfd_settime, timerfd_gettime */
        287,
        13, 14, 15,      /* signals, their own lock (kernel/signal.c): rt_sigaction, rt_sigprocmask, rt_sigreturn */
        34, 127, 128, 130,   /*   pause, rt_sigpending, rt_sigtimedwait, rt_sigsuspend */
        129, 297,        /*   rt_sigqueueinfo, rt_tgsigqueueinfo */
        131,             /*   sigaltstack */
        62, 200, 234,    /*   kill, tkill, tgkill */
        36, 37, 38,      /*   getitimer, alarm, setitimer */
        /* the address space, its own lock (Process.mm): mmap (a device's
           memory takes the big one), mprotect, munmap, brk, mremap, msync, */
        9, 10, 11, 12, 25, 26, 27, 28,   /*   mincore, madvise, */
        149, 150, 151, 152, 325,         /*   mlock and the like */
        319, 77, 285,                    /*   memfd_create, ftruncate, fallocate */
        63, 99,                          /*   uname, sysinfo */
        /* processes and threads (tasks_lock(), the memory's and the fd
           tables' locks): clone, fork, vfork, execve, exit, exit_group, */
        56, 57, 58, 59, 60, 231,
        61, 247,                         /*   wait4, waitid */
        39, 110, 186, 218,               /*   getpid, getppid, gettid, set_tid_address */
        102, 104, 107, 108,              /*   getuid, getgid, geteuid, getegid */
        109, 111, 112, 121, 124,         /*   setpgid, getpgrp, setsid, getpgid, getsid */
        97, 302, 98,                     /*   getrlimit, prlimit64, getrusage */
        140, 141, 142, 143, 144, 145, 146, 147, 203, 204,   /* priorities, policies, affinity */
        157, 158, 273, 334,              /*   prctl, arch_prctl, set_robust_list, rseq */
        32, 33, 292, 436,                /* dup, dup2, dup3, close_range */
    };
    for (uint32_t i = 0; i < sizeof(nrs) / sizeof(nrs[0]); i++) g_lockfree[nrs[i]] = true;
}

void syscall_lock(uint64_t num)
{
    Thread *t = sched_current();
    t->prof_sub = 0;
    if (num < 512 && g_lockfree[num] && g_strace_state && !t->in_syscall && t->proc)
        return;
    bkl_lock();
    if (!g_strace_state) lockfree_init();   /* once, in the lock (before strace_config()) */
}

/* syscall_entry calls this: the dispatch, counted (Process.st_*) */
uint64_t syscall_dispatcher(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, SyscallRegs *regs) {
    uint64_t t0 = __builtin_ia32_rdtsc();
    /* seccomp: the process's filters decide first (kernel/sandbox.c) --
       on the way in from user space only: the kernel's own nested calls
       (clone runs fork, vfork runs clone, setreuid runs setresuid) are
       parts of the call that was allowed */
    Thread *gate = sched_current();
    if (!gate->in_syscall && gate->stack_orig &&
        ((uint64_t)(uintptr_t)regs < (uint64_t)(uintptr_t)gate->stack_orig ||
         (uint64_t)(uintptr_t)regs >= (uint64_t)(uintptr_t)gate->stack_orig + THREAD_STACK_SIZE)) {
        /* include/wynland/smp.h: this core's kernel stack is not its thread's */
        serial_write_string("SMP: syscall frame off its thread's kernel stack, thread ");
        char b[24];
        uint_to_str(gate->id, b);
        serial_write_string(b);
        serial_write_string("\r\n");
    }
    if (!gate->in_syscall) {
        Process *sp = gate->proc;
        if (sp && sp->seccomp_mode) {
            const uint64_t sa[6] = { a1, a2, a3, a4, a5, regs->r9 };
            uint64_t sr;
            if (seccomp_filter_syscall(num, sa, regs->rip, &sr)) return sr;
        }
    }
    /* the 32-bit arguments (an fd, flags, a mode, a timeout) cut to their
       type, as Linux does: the register's upper half is not the caller's
       (sysargs32.h). After seccomp, which sees the registers as they are,
       as on Linux. */
    sysargs32_fix(num, &a1, &a2, &a3, &a4, &a5);
    if (!g_strace_state) strace_config();
    bool tr = g_strace_state == 2 && strace_wants(sched_current()->proc);
    uint64_t tpid = tr ? sched_current()->proc->pid : 0;
    if (tr && (num == 0 || num == 7 || num == 23 || num == 270 || num == 271 || num == 61 || num == 202 || num == 232 || num == 281))
        strace_line(tpid, num, a1, a2, a3, (uint64_t)-1000);   /* blocking calls: also on entry */
    gate->in_syscall++;
    uint32_t fda = fd_args(num);
    VfsFile *h1 = (fda & 1) ? fd_hold(gate->proc, a1) : NULL, *h2 = NULL;
    uint64_t no2 = (fda & 2) ? a2 : (fda & 4) ? a3 : a5;
    if (fda & ~1u) h2 = fd_hold(gate->proc, no2);
    /* (a nested call: the outer one's come back after) */
    uint64_t was_no[2] = { gate->held_no[0], gate->held_no[1] };
    VfsFile *was_file[2] = { gate->held_file[0], gate->held_file[1] };
    uint8_t was_n = gate->held_n;
    gate->held_n = 0;
    if (fda & 1) { gate->held_no[0] = a1; gate->held_file[0] = h1; gate->held_n = 1; }
    if (fda & ~1u) { gate->held_no[gate->held_n] = no2; gate->held_file[gate->held_n++] = h2; }
    /* The calls that change the address space hold its lock throughout: mmap
       mprotect munmap brk mremap mincore madvise shmat shmdt
       pkey_mprotect. (fork and execve: where they do it.) */
    KMutex *mem = gate->proc && (num == 9 || num == 10 || num == 11 || num == 12 || num == 25 || num == 27 || num == 28 ||
                                 num == 30 || num == 67 || num == 329 || (num >= 149 && num <= 152) || num == 325) ? gate->proc->mm : NULL;
    if (num == 9 && h2) {
        /* a device's memory: the big lock's still (taken before the
           process's memory, never with it held) */
        if (h2->node.first_cluster >= 0xFFFFFF00u && h2->node.first_cluster != MEMFD_FD) bkl_lock();
        gate->mmap_phys = gpu_pin(h2, a2, regs->r9);                   /* (before the memory: the driver's mutex) */
    }
    if (mem) {
        kmutex_lock(mem);
        /* somebody uses memory of this process it checked before, in the
           big lock (user_prepare_write()): not from under it */
        if (num != 27 && g_bkl_owner != (int32_t)this_cpu()->id && user_raw_any(mem)) {
            kmutex_unlock(mem);
            bkl_lock();
            kmutex_lock(mem);
        }
    }
    const bool named = takes_path(num);
    if (named) gate->lookup_err = 0;
    uint64_t r = syscall_dispatch(num, a1, a2, a3, a4, a5, regs);
    if (named && r == (uint64_t)-2 && gate->lookup_err) r = (uint64_t)(int64_t)gate->lookup_err;
    if (mem) kmutex_unlock(mem);
    if (num == 9 && gate->mmap_phys) {                                /* refused: the references back */
        for (uint64_t i = 0; i < a2; i += PAGE_SIZE) pmm_free_page((void *)(uintptr_t)(gate->mmap_phys + i));
        gate->mmap_phys = 0;
    }
    gate->held_n = was_n;
    for (int i = 0; i < 2; i++) { gate->held_no[i] = was_no[i]; gate->held_file[i] = was_file[i]; }
    fd_release(h1);
    fd_release(h2);
    if (--gate->in_syscall == 0) { user_raw_end(gate); gate->fresh_n = 0; }
    if (tr) strace_line(tpid, num, a1, a2, a3, r);
    Process *p = sched_current()->proc;   /* after execve: the new image's */
    if (p) { p->st_syscalls++; p->st_sys_tsc += __builtin_ia32_rdtsc() - t0; }
    return r;
}

/* mlock() and the rest, the process's memory held: the pages brought in and
   kept out of the swap (VMA_LOCKED). An ordinary user may hold an eighth of
   the RAM so (RLIMIT_MEMLOCK), root what there is. */
static __attribute__((noinline)) int64_t do_mlock(Process *p, uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3)
{
    if (num == 152) {
        p->mlock_future = false;
        for (VMA *v = p->vma_list; v; v = v->next) v->flags &= ~(uint32_t)VMA_LOCKED;
        return 0;
    }
    uint64_t start = a1 & ~(uint64_t)(PAGE_SIZE - 1), end = 0;
    bool fill = true;
    if (num == 151) {
        if (!a1 || (a1 & ~7ull) || a1 == 4) return -22;                       /* MCL_CURRENT 1, FUTURE 2, ONFAULT 4 */
        fill = !(a1 & 4);
        start = 0;
        end = (a1 & 1) ? USER_MAP_MAX : 0;
    } else {
        if (num == 325) { if (a3 & ~1ull) return -22; fill = !(a3 & 1); }     /* MLOCK_ONFAULT */
        if (a2 > USER_MAP_LEN_MAX) return num == 150 ? -22 : -12;
        if (!a2) return 0;
        end = (a1 + a2 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        if (!user_map_range_ok(start, end - start)) return -12;
    }
    if (num == 150) return vma_lock_range(p, start, end, false) ? 0 : -12;
    if (p->uid) {
        uint64_t held = 0;
        for (VMA *v = p->vma_list; v; v = v->next) {
            if (v->flags & VMA_LOCKED) { held += v->end - v->start; continue; }
            uint64_t s = v->start > start ? v->start : start, e = v->end < end ? v->end : end;
            if (e > s) held += e - s;
        }
        if (held > MLOCK_USER_MAX) return -12;
    }
    if (num == 151) {
        if (a1 & 2) p->mlock_future = true;
        for (VMA *v = p->vma_list; v && (a1 & 1); v = v->next) v->flags |= VMA_LOCKED;
    } else if (!vma_lock_range(p, start, end, true)) {
        return -12;
    }
    uint32_t n = 0;
    for (VMA *v = p->vma_list; v && fill; v = v->next) {
        if (!(v->flags & VMA_LOCKED) || (v->flags & VMA_GUARD) || !(v->prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC))) continue;
        uint64_t s = v->start > start ? v->start : start, e = v->end < end ? v->end : end;
        for (uint64_t a = s; a < e; a += PAGE_SIZE) {
            if (vmm_get_page_flags(p->pml4, a) & PAGE_PRESENT) continue;
            uint32_t acc = (v->prot & VMA_PROT_WRITE) ? VMA_PROT_WRITE : (v->prot & VMA_PROT_READ) ? VMA_PROT_READ : VMA_PROT_EXEC;
            if (!vma_fault_in(p, a, acc) && num != 151) return -12;
            if ((++n & 63) == 0) __asm__ volatile("sti; nop; cli" ::: "memory");     /* (interrupts are off in a system call) */
        }
    }
    return 0;
}

/* select()/pselect6(): fd_sets turned into a poll. Its own function (not
   inlined): its arrays stay out of syscall_dispatch's frame, which every
   system call pays for. */
static __attribute__((noinline)) uint64_t do_select(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                                    uint64_t a5, SyscallRegs *regs, VfsFile **fd_table)
{
    /* fd_sets turned into a poll: fish asks "is more input
       there?" this way after an ESC */
    int nfds = (int)a1;
    if (nfds < 0) return (uint64_t)-22;
    if (nfds > MAX_OPEN_FILES) nfds = MAX_OPEN_FILES;   /* higher fds cannot be open */
    uint64_t uset[3] = { a2, a3, a4 };
    uint8_t kset[3][MAX_OPEN_FILES / 8];
    uint32_t nbytes = (uint32_t)(nfds + 7) / 8;
    memset(kset, 0, sizeof(kset));
    for (int k = 0; k < 3; k++)
        if (uset[k] && nbytes && copy_from_user(kset[k], (const void *)uset[k], nbytes) != 0) return (uint64_t)-14;
    /* (on the heap: MAX_OPEN_FILES of them is 8 KB -- and in
       syscall_dispatch's frame it was paid on every system call) */
    struct wl_pollfd *kfds = (struct wl_pollfd *)kmalloc(sizeof(struct wl_pollfd) * MAX_OPEN_FILES);
    if (!kfds) return (uint64_t)-12;   /* -ENOMEM */
    int n = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (kset[0][fd / 8] & (1 << (fd % 8))) ev |= 0x0001;   /* POLLIN */
        if (kset[1][fd / 8] & (1 << (fd % 8))) ev |= 0x0004;   /* POLLOUT */
        if (kset[2][fd / 8] & (1 << (fd % 8))) ev |= 0x0002;   /* POLLPRI */
        if (!ev) continue;
        if (!fd_table[fd]) { kfree(kfds); return (uint64_t)-9; }                 /* -EBADF */
        kfds[n].fd = fd; kfds[n].events = ev; kfds[n].revents = 0;
        n++;
    }
    int64_t timeout_ms = -1;
    if (a5) {
        int64_t tv[2];
        if (copy_from_user(tv, (const void *)a5, sizeof(tv)) != 0) { kfree(kfds); return (uint64_t)-14; }
        if (tv[0] < 0 || tv[1] < 0) { kfree(kfds); return (uint64_t)-22; }
        timeout_ms = num == 23 ? tv[0] * 1000 + (tv[1] + 999) / 1000
                               : tv[0] * 1000 + (tv[1] + 999999) / 1000000;
    }
    int64_t me = 0;
    if (num == 270 && regs->r9) {
        struct { uint64_t ss, len; } sm;
        if (copy_from_user(&sm, (const void *)regs->r9, sizeof(sm)) != 0) { kfree(kfds); return (uint64_t)-14; }
        if (sm.ss) {
            me = wait_mask_begin(sm.ss, sm.len);
            if (me < 0) { kfree(kfds); return (uint64_t)me; }
        }
    }
    int ready = do_poll(fd_table, kfds, (uint64_t)n, timeout_ms);
    if (me) wait_mask_end(ready);
    if (ready < 0) { kfree(kfds); return (uint64_t)(int64_t)ready; }
    memset(kset, 0, sizeof(kset));
    int bits = 0;
    for (int i = 0; i < n; i++) {
        int fd = kfds[i].fd;
        short rv = kfds[i].revents;
        if ((kfds[i].events & 0x0001) && (rv & (0x0001 | 0x0010 | 0x0008))) { kset[0][fd / 8] |= (uint8_t)(1 << (fd % 8)); bits++; }
        if ((kfds[i].events & 0x0004) && (rv & (0x0004 | 0x0008))) { kset[1][fd / 8] |= (uint8_t)(1 << (fd % 8)); bits++; }
        if ((kfds[i].events & 0x0002) && (rv & 0x0002)) { kset[2][fd / 8] |= (uint8_t)(1 << (fd % 8)); bits++; }
    }
    for (int k = 0; k < 3; k++)
        if (uset[k] && nbytes && copy_to_user((void *)uset[k], kset[k], nbytes) != 0) { kfree(kfds); return (uint64_t)-14; }
    { kfree(kfds); return (uint64_t)bits; }
}

static uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, SyscallRegs *regs) {
    g_last_syscall = num;
    /* the one the program made, not a part of it: a restart makes it again */
    if (sched_current()->in_syscall <= 1) sched_current()->last_syscall = num;
    /* Per-process fd namespace -- shadows the identifiers every case below
       already uses, so this is the only change needed to make fd_table/
       fd_flags/fd_oflags per-process instead of one shared global table. */
    Process *proc = sched_current()->proc;
    VfsFile  **fd_table  = proc->fd_table;
    uint32_t  *fd_flags  = proc->fd_flags;
    uint32_t  *fd_oflags = proc->fd_oflags;

    /* Per-syscall serial trace, OFF by default: every byte written to the
       UART is a VM exit, and the compositor/clients make thousands of
       syscalls a second (nanosleep, clock_gettime, poll, fb_flush) -- the
       trace alone was eating a large share of every frame. Flip
       g_syscall_trace for debugging. */
    if (g_syscall_trace && num != 0 && num != 1 && num != 20) {
        serial_write_string("Syscall ID: ");
        char buf[32];
        extern void uint_to_hex(uint64_t val, char *buf);
        uint_to_hex(num, buf);
        serial_write_string(buf);
        serial_write_string("\r\n");
    }
    switch (num) {
        case 0: // SYS_read (Linux standard)
            /* Only take the raw-keyboard/serial shortcut when fd 0 hasn't
               been redirected to something real (a pipe, a PTY slave,
               etc. via dup2()) -- otherwise a program with its stdin
               remapped (e.g. nano running inside a PTY, Phase 18) would
               have its reads silently hijacked back to the console
               instead of reaching whatever it was actually redirected
               to. */
            /* Every branch below this point writes at most a3 bytes into
               a2 (the raw keyboard/serial shortcut, the VENDOR/DEVICE
               mocks, pipe_read/tcp_recv/udp_socket_recvfrom/pty_ring_read,
               and the vfs_read() fallback) -- one guard up front covers
               all of them instead of validating only the first path taken.
               Real read(fd, NULL, n>0) is -EFAULT, not the old silent
               "return 0". */
            {   /* a pipe or an eventfd: outside the big lock */
                int64_t pr;
                if (pipe_fast(false, a1, a2, a3, &pr)) return (uint64_t)pr;
                if (usock_fast(0, a1, a2, a3, 0, 0, regs, &pr)) return (uint64_t)pr;
                if (timer_read_fast(a1, a2, a3, &pr)) return (uint64_t)pr;
                if (file_fast(false, a1, a2, a3, AT_POS, &pr)) return (uint64_t)pr;
                if (random_fast(a1, a2, a3, &pr)) return (uint64_t)pr;
                bkl_lock();
                sched_current()->prof_sub = rw_kind(proc, a1);
            }
            if (a3 != 0 && !user_prepare_write(a2, a3)) {
                return (uint64_t)-14; /* -EFAULT */
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SIGNALFD_FD) {
                /* one struct signalfd_siginfo (128 bytes) per signal taken */
                if (a3 < 128) return (uint64_t)-22;
                const uint64_t smask = sigfd_mask(fd_file(fd_table, a1));   /* not the file: it may be closed meanwhile */
                for (;;) {
                    uint64_t seq = waitqueue_seq(), done = 0;
                    SigInfoK in;
                    int sig;
                    while (done + 128 <= a3 && (sig = signal_take(smask, &in)) != 0) {
                        int32_t si[32], ss[32];
                        signal_fill_info(si, sig, &in);
                        memset(ss, 0, sizeof ss);
                        ss[0] = sig;                                  /* ssi_signo */
                        ss[2] = si[2];                                /* ssi_code */
                        ss[3] = si[4]; ss[4] = si[5];                 /* ssi_pid, ssi_uid */
                        if (sig == 17) ss[10] = si[6];                /* ssi_status */
                        else { ss[11] = si[6]; memcpy(&ss[12], &si[6], 8); }   /* ssi_int, ssi_ptr */
                        if (copy_to_user((void *)(a2 + done), ss, 128) != 0) return done ? done : (uint64_t)-14;
                        done += 128;
                    }
                    if (done) return done;
                    if (fd_oflags[a1] & LINUX_O_NONBLOCK) return (uint64_t)-11;   /* -EAGAIN */
                    if (sched_dying() || sleep_interrupted()) return (uint64_t)-LNX_EINTR;
                    waitqueue_wait_ms_seq(&g_poll_any_wq, timer_get_ms() + 50, seq);
                }
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == PROCNS_FD) {
                char kb[64];
                int64_t n = sandbox_proc_read((int)fd_file(fd_table, a1)->current_cluster,
                                              fd_file(fd_table, a1)->dir_entry_sector, kb, sizeof(kb));
                VfsFile *pf = fd_file(fd_table, a1);
                if (n < 0) return (uint64_t)n;
                if (pf->offset >= (uint64_t)n) return 0;
                uint64_t c = (uint64_t)n - pf->offset;
                if (c > a3) c = a3;
                if (copy_to_user((void *)a2, kb + pf->offset, c) != 0) return (uint64_t)-14;
                pf->offset += (uint32_t)c;
                return c;
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && IS_DRM_DEV(fd_file(fd_table, a1)->node.first_cluster)) {
                return (uint64_t)drm_read(fd_file(fd_table, a1)->current_cluster, a2, a3,
                                          (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
            }
            if ((a1 == 0 && std_console(proc, 0)) ||
                (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == DEV_TTY))
                return (uint64_t)console_read(a2, a3, (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0, a1 == 0);
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                return (uint64_t)-1;
            }
            if (is_kobj_fd(fd_file(fd_table, a1))) {
                UIoVecW v = { (uint8_t *)a2, a3 };
                return (uint64_t)kobj_readv(fd_file(fd_table, a1), fd_oflags[a1], &v, 1);
            }
            /* (the DRM device's PCI vendor/device: read by the VFS --
               drivers/fs/ext2.c sysfs_drm_attr -- virtio-gpu's or the Intel
               GPU's, whichever is there; they used to be fixed virtio strings
               here) */
            if (fd_file(fd_table, a1)->node.first_cluster == 0xFFFFFFFA || fd_file(fd_table, a1)->node.first_cluster == 0xFFFFFFFC) {
                uint32_t pipe_idx = fd_file(fd_table, a1)->current_cluster;
                if (pipe_idx < MAX_PIPES && g_pipes[pipe_idx] != NULL) {
                    /* O_NONBLOCK: an empty pipe is -EAGAIN, not a sleep.
                       Poll-driven loops (the Zerp compositor drains every
                       client's pipe each frame) depend on this -- without
                       it one quiet client parked the whole compositor. */
                    KPipe *kp = g_pipes[pipe_idx];
                    return (uint64_t)kpipe_io(kp, fd_file(fd_table, a1)->node.first_cluster, false, a2, a3,
                                              (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
                }
                return (uint64_t)-1;
            }
            if (is_inet_fd(fd_file(fd_table, a1)))
                return (uint64_t)inet_recv(fd_file(fd_table, a1), fd_oflags[a1], a2, a3, 0, NULL, NULL, NULL);
            if (fd_file(fd_table, a1)->node.first_cluster == PTY_FD_MASTER || fd_file(fd_table, a1)->node.first_cluster == PTY_FD_SLAVE) {
                return (uint64_t)pty_read((int)fd_file(fd_table, a1)->current_cluster,
                                          fd_file(fd_table, a1)->node.first_cluster == PTY_FD_MASTER,
                                          (void *)a2, (uint32_t)a3, (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
            }
            if (fd_file(fd_table, a1)->node.first_cluster < 0xFFFFFF00u)   /* an ext2 file */
                return (uint64_t)file_rw(fd_file(fd_table, a1), false, a2, a3);
            return vfs_read(fd_file(fd_table, a1), (void *)a2, (uint32_t)a3);
            
        case 1: // SYS_write (Linux standard)
            /* Same fix as SYS_read above: only take the raw
               console/serial shortcut when fd 1/2 hasn't been
               redirected to something real via dup2(). */
            /* Mirrors SYS_read's guard above: every branch below reads at
               most a3 bytes FROM a2 (console/serial, pipe_write/tcp_send/
               udp_socket_sendto/pty_ring_write, vfs_write() fallback). */
            {   /* a pipe or an eventfd, a Unix socket, the console: outside the big lock */
                int64_t pr;
                if (console_fast(a1, a2, a3, &pr)) return (uint64_t)pr;
                if (null_fast(a1, a3, &pr)) return (uint64_t)pr;
                if (pipe_fast(true, a1, a2, a3, &pr)) return (uint64_t)pr;
                if (usock_fast(1, a1, a2, a3, 0, 0, regs, &pr)) return (uint64_t)pr;
                if (dsp_fast(true, a1, a2, a3, &pr)) return (uint64_t)pr;
                if (file_fast(true, a1, a2, a3, AT_POS, &pr)) return (uint64_t)pr;
                bkl_lock();
                sched_current()->prof_sub = rw_kind(proc, a1);
            }
            if (a3 != 0 && !user_check_read(a2, a3)) {
                return (uint64_t)-14; /* -EFAULT */
            }
            if ((a1 == 1 || a1 == 2) && std_console(proc, a1)) { // stdout/stderr
                if (a3 == 0 || !a2) return 0;
                extern bool g_quiet_console;
                const char *cbuf = (const char *)a2;
                for (uint64_t i = 0; i < a3; i++) {
                    char ch = cbuf[i];
                    if (g_boot_info && !g_quiet_console) {
                        console_print_char(g_boot_info, ch, 0x00FFFFFF, term_bg_color);
                    }
                    char single[2] = {ch, '\0'};
                    extern void serial_write_string(const char *str);
                    serial_write_string(single);
                }
                return a3;
            }
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                return (uint64_t)-1;
            }
            if (is_kobj_fd(fd_file(fd_table, a1))) {
                UIoVecR v = { (const uint8_t *)a2, a3 };
                return (uint64_t)kobj_writev(fd_file(fd_table, a1), fd_oflags[a1], &v, 1);
            }
            if (fd_file(fd_table, a1)->node.first_cluster == PROCNS_FD) {
                if ((fd_oflags[a1] & 3) == LINUX_O_RDONLY) return (uint64_t)-9;
                char kb[64];
                if (a3 >= sizeof(kb)) return (uint64_t)-22;
                if (copy_from_user(kb, (const void *)a2, a3) != 0) return (uint64_t)-14;
                return (uint64_t)sandbox_proc_write((int)fd_file(fd_table, a1)->current_cluster,
                                                    fd_file(fd_table, a1)->dir_entry_sector, kb, (uint32_t)a3);
            }
            if (fd_file(fd_table, a1)->node.first_cluster == 0xFFFFFFFB || fd_file(fd_table, a1)->node.first_cluster == 0xFFFFFFFC) {
                uint32_t pipe_idx = fd_file(fd_table, a1)->current_cluster;
                if (pipe_idx < MAX_PIPES && g_pipes[pipe_idx] != NULL) {
                    /* Non-blocking + atomic (POSIX PIPE_BUF): a small message either
                       fits whole or fails, never a torn half-message; a larger
                       one writes what fits, or fails only if nothing does.
                       Check and write can't be separated: syscalls run with
                       IF=0 (SFMASK) and pipe_write() only sleeps when it
                       can't proceed, which these checks rule out. */
                    KPipe *kp = g_pipes[pipe_idx];
                    return (uint64_t)kpipe_io(kp, fd_file(fd_table, a1)->node.first_cluster, true, a2, a3,
                                              (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
                }
                return (uint64_t)-1;
            }
            if (is_inet_fd(fd_file(fd_table, a1)))
                return (uint64_t)inet_send(fd_file(fd_table, a1), fd_oflags[a1], a2, a3, 0, 0, 0);
            if (fd_file(fd_table, a1)->node.first_cluster == PTY_FD_MASTER || fd_file(fd_table, a1)->node.first_cluster == PTY_FD_SLAVE) {
                return (uint64_t)pty_write((int)fd_file(fd_table, a1)->current_cluster,
                                           fd_file(fd_table, a1)->node.first_cluster == PTY_FD_MASTER,
                                           (const void *)a2, (uint32_t)a3, (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
            }
            if (fd_file(fd_table, a1)->node.first_cluster < 0xFFFFFF00u)   /* an ext2 file */
                return (uint64_t)file_rw(fd_file(fd_table, a1), true, a2, a3);
            return vfs_write(fd_file(fd_table, a1), (const void *)a2, (uint32_t)a3);

        case 20: // SYS_writev (Linux standard)
            {
                int64_t fr;
                if (file_fast_v(true, a1, a2, a3, &fr)) return (uint64_t)fr;
                bkl_lock();
                /* up to Linux's 1024 entries: sixty-four at a time */
                if ((int)a3 > IOV_MAX_LOCAL && (int)a3 <= 1024) {
                    uint64_t total = 0;
                    for (int at = 0; at < (int)a3; at += IOV_MAX_LOCAL) {
                        int n = (int)a3 - at < IOV_MAX_LOCAL ? (int)a3 - at : IOV_MAX_LOCAL;
                        struct { uint64_t base, len; } part[IOV_MAX_LOCAL];
                        uint64_t want = 0;
                        if (copy_from_user(part, (const void *)(a2 + (uint64_t)at * 16), (uint64_t)n * 16) != 0)
                            return total ? total : (uint64_t)-14;
                        for (int i = 0; i < n; i++) want += part[i].len;
                        int64_t r = (int64_t)syscall_dispatcher(20, a1, a2 + (uint64_t)at * 16, (uint64_t)n, 0, 0, regs);
                        if (r < 0) return total ? total : (uint64_t)r;
                        total += (uint64_t)r;
                        if ((uint64_t)r < want) break;
                    }
                    return total;
                }
                struct iovec { void *iov_base; size_t iov_len; };
                int iovcnt = (int)a3;
                if (iovcnt < 0 || iovcnt > IOV_MAX_LOCAL) return (uint64_t)-22; /* -EINVAL */

                /* The iovec ARRAY itself is just as much user-controlled
                   memory as the buffers it points to -- copy it into a
                   bounded kernel buffer before trusting any entry in it. */
                struct iovec kiov[IOV_MAX_LOCAL];
                if (iovcnt > 0 && copy_from_user(kiov, (const void *)a2, (uint64_t)iovcnt * sizeof(struct iovec)) != 0) {
                    return (uint64_t)-14; /* -EFAULT */
                }
                /* Validate every buffer up front -- never validate only the
                   first one -- so a bad entry fails cleanly before an
                   earlier, valid entry has already been written out. */
                for (int i = 0; i < iovcnt; i++) {
                    if (kiov[i].iov_base && kiov[i].iov_len > 0 &&
                        !user_check_read((uint64_t)(uintptr_t)kiov[i].iov_base, kiov[i].iov_len)) {
                        return (uint64_t)-14; /* -EFAULT */
                    }
                }

                size_t total_written = 0;

                if ((a1 == 1 || a1 == 2) && std_console(proc, a1)) { // stdout/stderr, not redirected
                    extern bool g_quiet_console;
                    for (int i = 0; i < iovcnt; i++) {
                        if (kiov[i].iov_base && kiov[i].iov_len > 0) {
                            const char *cbuf = (const char *)kiov[i].iov_base;
                            for (size_t j = 0; j < kiov[i].iov_len; j++) {
                                char ch = cbuf[j];
                                if (g_boot_info && !g_quiet_console) {
                                    console_print_char(g_boot_info, ch, 0x00FFFFFF, term_bg_color);
                                }
                                char single[2] = {ch, '\0'};
                                extern void serial_write_string(const char *str);
                                serial_write_string(single);
                            }
                            total_written += kiov[i].iov_len;
                        }
                    }
                    return total_written;
                }

                if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                    return (uint64_t)-1;
                }
                if (is_kobj_fd(fd_file(fd_table, a1))) {
                    UIoVecR v[IOV_MAX_LOCAL];
                    for (int i = 0; i < iovcnt; i++) {
                        v[i].base = (const uint8_t *)kiov[i].iov_base;
                        v[i].len = kiov[i].iov_base ? kiov[i].iov_len : 0;
                    }
                    return (uint64_t)kobj_writev(fd_file(fd_table, a1), fd_oflags[a1], v, iovcnt);
                }
                /* Everything else: one write() per entry, so pipes/PTYs/TCP
                   get their own paths instead of vfs_write(). */
                for (int i = 0; i < iovcnt; i++) {
                    if (kiov[i].iov_base && kiov[i].iov_len > 0) {
                        int64_t written = (int64_t)syscall_dispatcher(1, a1, (uint64_t)(uintptr_t)kiov[i].iov_base,
                                                                      kiov[i].iov_len, 0, 0, regs);
                        if (written < 0) return total_written ? total_written : (uint64_t)written;
                        total_written += (size_t)written;
                        if ((size_t)written < kiov[i].iov_len) break;
                    }
                }
                return total_written;
            }

        case 2: // SYS_open (Linux standard)
            return syscall_dispatcher(257, (uint64_t)(int64_t)AT_FDCWD_, a1, a2, a3, 0, regs);

        case 3: // SYS_close (Linux standard)
            if (std_console(proc, a1)) { __atomic_fetch_or(&proc->std_closed, (uint8_t)(1u << a1), __ATOMIC_RELAXED); return 0; }
            /* Per-type cleanup lives in kfile_close() (shared with process
               teardown and dropped SCM_RIGHTS fds). */
            {
                VfsFile *f = fd_take(proc, a1);
                if (!f) return (uint64_t)-9; /* -EBADF */
                kfile_close(f);
            }
            return 0;

        case 436: // SYS_close_range(first, last, flags): glib closes a child's fds with it
            {
                /* (first, last, flags: unsigned ints -- the low 32 bits, as Linux) */
                a1 &= 0xFFFFFFFFull; a2 &= 0xFFFFFFFFull; a3 &= 0xFFFFFFFFull;
                if (a1 > a2) return (uint64_t)-22;                      /* -EINVAL */
                if (a3 & ~(uint64_t)(2 | 4)) return (uint64_t)-22;      /* only UNSHARE (no-op), CLOEXEC */
                uint64_t last = a2 < MAX_OPEN_FILES - 1 ? a2 : MAX_OPEN_FILES - 1;
                for (uint64_t fd = a1; fd <= last && fd < MAX_OPEN_FILES; fd++) {
                    if (!(a3 & 4) && fd <= 2) __atomic_fetch_or(&proc->std_closed, (uint8_t)(1u << fd), __ATOMIC_RELAXED);
                    if (!fd_table[fd]) continue;
                    if (a3 & 4) { fd_flags[fd] |= FD_CLOEXEC; continue; }  /* CLOSE_RANGE_CLOEXEC */
                    VfsFile *f = fd_take(proc, fd);
                    if (!f) continue;
                    kfile_close(f);
                }
                return 0;
            }

        case 32: // SYS_dup(oldfd)
            {
                int oldfd = (int)a1;
                std_materialize(proc, a1);
                int64_t de;                 // deep copy of the wrapper, never the pointer shared
                VfsFile *copy = oldfd < 0 ? NULL : fd_dup(proc, a1, &de);
                if (!copy) return oldfd < 0 ? (uint64_t)-9 : (uint64_t)de; // EBADF, ENOMEM
                int newfd = fd_put(fd_table, -1, copy);
                if (newfd < 0) { kfile_close(copy); return (uint64_t)-24; } // EMFILE
                fd_flags[newfd] = 0; // dup'd fds are never CLOEXEC by default (POSIX)
                fd_oflags[newfd] = fd_oflags[oldfd];
                return newfd;
            }

        case 33: // SYS_dup2(oldfd, newfd) -- Phase 18. Standard idiom used
                  // by zerp_term.c's fork()+dup2()+execve() PTY spawn: the
                  // child remaps the PTY slave fd onto 0/1/2 before
                  // exec'ing nano.
        case 292: // SYS_dup3(oldfd, newfd, flags) -- same, plus O_CLOEXEC,
                   // and oldfd == newfd is -EINVAL instead of a no-op.
            {
                int oldfd = (int)a1;
                int newfd = (int)a2;
                uint32_t dflags = (num == 292) ? (uint32_t)a3 : 0;
                std_materialize(proc, a1);
                if (num == 292 && (dflags & ~02000000u)) return (uint64_t)-22; // EINVAL
                if (oldfd < 0 || oldfd >= MAX_OPEN_FILES || fd_table[oldfd] == NULL) return (uint64_t)-9; // EBADF
                if (newfd < 0 || newfd >= MAX_OPEN_FILES) return (uint64_t)-9; // EBADF
                if (oldfd == newfd) return (num == 292) ? (uint64_t)-22 : (uint64_t)newfd;
                int64_t de;
                VfsFile *copy = fd_dup(proc, (uint64_t)oldfd, &de);
                if (!copy) return (uint64_t)de; // ENOMEM
                /* The old file leaves the number and the new one takes it in
                   one step, as on Linux: closing it first may sleep, and
                   another thread's open() then got this number. */
                uint64_t tf = spin_lock_irqsave(&g_fdtab_lock);
                VfsFile *old = fd_table[newfd];
                if (newfd <= 2) proc->std_closed |= (uint8_t)(1u << newfd);
                fd_oflags[newfd] = fd_oflags[oldfd];
                fd_flags[newfd] = (dflags & 02000000u) ? FD_CLOEXEC : 0;
                fd_table[newfd] = copy;
                if (old) epoll_forget(fd_table, old);
                spin_unlock_irqrestore(&g_fdtab_lock, tf);
                if (old) kfile_close(old);
                return newfd;
            }

        case 8: // SYS_lseek (Linux standard)
            if (!disk_file(a1)) bkl_lock();
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                return (uint64_t)-9; /* -EBADF */
            }
            {
                uint32_t sfc = fd_file(fd_table, a1)->node.first_cluster;
                if (sfc == USOCK_FD || sfc == TIMERFD_FD || sfc == INOTIFY_FD || sfc == 0xFFFFFFFA || sfc == 0xFFFFFFFB ||
                    sfc == 0xFFFFFFFC || sfc == SOCK_FD_TCP || sfc == SOCK_FD_UDP ||
                    sfc == PTY_FD_MASTER || sfc == PTY_FD_SLAVE) return (uint64_t)-29; /* -ESPIPE */
                if (sfc == DEV_NULL || sfc == 0xFFFFFFED || sfc == DEV_URANDOM) return 0;
            }
            if (fd_file(fd_table, a1)->node.first_cluster == MEMFD_FD) {
                int64_t base = (a3 == 0) ? 0 : (a3 == 1) ? (int64_t)fd_file(fd_table, a1)->offset
                             : (a3 == 2) ? (int64_t)memfd_size((int)fd_file(fd_table, a1)->current_cluster) : -1;
                if (base < 0) return (uint64_t)-22; /* -EINVAL (SEEK_DATA/HOLE unsupported) */
                int64_t pos = base + (int64_t)a2;
                if (pos < 0) return (uint64_t)-22;
                fd_file(fd_table, a1)->offset = (uint64_t)pos;
                return (uint64_t)pos;
            }
            {
                /* the new offset is the result (vfs_seek says only ok or
                   not): programs check lseek(fd, off, SEEK_SET) == off */
                VfsFile *f = disk_file(a1) ? disk_file(a1) : fd_file(fd_table, a1);
                __attribute__((cleanup(kmutex_unlock_at))) KMutex *fm = vfs_pos_mutex(f);
                kmutex_lock(fm);
                pos_load(f);
                int64_t size = a3 >= 2 ? file_size_now(f) : 0, cur = (int64_t)f->offset, off = (int64_t)a2, pos;
                switch (a3) {
                    case 0: pos = off; break;                       /* SEEK_SET */
                    case 1: pos = cur + off; break;                 /* SEEK_CUR */
                    case 2: pos = size + off; break;                /* SEEK_END */
                    case 3: if (off < 0 || off >= size) return (uint64_t)-6;  /* SEEK_DATA: -ENXIO past the end */
                            pos = off; break;                       /* no holes: data is everywhere */
                    case 4: if (off < 0 || off >= size) return (uint64_t)-6;  /* SEEK_HOLE */
                            pos = size; break;
                    default: return (uint64_t)-22;                  /* -EINVAL */
                }
                if (pos < 0 || pos > (int64_t)VFS_MAX_FILE) return (uint64_t)-22;
                f->offset = (uint64_t)pos;
                pos_store(f);
                return (uint64_t)pos;
            }

        case 9: // SYS_mmap (Linux standard)
            if (a2 == 0) return 0;
            {
                uint64_t addr = a1;
                uint64_t len = a2;
                uint64_t prot = a3;
                uint64_t flags = a4;
                int fd = (int)a5;
                uint64_t offset = regs->r9;

                if (len > USER_MAP_LEN_MAX || (len > USER_MAP_RW_MAX && (prot & 0x2) && !(flags & 0x4000)))
                    return (uint64_t)-12; /* -ENOMEM */
                uint64_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
                uint64_t size_aligned = pages * PAGE_SIZE;

                /* MAP_FIXED: only where the process may map at all (not
                   over kernel memory). Without MAP_FIXED
                   the address is a hint the paths below ignore. */
                if ((flags & 0x10) && (!user_map_range_ok(addr, size_aligned) ||
                    range_has_kernel_pages(vmm_get_current_pml4(), addr, addr + size_aligned)))
                    return (uint64_t)-22; /* -EINVAL */

                /* An address without MAP_FIXED: taken when that range is
                   free, as Linux does; MAP_FIXED_NOREPLACE (0x100000) fails
                   with EEXIST when it is not. Wine lays out a Windows
                   address space this way (its reserved areas, the shared
                   user data at 0x7ffe0000) -- ignored, it said "failed to
                   map the shared user data". Not inside the mmap slots
                   (0x60.. - 0x67..): their bump pointers would later hand
                   the same range out again. */
                if (!(flags & 0x10) && addr) {
                    uint64_t ha = addr & ~(uint64_t)(PAGE_SIZE - 1);
                    bool free_ = user_map_range_ok(ha, size_aligned) &&
                                 !(ha < 0x670000000000ULL && ha + size_aligned > 0x600000000000ULL) &&
                                 mmap_range_free(sched_current()->proc, vmm_get_current_pml4(), ha, ha + size_aligned);
                    if (free_) { flags |= 0x10; addr = ha; }
                    else if (flags & 0x100000) return (uint64_t)-17;   /* -EEXIST */
                }

                /* Same W^X policy as mprotect()/the ELF loader (kernel/elf.c):
                   reject outright rather than silently granting a mapping
                   that's both writable and executable -- except anonymous
                   memory of a process that opted in for a JIT (allow_wx). */
                if ((prot & 0x2) && (prot & 0x4) && !sched_current()->proc->wx_any &&
                    !(sched_current()->proc->allow_wx && (flags & 0x20))) {
                    return (uint64_t)-13; /* -EACCES (it was -1: EPERM) */
                }

                /* a file's mapping without the file: an error (it was
                   memory full of zeros -- a program then runs on wrong data) */
                if (!(flags & 0x20) && fd_file(fd_table, a5) == NULL) return (uint64_t)-9;   /* -EBADF */

                // Check if mapping the framebuffer character device /dev/fb0
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL && fd_file(fd_table, a5)->node.first_cluster == 0xFFFFFFF0) {
                    if (!g_boot_info) return 0;
                    extern uint64_t fb_active_phys_addr(void);
                    uint64_t fb_phys = fb_active_phys_addr();
                    /* The framebuffer and not one page more: the length
                       used to be taken as given, so mmap(fb0, 1 GB) mapped
                       whatever physical memory follows it -- the kernel's
                       included -- writable into the process. */
                    uint64_t fb_bytes = (uint64_t)g_boot_info->fb_pitch * g_boot_info->fb_height;
                    uint64_t fb_pages = (fb_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
                    if (offset != 0 || pages > fb_pages) return (uint64_t)-22; /* -EINVAL */

                    uint64_t virt_addr = addr;
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_FB, size_aligned);
                        if (!virt_addr) return (uint64_t)-12;
                    }
                    PageTable *pml4 = vmm_get_current_pml4();
                    /* Cache type depends on what fb_phys actually is:
                       - virtio-gpu: the compositor back-buffer in ordinary
                         RAM, read by the host via DMA (coherent) -> plain
                         write-back, the fastest thing there is for both
                         reads and writes.
                       - GOP: real video memory -> Write-Combining, which is
                         PAT index 4 = the PAT bit ALONE (vmm_init() programs
                         PAT4=WC). The old PAT|PWT selected index 5, which
                         is still the power-on default Write-Through: every
                         single pixel store went straight to memory. */
                    extern bool virtio_gpu_is_active(void);
                    uint64_t cache_flags = virtio_gpu_is_active() ? 0 : PAGE_PAT;
                    for (uint64_t i = 0; i < pages; i++) {
                        vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, fb_phys + i * PAGE_SIZE,
                                     PAGE_WRITE | PAGE_USER | cache_flags | PAGE_NX | PAGE_SHARED_MAP);
                    }

                    return virt_addr;
                }

                /* /dev/wynhw (kernel/hwdev.c): a BAR or a DMA buffer by its
                   physical address -- root's, outside any sandbox */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                    fd_file(fd_table, a5)->node.first_cluster == DEV_HW) {
                    extern int hwdev_mmap_check(uint64_t phys, uint64_t len, uint64_t *cache);
                    if (!sandbox_capable_host(sched_current()->proc, 17 /* CAP_SYS_RAWIO */)) return (uint64_t)-1;
                    uint64_t cache = 0;
                    int r = hwdev_mmap_check(offset, size_aligned, &cache);
                    if (r) return (uint64_t)(int64_t)r;
                    uint64_t virt_addr = addr & ~(uint64_t)(PAGE_SIZE - 1);
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_DMABUF, size_aligned);
                        if (!virt_addr) return (uint64_t)-12;
                    }
                    PageTable *pml4 = vmm_get_current_pml4();
                    for (uint64_t i = 0; i < pages; i++) {
                        user_unmap_page(pml4, virt_addr + i * PAGE_SIZE);
                        vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, offset + i * PAGE_SIZE,
                                     PAGE_USER | PAGE_WRITE | PAGE_NX | PAGE_SHARED_MAP | cache);
                    }
                    return virt_addr;
                }

                // dma-buf (PRIME fd): the same BO pages, from offset 0
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                    fd_file(fd_table, a5)->node.first_cluster == DRM_PRIME_FD) {
                    uint64_t bo_phys = sched_current()->mmap_phys;   /* gpu_pin() */
                    if (!bo_phys)
                        return (uint64_t)-22; /* -EINVAL */
                    uint64_t virt_addr = addr & ~(uint64_t)(PAGE_SIZE - 1);
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_DMABUF, size_aligned);
                        if (!virt_addr) return (uint64_t)-12;
                    }
                    /* PAGE_SHARED_REF: the mapping holds its own reference
                       on every frame (dropped by munmap/teardown), so
                       closing the BO while it is still mapped can no
                       longer hand the frames out again under the mapping */
                    uint64_t pflags = PAGE_USER | PAGE_NX | PAGE_SHARED_MAP | PAGE_SHARED_REF | ((prot & 0x2) ? PAGE_WRITE : 0);
                    PageTable *pml4 = vmm_get_current_pml4();
                    for (uint64_t i = 0; i < pages; i++) {
                        user_unmap_page(pml4, virt_addr + i * PAGE_SIZE);
                        vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, bo_phys + i * PAGE_SIZE, pflags);
                    }
                    sched_current()->mmap_phys = 0;      /* the references are the mapping's */
                    return virt_addr;
                }

                // DRM buffer object (VIRTGPU_MAP offset): the BO owns the pages
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                    IS_DRM_DEV(fd_file(fd_table, a5)->node.first_cluster)) {
                    uint64_t bo_phys = sched_current()->mmap_phys;   /* gpu_pin() */
                    if (!bo_phys)
                        return (uint64_t)-22; /* -EINVAL */
                    uint64_t virt_addr = addr & ~(uint64_t)(PAGE_SIZE - 1);
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_DRM, size_aligned);
                        if (!virt_addr) return (uint64_t)-12;
                    }
                    /* PAGE_SHARED_REF: the mapping holds its own reference
                       on every frame (dropped by munmap/teardown), so
                       closing the BO while it is still mapped can no
                       longer hand the frames out again under the mapping */
                    uint64_t pflags = PAGE_USER | PAGE_NX | PAGE_SHARED_MAP | PAGE_SHARED_REF | ((prot & 0x2) ? PAGE_WRITE : 0);
                    PageTable *pml4 = vmm_get_current_pml4();
                    for (uint64_t i = 0; i < pages; i++) {
                        user_unmap_page(pml4, virt_addr + i * PAGE_SIZE);
                        vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, bo_phys + i * PAGE_SIZE, pflags);
                    }
                    sched_current()->mmap_phys = 0;      /* the references are the mapping's */
                    return virt_addr;
                }

                // Check if mapping a SHM segment (SYS_shm_create, case 407)
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL && fd_file(fd_table, a5)->node.first_cluster == 0xFFFFFFFD) {
                    int seg_idx = (int)fd_file(fd_table, a5)->current_cluster;
                    if (seg_idx < 0 || seg_idx >= MAX_SHM_SEGMENTS || g_shm_segments[seg_idx].phys_addr == 0) {
                        return (uint64_t)-1;
                    }
                    ShmSegment *seg = &g_shm_segments[seg_idx];
                    uint32_t shm_pages = seg->size / PAGE_SIZE;
                    /* the whole segment gets mapped, whatever len said */
                    if ((flags & 0x10) && (!user_map_range_ok(addr, (uint64_t)shm_pages * PAGE_SIZE) ||
                        range_has_kernel_pages(vmm_get_current_pml4(), addr, addr + (uint64_t)shm_pages * PAGE_SIZE)))
                        return (uint64_t)-22; /* -EINVAL */

                    uint64_t virt_addr = addr;
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_SHM, (uint64_t)shm_pages * PAGE_SIZE);
                        if (!virt_addr) return (uint64_t)-12;
                    }
                    PageTable *pml4 = vmm_get_current_pml4();
                    for (uint32_t i = 0; i < shm_pages; i++) {
                        vmm_map_page(pml4, virt_addr + (uint64_t)i * PAGE_SIZE, seg->phys_addr + (uint64_t)i * PAGE_SIZE,
                                     PAGE_WRITE | PAGE_USER | PAGE_NX | PAGE_SHARED_MAP);
                    }
                    seg->refcount++;

                    return virt_addr;
                }

                /* memfd, MAP_SHARED: map the memfd's own frames, so every
                   process mapping it (fd passed over SCM_RIGHTS or
                   inherited) sees the same bytes. PAGE_SHARED_MAP marks
                   memory the process doesn't own (fork() keeps it shared;
                   munmap()/teardown don't free it). The mapping keeps the
                   frames alive with its own pmm reference per page -- a
                   process routinely mmap()s and then close()s the fd, and
                   the memfd's last close must not free mapped frames.
                   PAGE_SHARED_REF tells munmap()/teardown to drop it and
                   fork() to take one for the child. MAP_PRIVATE falls through to the
                   generic path, which copies. */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                    fd_file(fd_table, a5)->node.first_cluster == MEMFD_FD && (flags & 0x01 /* MAP_SHARED */)) {
                    int mi = (int)fd_file(fd_table, a5)->current_cluster;
                    if (offset & (PAGE_SIZE - 1)) return (uint64_t)-22; /* -EINVAL */
                    /* a read-only fd maps no writable shared view (Linux: -EACCES) --
                       Chromium's read-only shared memory relies on it */
                    if ((prot & 0x2 /* PROT_WRITE */) && (proc->fd_oflags[fd] & 3) == LINUX_O_RDONLY) return (uint64_t)-13;
                    if ((prot & 0x2) && !memfd_writable(mi)) return (uint64_t)-1;   /* -EPERM: write-sealed */
                    /* nothing mapped yet: each page comes on its first touch
                       (kernel/vma.c, VMA_MEMFD) -- they were all taken here,
                       so a big buffer cost its whole size at once */
                    VmaFile *mfile = vma_file_memfd(fd_file(fd_table, a5));
                    if (!mfile) return (uint64_t)-12;
                    PageTable *pml4 = vmm_get_current_pml4();
                    Process *mproc = sched_current()->proc;
                    uint64_t virt_addr = addr & ~(PAGE_SIZE - 1);
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_MEMFD, size_aligned);
                        if (!virt_addr) { vma_file_discard(mfile); return (uint64_t)-12; }
                    } else {
                        user_unmap_range(pml4, virt_addr, virt_addr + size_aligned);
                        vma_unmap_range(mproc, virt_addr, virt_addr + size_aligned);
                    }
                    (void)mi; (void)pages;
                    if (!vma_insert_file(mproc, virt_addr, virt_addr + size_aligned,
                                         (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC),
                                         VMA_LAZY | VMA_MEMFD, mfile, offset, size_aligned)) {
                        vma_file_discard(mfile);
                        return (uint64_t)-12;
                    }
                    return virt_addr;
                }

                /* MAP_SHARED | MAP_ANONYMOUS: shared with the children a
                   fork() makes (a parent reading counters its workers
                   write) -- it went down the private path and fork()
                   copied it. The memfd way: frames now, zeroed, marked
                   shared (fork() keeps them shared), the mapping holding
                   each one's reference (PAGE_SHARED_REF: munmap()/teardown
                   drop it). Up to 64 MB; bigger ones stay as they were. */
                if ((flags & 0x01) && (flags & 0x20) && size_aligned <= (64ull << 20)) {
                    PageTable *pml4 = vmm_get_current_pml4();
                    Process *mproc = sched_current()->proc;
                    uint64_t virt_addr = addr & ~(PAGE_SIZE - 1);
                    if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                        virt_addr = mmap_bump(MMAP_SLOT_MEMFD, size_aligned);
                        if (!virt_addr) return (uint64_t)-12;
                    } else {
                        user_unmap_range(pml4, virt_addr, virt_addr + size_aligned);
                        vma_unmap_range(mproc, virt_addr, virt_addr + size_aligned);
                    }
                    uint64_t pflags = PAGE_USER | PAGE_SHARED_MAP | PAGE_SHARED_REF;
                    if (prot & 0x2) pflags |= PAGE_WRITE;
                    if (!(prot & 0x4)) pflags |= PAGE_NX;
                    for (uint64_t i = 0; i < pages; i++) {
                        void *pg = pmm_alloc_page();
                        if (pg) memset(P2V((uint64_t)(uintptr_t)pg), 0, PAGE_SIZE);
                        if (pg && !vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, (uint64_t)(uintptr_t)pg, pflags)) { pmm_free_page(pg); pg = NULL; }
                        if (!pg) {
                            for (uint64_t j = 0; j < i; j++) user_unmap_page(pml4, virt_addr + j * PAGE_SIZE);
                            return (uint64_t)-12;
                        }
                    }
                    vma_insert(mproc, virt_addr, virt_addr + size_aligned,
                               (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC), 0);
                    return virt_addr;
                }

                // Determine virtual address
                uint64_t virt_addr = addr;
                if (!(flags & 0x10) || virt_addr == 0) { // MAP_FIXED is 0x10
                    /* Must be disjoint from the process's own stack region
                       (elf.c: stack_base = 0x600000000000, 64KB) -- this
                       bump allocator used to start at that exact same
                       address, so every non-MAP_FIXED mmap() (every shared
                       library a dynamic-linked process dlopen()s) grew
                       right on top of the live stack, silently corrupting
                       it. Matches the project's per-purpose "0x6X0..."
                       slot convention (stack=0x60.., /dev/fb0=0x61..,
                       SHM=0x62..). */
                    virt_addr = mmap_bump(MMAP_SLOT_ANON, size_aligned);
                    if (!virt_addr) return (uint64_t)-12; /* -ENOMEM */
                } else {
                    virt_addr &= ~(PAGE_SIZE - 1); // align down to page boundary
                    /* MAP_FIXED: real semantics replace whatever was mapped
                       in this range before -- drop the old VMA coverage and
                       actually unmap+free any pages currently backing it,
                       instead of silently leaking the old physical frames
                       (previously vmm_map_page() below would have just
                       overwritten the PTEs, orphaning whatever pmm_alloc'd
                       frame they used to point at). */
                    Process *mmap_proc = sched_current()->proc;
                    PageTable *cur_pml4 = vmm_get_current_pml4();
                    user_unmap_range(cur_pml4, virt_addr, virt_addr + size_aligned);
                    vma_unmap_range(mmap_proc, virt_addr, virt_addr + size_aligned);
                }

                PageTable *pml4 = vmm_get_current_pml4();

                /* Anonymous memory is demand-zero: only the range is recorded
                   here, each page gets a frame on first touch (vma_fault_in(),
                   from the page fault handler and the user-copy checks).
                   Allocating and zeroing everything up front made glibc's
                   64 MB per-thread malloc arenas and every 8 MB thread stack
                   cost real RAM, and WebKit's multi-GB reservations
                   impossible. MAP_POPULATE (0x8000) still populates now. */
                if ((flags & 0x20) && !(flags & 0x8000)) {
                    uint32_t lazy_prot = (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC);
                    if (!vma_insert(sched_current()->proc, virt_addr, virt_addr + size_aligned,
                                    lazy_prot, VMA_ANON | VMA_LAZY))
                        return (uint64_t)-12; /* -ENOMEM */
                    return virt_addr;
                }

                /* A regular file the same way: each page is read from the
                   file on first touch. Reading the whole file here, with
                   interrupts off, froze the system for up to 2.7 s every
                   time ld.so mapped a big library (Mesa, Qt) -- audio
                   skipped, the clock stopped -- and read megabytes nobody
                   would touch. Device and memfd mappings keep their own
                   paths above/below. */
                if (!(flags & 0x20) && !(flags & 0x8000) &&
                    fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                    !fd_file(fd_table, a5)->node.is_dir &&
                    fd_file(fd_table, a5)->node.first_cluster < 0xFFFFFF00u) {
                    /* MAP_SHARED: one frame per page for every shared
                       mapping, written back (kernel/vma.c); writable only
                       through a descriptor open for writing, as on Linux */
                    const bool shared = (flags & 0x01) != 0;
                    if (shared && (offset & (PAGE_SIZE - 1))) return (uint64_t)-22;                  /* -EINVAL */
                    if (shared && (prot & 0x2) && (fd_oflags[fd] & 3) != 2) return (uint64_t)-13; /* -EACCES */
                    VmaFile *vf = vma_file_new(fd_file(fd_table, a5));
                    if (vf) {   /* else: read it all below, as before */
                        uint32_t fprot = (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC);
                        if (!vma_insert_file(sched_current()->proc, virt_addr, virt_addr + size_aligned,
                                             fprot, VMA_LAZY | VMA_FILE |
                                             (shared ? VMA_SHARED : 0) |
                                             (shared && (fd_oflags[fd] & 3) == 2 ? VMA_MAYWRITE : 0),
                                             vf, offset, len)) {
                            vf->refs = 1;   /* drop it the regular way (unpins) */
                            extern void vma_file_put(VmaFile *f);
                            vma_file_put(vf);
                            return (uint64_t)-12;
                        }
                        return virt_addr;
                    }
                }

                /* Physical pages one by one. This took one physically
                   contiguous run per mapping: every 8 MB thread stack of
                   every Qt app needed 2048 adjacent free frames, and once
                   memory fragmented, mmap failed while plenty was free
                   (three Qt clients were enough to get one killed). Nothing
                   needs user memory to be contiguous -- device paths walk
                   it page by page or bounce. */
                for (uint64_t i = 0; i < pages; i++) {
                    /* (writable whatever PROT_WRITE says: its contents go in
                       through this same mapping; then downgraded) */
                    void *pg = pmm_alloc_page();
                    if (pg && !vmm_map_page(pml4, virt_addr + i * PAGE_SIZE, (uint64_t)(uintptr_t)pg, PAGE_WRITE | PAGE_USER)) { pmm_free_page(pg); pg = NULL; }
                    if (!pg) {
                        serial_write_string("SYS_mmap: out of memory\r\n");
                        for (uint64_t j = 0; j < i; j++) user_unmap_page(pml4, virt_addr + j * PAGE_SIZE);
                        return (uint64_t)-12; /* -ENOMEM */
                    }
                }

                for (uint64_t i = 0; i < pages; i++) {
                    // Clear the page
                    memset((void *)(uintptr_t)(virt_addr + i * PAGE_SIZE), 0, PAGE_SIZE);
                }

                // If not MAP_ANONYMOUS (0x20), load file contents
                if (!(flags & 0x20)) {
                    if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL &&
                        fd_file(fd_table, a5)->node.first_cluster == MEMFD_FD) {
                        /* MAP_PRIVATE memfd: a private copy of its contents */
                        memfd_pread((int)fd_file(fd_table, a5)->current_cluster, offset, (void *)(uintptr_t)virt_addr, len);
                    } else if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, a5) != NULL) {
                        (void)file_prw(fd_file(fd_table, (uint64_t)fd), false, virt_addr, len, offset);
                    }
                }

                /* Real VMA bookkeeping + real prot: register the range so
                   mprotect()/munmap()/the page fault handler's COW path
                   have something to look up, then translate prot into real
                   page-table permissions (every page above was mapped
                   PAGE_WRITE|PAGE_USER unconditionally just to let the
                   zero-fill/file-content read above work at all). The W^X
                   reject above already ruled out PROT_WRITE|PROT_EXEC
                   together, so this never grants both. */
                Process *mmap_proc2 = sched_current()->proc;
                uint32_t vma_prot = (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC);
                vma_insert(mmap_proc2, virt_addr, virt_addr + size_aligned, vma_prot,
                           (flags & 0x20) ? VMA_ANON : 0);

                {
                    uint64_t final_flags = PAGE_USER;
                    if (prot & 0x2) final_flags |= PAGE_WRITE;   // PROT_WRITE
                    if (!(prot & 0x4)) final_flags |= PAGE_NX;   // !PROT_EXEC
                    for (uint64_t i = 0; i < pages; i++) {
                        vmm_protect_page(pml4, virt_addr + i * PAGE_SIZE, final_flags);
                    }
                }

                return virt_addr;
            }

        case 22: // SYS_pipe (Linux standard)
        case 293: // SYS_pipe2 (Linux standard)
            {
                trace_str("Syscall: pipe/pipe2 called\r\n");
                int *pipefd = (int *)a1;
                if (!pipefd || !user_probe_write(a1, 2 * sizeof(int))) {
                    serial_write_string("  Error: pipefd is NULL or invalid\r\n");
                    return (uint64_t)-14; /* -EFAULT */
                }

                // Allocate a pipe structure
                KPipe *p = (KPipe *)kmalloc(sizeof(KPipe) + PIPE_CAP);
                if (!p) return (uint64_t)-12; /* -ENOMEM */
                memset(p, 0, sizeof(KPipe));
                p->is_pipe = true;
                p->buffer = (uint8_t *)(p + 1);
                p->readers = 1;
                p->writers = 1;

                // Register pipe
                int p_idx = -1;
                spin_init(&p->lock, "pipe");
                uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
                for (int i = 0; i < MAX_PIPES; i++) {
                    if (g_pipes[i] == NULL) {
                        g_pipes[i] = p;
                        p_idx = i;
                        break;
                    }
                }
                spin_unlock_irqrestore(&g_pipe_lock, pf);
                if (p_idx == -1) {
                    kfree(p);
                    return (uint64_t)-23; /* -ENFILE */
                }

                // Get two free file descriptors
                // Allocate read file structure
                VfsFile *f_read = (VfsFile *)kmalloc(sizeof(VfsFile));
                memset(f_read, 0, sizeof(VfsFile));
                str_copy(f_read->node.name, "pipe_read");
                f_read->node.is_dir = false;
                f_read->node.first_cluster = 0xFFFFFFFA; // Pipe Read signature
                f_read->current_cluster = p_idx; // Store pipe index
                // Allocate write file structure
                VfsFile *f_write = (VfsFile *)kmalloc(sizeof(VfsFile));
                memset(f_write, 0, sizeof(VfsFile));
                str_copy(f_write->node.name, "pipe_write");
                f_write->node.is_dir = false;
                f_write->node.first_cluster = 0xFFFFFFFB; // Pipe Write signature
                f_write->current_cluster = p_idx; // Store pipe index
                int fd_read = fd_put(fd_table, -1, f_read);
                int fd_write = fd_read < 0 ? -1 : fd_put(fd_table, -1, f_write);
                if (fd_write < 0) {
                    if (fd_read >= 0) f_read = fd_take(proc, (uint64_t)fd_read);
                    if (f_read) kfile_close(f_read);
                    kfile_close(f_write);                 /* (the last end: the pipe goes) */
                    return (uint64_t)-24; /* -EMFILE */
                }

                {
                    const int two[2] = { fd_read, fd_write };
                    if (copy_to_user(pipefd, two, sizeof two) != 0) {      /* (unmapped meanwhile) */
                        for (int k = 0; k < 2; k++) { VfsFile *e = fd_take(proc, (uint64_t)two[k]); if (e) kfile_close(e); }
                        return (uint64_t)-14;
                    }
                }

                /* Fresh fds: don't inherit a previous occupant's status/
                   close-on-exec flags. pipe2() flags apply to both ends. */
                {
                    uint32_t p2 = (num == 293) ? (uint32_t)a2 : 0;
                    fd_oflags[fd_read]  = LINUX_O_RDONLY | (p2 & LINUX_O_NONBLOCK);
                    fd_oflags[fd_write] = LINUX_O_WRONLY | (p2 & LINUX_O_NONBLOCK);
                    fd_flags[fd_read]  = (p2 & 02000000) ? 1 : 0; /* O_CLOEXEC -> FD_CLOEXEC */
                    fd_flags[fd_write] = (p2 & 02000000) ? 1 : 0;
                }

                trace_str("  Success: created read_fd=");
                char fdbuf[16];
                uint_to_str(fd_read, fdbuf); trace_str(fdbuf);
                trace_str(", write_fd=");
                uint_to_str(fd_write, fdbuf); trace_str(fdbuf);
                trace_str("\r\n");

                return 0; // Success
            }

        case 87:  // SYS_unlink(path)
        case 84:  // SYS_rmdir(path)
        case 263: // SYS_unlinkat(dirfd, path, flags) -- AT_REMOVEDIR 0x200
            {
                /* There were none of these: rm, file managers and every
                   temp-file cleanup got -ENOSYS. A symlink goes, not its target. */
                uint64_t up = (num == 263) ? a2 : a1;
                bool want_dir = (num == 84) || (num == 263 && (a3 & 0x200));
                PATH_BUF(path);
                int64_t pe = user_path_at(num == 263 ? (int)a1 : AT_FDCWD_, up, path);
                if (pe < 0) return (uint64_t)pe;
                if (want_dir) strip_trailing_slashes(path);
                FS_STEP();
                VfsStat ust;
                if (!vfs_lstat(path, &ust)) return (uint64_t)-2;         /* -ENOENT */
                if (ust.is_dir && !want_dir) return (uint64_t)-21;      /* -EISDIR */
                if (!ust.is_dir && want_dir) return (uint64_t)-20;      /* -ENOTDIR */
                return (uint64_t)(int64_t)vfs_delete(path);
            }

        case 82:  // SYS_rename(old, new)
        case 264: // SYS_renameat(olddirfd, old, newdirfd, new)
        case 316: // SYS_renameat2(..., flags)
            {
                uint64_t uo = (num == 82) ? a1 : a2;
                uint64_t un = (num == 82) ? a2 : a4;
                PATH_BUF(op); PATH_BUF(np);
                int64_t pe = user_path_at(num == 82 ? AT_FDCWD_ : (int)a1, uo, op);
                if (pe < 0) return (uint64_t)pe;
                pe = user_path_at(num == 82 ? AT_FDCWD_ : (int)a3, un, np);
                if (pe < 0) return (uint64_t)pe;
                VfsStat rst;
                /* (flags is an unsigned int: the register's upper half is not the
                   caller's) NOREPLACE 1, EXCHANGE 2; WHITEOUT 4 as a plain rename */
                const uint32_t rflags = (num == 316) ? (uint32_t)a5 : 0;
                if ((rflags & 3) == 3 || (rflags & ~7u)) return (uint64_t)-22;   /* -EINVAL */
                strip_trailing_slashes(op);
                FS_STEP();
                if (!vfs_lstat(op, &rst)) return (uint64_t)-2;
                if (rst.is_dir) strip_trailing_slashes(np);
                return (uint64_t)(int64_t)vfs_rename(op, np, rflags & 3);
            }

        case 258: // SYS_mkdirat(dirfd, path, mode)
            {
                PATH_BUF(path);
                int64_t pe = user_path_at((int)a1, a2, path);
                if (pe < 0) return (uint64_t)pe;
                strip_trailing_slashes(path);   /* "dir/": git's mkdir of .git/hooks/ */
                FS_STEP();
                VfsStat mst;
                if (vfs_lstat(path, &mst)) return (uint64_t)-17;         /* -EEXIST */
                if (!vfs_mkdir(path)) return (uint64_t)create_errno(path);
                vfs_chmod_new(path, ((uint32_t)a3 & 07777) & ~proc_umask(proc));   /* the mode asked, less the umask */
                return 0;
            }

        case 83: // SYS_mkdir
            return syscall_dispatcher(258, (uint64_t)(int64_t)AT_FDCWD_, a1, a2, 0, 0, regs);

        case 290: // SYS_eventfd2 (Linux standard)
            {
                trace_str("Syscall: eventfd2 called\r\n");
                int initval = (int)a1;
                // Allocate pipe for eventfd
                KPipe *p = (KPipe *)kmalloc(sizeof(KPipe));
                if (!p) return (uint64_t)-12; /* -ENOMEM */
                memset(p, 0, sizeof(KPipe));
                if ((uint32_t)a2 & ~(uint32_t)(1 | 04000 | 02000000)) {
                    kfree(p);
                    return (uint64_t)-22; /* -EINVAL: only SEMAPHORE, NONBLOCK, CLOEXEC */
                }
                p->is_eventfd = true;
                p->readers = 1;                           /* its fds (kfile_get/kfile_close) */
                p->ev_semaphore = (a2 & 1) != 0;          /* EFD_SEMAPHORE */
                p->evcount = (uint32_t)initval;

                int p_idx = -1;
                spin_init(&p->lock, "eventfd");
                uint64_t pf = spin_lock_irqsave(&g_pipe_lock);
                for (int i = 0; i < MAX_PIPES; i++) {
                    if (g_pipes[i] == NULL) {
                        g_pipes[i] = p;
                        p_idx = i;
                        break;
                    }
                }
                spin_unlock_irqrestore(&g_pipe_lock, pf);
                if (p_idx == -1) {
                    kfree(p);
                    return (uint64_t)-23; /* -ENFILE */
                }

                int fd = get_free_fd(fd_table);
                if (fd == -1) {
                    g_pipes[p_idx] = NULL;
                    kfree(p);
                    return (uint64_t)-24; /* -EMFILE */
                }
                // Allocate file descriptor supporting both read and write
                VfsFile *file = (VfsFile *)kmalloc(sizeof(VfsFile));
                memset(file, 0, sizeof(VfsFile));
                str_copy(file->node.name, "eventfd");
                file->node.is_dir = false;
                file->node.first_cluster = 0xFFFFFFFC; // Eventfd signature
                file->current_cluster = p_idx;
                if ((fd = fd_put(fd_table, fd, file)) < 0) { kfile_close(file); return (uint64_t)-24; }
                fd_oflags[fd] = LINUX_O_RDWR | ((a2 & 04000) ? LINUX_O_NONBLOCK : 0);  /* EFD_NONBLOCK */
                fd_flags[fd]  = (a2 & 02000000) ? FD_CLOEXEC : 0;                     /* EFD_CLOEXEC */

                trace_str("  Success: created eventfd fd=");
                char fdbuf[16];
                uint_to_str(fd, fdbuf); trace_str(fdbuf);
                trace_str("\r\n");
                return fd;
            }

        case 4: // SYS_stat (Linux standard)
            /* newfstatat's, as lstat: one answer for every stat. Its own
               copy knew nothing of the DRM nodes -- /dev/dri/renderD128 came
               back a regular file with rdev 0, and libdrm in Chromium and
               Electron (whose glibc calls stat, not newfstatat) found no GPU */
            return syscall_dispatcher(262, (uint64_t)(int64_t)AT_FDCWD_, a1, a2, 0, 0, regs);

        case 10: // SYS_mprotect (Linux standard)
            {
                if (a2 > USER_MAP_MAX) return (uint64_t)-22; /* -EINVAL */
                uint64_t addr = a1;
                uint64_t len = (a2 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
                if (len == 0) return 0;
                if (!user_map_range_ok(addr, len)) return (uint64_t)-22;
                uint64_t end = addr + len;
                uint64_t prot = a3;

                /* Same W^X policy as the ELF loader (kernel/elf.c): reject
                   outright rather than silently granting a page that's both
                   writable and executable -- except anonymous memory of a
                   process that opted in for a JIT (allow_wx). */
                if ((prot & 0x2) && (prot & 0x4) && !sched_current()->proc->wx_any) {
                    VMA *jv = vma_find(sched_current()->proc, addr);
                    if (!sched_current()->proc->allow_wx || !jv || !(jv->flags & VMA_ANON) ||
                        (jv->flags & VMA_FILE) || jv->end < end)
                        return (uint64_t)-13; /* -EACCES */
                }

                Process *proc = sched_current()->proc;
                /* a shared file mapping becomes writable only if the file
                   was opened for writing (its pages go back to the file) */
                if (prot & 0x2)
                    for (VMA *sv = proc->vma_list; sv; sv = sv->next)
                        if (sv->start < end && sv->end > addr &&
                            (sv->flags & VMA_SHARED) && !(sv->flags & VMA_MAYWRITE))
                            return (uint64_t)-13; /* -EACCES */
                uint32_t new_prot = (uint32_t)prot & (VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC);
                if (!vma_protect_range(proc, addr, end, new_prot)) {
                    return (uint64_t)-12; /* -ENOMEM: part of the range isn't mapped */
                }

                PageTable *pml4 = vmm_get_current_pml4();
                vmm_tlb_batch_begin();   /* other cores running this process: one flush */
                /* the empty parts skipped whole: Chromium and wine protect
                   gigabytes they only reserved, 4 KB at a time */
                for (uint64_t a = vmm_next_mapped(pml4, addr, end); a < end;
                     a = vmm_next_mapped(pml4, a + PAGE_SIZE, end)) {
                    uint64_t old_flags = vmm_get_page_flags(pml4, a);
                    if (!(old_flags & PAGE_PRESENT)) continue; /* shouldn't happen under the eager-allocation model, but don't fault the kernel over it */

                    uint64_t pte_flags = PAGE_USER | (old_flags & (PAGE_SHARED_MAP | PAGE_SHARED_REF));
                    if (prot & 0x2) { // requested PROT_WRITE
                        /* If this leaf is still COW-shared (fork()'d, never
                           written since), stay read-only + PAGE_COW rather
                           than granting real PAGE_WRITE directly -- the
                           frame is still shared physically, so the actual
                           grant has to go through the fault handler's COW
                           resolution on the next write, same as it would
                           without this mprotect() call. */
                        /* Also a frame that is shared without the bit (a
                           read-only stretch dropped it, or a page-cache page,
                           kernel/vma.c): never written in place. Not for
                           SHARED_MAP pages -- those are meant to be shared. */
                        bool shared = (old_flags & PAGE_COW) ||
                            (!(old_flags & PAGE_SHARED_MAP) &&
                             pmm_page_refcount((void *)(uintptr_t)vmm_get_phys(pml4, a)) > 1);
                        pte_flags |= shared ? PAGE_COW : PAGE_WRITE;
                    }
                    if (!(prot & 0x4)) { // !PROT_EXEC
                        pte_flags |= PAGE_NX;
                    }
                    vmm_protect_page(pml4, a, pte_flags);
                }
                vmm_tlb_batch_end();
                return 0;
            }

        case 11: // SYS_munmap (Linux standard)
            {
                /* Only the process's own part of the address space: this
                   used to unmap (and free!) whatever was at any address,
                   kernel pages shared with every process included, and
                   munmap(x, 2^63) looped page by page with
                   interrupts off for ever. */
                if (a2 > USER_MAP_MAX) return (uint64_t)-22; /* -EINVAL */
                uint64_t addr = a1;
                uint64_t len = (a2 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
                if (!user_map_range_ok(addr, len)) return (uint64_t)-22;
                uint64_t end = addr + len;

                Process *proc = sched_current()->proc;
                PageTable *pml4 = vmm_get_current_pml4();
                user_unmap_range(pml4, addr, end); /* fb0/SHM/DRM pages belong to their object */
                vma_unmap_range(proc, addr, end);
                return 0;
            }

        case 13: // SYS_rt_sigaction (Linux standard) -- Phase 22b: real
                   // handler registration (per-process dispositions).
            return signal_do_sigaction((int)a1, a2, a3);

        case 14: // SYS_rt_sigprocmask (Linux standard) -- Phase 22b: real
                   // blocked-set management (delivery happens at the
                   // syscall-return tail; masked signals stay pending).
            return signal_do_procmask((int)a1, a2, a3);

        case 15: // SYS_rt_sigreturn (Linux standard) -- Phase 22b: restore
                   // the interrupted context from the kernel-side frame.
            return signal_rt_return(regs);

        case 17: // SYS_pread64 (Linux standard)
            { int64_t fr; if (file_fast(false, a1, a2, a3, a4 == AT_POS ? AT_POS - 1 : a4, &fr)) return (uint64_t)fr; }
            bkl_lock();
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                return (uint64_t)-9; /* -EBADF */
            }
            if (a3 != 0 && !user_prepare_write(a2, a3)) {
                return (uint64_t)-14; /* -EFAULT */
            }
            if (fd_file(fd_table, a1)->node.first_cluster == MEMFD_FD) {
                return (uint64_t)memfd_pread((int)fd_file(fd_table, a1)->current_cluster, a4, (void *)a2, a3);
            }
            if (fd_file(fd_table, a1)->node.first_cluster == USOCK_FD) return (uint64_t)-29; /* -ESPIPE */
            {
                return (uint64_t)file_prw(fd_file(fd_table, a1), false, a2, a3, a4);
            }

        case 12: // SYS_brk (Linux standard)
            {
                /* Phase 2 (sec hardening): process-local break in a private
                   PML4 slot (HEAP_BASE/HEAP_MAX, include/wynland/process.h)
                   -- replaces the old single function-static current_brk
                   shared by every process on the system, starting at
                   0x60000000, in a page-table chain then shared by every
                   process. Mapping heap pages there modified that chain:
                   one process's malloc() could appear in (or corrupt)
                   every other process's address space, and the single
                   global counter made unrelated processes fight over each
                   other's heap. */
                Process *proc = sched_current()->proc;
                uint64_t requested = a1;

                if (requested == 0) {
                    return proc->brk_current;
                }
                /* Reject out-of-range requests by leaving the break
                   unchanged (real brk(2) semantics: an invalid request is
                   a no-op that returns the CURRENT break, not a hard
                   error) -- this also catches address+length-style
                   overflow for free, since any wrapped uint64_t value is
                   either < brk_start or > HEAP_MAX. */
                if (requested < proc->brk_start || requested > HEAP_MAX) {
                    return proc->brk_current;
                }

                PageTable *pml4 = vmm_get_current_pml4();

                if (requested > proc->brk_current) {
                    uint64_t start = (proc->brk_current + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                    uint64_t end   = (requested + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                    uint64_t total_pages = (end - start) / PAGE_SIZE;

                    /* Transactional growth: map every page the request
                       needs before reporting success. If allocation fails
                       partway through, unmap and free everything mapped
                       so far and report the OLD break unchanged -- never
                       leave (or report) a half-mapped range. */
                    uint64_t mapped;
                    bool ok = true;
                    for (mapped = 0; mapped < total_pages; mapped++) {
                        uint64_t addr = start + mapped * PAGE_SIZE;
                        void *phys = pmm_alloc_page();
                        if (phys && !vmm_map_page(pml4, addr, (uint64_t)(uintptr_t)phys, PAGE_WRITE | PAGE_USER | PAGE_NX)) { pmm_free_page(phys); phys = NULL; }
                        if (!phys) { ok = false; break; }
                        memset((void *)(uintptr_t)addr, 0, PAGE_SIZE);
                    }
                    if (!ok) {
                        for (uint64_t j = 0; j < mapped; j++) {
                            uint64_t addr = start + j * PAGE_SIZE;
                            uint64_t phys = vmm_get_phys(pml4, addr);
                            vmm_unmap_page(pml4, addr);
                            if (phys) pmm_free_page((void *)(uintptr_t)phys);
                        }
                        return proc->brk_current;
                    }
                    if (total_pages > 0) vma_insert(proc, start, end, VMA_PROT_READ | VMA_PROT_WRITE, VMA_ANON);
                    proc->brk_current = requested;
                } else if (requested < proc->brk_current) {
                    /* Shrink: only free pages whose ENTIRE range is past
                       the new break -- a page the new break still lands
                       inside keeps whatever live sub-page data it holds. */
                    uint64_t new_ceiling = (requested + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                    uint64_t old_ceiling = (proc->brk_current + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                    vmm_tlb_batch_begin();
                    for (uint64_t addr = new_ceiling; addr < old_ceiling; addr += PAGE_SIZE) {
                        uint64_t phys = vmm_get_phys(pml4, addr);
                        if (phys) {
                            vmm_unmap_page(pml4, addr);
                            vmm_free_page_after_flush((void *)(uintptr_t)phys); /* refcount-aware -- correct even if this page is still COW-shared post-fork() */
                        }
                    }
                    vmm_tlb_batch_end();
                    if (new_ceiling < old_ceiling) vma_unmap_range(proc, new_ceiling, old_ceiling);
                    proc->brk_current = requested;
                }

                return proc->brk_current;
            }

        case 24: // SYS_sched_yield (Linux standard)
            sched_yield();
            return 0;

        case 140: // SYS_getpriority(which, who): 20 - nice (the raw syscall's form)
        case 141: // SYS_setpriority(which, who, nice)
            {
                /* PRIO_PROCESS only; who 0 = the calling thread, else a
                   process (all its threads) */
                if (a1 != 0) return (uint64_t)-LNX_EINVAL;
                Process *p = a2 ? process_find_by_pid(pid_from_ns(a2, proc)) : proc;
                if (!p || p->reaped || (a2 && !pid_from_ns(a2, proc))) return (uint64_t)-LNX_ESRCH;
                Thread *me = sched_current();
                Thread *first = NULL;
                uint64_t tf = tasks_lock();
                Thread *list = sched_get_thread_list();
                if (!a2) first = me;
                else if (list) {
                    Thread *it = list;
                    do { if (it->proc == p && it->state != THREAD_STATE_TERMINATED) { first = it; break; } it = it->next; } while (it != list);
                }
                int was = first ? first->nice : 0;
                tasks_unlock(tf);
                if (!first) return (uint64_t)-LNX_ESRCH;
                if (num == 140) return (uint64_t)(20 - was);
                int nice = (int)(int64_t)a3;
                if (nice < -20) nice = -20;
                if (nice > 19) nice = 19;
                /* another user's process: no; a higher priority than now
                   (lower nice): CAP_SYS_NICE (23), or down to what
                   RLIMIT_NICE says */
                if (p != proc && p->uid != proc->uid && !sandbox_capable_host(proc, 23))
                    return (uint64_t)-LNX_EPERM;
                if (nice < was && nice < NICE_USER && !sandbox_capable_host(proc, 23))
                    return (uint64_t)-13; /* -EACCES */
                if (!a2) { sched_set_nice(me, nice); return 0; }
                tf = tasks_lock();
                Thread *it = list = sched_get_thread_list();
                do {
                    if (it->proc == p && it->state != THREAD_STATE_TERMINATED) sched_set_nice(it, nice);
                    it = it->next;
                } while (it != list);
                tasks_unlock(tf);
                return 0;
            }

        case 1000: // WynlandOS debugging: dump every user thread to the serial log
            sched_dump_user_threads();
            return 0;

        case 39: // SYS_getpid: as its pid namespace sees it
            return pid_to_ns(sched_current()->proc->pid, sched_current()->proc);

        case 56: // SYS_clone (Linux standard)
            if (!(a1 & 0x00010000)) { /* no CLONE_THREAD: a new PROCESS */
                /* glibc's fork() is clone(SIGCHLD|CLONE_CHILD_SETTID|
                   CLONE_CHILD_CLEARTID, stack=0, ctid=&self->tid) and its
                   posix_spawn() is clone(CLONE_VM|CLONE_VFORK|SIGCHLD,
                   stack) -- both used to land in the thread path below, so
                   the "child" was a thread of the caller and its execve()
                   replaced the CALLER's image. Run them through the real
                   fork (COW copy). CLONE_VM is treated as a copy too: the
                   posix_spawn child only runs on its own stack until
                   execve(), so the one visible difference is that a
                   failure code it writes back into the parent's memory is
                   lost (the parent then sees success and a child that
                   exits with 127). */
                if ((a1 & 0x00100000) && a3 && !user_probe_write(a3, sizeof(int))) return (uint64_t)-14;
                /* CLONE_VM|CLONE_VFORK (vfork(), glibc's posix_spawn): a
                   real vfork -- the child runs in OUR address space, so what
                   it writes (posix_spawn's exec error code) is what we read,
                   and we sleep until it execve()s or exits. Plain CLONE_VM
                   without VFORK stays a copy. */
                bool vfork_mode = (a1 & 0x00000100) && (a1 & 0x00004000);
                /* CLONE_NEWUSER/NEWPID/NEWNET... (kernel/sandbox.c) */
                int64_t nsr = sandbox_clone_check(a1);
                if (nsr) return (uint64_t)nsr;
                uint64_t saved_rsp = regs->rsp;
                if (a2) regs->rsp = a2;           /* child runs on the given stack */
                Thread *self = sched_current();
                self->fork_share_mm = vfork_mode;
                self->fork_child = NULL;
                self->fork_hold = true;           /* it starts below, once it is complete */
                uint64_t cpid = syscall_dispatcher(57, 0, 0, 0, 0, 0, regs);
                self->fork_share_mm = false;
                self->fork_hold = false;
                regs->rsp = saved_rsp;
                if ((int64_t)cpid < 0) { sandbox_clone_abort(); return cpid; }
                Process *cp = (Process *)self->fork_child;
                if (cp) sandbox_clone_apply(cp, a1);
                Thread *ct = cp ? cp->main_thread : NULL;
                if (ct) {
                    uint32_t ctidv = (uint32_t)pid_to_ns(ct->id, cp);   /* its own tid, as it sees it */
                    if ((a1 & 0x01000000) && a4) poke_user_u32(cp, a4, ctidv); /* CLONE_CHILD_SETTID */
                    if (a1 & 0x00200000) ct->clear_tid = (uint32_t *)a4;             /* CLONE_CHILD_CLEARTID */
                    if ((a1 & 0x00100000) && a3) { int pv = (int)cpid; copy_to_user((void *)a3, &pv, sizeof(pv)); }  /* CLONE_PARENT_SETTID: ours */
                }
                if (ct) thread_start(ct);
                if (vfork_mode && cp) {
                    extern uint64_t timer_get_ms(void);
                    for (;;) {
                        uint64_t seq = waitqueue_seq();
                        if (cp->vfork_released) break;
                        waitqueue_wait_ms_nointr(&cp->vfork_wq, timer_get_ms() + 1000, seq, true);
                    }
                }
                return cpid;
            }
            {
                bool want_parent_tid = (a1 & 0x00100000) != 0; // CLONE_PARENT_SETTID (0x100 is CLONE_VM)
                bool want_child_tid  = (a1 & 0x01000000) != 0; // CLONE_CHILD_SETTID
                /* Validate BEFORE creating the thread -- a bad ptid/ctid
                   pointer should fail the whole clone(), not leave an
                   orphaned thread behind because the write after the fact
                   discovered the pointer was bad. */
                if (want_parent_tid && a3 && !user_probe_write(a3, sizeof(int))) {
                    return (uint64_t)-14; /* -EFAULT */
                }
                if (want_child_tid && a4 && !user_probe_write(a4, sizeof(int))) {
                    return (uint64_t)-14; /* -EFAULT */
                }

                {
                    int64_t tr = sandbox_thread_check(sched_current()->proc);
                    if (tr) return (uint64_t)tr;
                }
                CloneArg *ca = (CloneArg *)kmalloc(sizeof(CloneArg));
                if (!ca) return (uint64_t)-12;
                ca->regs = *regs;
                ca->regs.rsp = a2; // Child stack pointer

                Thread *t = thread_new(clone_child_entry, ca, NULL, 0);
                if (!t) { kfree(ca); return (uint64_t)-11; }   /* -EAGAIN */
                t->bkl = false;                                /* straight to user code */
                /* a user thread's tid: from the pid space */
                t->id = process_alloc_pid();
                pidns_register(t->id, sched_current()->proc);
                uint64_t vtid = pid_to_ns(t->id, sched_current()->proc);   /* as the process sees it */
                /* CLONE_SETTLS (0x80000): tls = a5, user half only (see
                   arch_prctl). Without the flag the child keeps ours. */
                t->alt_sp = t->alt_size = 0;   /* a new thread has no signal stack (Linux) */
                signal_inherit(t, false);
                if (a1 & 0x80000) t->tls_base = (a5 < 0x0000800000000000ULL) ? a5 : 0;
                else              t->tls_base = sched_current()->tls_base;
                t->user_gs_base = sched_current()->user_gs_base;   /* (as Linux: a new thread keeps it) */
                /* This new thread shares the CALLER's process (thread_new()
                   with no process given: current_thread->proc). thread_start()
                   counts it, so the address space isn't torn down while a
                   pthread sibling still runs on it. */

                const int utid = (int)vtid;
                if (want_parent_tid && a3) copy_to_user((void *)(uintptr_t)a3, &utid, sizeof utid);
                if (want_child_tid && a4) copy_to_user((void *)(uintptr_t)a4, &utid, sizeof utid);
                if (a1 & 0x00200000) { // CLONE_CHILD_CLEARTID (0x80000 is CLONE_SETTLS)
                    /* Phase 22a: on this thread's death the kernel must zero
                       this word and futex-wake it. musl's thread-list lock is
                       cloned with ctid = &__thread_list_lock precisely so a
                       dying holder gets released by the kernel. Deliberately
                       not validated here (unlike ptid/ctid above): it's only
                       ever read back later, at this same thread's own exit,
                       from its own address space (kernel/sched.c) -- not an
                       immediate cross-process disclosure/corruption risk the
                       way writing through a bad pointer right now would be. */
                    t->clear_tid = (uint32_t *)a4;
                }
                /* whole now: it may run (it used to be ready from its making
                   on, and only the big lock kept it from starting without its
                   TLS -- unless the writes above slept) */
                thread_start(t);

                return vtid;
            }

        case 57: // SYS_fork (Linux standard) -- real process duplication
            {
                /* musl's fork() issues this syscall number directly (confirmed
                   via objdump on the vendored libc.so), separate from SYS_clone
                   above -- needed by any POSIX build tool (make, ninja, cmake,
                   sh) that spawns subprocesses via fork()+exec() rather than
                   posix_spawn(). Phase 22c: real copy-on-write via
                   vmm_cow_clone_user_pages() -- both address spaces share
                   physical frames read-only until either side writes,
                   resolved lazily in the page fault handler (kernel/idt.c)
                   instead of paying a full eager memcpy of the parent's
                   entire address space at every fork() call. */
                Process *parent = sched_current()->proc;
                {
                    int64_t fr = sandbox_fork_check(parent);   /* its pid namespace takes it */
                    if (fr) { sched_current()->fork_share_mm = false; return (uint64_t)fr; }
                }

                /* vfork: the child borrows the parent's address space as-is
                   (no copy, no COW) -- see Process.vfork_shared. */
                bool share_mm = sched_current()->fork_share_mm;
                sched_current()->fork_share_mm = false;
                PageTable *child_pml4 = share_mm ? parent->pml4 : vmm_new_process_pml4();
                if (!child_pml4) return (uint64_t)-12; /* -ENOMEM */

                /* The parent's memory held for its copy -- the page tables,
                   the VMAs, the heap's bounds -- and let go before the open
                   files: a dma-buf's reference takes the GPU driver's mutex,
                   whose holder may be waiting for this memory (a deadlock
                   that stopped the whole desktop on the laptop). */
                KMutex *parent_mm = parent->mm;
                kmutex_lock(parent_mm);
                /* the page tables under that lock alone: everybody else's
                   system calls (the sound server's, the desktop's) waited
                   for the whole copy of a big program */
                bool copied = true;
                if (!share_mm) {
                    bool had = bkl_drop();
                    copied = vmm_cow_clone_user_pages(parent->pml4, child_pml4);
                    bkl_retake(had);
                }
                if (!copied) {
                    kmutex_unlock(parent_mm);
                    /* Unwinds whatever pages THIS call managed to
                       COW-share before hitting OOM (each was refcounted
                       on both sides -- freeing here drops the child's
                       never-actually-created share back down). The
                       parent-side PTEs that sharing already flipped to
                       read-only+PAGE_COW are NOT reverted -- harmless
                       (a real COW candidate either way) but documented
                       rather than silently assumed away. */
                    vmm_destroy_process_pml4(child_pml4);
                    return (uint64_t)-12; /* -ENOMEM */
                }

                /* (without its page tables until its memory is whole: who
                   walks the processes passes one that has none) */
                Process *child = process_create(NULL);
                if (!child) {
                    kmutex_unlock(parent_mm);
                    if (!share_mm) vmm_destroy_process_pml4(child_pml4);
                    return (uint64_t)-12; /* -ENOMEM */
                }
                child->uid = parent->uid; child->ruid = parent->ruid; child->suid = parent->suid;
                child->gid = parent->gid; child->rgid = parent->rgid; child->sgid = parent->sgid;
                child->ngroups = parent->ngroups;
                memcpy(child->groups, parent->groups, sizeof(child->groups));
                child->ppid = parent->pid;
                child->pgid = parent->pgid;
                child->sid = parent->sid;
                memcpy(child->exe_path, parent->exe_path, sizeof(child->exe_path));
                child->exe_inum = parent->exe_inum;
                kstr_set(&child->cwd, kstr_read(&parent->cwd));
                kstr_set(&child->exe, kstr_read(&parent->exe));
                kstr_set(&child->args, kstr_read(&parent->args));
                child->ctty = parent->ctty;
                child->umask = parent->umask;
                child->umask_set = parent->umask_set;
                child->vfork_shared = share_mm;
                child->vfork_released = !share_mm;
                /* signal dispositions are inherited across fork() */
                signal_copy_acts(child, parent);
                /* seccomp, capabilities, chroot, namespaces (kernel/sandbox.c) */
                sandbox_fork(child, parent);
                sched_current()->fork_child = child;
                if (share_mm) child->mm = parent->mm;        /* one address space: one lock */
                /* Heap pages themselves were already deep-copied/COW-shared
                   by vmm_cow_clone_user_pages() above (they're ordinary
                   PAGE_USER leaves in that range, same as any other); this
                   just carries over the BREAK METADATA so the child's own
                   future brk() calls grow/shrink from the same point the
                   parent was at, instead of process_create()'s fresh-process
                   default of "no heap yet". */
                child->allow_wx = parent->allow_wx;
                child->wx_any = parent->wx_any;
                child->brk_start = parent->brk_start;
                child->brk_current = parent->brk_current;
                memcpy(child->mmap_next, parent->mmap_next, sizeof(child->mmap_next));
                child->mmap_wrapped = parent->mmap_wrapped;

                /* The VMA list is process-local bookkeeping, not part of the
                   page tables vmm_cow_clone_user_pages() just shared -- copy
                   every parent VMA into the child's own list so mprotect/
                   munmap/the page fault handler's vma_find() lookups work
                   identically in both processes after the fork. */
                vma_clone_list(child, parent);
                __atomic_store_n(&child->pml4, child_pml4, __ATOMIC_RELEASE);
                kmutex_unlock(parent_mm);

                /* fork() inherits every open fd as-is -- FD_CLOEXEC only
                   matters across an exec(), which fork() alone doesn't do.
                   Same deep-copy-the-VfsFile-wrapper pattern as
                   process_spawn()'s fd inheritance (see its own comment for
                   the use-after-free this avoids: the small per-fd wrapper
                   needs its own copy per process; the underlying
                   KPipe/ShmSegment/file position it indexes into does not). */
                fork_files(child, parent);
                child->std_closed = parent->std_closed; child->oom_score_adj = parent->oom_score_adj;

                /* Heap copy of the parent's exact syscall-entry register
                   state -- the child resumes execution from HERE (same RIP,
                   same RSP, same every register except RAX), not from a
                   fresh entry point. See fork_child_entry in
                   kernel/sched_switch.asm for the other half of this. */
                SyscallRegs *regs_copy = (SyscallRegs *)kmalloc(sizeof(SyscallRegs));
                if (regs_copy) *regs_copy = *regs;

                extern void fork_child_entry(void *arg);
                Thread *child_thread = !regs_copy ? NULL : thread_new(fork_child_entry, regs_copy, child, sched_current()->tls_base);
                if (!child_thread) {
                    if (regs_copy) kfree(regs_copy);
                    process_teardown(child);
                    child->exit_marked = child->reaped = true;
                    child->exited = true;
                    sched_current()->fork_child = NULL;
                    return (uint64_t)-12; /* -ENOMEM */
                }
                                  { child_thread->bkl = false;     /* straight to user code */
                                    child_thread->id = child->pid; /* main thread: tid == pid */
                                    child_thread->user_gs_base = sched_current()->user_gs_base;
                                    child_thread->alt_sp = sched_current()->alt_sp;   /* fork keeps it */
                                    child_thread->alt_size = sched_current()->alt_size;
                                    signal_inherit(child_thread, true); }
                child->main_thread = child_thread;
                if (!sched_current()->fork_hold) thread_start(child_thread);


                return pid_to_ns(child->pid, parent); /* the child's pid as the parent sees it */
            }

        case 59: // SYS_execve (Linux standard)
            {
                if (!a1) return (uint64_t)-14; /* -EFAULT */

                PATH_BUF(kernel_path);
                {
                    int64_t pe = user_path_at(AT_FDCWD_, a1, kernel_path);
                    if (pe < 0) return (uint64_t)pe;
                    /* /proc/self/exe (or /proc/PID/exe): the file that process
                       runs -- Chromium starts its GPU and utility processes
                       so ("LaunchProcess: failed to execvp: /proc/self/exe") */
                    const char *xrest = NULL;
                    Process *xp = procfs_target(kernel_path, &xrest);
                    if (xp && xrest && str_compare(xrest, "exe") == 0) {
                        if (xp != proc && proc->uid != 0 && proc->uid != xp->uid) return (uint64_t)-13;
                        KStr *exe = kstr_read(&xp->exe);
                        if (!exe) return (uint64_t)-2;
                        str_copy(kernel_path, exe->s);
                        kstr_put(exe);
                    }
                }

                {   /* one write: programs start on several cores at once */
                    char line[160];
                    uint32_t n = 0;
                    for (const char *s = "SYS_execve: Loading target: "; *s; s++) line[n++] = *s;
                    for (const char *s = kernel_path; *s && n < sizeof(line) - 3; s++) line[n++] = *s;
                    line[n++] = '\r'; line[n++] = '\n'; line[n] = 0;
                    serial_write_string(line);
                }

                uint64_t entry_point = 0;
                uint64_t stack_top = 0;
                PageTable *pml4 = vmm_get_current_pml4();

                /* Phase 18: real argv/envp support. a2=argv, a3=envp, both
                   optional (NULL preserves the old hardcoded defaults,
                   matching elf_load()'s own NULL-means-default convention).
                   arglist_copy() copies it all in before elf_load() touches
                   any of it. */
                ArgList av, ev;
                {
                    uint64_t used = 0;
                    int64_t ae = arglist_copy(&av, a2, &used);
                    if (ae < 0) return (uint64_t)ae;
                    ae = arglist_copy(&ev, a3, &used);
                    if (ae < 0) { arglist_free(&av); return (uint64_t)ae; }
                }

                /* execve() replaces the address space in place -- the old
                   image's VMAs (segments, stack, any mmap'd regions) no
                   longer describe anything real once elf_load() below
                   overwrites their virtual addresses with the new binary's
                   content, so drop them before loading rather than leaving
                   stale/overlapping records for mprotect()/munmap() to trip
                   over later. */
                Process *exec_proc = sched_current()->proc;
                /* A vfork child is still running in its PARENT's address
                   space: don't touch a single page of it. It gets a fresh
                   one of its own below, after the target check. */
                bool exec_vfork = exec_proc->vfork_shared;

                /* Check the target BEFORE the point of no return below: a
                   missing or non-ELF file must still fail with an error the
                   caller can see, in its intact old image. */
                /* A "#!interpreter [arg]" script runs as
                   interpreter [arg] script args... (up to 4 levels, as Linux) */
                for (int level = 0;; level++) {
                    VfsFile *probe = vfs_open(kernel_path);
                    unsigned char ident[256];
                    int got = probe ? vfs_read(probe, ident, sizeof(ident) - 1) : -1;
                    if (probe) vfs_close(probe);
                    int64_t err = 0;
                    if (got < 0) err = -2;                                            /* -ENOENT */
                    else if (got >= 20 && ident[0] == 0x7F && ident[1] == 'E' && ident[2] == 'L' && ident[3] == 'F') {
                        if (ident[4] != 2 /* ELFCLASS64 */ || ident[18] != 62 /* EM_X86_64 */) err = -8;
                    } else if (got >= 3 && ident[0] == '#' && ident[1] == '!' && level < 4) {
                        /* interpreter and its one optional argument */
                        ident[got] = 0;
                        int i = 2, b0, b1, a0 = -1, a1e = -1;
                        while (ident[i] == ' ' || ident[i] == '\t') i++;
                        b0 = i;
                        while (ident[i] && ident[i] != ' ' && ident[i] != '\t' && ident[i] != '\n') i++;
                        b1 = i;
                        while (ident[i] == ' ' || ident[i] == '\t') i++;
                        if (ident[i] && ident[i] != '\n') {
                            a0 = i;
                            while (ident[i] && ident[i] != '\n') i++;
                            a1e = i;
                            while (a1e > a0 && (ident[a1e - 1] == ' ' || ident[a1e - 1] == '\t' || ident[a1e - 1] == '\r')) a1e--;
                        }
                        if (b1 == b0 || (got == (int)sizeof(ident) - 1 && !ident[i])) err = -8;
                        else {
                            /* new argv: interp [arg] path argv[1..] */
                            char *interp = kmalloc((uint64_t)(b1 - b0) + 1);
                            char *iarg = a0 >= 0 ? kmalloc((uint64_t)(a1e - a0) + 1) : NULL;
                            uint64_t pl = 0;
                            while (kernel_path[pl]) pl++;
                            char *spath = kmalloc(pl + 1);
                            if (!av.s) {              /* (no argv given) */
                                av.s = (char **)kmalloc(64 * sizeof(char *));
                                if (av.s) { av.s[0] = NULL; av.cap = 64; }
                            }
                            if (!interp || (a0 >= 0 && !iarg) || !spath || !av.s) {
                                if (interp) kfree(interp);
                                if (iarg) kfree(iarg);
                                if (spath) kfree(spath);
                                err = -12;
                            } else {
                                memcpy(interp, ident + b0, (uint64_t)(b1 - b0)); interp[b1 - b0] = 0;
                                if (iarg) { memcpy(iarg, ident + a0, (uint64_t)(a1e - a0)); iarg[a1e - a0] = 0; }
                                memcpy(spath, kernel_path, pl + 1);
                                int extra = iarg ? 2 : 1;
                                /* argv[0] goes (replaced by interp); the rest shifts */
                                if (av.n > 0) kfree(av.s[0]);
                                int rest = av.n > 0 ? av.n - 1 : 0;
                                for (int k = rest; k >= 1; k--) av.s[k + extra] = av.s[k];
                                av.s[0] = interp;
                                if (iarg) av.s[1] = iarg;
                                av.s[extra] = spath;
                                av.n = extra + 1 + rest;
                                av.s[av.n] = NULL;
                                str_copy(kernel_path, interp);
                                continue;
                            }
                        }
                    } else err = -8;                                                  /* -ENOEXEC */
                    if (err) {
                        arglist_free(&av);
                        arglist_free(&ev);
                        return (uint64_t)err;
                    }
                    break;
                }

                /* The old image's bookkeeping goes only now, past the target
                   check: freed before it, a failing execve() returned into an
                   image whose untouched lazy pages could no longer fault in. */
                /* The new image is made under the process's own lock (a vfork
                   child's so far was its parent's), held to the end of
                   elf_load(). */
                KMutex *own_mm = &exec_proc->mm_own;
                PageTable *own = exec_vfork ? vmm_new_process_pml4() : NULL;
                /* its other threads end here, as on Linux: they went on in
                   the new program's memory */
                const bool alone = (!exec_vfork || own) && process_exec_alone(exec_proc);
                if (!alone) {
                    if (own) vmm_destroy_process_pml4(own);
                    arglist_free(&av);
                    arglist_free(&ev);
                    return exec_vfork && !own ? (uint64_t)-12 : (uint64_t)-11; /* -ENOMEM, the parent's memory untouched; -EAGAIN */
                }
                if (exec_vfork) {
                    /* out of the parent's memory, under the parent's lock */
                    KMutex *theirs = exec_proc->mm;
                    kmutex_lock(theirs);
                    vma_free_list(exec_proc);
                    exec_proc->pml4 = own;
                    exec_proc->vfork_shared = false;
                    __atomic_store_n(&exec_proc->mm, own_mm, __ATOMIC_RELEASE);
                    pml4 = own;
                    vmm_load_cr3(own);
                    kmutex_unlock(theirs);
                    /* the parent may run again: we no longer use its memory */
                    exec_proc->vfork_released = true;
                    waitqueue_wake_all(&exec_proc->vfork_wq);
                }
                kmutex_lock(own_mm);
                vma_free_list(exec_proc);

                /* Same reasoning as the VMA list above: the old image's heap
                   pages describe nothing the new image wants, and unlike the
                   VMA nodes (plain kernel bookkeeping) these are real
                   physical frames -- reset the metadata AND actually give
                   the frames back, or every execve() would leak the exiting
                   image's entire heap forever. */
                for (uint64_t a = exec_proc->brk_start; !exec_vfork && a < exec_proc->brk_current; a += PAGE_SIZE) {
                    uint64_t phys = vmm_get_phys(pml4, a);
                    if (phys) {
                        vmm_unmap_page(pml4, a);
                        pmm_free_page((void *)(uintptr_t)phys);
                    }
                }
                exec_proc->brk_current = exec_proc->brk_start;
                exec_proc->mmap_wrapped = 0;
                exec_proc->mlock_future = false;
                memset(exec_proc->mmap_next, 0, sizeof(exec_proc->mmap_next));   /* new address space */

                /* Point of no return: drop the WHOLE old user address space
                   (segments, libraries, stack, mmaps), not just its VMAs and
                   heap. elf_load() writes the new image through these same
                   virtual addresses; a page left over from the old image
                   (e.g. exec of the same binary: its read-only text sits
                   exactly where the new text goes) made that write fault in
                   the kernel. argv/envp/path are already in kernel buffers. */
                if (!exec_vfork) {
                    vmm_free_user_mappings(pml4);
                    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
                }
                /* Like Linux's exec: the clear-tid word lived in the old image */
                sched_current()->clear_tid = NULL;
                /* ...and the new image starts from a clean FPU/SSE state (the
                   syscall exit path FXRSTORs this image) */
                thread_fx_default(thread_fx_user(sched_current()));

                /* A setuid/setgid program runs as its file's owner/group
                   (elf_load does it, on the file it opened). Not with
                   no_new_privs, nor inside a user namespace (a chroot of its
                   own could hold any setuid file). */
                exec_proc->exec_setid = !sandbox_exec_ignores_setid(exec_proc);
                bool execve_ok = elf_load(kernel_path, &entry_point, &stack_top, pml4,
                                          (const char **)av.s, (const char **)ev.s, exec_proc);
                kmutex_unlock(own_mm);
                exec_proc->exec_setid = false;
                arglist_free(&av);
                arglist_free(&ev);
                if (!execve_ok) {
                    /* The old image is gone: nothing to return to. */
                    serial_write_string("SYS_execve: elf_load failed after teardown, exiting\r\n");
                    thread_exit();
                    return (uint64_t)-2;
                }

                /* Close-on-exec: an fd marked FD_CLOEXEC must not survive
                   into the new image. (Before this nothing closed them --
                   e.g. a socket end a spawned helper should never have kept
                   stayed open in it, so the peer never saw EOF.) */
                for (int i = 0; i < MAX_OPEN_FILES; i++) {
                    if (fd_table[i] && (fd_flags[i] & FD_CLOEXEC)) {
                        VfsFile *cf = fd_take(exec_proc, (uint64_t)i);
                        if (cf) kfile_close(cf);
                    }
                }

                // Update syscall regs to jump to the new entry point on return
                regs->rip = entry_point;
                regs->rsp = stack_top;
                /* the new program starts with clean registers, as on Linux:
                   the old program's values must not reach it -- RDX is
                   the function _start registers with atexit() (the dynamic
                   loader's fini; 0 = none), and a static binary called the
                   leftover address at exit */
                regs->rdx = regs->rsi = regs->rdi = regs->rbx = regs->rbp = 0;
                regs->r8 = regs->r9 = regs->r10 = regs->r12 = 0;
                regs->r13 = regs->r14 = regs->r15 = 0;
                
                {
                    PATH_BUF(rp);
                    str_copy(rp, kernel_path);
                    exe_realpath(rp);
                    uint32_t k = 0;
                    while (rp[k] && k < sizeof(exec_proc->exe_path) - 1) { exec_proc->exe_path[k] = rp[k]; k++; }
                    exec_proc->exe_path[k] = 0;
                    while (rp[k]) k++;
                    kstr_set(&exec_proc->exe, kstr_new(rp, k));
                }
                sandbox_exec(exec_proc);
                signal_exec_reset(sched_current(), exec_proc);
                /* a new image starts with no GS base (wine's TEB stays behind) */
                sched_current()->user_gs_base = 0;
                __asm__ volatile("wrmsr" :: "c"(0xC0000102u), "a"(0u), "d"(0u));
                return 0; // Will transition to Ring 3 entry point on syscall return
            }

        case 60: // SYS_exit (Linux standard)
            /* This OS's model: the main thread's exit is the process's
               exit, so remember the code for its wait status. */
            if (proc->main_thread == sched_current()) proc->exit_code = (int)a1;
            thread_exit();
            return 0;

        case 158: // SYS_arch_prctl (Linux standard)
            {
                if (a1 == 0x1002) { // ARCH_SET_FS
                    /* User addresses only (canonical lower half): anything
                       else would #GP in the kernel's own wrmsr below and on
                       every later context switch -- a one-syscall kernel
                       crash on real hardware. Linux answers -EPERM. */
                    if (a2 >= 0x0000800000000000ULL) return (uint64_t)-1; /* -EPERM */
                    uint32_t msr = 0xC0000100; // IA32_FS_BASE
                    uint32_t low = a2 & 0xFFFFFFFF;
                    uint32_t high = a2 >> 32;
                    __asm__ volatile("wrmsr" :: "c"(msr), "a"(low), "d"(high));
                    
                    Thread *curr = sched_current();
                    if (curr) {
                        curr->tls_base = a2;
                    }
                    return 0; // Success
                }
                if (a1 == 0x1001) { // ARCH_SET_GS: wine keeps the TEB there
                    if (a2 >= 0x0000800000000000ULL) return (uint64_t)-1; /* -EPERM */
                    sched_current()->user_gs_base = a2;
                    /* the user's GS base waits in KERNEL_GS_BASE (swapgs) */
                    __asm__ volatile("wrmsr" :: "c"(0xC0000102u), "a"((uint32_t)a2), "d"((uint32_t)(a2 >> 32)));
                    return 0;
                }
                if (a1 == 0x1003 || a1 == 0x1004) { // ARCH_GET_FS, ARCH_GET_GS
                    uint64_t v = a1 == 0x1003 ? sched_current()->tls_base : sched_current()->user_gs_base;
                    if (!a2 || copy_to_user((void *)a2, &v, 8) != 0) return (uint64_t)-14;
                    return 0;
                }
                return (uint64_t)-22; /* -EINVAL */
            }

        case 231: // SYS_exit_group (Linux standard) -- the whole process
            {
                proc->exit_code = (int)a1;
                /* Every other thread of the process dies too: SIGKILL
                   pending + woken if asleep. A sleeping one leaves its
                   wait through the syscall's own cleanup (sched_dying():
                   every blocking wait gives up), dropping what it holds --
                   killing it in its sleep leaked socket references and the
                   peers never saw EOF; one in user code dies at the next
                   timer tick (kernel/irq.c). It once ended only the caller,
                   and later waits retried after the wake: WebKit's child
                   processes then never saw their parent go. */
                process_mark_exited(proc, ((int)a1 & 0xFF) << 8);   /* (first: a thread that dies of it would say "killed") */
                uint64_t tf = tasks_lock();
                process_kill_threads(proc, sched_current());
                tasks_unlock(tf);
                thread_exit();
                return 0;
            }

        case 202: // SYS_futex -- Phase 22a: REAL sleep/wake queues. The old
                   // EAGAIN+yield approximation is gone: FUTEX_WAIT now
                   // genuinely parks the thread on a queue keyed by
                   // (address space, uaddr) until a matching FUTEX_WAKE (or
                   // CMP_REQUEUE handoff) unblocks it, or its timeout
                   // expires with -ETIMEDOUT. This is what pthread_join,
                   // contended mutexes/condvars and epoll's future sleepers
                   // reduce to; curl's threaded resolver runs again without
                   // the Phase 17 workaround build flag (verified live:
                   // TLS 1.3 + HTTP/1.1 200 OK from example.com).
            return (uint64_t)futex_syscall(a1, (uint32_t)a2, (uint32_t)a3,
                                           a4, a5, (uint32_t)regs->r9);

        case 218: // SYS_set_tid_address (Linux standard)
            /* Phase 22a: register this thread's clear-tid word. Real Linux
               returns the CALLER's tid; the historical constant-1 return is
               wrong for every thread after the first and broke nothing only
               because nothing compared it. musl calls this at pthread start
               as a belt-and-suspenders alternative to clone's ctid. */
            sched_current()->clear_tid = (uint32_t *)a1;
            return pid_to_ns(sched_current()->id, proc);

        case 229: // SYS_clock_getres(clock, struct timespec *): it returned the tid
            {
                if ((int64_t)a1 < 0 || a1 > 11) return (uint64_t)-22;
                if (a2) {
                    struct { int64_t s, ns; } r = { 0, 1 };   /* clock_gettime is TSC-precise */
                    if (copy_to_user((void *)a2, &r, sizeof(r)) != 0) return (uint64_t)-14;
                }
                return 0;
            }

        case 307: // SYS_sendmmsg(fd, struct mmsghdr *, vlen, flags): glibc's resolver sends A + AAAA so
            {
                uint64_t vlen = a3 > 64 ? 64 : a3;
                uint64_t sent = 0;
                for (; sent < vlen; sent++) {
                    uint64_t hdr = a2 + sent * 64;   /* struct msghdr (56) + msg_len, padded */
                    int64_t r = (int64_t)syscall_dispatcher(46, a1, hdr, a4, 0, 0, regs);
                    if (r < 0) return sent ? sent : (uint64_t)r;
                    uint32_t len = (uint32_t)r;
                    if (copy_to_user((void *)(hdr + 56), &len, 4) != 0) return sent ? sent : (uint64_t)-14;
                }
                return sent;
            }

        /* loadable kernel modules (kernel/module.c): init_module(image,
           length, name), delete_module(name), and ours, the list (lsmod) */
        case 175: {
            extern int64_t sys_init_module(uint64_t img, uint64_t len, uint64_t name);
            return (uint64_t)sys_init_module(a1, a2, a3);
        }
        case 176: {
            extern int64_t sys_delete_module(uint64_t name);
            return (uint64_t)sys_delete_module(a1);
        }
        case 420: {
            extern int64_t sys_list_modules(uint64_t buf, uint64_t cap);
            return (uint64_t)sys_list_modules(a1, a2);
        }

        /* Custom / Extended Syscalls */

        case 404: // SYS_kfree: was kfree() of any pointer a program passed in --
                  // a way to corrupt the kernel heap from user space. Gone.
            return (uint64_t)-38; /* -ENOSYS */

        case 405: // SYS_spawn -- launch a1 (const char *path) as a new,
                   // isolated process (kernel/process.c: process_spawn()).
                   // Inherits every non-FD_CLOEXEC fd from the caller at
                   // the same fd number. Returns the new pid, or -1 on
                   // failure.
            {
                if (!a1) return (uint64_t)-1;

                /* process_spawn() switches CR3 to the NEW (still-empty)
                   process's PML4 before elf_load() ever dereferences the
                   path. If `path` were left as a raw pointer into the
                   CALLING process's own memory, that dereference would
                   fault as soon as CR3 changes (the new PML4 has nothing
                   mapped there yet) -- caught this live via a kernel panic
                   (CR2 pointed straight into the target binary's own
                   address range, PML4E=0 -- a fresh, unpopulated table).
                   Copy the path into kernel memory first, while the
                   caller's own CR3/PML4 is still active, exactly like a
                   real execve() syscall copies path/argv/envp in before
                   doing anything else. */
                char *path_buf = (char *)kmalloc(MAX_PATH);
                if (!path_buf) return (uint64_t)-1;
                if (strncpy_from_user(path_buf, (const void *)a1, MAX_PATH) < 0) {
                    kfree(path_buf);
                    return (uint64_t)-14; /* -EFAULT */
                }

                extern Process *process_spawn(const char *path, const char **argv, uint32_t uid);
                Process *child = process_spawn(path_buf, NULL, PROC_UID_INHERIT);
                kfree(path_buf);
                if (!child) return (uint64_t)-1;
                return child->pid;
            }

        case 406: // SYS_fb_flush(x, y, w, h) -- push a dirty rect of the
                   // active framebuffer (see fb_active_phys_addr(), which
                   // /dev/fb0's mmap/read/write now target) to the real
                   // display. Needed because virtio-gpu requires an
                   // explicit TRANSFER+FLUSH before it re-reads its
                   // resource's backing memory -- nothing else calls this
                   // on behalf of a Ring-3 writer. No-op when virtio-gpu
                   // isn't the active display (GOP framebuffer is scanned
                   // directly, no flush needed).
            {
                extern bool virtio_gpu_is_active(void);
                extern void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
                if (virtio_gpu_is_active()) {
                    /* up to 20 ms waiting for the host: not in the big
                       lock (the driver has its own) */
                    bool had = bkl_drop();
                    virtio_gpu_flush((uint32_t)a1, (uint32_t)a2, (uint32_t)a3, (uint32_t)a4);
                    bkl_retake(had);
                }
                return 0;
            }

        case 415: // SYS_spawn_as(path, argv, envp, uid, gid): root's spawn of another user
        case 408: // SYS_spawn_argv(path_ptr, argv_ptr) -- like SYS_spawn
                   // (405) but also hands the child a real argv array: a2
                   // is a NULL-terminated array of user-space char*
                   // pointers. Kept as a SEPARATE syscall number rather
                   // than overloading 405's a2, because existing 2-arg
                   // callers of 405 (via musl's variadic syscall()) have
                   // no guarantee unused argument registers are zeroed --
                   // reusing 405 would risk misinterpreting register
                   // garbage as a real argv pointer and dereferencing it.
            {
                if (!a1) return (uint64_t)-1;
                if (num == 415 && proc->uid != 0) return (uint64_t)-1;   /* -EPERM */

                char *path_buf = (char *)kmalloc(MAX_PATH);
                if (!path_buf) return (uint64_t)-1;
                if (strncpy_from_user(path_buf, (const void *)a1, MAX_PATH) < 0) {
                    kfree(path_buf);
                    return (uint64_t)-14; /* -EFAULT */
                }

                ArgList av, ev;
                uint64_t used = 0;
                int64_t ae = arglist_copy(&av, a2, &used);
                if (ae < 0) { kfree(path_buf); return (uint64_t)ae; }

                /* a3: the environment (NULL: the kernel's default one).
                   415 (SYS_spawn_as) adds a4/a5: the uid and gid of the new
                   process -- root only. What init (services) and the login
                   daemon (sessions) use. 408's callers pass garbage there. */
                ae = arglist_copy(&ev, a3, &used);
                if (ae < 0) { arglist_free(&av); kfree(path_buf); return (uint64_t)ae; }
                uint32_t nuid = PROC_UID_INHERIT, ngid = PROC_UID_INHERIT;
                if (num == 415) {
                    nuid = (uint32_t)a4;
                    ngid = (uint32_t)a5;
                }
                /* 415's 6th argument: its supplementary groups,
                   { uint32_t n; uint32_t gid[n <= 32] } (NULL: none) */
                uint32_t sgroups[33] = {0};
                if (num == 415 && regs->r9) {
                    if (copy_from_user(sgroups, (const void *)regs->r9, 4) != 0 || sgroups[0] > 32 ||
                        (sgroups[0] && copy_from_user(sgroups + 1, (const void *)(regs->r9 + 4), sgroups[0] * 4) != 0)) {
                        kfree(path_buf);
                        arglist_free(&av);
                        arglist_free(&ev);
                        return (uint64_t)-14;
                    }
                }
                Process *child = process_spawn_env(path_buf, av.n > 0 ? (const char **)av.s : NULL,
                                                   (const char **)ev.s, nuid, ngid);
                if (child && num == 415) {   /* set before it first runs: syscalls run with interrupts off */
                    child->ngroups = sgroups[0];
                    memcpy(child->groups, sgroups + 1, sgroups[0] * 4);
                }

                kfree(path_buf);
                arglist_free(&av);
                arglist_free(&ev);

                if (!child) return (uint64_t)-1;
                return child->pid;
            }

        case 105: // SYS_setuid(uid): root sets all three; others only the effective one, to an id they have
            {
                Process *pr = sched_current()->proc;
                uint32_t nu = uid_from_ns(pr, (uint32_t)a1);   /* an id of its user namespace */
                if (nu == (uint32_t)-1) return (uint64_t)-22;   /* -EINVAL: not mapped */
                if (pr->uid == 0) { pr->uid = pr->ruid = pr->suid = nu; return 0; }
                if (nu != pr->ruid && nu != pr->suid) return (uint64_t)-1; /* -EPERM */
                pr->uid = nu;
                return 0;
            }

        case 91:  // SYS_fchmod(fd, mode): GLib's g_file_set_contents() sets the mode this way
            {
                if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;   /* -EBADF */
                int r = vfs_fchmod(fd_file(fd_table, a1), (uint32_t)a2);
                return r > 0 ? 0 : r == 0 ? (uint64_t)-1 /* -EPERM */ : (uint64_t)-22; /* -EINVAL */
            }

        case 90:  // SYS_chmod(path, mode)
        case 268: // SYS_fchmodat(dirfd, path, mode, flags)
            {
                uint64_t up = (num == 90) ? a1 : a2;
                uint32_t mode = (uint32_t)((num == 90) ? a2 : a3);
                PATH_BUF(cpath);
                int64_t pe = user_path_at(num == 90 ? AT_FDCWD_ : (int)a1, up, cpath);
                if (pe < 0) return (uint64_t)pe;
                FS_STEP();
                VfsStat cst;
                if (!vfs_stat(cpath, &cst)) return (uint64_t)-2;  /* -ENOENT */
                return vfs_chmod(cpath, mode) ? 0 : (uint64_t)-1; /* -EPERM */
            }

        case 410: // SYS_pty_create(int fds[2]) -- Phase 18. Allocates a
                   // real Pty (dual ring buffer + termios + winsize),
                   // writes fds[0]=master, fds[1]=slave, mirroring the
                   // existing pipe()/pipe2() int[2] output convention
                   // (case 22/293 above). Zerp 1's terminal uses it; the
                   // Linux way is /dev/ptmx (kernel/tty.c).
            {
                int *ptyfd = (int *)a1;
                if (!ptyfd || !user_probe_write(a1, 2 * sizeof(int))) return (uint64_t)-14; /* -EFAULT */
                int idx = pty_alloc();
                if (idx < 0) return (uint64_t)(int64_t)idx;
                int fm = pty_new_fd(fd_table, fd_flags, fd_oflags, idx, true, 0);
                if (fm < 0) { pty_ref(idx, true); pty_unref(idx, true); return (uint64_t)(int64_t)fm; }
                int fs = pty_new_fd(fd_table, fd_flags, fd_oflags, idx, false, 0);
                if (fs < 0) { VfsFile *mf = fd_take(proc, (uint64_t)fm); if (mf) kfile_close(mf); return (uint64_t)(int64_t)fs; }
                const int two[2] = { fm, fs };
                return copy_to_user(ptyfd, two, sizeof two) == 0 ? 0 : (uint64_t)-14;
            }

        case 412: // SYS_mouse_events(MouseEvent *buf, int max) -- the
                   // kernel's own absolute pointer events {x, y, buttons},
                   // one per PS/2 packet (see drivers/input/mouse.c). The
                   // IRQ is the single integrator (it also drives the
                   // virtio-gpu cursor plane), so the compositor's hit-
                   // testing can't drift from what's on screen. Exclusive:
                   // the first caller owns the stream until it exits (like
                   // an input grab) -- other processes get -EBUSY instead
                   // of reading someone else's pointer. The owner's first
                   // read starts with the current position.
                   // a3 bit 0: MouseEventEx records, with each packet's
                   // own motion {dx, dy} (a game's mouse look: it goes on
                   // at the screen's edge and while the pointer is locked).
            {
                int64_t max = (int64_t)a2;
                const bool ex = (a3 & 1) != 0;
                if (max <= 0) return (uint64_t)-22; /* -EINVAL */
                if (max > 64) max = 64;
                /* validate before claiming: a bad call must not take the stream */
                if (!a1 || !user_prepare_write(a1, (uint64_t)max * (ex ? sizeof(MouseEventEx) : sizeof(MouseEvent))))
                    return (uint64_t)-14; /* -EFAULT */
                /* only for the display server: it holds /dev/input/mice
                   (root's; init and the login manager hand it over) */
                {
                    bool holds = false;
                    for (int i = 0; i < MAX_OPEN_FILES && !holds; i++)
                        { VfsFile *mf HELD = fd_table[i] ? fd_hold(proc, (uint64_t)i) : NULL; holds = mf && mf->node.first_cluster == DEV_MICE; }
                    if (!holds) return (uint64_t)-1; /* -EPERM */
                }
                if (mouse_owner_pid != proc->pid) {
                    Process *owner = mouse_owner_pid ? process_find_by_pid(mouse_owner_pid) : NULL;
                    if (owner && !owner->exited) return (uint64_t)-16; /* -EBUSY */
                    mouse_owner_pid = proc->pid;
                    mouse_events_attach();
                }
                return (uint64_t)mouse_events_read((void *)a1, (int)max, ex);
            }

        case 416: // SYS_pointer_ctl(op, a, b) -- the pointer stream's owner
                   // (412) says what the pointer does: 1 locked (a: on/off;
                   // it stays put, only its motion is told), 2 confined to
                   // a rectangle (a: x0 | y0 << 32, b: x1 | y1 << 32,
                   // inclusive; a = b = -1: free again), 3 to a place
                   // (a: x, b: y), 4 not shown (a: hidden). Wayland's
                   // pointer constraints, for games and the like.
            {
                Process *owner = mouse_owner_pid ? process_find_by_pid(mouse_owner_pid) : NULL;
                if (!owner || owner->exited || mouse_owner_pid != proc->pid) return (uint64_t)-1; /* -EPERM */
                switch (a1) {
                case 1: mouse_pointer_lock(a2 != 0); return 0;
                case 2:
                    if ((int64_t)a2 == -1) { mouse_pointer_confine(false, 0, 0, 0, 0); return 0; }
                    mouse_pointer_confine(true, (int32_t)(uint32_t)a2, (int32_t)(uint32_t)(a2 >> 32),
                                          (int32_t)(uint32_t)a3, (int32_t)(uint32_t)(a3 >> 32));
                    return 0;
                case 3: mouse_pointer_warp((int32_t)a2, (int32_t)a3); return 0;
                case 4: mouse_pointer_hide(a2 != 0); return 0;
                default: return (uint64_t)-22; /* -EINVAL */
                }
            }

        case 411: // SYS_process_alive(pid) -- Phase 18. Lets zerp_term.c
                   // poll whether a forked-and-exec'd child (nano) has
                   // exited yet, so it knows when to leave MODE_PTY. Reads
                   // Process.exited (set by thread_exit() itself, see
                   // sched.c) rather than the process's main_thread's
                   // state, since a terminated Thread struct can already be
                   // kfree()'d by the time anything else gets a chance to
                   // look at it -- Process itself is never freed.
            {
                Process *target = process_find_by_pid((uint64_t)a1);
                if (!target) return 0; /* never existed / bogus pid -- treat as dead */
                return target->exited ? 0 : 1;
            }

        case 407: // SYS_shm_create(size) -- allocate a shared-memory
                   // segment and return an fd for it. Mapping it (via
                   // SYS_mmap's 0xFFFFFFFD branch below) into more than one
                   // process's PML4 gives real zero-copy shared memory --
                   // hand the fd to a child via ordinary fd inheritance
                   // (process_spawn(), already proven end-to-end by
                   // spawner.elf/inherited.elf) exactly like a pipe fd.
            {
                uint64_t size = a1;
                if (size == 0) return (uint64_t)-1;

                uint32_t pages = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
                extern void *pmm_alloc_contiguous(uint32_t count);
                void *phys_ptr = pmm_alloc_contiguous(pages);
                if (!phys_ptr) {
                    serial_write_string("SYS_shm_create: pmm_alloc_contiguous failed\r\n");
                    return (uint64_t)-1;
                }
                uint64_t phys_addr = (uint64_t)(uintptr_t)phys_ptr;

                /* zeroed through the kernel's direct map of RAM */
                memset(P2V(phys_addr), 0, pages * PAGE_SIZE);

                int seg_idx = -1;
                for (int i = 0; i < MAX_SHM_SEGMENTS; i++) {
                    if (g_shm_segments[i].phys_addr == 0) {
                        seg_idx = i;
                        break;
                    }
                }
                if (seg_idx == -1) {
                    serial_write_string("SYS_shm_create: out of SHM segment slots\r\n");
                    return (uint64_t)-1;
                }
                g_shm_segments[seg_idx].phys_addr = phys_addr;
                g_shm_segments[seg_idx].size      = pages * PAGE_SIZE;
                g_shm_segments[seg_idx].refcount   = 0;

                int fd = get_free_fd(fd_table);
                if (fd == -1) {
                    g_shm_segments[seg_idx].phys_addr = 0;
                    return (uint64_t)-1;
                }
                VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                memset(f, 0, sizeof(VfsFile));
                str_copy(f->node.name, "shm");
                f->node.is_dir = false;
                f->node.first_cluster = 0xFFFFFFFD; // SHM segment signature
                f->current_cluster = seg_idx;        // index into g_shm_segments[]
                if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }

                return fd;
            }

        case 5: // SYS_fstat (Linux standard) — get file status by fd
            if (disk_file(a1)) {
                struct linux_stat st;
                fill_stat_from_fd(&st, disk_file(a1));
                return copy_to_user((void *)a2, &st, sizeof st) == 0 ? 0 : (uint64_t)-14;
            }
            bkl_lock();
            {
                uint64_t fd = a1;
                struct linux_stat stv, *user_stat = &stv;

                /* stdin/stdout/stderr that were never opened: the console */
                if (std_console(proc, fd)) {
                    memset(user_stat, 0, sizeof(*user_stat));
                    user_stat->st_mode    = S_IFCHR | 0666;
                    user_stat->st_blksize = 4096;
                    user_stat->st_rdev    = ((uint64_t)5 << 8) | 0;
                    return copy_to_user((void *)a2, &stv, sizeof stv) == 0 ? 0 : (uint64_t)-14;
                }

                if (fd >= MAX_OPEN_FILES || fd_file(fd_table, fd) == NULL) {
                    return (uint64_t)-9; /* -EBADF */
                }
                fill_stat_from_fd(user_stat, fd_file(fd_table, fd));
                return copy_to_user((void *)a2, &stv, sizeof stv) == 0 ? 0 : (uint64_t)-14;
            }

        case 16: // SYS_ioctl (Linux standard) — stub for terminal/device control
            {   /* a DRM node's per-frame ioctls: outside the big lock (drm_fast()) */
                int64_t dr;
                if (drm_fast(a1, a2, a3, &dr)) return (uint64_t)dr;
                if (dsp_fast(false, a1, a2, a3, &dr)) return (uint64_t)dr;
                bkl_lock();
            }
            {
                int fd = (int)a1;
                uint64_t request = a2;
                void *argp = (void *)a3;

                /* /dev/wynhw: raw PCI for a user-space driver (kernel/hwdev.c) */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) &&
                    fd_file(fd_table, (uint64_t)fd)->node.first_cluster == DEV_HW) {
                    extern int hwdev_ioctl(uint64_t req, void *argp);
                    if (!sandbox_capable_host(proc, 17 /* CAP_SYS_RAWIO */)) return (uint64_t)-1;
                    return (uint64_t)(int64_t)hwdev_ioctl(request, argp);
                }

                /* the network interfaces by name (glibc's if_nametoindex,
                   bubblewrap bringing up a network namespace's loopback): "lo",
                   index 1, up; eth0 when the network is the host's */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) &&
                    (fd_file(fd_table, (uint64_t)fd)->node.first_cluster == USOCK_FD || fd_file(fd_table, (uint64_t)fd)->node.first_cluster == SOCK_FD_TCP ||
                     fd_file(fd_table, (uint64_t)fd)->node.first_cluster == SOCK_FD_UDP) &&
                    (request == 0x8933 || request == 0x8913 || request == 0x8914 || request == 0x8910)) {
                    uint8_t ifr[40];
                    if (copy_from_user(ifr, argp, sizeof(ifr)) != 0) return (uint64_t)-14;
                    ifr[15] = 0;
                    int idx = 0;
                    if (ifr[0] == 'l' && ifr[1] == 'o' && !ifr[2]) idx = 1;
                    else if (ifr[0] == 'e' && ifr[1] == 't' && ifr[2] == 'h' && ifr[3] == '0' && !ifr[4] && !proc->netns) idx = 2;
                    if (request == 0x8910) {                               /* SIOCGIFNAME: by index */
                        int want = *(int *)(ifr + 16);
                        const char *nm = want == 1 ? "lo" : (want == 2 && !proc->netns) ? "eth0" : NULL;
                        if (!nm) return (uint64_t)-19;
                        memset(ifr, 0, 16);
                        for (int k = 0; nm[k]; k++) ifr[k] = (uint8_t)nm[k];
                        return copy_to_user(argp, ifr, sizeof(ifr)) ? (uint64_t)-14 : 0;
                    }
                    if (!idx) return (uint64_t)-19;                         /* -ENODEV */
                    if (request == 0x8914) return 0;                       /* SIOCSIFFLAGS: as asked */
                    if (request == 0x8933) *(int *)(ifr + 16) = idx;       /* SIOCGIFINDEX */
                    else *(int16_t *)(ifr + 16) = idx == 1 ? (0x1 | 0x8 | 0x40) : (0x1 | 0x2 | 0x40 | 0x1000);
                    return copy_to_user(argp, ifr, sizeof(ifr)) ? (uint64_t)-14 : 0;
                }
                /* any fd: FIONBIO sets O_NONBLOCK (Python's setblocking() for
                   sockets), FIOCLEX/FIONCLEX the close-on-exec flag */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    (request == 0x5421 || request == 0x5451 || request == 0x5450)) {
                    if (request == 0x5451) { fd_flags[fd] |= FD_CLOEXEC; return 0; }
                    if (request == 0x5450) { fd_flags[fd] &= ~FD_CLOEXEC; return 0; }
                    int on;
                    if (copy_from_user(&on, argp, 4) != 0) return (uint64_t)-14;
                    if (on) fd_oflags[fd] |= LINUX_O_NONBLOCK; else fd_oflags[fd] &= ~LINUX_O_NONBLOCK;
                    return 0;
                }
                /* FIONREAD on a pipe: what is waiting in it (QProcess reads
                   that much; without it, a byte per wakeup -- and loses the rest) */
                if (request == 0x541B && fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    (fd_file(fd_table, (uint64_t)fd)->node.first_cluster == 0xFFFFFFFA || fd_file(fd_table, (uint64_t)fd)->node.first_cluster == 0xFFFFFFFB) &&
                    fd_file(fd_table, (uint64_t)fd)->current_cluster < MAX_PIPES && g_pipes[fd_file(fd_table, (uint64_t)fd)->current_cluster]) {
                    KPipe *p = g_pipes[fd_file(fd_table, (uint64_t)fd)->current_cluster];
                    int n = p->is_eventfd ? 8 : (int)p->count;
                    return copy_to_user(argp, &n, 4) ? (uint64_t)-14 : 0;
                }
                /* FIONREAD on a unix socket; TIOCOUTQ: nothing left unsent (a
                   send copies it all to the peer's queue) -- Firefox's Wayland
                   proxy: "Inappropriate ioctl for device", no window */
                if ((request == 0x541B || request == 0x5411) && fd >= 0 && fd < MAX_OPEN_FILES &&
                    fd_file(fd_table, (uint64_t)fd) != NULL && fd_file(fd_table, (uint64_t)fd)->node.first_cluster == USOCK_FD) {
                    int64_t n = request == 0x5411 ? 0 : usock_pending((int)fd_file(fd_table, (uint64_t)fd)->current_cluster);
                    if (n < 0) return (uint64_t)n;
                    int v = (int)n;
                    return copy_to_user(argp, &v, 4) ? (uint64_t)-14 : 0;
                }
                if ((request == 0x541B || request == 0x5411) && fd >= 0 && fd < MAX_OPEN_FILES && is_inet_fd(fd_file(fd_table, (uint64_t)fd))) {
                    VfsFile *sf = fd_file(fd_table, (uint64_t)fd);
                    int n = request == 0x5411 || sf->current_cluster == TCP_FD_NOT_CONNECTED ? 0
                          : sf->node.first_cluster == SOCK_FD_TCP ? (int)tcp_sock_avail((int)sf->current_cluster)
                          : (int)udp_socket_avail((int)sf->current_cluster);
                    return copy_to_user(argp, &n, 4) ? (uint64_t)-14 : 0;
                }
                /* FIONREAD on inotify: the bytes of events waiting (Qt's
                   QFileSystemWatcher asks first, and reads nothing at 0) */
                if (request == 0x541B && fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    fd_file(fd_table, (uint64_t)fd)->node.first_cluster == INOTIFY_FD) {
                    int n = (int)inotify_pending((int)fd_file(fd_table, (uint64_t)fd)->current_cluster);
                    return copy_to_user(argp, &n, 4) ? (uint64_t)-14 : 0;
                }
                /* DRM render/card node: straight to the virtio-gpu DRM layer
                   (hot path -- EXECBUFFER per draw batch -- so before the
                   per-call serial log below). */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    IS_DRM_DEV(fd_file(fd_table, (uint64_t)fd)->node.first_cluster)) {
                    return (uint64_t)drm_ioctl(&fd_file(fd_table, (uint64_t)fd)->current_cluster, request, a3);
                }
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    fd_file(fd_table, (uint64_t)fd)->node.first_cluster == DRM_SYNC_FD) {
                    extern int64_t i915_syncfile_ioctl(uint32_t i, uint64_t request, uint64_t argp);
                    return (uint64_t)i915_syncfile_ioctl(fd_file(fd_table, (uint64_t)fd)->current_cluster, request, a3);
                }
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    fd_file(fd_table, (uint64_t)fd)->node.first_cluster == DRM_PRIME_FD && ((request >> 8) & 0xFF) == 'b') {
                    extern int64_t i915_dmabuf_ioctl(uint32_t idx, uint64_t request, uint64_t argp);
                    return (uint64_t)i915_dmabuf_ioctl(fd_file(fd_table, (uint64_t)fd)->current_cluster, request, a3);
                }
                /* /dev/dsp: OSS ioctls to the HD Audio driver */
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    fd_file(fd_table, (uint64_t)fd)->node.first_cluster == DEV_DSP) {
                    return (uint64_t)hda_dsp_ioctl(request, a3, &fd_file(fd_table, (uint64_t)fd)->current_cluster);
                }

                {
                    char fd_str[32], req_str[32];
                    uint_to_hex(fd, fd_str);
                    uint_to_hex(request, req_str);
                    trace_str("SYS_ioctl: fd=");
                    trace_str(fd_str);
                    trace_str(" request=");
                    trace_str(req_str);
                    trace_str("\r\n");
                }

                // terminals: kernel/tty.c (TIOCGPTPEER makes an fd: here)
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL &&
                    (fd_file(fd_table, (uint64_t)fd)->node.first_cluster == PTY_FD_MASTER ||
                     fd_file(fd_table, (uint64_t)fd)->node.first_cluster == PTY_FD_SLAVE)) {
                    int idx = (int)fd_file(fd_table, (uint64_t)fd)->current_cluster;
                    bool master = fd_file(fd_table, (uint64_t)fd)->node.first_cluster == PTY_FD_MASTER;
                    if (request == 0x5421) { /* FIONBIO */
                        int on;
                        if (copy_from_user(&on, argp, 4) != 0) return (uint64_t)-14;
                        if (on) fd_oflags[fd] |= LINUX_O_NONBLOCK; else fd_oflags[fd] &= ~LINUX_O_NONBLOCK;
                        return 0;
                    }
                    if (request == 0x5441) { /* TIOCGPTPEER(flags) */
                        if (!master) return (uint64_t)-25;
                        return (uint64_t)(int64_t)pty_new_fd(fd_table, fd_flags, fd_oflags, idx, false, (int)a3);
                    }
                    return (uint64_t)pty_ioctl(idx, master, request, a3);
                }

                // Handle Framebuffer ioctl queries
                if (fd >= 0 && fd < MAX_OPEN_FILES && fd_file(fd_table, (uint64_t)fd) != NULL && fd_file(fd_table, (uint64_t)fd)->node.first_cluster == 0xFFFFFFF0) {
                    if (request == 0x4600) { // FBIOGET_VSCREENINFO
                        struct fb_var_screeninfo {
                            uint32_t xres;
                            uint32_t yres;
                            uint32_t xres_virtual;
                            uint32_t yres_virtual;
                            uint32_t xoffset;
                            uint32_t yoffset;
                            uint32_t bits_per_pixel;
                            uint32_t grayscale;
                            struct {
                                uint32_t offset;
                                uint32_t length;
                                uint32_t msb_right;
                            } red, green, blue, transp;
                            uint32_t nonstd;
                            uint32_t activate;
                            uint32_t height;
                            uint32_t width;
                            uint32_t accel_flags;
                            uint32_t pixclock;
                            uint32_t left_margin;
                            uint32_t right_margin;
                            uint32_t upper_margin;
                            uint32_t lower_margin;
                            uint32_t hsync_len;
                            uint32_t vsync_len;
                            uint32_t sync;
                            uint32_t vmode;
                            uint32_t rotate;
                            uint32_t colorspace;
                            uint32_t reserved[4];
                        } *vinfo = (struct fb_var_screeninfo *)argp;
                        if (vinfo && g_boot_info) {
                            if (!user_prepare_write(a3, sizeof(*vinfo))) return (uint64_t)-14;
                            memset(vinfo, 0, sizeof(*vinfo));
                            vinfo->xres = g_boot_info->fb_width;
                            vinfo->yres = g_boot_info->fb_height;
                            vinfo->xres_virtual = g_boot_info->fb_width;
                            vinfo->yres_virtual = g_boot_info->fb_height;
                            vinfo->xoffset = 0;
                            vinfo->yoffset = 0;
                            vinfo->bits_per_pixel = 32;
                            vinfo->grayscale = 0;
                            return 0;
                        }
                    }
                    else if (request == 0x4602) { // FBIOGET_FSCREENINFO
                        struct fb_fix_screeninfo {
                            char id[16];
                            uint64_t smem_start;
                            uint32_t smem_len;
                            uint32_t type;
                            uint32_t type_aux;
                            uint32_t visual;
                            uint16_t xpanstep;
                            uint16_t ypanstep;
                            uint16_t ywrapstep;
                            uint32_t line_length;
                            uint64_t mmio_start;
                            uint32_t mmio_len;
                            uint32_t accel;
                            uint16_t capabilities;
                            uint16_t reserved[2];
                        } *finfo = (struct fb_fix_screeninfo *)argp;
                        if (finfo && g_boot_info) {
                            if (!user_prepare_write(a3, sizeof(*finfo))) return (uint64_t)-14;
                            memset(finfo, 0, sizeof(*finfo));
                            // Set ID
                            finfo->id[0] = 'f'; finfo->id[1] = 'b'; finfo->id[2] = '0';
                            extern uint64_t fb_active_phys_addr(void);
                            finfo->smem_start = fb_active_phys_addr();
                            finfo->smem_len = g_boot_info->fb_pitch * g_boot_info->fb_height;
                            finfo->type = 0; // FB_TYPE_PACKED_PIXELS
                            finfo->visual = 2; // FB_VISUAL_TRUECOLOR
                            finfo->line_length = g_boot_info->fb_pitch;
                            return 0;
                        }
                    }
                    return (uint64_t)-22; /* -EINVAL */
                }

                if (a1 <= 2) {
                    return (uint64_t)-25; /* -ENOTTY */
                }

                return (uint64_t)-25;
            }

        case 19: // SYS_readv (Linux standard) — scatter read
            {
                int64_t fr;
                if (file_fast_v(false, a1, a2, a3, &fr)) return (uint64_t)fr;
                bkl_lock();
                /* up to Linux's 1024 entries: sixty-four at a time */
                if ((int)a3 > IOV_MAX_LOCAL && (int)a3 <= 1024) {
                    uint64_t total = 0;
                    for (int at = 0; at < (int)a3; at += IOV_MAX_LOCAL) {
                        int n = (int)a3 - at < IOV_MAX_LOCAL ? (int)a3 - at : IOV_MAX_LOCAL;
                        struct { uint64_t base, len; } part[IOV_MAX_LOCAL];
                        uint64_t want = 0;
                        if (copy_from_user(part, (const void *)(a2 + (uint64_t)at * 16), (uint64_t)n * 16) != 0)
                            return total ? total : (uint64_t)-14;
                        for (int i = 0; i < n; i++) want += part[i].len;
                        int64_t r = (int64_t)syscall_dispatcher(19, a1, a2 + (uint64_t)at * 16, (uint64_t)n, 0, 0, regs);
                        if (r < 0) return total ? total : (uint64_t)r;
                        total += (uint64_t)r;
                        if ((uint64_t)r < want) break;
                    }
                    return total;
                }
                struct iovec { void *iov_base; size_t iov_len; };
                int iovcnt = (int)a3;
                if (iovcnt < 0 || iovcnt > IOV_MAX_LOCAL) return (uint64_t)-22; /* -EINVAL */

                struct iovec kiov[IOV_MAX_LOCAL];
                if (iovcnt > 0 && copy_from_user(kiov, (const void *)a2, (uint64_t)iovcnt * sizeof(struct iovec)) != 0) {
                    return (uint64_t)-14; /* -EFAULT */
                }
                /* Validate + resolve COW on every destination up front --
                   vfs_read() below writes straight into iov_base, so this
                   needs the same "prepare" treatment as SYS_read's buffer. */
                for (int i = 0; i < iovcnt; i++) {
                    if (kiov[i].iov_base && kiov[i].iov_len > 0 &&
                        !user_prepare_write((uint64_t)(uintptr_t)kiov[i].iov_base, kiov[i].iov_len)) {
                        return (uint64_t)-14; /* -EFAULT */
                    }
                }

                size_t total_read = 0;
                if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) {
                    return (uint64_t)-9; /* -EBADF */
                }
                if (is_kobj_fd(fd_file(fd_table, a1))) {
                    UIoVecW v[IOV_MAX_LOCAL];
                    for (int i = 0; i < iovcnt; i++) {
                        v[i].base = (uint8_t *)kiov[i].iov_base;
                        v[i].len = kiov[i].iov_base ? kiov[i].iov_len : 0;
                    }
                    return (uint64_t)kobj_readv(fd_file(fd_table, a1), fd_oflags[a1], v, iovcnt);
                }
                /* Everything else: one read() per entry (pipes/PTYs/TCP get
                   their own paths instead of vfs_read()); stop at the first
                   short read so a blocking source isn't waited on twice. */
                for (int i = 0; i < iovcnt; i++) {
                    if (kiov[i].iov_base && kiov[i].iov_len > 0) {
                        int64_t nread = (int64_t)syscall_dispatcher(0, a1, (uint64_t)(uintptr_t)kiov[i].iov_base,
                                                                    kiov[i].iov_len, 0, 0, regs);
                        if (nread < 0) return total_read ? total_read : (uint64_t)nread;
                        total_read += (size_t)nread;
                        if ((size_t)nread < kiov[i].iov_len) break; /* short read */
                    }
                }
                return total_read;
            }

        case 21:  // SYS_access (Linux standard) — check file accessibility
        case 269: // SYS_faccessat(dirfd, path, mode)
        case 439: // SYS_faccessat2(dirfd, path, mode, flags)
            {
                int adirfd = num == 21 ? AT_FDCWD_ : (int)a1;
                if (num != 21) { a1 = a2; a2 = a3; }
                PATH_BUF(path);
                int64_t pe = user_path_at(adirfd, a1, path);
                if (pe < 0) return (uint64_t)pe;
                /* (two looks at names: only a change in between would matter, and that is any program's race) */
                VfsStat vst;
                if (!vfs_stat(path, &vst)) return (uint64_t)-2; /* -ENOENT */
                return vfs_may_access(path, (uint32_t)a2 & 7) ? 0 : (uint64_t)-13; /* -EACCES */
            }

        case 72: // SYS_fcntl (Linux standard) — file descriptor control
            {
                uint64_t fd = a1;
                int cmd = (int)a2;
                std_materialize(proc, fd);
                VfsFile *file HELD = fd_hold(proc, fd);

                /* stdin/stdout/stderr are always valid */
                if (fd > 2 && !file) {
                    return (uint64_t)-9; /* -EBADF */
                }

                switch (cmd) {
                    case 1031: /* F_SETPIPE_SZ: one size here, the usual one */
                    case 1032: /* F_GETPIPE_SZ */
                        if (!file || (file->node.first_cluster != 0xFFFFFFFA &&
                                              file->node.first_cluster != 0xFFFFFFFB)) return (uint64_t)-9;
                        return PIPE_CAP;
                    case 1033: /* F_ADD_SEALS */
                    case 1034: /* F_GET_SEALS */
                        if (!file || file->node.first_cluster != MEMFD_FD)
                            return (uint64_t)-22;   /* -EINVAL: not a memfd */
                        if (cmd == 1034) return (uint64_t)memfd_get_seals((int)file->current_cluster);
                        if ((fd_oflags[fd] & 3) == LINUX_O_RDONLY) return (uint64_t)-1;   /* -EPERM */
                        return (uint64_t)memfd_add_seals((int)file->current_cluster, (uint32_t)a3);
                    case F_GETFD:
                        return (fd < MAX_OPEN_FILES) ? fd_flags[fd] : 0;
                    case F_SETFD:
                        if (fd < MAX_OPEN_FILES) fd_flags[fd] = (uint32_t)a3;
                        return 0;
                    case F_GETFL:
                        return (fd < MAX_OPEN_FILES) ? fd_oflags[fd] : LINUX_O_RDONLY;
                    case F_SETFL:
                        /* Linux semantics: only status flags change; the
                           access mode (low 2 bits) is fixed at open time. */
                        if (fd < MAX_OPEN_FILES) fd_oflags[fd] = (fd_oflags[fd] & 3) | ((uint32_t)a3 & ~3u);
                        return 0;
                    case F_DUPFD:
                    case 1030: /* F_DUPFD_CLOEXEC */ {
                        /* Find first free fd >= a3. A real copy of the
                           wrapper (never an alias: close() frees the
                           wrapper, which left the other fd dangling). */
                        if (!file) return (uint64_t)-9; /* -EBADF */
                        int min_fd = (int)a3;
                        if (min_fd < 0) min_fd = 0;
                        for (int i = min_fd; i < MAX_OPEN_FILES; i++) {
                            if (i <= 2 && !(proc->std_closed & (1u << i))) continue;
                            if (fd_table[i] == NULL && i != (int)fd) {
                                VfsFile *copy = kfile_dup(file);
                                if (!copy) return (uint64_t)-12; /* -ENOMEM */
                                uint64_t tf = spin_lock_irqsave(&g_fdtab_lock);
                                bool put = !fd_table[i];             /* (taken meanwhile: the next one) */
                                if (put) fd_table[i] = copy;
                                spin_unlock_irqrestore(&g_fdtab_lock, tf);
                                if (!put) { kfile_close(copy); continue; }
                                fd_flags[i] = (cmd == 1030) ? FD_CLOEXEC : 0;
                                fd_oflags[i] = fd_oflags[fd];
                                return i;
                            }
                        }
                        return (uint64_t)-24; /* -EMFILE */
                    }
                    case 5:   /* F_GETLK */
                    case 6:   /* F_SETLK */
                    case 7:   /* F_SETLKW */
                    case 36:  /* F_OFD_GETLK */
                    case 37:  /* F_OFD_SETLK */
                    case 38:  /* F_OFD_SETLKW */
                        /* record locks (plock_fcntl); stdin/out/err as
                           not-yet-materialized: nothing to lock */
                        if (!file) return (uint64_t)-9;
                        return (uint64_t)plock_fcntl(file, cmd, a3);
                    default:
                        return 0; /* Stub: unknown fcntl commands (F_SETLK & co.) succeed silently */
                }
            }

        case 79: // SYS_getcwd (Linux standard) — get current working directory
            {
                KStr *cwd = kstr_read(&proc->cwd);
                uint64_t len = (cwd ? cwd->len : 1) + 1, r = len;   /* the raw syscall returns the length */
                if (!a1 || a2 < len) r = (uint64_t)-34; /* -ERANGE */
                else if (copy_to_user((void *)a1, cwd ? cwd->s : "/", len) != 0) r = (uint64_t)-14; /* -EFAULT */
                kstr_put(cwd);
                return r;
            }

        case 97: // SYS_getrlimit (Linux standard) — stub
        case 302: // SYS_prlimit64
            {
                /* prlimit64(pid, resource, new, old): report the limits this
                   kernel really has. It used to answer 1 MB for EVERY
                   resource, so RLIMIT_NOFILE said 1048576 while the fd table
                   holds MAX_OPEN_FILES -- programs that close "all" fds or
                   size tables by it did a million times too much work.
                   Setting limits is accepted but not enforced. */
                struct rlimit64 {
                    uint64_t rlim_cur;
                    uint64_t rlim_max;
                };
                const uint64_t INF = ~0ULL;
                /* getrlimit(resource, old) vs prlimit64(pid, resource, new, old) */
                int      res  = (num == 97) ? (int)a1 : (int)a2;
                uint64_t newp = (num == 97) ? 0 : a3;
                uint64_t oldp = (num == 97) ? a2 : a4;
                if (res < 0 || res >= 16) return (uint64_t)-22; /* -EINVAL */
                if (newp) {
                    struct rlimit64 ignored;
                    if (copy_from_user(&ignored, (const void *)newp, sizeof(ignored)) != 0)
                        return (uint64_t)-14;
                }
                if (oldp) {
                    struct rlimit64 lim, *out = &lim;
                    switch (res) {
                    case 3:  out->rlim_cur = 8ULL << 20; out->rlim_max = INF; break;      /* RLIMIT_STACK */
                    case 7:  out->rlim_cur = out->rlim_max = MAX_OPEN_FILES; break;       /* RLIMIT_NOFILE */
                    case 4:  out->rlim_cur = 0; out->rlim_max = INF; break;               /* RLIMIT_CORE */
                    case 13: out->rlim_cur = out->rlim_max = (uint64_t)(20 - (proc->uid ? NICE_USER : -20)); break;   /* RLIMIT_NICE */
                    case 14: out->rlim_cur = out->rlim_max = proc->uid ? RT_PRIO_USER : 99; break;   /* RLIMIT_RTPRIO */
                    case 8:  out->rlim_cur = out->rlim_max = proc->uid ? MLOCK_USER_MAX : INF; break;      /* RLIMIT_MEMLOCK */
                    default: out->rlim_cur = out->rlim_max = INF; break;
                    }
                    if (copy_to_user((void *)oldp, &lim, sizeof lim) != 0) return (uint64_t)-14; /* -EFAULT */
                }
                return 0;
            }

        /* ids as the process's user namespace sees them (kernel/sandbox.c) */
        case 102: return uid_to_ns(proc, proc->ruid);   // SYS_getuid
        case 107: return uid_to_ns(proc, proc->uid);    // SYS_geteuid
        case 104: return gid_to_ns(proc, proc->rgid);   // SYS_getgid
        case 108: return gid_to_ns(proc, proc->gid);    // SYS_getegid

        case 117: // SYS_setresuid(r, e, s) / 119 SYS_setresgid: -1 keeps one
        case 119:
            {
                bool g = num == 119;
                uint32_t *r = g ? &proc->rgid : &proc->ruid, *e = g ? &proc->gid : &proc->uid,
                         *sv = g ? &proc->sgid : &proc->suid;
                uint32_t nr = (uint32_t)a1, ne = (uint32_t)a2, ns = (uint32_t)a3;
                /* ids of our user namespace -> real ones; unmapped: EINVAL */
                {
                    uint32_t *w[3] = { &nr, &ne, &ns };
                    for (int k = 0; k < 3; k++) {
                        if (*w[k] == (uint32_t)-1) continue;
                        *w[k] = g ? gid_from_ns(proc, *w[k]) : uid_from_ns(proc, *w[k]);
                        if (*w[k] == (uint32_t)-1) return (uint64_t)-LNX_EINVAL;
                    }
                }
                if (proc->uid != 0) {
                    /* unprivileged: only to ids it already has */
                    uint32_t ok[3] = { *r, *e, *sv };
                    uint32_t want[3] = { nr, ne, ns };
                    for (int k = 0; k < 3; k++)
                        if (want[k] != (uint32_t)-1 && want[k] != ok[0] && want[k] != ok[1] && want[k] != ok[2])
                            return (uint64_t)-1;   /* -EPERM */
                }
                if (nr != (uint32_t)-1) *r = nr;
                if (ne != (uint32_t)-1) *e = ne;
                if (ns != (uint32_t)-1) *sv = ns;
                return 0;
            }

        case 118: // SYS_getresuid(r*, e*, s*) / 120 SYS_getresgid
        case 120:
            {
                bool g = num == 120;
                uint32_t v[3] = { g ? proc->rgid : proc->ruid, g ? proc->gid : proc->uid, g ? proc->sgid : proc->suid };
                for (int k = 0; k < 3; k++) v[k] = g ? gid_to_ns(proc, v[k]) : uid_to_ns(proc, v[k]);
                uint64_t up[3] = { a1, a2, a3 };
                for (int k = 0; k < 3; k++)
                    if (up[k] && copy_to_user((void *)up[k], &v[k], 4) != 0) return (uint64_t)-14;
                return 0;
            }

        case 113: // SYS_setreuid(r, e) / 114 SYS_setregid: setres*() without the saved one
        case 114:
            {
                bool g = num == 114;
                uint32_t nr = (uint32_t)a1, ne = (uint32_t)a2;
                uint32_t old_r = g ? gid_to_ns(proc, proc->rgid) : uid_to_ns(proc, proc->ruid);
                /* the saved id follows the effective one when the real one is set
                   or the effective one becomes something other than the real */
                uint32_t ns = (nr != (uint32_t)-1 || (ne != (uint32_t)-1 && ne != old_r))
                              ? (ne != (uint32_t)-1 ? ne : (g ? gid_to_ns(proc, proc->gid) : uid_to_ns(proc, proc->uid))) : (uint32_t)-1;
                return syscall_dispatcher(g ? 119 : 117, nr, ne, ns, 0, 0, regs);
            }

        case 106: // SYS_setgid(gid): root sets all three, others only the effective one
            {
                uint32_t ng = gid_from_ns(proc, (uint32_t)a1);
                if (ng == (uint32_t)-1) return (uint64_t)-LNX_EINVAL;
                if (proc->uid == 0) { proc->gid = proc->rgid = proc->sgid = ng; return 0; }
                if (ng != proc->rgid && ng != proc->sgid) return (uint64_t)-1;
                proc->gid = ng;
                return 0;
            }

        case 115: // SYS_getgroups(size, list)
            {
                if ((int64_t)a1 < 0) return (uint64_t)-22;
                if (a1 == 0) return proc->ngroups;
                if (a1 < proc->ngroups) return (uint64_t)-22;
                uint32_t vg[32];
                for (uint32_t k = 0; k < proc->ngroups; k++) vg[k] = gid_to_ns(proc, proc->groups[k]);
                if (proc->ngroups && copy_to_user((void *)a2, vg, proc->ngroups * 4) != 0) return (uint64_t)-14;
                return proc->ngroups;
            }

        case 116: // SYS_setgroups(size, list): root only
            {
                if (proc->uid != 0 || sandbox_setgroups_denied(proc)) return (uint64_t)-1;
                if (a1 > 32) return (uint64_t)-22;
                uint32_t g[32];
                if (a1 && copy_from_user(g, (const void *)a2, a1 * 4) != 0) return (uint64_t)-14;
                memcpy(proc->groups, g, a1 * 4);
                proc->ngroups = (uint32_t)a1;
                return 0;
            }

        case 61: // SYS_wait4(pid, int *wstatus, options, struct rusage *)
            {

                int options = (int)a3;
                if (options & ~(1 | 2 | 8 | 0x20000000 | 0x40000000 | (int)0x80000000)) return (uint64_t)-LNX_EINVAL;
                if (a2 && !user_probe_write(a2, sizeof(int))) return (uint64_t)-14;
                if (a4 && !user_probe_write(a4, 144)) return (uint64_t)-14;
                Process *c = NULL;
                int64_t wp = (int64_t)a1;
                if (wp > 0 || wp < -1) {          /* a pid / a group of our namespace */
                    uint64_t g = pid_from_ns((uint64_t)(wp > 0 ? wp : -wp), proc);
                    if (!g) return (uint64_t)-10;  /* -ECHILD */
                    wp = wp > 0 ? (int64_t)g : -(int64_t)g;
                }
                int64_t r = do_wait(wp, (options & 1) /* WNOHANG */, true, &c);
                if (r > 0) {
                    /* (it slept: another thread may have unmapped them) */
                    static const uint8_t none[144];               /* no resource accounting */
                    if (a2 && copy_to_user((void *)(uintptr_t)a2, &c->wait_status, sizeof(int))) return (uint64_t)-14;
                    if (a4 && copy_to_user((void *)(uintptr_t)a4, none, sizeof none)) return (uint64_t)-14;
                    r = (int64_t)pid_to_ns((uint64_t)r, proc);
                }
                return (uint64_t)r;
            }

        case 247: // SYS_waitid(idtype, id, siginfo_t *, options, struct rusage *)
            {
                int options = (int)a4;
                if (!(options & (4 | 2 | 8))) return (uint64_t)-LNX_EINVAL; /* WEXITED|WSTOPPED|WCONTINUED */
                int64_t pid;
                if (a1 == 0)      pid = -1;                                   /* P_ALL */
                else if (a1 == 1) {                                          /* P_PID */
                    if ((int64_t)a2 <= 0) return (uint64_t)-LNX_EINVAL;
                    pid = (int64_t)pid_from_ns(a2, proc);
                    if (!pid) return (uint64_t)-10;                          /* -ECHILD */
                }
                else if (a1 == 2) {                                          /* P_PGID */
                    pid = a2 ? -(int64_t)pid_from_ns(a2, proc) : 0;
                    if (a2 && !pid) return (uint64_t)-10;
                }
                else return (uint64_t)-LNX_EINVAL;                            /* P_PIDFD: not supported */
                if (a3 && !user_probe_write(a3, 128)) return (uint64_t)-14;
                if (a5 && !user_probe_write(a5, 144)) return (uint64_t)-14;
                if (!(options & 4)) {
                    /* only stopped/continued children asked for: none ever are */
                    Process *dummy = NULL;
                    int64_t any = do_wait(pid, true, false, &dummy);
                    if (any < 0) return (uint64_t)any;
                    static const uint8_t zero[128];
                    if (a3 && copy_to_user((void *)(uintptr_t)a3, zero, sizeof zero)) return (uint64_t)-14;
                    return 0;
                }
                Process *c = NULL;
                int64_t r = do_wait(pid, (options & 1) /* WNOHANG */,
                                    !(options & 0x01000000) /* WNOWAIT */, &c);
                if (r < 0) return (uint64_t)r;
                if (a3) {
                    int32_t si[32];
                    memset(si, 0, sizeof si);
                    if (r > 0) {
                        bool killed = (c->wait_status & 0x7F) != 0;
                        si[0] = 17;                                   /* si_signo = SIGCHLD */
                        si[2] = killed ? 2 : 1;                       /* si_code: CLD_KILLED / CLD_EXITED */
                        si[4] = (int32_t)pid_to_ns(c->pid, proc);    /* si_pid */
                        si[5] = (int32_t)uid_to_ns(proc, c->uid);     /* si_uid */
                        si[6] = killed ? (c->wait_status & 0x7F)      /* si_status */
                                       : ((c->wait_status >> 8) & 0xFF);
                    }
                    if (copy_to_user((void *)(uintptr_t)a3, si, sizeof si)) return (uint64_t)-14;
                }
                static const uint8_t none[144];
                if (a5 && copy_to_user((void *)(uintptr_t)a5, none, sizeof none)) return (uint64_t)-14;
                return 0;
            }

        case 62: // SYS_kill(pid, sig)
            {
                int64_t pid = (int64_t)a1;
                int sig = (int)a2;
                if (sig < 0 || sig > 64) return (uint64_t)-LNX_EINVAL;
                if (pid > 0) {
                    uint64_t gp = pid_from_ns((uint64_t)pid, proc);
                    Process *p = gp ? process_find_by_pid(gp) : NULL;
                    if (!p || p->reaped) return (uint64_t)-LNX_ESRCH;
                    SigInfoK si = sender_info(0 /* SI_USER */);
                    return (uint64_t)signal_process(p, sig, &si);
                }
                /* groups (0: ours, < -1: -pid) and -1 (everyone we may
                   signal except init-ish pid 0/1 and ourselves) -- of what
                   our pid namespace holds */
                uint64_t grp = pid == 0 ? proc->pgid : pid_from_ns((uint64_t)(-pid), proc);
                bool any = false, perm = false;
                for (Process *p = process_list_head(); p; p = p->next) {
                    if (p->pid == 0 || p->reaped) continue;
                    if (!pid_to_ns(p->pid, proc)) continue;
                    if (pid == -1) {
                        if (pid_to_ns(p->pid, proc) == 1 || p == proc) continue;
                    } else if (p->pgid != grp) {
                        continue;
                    }
                    any = true;
                    SigInfoK si = sender_info(0 /* SI_USER */);
                    if (signal_process(p, sig, &si) == 0) perm = true;
                }
                if (!any) return (uint64_t)-LNX_ESRCH;
                return perm ? 0 : (uint64_t)-LNX_EPERM;
            }

        case 109: // SYS_setpgid(pid, pgid)
            {
                Process *p = a1 ? process_find_by_pid(pid_from_ns(a1, proc)) : proc;
                if (!p || p->reaped || (a1 && !pid_from_ns(a1, proc))) return (uint64_t)-LNX_ESRCH;
                if (p != proc && p->ppid != proc->pid) return (uint64_t)-LNX_ESRCH; /* self or a child */
                if ((int64_t)a2 < 0) return (uint64_t)-LNX_EINVAL;
                if (p->sid != proc->sid) return (uint64_t)-LNX_EPERM;
                if (p->pid == p->sid) return (uint64_t)-LNX_EPERM;                 /* session leader */
                uint64_t gp = a2 ? pid_from_ns(a2, proc) : p->pid;
                if (!gp) return (uint64_t)-LNX_EPERM;
                p->pgid = gp;
                return 0;
            }

        case 121: // SYS_getpgid(pid)
            {
                Process *p = a1 ? process_find_by_pid(pid_from_ns(a1, proc)) : proc;
                if (!p || p->reaped || (a1 && !pid_from_ns(a1, proc))) return (uint64_t)-LNX_ESRCH;
                return pid_to_ns(p->pgid, proc);
            }

        case 111: // SYS_getpgrp
            return pid_to_ns(proc->pgid, proc);

        case 112: // SYS_setsid
            if (proc->pgid == proc->pid) return (uint64_t)-LNX_EPERM; /* already a group leader */
            proc->sid = proc->pgid = proc->pid;
            pty_detach(proc);   /* a new session starts without a terminal */
            return pid_to_ns(proc->sid, proc);

        case 124: // SYS_getsid(pid)
            {
                Process *p = a1 ? process_find_by_pid(pid_from_ns(a1, proc)) : proc;
                if (!p || p->reaped || (a1 && !pid_from_ns(a1, proc))) return (uint64_t)-LNX_ESRCH;
                return pid_to_ns(p->sid, proc);
            }

        case 58: // SYS_vfork: clone(CLONE_VM | CLONE_VFORK | SIGCHLD)
            return syscall_dispatcher(56, 0x00000100 | 0x00004000 | 17, 0, 0, 0, 0, regs);

        case 110: // SYS_getppid (0: the parent is outside our pid namespace)
            return pid_to_ns(sched_current()->proc->ppid, proc);

        case 186: // SYS_gettid
            {
                Thread *curr = sched_current();
                return curr ? pid_to_ns(curr->id, proc) : 1;
            }

        case 228: // SYS_clock_gettime
            {
                struct timespec {
                    int64_t tv_sec;
                    int64_t tv_nsec;
                };
                if (a2) {
                    /* the TSC clock (nanoseconds; kernel/sched.c).
                       CLOCK_REALTIME (0), its _COARSE (5) and TAI (11):
                       wall-clock UTC from the CMOS RTC read at boot (see
                       kernel/rtc.c). Everything else (CLOCK_MONOTONIC=1,
                       etc.) is uptime, matching Linux: monotonic clocks
                       never jump with wall-clock adjustments. Outside the
                       big kernel lock (syscall_lock()). */
                    int clk = (int)a1;
                    uint64_t ns = (clk == 0 || clk == 5 || clk == 11) ? rtc_get_unix_time_ns()
                                                                      : sched_clock_ns();
                    struct timespec ts = { (int64_t)(ns / 1000000000ULL), (int64_t)(ns % 1000000000ULL) };
                    if (copy_to_user((void *)a2, &ts, sizeof(ts)) != 0) return (uint64_t)-14; /* -EFAULT */
                }
                return 0;
            }
        case 201: // SYS_time (legacy, some programs call this directly
                   // instead of clock_gettime) -- real wall-clock UTC.
            {
                int64_t now = (int64_t)rtc_get_unix_time();
                if (a1 && copy_to_user((void *)a1, &now, sizeof(now)) != 0) return (uint64_t)-14; /* -EFAULT */
                return (uint64_t)now;
            }
        case 217: // SYS_getdents64 (Linux standard)
            {
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) {
                    return (uint64_t)-9; /* -EBADF */
                }
                if (!disk_file(a1)) bkl_lock();
                if (a3 != 0 && !user_probe_write(a2, a3)) {
                    return (uint64_t)-14; /* -EFAULT */
                }
                if (fd_file(fd_table, (uint64_t)fd)->node.first_cluster == PROCDIR_FD) {
                    /* a /proc directory: ".", "..", and for .../fd the open
                       descriptors (Python's subprocess and xargs close what
                       they list there); the offset counts entries */
                    VfsFile *pf = fd_file(fd_table, (uint64_t)fd);
                    const char *nm = pf->node.name;
                    uint32_t nl = 0;
                    while (nm[nl]) nl++;
                    bool fds = nl >= 3 && nm[nl - 3] == '/' && nm[nl - 2] == 'f' && nm[nl - 1] == 'd';
                    /* /proc itself: its files, then the PIDs (kernel/procfs.c);
                       /proc/PID: the process's files */
                    static const char *const root_names[] = { "self", "thread-self", "meminfo", "cpuinfo", "stat",
                                                              "uptime", "loadavg", "mounts", "sys" };
                    static const uint8_t root_types[] = { 10, 10, 8, 8, 8, 8, 8, 8, 4 };
                    static const char *const pid_names[] = { "cmdline", "comm", "stat", "statm", "status", "exe", "fd", "ns", "task" };
                    static const uint8_t pid_types[] = { 8, 8, 8, 8, 8, 10, 4, 4, 4 };
                    const uint32_t nroot = sizeof(root_names) / sizeof(root_names[0]);
                    const uint32_t npid = sizeof(pid_names) / sizeof(pid_names[0]);
                    bool root = str_compare(nm, "/proc") == 0 || str_compare(nm, "/proc/") == 0;
                    const char *prest = NULL;
                    Process *dp = root || fds ? NULL : procfs_target(nm, &prest);
                    bool piddir = dp && prest && !*prest;
                    /* .../task: one directory per thread (kernel/procfs.c) */
                    extern int procfs_task_path(const Process *p, const char *rest, uint64_t *tid);
                    extern uint32_t procfs_threads(const Process *p, uint64_t *tids, uint32_t max);
                    bool taskdir = dp && prest && procfs_task_path(dp, prest, NULL) == 1;
                    uint64_t tids[128];
                    uint32_t ntid = taskdir ? procfs_threads(dp, tids, 128) : 0;
                    if (ntid > 128) ntid = 128;
                    /* .../fd: that process's table (self: ours) */
                    VfsFile **ft = fd_table;
                    bool break_fds = false;   /* (an exited one: none) */
                    Process *fp = fds ? procfs_target(nm, NULL) : NULL;
                    if (fds) { if (fp && !fp->exited) ft = fp->fd_table; else if (fp) break_fds = true; }
                    const uint32_t room = a3 < 32768 ? (uint32_t)a3 : 32768;
                    uint8_t *out = (uint8_t *)kmalloc(room ? room : 1);
                    if (!out) return (uint64_t)-12;
                    uint32_t used = 0;
                    bool tight = false;       /* no room for even one */
                    for (;;) {
                        uint32_t idx = pf->offset;
                        char name[24];
                        uint8_t type = 4;                              /* DT_DIR */
                        if (idx == 0) { name[0] = '.'; name[1] = 0; }
                        else if (idx == 1) { name[0] = '.'; name[1] = '.'; name[2] = 0; }
                        else if (root && idx < 2 + nroot) {
                            str_copy(name, root_names[idx - 2]);
                            type = root_types[idx - 2];
                        } else if (root) {
                            /* the offset past the names is "the PIDs from here" */
                            uint64_t pid = procfs_next_pid(idx - (2 + nroot));
                            if (!pid || pid > 0x7FFFFFF0u) break;
                            idx = 2 + nroot + (uint32_t)pid;
                            pf->offset = idx;
                            uint_to_str(pid, name);
                        } else if (piddir && idx < 2 + npid) {
                            str_copy(name, pid_names[idx - 2]);
                            type = pid_types[idx - 2];
                        } else if (taskdir) {
                            if (idx - 2 >= ntid) break;
                            uint_to_str(tids[idx - 2], name);
                        } else if (fds) {
                            int k = (int)idx - 2;
                            uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
                            if (fp) ft = fp->fd_table;     /* (it may go meanwhile) */
                            while (k < MAX_OPEN_FILES && (break_fds || !ft[k])) k++;
                            spin_unlock_irqrestore(&g_fdtab_lock, fl);
                            if (k >= MAX_OPEN_FILES) break;
                            pf->offset = (uint32_t)(k + 2);
                            idx = pf->offset;
                            char d[8]; int dn = 0, v = k;
                            do { d[dn++] = (char)('0' + v % 10); v /= 10; } while (v);
                            int q = 0;
                            while (dn) name[q++] = d[--dn];
                            name[q] = 0;
                            type = 10;                                 /* DT_LNK */
                        } else {
                            break;
                        }
                        uint32_t len = 0;
                        while (name[len]) len++;
                        uint32_t rec = (19 + len + 1 + 7) & ~7u;
                        if (used + rec > room) { tight = !used; break; }
                        uint8_t *e = out + used;
                        memset(e, 0, rec);
                        uint64_t ino = 0x70000000ULL + idx, off = idx + 1;
                        memcpy(e, &ino, 8);
                        memcpy(e + 8, &off, 8);
                        *(uint16_t *)(e + 16) = (uint16_t)rec;
                        e[18] = type;
                        memcpy(e + 19, name, len + 1);
                        used += rec;
                        pf->offset = idx + 1;
                    }
                    const bool bad = used && copy_to_user((void *)a2, out, used) != 0;
                    kfree(out);
                    return bad ? (uint64_t)-14 : tight ? (uint64_t)-22 : used;
                }
                /* into a buffer of ours first: a page of the caller's may have
                   to be fetched, and that waits for locks not to be waited for
                   with the filesystem's held */
                uint32_t cap = a3 < 32768 ? (uint32_t)a3 : 32768;
                uint8_t *out = (uint8_t *)kmalloc(cap ? cap : 1);
                if (!out) return (uint64_t)-12;
                int64_t got = vfs_getdents(fd_file(fd_table, (uint64_t)fd), out, cap);
                if (got > 0 && copy_to_user((void *)a2, out, (uint64_t)got) != 0) got = -14;
                kfree(out);
                return (uint64_t)got;
            }

        case 257: // SYS_openat (Linux standard) — open relative to dirfd
            {
                PATH_BUF(path);
                int64_t pe = user_path_at((int)a1, a2, path);
                if (pe < 0) return (uint64_t)pe;
                trace_str("Syscall: openat path: ");
                trace_str(path);
                trace_str("\r\n");

                int linux_flags = (int)a3;
                uint32_t vfs_flags = 0;
                if ((linux_flags & 3) == 0) vfs_flags |= 0x01; // VFS_O_READ
                if ((linux_flags & 3) == 1) vfs_flags |= 0x02; // VFS_O_WRITE
                if ((linux_flags & 3) == 2) vfs_flags |= (0x01 | 0x02);
                if (linux_flags & 0100) vfs_flags |= 0x04; // VFS_O_CREATE
                if (linux_flags & 01000) vfs_flags |= 0x10; // VFS_O_TRUNC
                if (linux_flags & 02000) vfs_flags |= 0x08; // VFS_O_APPEND

                int fd = get_free_fd(fd_table);
                if (fd == -1) return (uint64_t)-24; /* -EMFILE */
                if (path_on_disk(path))
                    return (uint64_t)open_file(path, linux_flags, vfs_flags, (uint32_t)a4, fd);

                bool is_mounts = str_compare(path, "/proc/self/mounts") == 0 ||
                                 str_compare(path, "/proc/mounts") == 0 ||
                                 str_compare(path, "/etc/mtab") == 0;
                bool is_minfo = str_compare(path, "/proc/self/mountinfo") == 0;
                const char *sys_text = proc_sys_text(path);
                /* the GPU's clock asked for (drivers/gpu/i915.c), as Linux's
                   i915 file -- test-wyn's thermtest watches it */
                if (!sys_text && (str_compare(path, "/sys/class/drm/card0/gt_cur_freq_mhz") == 0 ||
                                  str_compare(path, "/sys/class/drm/card0/gt_act_freq_mhz") == 0)) {
                    extern uint32_t i915_clock_mhz(void) __attribute__((weak));
                    static char fq[16];
                    uint32_t mhz = i915_clock_mhz ? i915_clock_mhz() : 0;
                    uint_to_str(mhz, fq);
                    uint32_t k = 0;
                    while (fq[k]) k++;
                    fq[k++] = '\n'; fq[k] = 0;
                    sys_text = fq;
                }
                /* the W^X level in force (kernel/elf.c): jittest asks */
                if (!sys_text && str_compare(path, "/proc/sys/kernel/wx") == 0) {
                    extern int elf_wx_strict(void);
                    sys_text = elf_wx_strict() ? "strict\n" : "jit\n";
                }
                {
                    /* /proc/PID/{stat,statm,status,comm,cmdline} (kernel/procfs.c):
                       a snapshot, as a memfd (cmdline: '\0' after each argument) */
                    const char *leaf = NULL;
                    Process *tp = procfs_target(path, &leaf);
                    /* /proc/PID/fd/N: the same open object again (a memfd, an
                       unlinked file, a pipe) with the access asked for --
                       Chromium makes the read-only view of its shared memory
                       this way; it failed, and the children it was handed to
                       mapped nothing ("Corruption detected in shared-memory
                       segment", a CHECK in the browser, blank pages) */
                    if (tp && leaf && leaf[0] == 'f' && leaf[1] == 'd' && leaf[2] == '/') {
                        const char *q = leaf + 3;
                        int sfd = 0;
                        if (*q < '0' || *q > '9') return (uint64_t)-2;
                        while (*q >= '0' && *q <= '9') { sfd = sfd * 10 + (*q++ - '0'); if (sfd >= MAX_OPEN_FILES) return (uint64_t)-2; }
                        if (*q) return (uint64_t)-2;
                        if (tp != proc && proc->uid != 0 && proc->uid != tp->uid) return (uint64_t)-13;
                        VfsFile *src HELD = tp->exited ? NULL : fd_hold(tp, (uint64_t)sfd);
                        if (!src) return (uint64_t)-2;
                        uint32_t sfc = src->node.first_cluster;
                        if (src->node.is_dir || sfc == PROCDIR_FD) return (uint64_t)-21;   /* -EISDIR: opened by path */
                        VfsFile *copy = kfile_dup(src);
                        if (!copy) return (uint64_t)-12;
                        if ((linux_flags & 3) == 0) copy->flags &= ~(uint32_t)0x02;         /* VFS_O_WRITE off */
                        if ((fd = fd_put(fd_table, fd, copy)) < 0) { kfile_close(copy); return (uint64_t)-24; }
                        fd_flags[fd]  = (linux_flags & 02000000) ? FD_CLOEXEC : 0;
                        fd_oflags[fd] = (uint32_t)linux_flags & (3u | 02000u | 04000u);
                        return (uint64_t)fd;
                    }
                    char *pb;
                    uint32_t pn = 0;
                    uint32_t pcap = 8192;
                    if (tp && leaf && str_compare(leaf, "cmdline") == 0) {
                        KStr *args = kstr_read(&tp->args);
                        if (args && args->len > pcap) pcap = args->len;
                        kstr_put(args);
                    }
                    if (tp && leaf && *leaf && (pb = (char *)kmalloc(pcap))) {
                        bool have = procfs_file(tp, leaf, pb, pcap, &pn);
                        int mi = have ? memfd_new("proc") : -1;
                        if (mi >= 0) memfd_pwrite(mi, 0, pb, pn);
                        kfree(pb);
                        if (have) {
                            if (mi < 0) return (uint64_t)-12;
                            VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                            if (!f) { memfd_unref(mi); return (uint64_t)-12; }
                            memset(f, 0, sizeof(VfsFile));
                            str_copy(f->node.name, leaf);
                            f->node.first_cluster = MEMFD_FD;
                            f->current_cluster = (uint32_t)mi;
                            /* (the text was made asleep on the process's memory) */
                            if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                            fd_flags[fd]  = (linux_flags & 02000000) ? FD_CLOEXEC : 0;
                            /* oom_score_adj / oom_adj take writes: the value goes to
                               the process (kobj_writev -> oom_adj_write) */
                            bool wr_ok = str_compare(leaf, "oom_score_adj") == 0 || str_compare(leaf, "oom_adj") == 0;
                            fd_oflags[fd] = wr_ok ? (uint32_t)(linux_flags & 3) : LINUX_O_RDONLY;
                            if (wr_ok) {
                                f->dir_entry_offset = str_compare(leaf, "oom_adj") == 0 ? OOM_ADJ_TAG_OLD : OOM_ADJ_TAG;
                                f->dir_entry_sector = (uint32_t)tp->pid;
                            }
                            return (uint64_t)fd;
                        }
                    }
                }
                char *info = NULL;
                if (!sys_text && ((path[0] == '/' && path[1] == 'p' && path[2] == 'r' && path[3] == 'o' && path[4] == 'c' && path[5] == '/') ||
                                  path_is_under(path, "/sys/devices/system/cpu/")) &&
                    (info = (char *)kmalloc(8192))) {
                    PText pt = { info, 0, 8192 };
                    if (proc_info_text(path, &pt)) { info[pt.n] = 0; sys_text = info; }
                    else { kfree(info); info = NULL; }
                }
                if (str_compare(path, "/proc/self/maps") == 0 || is_mounts || is_minfo || sys_text) {
                    int mi = sys_text ? proc_text_memfd(sys_text)
                           : (is_mounts || is_minfo) ? proc_mounts_memfd(is_minfo) : proc_maps_memfd(proc);
                    if (info) kfree(info);
                    if (mi < 0) return (uint64_t)-12;
                    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                    if (!f) { memfd_unref(mi); return (uint64_t)-12; }
                    memset(f, 0, sizeof(VfsFile));
                    str_copy(f->node.name, "maps");
                    f->node.first_cluster = MEMFD_FD;
                    f->current_cluster = (uint32_t)mi;
                    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                    fd_flags[fd]  = (linux_flags & 02000000) ? FD_CLOEXEC : 0;
                    fd_oflags[fd] = LINUX_O_RDONLY;
                    return (uint64_t)fd;
                }
                
                if (str_compare(path, "/sys/dev/char/226:0/device/vendor") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/vendor") == 0 ||
                    str_compare(path, "/sys/dev/char/226:0/device/subsystem_vendor") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/subsystem_vendor") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/vendor") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/subsystem_vendor") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF4; // VENDOR
                    sfile->node.size = 7;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                if (str_compare(path, "/sys/dev/char/226:0/device/device") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/device") == 0 ||
                    str_compare(path, "/sys/dev/char/226:0/device/subsystem_device") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/subsystem_device") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/device") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/subsystem_device") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF5; // DEVICE
                    sfile->node.size = 7;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                if (str_compare(path, "/sys/dev/char/226:0/device/revision") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/revision") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/revision") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFEF; // REVISION (0xFFFFFFFA is a pipe read end)
                    sfile->node.size = 5;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                if (str_compare(path, "/sys/dev/char/226:0/device/uevent") == 0 ||
                    str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/uevent") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF6; // UEVENT_CARD
                    sfile->node.size = 60;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                if (str_compare(path, "/sys/dev/char/226:128/device/uevent") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF7; // UEVENT_RENDER
                    sfile->node.size = 60;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                // /sys/dev/char/226:0/device/drm — virtual dir listing "card0"
                if (str_compare(path, "/sys/dev/char/226:0/device/drm") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF8; // DRM_DIR card
                    sfile->node.is_dir = 1;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                // /sys/dev/char/226:128/device/drm — virtual dir listing "renderD128"
                if (str_compare(path, "/sys/dev/char/226:128/device/drm") == 0) {
                    VfsFile *sfile = kmalloc(sizeof(VfsFile));
                    memset(sfile, 0, sizeof(VfsFile));
                    sfile->node.first_cluster = 0xFFFFFFF9; // DRM_DIR render
                    sfile->node.is_dir = 1;
                    if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                    return fd;
                }
                
                if ((pe = open_tty_path(path, linux_flags, fd_table, fd_flags, fd_oflags)) != 1) return (uint64_t)pe;
                if ((pe = open_sandbox_proc(path, linux_flags, fd_table, fd_flags, fd_oflags)) != 1) return (uint64_t)pe;
                return (uint64_t)open_file(path, linux_flags, vfs_flags, (uint32_t)a4, fd);
            }

        case 262: // SYS_newfstatat (Linux standard) — fstat relative to dirfd
            {
                char c1;
                if (!a2 || !a3) return (uint64_t)-14;
                if (copy_from_user(&c1, (const void *)a2, 1) != 0) return (uint64_t)-14;
                /* fstatat(fd, "", st, AT_EMPTY_PATH) is fstat(fd) -- glibc's
                   fstat() and Qt's file size lookup use exactly this; it
                   used to look up a file named "" (-ENOENT), so Qt could not
                   size, and so not map, its plugins. */
                if (!c1) return (a4 & 0x1000) ? syscall_dispatcher(5, a1, a3, 0, 0, 0, regs) : (uint64_t)-2;
                struct linux_stat st;
                int64_t r = stat_path((int)a1, a2, (uint32_t)a4, &st);
                if (r < 0) return (uint64_t)r;
                return copy_to_user((void *)a3, &st, sizeof st) == 0 ? 0 : (uint64_t)-14;
            }

        case 200: // SYS_tkill(tid, sig) -- 2-arg form.
        case 234: // SYS_tgkill(tgid, tid, sig) -- 3-arg form.
            {
                /* Phase 6: raise a real pending signal on the THREAD NAMED
                   BY tid, not unconditionally the caller -- the previous
                   version called signal_raise_current() regardless of what
                   tid/tgid actually named, silently misdelivering any
                   cross-thread tkill/tgkill to the wrong thread. Delivered
                   at the target's own next syscall-return tail
                   (signal_deliver_check()); for the overwhelmingly common
                   self-targeting case (raise()/abort(), tid == caller's own
                   tid) that's still synchronous from the caller's point of
                   view, exactly as before. */
                uint64_t tid, tgid;
                int sig;
                if (num == 200) {
                    tid = a1; tgid = 0; sig = (int)a2;
                } else {
                    tgid = a1; tid = a2; sig = (int)a3;
                }
                /* the ids of our pid namespace; outside it: no such thread */
                tid = pid_from_ns(tid, proc);
                if (tgid) tgid = pid_from_ns(tgid, proc);
                if (!tid || (num == 234 && !tgid)) return (uint64_t)-3; /* -ESRCH */
                SigInfoK si = sender_info(-6 /* SI_TKILL */);
                return (uint64_t)(int64_t)signal_send_thread(tid, tgid, sig, &si);
            }

        case 129: // SYS_rt_sigqueueinfo(pid, sig, siginfo)
        case 297: // SYS_rt_tgsigqueueinfo(tgid, tid, sig, siginfo)
            {
                int32_t u[32];
                int sig = (int)(num == 129 ? a2 : a3);
                if (copy_from_user(u, (const void *)(num == 129 ? a3 : a4), sizeof u) != 0) return (uint64_t)-14;
                if (sig < 0 || sig > 64) return (uint64_t)-22;
                uint64_t gp = pid_from_ns(a1, proc);
                Process *p = gp ? process_find_by_pid(gp) : NULL;
                if (!p || p->reaped) return (uint64_t)-LNX_ESRCH;
                /* only the kernel's own signals say they are (Linux) */
                if ((u[2] >= 0 || u[2] == -6) && p != proc) return (uint64_t)-LNX_EPERM;
                SigInfoK si = sender_info(u[2]);
                memcpy(&si.value, &u[6], 8);
                if (num == 129) return (uint64_t)signal_process(p, sig, &si);
                uint64_t tid = pid_from_ns(a2, proc);
                if (!tid) return (uint64_t)-LNX_ESRCH;
                return (uint64_t)(int64_t)signal_send_thread(tid, gp, sig, &si);
            }

        case 127: // SYS_rt_sigpending(set, sigsetsize)
            {
                uint64_t s = signal_pending(sched_current()->sig_mask);
                if (a2 > 8) return (uint64_t)-22;
                return copy_to_user((void *)a1, &s, a2) != 0 ? (uint64_t)-14 : 0;
            }

        case 204: // SYS_sched_getaffinity(pid, size, mask): every core
            {
                if (a2 < 8) return (uint64_t)-22;                   /* -EINVAL */
                uint64_t mask = g_cpu_count >= 64 ? ~0ULL : (1ULL << g_cpu_count) - 1;
                if (!a3 || copy_to_user((void *)a3, &mask, 8) != 0) return (uint64_t)-14;
                return 8;
            }
        case 203: // SYS_sched_setaffinity: accepted, threads still run on any core
            return 0;

        /* the scheduling policy calls, of one thread (pid 0: the caller):
           SCHED_FIFO and SCHED_RR as on Linux (kernel/sched.c), the others
           are all SCHED_OTHER here */
        case 142: // SYS_sched_setparam(pid, param*)
        case 143: // SYS_sched_getparam(pid, param*)
        case 144: // SYS_sched_setscheduler(pid, policy, param*)
        case 145: // SYS_sched_getscheduler(pid)
            {
                if ((int)a1 < 0) return (uint64_t)-22;
                int32_t prio = 0;
                uint64_t pp = num == 144 ? a3 : a2;
                if ((num == 142 || num == 144) && (!pp || copy_from_user(&prio, (const void *)pp, 4) != 0)) return (uint64_t)-14;
                uint64_t tid = a1 ? pid_from_ns(a1, proc) : sched_current()->id;
                bool host = sandbox_capable_host(proc, 23);          /* CAP_SYS_NICE */
                int64_t r = -3;                                      /* -ESRCH */
                uint64_t tf = tasks_lock();
                Thread *t0 = sched_get_thread_list(), *tt = t0;
                if (tt && tid) do {
                    if (tt->id == tid && tt->proc && tt->state != THREAD_STATE_TERMINATED) { r = 0; break; }
                    tt = tt->next;
                } while (tt != t0);
                if (r == 0) {
                    int pol = !tt->rt_prio ? 0 : tt->rt_rr ? 2 : 1;
                    bool reset = tt->rt_reset;
                    if (num == 143) prio = tt->rt_prio;
                    else if (num == 145) r = pol | (reset ? 0x40000000 : 0);
                    else {
                        if (num == 144) { pol = (int)(a2 & ~0x40000000ull); reset = (a2 & 0x40000000ull) != 0; }
                        bool rt = pol == 1 || pol == 2;
                        if (pol == 6) r = -1;                        /* SCHED_DEADLINE: not here */
                        else if (!rt && pol != 0 && pol != 3 && pol != 5) r = -22;
                        else if (rt ? prio < 1 || prio > 99 : prio != 0) r = -22;
                        else if (!host && tt->proc != proc && tt->proc->uid != proc->uid) r = -1;
                        /* without the right to it: up to RLIMIT_RTPRIO, or what it has */
                        else if (rt && !host && prio > RT_PRIO_USER && prio > tt->rt_prio) r = -1;
                        else sched_set_rt(tt, rt ? (uint8_t)prio : 0, pol == 2, reset);
                    }
                }
                tasks_unlock(tf);
                if (r == 0 && num == 143 && (!a2 || copy_to_user((void *)a2, &prio, 4) != 0)) return (uint64_t)-14;
                return (uint64_t)r;
            }
        case 146: // SYS_sched_get_priority_max(policy)
        case 147: // SYS_sched_get_priority_min(policy)
            if (a1 == 1 || a1 == 2) return num == 146 ? 99 : 1;    /* FIFO, RR */
            if (a1 == 0 || a1 == 3 || a1 == 5 || a1 == 6) return 0;
            return (uint64_t)-22;

        case 239: // SYS_get_mempolicy(mode*, nodemask*, maxnode, addr, flags): one node, default
            {
                if (a1) { int32_t m = 0; if (copy_to_user((void *)a1, &m, 4) != 0) return (uint64_t)-14; }
                if (a2 && a3) { uint64_t nm = 1; if (copy_to_user((void *)a2, &nm, 8) != 0) return (uint64_t)-14; }
                return 0;
            }

        case 27: // SYS_mincore(addr, len, vec): a byte per page, 1 = resident --
                 // mapped pages count as resident (Chromium's memory dumps)
            {
                if (a1 & 0xFFF) return (uint64_t)-22;
                uint64_t pages = (a2 + 0xFFF) >> 12;
                if (pages > (1ULL << 24)) return (uint64_t)-12;
                uint8_t chunk[256];
                for (uint64_t i = 0; i < pages; ) {
                    uint64_t n = pages - i < sizeof(chunk) ? pages - i : sizeof(chunk);
                    for (uint64_t k = 0; k < n; k++) {
                        uint64_t va = a1 + ((i + k) << 12);
                        if (!vma_find(proc, va)) return (uint64_t)-12;   /* -ENOMEM: not mapped */
                        chunk[k] = (vmm_get_page_flags(vmm_get_current_pml4(), va) & PAGE_PRESENT) ? 1 : 0;
                    }
                    if (copy_to_user((uint8_t *)a3 + i, chunk, n) != 0) return (uint64_t)-14;
                    i += n;
                }
                return 0;
            }

        case 319: // SYS_memfd_create(name, flags) -- anonymous resizable
                   // file (kernel/memfd.c); MAP_SHARED mappings of it are
                   // real shared memory across processes. (Used to sit
                   // under 324, which is membarrier: glibc never called it.)
            {
                char name[64];
                if (!a1 || strncpy_from_user(name, (const void *)a1, sizeof(name)) < 0) {
                    /* Linux caps the name at 249 bytes; a longer one here is
                       just truncated for our own bookkeeping, not an error */
                    if (!a1) return (uint64_t)-14; /* -EFAULT */
                    name[0] = '\0';
                }
                uint32_t mflags = (uint32_t)a2;
                if (mflags & ~(0x1u /* MFD_CLOEXEC */ | 0x2u /* MFD_ALLOW_SEALING */)) return (uint64_t)-22; /* -EINVAL (MFD_HUGETLB etc.) */
                int fd = get_free_fd(fd_table);
                if (fd < 0) return (uint64_t)-24; /* -EMFILE */
                int mi = memfd_new(name);
                if (mi < 0) return (uint64_t)(int64_t)mi;
                if (mflags & 0x2u) memfd_allow_sealing(mi);
                VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                if (!f) { memfd_unref(mi); return (uint64_t)-12; }
                memset(f, 0, sizeof(VfsFile));
                str_copy(f->node.name, "memfd");
                f->node.first_cluster = MEMFD_FD;
                f->current_cluster = (uint32_t)mi;
                if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                fd_flags[fd]  = (mflags & 0x1u) ? FD_CLOEXEC : 0;
                fd_oflags[fd] = LINUX_O_RDWR;
                return (uint64_t)fd;
            }

        case 324: // SYS_membarrier -- not implemented: callers (liburcu, runtimes) fall back to their own fences
            return (uint64_t)-38; /* -ENOSYS */

        case 76: // SYS_truncate(path, length)
            {
                PATH_BUF(tp);
                int64_t pe = user_path_at(AT_FDCWD_, a1, tp);
                if (pe < 0) return (uint64_t)pe;
                if ((int64_t)a2 < 0) return (uint64_t)-22;
                if (a2 > VFS_MAX_FILE) return (uint64_t)-27;                  /* -EFBIG */
                FS_STEP();
                VfsStat ts;
                if (!vfs_stat(tp, &ts)) return (uint64_t)-2;
                if (ts.is_dir) return (uint64_t)-21;                          /* -EISDIR */
                if (path_begins(tp, "/dev/") && !path_begins(tp, "/dev/shm/")) return (uint64_t)-22;
                if (!vfs_may_access(tp, 2)) return (uint64_t)-13;             /* -EACCES */
                VfsFile *tf = vfs_open_flags(tp, VFS_O_WRITE);
                if (!tf) return (uint64_t)-13;
                int tr = vfs_ftruncate(tf, a2);
                vfs_close(tf);
                return tr == 0 ? 0 : tr == -1 ? (uint64_t)-22 : (uint64_t)(int64_t)tr;
            }

        case 77: // SYS_ftruncate(fd, length)
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) return (uint64_t)-9; /* -EBADF */
            if (fd_file(fd_table, a1)->node.first_cluster == MEMFD_FD) {
                if ((int64_t)a2 < 0) return (uint64_t)-22;
                return (uint64_t)memfd_truncate((int)fd_file(fd_table, a1)->current_cluster, a2);
            }
            if ((fd_oflags[a1] & 3) == LINUX_O_RDONLY) return (uint64_t)-22;  /* -EINVAL: not open for writing */
            if ((int64_t)a2 < 0) return (uint64_t)-22;
            if (a2 > VFS_MAX_FILE) return (uint64_t)-27;                      /* -EFBIG */
            return vfs_ftruncate(fd_file(fd_table, a1), a2) == 0 ? 0 : (uint64_t)-22;

        case 285: // SYS_fallocate(fd, mode, offset, len)
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) return (uint64_t)-9; /* -EBADF */
            if (fd_file(fd_table, a1)->node.first_cluster == MEMFD_FD && a2 == 0) {
                int mi = (int)fd_file(fd_table, a1)->current_cluster;
                uint64_t end = a3 + a4;
                if (end > memfd_size(mi)) return (uint64_t)memfd_truncate(mi, end);
                return 0;
            }
            return (uint64_t)-95; /* -EOPNOTSUPP */

        case 18: // SYS_pwrite64(fd, buf, count, offset)
            { int64_t fr; if (file_fast(true, a1, a2, a3, a4 == AT_POS ? AT_POS - 1 : a4, &fr)) return (uint64_t)fr; }
            bkl_lock();
            if (a1 >= MAX_OPEN_FILES || fd_file(fd_table, a1) == NULL) return (uint64_t)-9; /* -EBADF */
            if (a3 != 0 && !user_check_read(a2, a3)) return (uint64_t)-14; /* -EFAULT */
            if (fd_file(fd_table, a1)->node.first_cluster == MEMFD_FD) {
                return (uint64_t)memfd_pwrite((int)fd_file(fd_table, a1)->current_cluster, a4, (const void *)a2, a3);
            }
            if (fd_file(fd_table, a1)->node.first_cluster == USOCK_FD) return (uint64_t)-29; /* -ESPIPE */
            {
                return (uint64_t)file_prw(fd_file(fd_table, a1), true, a2, a3, a4);
            }

        case 63: // SYS_uname -- report as Linux so glibc-era software takes
                  // its Linux code paths (this kernel speaks the Linux ABI)
            {
                struct { char f[6][65]; } u;
                if (!a1 || !user_probe_write(a1, sizeof(u))) return (uint64_t)-14; /* -EFAULT */
                memset(&u, 0, sizeof(u));
                str_copy(u.f[0], "Linux");
                str_copy(u.f[1], "wynland");
                str_copy(u.f[2], "6.8.0-wynland");
                str_copy(u.f[3], "#1 WynlandOS");
                str_copy(u.f[4], "x86_64");
                str_copy(u.f[5], "(none)");
                return copy_to_user((void *)a1, &u, sizeof(u)) == 0 ? 0 : (uint64_t)-14;
            }

        case 96: // SYS_gettimeofday(tv, tz) -- no vDSO here, glibc calls it
            {
                if (a1) {
                    struct { int64_t sec, usec; } tv;
                    uint64_t us = rtc_get_unix_time_ns() / 1000;
                    tv.sec = (int64_t)(us / 1000000);
                    tv.usec = (int64_t)(us % 1000000);
                    if (copy_to_user((void *)a1, &tv, sizeof(tv)) != 0) return (uint64_t)-14;
                }
                if (a2) {
                    int32_t tz[2] = { 0, 0 };
                    if (copy_to_user((void *)a2, tz, sizeof(tz)) != 0) return (uint64_t)-14;
                }
                return 0;
            }

        case 131: // SYS_sigaltstack(ss, old_ss): the thread's signal stack --
                   // handlers with SA_ONSTACK run on it (kernel/signal.c)
            {
                Thread *st = sched_current();
                uint64_t ursp = regs->rsp;
                bool on = st->alt_size && ursp > st->alt_sp && ursp <= st->alt_sp + st->alt_size;
                struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } ss;
                if (a1 && copy_from_user(&ss, (const void *)a1, sizeof(ss)) != 0) return (uint64_t)-14;
                if (a2) {
                    struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } old;
                    memset(&old, 0, sizeof(old));
                    old.sp = st->alt_sp; old.size = st->alt_size;
                    old.flags = !st->alt_size ? 2 /* SS_DISABLE */ : on ? 1 /* SS_ONSTACK */ : 0;
                    if (copy_to_user((void *)a2, &old, sizeof(old)) != 0) return (uint64_t)-14;
                }
                if (a1) {
                    if (on) return (uint64_t)-1;                       /* -EPERM: in use */
                    int32_t fl = ss.flags & ~(int32_t)0x80000000;      /* (SS_AUTODISARM: taken as plain) */
                    if (fl == 2) { st->alt_sp = st->alt_size = 0; return 0; }
                    if (fl != 0) return (uint64_t)-22;                 /* -EINVAL */
                    if (ss.size < 2048) return (uint64_t)-12;          /* -ENOMEM: under MINSIGSTKSZ */
                    if (ss.sp >= 0x0000800000000000ULL || ss.sp + ss.size > 0x0000800000000000ULL || ss.sp + ss.size < ss.sp)
                        return (uint64_t)-14;
                    st->alt_sp = ss.sp; st->alt_size = ss.size;
                }
                return 0;
            }

        case 25: // SYS_mremap(old, old_size, new_size, flags, new_addr)
            {
                uint64_t old = a1;
                if (old & (PAGE_SIZE - 1)) return (uint64_t)-22; /* -EINVAL */
                if (a2 > USER_MAP_LEN_MAX || a3 > USER_MAP_LEN_MAX) return (uint64_t)-12; /* -ENOMEM */
                uint64_t old_sz = (a2 + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                uint64_t new_sz = (a3 + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
                if (new_sz == 0) return (uint64_t)-22;
                /* the old range is copied below: it must be the process's
                   own readable memory, not a kernel address */
                if (!user_map_range_ok(old, old_sz ? old_sz : PAGE_SIZE) ||
                    (old_sz && !user_probe_read(old, old_sz))) return (uint64_t)-14; /* -EFAULT */
                if ((a4 & 0xFFFFFFFFull) & ~1ULL) return (uint64_t)-22; /* only MREMAP_MAYMOVE (flags: an int) */
                PageTable *pml4 = vmm_get_current_pml4();
                /* A memfd's mapping (a Wayland client's wl_shm pool the
                   compositor grows): the same memfd mapped again at the new
                   size, the old mapping dropped. */
                {
                    VMA *ov = vma_find(proc, old);
                    if (ov && (ov->flags & VMA_MEMFD) && ov->file && new_sz > old_sz && old + old_sz <= ov->end) {
                        if (!(a4 & 1)) return (uint64_t)-12;
                        uint64_t nw = mmap_bump(MMAP_SLOT_MEMFD, new_sz);
                        if (!nw) return (uint64_t)-12;
                        /* the same memfd, lazily (its pages come on first touch) */
                        if (!vma_insert_file(proc, nw, nw + new_sz, ov->prot, VMA_LAZY | VMA_MEMFD,
                                             ov->file, ov->file_off + (old - ov->start), new_sz))
                            return (uint64_t)-12;
                        syscall_dispatcher(11, old, old_sz, 0, 0, 0, regs);
                        return nw;
                    }
                }
                /* Other shared mappings would lose their sharing if copied. */
                if (new_sz > old_sz) {
                    VMA *ov = vma_find(proc, old);
                    if ((vmm_get_page_flags(pml4, old) & PAGE_SHARED_MAP) || (ov && (ov->flags & (VMA_SHARED | VMA_MEMFD))))
                        return (uint64_t)-12; /* -ENOMEM */
                }
                if (new_sz <= old_sz) {
                    syscall_dispatcher(11, old + new_sz, old_sz - new_sz, 0, 0, 0, regs); /* munmap the tail */
                    return old;
                }
                if (!(a4 & 1)) return (uint64_t)-12; /* can't grow in place */
                /* Move = fresh anonymous mapping + copy + unmap the old one.
                   glibc only does this for its own private anonymous
                   chunks; on any failure it falls back to malloc+copy. */
                uint64_t nw = syscall_dispatcher(9, 0, new_sz, 0x3 /* RW */, 0x22 /* PRIVATE|ANON */,
                                                 (uint64_t)-1, regs);
                if ((int64_t)nw < 0 || nw == 0) return (uint64_t)-12;
                {
                    /* through the checked copies: with no page left for the
                       new place the bare copy stopped the kernel */
                    uint8_t *kb = (uint8_t *)kmalloc(65536);
                    uint64_t at = 0;
                    while (kb && at < old_sz) {
                        uint64_t n = old_sz - at < 65536 ? old_sz - at : 65536;
                        if (copy_from_user(kb, (const void *)(uintptr_t)(old + at), n) ||
                            copy_to_user((void *)(uintptr_t)(nw + at), kb, n)) break;
                        at += n;
                    }
                    if (kb) kfree(kb);
                    if (at < old_sz) {
                        syscall_dispatcher(11, nw, new_sz, 0, 0, 0, regs);
                        return (uint64_t)-12;
                    }
                }
                syscall_dispatcher(11, old, old_sz, 0, 0, 0, regs);
                return nw;
            }

        case 37: // SYS_alarm(seconds): the seconds left of the one before
            {
                int64_t was[4];
                itimer_set(proc, (uint64_t)(uint32_t)a1 * 1000000000, 0, was);
                return (uint64_t)(was[2] + (was[3] ? 1 : 0));
            }

        case 38: // SYS_setitimer(which, new, old): ITIMER_REAL; the CPU-time
                 // ones (VIRTUAL, PROF) are accepted and never fire
        case 36: // SYS_getitimer(which, cur)
            {
                if (a1 > 2) return (uint64_t)-22; /* -EINVAL */
                int64_t cur[4] = {0, 0, 0, 0};
                if (a1 == 0) itimer_get(proc, cur);
                uint64_t outp = num == 36 ? a2 : a3;
                if (num == 38 && a2) {
                    int64_t nv[4];
                    if (copy_from_user(nv, (const void *)a2, sizeof(nv)) != 0) return (uint64_t)-14;
                    if (nv[1] < 0 || nv[1] >= 1000000 || nv[3] < 0 || nv[3] >= 1000000 || nv[0] < 0 || nv[2] < 0)
                        return (uint64_t)-22;
                    if (a1 == 0) {
                        const int64_t top = 9000000000ll;      /* 285 years, in ns, fit */
                        if (nv[0] > top) nv[0] = top;
                        if (nv[2] > top) nv[2] = top;
                        itimer_set(proc, (uint64_t)nv[2] * 1000000000 + (uint64_t)nv[3] * 1000,
                                   (uint64_t)nv[0] * 1000000000 + (uint64_t)nv[1] * 1000, cur);
                    }
                }
                if (outp && copy_to_user((void *)outp, cur, sizeof(cur)) != 0) return (uint64_t)-14;
                return 0;
            }

        case 169: // SYS_reboot(magic, magic2, cmd, arg): CAP_SYS_BOOT on the host
            {
                extern void sys_reboot(void);
                extern void sys_poweroff(void);
                if ((uint32_t)a1 != 0xFEE1DEADu) return (uint64_t)-22;
                uint32_t m2 = (uint32_t)a2;
                if (m2 != 672274793u && m2 != 85072278u && m2 != 369367448u && m2 != 537993216u)
                    return (uint64_t)-22;
                /* Root, or -- as logind/polkit, macOS and Windows allow it --
                   a person's own account (uid 1000 and up, not nobody) at
                   this machine: there is no remote login. Never a sandbox
                   (a user namespace) and never a system service's uid. */
                bool person = !proc->userns && proc->ruid >= 1000 && proc->ruid != 65534;
                if (!sandbox_capable_host(proc, CAP_SYS_BOOT) && !person) return (uint64_t)-1; /* -EPERM */
                switch ((uint32_t)a3) {
                    case 0x01234567u: sys_reboot(); break;                  /* RESTART */
                    case 0x4321FEDCu: case 0xCDEF0123u: sys_poweroff(); break; /* POWER_OFF, HALT */
                    case 0x89ABCDEFu: case 0u: return 0;                    /* Ctrl-Alt-Del on/off */
                    default: return (uint64_t)-22;
                }
                return (uint64_t)-5; /* -EIO: still running */
            }

        case 103: // SYS_syslog(type, buf, len): the boot log (kernel/bootlog.c), read-only
            {
                extern uint32_t bootlog_read(char *dst, uint32_t len);
                extern uint32_t bootlog_size(void);
                int type = (int)a1;
                if (type == 10) return bootlog_size();               /* SIZE_BUFFER */
                if (type == 9) return 0;                              /* SIZE_UNREAD */
                if (type == 0 || type == 1 || type == 5 || (type >= 6 && type <= 8)) return 0;
                if (type != 2 && type != 3 && type != 4) return (uint64_t)-22;
                if ((int64_t)a3 < 0) return (uint64_t)-22;
                if (!a3) return 0;
                uint32_t len = a3 > bootlog_size() ? bootlog_size() : (uint32_t)a3;
                if (!a2 || !user_prepare_write(a2, len)) return (uint64_t)-14;
                return bootlog_read((char *)a2, len);
            }

        case 99: // SYS_sysinfo
            {
                struct {
                    int64_t uptime; uint64_t loads[3];
                    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
                    uint16_t procs, pad; uint32_t pad2;
                    uint64_t totalhigh, freehigh; uint32_t mem_unit; char f[4];
                } si;
                if (!a1 || !user_probe_write(a1, sizeof(si))) return (uint64_t)-14;
                memset(&si, 0, sizeof(si));
                si.uptime = (int64_t)(timer_get_ms() / 1000);
                si.totalram = pmm_get_total_memory();
                si.freeram = pmm_get_free_memory();
                swap_stats(&si.totalswap, &si.freeswap);
                si.procs = 1;
                si.mem_unit = 1;
                return copy_to_user((void *)a1, &si, sizeof(si)) == 0 ? 0 : (uint64_t)-14;
            }

        case 283: // SYS_timerfd_create(clockid, flags)
            {
                int clockid = (int)a1;
                if (clockid != 0 && clockid != 1 && clockid != 7 /* BOOTTIME */) return (uint64_t)-22;
                int fd = get_free_fd(fd_table);
                if (fd < 0) return (uint64_t)-24;
                int ti = timerfd_new(clockid);
                if (ti < 0) return (uint64_t)(int64_t)ti;
                VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                if (!f) { timerfd_unref(ti); return (uint64_t)-12; }
                memset(f, 0, sizeof(VfsFile));
                str_copy(f->node.name, "timerfd");
                f->node.first_cluster = TIMERFD_FD;
                f->current_cluster = (uint32_t)ti;
                if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                fd_flags[fd]  = (a2 & 02000000) ? FD_CLOEXEC : 0;
                fd_oflags[fd] = LINUX_O_RDWR | ((uint32_t)a2 & LINUX_O_NONBLOCK);
                return (uint64_t)fd;
            }

        case 286: // SYS_timerfd_settime(fd, flags, new, old)
        case 287: // SYS_timerfd_gettime(fd, cur)
            {   /* outside the big lock: the timers have their own (kernel/memfd.c) */
                if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1) || fd_file(fd_table, a1)->node.first_cluster != TIMERFD_FD)
                    return (uint64_t)-22; /* -EINVAL */
                int ti = (int)fd_file(fd_table, a1)->current_cluster;
                struct lts { int64_t sec, nsec; };
                struct { struct lts interval, value; } its;
                uint64_t ov = 0, oi = 0;
                uint64_t outp = (num == 287) ? a2 : a4;
                if (num == 286) {
                    if (!a3 || copy_from_user(&its, (const void *)a3, sizeof(its)) != 0) return (uint64_t)-14;
                    if (its.value.nsec < 0 || its.value.nsec >= 1000000000 ||
                        its.interval.nsec < 0 || its.interval.nsec >= 1000000000 ||
                        its.value.sec < 0 || its.interval.sec < 0) return (uint64_t)-22;
                    uint64_t v  = (uint64_t)its.value.sec * 1000 + ((uint64_t)its.value.nsec + 999999) / 1000000;
                    uint64_t iv = (uint64_t)its.interval.sec * 1000 + ((uint64_t)its.interval.nsec + 999999) / 1000000;
                    bool abs = (a2 & 1) != 0; /* TFD_TIMER_ABSTIME */
                    if (abs && v && timerfd_clock(ti) == 0 /* CLOCK_REALTIME */) {
                        /* the timer runs on the monotonic ms clock: move a
                           wall-clock deadline onto it */
                        uint64_t mono = timer_get_ms();
                        uint64_t rt = rtc_get_unix_time_ms();
                        v = (v > rt) ? mono + (v - rt) : mono;
                        if (v == 0) v = 1;
                    } else if (abs && v) {
                        /* CLOCK_MONOTONIC as clock_gettime reads it (the
                           TSC clock) onto the timer's ms count */
                        uint64_t mono = timer_get_ms();
                        uint64_t sc = sched_clock_ns() / 1000000ULL;
                        v = (v > sc) ? mono + (v - sc) : mono;
                        if (v == 0) v = 1;
                    }
                    timerfd_settime(ti, v, iv, abs, &ov, &oi);
                } else {
                    timerfd_gettime(ti, &ov, &oi);
                }
                if (outp) {
                    struct { struct lts interval, value; } o;
                    o.interval.sec = (int64_t)(oi / 1000); o.interval.nsec = (int64_t)(oi % 1000) * 1000000;
                    o.value.sec = (int64_t)(ov / 1000);    o.value.nsec = (int64_t)(ov % 1000) * 1000000;
                    if (copy_to_user((void *)outp, &o, sizeof(o)) != 0) return (uint64_t)-14;
                }
                return 0;
            }

        case 273: // SYS_set_robust_list (Linux standard)
            return 0;

        case 157: // SYS_prctl: no_new_privs, seccomp, names... (kernel/sandbox.c)
            return (uint64_t)sandbox_prctl((int)a1, a2, a3, a4, a5);

        case 317: // SYS_seccomp(op, flags, args)
            return (uint64_t)sandbox_seccomp((uint32_t)a1, (uint32_t)a2, a3);

        case 125: // SYS_capget(hdr, data)
            return (uint64_t)sandbox_capget(a1, a2);

        case 126: // SYS_capset(hdr, data)
            return (uint64_t)sandbox_capset(a1, a2);

        case 272: // SYS_unshare(flags): user, pid, net namespaces
            return (uint64_t)sandbox_unshare(a1);

        case 161: // SYS_chroot(path)
            {
                PATH_BUF(cpath);
                int64_t pe = user_path_at(AT_FDCWD_, a1, cpath);
                if (pe < 0) return (uint64_t)pe;
                return (uint64_t)sandbox_chroot(cpath);
            }

        case 308: // SYS_setns: joining another process's namespaces -- not supported
            return (uint64_t)-22;   /* -EINVAL */

        case 282: // SYS_signalfd(fd, mask, sizemask)
        case 289: // SYS_signalfd4(fd, mask, sizemask, flags): SFD_NONBLOCK, SFD_CLOEXEC
            {
                uint64_t flags = num == 289 ? (a4 & 0xFFFFFFFFull) : 0;   /* (an int) */
                if (flags & ~(uint64_t)(04000 | 02000000)) return (uint64_t)-22;
                if (a3 != 8) return (uint64_t)-22;
                uint64_t umask;
                if (copy_from_user(&umask, (const void *)a2, 8) != 0) return (uint64_t)-14;
                uint64_t kmask = umask & ~(SIGBIT(9) | SIGBIT(19));   /* KILL and STOP: never */
                g_signalfd_used = true;
                VfsFile *f;
                int fd;
                if ((int64_t)(int32_t)a1 != -1) {
                    fd = (int)a1;
                    f = fd < 0 ? NULL : fd_hold(proc, (uint64_t)fd);
                    bool sf = f && f->node.first_cluster == SIGNALFD_FD;
                    fd_release(f);                     /* (held by this call besides: fd_args()) */
                    if (!sf) return (uint64_t)-22;
                } else {
                    fd = get_free_fd(fd_table);
                    if (fd < 0) return (uint64_t)-24;
                    f = (VfsFile *)kmalloc(sizeof(VfsFile));
                    if (!f) return (uint64_t)-12;
                    memset(f, 0, sizeof(VfsFile));
                    str_copy(f->node.name, "[signalfd]");
                    f->node.first_cluster = SIGNALFD_FD;
                    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                    fd_set_open_flags(fd_flags, fd_oflags, fd, (int)(flags | 2));
                }
                f->current_cluster = (uint32_t)kmask;
                f->current_cluster_offset = (uint32_t)(kmask >> 32);
                return (uint64_t)fd;
            }

        case 165: // SYS_mount(source, target, fstype, flags, data): bind, tmpfs (kernel/sandbox.c)
            {
                PATH_BUF(tgt); PATH_BUF(src);
                char type[32];
                int64_t pe = user_path_at(AT_FDCWD_, a2, tgt);
                if (pe < 0) return (uint64_t)pe;
                const char *srcp = NULL, *typep = NULL;
                if (a3) {
                    if (strncpy_from_user(type, (const void *)a3, sizeof(type)) < 0) return (uint64_t)-14;
                    type[sizeof(type) - 1] = 0;
                    typep = type;
                }
                if (a1 && (a4 & 4096 /* MS_BIND */)) {
                    pe = user_path_at(AT_FDCWD_, a1, src);
                    if (pe < 0) return (uint64_t)pe;
                    srcp = src;
                }
                return (uint64_t)sandbox_mount(srcp, tgt, typep, a4);
            }

        case 166: // SYS_umount2(target, flags)
            {
                PATH_BUF(tgt);
                int64_t pe = user_path_at(AT_FDCWD_, a1, tgt);
                if (pe < 0) return (uint64_t)pe;
                return (uint64_t)sandbox_umount(tgt, (int)a2);
            }

        case 155: // SYS_pivot_root(new_root, put_old)
            {
                PATH_BUF(nr); PATH_BUF(po);
                int64_t pe = user_path_at(AT_FDCWD_, a1, nr);
                if (pe < 0) return (uint64_t)pe;
                pe = user_path_at(AT_FDCWD_, a2, po);
                if (pe < 0) return (uint64_t)pe;
                return (uint64_t)sandbox_pivot_root(nr, po);
            }

        case 7:   // SYS_poll (Linux standard) -- shares ppoll's implementation.
                   // a3 here is a plain int timeout_ms (poll()'s real third
                   // arg), NOT a timespec* like ppoll's -- same register,
                   // different meaning, disambiguated below via `num`.
        case 271: // SYS_ppoll (Linux standard)
            {
                uint64_t nfds = a2;
                if (nfds > MAX_OPEN_FILES) return (uint64_t)-22; /* -EINVAL: also bounds the kernel copy below */

                /* Copy the caller's array into a bounded kernel buffer --
                   do_poll() writes revents into it repeatedly across
                   however many blocking iterations it takes, and none of
                   that is safe to do directly against a raw user pointer
                   (unmapped, kernel-space, or a COW page mid-syscall). */
                bool have_fds = (a1 != 0);
                struct wl_pollfd few[POLL_MAX_LOCAL], *kfds = few, *many = NULL;
                if (nfds > POLL_MAX_LOCAL) {
                    kfds = many = (struct wl_pollfd *)kmalloc(nfds * sizeof(struct wl_pollfd));
                    if (!many) return (uint64_t)-12;
                }
#define POLL_FAIL(e) do { if (many) kfree(many); return (uint64_t)(int64_t)(e); } while (0)
                if (have_fds && nfds > 0 && copy_from_user(kfds, (const void *)a1, nfds * sizeof(struct wl_pollfd)) != 0) {
                    POLL_FAIL(-14); /* -EFAULT */
                }

                /* Phase 22d: real timeout instead of the old single-check-
                   then-yield-then-return-0 (which silently ignored
                   whatever timeout the caller asked for). -1 = block
                   forever, 0 = poll once and return immediately, >0 =
                   real millisecond budget. */
                int64_t timeout_ms;
                if (num == 7) {
                    int t = (int)(int32_t)a3;
                    timeout_ms = (t < 0) ? -1 : (int64_t)t;
                } else if (a3 == 0) {
                    timeout_ms = -1;
                } else {
                    struct linux_timespec { int64_t tv_sec; int64_t tv_nsec; } tmo;
                    if (copy_from_user(&tmo, (const void *)a3, sizeof(tmo)) != 0) POLL_FAIL(-14);
                    if (tmo.tv_sec < 0 || tmo.tv_nsec < 0 || tmo.tv_nsec >= 1000000000) POLL_FAIL(-22);
                    /* ~292 million years in ms fits int64; beyond that, forever */
                    timeout_ms = (tmo.tv_sec > 9000000000000000LL / 1000) ? -1
                               : tmo.tv_sec * 1000 + (tmo.tv_nsec + 999999) / 1000000; /* round UP */
                }

                /* ppoll(..., sigmask, size): that mask while it waits */
                int64_t me = (num == 271 && a4) ? wait_mask_begin(a4, a5) : 0;
                if (me < 0) POLL_FAIL(me);
                int ready = do_poll(fd_table, have_fds ? kfds : NULL, nfds, timeout_ms);
                if (me) wait_mask_end(ready);

                if (have_fds && nfds > 0 && copy_to_user((void *)a1, kfds, nfds * sizeof(struct wl_pollfd)) != 0) {
                    POLL_FAIL(-14); /* -EFAULT */
                }
                if (many) kfree(many);
#undef POLL_FAIL
                return (uint64_t)ready;
            }

        case 23:  // SYS_select(nfds, readfds, writefds, exceptfds, struct timeval *)
        case 270: // SYS_pselect6(nfds, readfds, writefds, exceptfds, struct timespec *, {sigset *, size} *)
            return do_select(num, a1, a2, a3, a4, a5, regs, fd_table);
        case 41: // SYS_socket
            {
                int domain = (int)a1;
                int type   = (int)a2 & 0xFF; // mask off SOCK_NONBLOCK/SOCK_CLOEXEC flag bits

                /* This OS's network stack is IPv4-only -- no IPv6 anywhere
                   in drivers/net/. AF_INET6 (10) must fail here, at
                   socket() creation time, with a real error, exactly like
                   a real kernel built without IPv6 support would. Letting
                   it silently fall through to the generic mock branch
                   below (as it did before this check existed) was a real,
                   previously-invisible bug: SYS_connect() unconditionally
                   "succeeds" for any mock socket, so a caller doing real
                   Happy-Eyeballs-style dual-stack connection racing (e.g.
                   curl, which tries AAAA records before falling back to A
                   records) would believe its IPv6 attempt had genuinely
                   connected, then hang forever trying to actually use that
                   fake, unbacked fd for a real protocol handshake -- never
                   reaching the IPv4 fallback its own logic would otherwise
                   correctly take (confirmed on the real host: IPv6 connect
                   there fails fast with ENETUNREACH, and curl falls back to
                   IPv4 immediately). */
                if (domain == 10 /* AF_INET6 */) {
                    return (uint64_t)-97; // -EAFNOSUPPORT
                }

                /* AF_NETLINK (kernel/netlink.c): rtnetlink -- the machine's
                   interfaces, addresses and routes (ip, getifaddrs, glibc's
                   AI_ADDRCONFIG), or in an isolated network namespace only
                   acknowledgements -- and sock_diag's TCP list (ss). */
                if (domain == 16) {
                    /* ROUTE everywhere, SOCK_DIAG (ss) on the machine's network */
                    if ((int)a3 != 0 && ((int)a3 != 4 || proc->netns)) return (uint64_t)-93;   /* -EPROTONOSUPPORT */
                    int s = netlink_create((uint32_t)pid_to_ns(proc->pid, proc), (int)a3, !proc->netns);
                    if (s < 0) return (uint64_t)s;
                    int fd = get_free_fd(fd_table);
                    if (fd < 0) { netlink_unref(s); return (uint64_t)-24; }
                    VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                    if (!f) { netlink_unref(s); return (uint64_t)-12; }
                    memset(f, 0, sizeof(VfsFile));
                    str_copy(f->node.name, "[netlink]");
                    f->node.first_cluster = NETLINK_FD;
                    f->current_cluster = (uint32_t)s;
                    if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                    fd_set_open_flags(fd_flags, fd_oflags, fd,
                                      LINUX_O_RDWR | (((uint32_t)a2 & 04000) ? LINUX_O_NONBLOCK : 0) |
                                      (((uint32_t)a2 & 02000000) ? 02000000 : 0));
                    return (uint64_t)fd;
                }
                /* Real AF_UNIX sockets (kernel/unix_socket.c). */
                if (domain == 1 /* AF_UNIX */) {
                    int s = usock_create(type);
                    if (s < 0) return (uint64_t)-94; // -ESOCKTNOSUPPORT
                    return (uint64_t)install_usock(fd_table, fd_flags, fd_oflags, s, (uint32_t)a2);
                }

                /* Netlink and every other family: not supported, said so.
                   There used to be a mock fd here (sharing DEV_URANDOM's
                   sentinel: reads gave random bytes) -- GLib's network
                   monitor took those for routing messages and the WebKit
                   network process died on them. With the error it falls
                   back to its plain monitor, getifaddrs() to ioctls. */
                if (domain != 2 /* AF_INET */) return (uint64_t)-97;      // -EAFNOSUPPORT
                if (type != 1 && type != 2) return (uint64_t)-94;          // -ESOCKTNOSUPPORT (raw, seqpacket)

                int fd = get_free_fd(fd_table);
                if (fd < 0) return -24; // EMFILE

                VfsFile *sfile = kmalloc(sizeof(VfsFile));
                memset(sfile, 0, sizeof(VfsFile));
                if (domain == 2 /* AF_INET */ && type == 1 /* SOCK_STREAM */) {
                    sfile->node.first_cluster = SOCK_FD_TCP;
                    sfile->current_cluster    = TCP_FD_NOT_CONNECTED;
                } else if (domain == 2 /* AF_INET */ && type == 2 /* SOCK_DGRAM */) {
                    int udp_idx = udp_socket_create();
                    if (udp_idx < 0) {
                        kfree(sfile);
                        return (uint64_t)(int64_t)udp_idx;
                    }
                    sfile->node.first_cluster = SOCK_FD_UDP;
                    sfile->current_cluster    = (uint32_t)udp_idx;
                } else {
                    /* Other families (netlink, ...): unchanged mock. Shares
                       its sentinel with DEV_URANDOM -- a known wart. */
                    sfile->node.first_cluster = 0xFFFFFFF8;
                }
                if ((fd = fd_put(fd_table, fd, sfile)) < 0) { kfile_close(sfile); return (uint64_t)-24; }
                /* SOCK_NONBLOCK / SOCK_CLOEXEC in the type: they used to be
                   masked off and dropped, so curl's non-blocking socket
                   blocked in recvfrom() forever once the server went quiet. */
                fd_oflags[fd] = LINUX_O_RDWR | (((uint32_t)a2 & 04000) ? LINUX_O_NONBLOCK : 0);
                fd_flags[fd] = ((uint32_t)a2 & 02000000) ? FD_CLOEXEC : 0;
                return fd;
            }

        case 53: // SYS_socketpair(domain, type, protocol, int sv[2])
            {
                if ((int)a1 != 1 /* AF_UNIX */) return (uint64_t)-97; // -EAFNOSUPPORT
                if (!a4 || !user_probe_write(a4, 2 * sizeof(int))) return (uint64_t)-14; // -EFAULT
                int slots[2];
                int r = usock_pair((int)a2 & 0xFF, slots);
                if (r < 0) return (uint64_t)-94; // -ESOCKTNOSUPPORT
                int64_t fd0 = install_usock(fd_table, fd_flags, fd_oflags, slots[0], (uint32_t)a2);
                if (fd0 < 0) { usock_unref(slots[1]); return (uint64_t)fd0; }
                int64_t fd1 = install_usock(fd_table, fd_flags, fd_oflags, slots[1], (uint32_t)a2);
                if (fd1 < 0) {
                    VfsFile *f0 = fd_take(proc, (uint64_t)fd0);
                    if (f0) kfile_close(f0);
                    return (uint64_t)fd1;
                }
                const int two[2] = { (int)fd0, (int)fd1 };
                return copy_to_user((void *)a4, two, sizeof two) == 0 ? 0 : (uint64_t)-14;
            }

        case 42: // SYS_connect
            {
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) return -9; // EBADF

                VfsFile *file = fd_file(fd_table, (uint64_t)fd);
                /* an isolated network namespace has no IP network */
                if (proc->netns && (file->node.first_cluster == SOCK_FD_TCP || file->node.first_cluster == SOCK_FD_UDP))
                    return (uint64_t)-101;   /* -ENETUNREACH */
                if (file->node.first_cluster == USOCK_FD) {
                    char name[108]; uint32_t nlen;
                    int64_t r = sun_from_user(a2, a3, name, &nlen);
                    if (r < 0) return (uint64_t)r;
                    return (uint64_t)usock_connect((int)file->current_cluster, name, nlen,
                                                   (fd_oflags[fd] & LINUX_O_NONBLOCK) != 0);
                }

                struct linux_sockaddr_in addr;
                bool have_addr = (a2 != 0) && (copy_from_user(&addr, (const void *)a2, sizeof(addr)) == 0);

                /* TCP to this machine: the loopback (tcp_make_local()) */
                if (file->node.first_cluster == SOCK_FD_TCP && file->current_cluster == TCP_FD_NOT_CONNECTED &&
                    have_addr && addr.sin_family == 2 && inet_is_local(addr.sin_addr)) {
                    int64_t r = tcp_make_local(file, 0);
                    if (r < 0) return (uint64_t)r;
                    char name[16];
                    r = usock_connect((int)file->current_cluster, name, inet_make_name(name, ntohs(addr.sin_port)),
                                      (fd_oflags[fd] & LINUX_O_NONBLOCK) != 0);
                    if (r == -2) r = -111;                         /* nobody listens: -ECONNREFUSED */
                    return (uint64_t)r;
                }

                if (file->node.first_cluster == SOCK_FD_UDP) {
                    if (!have_addr) return -14; // EFAULT
                    if (addr.sin_family == 0) udp_socket_connect((int)file->current_cluster, 0, 0);   /* AF_UNSPEC: none any more */
                    else udp_socket_connect((int)file->current_cluster, addr.sin_addr, ntohs(addr.sin_port));
                    return 0;
                }

                if (file->node.first_cluster != SOCK_FD_TCP) {
                    return 0; // other mock sockets: pretend success (unchanged)
                }

                if (!have_addr) return -14; // EFAULT

                bool wait = !(fd_oflags[fd] & LINUX_O_NONBLOCK);
                bool fresh = file->current_cluster == TCP_FD_NOT_CONNECTED;
                if (fresh) {
                    int idx = tcp_open(addr.sin_addr, ntohs(addr.sin_port));
                    if (idx < 0) return (uint64_t)(int64_t)idx;
                    file->current_cluster = (uint32_t)idx;
                }
                /* (a reference of our own: it may sleep, and another thread
                   may close the fd meanwhile) */
                int idx = (int)file->current_cluster;
                tcp_ref(idx);
                int r = tcp_connect_result(idx, wait);
                bool failed = r < 0 && r != -4 && r != -106 && r != -114 && r != -115;
                if (failed && fd_file(fd_table, (uint64_t)fd) == file && file->current_cluster == (uint32_t)idx) {
                    file->current_cluster = TCP_FD_NOT_CONNECTED;       /* it may try again */
                    tcp_unref(idx);
                }
                tcp_unref(idx);
                return (uint64_t)(int64_t)r;
            }

        case 44: // SYS_sendto(fd, buf, len, flags, dest_addr, addrlen) -- dest_addr is a5
            {
                {   /* a Unix socket: outside the big lock */
                    int64_t ur;
                    if (usock_fast(44, a1, a2, a3, a4, a5, regs, &ur)) return (uint64_t)ur;
                    bkl_lock();
                }
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) return -9; // EBADF
                if (a3 != 0 && !user_check_read(a2, a3)) return -14; // EFAULT
                VfsFile *file = fd_file(fd_table, (uint64_t)fd);
                if (file->node.first_cluster == NETLINK_FD) {      /* the address is the kernel's: ignored */
                    UIoVecR v = { (const uint8_t *)a2, a3 };
                    return (uint64_t)kobj_writev(file, fd_oflags[fd], &v, 1);
                }
                if (proc->netns && (file->node.first_cluster == SOCK_FD_TCP || file->node.first_cluster == SOCK_FD_UDP))
                    return (uint64_t)-101;   /* -ENETUNREACH: an isolated network namespace */

                if (file->node.first_cluster == USOCK_FD) {
                    char name[108]; uint32_t nlen = 0;
                    if (a5) {
                        int64_t r = sun_from_user(a5, regs->r9, name, &nlen);
                        if (r < 0) return (uint64_t)r;
                    }
                    UIoVecR v = { (const uint8_t *)a2, a3 };
                    return (uint64_t)usock_send((int)file->current_cluster, &v, 1, NULL, 0, (int)a4,
                                                (fd_oflags[fd] & LINUX_O_NONBLOCK) != 0,
                                                a5 ? name : NULL, nlen);
                }

                if (file->node.first_cluster == SOCK_FD_UDP) {
                    struct linux_sockaddr_in addr;
                    bool have_addr = (a5 != 0) && (copy_from_user(&addr, (const void *)a5, sizeof(addr)) == 0);
                    uint32_t dst_ip   = have_addr ? addr.sin_addr : 0;
                    uint16_t dst_port = have_addr ? ntohs(addr.sin_port) : 0;
                    return (uint64_t)inet_send(file, fd_oflags[fd], a2, a3, (uint32_t)a4, dst_ip, dst_port);
                }

                if (file->node.first_cluster == SOCK_FD_TCP)
                    return (uint64_t)inet_send(file, fd_oflags[fd], a2, a3, (uint32_t)a4, 0, 0);
                // Non-TCP/UDP fds: fall back to plain write() semantics
                return syscall_dispatcher(1, a1, a2, a3, 0, 0, regs);
            }

        case 45: // SYS_recvfrom(fd, buf, len, flags, src_addr, addrlen) -- src_addr is a5, addrlen* is r9
            {
                {   /* a Unix socket: outside the big lock */
                    int64_t ur;
                    if (usock_fast(45, a1, a2, a3, a4, a5, regs, &ur)) return (uint64_t)ur;
                    bkl_lock();
                }
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) return -9; // EBADF
                if (a3 != 0 && !user_prepare_write(a2, a3)) return -14; // EFAULT
                VfsFile *file = fd_file(fd_table, (uint64_t)fd);
                if (file->node.first_cluster == NETLINK_FD) {
                    int64_t n = netlink_read_user(file, fd_oflags[fd], (uint8_t *)a2, a3, (int)a4, NULL);
                    if (n >= 0 && a5 && regs->r9) {                 /* from the kernel: sockaddr_nl, pid 0 */
                        uint8_t sa[12] = { 16, 0 };
                        uint32_t have, real = 12;
                        if (copy_from_user(&have, (const void *)regs->r9, 4) == 0) {
                            copy_to_user((void *)a5, sa, have < 12 ? have : 12);
                            copy_to_user((void *)regs->r9, &real, 4);
                        }
                    }
                    return (uint64_t)n;
                }

                if (file->node.first_cluster == USOCK_FD) {
                    UIoVecW v = { (uint8_t *)a2, a3 };
                    VfsFile *fds[USOCK_MAX_MSG_FDS];
                    uint32_t nfds = 0; int mflags = 0;
                    char src[108]; uint32_t srclen = 0;
                    int64_t n = usock_recv((int)file->current_cluster, &v, 1, (int)a4,
                                           (fd_oflags[fd] & LINUX_O_NONBLOCK) != 0,
                                           fds, USOCK_MAX_MSG_FDS, &nfds, &mflags, src, &srclen);
                    for (uint32_t i = 0; i < nfds; i++) kfile_close(fds[i]); /* no cmsg buffer: discarded */
                    if (n >= 0 && a5) {
                        int64_t r = sun_to_user(a5, regs->r9, src, srclen);
                        if (r < 0) return (uint64_t)r;
                    }
                    return (uint64_t)n;
                }

                if (file->node.first_cluster == SOCK_FD_UDP) {
                    uint32_t from_ip = 0;
                    uint16_t from_port = 0;
                    uint32_t full = 0;
                    int64_t n = inet_recv(file, fd_oflags[fd], a2, a3, (uint32_t)a4, &from_ip, &from_port, &full);
                    if (n < 0) return (uint64_t)n;
                    if (a4 & MSGF_TRUNC) n = full;
                    if (a5) {
                        struct linux_sockaddr_in addr;
                        addr.sin_family = 2; // AF_INET
                        addr.sin_port   = htons(from_port);
                        addr.sin_addr   = from_ip;
                        memset(addr.sin_zero, 0, sizeof(addr.sin_zero));
                        if (copy_to_user((void *)a5, &addr, sizeof(addr)) != 0) return (uint64_t)-14;
                        if (regs->r9) {
                            uint32_t addrlen = sizeof(struct linux_sockaddr_in);
                            if (copy_to_user((void *)regs->r9, &addrlen, sizeof(addrlen)) != 0) return (uint64_t)-14;
                        }
                    }
                    return (uint64_t)n;
                }

                if (file->node.first_cluster == SOCK_FD_TCP)
                    return (uint64_t)inet_recv(file, fd_oflags[fd], a2, a3, (uint32_t)a4, NULL, NULL, NULL);
                // Non-TCP/UDP fds: fall back to plain read() semantics
                return syscall_dispatcher(0, a1, a2, a3, 0, 0, regs);
            }

        case 46: // SYS_sendmsg(fd, const struct msghdr *, flags)
            {
                {   /* a Unix socket: outside the big lock */
                    int64_t ur;
                    if (usock_fast(46, a1, a2, a3, a4, a5, regs, &ur)) return (uint64_t)ur;
                    bkl_lock();
                }
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) return (uint64_t)-9; // EBADF
                struct linux_msghdr mh;
                if (!a2 || copy_from_user(&mh, (const void *)a2, sizeof(mh)) != 0) return (uint64_t)-14;
                if (mh.msg_iovlen > IOV_MAX_LOCAL) return (uint64_t)-22; // EINVAL

                if (!fd_is_usock(fd_table, (uint64_t)fd)) {
                    if (proc->netns && (fd_file(fd_table, (uint64_t)fd)->node.first_cluster == SOCK_FD_TCP ||
                                        fd_file(fd_table, (uint64_t)fd)->node.first_cluster == SOCK_FD_UDP))
                        return (uint64_t)-101;   /* -ENETUNREACH */
                    VfsFile *sf = fd_file(fd_table, (uint64_t)fd);
                    if (is_inet_fd(sf)) {
                        struct { uint64_t base, len; } v[IOV_MAX_LOCAL];
                        if (mh.msg_iovlen && copy_from_user(v, (const void *)mh.msg_iov, mh.msg_iovlen * 16) != 0) return (uint64_t)-14;
                        if (sf->node.first_cluster == SOCK_FD_TCP) {
                            int64_t done = 0;
                            for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
                                if (!v[i].len) continue;
                                if (!user_check_read(v[i].base, v[i].len)) return done ? (uint64_t)done : (uint64_t)-14;
                                int64_t r = inet_send(sf, fd_oflags[fd], v[i].base, v[i].len, (uint32_t)a3, 0, 0);
                                if (r < 0) return done ? (uint64_t)done : (uint64_t)r;
                                done += r;
                                if ((uint64_t)r < v[i].len) break;
                            }
                            return (uint64_t)done;
                        }
                        /* one datagram of all the pieces, to the address given
                           (each piece was one, and the address was not read) */
                        uint8_t k[UDP_MAX_PAYLOAD];
                        uint64_t n = 0;
                        for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
                            if (v[i].len > sizeof k - n) return (uint64_t)-90;                      /* -EMSGSIZE */
                            if (v[i].len && copy_from_user(k + n, (const void *)v[i].base, v[i].len) != 0) return (uint64_t)-14;
                            n += v[i].len;
                        }
                        struct linux_sockaddr_in to = { 0 };
                        if (mh.msg_name && (mh.msg_namelen < sizeof to || copy_from_user(&to, (const void *)mh.msg_name, sizeof to) != 0)) return (uint64_t)-14;
                        return (uint64_t)(int64_t)udp_socket_sendto((int)sf->current_cluster, k, (uint32_t)n, to.sin_addr, ntohs(to.sin_port));
                    }
                    /* pipes etc.: no ancillary data here -- gather write */
                    return syscall_dispatcher(20, a1, mh.msg_iov, mh.msg_iovlen, 0, 0, regs);
                }
                /* (a Unix socket was usock_fast()'s: one closed meanwhile) */
                return (uint64_t)-9;
            }

        case 47: // SYS_recvmsg(fd, struct msghdr *, flags)
            {
                {   /* a Unix socket: outside the big lock */
                    int64_t ur;
                    if (usock_fast(47, a1, a2, a3, a4, a5, regs, &ur)) return (uint64_t)ur;
                    bkl_lock();
                }
                int fd = (int)a1;
                if (fd < 0 || fd >= MAX_OPEN_FILES || fd_file(fd_table, (uint64_t)fd) == NULL) return (uint64_t)-9; // EBADF
                struct linux_msghdr mh;
                if (!a2 || copy_from_user(&mh, (const void *)a2, sizeof(mh)) != 0) return (uint64_t)-14;
                if (mh.msg_iovlen > IOV_MAX_LOCAL) return (uint64_t)-22; // EINVAL

                if (!fd_is_usock(fd_table, (uint64_t)fd)) {
                    bool nl = fd_file(fd_table, (uint64_t)fd)->node.first_cluster == NETLINK_FD;
                    bool trunc = false;
                    int64_t n;
                    VfsFile *rf = fd_file(fd_table, (uint64_t)fd);
                    if (is_inet_fd(rf)) {
                        /* the flags honoured (readv() has none: MSG_DONTWAIT
                           waited, MSG_PEEK took), and the sender said */
                        struct { uint64_t base, len; } v[IOV_MAX_LOCAL];
                        if (mh.msg_iovlen && copy_from_user(v, (const void *)mh.msg_iov, mh.msg_iovlen * 16) != 0) return (uint64_t)-14;
                        for (uint64_t i = 0; i < mh.msg_iovlen; i++)
                            if (v[i].len && !user_prepare_write(v[i].base, v[i].len)) return (uint64_t)-14;
                        bool udp = rf->node.first_cluster == SOCK_FD_UDP;
                        struct linux_sockaddr_in from;
                        memset(&from, 0, sizeof from);
                        mh.msg_flags = 0;
                        if (udp) {
                            uint8_t k[2048];
                            uint32_t full = 0; uint16_t port = 0;
                            n = inet_recv(rf, fd_oflags[fd], (uint64_t)(uintptr_t)k, sizeof k, (uint32_t)a3, &from.sin_addr, &port, &full);
                            if (n < 0) return (uint64_t)n;
                            from.sin_family = 2; from.sin_port = htons(port);
                            uint64_t off = 0;
                            for (uint64_t i = 0; i < mh.msg_iovlen && off < (uint64_t)n; i++) {
                                uint64_t c = v[i].len < (uint64_t)n - off ? v[i].len : (uint64_t)n - off;
                                if (c && copy_to_user((void *)v[i].base, k + off, c) != 0) return (uint64_t)-14;
                                off += c;
                            }
                            if (off < (uint64_t)n) mh.msg_flags = MSGF_TRUNC;
                            n = (a3 & MSGF_TRUNC) ? (int64_t)full : (int64_t)off;
                        } else {
                            n = 0;
                            for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
                                if (!v[i].len) continue;
                                int64_t r = inet_recv(rf, fd_oflags[fd], v[i].base, v[i].len, (uint32_t)a3 | (n ? MSGF_DONTWAIT : 0), NULL, NULL, NULL);
                                if (r < 0) { if (!n) return (uint64_t)r; break; }
                                n += r;
                                if ((uint64_t)r < v[i].len || (a3 & MSGF_PEEK)) break;
                            }
                        }
                        uint32_t have = mh.msg_name && udp ? mh.msg_namelen : 0;
                        if (have && copy_to_user((void *)mh.msg_name, &from, have < sizeof from ? have : sizeof from) != 0) return (uint64_t)-14;
                        mh.msg_namelen = have ? sizeof from : 0;
                        mh.msg_controllen = 0;
                        if (copy_to_user((void *)a2, &mh, sizeof(mh)) != 0) return (uint64_t)-14;
                        return (uint64_t)n;
                    }
                    if (nl) {   /* one datagram into the first buffer, the flags honoured */
                        struct { uint8_t *base; uint64_t len; } v0 = { NULL, 0 };
                        if (mh.msg_iovlen && copy_from_user(&v0, (const void *)mh.msg_iov, sizeof(v0)) != 0) return (uint64_t)-14;
                        n = netlink_read_user(fd_file(fd_table, (uint64_t)fd), fd_oflags[fd], v0.base, v0.len, (int)a3, &trunc);
                    } else
                        n = (int64_t)syscall_dispatcher(19, a1, mh.msg_iov, mh.msg_iovlen, 0, 0, regs);
                    if (n >= 0) {
                        mh.msg_controllen = 0; mh.msg_flags = trunc ? 0x20 /* MSG_TRUNC */ : 0; mh.msg_namelen = 0;
                        if (nl && mh.msg_name) {                  /* from the kernel: sockaddr_nl, port 0 */
                            uint8_t sa[12] = { 16, 0 };
                            if (copy_to_user((void *)mh.msg_name, sa, 12) != 0) return (uint64_t)-14;
                            mh.msg_namelen = 12;
                        }
                        if (copy_to_user((void *)a2, &mh, sizeof(mh)) != 0) return (uint64_t)-14;
                    }
                    return (uint64_t)n;
                }

                /* (a Unix socket was usock_fast()'s: one closed meanwhile) */
                return (uint64_t)-9;
            }

        case 49: // SYS_bind
            if (fd_is_usock(fd_table, a1)) {
                char name[108]; uint32_t nlen;
                int64_t r = sun_from_user(a2, a3, name, &nlen);
                if (r < 0) return (uint64_t)r;
                if (nlen && name[0]) {
                    /* a filesystem name is a node in the filesystem (chmod,
                       stat, unlink work on it); taken already -> EADDRINUSE */
                    PATH_BUF(path);
                    uint32_t k = 0;
                    while (k < nlen && name[k] && k < MAX_PATH - 1) { path[k] = name[k]; k++; }
                    path[k] = 0;
                    VfsStat bst;
                    if (vfs_lstat(path, &bst)) return (uint64_t)-98;   /* -EADDRINUSE */
                    /* the file first: the socket is known by its inode */
                    if (!vfs_mksock(path)) return (uint64_t)-2;           /* no such directory */
                    r = usock_bind((int)fd_file(fd_table, a1)->current_cluster, name, nlen);
                    if (r != 0) vfs_delete(path);
                    return (uint64_t)r;
                }
                return (uint64_t)usock_bind((int)fd_file(fd_table, a1)->current_cluster, name, nlen);
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP &&
                fd_file(fd_table, a1)->current_cluster == TCP_FD_NOT_CONNECTED && a2) {
                /* a TCP socket bound to a local address: a loopback listener
                   to be (see tcp_make_local()) */
                struct linux_sockaddr_in addr;
                if (copy_from_user(&addr, (const void *)a2, sizeof(addr)) != 0) return (uint64_t)-14;
                if (addr.sin_family != 2) return (uint64_t)-97;            /* -EAFNOSUPPORT */
                if (!inet_is_local(addr.sin_addr)) return (uint64_t)-99;   /* -EADDRNOTAVAIL */
                return (uint64_t)tcp_make_local(fd_file(fd_table, a1), ntohs(addr.sin_port));
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_UDP) {
                struct linux_sockaddr_in addr;
                if (!a2 || copy_from_user(&addr, (const void *)a2, sizeof(addr)) != 0) return (uint64_t)-14;
                return (uint64_t)(int64_t)udp_socket_bind((int)fd_file(fd_table, a1)->current_cluster, ntohs(addr.sin_port),
                                                          (fd_file(fd_table, a1)->flags & VFS_F_REUSE) != 0);
            }
            return 0; // other sockets: pretend success (unchanged)

        case 50: // SYS_listen
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP &&
                fd_file(fd_table, a1)->current_cluster == TCP_FD_NOT_CONNECTED) {
                /* never bound: an ephemeral port, as Linux autobinds */
                int64_t r = tcp_make_local(fd_file(fd_table, a1), 0);
                if (r < 0) return (uint64_t)r;
            }
            if (fd_is_usock(fd_table, a1)) return (uint64_t)usock_listen((int)fd_file(fd_table, a1)->current_cluster, (int)a2);
            return 0;

        case 48: // SYS_shutdown
            if (fd_is_usock(fd_table, a1)) return (uint64_t)usock_shutdown((int)fd_file(fd_table, a1)->current_cluster, (int)a2);
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP) {
                if (fd_file(fd_table, a1)->current_cluster == TCP_FD_NOT_CONNECTED) return (uint64_t)-107;   /* -ENOTCONN */
                return (uint64_t)(int64_t)tcp_sock_shutdown((int)fd_file(fd_table, a1)->current_cluster, (int)a2);
            }
            return 0;

        case 54: // SYS_setsockopt
            /* SO_PASSCRED on a unix socket: SCM_CREDENTIALS with what is received */
            if (fd_is_usock(fd_table, a1) && (int)a2 == SOL_SOCKET_LVL && (int)a3 == 16) {
                int on = 0;
                if (!a4 || a5 < sizeof(int) || copy_from_user(&on, (const void *)a4, sizeof(int)) != 0) return (uint64_t)-14;
                return (uint64_t)usock_set_passcred((int)fd_file(fd_table, a1)->current_cluster, on != 0);
            }
            /* SO_REUSEADDR, SO_REUSEPORT: a UDP port may be shared (mDNS's 5353) */
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_UDP &&
                (int)a2 == SOL_SOCKET_LVL && ((int)a3 == 2 || (int)a3 == 15)) {
                int on = 0;
                if (!a4 || a5 < sizeof(int) || copy_from_user(&on, (const void *)a4, sizeof(int)) != 0) return (uint64_t)-14;
                if (on) fd_file(fd_table, a1)->flags |= VFS_F_REUSE; else fd_file(fd_table, a1)->flags &= ~VFS_F_REUSE;
                return 0;
            }
            return 0; // accepted and ignored (buffer sizes, ...)

        case 55: // SYS_getsockopt(fd, level, optname, optval, optlen*)
            if (fd_is_usock(fd_table, a1) && (int)a2 == SOL_SOCKET_LVL) {
                int s = (int)fd_file(fd_table, a1)->current_cluster;
                uint8_t val[16];
                uint32_t vlen = sizeof(int);
                int iv = 0;
                switch ((int)a3) {
                    case 17: { /* SO_PEERCRED */
                        struct UCred c;
                        usock_peercred(s, &c);
                        /* the pid as the caller's pid namespace numbers it */
                        if (c.pid > 0) c.pid = (int32_t)pid_to_ns((uint64_t)c.pid, proc);
                        memcpy(val, &c, sizeof(c));
                        vlen = sizeof(c);
                        break;
                    }
                    case 16: iv = usock_passcred(s, NULL) ? 1 : 0; break;   /* SO_PASSCRED */
                    case 3:  iv = usock_type(s); break;          /* SO_TYPE */
                    case 4:  iv = (int)usock_sock_error(s); break; /* SO_ERROR */
                    case 7:                                        /* SO_SNDBUF */
                    case 8:  iv = 208 * 1024; break;               /* SO_RCVBUF */
                    case 39: {                                     /* SO_DOMAIN: AF_UNIX, or AF_INET (loopback TCP) */
                        char nm[108]; uint32_t nl = 0;
                        iv = (usock_getname(s, false, nm, &nl) == 0 && inet_name(nm, nl, NULL)) ? 2 : 1;
                        break;
                    }
                    /* SO_PEERSEC (no security module), SO_PEERGROUPS,
                       SO_PEERPIDFD: not here. "0" for SO_PEERPIDFD was a pidfd
                       numbered 0 to dbus-daemon -- it closed its own stdin
                       with the connection and lost track of its fds */
                    case 31: case 59: case 77:
                        return (uint64_t)-92;                      /* -ENOPROTOOPT */
                    default: iv = 0; break;                        /* SO_PASSCRED etc. */
                }
                if (vlen == sizeof(int)) memcpy(val, &iv, sizeof(int));
                if (a4 && a5) {
                    uint32_t have;
                    if (copy_from_user(&have, (const void *)a5, sizeof(have)) != 0) return (uint64_t)-14;
                    uint32_t c = vlen < have ? vlen : have;
                    if (c && copy_to_user((void *)a4, val, c) != 0) return (uint64_t)-14;
                    if (copy_to_user((void *)a5, &vlen, sizeof(vlen)) != 0) return (uint64_t)-14;
                }
                return 0;
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) &&
                (fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_UDP ||
                 fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP)) {
                /* IPv4 sockets: what they are (Python's ssl checks SO_TYPE);
                   other options read as 0. It used to write nothing. */
                bool tcp = fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP;
                int iv = 0;
                if ((int)a2 == SOL_SOCKET_LVL) {
                    switch ((int)a3) {
                        case 3:  iv = tcp ? 1 : 2; break;          /* SO_TYPE: STREAM / DGRAM */
                        case 4:                                    /* SO_ERROR: how connect() went */
                            if (tcp && fd_file(fd_table, a1)->current_cluster != TCP_FD_NOT_CONNECTED)
                                iv = tcp_sock_error((int)fd_file(fd_table, a1)->current_cluster);
                            break;
                        case 7:
                        case 8:  iv = 208 * 1024; break;           /* SO_SNDBUF, SO_RCVBUF */
                        case 38: iv = tcp ? 6 : 17; break;         /* SO_PROTOCOL */
                        case 39: iv = 2; break;                    /* SO_DOMAIN: AF_INET */
                    }
                }
                if (a4 && a5) {
                    uint32_t have, vlen = sizeof(int);
                    if (copy_from_user(&have, (const void *)a5, sizeof(have)) != 0) return (uint64_t)-14;
                    uint32_t c = vlen < have ? vlen : have;
                    if (c && copy_to_user((void *)a4, &iv, c) != 0) return (uint64_t)-14;
                    if (copy_to_user((void *)a5, &vlen, sizeof(vlen)) != 0) return (uint64_t)-14;
                }
                return 0;
            }
            return 0; // other sockets: pretend success (unchanged)

        case 51: // SYS_getsockname
        case 52: // SYS_getpeername
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) && fd_file(fd_table, a1)->node.first_cluster == NETLINK_FD) {
                uint8_t sa[12] = { 16, 0 };
                uint32_t pidv = num == 51 ? (uint32_t)pid_to_ns(proc->pid, proc) : 0;
                memcpy(sa + 4, &pidv, 4);
                uint32_t have, real = 12;
                if (!a2 || !a3 || copy_from_user(&have, (const void *)a3, 4) != 0) return (uint64_t)-14;
                if (copy_to_user((void *)a2, sa, have < 12 ? have : 12) != 0) return (uint64_t)-14;
                if (copy_to_user((void *)a3, &real, 4) != 0) return (uint64_t)-14;
                return 0;
            }
            if (fd_is_usock(fd_table, a1)) {
                char name[108]; uint32_t nlen = 0;
                int64_t r = usock_getname((int)fd_file(fd_table, a1)->current_cluster, num == 52, name, &nlen);
                if (r < 0) return (uint64_t)r;
                return (uint64_t)sun_to_user(a2, a3, name, nlen);
            }
            if (a1 < MAX_OPEN_FILES && fd_file(fd_table, a1) &&
                (fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_UDP ||
                 fd_file(fd_table, a1)->node.first_cluster == SOCK_FD_TCP)) {
                /* IPv4 names. glibc's getaddrinfo() connect()s a UDP
                   socket to each answer and asks getsockname() for the
                   source address to sort them -- it asserts the family
                   (the old "return 0, write nothing" killed WebKit's
                   network process on the first HTTPS name lookup). */
                VfsFile *f = fd_file(fd_table, a1);
                uint32_t ip = 0;
                uint16_t port = 0;
                if (f->node.first_cluster == SOCK_FD_UDP) {
                    int idx = (int)f->current_cluster;
                    bool connected = udp_socket_remote(idx, &ip, &port);
                    if (num == 52) {
                        if (!connected) return (uint64_t)-107;          /* -ENOTCONN */
                    } else {
                        ip = connected ? net_get_ip() : 0;               /* source address once connected */
                        port = udp_socket_local_port(idx);
                    }
                } else {
                    bool ok = f->current_cluster != TCP_FD_NOT_CONNECTED &&
                              tcp_sock_name((int)f->current_cluster, num == 52, &ip, &port);
                    if (num == 52 && !ok) return (uint64_t)-107;         /* -ENOTCONN */
                }
                struct linux_sockaddr_in sa;
                memset(&sa, 0, sizeof(sa));
                sa.sin_family = 2; /* AF_INET */
                sa.sin_port = htons(port);
                sa.sin_addr = ip;
                uint32_t len;
                if (!a2 || !a3 || copy_from_user(&len, (const void *)a3, sizeof(len)) != 0) return (uint64_t)-14;
                uint32_t n = len < sizeof(sa) ? len : (uint32_t)sizeof(sa);
                uint32_t full = (uint32_t)sizeof(sa);
                if (copy_to_user((void *)a2, &sa, n) != 0 ||
                    copy_to_user((void *)a3, &full, sizeof(full)) != 0) return (uint64_t)-14;
                return 0;
            }
            if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;  /* -EBADF */
            return (uint64_t)-88;                                            /* -ENOTSOCK */

        case 43:  // SYS_accept(fd, addr, addrlen*)
        case 288: // SYS_accept4(fd, addr, addrlen*, flags)
            {
                if (fd_is_usock(fd_table, a1)) {
                    uint32_t aflags = (num == 288) ? (uint32_t)a4 : 0;
                    int64_t s = usock_accept((int)fd_file(fd_table, a1)->current_cluster,
                                             (fd_oflags[a1] & LINUX_O_NONBLOCK) != 0);
                    if (s < 0) return (uint64_t)s;
                    int64_t nfd = install_usock(fd_table, fd_flags, fd_oflags, (int)s, aflags);
                    if (nfd < 0) return (uint64_t)nfd;
                    /* the connecting side is (almost always) unnamed */
                    char name[108]; uint32_t nlen = 0;
                    usock_getname((int)s, true, name, &nlen);
                    int64_t r = sun_to_user(a2, a3, name, nlen);
                    if (r < 0) return (uint64_t)r;
                    return (uint64_t)nfd;
                }
                // Non-AF_UNIX (MVP Phase 1, no clients): just yield
                sched_yield();
                return -11; // EAGAIN
            }

        case 213: // SYS_epoll_create
        case 291: // SYS_epoll_create1(flags): EPOLL_CLOEXEC = O_CLOEXEC
            {
                int slot = -1;
                for (int i = 0; i < MAX_EPOLL_INSTANCES; i++)
                    if (!epoll_instances[i]) { slot = i; break; }
                if (slot < 0) return (uint64_t)-23;        /* -ENFILE */
                int fd = get_free_fd(fd_table);
                if (fd < 0) return (uint64_t)-24;          /* -EMFILE */
                EpollInstance *ni = kmalloc(sizeof(EpollInstance));
                if (!ni) return (uint64_t)-12;
                VfsFile *efile = kmalloc(sizeof(VfsFile));
                if (!efile) { kfree(ni); return (uint64_t)-12; }
                memset(efile, 0, sizeof(VfsFile));
                str_copy(efile->node.name, "[eventpoll]");
                efile->node.first_cluster = EPOLL_FD;
                efile->current_cluster = (uint32_t)slot;
                ni->refs = 1;
                ni->idx = (uint32_t)slot;
                ni->num_watches = ni->cap_watches = 0;
                ni->watches = NULL;
                __atomic_store_n(&epoll_instances[slot], ni, __ATOMIC_RELEASE);
                if ((fd = fd_put(fd_table, fd, efile)) < 0) { kfile_close(efile); return (uint64_t)-24; }
                fd_set_open_flags(fd_flags, fd_oflags, fd, (num == 291 && (a1 & 02000000)) ? 02000000 : 0);
                return fd;
            }

        case 233: // SYS_epoll_ctl(epfd, op, fd, struct epoll_event *)
            {
                int epfd = (int)a1;
                int op = (int)a2;
                int fd = (int)a3;

                EpollInstance *inst = get_epoll_instance(fd_table, epfd);
                if (!inst) return (uint64_t)-9;            /* -EBADF (or -EINVAL: not an epoll) */
                VfsFile *tf = fd < 0 || fd >= MAX_OPEN_FILES ? NULL : fd_file(fd_table, (uint64_t)fd);
                if (!tf) return (uint64_t)-9;
                if (fd == epfd) return (uint64_t)-22;
                if (tf->node.first_cluster < 0xFFFFFF00u) return (uint64_t)-1;   /* -EPERM: a file is always ready (Linux) */

                struct epoll_event event;
                if (op != EPOLL_CTL_DEL) { // real epoll_ctl allows event==NULL only for DEL
                    if (copy_from_user(&event, (const void *)a4, sizeof(event)) != 0) return (uint64_t)-14;
                }
                if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD) return (uint64_t)-22;
                /* found and changed in one step: another thread's close()
                   moves the list */
                struct EpollWatch *nw = NULL, *ow = NULL;
                int ncap = 0;
                int64_t err;
                for (;;) {
                    err = 0;
                    int want = 0, at = -1;
                    uint64_t fl = spin_lock_irqsave(&g_fdtab_lock);
                    spin_lock(&g_epoll_lock);
                    for (int i = 0; i < inst->num_watches; i++)
                        if (inst->watches[i].target_fd == fd) { at = i; break; }
                    if (op == EPOLL_CTL_ADD) {
                        if (at >= 0) err = -17;                                    /* -EEXIST */
                        else if (fd_table[fd] != tf) err = -9;                     /* closed meanwhile */
                        else if (inst->num_watches >= MAX_EPOLL_WATCHES) err = -28; /* -ENOSPC */
                        else if (inst->num_watches >= inst->cap_watches && ncap <= inst->num_watches)
                            want = inst->cap_watches ? inst->cap_watches * 2 : 16;
                        else {
                            if (inst->num_watches >= inst->cap_watches) {
                                ow = inst->watches;
                                if (inst->num_watches) memcpy(nw, ow, (uint64_t)inst->num_watches * sizeof *nw);
                                inst->watches = nw;
                                inst->cap_watches = ncap;
                                nw = NULL;
                            }
                            inst->watches[inst->num_watches++] =
                                (struct EpollWatch){ .target_fd = fd, .target_file = tf, .ev = event, .armed = true };
                            tf->epolled = true;
                        }
                    } else if (at < 0) {
                        err = -2;                                                  /* -ENOENT */
                    } else if (op == EPOLL_CTL_DEL) {
                        inst->watches[at] = inst->watches[--inst->num_watches];
                    } else {
                        inst->watches[at].ev = event;
                        inst->watches[at].armed = true;
                        inst->watches[at].out_reported = false;
                    }
                    spin_unlock(&g_epoll_lock);
                    spin_unlock_irqrestore(&g_fdtab_lock, fl);
                    if (!want) break;
                    if (nw) kfree(nw);
                    ncap = want;
                    nw = kmalloc((uint64_t)ncap * sizeof *nw);
                    if (!nw) return (uint64_t)-12;
                }
                if (nw) kfree(nw);
                if (ow) kfree(ow);
                if (err) return (uint64_t)err;
                waitqueue_wake_all(&g_poll_any_wq);        /* a waiter re-evaluates its set */
                return 0;
            }

        case 232: // SYS_epoll_wait(epfd, events, maxevents, timeout ms)
        case 281: // SYS_epoll_pwait(..., sigmask, sigsetsize)
            {
                int64_t er;
                if ((num == 232 || !a5) && epoll_fast(a1, a2, (int)a3, &a4, &er)) return (uint64_t)er;
                bkl_lock();
                int epfd = (int)a1;
                int maxevents = (int)a3;
                if (maxevents <= 0) return (uint64_t)-22;
                if (maxevents > MAX_EPOLL_EVENTS) maxevents = MAX_EPOLL_EVENTS;
                if (!user_probe_write(a2, (uint64_t)maxevents * sizeof(struct epoll_event)))
                    return (uint64_t)-14; /* -EFAULT */
                int timeout_ms = (int)(int32_t)a4;
                EpollInstance *inst = get_epoll_instance(fd_table, epfd);
                if (!inst) return (uint64_t)-9;
                int64_t me = (num == 281 && a5) ? wait_mask_begin(a5, regs->r9) : 0;
                if (me < 0) return (uint64_t)me;
                /* hold the instance while waiting: a close of its last fd
                   meanwhile must not hand the slot to a new epoll */
                epoll_ref(inst->idx);
                uint64_t deadline = timeout_ms < 0 ? SCHED_NO_DEADLINE : timer_get_ms() + (uint64_t)timeout_ms;
                struct epoll_event out[MAX_EPOLL_EVENTS];
                int64_t got;
                for (;;) {
                    uint64_t seq = waitqueue_seq();   /* see do_poll() */
                    got = epoll_collect(inst, fd_table, out, maxevents);
                    if (got > 0 || timeout_ms == 0) break;
                    uint64_t now = timer_get_ms();
                    if (deadline != SCHED_NO_DEADLINE && now >= deadline) { got = 0; break; }
                    if (sched_dying() || sleep_interrupted()) { got = -LNX_EINTR; break; }
                    /* every pipe/socket/timerfd change and every epoll_ctl
                       wakes this queue; the nap bounds the rest (TCP, PTYs) */
                    uint64_t nap = now + 50, tw = epoll_next_timer(inst, fd_table, 0);
                    if (deadline != SCHED_NO_DEADLINE && nap > deadline) nap = deadline;
                    if (tw && tw < nap) nap = tw;               /* a watched timerfd's expiry */
                    waitqueue_wait_ms_seq(&g_poll_any_wq, nap, seq);
                }
                epoll_unref(inst->idx);            /* inst may be gone after this */
                if (me) wait_mask_end(got);
                if (got > 0 && copy_to_user((void *)a2, out, (uint64_t)got * sizeof(struct epoll_event)) != 0)
                    return (uint64_t)-14;
                return (uint64_t)got;
            }

        case 26: // SYS_msync(addr, len, flags): shared file pages to their files
            {
                if (a1 & (PAGE_SIZE - 1)) return (uint64_t)-22;   /* -EINVAL */
                if (a3 & 0x4 /* MS_SYNC */ || a3 & 0x1 /* MS_ASYNC */ || !a3)
                    shmap_sync_range(sched_current()->proc, a1, a1 + a2);
                return 0;
            }

        case 318: // SYS_getrandom (Linux standard)
            {
                return (uint64_t)random_to_user(a1, a2);
            }

        case 149: // SYS_mlock(addr, len)
        case 325: // SYS_mlock2(addr, len, flags)
        case 150: // SYS_munlock(addr, len)
        case 151: // SYS_mlockall(flags)
        case 152: // SYS_munlockall
            return (uint64_t)do_mlock(proc, num, a1, a2, a3);

        case 162: // SYS_sync
        case 74:  // SYS_fsync(fd)
        case 75:  // SYS_fdatasync(fd)
        case 306: // SYS_syncfs(fd)
            {
                /* the write-back cache, all of it, on the disk now (one
                   filesystem: fsync of one file flushes everything) */
                extern bool ext2_flush(void);
                const bool had = bkl_drop();
                sched_current()->fs_unlocked = true;
                bool ok = ext2_flush();
                sched_current()->fs_unlocked = false;
                bkl_retake(had);
                return ok ? 0 : (uint64_t)-5;   /* -EIO: not all of it reached the disk */
            }

        case 28: // SYS_madvise(addr, len, advice)
            {
                /* MADV_DONTNEED (4) / MADV_FREE (8): Linux promises that a
                   private anonymous page reads as zero afterwards, a private
                   file page as the file again -- allocators (WebKit's libpas,
                   glibc) give memory back this way and may count on it. On
                   demand-paged regions: drop the page, the next touch faults
                   a fresh one in. Shared pages keep their data (and are
                   left alone); everything else is advice and ignored. */
                if (a3 != 4 && a3 != 8) return 0;
                if (a1 & (PAGE_SIZE - 1)) return (uint64_t)-22;
                uint64_t len = (a2 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
                if (len == 0) return 0;
                if (!user_map_range_ok(a1, len)) return (uint64_t)-22;
                PageTable *pml4 = vmm_get_current_pml4();
                uint64_t end = a1 + len;
                vmm_tlb_batch_begin();   /* other cores running this process: one flush, not one a page */
                for (uint64_t a = vmm_next_mapped(pml4, a1, end); a < end;
                     a = vmm_next_mapped(pml4, a + PAGE_SIZE, end)) {
                    VMA *v = vma_find(proc, a);
                    if (!v || !(v->flags & VMA_LAZY)) continue;
                    if (vmm_get_pte(pml4, a) & PAGE_SHARED_MAP) continue;
                    user_unmap_page(pml4, a);
                }
                vmm_tlb_batch_end();
                return 0;
            }

        case 35: // SYS_nanosleep (Linux standard)
            {
                struct timespec {
                    int64_t tv_sec;
                    int64_t tv_nsec;
                };
                struct timespec reqv, *req = &reqv;
                if (a1) {
                    if (copy_from_user(&reqv, (const void *)a1, sizeof(reqv)) != 0) return (uint64_t)-14; /* -EFAULT */
                    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000) {
                        return (uint64_t)-22; /* -EINVAL */
                    }
                    /* (~290 years at most: no wrapping into a short sleep) */
                    uint64_t sec = (uint64_t)req->tv_sec;
                    if (sec > 9000000000ull) sec = 9000000000ull;
                    return sleep_until(sched_clock_ns() + sec * 1000000000ull + (uint64_t)req->tv_nsec, a2);
                }
                return 0;
            }

        case 230: // SYS_clock_nanosleep(clockid, flags, req, rem)
            {
                /* glibc's nanosleep()/usleep()/sleep() all come here; it was
                   missing, so every sleep returned at once with ENOSYS. */
                int clk = (int)a1;
                if (clk != 0 /* REALTIME */ && clk != 1 /* MONOTONIC */ &&
                    clk != 7 /* BOOTTIME */ && clk != 4 /* MONOTONIC_RAW */) return (uint64_t)-22;
                struct { int64_t tv_sec, tv_nsec; } ts;
                if (copy_from_user(&ts, (const void *)a3, sizeof(ts)) != 0) return (uint64_t)-14;
                if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return (uint64_t)-22;
                uint64_t sec = (uint64_t)ts.tv_sec;
                if (sec > 9000000000ull) sec = 9000000000ull;
                uint64_t ns = sec * 1000000000ull + (uint64_t)ts.tv_nsec, now = sched_clock_ns();
                if (!(a2 & 1)) return sleep_until(now + ns, a4);
                /* TIMER_ABSTIME: target on that clock -- as clock_gettime reads it; no rem */
                uint64_t clock_now = clk == 0 ? rtc_get_unix_time_ns() : now;
                return sleep_until(ns > clock_now ? now + (ns - clock_now) : now, 0);
            }

        case 332: // SYS_statx(dirfd, path, flags, mask, struct statx *)
            {
                /* Qt (and newer glibc) try statx first; -ENOSYS cost every
                   stat a second syscall. Filled from the same data stat()
                   gives. */
                char c1;
                if (!a5 || !a2 || copy_from_user(&c1, (const void *)a2, 1) != 0) return (uint64_t)-14;
                struct linux_stat st;
                if (c1) {
                    int64_t r = stat_path((int)a1, a2, (uint32_t)a3, &st);
                    if (r < 0) return (uint64_t)r;
                } else {
                    if (!(a3 & 0x1000)) return (uint64_t)-2;
                    if (!disk_file(a1)) bkl_lock();
                    VfsFile *f = a1 < MAX_OPEN_FILES ? fd_file(fd_table, a1) : NULL;
                    if (f) fill_stat_from_fd(&st, f);
                    else if (std_console(proc, a1)) fill_stat_console(&st);
                    else return (uint64_t)-9;
                }
                struct {
                    uint32_t mask, blksize; uint64_t attributes;
                    uint32_t nlink, uid, gid; uint16_t mode, pad1;
                    uint64_t ino, size, blocks, attributes_mask;
                    struct { int64_t sec; uint32_t nsec; int32_t pad; } atime, btime, ctime, mtime;
                    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
                    uint64_t spare[14];
                } sx;
                _Static_assert(sizeof(sx) == 256, "struct statx layout");
                memset(&sx, 0, sizeof(sx));
                sx.mask = 0x7FF;                       /* STATX_BASIC_STATS */
                sx.blksize = (uint32_t)st.st_blksize;
                sx.nlink = (uint32_t)st.st_nlink;
                sx.uid = st.st_uid; sx.gid = st.st_gid;
                sx.mode = (uint16_t)st.st_mode;
                sx.ino = st.st_ino; sx.size = (uint64_t)st.st_size; sx.blocks = (uint64_t)st.st_blocks;
                sx.atime.sec = (int64_t)st.st_atime_sec; sx.mtime.sec = (int64_t)st.st_mtime_sec;
                sx.ctime.sec = (int64_t)st.st_ctime_sec;
                sx.rdev_major = (uint32_t)(st.st_rdev >> 8) & 0xFFF; sx.rdev_minor = (uint32_t)st.st_rdev & 0xFF;
                sx.dev_major = (uint32_t)(st.st_dev >> 8) & 0xFFF; sx.dev_minor = (uint32_t)st.st_dev & 0xFF;
                if (copy_to_user((void *)a5, &sx, sizeof(sx)) != 0) return (uint64_t)-14;
                return 0;
            }

        case 334: // SYS_rseq — restartable sequences (stub)
            return (uint64_t)-38; /* -ENOSYS */
            
        case 89:  // SYS_readlink(path, buf, size)
        case 267: // SYS_readlinkat(dirfd, path, buf, size)
            {
                const bool at = num == 267;
                const uint64_t up = at ? a2 : a1, ubuf = at ? a3 : a2, bufsiz = at ? a4 : a3;
                if (!up || !ubuf) return (uint64_t)-14;
                PATH_BUF(path);
                int64_t pe = user_path_at(at ? (int)a1 : AT_FDCWD_, up, path);
                if (pe < 0) return (uint64_t)pe;

                extern bool i915_ready(void);
                const char *target = NULL;               /* sysfs's links of the GPU */
                if (str_compare(path, "/sys/dev/char/226:0/device/subsystem") == 0 ||
                    str_compare(path, "/sys/dev/char/226:128/device/subsystem") == 0)
                    target = "../../../../../../bus/pci";
                else if (str_compare(path, "/sys/dev/char/226:0/device") == 0 ||
                         str_compare(path, "/sys/dev/char/226:128/device") == 0)
                    target = "../../../devices/pci0000:00/0000:00:02.0";
                else if (str_compare(path, "/sys/dev/char/226:0/device/driver") == 0 ||
                         str_compare(path, "/sys/dev/char/226:128/device/driver") == 0 ||
                         str_compare(path, "/sys/devices/pci0000:00/0000:00:02.0/driver") == 0)
                    target = i915_ready() ? "../../../bus/pci/drivers/i915" : "../../../bus/pci/drivers/virtio_gpu";
                if (target) {
                    uint64_t len = 0;
                    while (target[len]) len++;
                    if (len > bufsiz) len = bufsiz;
                    return copy_to_user((void *)ubuf, target, len) == 0 ? len : (uint64_t)-14;
                }
                return readlink_fallback(path, ubuf, bufsiz);
            }

        case 80: // SYS_chdir(path)
        case 81: // SYS_fchdir(fd)
            {
                /* the working directory is kept as the physical path of the
                   directory (what getcwd() returns on Linux too) */
                PATH_BUF(path);
                uint32_t ino;
                if (num == 80) {
                    int64_t pe = user_path_at(AT_FDCWD_, a1, path);
                    if (pe < 0) return (uint64_t)pe;
                    VfsStat cst;
                    if (!vfs_stat(path, &cst)) return (uint64_t)-2;
                    if (!cst.is_dir) return (uint64_t)-20;               /* -ENOTDIR */
                    if (!vfs_may_access(path, 1)) return (uint64_t)-13;
                    ino = cst.first_cluster;
                } else {
                    if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                    if (!fd_file(fd_table, a1)->node.is_dir) return (uint64_t)-20;
                    ino = fd_file(fd_table, a1)->node.first_cluster;
                }
                if (!vfs_dir_path(ino, path, MAX_PATH)) return (uint64_t)-2;
                uint32_t len = 0;
                while (path[len]) len++;
                KStr *cwd = kstr_new(path, len);
                if (!cwd) return (uint64_t)-12;
                kstr_set(&proc->cwd, cwd);
                if (proc->fs_peer) { extern void sandbox_fs_sync(Process *p); bkl_lock(); sandbox_fs_sync(proc); }   /* CLONE_FS */
                return 0;
            }

        case 128: // SYS_rt_sigtimedwait(set, info, timeout, sigsetsize): sigwait(), sigwaitinfo()
            {
                /* A signal of the set pending (blocked, so not delivered)
                   is taken and its number returned; else wait for one.
                   It was missing: glibc's sigwait() failed at once, and VLC,
                   whose main thread sigwait()s for SIGINT/SIGTERM, took that
                   for being told to quit -- its windows closed as they
                   opened. */
                uint64_t m;
                if (a4 != 8) return (uint64_t)-22;
                if (copy_from_user(&m, (const void *)a1, 8) != 0) return (uint64_t)-14;
                uint64_t deadline = SCHED_NO_DEADLINE;
                bool once = false;
                if (a3) {
                    int64_t ts[2];
                    if (copy_from_user(ts, (const void *)a3, sizeof ts) != 0) return (uint64_t)-14;
                    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return (uint64_t)-22;
                    if (ts[0] == 0 && ts[1] == 0) once = true;
                    else deadline = timer_get_ms() + (uint64_t)ts[0] * 1000 + ((uint64_t)ts[1] + 999999) / 1000000;
                }
                SigInfoK in;
                int sig = signal_timedwait(m, &in, once, deadline);
                if (sig > 0 && a2) {
                    int32_t si[32];
                    signal_fill_info(si, sig, &in);
                    if (copy_to_user((void *)a2, si, sizeof si) != 0) return (uint64_t)-14;
                }
                return (uint64_t)(int64_t)sig;
            }

        case 34: // SYS_pause(): until a signal
            while (!sleep_interrupted() && !sched_dying())
                waitqueue_wait_ms(&proc->child_wq, SCHED_NO_DEADLINE);
            return (uint64_t)-4; /* -EINTR */

        case 130: // SYS_rt_sigsuspend(mask, sigsetsize): wait for a signal with mask in place
            {
                uint64_t m;
                if (a2 != 8) return (uint64_t)-22;
                if (copy_from_user(&m, (const void *)a1, 8) != 0) return (uint64_t)-14;
                Thread *st = sched_current();
                st->sig_saved_mask = st->sig_mask;
                st->sig_restore_mask = true;      /* signal_deliver_check() puts it back */
                signal_set_mask(m);
                while (!sleep_interrupted() && !sched_dying())
                    waitqueue_wait_ms(&proc->child_wq, SCHED_NO_DEADLINE);
                return (uint64_t)-4; /* -EINTR */
            }

        case 6: // SYS_lstat(path, st)
            return syscall_dispatcher(262, (uint64_t)(int64_t)AT_FDCWD_, a1, a2, 0x100 /* AT_SYMLINK_NOFOLLOW */, 0, regs);

        case 85: // SYS_creat(path, mode)
            return syscall_dispatcher(2, a1, 0100 | 01000 | 1 /* O_CREAT|O_TRUNC|O_WRONLY */, a2, 0, 0, regs);

        case 86:  // SYS_link(old, new)
        case 265: // SYS_linkat(olddirfd, old, newdirfd, new, flags)
            {
                PATH_BUF(op); PATH_BUF(np);
                int64_t pe = user_path_at(num == 86 ? AT_FDCWD_ : (int)a1, num == 86 ? a1 : a2, op);
                if (pe < 0) return (uint64_t)pe;
                pe = user_path_at(num == 86 ? AT_FDCWD_ : (int)a3, num == 86 ? a2 : a4, np);
                if (pe < 0) return (uint64_t)pe;
                return (uint64_t)(int64_t)vfs_link(op, np);
            }

        case 88:  // SYS_symlink(target, linkpath)
        case 266: // SYS_symlinkat(target, newdirfd, linkpath)
            {
                PATH_BUF(target); PATH_BUF(lp);
                int64_t tl = a1 ? strncpy_from_user(target, (const void *)a1, MAX_PATH) : -14;
                if (tl < 0) return (uint64_t)tl;
                if (!target[0]) return (uint64_t)-2;
                int64_t pe = user_path_at(num == 88 ? AT_FDCWD_ : (int)a2, num == 88 ? a2 : a3, lp);
                if (pe < 0) return (uint64_t)pe;
                FS_STEP();
                VfsStat sst;
                if (vfs_lstat(lp, &sst)) return (uint64_t)-17;           /* -EEXIST */
                return vfs_symlink(target, lp) ? 0 : (uint64_t)-2;
            }

        case 95: // SYS_umask(mask): what open(O_CREAT)/mkdir take off the mode
            {
                uint64_t old = proc->umask_set ? proc->umask : 022;
                proc->umask = (uint32_t)a1 & 0777;
                proc->umask_set = true;
                return old;
            }

        case 137: // SYS_statfs(path, buf)
        case 138: // SYS_fstatfs(fd, buf)
            {
                if (num == 137) {
                    PATH_BUF(path);
                    int64_t pe = user_path_at(AT_FDCWD_, a1, path);
                    if (pe < 0) return (uint64_t)pe;
                    VfsStat fst;
                    if (!vfs_stat(path, &fst)) return (uint64_t)-2;
                } else if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) {
                    return (uint64_t)-9;
                }
                struct {
                    int64_t f_type, f_bsize;
                    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
                    int32_t f_fsid[2];
                    int64_t f_namelen, f_frsize, f_flags, f_spare[4];
                } sf;
                _Static_assert(sizeof(sf) == 120, "struct statfs layout");
                memset(&sf, 0, sizeof(sf));
                uint64_t bsize;
                vfs_statfs(&bsize, &sf.f_blocks, &sf.f_bfree, &sf.f_files, &sf.f_ffree);
                sf.f_type = 0xEF53;                        /* EXT2_SUPER_MAGIC */
                sf.f_bsize = sf.f_frsize = (int64_t)bsize;
                sf.f_bavail = sf.f_bfree;
                sf.f_namelen = 255;
                if (copy_to_user((void *)a2, &sf, sizeof(sf)) != 0) return (uint64_t)-14;
                return 0;
            }

        case 132: // SYS_utime(path, struct utimbuf *)
        case 235: // SYS_utimes(path, struct timeval[2])
        case 280: // SYS_utimensat(dirfd, path, struct timespec[2], flags)
            {
                /* touch(1), tar, cp -p: set the times. NULL times = now;
                   UTIME_NOW / UTIME_OMIT per entry (utimensat). */
                int dirfd = num == 280 ? (int)a1 : AT_FDCWD_;
                uint64_t up = num == 280 ? a2 : a1, ut = num == 280 ? a3 : a2;
                bool nofollow = num == 280 && (a4 & 0x100);
                uint32_t now = (uint32_t)rtc_get_unix_time();
                uint32_t at = now, mt = now;
                if (ut) {
                    int64_t t[4];
                    uint64_t sz = num == 132 ? 16 : 32;
                    if (copy_from_user(t, (const void *)ut, sz) != 0) return (uint64_t)-14;
                    if (num == 132) { at = (uint32_t)t[0]; mt = (uint32_t)t[1]; }
                    else if (num == 235) { at = (uint32_t)t[0]; mt = (uint32_t)t[2]; }
                    else {
                        const int64_t UTIME_NOW_ = (1l << 30) - 1, UTIME_OMIT_ = (1l << 30) - 2;
                        at = t[1] == UTIME_OMIT_ ? ~0u : t[1] == UTIME_NOW_ ? now : (uint32_t)t[0];
                        mt = t[3] == UTIME_OMIT_ ? ~0u : t[3] == UTIME_NOW_ ? now : (uint32_t)t[2];
                    }
                }
                if (num == 280 && !up) {
                    /* futimens(fd, times): the file open on dirfd */
                    if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                    VfsFile *f = fd_file(fd_table, a1);
                    if (f->node.first_cluster >= 0xFFFFFF00u) return 0;   /* devices, pipes: nothing to keep */
                    return (uint64_t)(int64_t)vfs_futimes(f, at, mt);
                }
                PATH_BUF(path);
                int64_t pe = user_path_at(dirfd, up, path);
                if (pe < 0) return (uint64_t)pe;
                return (uint64_t)(int64_t)vfs_utimes(path, at, mt, nofollow);
            }

        case 92:  // SYS_chown(path, uid, gid)
        case 93:  // SYS_fchown(fd, uid, gid)
        case 94:  // SYS_lchown(path, uid, gid)
        case 260: // SYS_fchownat(dirfd, path, uid, gid, flags)
            {
                if (num == 93) {
                    if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                    return (uint64_t)(int64_t)vfs_fchown(fd_file(fd_table, a1), (uint32_t)a2, (uint32_t)a3);
                }
                PATH_BUF(path);
                int dirfd = num == 260 ? (int)a1 : AT_FDCWD_;
                uint64_t up = num == 260 ? a2 : a1;
                uint32_t nu = (uint32_t)(num == 260 ? a3 : a2), ng = (uint32_t)(num == 260 ? a4 : a3);
                if (num == 260 && (a5 & 0x1000)) {         /* AT_EMPTY_PATH: the fd itself */
                    char first = 0;
                    if (up && copy_from_user(&first, (const void *)up, 1) != 0) return (uint64_t)-14;
                    if (!first) {
                        if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                        return (uint64_t)(int64_t)vfs_fchown(fd_file(fd_table, a1), nu, ng);
                    }
                }
                int64_t pe = user_path_at(dirfd, up, path);
                if (pe < 0) return (uint64_t)pe;
                bool nofollow = num == 94 || (num == 260 && (a5 & 0x100));
                return (uint64_t)(int64_t)vfs_chown(path, nu, ng, nofollow);
            }

        case 221: // SYS_fadvise64: advice only
            return 0;

        case 437: // SYS_openat2(dirfd, path, struct open_how *, size): tar uses it
            {
                struct { uint64_t flags, mode, resolve; } how;
                if (a4 < sizeof(how)) return (uint64_t)-22;
                if (copy_from_user(&how, (const void *)a3, sizeof(how)) != 0) return (uint64_t)-14;
                return syscall_dispatcher(257, a1, a2, how.flags, how.mode, 0, regs);
            }

        case 73: // SYS_flock(fd, LOCK_SH 1 | LOCK_EX 2 | LOCK_NB 4 | LOCK_UN 8)
            {
                if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                VfsFile *f = fd_file(fd_table, a1);
                uint32_t ino = f->node.first_cluster;
                if (ino >= 0xFFFFFF00u) return 0;              /* not a file on disk */
                if (a2 & 8) { flock_drop(f); return 0; }
                if (!(a2 & 3)) return (uint64_t)-22;
                for (;;) {
                    int r = flock_try(ino, f, (a2 & 2) != 0);
                    if (r != -11) return (uint64_t)(int64_t)r;
                    if (a2 & 4) return (uint64_t)-11;           /* -EWOULDBLOCK */
                    if (sleep_interrupted()) return (uint64_t)-4;
                    sched_sleep_ms(10);
                }
            }

        case 98: // SYS_getrusage(who, struct rusage *): the CPU time we count
            {
                struct { int64_t us, ss, uu, su; int64_t rest[14]; } ru;
                _Static_assert(sizeof(ru) == 144, "struct rusage layout");
                memset(&ru, 0, sizeof(ru));
                if ((int64_t)a1 == 0 || (int64_t)a1 == 1) {   /* RUSAGE_SELF / _THREAD */
                    ru.us = (int64_t)(proc->st_user_ticks / 1000);
                    ru.uu = (int64_t)(proc->st_user_ticks % 1000) * 1000;
                    ru.ss = (int64_t)(proc->st_kernel_ticks / 1000);
                    ru.su = (int64_t)(proc->st_kernel_ticks % 1000) * 1000;
                }
                if (copy_to_user((void *)a2, &ru, sizeof(ru)) != 0) return (uint64_t)-14;
                return 0;
            }

        case 122: // SYS_setfsuid / 123 SYS_setfsgid: the filesystem id is the effective id
        case 123:
            return num == 122 ? proc->uid : proc->gid;   /* the previous value; nothing changes */

        case 188: case 189: case 190:   // set/lset/fsetxattr
        case 191: case 192: case 193:   // get/lget/fgetxattr
        case 194: case 195: case 196:   // list/llist/flistxattr
        case 197: case 198: case 199:   // remove/lremove/fremovexattr
            return (uint64_t)-95;       /* -EOPNOTSUPP: ext2 here keeps no extended attributes */

        case 253: // SYS_inotify_init
        case 294: // SYS_inotify_init1(flags)
            {
                uint64_t fl = num == 253 ? 0 : (a1 & 0xFFFFFFFFull);     /* (an int) */
                if (fl & ~(uint64_t)(04000 | 02000000)) return (uint64_t)-22;
                int fd = get_free_fd(fd_table);
                if (fd < 0) return (uint64_t)-24;
                int ii = inotify_create();
                if (ii < 0) return (uint64_t)(int64_t)ii;
                VfsFile *f = (VfsFile *)kmalloc(sizeof(VfsFile));
                if (!f) { inotify_unref(ii); return (uint64_t)-12; }
                memset(f, 0, sizeof(VfsFile));
                str_copy(f->node.name, "inotify");
                f->node.first_cluster = INOTIFY_FD;
                f->current_cluster = (uint32_t)ii;
                if ((fd = fd_put(fd_table, fd, f)) < 0) { kfile_close(f); return (uint64_t)-24; }
                fd_flags[fd]  = (fl & 02000000) ? FD_CLOEXEC : 0;
                fd_oflags[fd] = LINUX_O_RDONLY | ((uint32_t)fl & LINUX_O_NONBLOCK);
                return (uint64_t)fd;
            }

        case 254: // SYS_inotify_add_watch(fd, path, mask)
            {
                if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
                if (fd_file(fd_table, a1)->node.first_cluster != INOTIFY_FD) return (uint64_t)-22;
                uint32_t mask = (uint32_t)a3;
                if (!(mask & 0xfff)) return (uint64_t)-22;
                PATH_BUF(path_kbuf);
                int64_t pe = user_path_at(AT_FDCWD_, a2, path_kbuf);
                if (pe) return (uint64_t)pe;
                VfsStat st;
                bool ok = (mask & 0x02000000 /* IN_DONT_FOLLOW */) ? vfs_lstat(path_kbuf, &st) : vfs_stat(path_kbuf, &st);
                if (!ok) return (uint64_t)-2;
                if (!vfs_may_access(path_kbuf, 4 /* R_OK */)) return (uint64_t)-13;
                if ((mask & 0x01000000 /* IN_ONLYDIR */) && !st.is_dir) return (uint64_t)-20;
                if (st.first_cluster >= 0xFFFFFF00u || !st.first_cluster) return (uint64_t)-22;   /* /proc & co.: nothing to watch */
                return (uint64_t)(int64_t)inotify_add((int)fd_file(fd_table, a1)->current_cluster, st.first_cluster,
                                                      mask & ~(0x01000000u | 0x02000000u));
            }

        case 255: // SYS_inotify_rm_watch(fd, wd)
            if (a1 >= MAX_OPEN_FILES || !fd_file(fd_table, a1)) return (uint64_t)-9;
            if (fd_file(fd_table, a1)->node.first_cluster != INOTIFY_FD) return (uint64_t)-22;
            return (uint64_t)(int64_t)inotify_rm((int)fd_file(fd_table, a1)->current_cluster, (int32_t)a2);

        case 326: // SYS_copy_file_range(in, off_in*, out, off_out*, len, flags)
        case 40:  // SYS_sendfile(out, in, off*, count)
            {
                /* read + write through a buffer in the caller's own memory:
                   every kind of fd, every check, as the caller's read/write */
                uint64_t in = num == 40 ? a2 : a1, out = num == 40 ? a1 : a3;
                uint64_t offin_p = num == 40 ? a3 : a2, offout_p = num == 40 ? 0 : a4;
                uint64_t len = num == 40 ? a4 : a5;
                if (num == 326 && regs && regs->r9) return (uint64_t)-22;   /* flags must be 0 */
                if (in >= MAX_OPEN_FILES || !fd_file(fd_table, in) || out >= MAX_OPEN_FILES || !fd_file(fd_table, out))
                    return (uint64_t)-9;
                int64_t offin = -1, offout = -1;
                if (offin_p && copy_from_user(&offin, (const void *)offin_p, 8) != 0) return (uint64_t)-14;
                if (offout_p && copy_from_user(&offout, (const void *)offout_p, 8) != 0) return (uint64_t)-14;
                const uint64_t chunk = 64 * 1024;
                uint64_t buf = syscall_dispatcher(9, 0, chunk, 0x3, 0x22, (uint64_t)-1, regs);
                if ((int64_t)buf <= 0) return (uint64_t)-12;
                uint64_t done = 0;
                int64_t err = 0;
                while (done < len) {
                    uint64_t want = len - done < chunk ? len - done : chunk;
                    int64_t r = offin >= 0 ? (int64_t)syscall_dispatcher(17, in, buf, want, (uint64_t)offin, 0, regs)
                                           : (int64_t)syscall_dispatcher(0, in, buf, want, 0, 0, regs);
                    if (r <= 0) { err = r; break; }
                    int64_t w = 0;
                    while (w < r) {
                        int64_t x = offout >= 0 ? (int64_t)syscall_dispatcher(18, out, buf + (uint64_t)w, (uint64_t)(r - w), (uint64_t)offout, 0, regs)
                                                : (int64_t)syscall_dispatcher(1, out, buf + (uint64_t)w, (uint64_t)(r - w), 0, 0, regs);
                        if (x <= 0) { err = x ? x : -5; break; }
                        w += x;
                        if (offout >= 0) offout += x;
                    }
                    if (offin >= 0) offin += w;
                    done += (uint64_t)w;
                    if (err || w < r || (uint64_t)r < want) break;
                }
                syscall_dispatcher(11, buf, chunk, 0, 0, 0, regs);
                if (offin_p) copy_to_user((void *)offin_p, &offin, 8);
                if (offout_p) copy_to_user((void *)offout_p, &offout, 8);
                return done ? done : (uint64_t)err;
            }
        case 434: // SYS_pidfd_open: asyncio/subprocess fall back to waitpid
        case 435: // SYS_clone3: glibc falls back to clone()
        case 444: // SYS_landlock_create_ruleset
        case 445: // SYS_landlock_add_rule
        case 446: // SYS_landlock_restrict_self
            return (uint64_t)-38; /* -ENOSYS, quietly */

        default:
            {
                char num_str[32];
                uint_to_hex(num, num_str);
                serial_write_string("Syscall: Unknown syscall number called: ");
                serial_write_string(num_str);
                serial_write_string("\r\n");
            }
            return (uint64_t)-38; /* -ENOSYS instead of -1 for proper error reporting */
    }
}

/* The syscall MSRs on this core (every core: kernel/smp.c ap_main()) */
void syscall_init_cpu(void) {
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1);   /* SCE */
    wrmsr(MSR_STAR, ((uint64_t)0x13 << 48) | ((uint64_t)0x08 << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, SYSCALL_RFLAGS_MASK);
}

void syscall_init(void) {
    serial_write_string("Syscalls: Enabling System Call Extensions...\r\n");

    // 1. Enable SCE (System Call Enable) bit in EFER MSR
    uint64_t efer = rdmsr(MSR_EFER);
    efer |= 1; // Set SCE (bit 0)
    wrmsr(MSR_EFER, efer);

    // 2. Setup STAR MSR (Segment selectors)
    // Kernel CS = 0x08, User CS/SS base offset = 0x13
    uint64_t star = ((uint64_t)0x13 << 48) | ((uint64_t)0x08 << 32);
    wrmsr(MSR_STAR, star);

    // 3. Setup LSTAR MSR (Assembly entry point address)
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);

    // 4. Setup SFMASK MSR: what the kernel runs without
    wrmsr(MSR_SFMASK, SYSCALL_RFLAGS_MASK);

    serial_write_string("Syscalls: Enabled successfully.\r\n");
}
