/*
 * WynlandOS - Task Scheduler Header
 */
#pragma once

#include <wynland/krwlock.h>
#include <wynland/types.h>
#include <wynland/boot_info.h>
#include <wynland/signal.h>


/* Kernel stack per thread. syscall_dispatcher's frame alone is ~7 KB and
   dup2()/sendto() re-enter it, plus the network send path (~2 KB frames)
   and nested IRQ frames: 16 KB overflowed into the neighbouring heap block
   -- often another thread's kernel stack with its saved user registers,
   which came back as glibc "stack smashing detected" in that process. */
#define THREAD_STACK_SIZE 65536 // 64 KB stack

/* One thread's FPU image: XSAVE of x87 + SSE + AVX is 832 bytes (the CPU
   says, fpu_init() checks); FXSAVE uses the first 512 */
#define FPU_AREA_MAX 1024
/* Written at the lowest word of every kernel stack, checked at each
   context switch: an overflow is reported instead of silently corrupting
   the heap. */
#define KSTACK_GUARD 0x57AC6A4D57AC6A4DULL

/* Passed as wake_deadline to sched_block(): never time out on its own. */
#define SCHED_NO_DEADLINE 0ULL

typedef enum {
    THREAD_STATE_READY,
    THREAD_STATE_RUNNING,
    THREAD_STATE_BLOCKED,
    THREAD_STATE_TERMINATED
} ThreadState;

struct Process; /* include/wynland/process.h -- forward-declared to avoid a
                   header dependency here; only .c files that dereference
                   Thread::proc need to #include <wynland/process.h> */

typedef struct Thread {
    uint64_t id;
    uint64_t rsp;             // Saved stack pointer (RSP)
    uint64_t *stack_orig;     // Pointer returned by kmalloc (for freeing)
    ThreadState state;
    uint64_t tls_base;        // Thread-Local Storage base address (FS segment base)
    uint64_t user_gs_base;    // the user's GS base (arch_prctl ARCH_SET_GS: wine's TEB); in
                              // IA32_KERNEL_GS_BASE while the kernel runs (swapgs)
    struct Process *proc;     // Process this thread belongs to (address space, fd table)
    struct Thread *next;
    /* ---- Phase 22a: real blocking (sleep/wake) support ---- */
    void *want_mtx;           /* the KMutex it is asleep for (kernel/kmutex.c), for the log */
    void *wq;                 /* opaque wait queue this thread is parked on
                                 (futex.c-owned; NULL while runnable). Because
                                 every thread owns a persistent kernel stack,
                                 blocking = park + schedule away; resuming
                                 continues INSIDE sched_block()'s frame and its
                                 return value carries the wake result. */
    struct Thread *wq_next;   /* intrusive FIFO link within that queue */
    struct Thread **wq_head;  /* head of the list this thread is linked on
                                 (WaitQueue or FutexQueue), NULL if none:
                                 lets the scheduler unlink a thread that was
                                 killed while blocked before freeing it */
    uint64_t wake_deadline;   /* absolute timer ticks after which the scheduler
                                 unblocks with -ETIMEDOUT; SCHED_NO_DEADLINE */
    uint64_t wake_deadline_ms; /* same, on the 1 kHz timer_get_ms() clock
                                  (sched_sleep_ms()); SCHED_NO_DEADLINE.
                                  Only read while BLOCKED, and every block
                                  path sets it, so it needs no init. */
    int64_t wake_result;      /* value sched_block() returns once resumed */
    uint32_t *clear_tid;      /* CLONE_CHILD_CLEARTID / set_tid_address target:
                                 on this thread's death the kernel writes 0 here
                                 and futex-wakes it. musl's thread-list lock
                                 DEPENDS on this (it passes &__thread_list_lock
                                 as ctid for every pthread and relies on the
                                 kernel to release it if the holder dies). */
    /* ---- Phase 22b: signal state (per-thread; dispositions per-Process) */
    SigPend  sig_own;         /* signals waiting for this thread (Process.siglock) */
    uint64_t sig_mask;        /* the blocked ones: its own to change, in the lock */
    uint64_t sig_wait;        /* sigwait() is after these */
    volatile uint32_t sig_todo;   /* one waits that it will act on (kernel/signal.c): read without a lock */
    struct Thread *proc_next; /* Process.threads (tasks_lock()) */
    void *sig_frame;          /* kernel-side frame copy for SYS_rt_sigreturn (a stack) */
    uint64_t alt_sp, alt_size; /* sigaltstack(): the signal stack (size 0: none) */
    uint64_t sig_saved_mask;  /* rt_sigsuspend(): the mask to go back to ... */
    bool sig_restore_mask;    /* ... once the signal it waited for is handled */
    bool sig_iret;            /* rt_sigreturn put back a whole context (RCX and R11
                                 too: a fault's, or one a handler rewrote): the
                                 syscall leaves by iretq, not sysret */
    uint64_t sig_rcx;         /* ... and the RCX that goes with it */
    /* Two FPU register images (x87/SSE/AVX: XSAVE, or FXSAVE on a CPU
       without it; FPU_AREA_MAX bytes, 64-byte aligned via the accessors
       below). Kernel C code uses SSE too (it is NOT built
       with -mno-sse: GUI/OpenGL/QuickJS need floating point), so:
       - fx_user: the thread's USER state, saved on every entry into the
         kernel from user mode (syscall, interrupt, exception) and restored
         on the way back -- what Linux guarantees to user code;
       - fx_raw: the live state at a context switch, i.e. whatever kernel
         code was doing with the registers when it got preempted.
       Last fields on purpose: nothing before them moves. */
    uint64_t last_syscall;    /* the syscall this thread last entered (sched_dump_user_threads) */
    /* seccomp SECCOMP_RET_TRAP: what the SIGSYS being delivered reports */
    bool     sys_trap;
    int32_t  sys_trap_nr;
    uint32_t sys_trap_data;
    uint64_t sys_trap_ip;
    bool     fs_real_root;    /* path lookups ignore the process's chroot (kernel files) */
    /* what the last path lookup ended in: the mount (kernel/sandbox.c),
       and whether that mount is read-only */
    const void *lookup_mnt;
    int      lookup_err;         /* why the last path lookup failed (-errno), 0: it did not */
    bool     lookup_ro;
    uint8_t epoll_depth;      /* epoll sets inside one another, being looked at (kernel/syscall.c) */
    struct Process *raw_mm;   /* counted in its mm_raw (kernel/usercopy.c) */
    uint32_t in_syscall;      /* syscall_dispatcher() depth: >0 inside one (its own
                                 nested calls -- clone's fork -- are not filtered again) */
    char     comm[16];        /* prctl(PR_SET_NAME) */
    uint64_t ready_ns;        /* when it last became READY (kernel/lagtrace.c: ready -> running) */
    uint32_t on_cpu;          /* 1 + the core running it (include/wynland/smp.h), 0: none.
                                 RUNNING alone is not enough: a thread switched
                                 away keeps being "on" its core until the switch
                                 is done, and a killed one may still run there. */
    /* ---- EEVDF (kernel/sched.c) ---- */
    uint64_t core_wait_ns, bkl_wait_cyc;   /* so far: ready without a core; waiting for the big lock (this core's TSC) */
    uint32_t bkl_wait_top, bkl_wait_sys;   /* the longest one lately (units of 1024 cycles) and the system call it was in */
    uint64_t mtx_wait_ns;     /* and for the kernel's mutexes (kernel/kmutex.c), the last one's name */
    const char *mtx_wait_name;
    uint8_t  rt_prio;         /* SCHED_FIFO/SCHED_RR: 1..99, before every ordinary thread; 0: ordinary */
    bool     rt_rr, rt_reset; /* RR: takes turns with its equals; SCHED_RESET_ON_FORK */
    uint32_t rt_slice;        /* RR: ns of its turn used */
    uint64_t rt_seq;          /* its place among its equals */
    int8_t   nice;            /* -20..19 (setpriority()); its weight below */
    bool     on_rq;           /* in the run queue: READY, waiting for a core */
    bool     on_timer;        /* in the timer list: BLOCKED with a deadline */
    uint32_t weight;          /* 1024 at nice 0, x1.25 per step */
    uint64_t vruntime;        /* time on a core in ns, x 1024/weight */
    uint64_t vdeadline;       /* vruntime by which its current slice is due */
    int64_t  vlag;            /* how far behind the queue it was when it
                                 blocked (V - vruntime): kept across a sleep */
    uint64_t exec_start;      /* sched_clock_ns() when it was last accounted */
    uint64_t sum_exec;        /* ns on a core in total */
    uint64_t timer_ms;        /* wake-up time while on the timer list */
    struct Thread *rq_next, *rq_prev;
    struct Thread *tm_next;
    /* in a big-kernel-lock section (include/wynland/smp.h): the lock is
       given back while the thread is switched away and taken again before
       it goes on */
    bool     bkl;
    /* the big lock's profile (kernel/smp.c): what this read()/write() is
       on -- 1 console, 2 file, 3 pty, 4 tcp/udp, 5 other; 0 by syscall */
    uint8_t  prof_sub;
    /* > 0: the timer does not switch this thread away (a disk command it
       waits for in the big lock: drivers/fs/ahci.c) */
    uint32_t no_preempt;
    /* the filesystem work under way touches nothing of the big lock's but
       its own (data through a kernel buffer): a disk command gives the big
       lock back while it waits (drivers/fs/ahci.c) */
    bool     fs_unlocked;
    bool     fs_as_root;             /* the kernel's own file work on its behalf: root's (kernel/sandbox.c kernel_fs()) */
    /* the open files its system call works on (kernel/syscall.c fd_hold()):
       their numbers, and the wrappers those meant when the call began */
    uint64_t        mem_wait_ms;    /* since when it waits for RAM (kernel/vma.c, mem_wait()) */
    bool            mem_waiting;    /* asleep there now */
    bool            mm_lent;        /* it holds an address space's lock and waits for memory:
                                       whoever has the swap's mutex may take pages from it
                                       (kernel/swap.c) */
    uint64_t        held_no[2];
    void    *held_file[2];           /* VfsFile * */
    uint8_t         held_n;
    /* the fds this system call has made (fd_put()): their flags may not be
       set yet, a fork() by another thread leaves them out */
    uint8_t         fresh_n;
    uint16_t        fresh_fd[2];
    /* clone() to the fork it runs: a vfork is wanted; the process made (its
       pid as the caller sees it can be another number) */
    bool            fork_share_mm;
    bool     fork_hold;       /* fork(): leave the child for clone() to start */
    bool     started;         /* thread_start() has it: on the list, may be woken */
    void           *fork_child;    /* Process * */
    void           *pend_ns[3];    /* clone(): the namespaces for the child (kernel/sandbox.c) */
    /* mmap() of a GPU buffer: its frames, a reference on each already
       (kernel/syscall.c gpu_pin()); 0: none, or not there */
    uint64_t        mmap_phys;
    RwHeld   rw_held[RW_HELD];     /* the reader/writer locks it holds shared (kernel/krwlock.c) */
    uint8_t  lockdep_held[16];     /* the sleeping locks it holds (kernel/lockdep.c) */
    /* the last page fault the page tables already allowed (kernel/idt.c):
       where, when (TSC), and how many times in a row */
    uint64_t spurious_addr;
    uint64_t spurious_tsc;
    uint32_t spurious_n;
    /* the last fault failed on a memfd page past its end or with no RAM:
       the process dies of SIGBUS, as on Linux (kernel/vma.c, idt.c) */
    bool     fault_sigbus;
    uint8_t fx_raw[FPU_AREA_MAX + 64];
    uint8_t fx_user_raw[FPU_AREA_MAX + 64];
} Thread;

static inline uint8_t *thread_fx_area(Thread *t)
{
    return (uint8_t *)(((uintptr_t)t->fx_raw + 63) & ~(uintptr_t)63);
}

static inline uint8_t *thread_fx_user(Thread *t)
{
    return (uint8_t *)(((uintptr_t)t->fx_user_raw + 63) & ~(uintptr_t)63);
}

/* XSAVE in use (set once by fpu_init(); kernel/fpu.inc reads it too) */
extern uint8_t g_fpu_xsave;

/* At boot, before any thread: XSAVE + AVX when the CPU has them
   (CR4.OSXSAVE, XCR0 = x87|SSE|AVX), else FXSAVE as before. Without it
   AVX instructions are #UD -- and code that picks them by CPUID alone
   (libatomic's 16-byte atomics) dies. */
void fpu_init(void);

static inline void fpu_save(uint8_t *area)
{
    if (g_fpu_xsave) __asm__ volatile("xsave64 (%0)" :: "r"(area), "a"(0xFFFFFFFFu), "d"(0xFFFFFFFFu) : "memory");
    else             __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}

static inline void fpu_restore(uint8_t *area)
{
    if (g_fpu_xsave) __asm__ volatile("xrstor64 (%0)" :: "r"(area), "a"(0xFFFFFFFFu), "d"(0xFFFFFFFFu) : "memory");
    else             __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}

/* The running thread's fx_user image is its core's Cpu.fx_user
   (include/wynland/smp.h): the syscall/interrupt entry stubs save into it
   on entry from user mode and restore from it on return. */

/* Power-on-like user FPU state: x87 control word 0x37F, MXCSR 0x1F80
   (all exceptions masked), everything else zero. */
void thread_fx_default(uint8_t *area);

void sched_init(void);
/* The thread that tears down dead processes (after process_init()) */
void sched_start_reaper(void);

/* The current thread is to die (SIGKILL pending, or its process exited):
   a blocking wait gives up -- the syscall returns -EINTR through its normal
   cleanup (references it holds get dropped) and the thread dies on the
   way out. exit_group() and fatal signals rely on it. */
bool sched_dying(void);

/* Debugging: every user thread on the serial log -- process, state, the
   syscall it is in, its user RIP and probable return addresses as
   "libfoo.so+0x1234" (what is a hung program doing?). Syscall 1000. */
void sched_dump_user_threads(void);
Thread *thread_create(void (*entry)(void*), void *arg);
Thread *thread_create_ex(void (*entry)(void*), void *arg, struct Process *proc); /* proc == NULL means "inherit caller's proc", same as thread_create() */
/* Same as thread_create_ex(), but also sets Thread.tls_base inside the same
   disabled-interrupts critical section (closing the same class of race
   Thread.proc's in-window assignment closes) instead of leaving it at the
   default 0 thread_create_ex() uses. Needed by real fork() (kernel/syscall.c)
   so the child resumes with the SAME FS_BASE the parent had at the moment
   of the fork() syscall, not a fresh/zero one. */
Thread *thread_create_ex_tls(void (*entry)(void*), void *arg, struct Process *proc, uint64_t tls_base);
void thread_exit(void);
void sched_yield(void);
void sched_schedule(void);
/* a thread that does not run yet -- on no list, no signal wakes it -- for
   its maker to complete (its id, TLS, signal state), then let go.
   proc NULL: the caller's. NULL: no memory. */
Thread *thread_new(void (*entry)(void *), void *arg, struct Process *proc, uint64_t tls_base);
void thread_start(Thread *t);
Thread *sched_current(void);
void sched_preempt_tick(void);
extern volatile int g_sched_no_preempt;   /* > 0: no switching on the timer tick (any core);
                                             one thread's own: Thread.no_preempt */
void sched_print_tasks(BootInfo *info, uint32_t bg_color);
Thread *sched_get_thread_list(void);
/* t is to die: TERMINATED, freed by the reaper once no core runs it.
   The only way a thread becomes TERMINATED. */
void sched_terminate(Thread *t);
/* nanoseconds since boot (TSC, calibrated against the 1 kHz timer) */
uint64_t sched_clock_ns(void);
/* once, at boot, interrupts on (kernel/smp.c) */
void sched_clock_calibrate(void);
/* setpriority(): t's nice value (-20..19) and so its share of the cores */
void sched_set_nice(Thread *t, int nice);
/* sched_setscheduler(): prio 1..99 real time (rr: SCHED_RR, else FIFO), 0 ordinary */
void sched_set_rt(Thread *t, uint8_t prio, bool rr, bool reset_on_fork);

/* Phase 22a blocking primitives. sched_block() parks the CURRENT thread on
   the opaque wait queue `wq` until sched_wake_* targets it (returns
   *result) or wake_deadline ticks elapse (returns -ETIMEDOUT). Callers must
   hold interrupts disabled OR accept the internal cli window; the primitive
   saves/restores the caller's IF flag exactly like sched_yield().
   sched_unblock() marks one parked thread READY with its wake result; safe
   from any context with interrupts disabled internally. */
int64_t sched_block(void *wq, uint64_t wake_deadline);
void sched_unblock(Thread *t, int64_t result);
/* sched_block() with the deadline on the 1 kHz timer_get_ms() clock. */
int64_t sched_block_ms(void *wq, uint64_t wake_deadline_ms);
/* Park the current thread for `ms` milliseconds of the 1 kHz clock
   (0 = plain yield). Not a spin: the CPU is free for the whole sleep. */
void sched_sleep_ms(uint64_t ms);
/* Same, but not at all (or no longer) once a signal that will be
   delivered is pending: -EINTR then. Race-free against the sender, so a
   sleep outside the big kernel lock does not miss it. */
int64_t sched_sleep_ms_intr(uint64_t ms);
/* sched_block() for a wait queue under a spinlock of its own: called with
   `l` held (interrupts off), which is let go once the thread is parked --
   no wake-up between the caller's last look and the sleep is lost. Not at
   all when a signal that will be delivered is pending (-EINTR), like
   sched_sleep_ms_intr(). */
struct Spinlock;
int64_t sched_block_unlock(void *wq, uint64_t wake_deadline, struct Spinlock *l);
/* The same with both deadlines (100 Hz ticks, 1 kHz ms; SCHED_NO_DEADLINE
   for none), and the signal check only when intr. */
int64_t sched_block_unlock_ex(void *wq, uint64_t wake_deadline, uint64_t wake_deadline_ms,
                              struct Spinlock *l, bool intr);
