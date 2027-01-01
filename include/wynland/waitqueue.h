/*
 * WynlandOS - Generic wait queue
 * ============================================================
 * Phase 22d: real blocking I/O. Same push/self-unlink pattern as
 * kernel/futex.c's per-(pml4,uaddr) WaitQueue, but keyed by pointer
 * identity instead of a userspace address -- meant to be embedded
 * directly in a KPipe/Pty/TCP-connection/UDP-socket struct rather than
 * looked up in a global table, since those objects already have a
 * stable kernel-side identity of their own.
 */
#pragma once

#include <wynland/types.h>

struct Thread; /* include/wynland/sched.h -- forward-declared */

typedef struct WaitQueue {
    struct Thread *head; /* intrusive FIFO via Thread.wq_next */
    volatile uint64_t wakes; /* waitqueue_wake_all() of this one so far */
} WaitQueue;

/* Blocks the calling thread on `q` until woken by waitqueue_wake_all(q) or
   until `deadline` (absolute timer ticks, SCHED_NO_DEADLINE to wait
   forever). Returns the wake result: 0 on a real wake, -ETIMEDOUT (-110)
   on timeout. Callers must re-check their own condition after this
   returns -- multiple waiters can be woken for one event, and a timeout
   race can also return 0 spuriously close to the deadline (same contract
   sched_block() already documents). */
int64_t waitqueue_wait(WaitQueue *q, uint64_t deadline);
/* Same, with the deadline on the 1 kHz timer_get_ms() clock. */
int64_t waitqueue_wait_ms(WaitQueue *q, uint64_t deadline_ms);

/* Every waitqueue_wake_all() anywhere counts one up. A waiter that reads
   it before looking at its condition (poll() over many fds) passes it to
   waitqueue_wait_ms_seq(), which does not sleep if a wake-up came in
   between -- a waker on another core is not missed. */
uint64_t waitqueue_seq(void);
int64_t waitqueue_wait_ms_seq(WaitQueue *q, uint64_t deadline_ms, uint64_t seq);
/* The same for one queue alone, with its own count (waitqueue_wakes() read
   before looking): the rest of the machine's wake-ups do not matter. */
uint64_t waitqueue_wakes(const WaitQueue *q);
int64_t waitqueue_wait_ms_wakes(WaitQueue *q, uint64_t deadline_ms, uint64_t wakes);

/* For a condition under a spinlock of the caller's (a pipe's): called with
   `held` locked, which is let go once the thread is on `q` (and taken
   again by nobody: the caller locks anew after). A waker that changes the
   condition under `held` and then calls waitqueue_wake_all() is never
   missed. */
struct Spinlock;
int64_t waitqueue_wait_locked(WaitQueue *q, uint64_t deadline_ms, struct Spinlock *held);
/* All of these end with -EINTR, or do not sleep at all, when a signal waits
   that the thread will act on: the caller looks at signal_actionable().
   These two are for waits that must go on whatever comes. */
int64_t waitqueue_wait_locked_nointr(WaitQueue *q, uint64_t deadline_ms, struct Spinlock *held);
int64_t waitqueue_wait_ms_nointr(WaitQueue *q, uint64_t deadline_ms, uint64_t seq, bool has_seq);

/* Waiting for several of them at once: poll(), epoll_wait(). All such waits
   used to share one queue that every wake-up anywhere woke: each byte into
   a pipe had every program of the desktop look at its files.
     pollset_begin()   before looking at the files
     pollset_add()     for each queue whose wake-up is to end the wait
     pollset_wait()    asleep until one is woken (not at all if one was
                       since pollset_begin()), the deadline or a signal
     pollset_end()     when the call is done */
#define POLL_BUCKETS 256u
#define POLL_OWN 40u
typedef struct PollNode { struct PollNode *next; WaitQueue *wq; struct Thread *t; } PollNode;
typedef struct PollSet {
    PollNode *nodes, *heap;
    uint32_t n, cap;
    bool blind;                      /* no memory for all of them: look again soon */
    uint32_t seq[POLL_BUCKETS];
    PollNode own[POLL_OWN];
} PollSet;
void pollset_init(PollSet *s);
void pollset_begin(PollSet *s);
void pollset_add(PollSet *s, WaitQueue *q);
int64_t pollset_wait(PollSet *s, uint64_t deadline_ms);
void pollset_end(PollSet *s);
void pollset_forget(struct Thread *t);     /* a thread killed in pollset_wait() */
void waitqueue_wake_pollers(void);         /* all that are in pollset_wait() */

/* The lists' lock (the reaper unlinks a killed thread under it) */
uint64_t waitqueue_lock_irqsave(void);
void waitqueue_unlock_irqrestore(uint64_t flags);

/* Wakes every thread currently parked on `q`. Safe to call from a normal
   thread (producer just wrote/read something) or from interrupt context
   (net_poll() driven off the timer tick, Phase 22d) -- it only flips
   already-BLOCKED threads to READY, the woken threads unlink themselves
   from `q` the next time they run (see waitqueue_wait()). */
void waitqueue_wake_all(WaitQueue *q);
/* One sleeper: `who` if it is on q, or (NULL) the first. For locks only:
   poll() does not hear of it. */
void waitqueue_wake_one(WaitQueue *q, struct Thread *who);
