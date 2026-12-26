/*
 * WynlandOS - Sleeping, recursive kernel mutexes
 * ==============================================
 * For a lock held across sleeps and long waits (the filesystem across a
 * disk command): a thread that finds it taken sleeps on its wait queue --
 * giving the big kernel lock back meanwhile, like any sleep -- instead of
 * spinning. The holder may take it again (depth counts); the last unlock
 * wakes one waiter. A free mutex goes to whoever comes first, which is
 * fast; but once somebody has waited 2 ms, nobody else gets it next (a
 * thread could wait for seconds beside others taking it in turns). Before the scheduler runs (no current thread) it is a
 * no-op: boot is single-threaded.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/spinlock.h>
#include <wynland/waitqueue.h>

struct Thread;

typedef struct KMutex {
    Spinlock lock;           /* owner/depth and the wait queue's sleep */
    struct Thread *owner;
    uint32_t depth;
    uint32_t waiters;        /* asleep on wq, or about to be */
    struct Thread *heir;     /* waited too long: the next owner is this one */
    WaitQueue wq;
    const char *name;
    uint32_t spinners;       /* waiting awake (kernel/kmutex.c spin_for()) */
    uint64_t woke_ns;        /* when a sleeper was last woken beside them */
} KMutex;

#define KMUTEX_INIT(n) { SPINLOCK_INIT("kmutex"), 0, 0, 0, 0, { 0 }, (n), 0, 0 }

void kmutex_lock(KMutex *m);
void kmutex_unlock(KMutex *m);
/* __attribute__((cleanup(kmutex_unlock_at))) KMutex *x: let go at the scope's end */
static inline void kmutex_unlock_at(KMutex **m) { kmutex_unlock(*m); }
bool kmutex_held(const KMutex *m);   /* by the current thread */
bool kmutex_trylock(KMutex *m);      /* taken (or ours already) now, or false: never sleeps */
void kmutex_init(KMutex *m, const char *name);
