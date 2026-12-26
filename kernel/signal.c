/*
 * WynlandOS - real POSIX-style signals (Phase 22b, implementation)
 */

#include <wynland/signal.h>
#include <wynland/types.h>
#include <wynland/heap.h>
#include <wynland/sched.h>
#include <wynland/vma.h>
#include <wynland/process.h>
#include <wynland/usercopy.h>
#include <wynland/smp.h>
#include <wynland/idt.h>
#include <wynland/sandbox.h>
#include <wynland/spinlock.h>

/* first non-user address: canonical low half ends here */
#define SIG_USER_LIMIT 0x0000800000000000ULL

extern void serial_write_string(const char *str);
extern void uint_to_str(uint64_t val, char *buf);

/* kernel-side frame: the interrupted context + signal, kept so
   SYS_rt_sigreturn can restore exactly without trusting user memory */
typedef struct SignalFrame {
    /* mirror of kernel/syscall.c's private SyscallRegs layout -- the
       _Static_asserts below fail the build if that struct ever drifts */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdx, rsi, rdi, rbx, rbp, rip, rflags, rsp;
    int sig;
    uint64_t rax; /* the interrupted syscall's result: handed back by
                     rt_sigreturn so the code after the handler sees it */
    uint64_t mask;    /* the blocked set to go back to (rt_sigreturn) */
    struct SignalFrame *prev;   /* the frame of a handler this one interrupted */
    uint64_t usp;               /* RSP when the handler returns (its RET popped the restorer):
                                   rt_sigreturn takes the frame that matches it */
    uint64_t uc;                /* SA_SIGINFO: the ucontext on the user stack; rt_sigreturn
                                   takes the registers back from it (a handler may change
                                   them -- seccomp trap handlers set RAX, the result) */
    uint64_t rcx;               /* the interrupted RCX: a fault's (or a whole context
                                   rt_sigreturn put back); after a syscall it is dead */
    bool full;                  /* rt_sigreturn gives back RCX/R11 too: iretq */
    uint8_t fx[FPU_AREA_MAX]; /* the interrupted code's FPU state: the handler may
                        use those registers; rt_sigreturn puts it back */
} SignalFrame;

/* where in the 1024-byte ucontext block the FPU state goes (512 bytes,
   past uc_sigmask; 16-aligned: the block is) */
#define UC_FPSTATE 448

#define SA_NOCLDWAIT_ 0x00000002u
#define SA_SIGINFO_   0x00000004u
#define SA_ONSTACK_   0x08000000u
#define SA_RESTART_   0x10000000u
#define SA_NODEFER_   0x40000000u
#define SA_RESETHAND_ 0x80000000u
#define KILL_BIT SIGBIT(9)
#define SIG_UNBLOCKABLE (KILL_BIT | SIGBIT(19))
/* raised by the thread's own instruction or system call: before any other,
   or its handler would see another handler's registers */
#define SIG_SYNC (SIGBIT(4) | SIGBIT(5) | SIGBIT(7) | SIGBIT(8) | SIGBIT(11) | SIGBIT(31))
#define RT_QUEUE_MAX 32768u        /* real-time signals waiting, a process (Linux: RLIMIT_SIGPENDING) */

/* ---- the signal lock ---------------------------------------------------
   Process.siglock: its dispositions, the signals waiting for the process
   and for each of its threads, every write to a thread's mask, the alarm.
   Order: tasks_lock() -> this -> the wait queues' -> the scheduler's; two
   processes' are never held at once. Under it nothing is allocated, freed,
   printed or copied to a program.
   Thread.sig_todo is what the rest of the kernel looks at, without a lock:
   "a signal waits that will run a handler or kill". A sender sets it, then
   looks whether the thread sleeps; the thread looks at it under the
   scheduler's lock before it sleeps: one of them sees the other. */
static uint64_t sl_lock(Process *p) { return spin_lock_irqsave(&p->siglock); }
static void sl_unlock(Process *p, uint64_t f) { spin_unlock_irqrestore(&p->siglock, f); }

/* signal numbers with default-ignore semantics (everything else with no
   handler terminates the process -- the classic Linux default set). The
   stop signals (STOP, TSTP, TTIN, TTOU) are ignored too: nothing is ever
   stopped here, and killing a shell's job for ^Z would be worse. */
#define SIG_DEFAULT_IGNORED (SIGBIT(13) | SIGBIT(17) | SIGBIT(18) | SIGBIT(19) | SIGBIT(20) | \
                             SIGBIT(21) | SIGBIT(22) | SIGBIT(23) | SIGBIT(28))

static bool act_ignores(const SigAct *a, int sig)
{
    return sig != 9 && (a->handler == 1 || (a->handler == 0 && (SIG_DEFAULT_IGNORED & SIGBIT(sig))));
}

/* of set: the ones that do something (a handler, or the end) */
static uint64_t not_ignored(Process *p, uint64_t set)
{
    for (uint64_t s = set; s; s &= s - 1) {
        int sig = __builtin_ctzll(s) + 1;
        if (act_ignores(&p->sig_acts[sig], sig)) set &= ~SIGBIT(sig);
    }
    return set;
}

static uint64_t shared_set(const Process *p) { return p->sig_shared ? p->sig_shared->set : 0; }

/* what t would act on now */
static uint64_t actionable(Thread *t)
{
    uint64_t all = t->sig_own.set | shared_set(t->proc);
    uint64_t c = all & (~t->sig_mask | KILL_BIT);
    return (c ? not_ignored(t->proc, c) : 0) | (all & t->sig_wait);
}

static void recalc(Thread *t)
{
    __atomic_store_n(&t->sig_todo, actionable(t) != 0, __ATOMIC_SEQ_CST);
}

/* one more signal in a set; q: a real-time one's own record. True: q is in
   the queue now. A standard one that waits already stays as it is. */
static bool pend_put(SigPend *s, int sig, const SigInfoK *i, SigQ *q)
{
    bool had = (s->set & SIGBIT(sig)) != 0;
    s->set |= SIGBIT(sig);
    if (sig < 32) { if (!had) s->std[sig] = *i; return false; }
    if (!q) return false;
    q->next = NULL; q->sig = sig; q->info = *i;
    SigQ **pp = &s->rt;
    while (*pp) pp = &(*pp)->next;
    *pp = q;
    return true;
}

/* the oldest signal `sig` out of the set; the record to free afterwards */
static SigQ *pend_take(SigPend *s, int sig, SigInfoK *out)
{
    SigQ *got = NULL;
    bool more = false;
    if (sig < 32) *out = s->std[sig];
    else {
        memset(out, 0, sizeof *out);
        for (SigQ **pp = &s->rt; *pp; ) {
            SigQ *q = *pp;
            if (q->sig == sig && !got) { got = q; *out = q->info; *pp = q->next; continue; }
            if (q->sig == sig) { more = true; break; }
            pp = &q->next;
        }
    }
    if (!more) s->set &= ~SIGBIT(sig);
    return got;
}

/* the signals of `set` thrown away; their records go on *gone */
static void pend_discard(SigPend *s, uint64_t set, SigQ **gone)
{
    if (!s) return;
    s->set &= ~set;
    for (SigQ **pp = &s->rt; *pp; ) {
        SigQ *q = *pp;
        if (!(set & SIGBIT(q->sig))) { pp = &q->next; continue; }
        *pp = q->next;
        q->next = *gone;
        *gone = q;
    }
}

static void q_free(SigQ *q)
{
    while (q) { SigQ *n = q->next; kfree(q); q = n; }
}

/* the next signal of `set` waiting for t, its own first; 0: none */
static int dequeue(Thread *t, uint64_t set, SigInfoK *out, SigQ **gone)
{
    Process *p = t->proc;
    uint64_t own = t->sig_own.set & set, sh = shared_set(p) & set;
    uint64_t from = (own & KILL_BIT) ? KILL_BIT : (own & SIG_SYNC) ? (own & SIG_SYNC) : own ? own : sh;
    if (!from) return 0;
    int sig = __builtin_ctzll(from) + 1;
    SigQ *q = pend_take(own ? &t->sig_own : p->sig_shared, sig, out);
    if (q) { p->sig_queued--; q->next = *gone; *gone = q; }
    return sig;
}

/* t has something to do: awake if it sleeps, interrupted if it computes on
   another core (it looks at sig_todo on the way back to its code) */
static void notify(Thread *t)
{
    __atomic_store_n(&t->sig_todo, 1, __ATOMIC_SEQ_CST);
    sched_unblock(t, -4 /* EINTR */);
    uint32_t on = __atomic_load_n(&t->on_cpu, __ATOMIC_SEQ_CST);
    if (on && on - 1 != this_cpu()->id) smp_kick_cpu(on - 1);
}

static bool takes(const Thread *t, int sig)
{
    return t->state != THREAD_STATE_TERMINATED && (!(t->sig_mask & SIGBIT(sig)) || (t->sig_wait & SIGBIT(sig)));
}

/* who takes a signal sent to the process: a thread in sigwait() for it, the
   main one, any other that does not block it (tasks_lock() held) */
static Thread *pick(Process *p, int sig)
{
    Thread *best = NULL;
    for (Thread *t = p->threads; t; t = t->proc_next) {
        if (!takes(t, sig)) continue;
        if (t->sig_wait & SIGBIT(sig)) return t;
        if (!best || t == p->main_thread) best = t;
    }
    return best;
}

bool g_signalfd_used;                      /* somebody made one: blocked signals wake poll() */
static void tell_signalfd(void)
{
    extern WaitQueue g_poll_any_wq;
    if (g_signalfd_used) waitqueue_wake_all(&g_poll_any_wq);
}

/* SIGKILL is the whole process's (tasks_lock() and the signal lock held):
   every thread leaves the kernel its own way, giving back the mutexes and
   references it holds. Marked TERMINATED in their sleep they never did -- a
   dead thread kept the filesystem's or the GPU's mutex, and everyone waited
   for it for ever. */
static void kill_all(Process *p, Thread *but)
{
    if (!but) p->doomed = true;              /* (a thread being made just now: thread_start()) */
    for (Thread *t = p->threads; t; t = t->proc_next) {
        if (t == but || t->state == THREAD_STATE_TERMINATED) continue;
        t->sig_own.set |= KILL_BIT;
        notify(t);
    }
}

void process_kill_threads(Process *p, Thread *but)
{
    uint64_t f = sl_lock(p);
    kill_all(p, but);
    sl_unlock(p, f);
}

/* to: one thread, NULL: the process. tasks_lock() held. 1: *q was taken,
   0: not needed, -11: too many wait. */
static int send_locked(Process *p, Thread *to, int sig, const SigInfoK *i, SigQ *q)
{
    int r = 0;
    bool quiet = false;
    uint64_t f = sl_lock(p);
    if (!p->sig_shared || p->exited || p->pid == 0) goto out;
    if (sig == 9) { kill_all(p, NULL); goto out; }
    {
        /* An ignored signal is not even queued, as on Linux: pending, it cut
           short sleeps and waits it had nothing to do with (SIGCHLD of
           another child ended a nanosleep). A blocked one is queued all the
           same (sigwait, signalfd; the action may change). */
        bool ign = act_ignores(&p->sig_acts[sig], sig);
        Thread *t = to ? (takes(to, sig) ? to : NULL) : pick(p, sig);
        if (ign && t && !(t->sig_wait & SIGBIT(sig))) {
            Thread *m = to ? to : p->main_thread;
            if (!m || !(m->sig_mask & SIGBIT(sig))) goto out;
            t = NULL;                      /* the main thread blocks it: for its signalfd */
        }
        if (sig >= 32 && q && p->sig_queued >= RT_QUEUE_MAX) { r = -11; goto out; }
        if (pend_put(to ? &to->sig_own : p->sig_shared, sig, i, q)) { p->sig_queued++; r = 1; }
        if (t) notify(t); else quiet = true;
    }
out:
    sl_unlock(p, f);
    if (quiet) tell_signalfd();
    return r;
}

void signal_send_locked(Process *p, int sig, const SigInfoK *i)
{
    static const SigInfoK kernel = { .code = 0x80 /* SI_KERNEL */ };
    if (p && sig > 0 && sig <= 64) send_locked(p, NULL, sig, i ? i : &kernel, NULL);
}

int signal_send(Process *p, int sig, const SigInfoK *i)
{
    if (sig <= 0 || sig > 64) return sig ? -22 : 0;
    SigQ *q = sig >= 32 ? (SigQ *)kmalloc(sizeof(SigQ)) : NULL;
    if (sig >= 32 && !q) return -11;
    uint64_t f = tasks_lock();
    int r = send_locked(p, NULL, sig, i, q);
    tasks_unlock(f);
    if (q && r != 1) kfree(q);
    return r < 0 ? r : 0;
}

/* sig 0 only asks. -ESRCH: no such thread (or not in tgid, when given) */
int signal_send_thread(uint64_t tid, uint64_t tgid, int sig, const SigInfoK *i)
{
    extern bool may_signal(Process *p);
    if (sig < 0 || sig > 64 || tid == 0) return -22;
    SigQ *q = sig >= 32 ? (SigQ *)kmalloc(sizeof(SigQ)) : NULL;
    if (sig >= 32 && !q) return -11;
    int r = -3;
    uint64_t f = tasks_lock();
    Thread *me = sched_current(), *t = me->id == tid ? me : NULL;
    if (!t) {
        Thread *start = sched_get_thread_list(), *w = start;
        if (w) do { if (w->id == tid) { t = w; break; } w = w->next; } while (w != start);
    }
    if (t && t->proc && t->proc->pid != 0 && t->state != THREAD_STATE_TERMINATED && (!tgid || t->proc->pid == tgid)) {
        if (t->proc != me->proc && !may_signal(t->proc)) r = -1;
        else r = sig ? send_locked(t->proc, t, sig, i, q) : 0;
    }
    tasks_unlock(f);
    if (q && r != 1) kfree(q);
    return r < 0 ? r : 0;
}

/* for the calling thread itself (SIGPIPE) */
void signal_raise_current(int sig)
{
    Thread *t = sched_current();
    Process *p = t ? t->proc : NULL;
    if (!p || sig <= 0 || sig >= 32) return;
    SigInfoK i = { .code = 0, .pid = p->pid, .uid = p->ruid };
    uint64_t f = sl_lock(p);
    if ((t->sig_mask & SIGBIT(sig)) || !act_ignores(&p->sig_acts[sig], sig)) {
        pend_put(&t->sig_own, sig, &i, NULL);
        recalc(t);
    }
    sl_unlock(p, f);
}

/* a seccomp filter's trap: SIGSYS now -- blocked or ignored, it kills */
void signal_raise_sigsys(void)
{
    Thread *t = sched_current();
    Process *p = t->proc;
    SigInfoK i = { .code = 1 };
    uint64_t f = sl_lock(p);
    t->sig_mask &= ~SIGBIT(31);
    if (p->sig_acts[31].handler == 1) p->sig_acts[31].handler = 0;
    pend_put(&t->sig_own, 31, &i, NULL);
    recalc(t);
    sl_unlock(p, f);
}

bool signal_actionable(Thread *t)
{
    return t && __atomic_load_n(&t->sig_todo, __ATOMIC_SEQ_CST);
}

/* Signals sent to the process that wait while the thread meant to take them
   no longer does (it blocked them, or ended): to one that will. */
static void retarget(Process *p)
{
    uint64_t f = tasks_lock(), g = sl_lock(p);
    for (uint64_t s = not_ignored(p, shared_set(p)); s; s &= s - 1) {
        Thread *t = pick(p, __builtin_ctzll(s) + 1);
        if (t) notify(t);
    }
    sl_unlock(p, g);
    tasks_unlock(f);
}

void signal_thread_gone(Process *p)
{
    if (p && p->pid != 0 && shared_set(p)) retarget(p);
}

/* the calling thread's blocked set */
void signal_set_mask(uint64_t mask)
{
    Thread *t = sched_current();
    Process *p = t->proc;
    mask &= ~SIG_UNBLOCKABLE;
    if (mask == t->sig_mask) return;
    uint64_t f = sl_lock(p);
    uint64_t more = mask & ~t->sig_mask & shared_set(p);
    t->sig_mask = mask;
    recalc(t);
    sl_unlock(p, f);
    if (more) retarget(p);
}

/* signalfd's look, and read: signals of `set` waiting for the caller */
uint64_t signal_pending(uint64_t set)
{
    Thread *t = sched_current();
    return t && t->proc ? (t->sig_own.set | shared_set(t->proc)) & set : 0;
}
int signal_take(uint64_t set, SigInfoK *out)
{
    Thread *t = sched_current();
    SigQ *gone = NULL;
    uint64_t f = sl_lock(t->proc);
    int sig = dequeue(t, set & ~SIG_UNBLOCKABLE, out, &gone);
    if (sig) recalc(t);
    sl_unlock(t->proc, f);
    q_free(gone);
    return sig;
}

/* sigwait() and co.: a signal of `set`, blocked or not. until: ms, 0 for
   ever. Its number, -EAGAIN or -EINTR. */
int signal_timedwait(uint64_t set, SigInfoK *out, bool once, uint64_t until)
{
    extern uint64_t timer_get_ms(void);
    Thread *t = sched_current();
    Process *p = t->proc;
    int r = 0;
    set &= ~SIG_UNBLOCKABLE;
    while (!r) {
        SigQ *gone = NULL;
        uint64_t f = sl_lock(p);
        r = dequeue(t, set, out, &gone);
        t->sig_wait = r ? 0 : set;         /* a sender takes us for one that does not block them */
        recalc(t);
        sl_unlock(p, f);
        q_free(gone);
        if (r) break;
        if (sched_dying() || (signal_actionable(t) && !signal_pending(set))) r = -4;
        else if (once || (until && timer_get_ms() >= until)) r = -11;
        else waitqueue_wait_ms(&p->child_wq, until);
    }
    if (r < 0) {
        uint64_t f = sl_lock(p);
        t->sig_wait = 0;
        recalc(t);
        bool left = (shared_set(p) & set) != 0;
        sl_unlock(p, f);
        if (left) retarget(p);
    }
    return r;
}

/* siginfo_t as the program sees it: the kernel's record, the sender's ids
   in its own namespaces */
void signal_fill_info(int32_t si[32], int sig, const SigInfoK *i)
{
    Process *p = sched_current()->proc;
    memset(si, 0, 128);
    si[0] = sig;
    si[2] = i->code;
    if (i->code == 0x80) return;                               /* the kernel's own */
    if (i->code == -2) { si[4] = (int32_t)i->pid; si[5] = i->status; }   /* a timer: its id, overrun */
    else {
        si[4] = (int32_t)pid_to_ns(i->pid, p);
        si[5] = (int32_t)uid_to_ns(p, i->uid);
    }
    if (sig == 17 && i->code > 0) si[6] = i->status;
    else memcpy(&si[6], &i->value, 8);
}

/* syscalls SA_RESTART restarts after the handler (Linux restarts these;
   poll/select/epoll/nanosleep/sigsuspend always end with -EINTR). A futex
   wait with a time limit would begin the whole of it again: not that one. */
static bool restartable(uint64_t nr, const void *regs_v) {
    switch (nr) {
        case 0: case 1: case 17: case 18: case 19: case 20:       /* read write pread pwrite readv writev */
        case 295: case 296: case 299: case 307:                    /* preadv pwritev recvmmsg sendmmsg */
        case 16: case 72: case 73:                                 /* ioctl fcntl flock */
        case 61: case 247:                                         /* wait4 waitid */
        case 43: case 288: case 42: case 44: case 45: case 46: case 47:  /* accept connect send/recv */
        case 2: case 257:                                          /* open openat */
            return true;
        case 202:
            return ((const uint64_t *)regs_v)[5] == 0;             /* futex: R10, the timeout */
    }
    return false;
}

/* rt_sigsuspend()'s temporary mask goes back once the signal it waited
   for was dealt with without a handler frame to carry it */
static void restore_suspend_mask(Thread *t) {
    if (t->sig_restore_mask) {
        t->sig_restore_mask = false;
        signal_set_mask(t->sig_saved_mask);
    }
}

/* Kill a whole process with `sig` (its wait status says so). The current thread, if it
   belongs to it, is marked TERMINATED: the caller schedules away
   afterwards. The others get SIGKILL and are woken, as by exit_group(). */
void signal_kill_process(Process *p, int sig) {
    if (!p) return;
    process_mark_exited(p, sig & 0x7F);
    uint64_t f = tasks_lock();
    process_kill_threads(p, sched_current());
    tasks_unlock(f);
    if (sched_current() && sched_current()->proc == p) sched_terminate(sched_current());
}

/* the calling thread's process ends here */
static __attribute__((noreturn)) void die(int sig)
{
    /* ended for another thread's execve(): alone, the process goes on */
    Thread *me = sched_current();
    const Thread *by = __atomic_load_n(&me->proc->exec_by, __ATOMIC_ACQUIRE);
    extern void thread_exit(void);
    if (sig == 9 && by && by != me && !me->proc->doomed) thread_exit();
    signal_kill_process(me->proc, sig);
    sched_schedule();
    while (1) __asm__ volatile("cli; hlt");
}

static void frames_free(SignalFrame *f) {
    while (f) { SignalFrame *p = f->prev; kfree(f); f = p; }
}

/* a dead thread's frames and signals (kernel/sched.c) */
void signal_thread_free(Thread *t) {
    frames_free((SignalFrame *)t->sig_frame);
    t->sig_frame = NULL;
    if (!t->sig_own.rt) return;
    SigQ *gone = NULL;
    uint64_t f = sl_lock(t->proc);
    pend_discard(&t->sig_own, ~0ULL, &gone);
    for (SigQ *q = gone; q; q = q->next) t->proc->sig_queued--;
    sl_unlock(t->proc, f);
    q_free(gone);
}

/* fork(), clone(): the child's signal state is the parent's -- the mask;
   and in a new process (a copy of the memory, a running handler's stack
   too) the frames that handler returns through */
void signal_inherit(Thread *child, bool new_process) {
    Thread *me = sched_current();
    child->sig_mask = me->sig_mask;
    if (!new_process) return;
    SignalFrame **to = (SignalFrame **)&child->sig_frame;
    for (SignalFrame *f = (SignalFrame *)me->sig_frame; f; f = f->prev) {
        SignalFrame *c = (SignalFrame *)kmalloc(sizeof(SignalFrame));
        if (!c) break;
        memcpy(c, f, sizeof(*c));
        c->prev = NULL;
        *to = c;
        to = &c->prev;
    }
}

/* fork(): the dispositions (the child does not run yet) */
void signal_copy_acts(Process *child, Process *parent)
{
    uint64_t f = sl_lock(parent);
    memcpy(child->sig_acts, parent->sig_acts, 65 * sizeof(SigAct));
    sl_unlock(parent, f);
}

/* the process's tables go (process_files_free()): what a late sender finds
   from now on is `empty`, and nowhere to put a signal */
void signal_detach(Process *p, SigAct *empty)
{
    SigQ *gone = NULL;
    uint64_t f = sl_lock(p);
    pend_discard(p->sig_shared, ~0ULL, &gone);
    p->sig_shared = NULL;
    p->sig_acts = empty;
    p->alarm_at_ns = 0;
    sl_unlock(p, f);
    q_free(gone);
}

/* execve(): handlers were addresses in the old image -- back to the
   default action (an ignored signal stays ignored, as on Linux); frames of
   handlers that were running are gone with it. The mask is kept. */
void signal_exec_reset(Thread *t, Process *p) {
    uint64_t f = sl_lock(p);
    for (int sig = 1; sig < 65; sig++) {
        SigAct *sa = &p->sig_acts[sig];
        if (sa->handler != 1) memset(sa, 0, sizeof(*sa));
    }
    recalc(t);
    sl_unlock(p, f);
    frames_free((SignalFrame *)t->sig_frame);
    t->sig_frame = NULL;
    t->sig_restore_mask = false;
    t->alt_sp = t->alt_size = 0;     /* a new image has no signal stack */
}

void signal_init(void) {
    /* state lives in Process/Thread structs; nothing global to set up */
}

/* the user context as syscall_entry saves it (SyscallRegs) */
typedef struct {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdx, rsi, rdi, rbx, rbp, rip, rflags, rsp;
} Regs;
_Static_assert(sizeof(Regs) == 16 * 8, "SyscallRegs layout drift");

/* the program was not in a system call: an exception's or an interrupt's
   registers, and what an exception adds to its signal */
typedef struct {
    uint64_t rcx, rax, trapno, err, cr2, addr;
    bool fault;
} FaultCtx;

static int deliver_to_handler(Thread *t, int sig, const SigAct *act, const SigInfoK *info, uint64_t back,
                              Regs *regs, uint64_t sysret, const FaultCtx *fc);

/* A signal's action for the calling thread, taken under the lock whole --
   another thread's sigaction() may change it next: the handler's mask in
   place, SA_RESETHAND done. *back: the mask the handler returns to
   (sigsuspend's caller's, not its temporary one). */
static void enter_action(Thread *t, int sig, SigAct *act, uint64_t *back)
{
    SigAct *slot = &t->proc->sig_acts[sig];
    *act = *slot;
    if (act->handler <= 1) return;
    *back = t->sig_restore_mask ? t->sig_saved_mask : t->sig_mask;
    t->sig_restore_mask = false;
    t->sig_mask |= act->mask | ((act->flags & SA_NODEFER_) ? 0 : SIGBIT(sig));
    t->sig_mask &= ~SIG_UNBLOCKABLE;
    if (act->flags & SA_RESETHAND_) { slot->handler = 0; slot->flags &= ~(uint64_t)SA_SIGINFO_; }
}

/* the next signal the calling thread acts on, its action entered; 0: none */
static int next_signal(Thread *t, SigAct *act, SigInfoK *info, uint64_t *back)
{
    Process *p = t->proc;
    SigQ *gone = NULL;
    uint64_t f = sl_lock(p);
    int sig = dequeue(t, actionable(t), info, &gone);
    if (sig) enter_action(t, sig, act, back);
    recalc(t);
    bool left = sig && shared_set(p) & t->sig_mask;
    sl_unlock(p, f);
    q_free(gone);
    if (left) retarget(p);           /* (the handler's mask blocks what we were to take) */
    return sig;
}

/* fatal by default: the whole process ends */
static __attribute__((noreturn)) void die_of(Thread *t, int sig, uint64_t rip, uint64_t rsp)
{
    if (sig == 9 || __atomic_load_n(&t->proc->exited, __ATOMIC_ACQUIRE)) die(sig);   /* on purpose: nothing to tell, and every thread comes here */
    if (sig == 1 || sig == 2 || sig == 13 || sig == 14 || sig == 15) die(sig);   /* ^C, a closed window, kill: no crash, no report */
    /* told first: the look at its memory may sleep, and a thread that is
       over never wakes */
    char m[] = "[signal] fatal sig=00, terminating process, rip=0x0000000000000000\r\n";
    m[19] = (char)('0' + sig / 10);
    m[20] = (char)('0' + sig % 10);
    for (int k = 0; k < 16; k++)
        m[50 + k] = "0123456789abcdef"[(rip >> (60 - 4 * k)) & 0xF];
    serial_write_string(m);
    /* who, and where: the file under RIP and the probable callers */
    serial_write_string("  in ");
    serial_write_string(t->proc->exe_path);
    serial_write_string("\r\n  rip: ");
    if (!vma_print_addr(t->proc, rip)) serial_write_string("?");
    serial_write_string("\r\n");
    vma_print_stack(t->proc, rsp);
    die(sig);
}

/* its process is over (another thread's exit_group(), a fatal signal), or
   it was marked dead while it ran here: it ends, not in user mode */
static void end_if_over(Thread *t)
{
    if (t->state != THREAD_STATE_TERMINATED && !__atomic_load_n(&t->proc->exited, __ATOMIC_ACQUIRE)) return;
    extern void thread_exit(void);
    thread_exit();
}

/* every system call's way out, without the big lock. What RAX gets. */
uint64_t signal_deliver_check(void *regs_v, uint64_t sysret) {
    Regs *regs = (Regs *)regs_v;
    Thread *t = sched_current();
    if (!t || !t->proc || t->proc->pid == 0) return sysret;
    bool todo = __atomic_load_n(&t->sig_todo, __ATOMIC_SEQ_CST);
    if (__builtin_expect(!todo && !t->sig_restore_mask && t->state != THREAD_STATE_TERMINATED &&
                         !__atomic_load_n(&t->proc->exited, __ATOMIC_ACQUIRE), 1)) return sysret;
    end_if_over(t);

    SigAct act;
    SigInfoK info;
    uint64_t back = 0;
    int sig = next_signal(t, &act, &info, &back);
    if (!sig) {
        restore_suspend_mask(t);
        /* it was interrupted for a signal another thread took meanwhile:
           the call goes on, the program saw none */
        if (todo && (int64_t)sysret == -4 && restartable(t->last_syscall, regs)) {
            regs->rip -= 2;
            return t->last_syscall;
        }
        return sysret;
    }
    if (act.handler == 0) die_of(t, sig, regs->rip, regs->rsp);
    deliver_to_handler(t, sig, &act, &info, back, regs, sysret, 0);
    return sysret;
}

/* An interrupt's way back to user code (kernel/irq.c): a thread that
   computes and makes no system calls gets its signals here -- ^C, a garbage
   collector's stop, Wine's SuspendThread(), kill -9. */
void signal_irq_exit(InterruptRegisters *r)
{
    if ((r->cs & 3) != 3) return;
    Thread *t = sched_current();
    if (!t || !t->proc || t->proc->pid == 0) return;
    if (__builtin_expect(!__atomic_load_n(&t->sig_todo, __ATOMIC_SEQ_CST) && t->state != THREAD_STATE_TERMINATED &&
                         !__atomic_load_n(&t->proc->exited, __ATOMIC_ACQUIRE), 1)) return;
    end_if_over(t);
    SigAct act;
    SigInfoK info;
    uint64_t back = 0;
    int sig = next_signal(t, &act, &info, &back);
    if (!sig) return;
    if (act.handler == 0) die_of(t, sig, r->rip, r->rsp);
    Regs g = { r->r15, r->r14, r->r13, r->r12, r->r11, r->r10, r->r9, r->r8,
               r->rdx, r->rsi, r->rdi, r->rbx, r->rbp, r->rip, r->rflags, r->rsp };
    FaultCtx fc = { .rcx = r->rcx, .rax = r->rax };
    deliver_to_handler(t, sig, &act, &info, back, &g, r->rax, &fc);
    r->rip = g.rip; r->rsp = g.rsp; r->rflags = g.rflags;
    r->rdi = g.rdi; r->rsi = g.rsi; r->rdx = g.rdx;
}

/* A crash the program's own handler takes (a browser's crash reporter): it
   used to leave no trace here, and "a tab died" could not be told from
   anything else. The first three of a process; engines also fault on purpose.
   The callers need the big lock, which a page fault holds. */
static void tell_caught(Process *p, int sig, const InterruptRegisters *r, uint64_t cr2)
{
    if (__atomic_fetch_add(&p->faults_said, 1, __ATOMIC_RELAXED) >= 3) return;
    char m[] = "[signal] caught sig=00 at 0x0000000000000000 address 0x0000000000000000 in ";
    m[20] = (char)('0' + sig / 10);
    m[21] = (char)('0' + sig % 10);
    for (int k = 0; k < 16; k++) {
        m[28 + k] = "0123456789abcdef"[(r->rip >> (60 - 4 * k)) & 0xF];
        m[55 + k] = "0123456789abcdef"[(cr2 >> (60 - 4 * k)) & 0xF];
    }
    serial_write_string(m);
    serial_write_string(p->exe_path);
    serial_write_string("\r\n");
    if (r->int_no != 14) return;
    serial_write_string("  rip: ");
    if (!vma_print_addr(p, r->rip)) serial_write_string("?");
    serial_write_string("\r\n");
    vma_print_stack(p, r->rsp);
}

/* A CPU exception in user code (kernel/idt.c): the signal it means goes to
   the process's handler, as on Linux -- SIGSEGV for a page fault or #GP,
   SIGILL, SIGFPE, SIGTRAP for int3 and single steps, SIGBUS. Wine lives on
   this: a Windows program's access violation, breakpoint or divide error
   is a signal its handler turns into a Windows exception (SEH); guard
   pages and stack growth too. It used to kill the process outright.
   Returns false (the caller kills) when there is no handler, or the
   signal is blocked -- Linux's force_sig: a fault cannot wait. */
bool signal_deliver_fault(InterruptRegisters *r, uint64_t cr2) {
    Thread *t = sched_current();
    if (!t || !t->proc || t->proc->pid == 0) return false;
    int sig, code = 0x80;                 /* SI_KERNEL */
    uint64_t addr = 0;
    switch (r->int_no) {
        case 14:
            if (t->fault_sigbus) { sig = 7; code = 2; }              /* SIGBUS, BUS_ADRERR */
            else {
                /* SEGV_ACCERR: a mapping is there, the access is not allowed
                   (a page not brought in yet is "not present" to the CPU
                   all the same); SEGV_MAPERR: nothing mapped */
                sig = 11;
                kmutex_lock(t->proc->mm);
                code = ((r->err_code & 1) || vma_find(t->proc, cr2)) ? 2 : 1;
                kmutex_unlock(t->proc->mm);
            }
            addr = cr2;
            break;
        case 13: case 12: case 11: case 10: case 4: case 5:
            sig = 11; break;                                         /* #GP & co: SIGSEGV, SI_KERNEL */
        case 6:  sig = 4; code = 2; addr = r->rip; break;            /* SIGILL, ILL_ILLOPN */
        case 0:  sig = 8; code = 1; addr = r->rip; break;            /* SIGFPE, FPE_INTDIV */
        case 16: case 19: sig = 8; code = 0; addr = r->rip; break;   /* x87 / SSE: SIGFPE */
        case 3:  sig = 5; break;                                     /* int3: SIGTRAP, SI_KERNEL */
        case 1:  sig = 5; code = 2; addr = r->rip; break;            /* single step: TRAP_TRACE */
        case 17: sig = 7; code = 1; break;                           /* #AC: SIGBUS, BUS_ADRALN */
        default: return false;
    }
    SigAct act;
    uint64_t back = 0, f = sl_lock(t->proc);
    act.handler = t->proc->sig_acts[sig].handler;
    if ((t->sig_mask & SIGBIT(sig)) || act.handler <= 1) {           /* blocked, default, or ignored: dies */
        sl_unlock(t->proc, f);
        return false;
    }
    enter_action(t, sig, &act, &back);
    recalc(t);
    sl_unlock(t->proc, f);
    tell_caught(t->proc, sig, r, cr2);
    Regs g = { r->r15, r->r14, r->r13, r->r12, r->r11, r->r10, r->r9, r->r8,
               r->rdx, r->rsi, r->rdi, r->rbx, r->rbp, r->rip, r->rflags, r->rsp };
    FaultCtx fc = { r->rcx, r->rax, r->int_no, r->err_code, r->int_no == 14 ? cr2 : 0, addr, true };
    SigInfoK info = { .code = code };
    deliver_to_handler(t, sig, &act, &info, back, &g, r->rax, &fc);
    r->rip = g.rip; r->rsp = g.rsp; r->rflags = g.rflags;
    r->rdi = g.rdi; r->rsi = g.rsi; r->rdx = g.rdx;
    return true;
}

/* the syscall exit (syscall_entry.asm): leave by iretq with this RCX? */
typedef struct { uint64_t iret, rcx; } IretExit;
IretExit signal_take_iret(void) {
    IretExit e = { 0, 0 };
    Thread *t = sched_current();
    if (t && t->sig_iret) {
        e.iret = 1; e.rcx = t->sig_rcx;
        t->sig_iret = false;
    }
    return e;
}

/* the handler's frame on the user stack, the registers to enter it with */
static int deliver_to_handler(Thread *t, int sig, const SigAct *act, const SigInfoK *info, uint64_t back,
                              Regs *regs, uint64_t sysret, const FaultCtx *fc) {
    SignalFrame *kf = (SignalFrame *)kmalloc(sizeof(SignalFrame));
    /* never to a non-user RIP (sigaction checks it too); no memory for the
       frame: it dies of SIGSEGV, as on Linux */
    if (!kf || act->handler >= SIG_USER_LIMIT || act->restorer >= SIG_USER_LIMIT) die(11);
    memcpy(&kf->r15, regs, 16 * 8);
    kf->sig = sig;
    kf->rax = sysret;
    /* the RCX to give back: a fault's; a whole context's rt_sigreturn put
       back and this signal now interrupts on its way out; or none (a
       syscall's: RIP, as sysret leaves it) */
    if (fc) { kf->rcx = fc->rcx; kf->rax = fc->rax; kf->full = true; }
    else if (t->sig_iret) { kf->rcx = t->sig_rcx; kf->full = true; }
    else { kf->rcx = regs->rip; kf->full = false; }
    t->sig_iret = false;
    /* SA_RESTART: back to the syscall instruction with its number in RAX
       -- the interrupted call runs again after the handler */
    if (!fc && (int64_t)sysret == -4 /* EINTR */ && (act->flags & SA_RESTART_) && restartable(t->last_syscall, regs)) {
        kf->rip -= 2;
        kf->rax = t->last_syscall;
    }
    memcpy(kf->fx, thread_fx_user(t), FPU_AREA_MAX);
    kf->mask = back;
    kf->prev = (SignalFrame *)t->sig_frame;
    t->sig_frame = (void *)kf;
    /* handlers left by a jump (siglongjmp) leave their frames here: past
       any real nesting the oldest go */
    {
        SignalFrame *f = kf;
        for (int n = 0; f && n < 256; n++) f = f->prev;
        if (f) { frames_free(f->prev); f->prev = NULL; }
    }
    uint64_t handler = act->handler, restorer = act->restorer;

    /* Skip the 128-byte red zone below the interrupted RSP first (SysV
       x86-64 ABI: leaf code keeps live locals there without moving RSP).
       Writing the return address straight under RSP clobbered them --
       glibc saw it as "*** stack smashing detected ***" when a SIGCHLD
       handler ran on the way back from wait4(). */
    uint64_t sp = (regs->rsp - 128) & ~0xFULL;
    /* SA_ONSTACK: on the thread's signal stack (sigaltstack), unless it is
       already there -- wine gives every thread one and its handlers
       count on running on it */
    if ((act->flags & SA_ONSTACK_) && t->alt_size &&
        !(regs->rsp > t->alt_sp && regs->rsp <= t->alt_sp + t->alt_size))
        sp = (t->alt_sp + t->alt_size) & ~0xFULL;
    /* SA_SIGINFO: handler(sig, siginfo_t *, ucontext_t *), both on the
       user stack -- glibc-sized, zeroed, with what a handler may read:
       si_signo/si_code, uc_sigmask, and RIP/RSP in uc_mcontext */
    /* Linux's order, from the handler's RSP up: the restorer's address,
       the ucontext, the siginfo. The ucontext must sit right where RSP is
       when the restorer (glibc's __restore_rt) runs: its unwind info finds
       the interrupted registers at fixed offsets from RSP. With siginfo
       there, libgcc's unwinder read garbage through a signal frame and
       crashed -- every Wine thread that ended in pthread_exit from a
       signal handler (the wineserver's SIGQUIT) died of it. */
    /* Always the whole frame, SA_SIGINFO or not -- as Linux: the
       unwinder finds a ucontext at the restorer's RSP whatever the handler
       was installed with (signal(): no SA_SIGINFO; pthread_exit() in such
       a handler unwound through garbage and the thread never ended). */
    uint64_t uc = 0, si = 0;
    {
        sp -= 128;  si = sp;
        sp -= 1024; uc = sp;
    }
    sp -= 8; /* handler entry: RSP = 8 mod 16, as after a CALL */
    /* built in the kernel, copied out whole: written in place after a check
       of the pages, one unmapped by another thread meanwhile crashed the
       kernel. U(a): where user address a is in the copy. */
    uint8_t ub[8 + 1024 + 128] __attribute__((aligned(16)));
#define U(a) ((void *)(ub + ((a) - sp)))
    memset(ub, 0, sizeof(ub));
    *(uint64_t *)U(sp) = restorer; /* handler's RET target */
    kf->uc = uc;
    kf->usp = sp + 8;
    {
        int32_t *sif = (int32_t *)U(si);
        if (fc && fc->fault) {
            sif[0] = sig;
            sif[2] = info->code;
            *(uint64_t *)U(si + 16) = fc->addr;   /* si_addr */
        } else signal_fill_info(sif, sig, info);
        if (sig == 31 && t->sys_trap) {                 /* SIGSYS from a seccomp filter */
            sif[1] = (int32_t)t->sys_trap_data;         /* si_errno: SECCOMP_RET_DATA */
            sif[2] = 1;                                 /* si_code: SYS_SECCOMP */
            *(uint64_t *)U(si + 16) = t->sys_trap_ip;   /* si_call_addr */
            sif[6] = t->sys_trap_nr;                    /* si_syscall */
            sif[7] = (int32_t)0xC000003E;               /* si_arch: AUDIT_ARCH_X86_64 */
            t->sys_trap = false;
        }
        /* uc_mcontext.gregs[]: R8..R15, RDI, RSI, RBP, RBX, RDX, RAX,
           RCX, RSP, RIP, EFL (RCX/R11 as sysret leaves them) */
        uint64_t *g = (uint64_t *)U(uc) + 5;
        g[0] = kf->r8;  g[1] = kf->r9;  g[2] = kf->r10; g[3] = kf->r11;
        g[4] = kf->r12; g[5] = kf->r13; g[6] = kf->r14; g[7] = kf->r15;
        g[8] = kf->rdi; g[9] = kf->rsi; g[10] = kf->rbp; g[11] = kf->rbx;
        g[12] = kf->rdx; g[13] = kf->rax; g[14] = kf->rcx;
        g[15] = kf->rsp; g[16] = kf->rip; g[17] = kf->rflags;
        g[18] = 0x23 | (0x1BULL << 48);                 /* CSGSFS: CS, and SS (UC_SIGCONTEXT_SS) */
        if (fc && fc->fault) {
            g[19] = fc->err;                            /* ERR: a page fault's write/exec bits */
            g[20] = fc->trapno;                         /* TRAPNO: Wine tells the exceptions apart by it */
            g[22] = fc->cr2;                            /* CR2 */
        }
        uint64_t *ucq = (uint64_t *)U(uc);
        ucq[37] = kf->mask;                             /* uc_sigmask (offset 296) */
        /* uc_mcontext.fpregs (offset 224): the interrupted code's x87/SSE
           state, FXSAVE's 512 bytes (XSAVE's legacy area is the same),
           inside this ucontext block. It was left NULL: a handler could not
           see or change xmm, MXCSR, the x87 control word -- Wine sets a
           thread's FPU state there (tests/sigret, case B). */
        memcpy(U(uc + UC_FPSTATE), kf->fx, 512);
        ucq[28] = uc + UC_FPSTATE;
    }
#undef U
    if (copy_to_user((void *)(uintptr_t)sp, ub, sizeof(ub)) != 0) {
        /* no usable user stack for the handler: like Linux, the process
           dies of SIGSEGV */
        t->sig_frame = kf->prev;
        kfree(kf);
        die(11);
    }

    regs->rip = handler;
    regs->rsp = sp;
    regs->rflags &= ~0x500ULL;           /* no single step, DF clear: as Linux enters a handler */
    regs->rdi = (uint64_t)(uint32_t)sig; /* handler(signum, ...) */
    regs->rsi = si;
    regs->rdx = uc;
    return 1;
}

uint64_t signal_do_sigaction(int sig, uint64_t act_ptr, uint64_t oldact_ptr) {
    if (sig <= 0 || sig >= 65) return (uint64_t)-22; /* -EINVAL */
    /* KILL/STOP cannot be handled, matching POSIX */
    if (sig == 9 || sig == 19) return (uint64_t)-22;

    typedef struct {
        uint64_t handler;
        uint64_t flags;
        uint64_t restorer;
        uint64_t mask;
    } KSigAction;

    /* User pointers go through copy_from_user/copy_to_user: they used to be
       dereferenced raw, i.e. any process could read (act) or write (oldact)
       kernel memory through this call. The new action is read BEFORE the
       old one is written -- act and oldact may be the same buffer. */
    KSigAction na;
    if (act_ptr && copy_from_user(&na, (const void *)act_ptr, sizeof(na)) != 0)
        return (uint64_t)-14; /* -EFAULT */
    /* handler and restorer end up in RIP via sysret: a non-canonical
       address there faults in ring 0 with the user stack already loaded
       (the CVE-2012-0217 shape). 0/1 are SIG_DFL/SIG_IGN. */
    if (act_ptr && (na.handler >= SIG_USER_LIMIT || na.restorer >= SIG_USER_LIMIT))
        return (uint64_t)-22; /* -EINVAL */

    Process *p = sched_current()->proc;
    uint64_t f = sl_lock(p);
    SigAct *slot = &p->sig_acts[sig], old = *slot;
    bool drop = false;
    if (act_ptr) {
        slot->handler = na.handler;
        slot->flags = na.flags;
        slot->restorer = na.restorer;
        slot->mask = na.mask & ~SIG_UNBLOCKABLE;
        drop = act_ignores(slot, sig);
    }
    sl_unlock(p, f);
    if (drop) {
        /* ignored from now on: one that waits already goes too (POSIX) */
        SigQ *gone = NULL;
        f = tasks_lock();
        uint64_t g = sl_lock(p);
        pend_discard(p->sig_shared, SIGBIT(sig), &gone);
        for (Thread *t = p->threads; t; t = t->proc_next) {
            pend_discard(&t->sig_own, SIGBIT(sig), &gone);
            recalc(t);
        }
        for (SigQ *q = gone; q; q = q->next) p->sig_queued--;
        sl_unlock(p, g);
        tasks_unlock(f);
        q_free(gone);
    }
    if (oldact_ptr) {
        KSigAction o = { old.handler, old.flags, old.restorer, old.mask };
        if (copy_to_user((void *)oldact_ptr, &o, sizeof(o)) != 0) return (uint64_t)-14;
    }
    return 0;
}

uint64_t signal_do_procmask(int how, uint64_t set_ptr, uint64_t oldset_ptr) {
    Thread *t = sched_current();

    /* musl passes THE SAME BUFFER as both set and oldset
       (rt_sigprocmask(how, &mask, &mask, 8)) -- read the requested set
       BEFORE clobbering it with the old-mask output, or every BLOCK
       silently becomes a no-op (hit live by this phase's own regression
       test; real Linux has the same ordering requirement via its
       copy_from_user-before-copy_to_user discipline). */
    /* copy_from_user/copy_to_user: both pointers used to be dereferenced
       raw (arbitrary kernel read/write from user space). */
    uint64_t uset = 0;
    if (set_ptr && copy_from_user(&uset, (const void *)set_ptr, sizeof(uset)) != 0)
        return (uint64_t)-14; /* -EFAULT */
    uint64_t was = t->sig_mask;
    if (oldset_ptr) {
        if (copy_to_user((void *)oldset_ptr, &was, sizeof(was)) != 0) return (uint64_t)-14;
    }
    if (!set_ptr) return 0;

    switch (how) {
        case 0: signal_set_mask(was | uset); break;        /* SIG_BLOCK */
        case 1: signal_set_mask(was & ~uset); break;        /* SIG_UNBLOCK */
        case 2: signal_set_mask(uset); break;           /* SIG_SETMASK */
        default: return (uint64_t)-22;                   /* -EINVAL */
    }
    return 0;
}

uint64_t signal_rt_return(void *regs_v) {
    Regs *regs = (Regs *)regs_v;

    Thread *t = sched_current();
    SignalFrame *f = (SignalFrame *)t->sig_frame;
    /* The frame this rt_sigreturn returns from is the one whose handler
       left RSP where the restorer runs -- as Linux, which reads it off the
       user stack. A handler that never returned (wine's leave by jumping
       elsewhere) left its frame here: taking the top one restored a
       long-gone ucontext, all zeros -- RIP 0, RSP 0. The ones above the
       match are such abandoned frames. */
    for (SignalFrame *m = f; m; m = m->prev) {
        if (m->usp != regs->rsp) continue;
        while (f != m) {
            SignalFrame *dead = f;
            f = f->prev;
            kfree(dead);
        }
        t->sig_frame = f;
        break;
    }
    if (!f) {
        /* rt_sigreturn with no frame: the program jumped somewhere hostile.
           Treat like a fatal signal -- terminate rather than corrupt. */
        serial_write_string("[signal] rt_sigreturn without frame\r\n");
        die(11 /* as if SIGSEGV */);
    }
    memcpy(regs, &f->r15, 16 * 8);
    t->sig_frame = f->prev;
    uint64_t mask = f->mask;
    /* a fault's context goes back whole, RCX and R11 too (sysret would
       leave RIP and RFLAGS in them): out by iretq */
    t->sig_iret = f->full;
    t->sig_rcx = f->rcx;
    if (f->uc) {
        /* what the handler left in its ucontext, as on Linux: the general
           registers, RIP/RSP (user addresses only), the signal mask */
        uint64_t g[18], umask;
        if (copy_from_user(g, (const void *)(uintptr_t)(f->uc + 40), sizeof(g)) != 0 ||
            copy_from_user(&umask, (const void *)(uintptr_t)(f->uc + 296), sizeof(umask)) != 0 ||
            g[16] >= SIG_USER_LIMIT || g[15] >= SIG_USER_LIMIT) {
            kfree(f);
            serial_write_string("[signal] rt_sigreturn: bad ucontext\r\n");
            die(11);
        }
        regs->r8 = g[0];  regs->r9 = g[1];  regs->r10 = g[2]; regs->r11 = g[3];
        regs->r12 = g[4]; regs->r13 = g[5]; regs->r14 = g[6]; regs->r15 = g[7];
        regs->rdi = g[8]; regs->rsi = g[9]; regs->rbp = g[10]; regs->rbx = g[11];
        regs->rdx = g[12]; f->rax = g[13];
        regs->rsp = g[15]; regs->rip = g[16];
        /* RCX as the handler left it -- a context it rewrote (Wine's
           NtSetContextThread through a signal) sets every register; and
           the flags a program may change (Linux's FIX_EFLAGS) */
        t->sig_iret = true;
        t->sig_rcx = g[14];
        const uint64_t FIX = 0x00254DD5ULL;   /* CF PF AF ZF SF TF DF OF NT RF AC ID */
        regs->rflags = (regs->rflags & ~FIX) | (g[17] & FIX);
        mask = umask;
        /* and the FPU state the handler left at uc_mcontext.fpregs, as on
           Linux: its 512 legacy bytes over the frame's copy (the rest --
           AVX's upper halves -- stays the frame's). MXCSR's reserved bits
           would #GP the restore: cut with the CPU's own mask (the frame's,
           not the user's). XSAVE: the x87 and SSE components marked as
           present, so XRSTOR loads them. */
        uint64_t fp = 0;
        uint8_t ufx[512];
        if (copy_from_user(&fp, (const void *)(uintptr_t)(f->uc + 224), 8) == 0 && fp &&
            fp < SIG_USER_LIMIT && copy_from_user(ufx, (const void *)(uintptr_t)fp, sizeof ufx) == 0) {
            uint32_t mxm = *(uint32_t *)(f->fx + 28);
            if (!mxm) mxm = 0xFFBF;
            uint32_t mxcsr = *(uint32_t *)(ufx + 24) & mxm;
            memcpy(f->fx, ufx, 512);
            *(uint32_t *)(f->fx + 24) = mxcsr;
            *(uint32_t *)(f->fx + 28) = mxm;
            extern uint8_t g_fpu_xsave;
            if (g_fpu_xsave) f->fx[512] |= 3;      /* XSTATE_BV: x87, SSE */
        }
    }
    /* rax is not part of SyscallRegs (it travels in the dispatcher's return
       register): the syscall the handler interrupted had its result saved
       in the frame at delivery -- returning it here puts it back in RAX.
       Restoring 0 instead (the old v1 contract) made e.g. waitpid() report
       0 whenever SIGCHLD's handler ran on its way back. */
    uint64_t rax = f->rax;
    memcpy(thread_fx_user(t), f->fx, FPU_AREA_MAX); /* restored by the syscall exit path */
    kfree(f);
    signal_set_mask(mask);
    return rax;
}
