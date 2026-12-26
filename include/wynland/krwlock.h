/*
 * WynlandOS - Sleeping reader/writer locks
 * ========================================
 * Many threads may hold one shared, or one of them exclusively. As with
 * KMutex (include/wynland/kmutex.h) a waiter sleeps, giving the big kernel
 * lock back, after a short look awake; and a holder may take it again:
 *   shared in shared, shared in exclusive, exclusive in exclusive.
 * Exclusive in shared cannot be had without letting go in between: it is
 * done so (what was looked up before is to be looked up again) and said on
 * the log, as a mistake of the caller's.
 * Turns: a waiting writer keeps new readers out; when it is done, the
 * readers that waited go before the next writer. Nobody waits for ever.
 * Before the scheduler runs (no current thread) it is a no-op.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/spinlock.h>
#include <wynland/waitqueue.h>

struct Thread;

typedef struct KRwLock {
    Spinlock lock;
    struct Thread *owner;       /* exclusively */
    uint32_t depth;             /* ... so many times */
    uint32_t readers;           /* threads that hold it shared */
    uint32_t rwait, wwait;      /* threads that want it */
    uint32_t rsleep, wsleep;    /* those of them asleep */
    uint32_t pass;              /* waiting readers that go before the next writer */
    struct Thread *heir;        /* a writer that waited 2 ms: no other goes before it */
    WaitQueue rq, wq;
    const char *name;
} KRwLock;

#define KRWLOCK_INIT(n) { .lock = SPINLOCK_INIT("krwlock"), .name = (n) }

/* what a thread holds shared (Thread.rw_held) */
typedef struct RwHeld { KRwLock *l; uint16_t n; bool up; } RwHeld;
#define RW_HELD 4

void krw_lock_shared(KRwLock *l);
void krw_unlock_shared(KRwLock *l);
void krw_lock(KRwLock *l);
void krw_unlock(KRwLock *l);
bool krw_shared(const KRwLock *l);   /* held by the current thread, shared and no more */
