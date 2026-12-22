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

#define SA_SIGINFO_   0x00000004u
#define SA_ONSTACK_   0x08000000u
#define SA_RESTART_   0x10000000u
#define SA_NODEFER_   0x40000000u
#define SA_RESETHAND_ 0x80000000u
#define SIG_UNBLOCKABLE ((1ULL << 9) | (1ULL << 19))

/* signal numbers with default-ignore semantics (everything else with no
   handler terminates the process -- the classic Linux default set). The
   stop signals (STOP, TSTP, TTIN, TTOU) are ignored too: nothing is ever
   stopped here, and killing a shell's job for ^Z would be worse. */
static int default_ignored(int sig) {
    return sig == 13 /* PIPE */ || sig == 17 /* CHLD */ || sig == 23 /* URG */ ||
           sig == 18 /* CONT */ || sig == 28 /* WINCH */ ||
           sig == 19 || sig == 20 || sig == 21 || sig == 22;
}

/* Would `sig` do anything to t right now (run a handler, or kill)? What
   decides whether a sleeping thread is woken for it: an ignored or
   blocked signal must not cut a read() short with -EINTR. */
bool signal_wants_wake(Thread *t, int sig) {
    if (!t || !t->proc || sig <= 0 || sig >= 65) return false;
    if (sig == 9) return true;
    if (t->sig_mask & (1ULL << sig)) return false;
    uint64_t h = t->proc->sig_acts[sig].handler;
    if (h == 1) return false;
    if (h == 0 && default_ignored(sig)) return false;
    return true;
}

/* Is a signal waiting that will do something -- run a handler, or kill?
   What ends a blocking call with -EINTR. */
bool signal_actionable(Thread *t) {
    if (!t) return false;
    uint64_t pending = __atomic_load_n(&t->sig_pending, __ATOMIC_RELAXED) & (~t->sig_mask | (1ULL << 9));
    for (int sig = 1; pending && sig < 65; sig++)
        if ((pending & (1ULL << sig)) && signal_wants_wake(t, sig)) return true;
    return false;
}

/* A signal that would be ignored is not even queued, as on Linux: pending,
   it cut short sleeps and waits it had nothing to do with (SIGCHLD of
   another child ended a nanosleep). A blocked one is queued all the same
   (sigwait, signalfd; the action may change). */
static bool signal_dropped(Thread *t, int sig) {
    return t->proc && !(t->sig_mask & (1ULL << sig)) && !signal_wants_wake(t, sig);
}

/* syscalls SA_RESTART restarts after the handler (Linux restarts these;
   poll/select/epoll/nanosleep/sigsuspend always end with -EINTR) */
static bool restartable(uint64_t nr) {
    switch (nr) {
        case 0: case 1: case 17: case 18: case 19: case 20:       /* read write pread pwrite readv writev */
        case 16: case 72: case 73:                                 /* ioctl fcntl flock */
        case 61: case 247:                                         /* wait4 waitid */
        case 43: case 288: case 42: case 44: case 45: case 46: case 47:  /* accept connect send/recv */
        case 2: case 257: case 202:                                /* open openat futex */
            return true;
    }
    return false;
}

/* rt_sigsuspend()'s temporary mask goes back once the signal it waited
   for was dealt with without a handler frame to carry it */
static void restore_suspend_mask(Thread *t) {
    if (t->sig_restore_mask) {
        t->sig_mask = t->sig_saved_mask;
        t->sig_restore_mask = false;
    }
}

/* Kill a whole process with `sig` (its wait status says so). The current
   thread, if it belongs to it, is marked TERMINATED: the caller schedules
   away afterwards. The others get SIGKILL and are woken, as by
   exit_group(): each leaves the kernel its own way, giving back the
   mutexes and references it holds. Marked TERMINATED in their sleep they
   never did -- a dead thread kept the filesystem's or the GPU's mutex, and
   everyone waited for it for ever. */
void process_kill_threads(Process *p, Thread *but) {
    extern Thread *sched_get_thread_list(void);
    Thread *start = sched_get_thread_list(), *t = start;
    if (t) do {
        if (t->proc == p && t != but && t->state != THREAD_STATE_TERMINATED) {
            __atomic_or_fetch(&t->sig_pending, 1ULL << 9, __ATOMIC_SEQ_CST);
            sched_unblock(t, -4 /* EINTR */);
        }
        t = t->next;
    } while (t != start);
}

void signal_kill_process(Process *p, int sig) {
    if (!p) return;
    process_mark_exited(p, sig & 0x7F);
    uint64_t f = tasks_lock();
    process_kill_threads(p, sched_current());
    tasks_unlock(f);
    if (sched_current() && sched_current()->proc == p) sched_terminate(sched_current());
}

static void frames_free(SignalFrame *f) {
    while (f) { SignalFrame *p = f->prev; kfree(f); f = p; }
}

/* a dead thread's frames (kernel/sched.c) */
void signal_thread_free(Thread *t) {
    frames_free((SignalFrame *)t->sig_frame);
    t->sig_frame = NULL;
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

/* execve(): handlers were addresses in the old image -- back to the
   default action (an ignored signal stays ignored, as on Linux); frames of
   handlers that were running are gone with it. The mask is kept. */
void signal_exec_reset(Thread *t, Process *p) {
    for (int sig = 1; sig < 65; sig++) {
        SigAct *sa = &p->sig_acts[sig];
        if (sa->handler != 1) memset(sa, 0, sizeof(*sa));
    }
    while (t->sig_frame) {
        SignalFrame *f = (SignalFrame *)t->sig_frame;
        t->sig_frame = f->prev;
        kfree(f);
    }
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

/* what a CPU exception adds to a signal (signal_deliver_fault) */
typedef struct {
    uint64_t rcx, rax, trapno, err, cr2, addr;
    int code;
} FaultCtx;

static int deliver_to_handler(Thread *t, int sig, SigAct *act, Regs *regs,
                              uint64_t sysret, const FaultCtx *fc);

int signal_deliver_check(void *regs_v, uint64_t sysret) {
    Regs *regs = (Regs *)regs_v;

    Thread *t = sched_current();
    if (!t || !t->proc) return 0;
    /* after a syscall outside the big kernel lock: into it only when there
       is something to do here */
    if (g_bkl_owner != (int32_t)this_cpu()->id) {
        if (t->state != THREAD_STATE_TERMINATED && !t->sig_restore_mask &&
            !(__atomic_load_n(&t->sig_pending, __ATOMIC_RELAXED) & ~t->sig_mask)) return 0;
        bkl_lock();
    }
    /* killed (signal_kill_process()) while it ran on another core: it was
       in the middle of this syscall then -- it ends here, not in user mode */
    if (t->state == THREAD_STATE_TERMINATED && t->proc->pid != 0) {
        extern void thread_exit(void);
        thread_exit();
    }

    int sig;
    SigAct *act;
    for (;;) {
        uint64_t pending = t->sig_pending & ~t->sig_mask;
        if (!pending) { restore_suspend_mask(t); return 0; }
        sig = 1;
        while (sig < 65 && !(pending & (1ULL << sig))) sig++;
        if (sig >= 65) { __atomic_and_fetch(&t->sig_pending, ~pending, __ATOMIC_SEQ_CST); restore_suspend_mask(t); return 0; }
        __atomic_and_fetch(&t->sig_pending, ~(1ULL << sig), __ATOMIC_SEQ_CST);
        act = &t->proc->sig_acts[sig];
        if (act->handler == 1) continue;                            /* SIG_IGN */
        if (act->handler == 0 && default_ignored(sig)) continue;
        break;
    }

    if (act->handler == 0) {
        /* fatal by default: terminate the whole process. Mark every thread
           of this process TERMINATED; the current one schedules away and
           never returns to userspace.
           Known v1 leak, documented: fd table and other Process resources
           are not reaped here yet (Phase 23's wait4/reaping lands that);
           non-current victims' clear-tid words are not written either,
           since their address spaces are not loaded in this context. */
        signal_kill_process(t->proc, sig);
        {
            char m[] = "[signal] fatal sig=00, terminating process, rip=0x0000000000000000\r\n";
            m[19] = (char)('0' + sig / 10);
            m[20] = (char)('0' + sig % 10);
            for (int k = 0; k < 16; k++)
                m[50 + k] = "0123456789abcdef"[(regs->rip >> (60 - 4 * k)) & 0xF];
            serial_write_string(m);
            /* who, and where: the file under RIP and the probable callers */
            serial_write_string("  in ");
            serial_write_string(t->proc->exe_path);
            serial_write_string("\r\n  rip: ");
            if (!vma_print_addr(t->proc, regs->rip)) serial_write_string("?");
            serial_write_string("\r\n");
            vma_print_stack(t->proc, regs->rsp);
        }
        sched_schedule();
        while (1) __asm__ volatile("cli; hlt");
    }

    /* never sysret to a non-user RIP (sigaction checks it too) */
    if (act->handler >= SIG_USER_LIMIT || act->restorer >= SIG_USER_LIMIT) {
        signal_kill_process(t->proc, 11);
        sched_schedule();
        while (1) __asm__ volatile("cli; hlt");
    }

    return deliver_to_handler(t, sig, act, regs, sysret, 0);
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
                code = ((r->err_code & 1) || vma_find(t->proc, cr2)) ? 2 : 1;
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
    if (t->sig_mask & (1ULL << sig)) return false;
    SigAct *act = &t->proc->sig_acts[sig];
    if (act->handler <= 1) return false;                             /* default, or ignored: dies */
    if (act->handler >= SIG_USER_LIMIT || act->restorer >= SIG_USER_LIMIT) return false;
    Regs g = { r->r15, r->r14, r->r13, r->r12, r->r11, r->r10, r->r9, r->r8,
               r->rdx, r->rsi, r->rdi, r->rbx, r->rbp, r->rip, r->rflags, r->rsp };
    FaultCtx fc = { r->rcx, r->rax, r->int_no, r->err_code, r->int_no == 14 ? cr2 : 0, addr, code };
    if (!deliver_to_handler(t, sig, act, &g, r->rax, &fc)) return false;   /* no memory for the frame: it dies (the fault would only repeat) */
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
static int deliver_to_handler(Thread *t, int sig, SigAct *act, Regs *regs,
                              uint64_t sysret, const FaultCtx *fc) {
    SignalFrame *kf = (SignalFrame *)kmalloc(sizeof(SignalFrame));
    if (!kf) { restore_suspend_mask(t); return 0; } /* out of memory: drop the signal */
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
    if (!fc && (int64_t)sysret == -4 /* EINTR */ && (act->flags & SA_RESTART_) && restartable(t->last_syscall)) {
        kf->rip -= 2;
        kf->rax = t->last_syscall;
    }
    memcpy(kf->fx, thread_fx_user(t), FPU_AREA_MAX);
    /* the mask the handler returns to: sigsuspend's caller's, not its
       temporary one */
    kf->mask = t->sig_restore_mask ? t->sig_saved_mask : t->sig_mask;
    t->sig_restore_mask = false;
    kf->prev = (SignalFrame *)t->sig_frame;
    t->sig_frame = (void *)kf;
    /* handlers left by a jump (siglongjmp) leave their frames here: past
       any real nesting the oldest go */
    {
        SignalFrame *f = kf;
        for (int n = 0; f && n < 256; n++) f = f->prev;
        if (f) { frames_free(f->prev); f->prev = NULL; }
    }
    /* while it runs: sa_mask, and the signal itself unless SA_NODEFER */
    t->sig_mask |= (act->mask << 1) | ((act->flags & SA_NODEFER_) ? 0 : (1ULL << sig));
    t->sig_mask &= ~SIG_UNBLOCKABLE;
    uint64_t handler = act->handler, restorer = act->restorer, flags = act->flags;
    if (flags & SA_RESETHAND_) { act->handler = 0; act->flags &= ~SA_SIGINFO_; }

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
    (void)flags;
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
        sif[0] = sig;                                   /* si_signo; si_code 0 = SI_USER */
        if (fc) {
            sif[2] = fc->code;                          /* si_code */
            *(uint64_t *)U(si + 16) = fc->addr;   /* si_addr */
        }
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
        if (fc) {
            g[19] = fc->err;                            /* ERR: a page fault's write/exec bits */
            g[20] = fc->trapno;                         /* TRAPNO: Wine tells the exceptions apart by it */
            g[22] = fc->cr2;                            /* CR2 */
        }
        uint64_t *ucq = (uint64_t *)U(uc);
        ucq[37] = kf->mask >> 1;                        /* uc_sigmask (offset 296) */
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
        signal_kill_process(t->proc, 11);
        sched_schedule();
        while (1) __asm__ volatile("cli; hlt");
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

    Thread *t = sched_current();
    SigAct *slot = &t->proc->sig_acts[sig];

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
    if (oldact_ptr) {
        KSigAction o = { slot->handler, slot->flags, slot->restorer, slot->mask };
        if (copy_to_user((void *)oldact_ptr, &o, sizeof(o)) != 0) return (uint64_t)-14;
    }
    /* handler and restorer end up in RIP via sysret: a non-canonical
       address there faults in ring 0 with the user stack already loaded
       (the CVE-2012-0217 shape). 0/1 are SIG_DFL/SIG_IGN. */
    if (act_ptr && ((na.handler > 1 && na.handler >= SIG_USER_LIMIT) ||
                    (na.restorer && na.restorer >= SIG_USER_LIMIT)))
        return (uint64_t)-22; /* -EINVAL */
    if (act_ptr) {
        slot->handler = na.handler;
        slot->flags = na.flags;
        slot->restorer = na.restorer;
        slot->mask = na.mask;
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
    /* BIT-NUMBERING CONVERSION -- real off-by-one class bug caught live:
       userspace sigset_t is ZERO-based (bit S-1 = signal S), while this
       kernel's pending/mask words are ONE-based (1<<sig). musl asking to
       block SIGUSR2(12) sends bit 11; without the shift below the kernel
       blocks SIGSEGV instead and every masked-delivery test fails while
       looking like a scheduler bug. Signals >= 64 have no kernel bit
       (uint64 mask) and are dropped on the floor, documented. */
    /* copy_from_user/copy_to_user: both pointers used to be dereferenced
       raw (arbitrary kernel read/write from user space). */
    uint64_t uset = 0;
    if (set_ptr && copy_from_user(&uset, (const void *)set_ptr, sizeof(uset)) != 0)
        return (uint64_t)-14; /* -EFAULT */
    uint64_t newbits = uset << 1;

    if (oldset_ptr) {
        uint64_t old = t->sig_mask >> 1;
        if (copy_to_user((void *)oldset_ptr, &old, sizeof(old)) != 0) return (uint64_t)-14;
    }
    if (!set_ptr) return 0;

    switch (how) {
        case 0: t->sig_mask |= newbits; break;          /* SIG_BLOCK */
        case 1: t->sig_mask &= ~newbits; break;         /* SIG_UNBLOCK */
        case 2: t->sig_mask = newbits; break;           /* SIG_SETMASK */
        default: return (uint64_t)-22;                   /* -EINVAL */
    }
    /* these two can never be blocked, matching POSIX */
    t->sig_mask &= ~((1ULL << 9) | (1ULL << 19));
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
        signal_kill_process(t->proc, 11 /* as if SIGSEGV */);
        serial_write_string("[signal] rt_sigreturn without frame\r\n");
        sched_schedule();
        while (1) __asm__ volatile("cli; hlt");
    }
    memcpy(regs, &f->r15, 16 * 8);
    t->sig_frame = f->prev;
    t->sig_mask = f->mask & ~SIG_UNBLOCKABLE;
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
            signal_kill_process(t->proc, 11);
            serial_write_string("[signal] rt_sigreturn: bad ucontext\r\n");
            sched_schedule();
            while (1) __asm__ volatile("cli; hlt");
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
        t->sig_mask = (umask << 1) & ~SIG_UNBLOCKABLE;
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
            uint32_t mask = *(uint32_t *)(f->fx + 28);
            if (!mask) mask = 0xFFBF;
            uint32_t mxcsr = *(uint32_t *)(ufx + 24) & mask;
            memcpy(f->fx, ufx, 512);
            *(uint32_t *)(f->fx + 24) = mxcsr;
            *(uint32_t *)(f->fx + 28) = mask;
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
    return rax;
}

void signal_raise_current(int sig) {
    if (sig <= 0 || sig >= 65) return;
    Thread *t = sched_current();
    if (signal_dropped(t, sig)) return;
    __atomic_or_fetch(&t->sig_pending, 1ULL << sig, __ATOMIC_SEQ_CST);
}

void signal_raise_to(Thread *t, int sig) {
    if (!t || sig <= 0 || sig >= 65 || t->state == THREAD_STATE_TERMINATED || signal_dropped(t, sig)) return;
    /* a full barrier: the state is looked at next, and a thread going to
       sleep outside the big lock looks at sig_pending (kernel/sched.c
       sched_sleep_ms_intr()) */
    __atomic_or_fetch(&t->sig_pending, 1ULL << sig, __ATOMIC_SEQ_CST);
    /* asleep (nanosleep, a futex, a read): the signal ends the wait now */
    if (signal_wants_wake(t, sig)) sched_unblock(t, -4 /* EINTR */);
}

/* false: no such thread (or not in tgid, when given). sig 0 only asks. */
bool signal_raise_thread(uint64_t tid, uint64_t tgid, int sig) {
    if (sig < 0 || sig >= 65 || tid == 0) return false;
    extern Thread *sched_get_thread_list(void);
    bool found = false;
    uint64_t f = tasks_lock();
    Thread *start = sched_get_thread_list(), *t = start;
    if (t) do {
        if (t->id == tid && t->proc && t->proc->pid != 0) {
            found = (!tgid || t->proc->pid == tgid) && t->state != THREAD_STATE_TERMINATED;
            if (found) signal_raise_to(t, sig);
            break;
        }
        t = t->next;
    } while (t != start);
    tasks_unlock(f);
    return found;
}
