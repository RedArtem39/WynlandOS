/*
 * WynlandOS - Process Management
 * ============================================================
 * Phase 0: real per-process address spaces. A Process owns a
 * private PML4 (sharing the kernel half, see vmm_new_process_pml4())
 * and its own fd table.
 */
#include <wynland/process.h>
#include <wynland/sandbox.h>
#include <wynland/signal.h>
#include <wynland/sched.h>
#include <wynland/vmm.h>
#include <wynland/elf.h>
#include <wynland/heap.h>
#include <wynland/kfile.h>

extern void serial_write_string(const char *str);

static Process *g_process_list = NULL;
static Process *g_kernel_process = NULL;
static uint64_t g_next_pid = 1;
static Spinlock g_tasks = SPINLOCK_INIT("tasks");

uint64_t tasks_lock(void) { return spin_lock_irqsave(&g_tasks); }
void tasks_unlock(uint64_t flags) { spin_unlock_irqrestore(&g_tasks, flags); }

/* pids and user thread ids are one number space, like Linux: a process's
   first thread has tid == pid (glibc, WebKit's main-thread check
   getpid() == gettid() rely on it), its other threads take fresh numbers
   from here so no tid ever equals another process's pid */
uint64_t process_alloc_pid(void)
{
    return __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_RELAXED);
}

/* what a process torn down has for its tables: never written */
static VfsFile *g_no_files[MAX_OPEN_FILES];
static uint32_t g_no_flags[MAX_OPEN_FILES];
static SigAct g_no_acts[65];

/* The structs come 40 at a time from a block of their own. They are never
   given back (a pid may be looked up long after), and one by one on the
   heap they settled in the holes the big blocks of an exiting process had
   left: a thousand quick forks broke up 8 MB more than they kept. */
static Process *process_struct(void)
{
    static Process *s_block;
    static uint32_t s_left;
    enum { PER_BLOCK = 40 };
    for (;;) {
        uint64_t f = tasks_lock();
        Process *p = s_left ? &s_block[--s_left] : NULL;
        tasks_unlock(f);
        if (p) { memset(p, 0, sizeof(Process)); return p; }
        Process *b = (Process *)kmalloc(PER_BLOCK * sizeof(Process));
        if (!b) return NULL;
        f = tasks_lock();
        bool mine = !s_left;                      /* (another core may have been first) */
        if (mine) { s_block = b; s_left = PER_BLOCK; }
        tasks_unlock(f);
        if (!mine) kfree(b);
    }
}

void process_files_free(Process *p)
{
    VfsFile **block = p->fd_table;
    if (block == g_no_files) return;
    uint64_t f = fdtab_lock();               /* (somebody may be looking: /proc/PID/fd) */
    p->fd_table = g_no_files;
    p->fd_flags = p->fd_oflags = g_no_flags;
    fdtab_unlock(f);
    signal_detach(p, g_no_acts);
    kfree(block);
}

KMutex *process_mm_lock(Process *p)
{
    for (;;) {
        KMutex *mm = __atomic_load_n(&p->mm, __ATOMIC_ACQUIRE);
        kmutex_lock(mm);
        if (__atomic_load_n(&p->mm, __ATOMIC_ACQUIRE) == mm) return mm;
        kmutex_unlock(mm);
    }
}

bool process_exec_alone(Process *p)
{
    Thread *me = sched_current();
    uint64_t f = tasks_lock();
    bool ok = !p->exec_by;                   /* (two at once: the first one's) */
    if (ok) p->exec_by = me;
    tasks_unlock(f);
    if (!ok) return false;
    for (;;) {
        bool others = false;
        f = tasks_lock();
        for (Thread *t = p->threads; t && !others; t = t->proc_next) others = t != me && t->state != THREAD_STATE_TERMINATED;
        /* (each round: one of them may have been making another) */
        if (others) process_kill_threads(p, me);
        else { p->main_thread = me; me->id = p->pid; p->exec_by = NULL; }
        tasks_unlock(f);
        if (!others) return true;
        if (sched_dying()) return false;         /* (exec_by stays: the process ends) */
        sched_sleep_ms(1);
    }
}

Process *process_create(PageTable *pml4) {
    const uint32_t files = MAX_OPEN_FILES * (sizeof(VfsFile *) + 2 * sizeof(uint32_t)) + 65 * sizeof(SigAct) + sizeof(SigPend);
    VfsFile **block = (VfsFile **)kmalloc(files);
    if (!block) return NULL;
    memset(block, 0, files);
    Process *p = process_struct();
    if (!p) { kfree(block); return NULL; }
    p->fd_table = block;
    p->fd_flags = (uint32_t *)(p->fd_table + MAX_OPEN_FILES);
    p->fd_oflags = p->fd_flags + MAX_OPEN_FILES;
    p->sig_acts = (SigAct *)(p->fd_oflags + MAX_OPEN_FILES);
    p->sig_shared = (SigPend *)(p->sig_acts + 65);
    spin_init(&p->siglock, "signals");
    p->pid = process_alloc_pid();
    p->pml4 = pml4;
    kmutex_init(&p->mm_own, "memory");
    p->mm = &p->mm_own;
    {
        extern uint64_t timer_get_ms(void);
        p->start_ms = timer_get_ms();
    }
    p->thread_count = 0;
    p->main_thread = NULL;
    p->brk_start = HEAP_BASE;
    p->brk_current = HEAP_BASE;
    /* own group and session until fork()/spawn() says otherwise */
    p->pgid = p->pid;
    p->sid = p->pid;
    uint64_t f = tasks_lock();
    p->next = g_process_list;
    __atomic_store_n(&g_process_list, p, __ATOMIC_RELEASE);
    tasks_unlock(f);
    return p;
}

void process_init(void) {
    /* Process 0: the kernel itself, using the kernel's PML4.
       sched_init() has already created Thread 0; wire it to this process
       right after so sched_current()->proc is always valid from here on. */
    g_kernel_process = process_create(vmm_get_kernel_pml4());
    g_kernel_process->pid = 0;
    g_kernel_process->uid = 0; /* the kernel itself is root */
    g_kernel_process->main_thread = sched_current();
    sched_current()->proc = g_kernel_process;
    serial_write_string("Process: kernel Process 0 initialized.\r\n");
}

bool process_in_group(const Process *p, uint32_t gid) {
    if (!p) return false;
    if (p->gid == gid) return true;
    for (uint32_t i = 0; i < p->ngroups && i < 32; i++)
        if (p->groups[i] == gid) return true;
    return false;
}

Process *process_list_head(void) {
    return __atomic_load_n(&g_process_list, __ATOMIC_ACQUIRE);
}

void process_mark_exited(Process *p, int wait_status) {
    if (!p) return;
    uint64_t f = tasks_lock();
    bool first = !p->exit_marked;
    p->exit_marked = true;
    tasks_unlock(f);
    if (!first) return;
    sandbox_on_exit(p);   /* a pid namespace's init: the rest of it dies too */

    /* Orphans. Its children that ended already are collected (nobody else
       may wait for them), the living ones pass to init and are collected as
       they end: a zombie whose parent is gone stayed in /proc for good. */
    f = tasks_lock();
    /* over, and whether anybody is to wait for it: in one step, or a wait4()
       took a child that was to leave nothing behind */
    p->wait_status = wait_status;
    __atomic_store_n(&p->exited, true, __ATOMIC_RELEASE);
    for (Process *q = process_list_head(); q; q = q->next) {
        if (q->ppid != p->pid || q == p || q->reaped) continue;
        q->orphan = true;
        if (q->exited) __atomic_store_n(&q->reaped, true, __ATOMIC_RELEASE);
        else q->ppid = pidns_reaper(q);
    }
    Process *parent = process_find_by_pid(p->ppid);
    /* SIGCHLD ignored on purpose, or SA_NOCLDWAIT: no zombies (POSIX) */
    bool nowait = false;
    if (parent && parent->pid) {
        uint64_t g = spin_lock_irqsave(&parent->siglock);
        nowait = parent->sig_acts[17].handler == 1 || (parent->sig_acts[17].flags & 2);
        spin_unlock_irqrestore(&parent->siglock, g);
    }
    if (p->orphan || (parent && parent->exited) || nowait)
        __atomic_store_n(&p->reaped, true, __ATOMIC_RELEASE);
    tasks_unlock(f);

    /* a vfork parent sleeping until we exec or die */
    if (p->vfork_shared || !p->vfork_released) {
        p->vfork_released = true;
        waitqueue_wake_all(&p->vfork_wq);
    }

    if (parent && !parent->exited) {
        waitqueue_wake_all(&parent->child_wq);
        /* SIGCHLD (17): ignored unless the parent installed a handler */
        uint64_t tf = tasks_lock();
        /* a handler waits: a parent asleep in poll()/read() is woken
           (fish learns of its children this way) */
        SigInfoK i = { .code = (wait_status & 0x7F) ? 2 : 1,       /* CLD_KILLED, CLD_EXITED */
                       .status = (wait_status & 0x7F) ? (wait_status & 0x7F) : (wait_status >> 8) & 0xFF,
                       .pid = p->pid, .uid = p->ruid };
        signal_send_locked(parent, 17, &i);
        tasks_unlock(tf);
    }
}

Process *process_kernel(void) {
    return g_kernel_process;
}

Process *process_find_by_pid(uint64_t pid) {
    for (Process *p = process_list_head(); p; p = p->next) {
        if (p->pid == pid) return p;
    }
    return NULL;
}

Process *process_spawn(const char *path, const char **argv, uint32_t uid) {
    return process_spawn_env(path, argv, NULL, uid, uid, NULL);
}

/* groups: { n, gid[n <= 32] }, with a uid of its own; NULL: none */
Process *process_spawn_env(const char *path, const char **argv, const char **envp, uint32_t uid, uint32_t gid,
                           const uint32_t *groups) {
    /* the caller's pid namespace takes one more (kernel/sandbox.c) */
    if (sandbox_fork_check(sched_current()->proc) != 0) return NULL;
    PageTable *new_pml4 = vmm_new_process_pml4();
    if (!new_pml4) {
        serial_write_string("process_spawn: failed to allocate PML4\r\n");
        return NULL;
    }

    Process *p = process_create(new_pml4);
    if (!p) {
        serial_write_string("process_spawn: failed to allocate Process\r\n");
        vmm_destroy_process_pml4(new_pml4);
        return NULL;
    }
    /* Set before any thread of this process can run -- same "assign inside
       the safe window, not after the fact" fix as thread_create_ex()'s
       Thread.proc (see kernel/sched.c) for the exact class of race this
       avoids. */
    if (uid == PROC_UID_INHERIT) {
        Process *me = sched_current()->proc;
        uint64_t tf = tasks_lock();              /* (another thread's setuid()) */
        p->uid = me->uid; p->ruid = me->ruid; p->suid = me->suid;
        p->gid = me->gid; p->rgid = me->rgid; p->sgid = me->sgid;
        p->ngroups = me->ngroups;
        for (uint32_t g = 0; g < me->ngroups && g < 32; g++) p->groups[g] = me->groups[g];
        tasks_unlock(tf);
    } else {
        /* a fresh identity: a uid and its primary group */
        p->uid = p->ruid = p->suid = uid;
        p->gid = p->rgid = p->sgid = (gid == PROC_UID_INHERIT) ? uid : gid;
        p->ngroups = groups ? groups[0] : 0;     /* (before its first instruction) */
        for (uint32_t g = 0; g < p->ngroups; g++) p->groups[g] = groups[1 + g];
    }
    p->ppid = sched_current()->proc->pid;
    if (sched_current()->proc->pid != 0) {
        p->pgid = sched_current()->proc->pgid;
        p->sid  = sched_current()->proc->sid;
    }
    p->vfork_released = true; /* not a vfork child */
    /* like fork + execve: the caller's seccomp filters, chroot and
       namespaces carry over (kernel/sandbox.c); room for its pid was made
       before it was created */
    sandbox_fork(p, sched_current()->proc);
    sandbox_exec(p);

    /* fd inheritance -- mirrors real execve() semantics: everything the
       caller has open carries over to the new process at the same fd
       number, except fds explicitly marked FD_CLOEXEC (via fcntl F_SETFD,
       see kernel/syscall.c). This is what lets a future compositor open a
       pipe, leave one end non-CLOEXEC, and have a spawned client inherit
       it without any bespoke fd-passing mechanism.

       Each inherited fd gets its OWN fresh VfsFile struct (deep copy),
       not a shared pointer to the caller's. Sharing the pointer was tried
       first and is a real use-after-free: SYS_close() (kernel/syscall.c)
       unconditionally kfree()s the VfsFile a closed fd points to. If the
       parent later closes its own copy of an fd it also handed to this
       child (the standard "close the child-facing end after spawning"
       pipe idiom -- new usage this session, see Zerp's spawn_client()),
       the child's fd_table entry is left pointing at freed memory. Caught
       live: Zerp's retile() successfully wrote 20 bytes to its own s2c
       write fd, but the spawned client's read on the inherited read fd
       never saw them -- the child's VfsFile had been freed by the
       parent's close() of its OWN (different fd number, same shared
       struct) copy moments earlier. The underlying kernel object a
       VfsFile's current_cluster indexes into (KPipe for pipes, an
       ShmSegment for SHM, real disk data for files) is untouched by this
       -- it's the small per-fd VfsFile wrapper that needs its own copy
       per process, not the thing it points to. */
    Process *caller = sched_current()->proc;
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (caller->fd_table[i] && !(caller->fd_flags[i] & FD_CLOEXEC)) {
            /* a copy of the wrapper, one position for both, as fork's. OOM
               partway through inheritance: the process still gets created
               with whatever fds copied so far. */
            extern VfsFile *kfile_dup_fd(Process *p, uint64_t fd, int64_t *err);
            int64_t de;
            VfsFile *copy = kfile_dup_fd(caller, (uint64_t)i, &de);
            if (!copy && de == -9) continue;      /* closed meanwhile by another thread */
            if (!copy) break;
            p->fd_table[i]  = copy;
            p->fd_flags[i]  = caller->fd_flags[i];
            p->fd_oflags[i] = caller->fd_oflags[i];
        }
    }

    uint64_t entry_point = 0;
    uint64_t stack_top = 0;

    /* elf_load() writes through raw virtual pointers after mapping pages
       into new_pml4 -- those raw writes are resolved via whatever's
       currently in CR3, not the pml4 argument, so we need to temporarily
       switch into the new address space to populate it.

       Doing that with a bare "mov cr3" is NOT enough on its own: elf_load()
       calls into vfs_read()/the AHCI driver, which re-enables interrupts
       while it waits on real disk I/O. If a timer IRQ fires in that window,
       sched_schedule() runs and reloads CR3 based on Thread::proc (see
       sched.c) -- and since this calling thread's ->proc still said "the
       caller's original process" (never told about our manual CR3 switch),
       the very first switch away-and-back would silently stomp our
       temporary CR3 with the wrong page table mid-load, corrupting
       whatever gets written next. So make the scheduler's own bookkeeping
       agree with reality: point this thread's ->proc at the new process
       for the duration of the load, so every switch (preempted or not)
       keeps restoring the *correct* CR3 until we're done. */
    Thread *self = sched_current();
    Process *caller_proc = self->proc;
    self->proc = p;
    vmm_load_cr3(new_pml4);

    /* argv, like path, must already be kernel-owned memory (kmalloc'd
       copies, or kernel rodata string literals) by the time it reaches
       here -- elf_load() dereferences it while CR3 is switched to the new
       process's still-empty address space, so a raw pointer into the
       *caller's* userspace memory would fault exactly like the path
       argument already did before Phase 1's SYS_spawn fix (see that
       writeup). SYS_spawn's argv handling below mirrors that same fix. */
    kmutex_lock(p->mm);                      /* (swap looks at every process) */
    bool ok = elf_load(path, &entry_point, &stack_top, new_pml4, argv, envp, p);
    kmutex_unlock(p->mm);

    self->proc = caller_proc;
    vmm_load_cr3(caller_proc->pml4);

    if (!ok) {
        serial_write_string("process_spawn: elf_load failed for ");
        serial_write_string(path);
        serial_write_string("\r\n");
        /* elf_load() already unwound whatever IT mapped (kernel/elf.c); this
           cleans up everything ELSE this function itself is responsible for
           -- the inherited fd copies, the VMA list load_elf_segments() may
           have partially built, and new_pml4/p themselves -- so a failed
           spawn leaves nothing behind (previously all of this, plus the
           Process struct and its PML4, leaked on every failed spawn). */
        process_teardown(p);
        /* it stays on the list, as a process that exited and was waited for:
           a walk may be standing on it */
        p->exit_marked = p->reaped = true;
        p->exited = true;
        return NULL;
    }

    {
        int k = 0;
        while (path[k] && k < (int)sizeof(p->exe_path) - 1) { p->exe_path[k] = path[k]; k++; }
        p->exe_path[k] = 0;
        while (path[k]) k++;
        kstr_set(&p->exe, kstr_new(path, (uint32_t)k));
    }
    typedef struct { void *entry; void *stack; } ExecArg;
    extern void user_exec_wrapper(void *arg);
    ExecArg *earg = (ExecArg *)kmalloc(sizeof(ExecArg));
    earg->entry = (void *)entry_point;
    earg->stack = (void *)stack_top;

    /* thread_create_ex(), not thread_create()+override -- see its comment
       in kernel/sched.c for the race this closes (a timer IRQ landing
       between thread_create() returning and a separate `t->proc = p`
       assignment could let the scheduler run this thread with the
       CALLER's page tables still loaded). */
    Thread *t = thread_new(user_exec_wrapper, earg, p, 0);
    if (!t) {
        kfree(earg);
        process_teardown(p);
        p->exit_marked = p->reaped = true;
        p->exited = true;
        return NULL;
    }
    t->id = p->pid;                      /* the main thread's tid is the pid */
    thread_fx_default(thread_fx_user(t)); /* a fresh program image */
    p->main_thread = t;
    thread_start(t);

    return p;
}

bool process_exe_busy(uint32_t inum)
{
    bool busy = false;
    uint64_t f = tasks_lock();
    for (Process *p = g_process_list; p && inum && !busy; p = p->next)
        busy = p->exe_inum == inum && !p->exited;
    tasks_unlock(f);
    return busy;
}

/* Debugging (the thread dump, syscall 1000): processes that have exited
   but are not torn down yet -- a thread of theirs is still around. */
void process_dump_unreaped(void)
{
    extern void uint_to_str(uint64_t val, char *buf);
    char b[24];
    for (Process *p = g_process_list; p; p = p->next) {
        if (!p->exited || !p->pml4 || p->pid == 0) continue;
        serial_write_string("exited, not torn down: pid ");
        uint_to_str(p->pid, b); serial_write_string(b);
        serial_write_string(" "); serial_write_string(p->exe_path);
        serial_write_string(", threads ");
        uint_to_str((uint64_t)(int64_t)p->thread_count, b); serial_write_string(b);
        serial_write_string("\r\n");
    }
}
