/*
 * WynlandOS - real POSIX-style signals (kernel/signal.c)
 *
 * A signal waits in a set: the process's (kill(), SIGCHLD, the terminal, an
 * alarm; any thread that does not block it takes it) or one thread's
 * (tgkill(), a fault). It is delivered on the way back to user mode, from
 * a system call or an interrupt: the saved context is patched so that the
 * thread lands in the handler, whose RET goes to sa_restorer, and
 * rt_sigreturn restores the interrupted context from a KERNEL-SIDE copy of
 * the frame.
 *
 * All of it is under Process.siglock, none of it under the big kernel lock
 * but a process's end. Stop signals are ignored: nothing is ever stopped.
 */
#pragma once

#include <wynland/types.h>

/* signal sets: bit N-1 is signal N, as in a program's sigset_t */
#define SIGBIT(sig) (1ULL << ((sig) - 1))

/* what comes with a signal: global pid and uid of the sender */
typedef struct SigInfoK {
    int32_t  code, status;
    uint32_t pid, uid;
    uint64_t value;
} SigInfoK;

/* a real-time signal (32..64) waiting: each one sent arrives */
typedef struct SigQ {
    struct SigQ *next;
    int      sig;
    SigInfoK info;
} SigQ;

typedef struct SigPend {
    uint64_t set;
    SigQ    *rt;
    SigInfoK std[32];
} SigPend;

struct Process;
struct Thread;
struct SigAct;

void signal_init(void);

/* ---- sending ---- */
/* to a process: 0, -EAGAIN (too many queued). The caller checked its right. */
int  signal_send(struct Process *p, int sig, const SigInfoK *i);
/* the same with tasks_lock() held (include/wynland/process.h); i NULL: from the kernel */
void signal_send_locked(struct Process *p, int sig, const SigInfoK *i);
/* to the thread with (global) id tid, in process tgid unless 0; sig 0 only
   asks. 0, -ESRCH, -EPERM, -EAGAIN */
int  signal_send_thread(uint64_t tid, uint64_t tgid, int sig, const SigInfoK *i);
void signal_raise_current(int sig);          /* SIGPIPE and co., to the caller itself */
void signal_raise_sigsys(void);              /* a seccomp filter's trap */
/* Kill a whole process with sig: its wait status says so, its threads get
   SIGKILL. The caller, if it is one of them, schedules away afterwards.
   In the big kernel lock. */
void signal_kill_process(struct Process *p, int sig);

/* ---- the calling thread's ---- */
/* one is waiting that will run a handler or kill: a blocking call ends */
bool signal_actionable(struct Thread *t);
void signal_set_mask(uint64_t mask);
uint64_t signal_pending(uint64_t set);       /* of set, waiting (blocked ones too) */
int  signal_take(uint64_t set, SigInfoK *out);       /* one of them, 0: none */
int  signal_timedwait(uint64_t set, SigInfoK *out, bool once, uint64_t until_ms);
void signal_fill_info(int32_t si[32], int sig, const SigInfoK *i);   /* siginfo_t */
extern bool g_signalfd_used;

/* the system calls' way out (syscall_entry.asm): what RAX gets */
uint64_t signal_deliver_check(void *regs, uint64_t sysret);

/* SYS_rt_sigaction(13): act_ptr/oldact_ptr are kernel_sigaction
   {handler,flags,restorer,mask}; sigsetsize must be 8. */
uint64_t signal_do_sigaction(int sig, uint64_t act_ptr, uint64_t oldact_ptr);
/* SYS_rt_sigprocmask(14): how = {0 BLOCK, 1 UNBLOCK, 2 SET}. */
uint64_t signal_do_procmask(int how, uint64_t set_ptr, uint64_t oldset_ptr);
/* SYS_rt_sigreturn(15): restores the interrupted context from the thread's
   kernel-side frame copy; returns the saved user RAX. */
uint64_t signal_rt_return(void *regs);

/* ---- a process's and a thread's life ---- */
/* execve(): handlers back to default, pending handler frames dropped */
void signal_exec_reset(struct Thread *t, struct Process *p);
void signal_inherit(struct Thread *child, bool new_process);   /* fork(), clone() */
void signal_copy_acts(struct Process *child, struct Process *parent);
void signal_detach(struct Process *p, struct SigAct *empty);
void signal_thread_gone(struct Process *p);  /* a thread ended: what it was to take goes to another */
void signal_thread_free(struct Thread *t);
