/*
 * WynlandOS - Process Header
 * ============================================================
 * Phase 0 of the real-process-isolation work: each Process owns
 * its own page table (address space) and its own fd namespace.
 * Threads (see sched.h) point at the Process they belong to;
 * for now it's 1:1 thread:process (SYS_clone here is only ever
 * used for in-process pthread-style thread creation), but the
 * struct is shaped so multiple threads could share one Process
 * later without rework.
 */
#pragma once

#include <wynland/waitqueue.h>
#include <wynland/types.h>
#include <wynland/vmm.h>
#include <wynland/vfs.h>
#include <wynland/vma.h>
#include <wynland/kmutex.h>
#include <wynland/signal.h>
#include <wynland/spinlock.h>

/* Linux's default soft limit: a desktop shell (Wayland, dmabufs, threads'
   eventfds) with Qt Multimedia (sound streams, their memfds) passes 128 */
#define MAX_OPEN_FILES 4096
#define FD_CLOEXEC 1

/* Phase 2 (sec hardening): private per-process heap slot. PML4 index 176
   (0x580000000000) -- strictly between the ET_DYN/PIE load offset (index
   160, 0x500000000000, kernel/elf.c) and the user stack (index 192,
   0x600000000000, kernel/elf.c). (The old single global brk at
   0x60000000 was in a page-table chain then shared by every process:
   one process's malloc() could appear in another's.) One full PML4 slot (512 GB of address space) is reserved for
   it, only ever backed by as many physical pages as the process actually
   grows into. */
#define HEAP_BASE 0x580000000000ULL
#define HEAP_MAX  (HEAP_BASE + 0x8000000000ULL) /* +512GB: one PML4 slot's worth */

struct Thread; /* include/wynland/sched.h -- forward-declared to avoid a
                  header dependency here */

/* Phase 22b: one signal disposition. Handlers live PER-PROCESS (threads
   share them); masks/pending live on Thread. */
typedef struct SigAct {
    uint64_t handler;   /* 0 = default action */
    uint64_t restorer;  /* SA_RESTORER trampoline */
    uint64_t flags;
    uint64_t mask;
} SigAct;

typedef struct Process {
    uint64_t   pid;
    uint64_t   ppid;  /* Phase 6: real parent pid. Set by process_spawn()/
                          fork() (kernel/process.c, kernel/syscall.c) to the
                          caller's pid at creation time; 0 for the kernel
                          process itself (process_init(), the root of the
                          tree -- matches real Linux's pid-1-has-parent-0
                          convention). Never updated afterward (this OS has
                          no reparent-to-init-on-parent-exit behavior). */
    PageTable *pml4;
    /* The address space's lock -- its VMAs and page tables -- held by
       whatever changes them: mmap() and the like, fork, exec, teardown,
       every page fault. The anonymous and copy-on-write faults hold it
       ALONE, without the big kernel lock (kernel/idt.c). A vfork child has
       its parent's, as it has its page tables, until it execs or exits.
       Order (kernel/lockdep.c watches it): the GPU drivers' mutexes, this,
       the filesystem's. Never slept with for long: not across a vfork
       parent's wait, nor a file's read() into user memory. */
    KMutex    *mm;
    KMutex     mm_own;
    /* threads in system calls that checked user memory and now use it as it
       is (user_prepare_write(), kernel/usercopy.c): what unmaps waits for
       the big lock, theirs, while there are any */
    uint32_t   mm_raw;
    bool       mlock_future;     /* mlockall(MCL_FUTURE) */
    /* The open files, MAX_OPEN_FILES of each: one block of 66 KB, freed when
       the process is torn down -- the struct itself stays (process_files_free();
       after it they are tables with nothing in them, for whoever still looks). */
    VfsFile  **fd_table;
    uint32_t  *fd_flags;     /* Per-fd flags (FD_CLOEXEC etc.) */
    uint32_t  *fd_oflags;    /* Per-fd open status flags */
    int        thread_count;
    uint32_t   uid;              /* the EFFECTIVE uid: what permission checks use. 0 = root. */
    uint32_t   ruid, suid;       /* real and saved uid (setresuid) */
    uint32_t   gid;              /* the effective gid; new files get it */
    uint32_t   rgid, sgid;       /* real and saved gid */
    uint32_t   groups[32];       /* supplementary groups (setgroups) */
    uint32_t   ngroups;
    struct Thread  *main_thread; /* entry thread; NULL once it ended (the others may go on) */
    struct Thread  *threads;     /* all of them, by proc_next (tasks_lock()) */
    bool       exited;           /* Phase 18: set by thread_exit() itself (see
                                     sched.c) rather than read via main_thread,
                                     since a terminated Thread struct can be
                                     kfree()'d by a later, unrelated
                                     sched_schedule() call -- Process itself
                                     is never freed, so this flag is safe to
                                     poll from a syscall at any time. */
    /* Phase 22b: signal dispositions are PER-PROCESS (threads share them);
       masks/pending live on Thread. Zeroed by process_create()'s memset. */
    SigAct    *sig_acts;     /* [65]: in the same block as fd_table */
    Spinlock   siglock;      /* the signals: kernel/signal.c */
    SigPend   *sig_shared;   /* waiting for the process, any thread's to take; NULL once torn down */
    uint32_t   sig_queued;   /* real-time ones waiting, its threads' too */
    /* Phase 22c: real VMAs -- every mapped range (ELF segments, stack, mmap
       regions) is registered here so mprotect/munmap/the page fault
       handler's COW path have something to look up. Zeroed by
       process_create()'s memset (NULL = empty list). */
    struct VMA *vma_list;
    struct VMA *vma_cache;   /* the last vma_find() hit (kernel/vma.c); NULL when a node is freed */
    /* Phase 2 (sec hardening): process-local brk state, private to this
       address space -- see HEAP_BASE/HEAP_MAX above. brk_start is the
       fixed base (== HEAP_BASE for every process); brk_current is the
       current break, grown/shrunk by SYS_brk (kernel/syscall.c). Set by
       process_create() and copied by fork(); execve() resets brk_current
       back to brk_start for the new image. */
    uint64_t brk_start;
    uint64_t brk_current;
    /* next free address of each mmap() slot (MMAP_SLOT_*, kernel/syscall.c);
       0 = slot unused yet. Per process: they were global, so every mmap of
       every process ever pushed them up until one slot ran into the next. */
    uint64_t mmap_next[7];
    uint8_t  mmap_wrapped;               /* a bit per slot: past its end once, look for free ranges */
    /* JIT: anonymous memory may be writable and executable at once
       (JavaScriptCore's JIT on Linux wants RWX). Off by default -- W^X --
       on for a program started with WYNLAND_ALLOW_JIT=1 in its
       environment, inherited by fork(), decided again at every execve(). */
    bool allow_wx;
    bool wx_any;             /* the "jit" W^X level: RWX like Linux, files too (kernel/elf.c) */
    /* ---- process lifecycle: exit status, wait4/waitid, vfork ---- */
    int        exit_code;    /* exit()/exit_group() argument, kept until death */
    int        wait_status;  /* Linux wait status once exited: code<<8, or the
                                terminating signal number */
    bool       exit_marked;  /* process_mark_exited() is on it: the first call wins */
    bool       doomed;       /* SIGKILL to all of it: a thread that starts yet dies too (tasks_lock()) */
    struct Thread *exec_by;  /* this one is ending the others, for execve() (tasks_lock()) */
    bool       reaped;       /* already collected by wait4()/waitid() */
    bool       orphan;       /* its parent ended first: nobody will wait for it */
    uint64_t   pgid;         /* process group */
    uint64_t   sid;          /* session */
    WaitQueue  child_wq;     /* this process sleeps here in wait4()/waitid();
                                a child's death wakes it */
    /* vfork (and clone(CLONE_VM|CLONE_VFORK), what glibc's posix_spawn uses):
       the child runs in the PARENT's address space (pml4 is shared, not
       copied) until it execve()s or exits; the parent sleeps on vfork_wq
       until vfork_released. While vfork_shared, nothing may free or replace
       this pml4 on the child's behalf. */
    bool       vfork_shared;
    volatile bool vfork_released;
    WaitQueue  vfork_wq;
    /* path of the running image (process_spawn/execve, inherited by fork):
       what readlink("/proc/self/exe") returns */
    uint32_t   faults_said;          /* crashes its own handler took: the log has the first few */
    char       exe_path[128];
    uint32_t   exe_inum;         /* its inode: not written to while it runs (process_exe_busy) */
    /* working directory, absolute ("" = "/"): set by chdir()/fchdir(),
       inherited by fork(), kept across execve() */
    struct KStr *cwd;            /* the working directory (kstr_read()), NULL: "/" */
    struct KStr *exe;            /* the running program's whole path; exe_path: cut, for the logs */
    uint32_t   umask;            /* umask(): remembered, not applied */
    int        ctty;             /* controlling terminal: PTY index + 1, 0 none (kernel/tty.c) */
    bool       umask_set;        /* false: never set, reads as 022 */
    /* where its time goes (sched_dump_user_threads()): timer ticks (1 ms)
       that found it in user code / in the kernel, page faults served and
       syscalls made, with their TSC cycles */
    uint64_t   st_user_ticks, st_kernel_ticks;
    uint64_t   st_faults, st_fault_tsc;
    uint64_t   st_syscalls, st_sys_tsc;
    /* ---- sandbox (kernel/sandbox.c, include/wynland/sandbox.h); all
       zero for an ordinary process, inherited by fork() and spawn ---- */
    struct SeccompFilter *seccomp;   /* the newest filter; ->prev the older ones */
    uint8_t    seccomp_mode;         /* 0 off, 1 strict, 2 filter */
    bool       no_new_privs;         /* prctl(PR_SET_NO_NEW_PRIVS): setuid bits do nothing */
    bool       caps_set;             /* capabilities given/changed: cap_* hold them;
                                        else root (outside any user namespace) has all */
    uint64_t   cap_eff, cap_prm, cap_inh;
    uint32_t   root_inum;            /* chroot(), pivot_root(): lookups start there; 0 = the real root */
    uint64_t   fs_peer;              /* clone(CLONE_FS) without CLONE_VM: the parent whose root and
                                        working directory this one's chroot()/chdir() change too
                                        (Chromium's sandbox chroots its zygote from a helper) */
    bool       chrooted;             /* by chroot() (not the root of its mount namespace):
                                        no new user namespace from there */
    struct UserNs *userns;           /* NULL: the initial user namespace */
    struct PidNs  *pidns;            /* where it is (NULL: the initial one) */
    struct PidNs  *pidns_child;      /* where its children go (unshare(CLONE_NEWPID)) */
    uint32_t   netns;                /* 0: the host's network; else isolated (no IP) */
    struct MntNs  *mntns;            /* its mounts (NULL: the initial namespace's) */
    bool       nondumpable;          /* prctl(PR_SET_DUMPABLE, 0) */
    bool       exec_setid;           /* execve(), for elf_load(): the file's setuid/setgid bits count */
    int        pdeathsig;            /* prctl(PR_SET_PDEATHSIG): kept, not sent */
    struct KStr *args;           /* argv as /proc/PID/cmdline has it, NUL after each; or NULL */
    uint64_t   start_ms;             /* when it was made (ms since boot): /proc/PID/stat's starttime */
    int16_t    oom_score_adj;        /* /proc/PID/oom_score_adj, -1000..1000: kept,
                                        inherited, read back (no OOM killer acts
                                        on it; LTP's library checks it took) */
    uint8_t    std_closed;           /* bit i: fd i (0-2) closed by the process -- free for the
                                        next open/dup, not the console an unopened 0-2 is */
    uint64_t   alarm_at_ns;          /* ITIMER_REAL (alarm, setitimer): when SIGALRM is due, 0 off (siglock) */
    uint64_t   alarm_every_ns;       /* and then every this often, 0 once */
    struct Process *next;
    struct Process *reap_next;   /* dead, waiting for the reaper (kernel/sched.c) */
} Process;

/* Sentinel for process_spawn()'s uid parameter: inherit the calling
   process's current uid (normal fork+exec-preserves-privilege rule),
   rather than forcing a specific one. */
#define PROC_UID_INHERIT ((uint32_t)-1)

void      process_init(void);          /* Creates Process 0 (kernel), uid = 0 */
/* The process died with Linux wait status `wait_status` (code<<8 for a
   normal exit, the signal number for a fatal signal). Idempotent: the
   first call wins. Marks it exited, releases a vfork parent, wakes the
   parent's wait4()/waitid() and sends it SIGCHLD. */
void      process_mark_exited(Process *p, int wait_status);
/* The lock of the task lists: every thread's place on the thread list,
   Process.main_thread and thread_count, and who gets to mark a process
   exited or reaped. A Thread met on a walk, or as ->main_thread, stays
   there only while this is held (the reaper frees it after). A spinlock,
   interrupts off; the wait queues' and the scheduler's locks go inside it. */
uint64_t  tasks_lock(void);
void      tasks_unlock(uint64_t flags);
/* the newest process; walk with ->next, no lock: a Process is put on the
   list whole and never leaves it */
Process  *process_list_head(void);
/* is inode `inum` a program some process is running? Its pages still come
   from the file: a write there is refused (ETXTBSY, as on Linux) */
bool      process_exe_busy(uint32_t inum);
/* SIGKILL to p's threads but `but` (tasks_lock() held) */
void      process_kill_threads(Process *p, struct Thread *but);
/* execve(): the calling thread left alone in its process, its first thread
   from now on. false: it is being killed itself */
bool      process_exec_alone(Process *p);
/* p's memory locked, whichever lock that is by then (a vfork child's changes
   at its exec): what to kmutex_unlock() */
KMutex   *process_mm_lock(Process *p);
/* is gid p's effective group or one of its supplementary ones? */
bool      process_in_group(const Process *p, uint32_t gid);
Process  *process_create(PageTable *pml4);
Process  *process_kernel(void);         /* Process 0 -- pml4 = boot snapshot */
uint64_t  process_alloc_pid(void); /* a fresh number for a pid or a user thread's tid */
Process  *process_find_by_pid(uint64_t pid); /* Phase 18: NULL if never existed. Never freed once created (see g_process_list), so safe to hold across calls -- check ->exited, don't assume liveness from non-NULL alone. */
Process  *process_spawn_env(const char *path, const char **argv, const char **envp, uint32_t uid, uint32_t gid); /* the same, with an environment (NULL: the default one) and a group */
Process  *process_spawn(const char *path, const char **argv, uint32_t uid); /* Loads path into a fresh address space, spawns its entry thread. argv may be NULL (historical default args) or a NULL-terminated array of kernel-owned strings. uid: PROC_UID_INHERIT to keep the caller's current uid, or a specific value (e.g. boot launches demoting to 1000). */

/* Releases everything real about a process: every open fd (type-specific
   cleanup -- closes real TCP connections, real UDP sockets, drops SHM
   refcounts -- same as a live close() would do), the VMA list, and the
   entire private address space (vmm_destroy_process_pml4(), which also
   frees the PML4 root itself -- proc->pml4 is NULL after this call).
   Defined in kernel/syscall.c (needs that file's pipe/PTY/socket/SHM
   tables). Does NOT free or unlink the Process struct itself or touch
   ->exited/->pid -- callers decide that part: a real process exit
   (kernel/sched.c) keeps the struct alive as a zombie so PID lookups via
   process_find_by_pid() stay safe; process_spawn()'s own failure path
   (this file) unlinks and frees it outright since a process that never
   finished spawning was never visible as a live pid to anything. Safe to
   call on a process that already has no address space (idempotent). */
void process_teardown(Process *proc);
void process_files_free(Process *p);     /* its tables, every file in them closed */
