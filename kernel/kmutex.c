/*
 * WynlandOS - Sleeping, recursive kernel mutexes (include/wynland/kmutex.h)
 */
#include <wynland/kmutex.h>
#include <wynland/sched.h>
#include <wynland/lockdep.h>
#include <wynland/smp.h>

extern uint64_t timer_get_ms(void);
extern void stuck_mutex(KMutex *m, Thread *waiter);   /* kernel/stallwatch.c */

/* until it is free, as long as its owner runs on another core; 50 us at most */
static void spin_for(KMutex *m)
{
    const uint64_t t0 = sched_clock_ns();
    for (;;) {
        for (int i = 0; i < 32; i++) {
            if (!__atomic_load_n(&m->owner, __ATOMIC_RELAXED)) return;
            __asm__ volatile("pause");
        }
        const struct Thread *o = __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
        bool runs = !o;
        for (uint32_t c = 0; c < g_cpu_count && !runs; c++) runs = g_cpus[c].current == o;
        if (!runs || m->heir || sched_clock_ns() - t0 > 50000) return;
    }
}

void kmutex_lock(KMutex *m)
{
    Thread *me = sched_current();
    if (!me) return;
    if (__builtin_expect(g_lockdep, 0) && m->owner != me) {
        lockdep_sleep(NULL);
        lockdep_take(m->name, false, false, __builtin_return_address(0));
    }
    uint64_t f = spin_lock_irqsave(&m->lock);
    if (m->owner == me) {
        m->depth++;
        spin_unlock_irqrestore(&m->lock, f);
        return;
    }
    #define NOT_MINE(m) ((m)->owner || ((m)->heir && (m)->heir != me))
    /* most are held for microseconds: going to sleep and being woken costs
       more than that. Not with the big lock (its owner may want it). */
    if (NOT_MINE(m) && !m->heir && g_cpu_count > 1 && g_bkl_owner != (int32_t)this_cpu()->id && !sched_dying()) {
        spin_unlock_irqrestore(&m->lock, f);
        spin_for(m);
        f = spin_lock_irqsave(&m->lock);
    }
    bool wait = NOT_MINE(m);
    uint64_t t0 = wait ? timer_get_ms() : 0, w0 = wait ? sched_clock_ns() : 0;
    bool told = false;
    while (NOT_MINE(m)) {
        if (!m->heir && sched_clock_ns() - w0 > 2000000) m->heir = me;
        /* parked before the lock goes (no lost wake-up); a dying thread
           is not parked at all -- it still needs the mutex to finish
           (its files close through it), so it waits by yielding */
        if (sched_dying()) {
            spin_unlock_irqrestore(&m->lock, f);
            sched_yield();
            f = spin_lock_irqsave(&m->lock);
            continue;
        }
        /* long waited for: who holds it, and where both stand, on the log
           (and so on the boot stick) -- a deadlock names itself */
        me->want_mtx = m;
        m->waiters++;
        waitqueue_wait_locked_nointr(&m->wq, timer_get_ms() + 3000, &m->lock);
        me->want_mtx = NULL;
        if (!told && timer_get_ms() - t0 >= 3000) { told = true; stuck_mutex(m, me); }
        spin_lock(&m->lock);
        m->waiters--;
    }
    if (m->heir == me) m->heir = NULL;
    m->owner = me;
    m->depth = 1;
    if (w0) { me->mtx_wait_ns += sched_clock_ns() - w0; me->mtx_wait_name = m->name; }
    spin_unlock_irqrestore(&m->lock, f);
}

void kmutex_unlock(KMutex *m)
{
    Thread *me = sched_current();
    if (!me) return;
    uint64_t f = spin_lock_irqsave(&m->lock);
    if (m->owner != me) {
        spin_unlock_irqrestore(&m->lock, f);
        extern void serial_write_string(const char *);
        serial_write_string("KMUTEX: unlocked by a thread that does not hold it: ");
        serial_write_string(m->name ? m->name : "?");
        serial_write_string("\r\n");
        return;
    }
    bool last = --m->depth == 0;
    if (last) m->owner = NULL;
    bool wake = last && m->waiters;
    Thread *heir = m->heir;
    if (last && __builtin_expect(g_lockdep, 0)) lockdep_drop(m->name, false);
    spin_unlock_irqrestore(&m->lock, f);
    if (wake) waitqueue_wake_one(&m->wq, heir);
}

bool kmutex_trylock(KMutex *m)
{
    Thread *me = sched_current();
    if (!me) return true;
    uint64_t f = spin_lock_irqsave(&m->lock);
    bool ok = true, first = !m->owner && !m->heir;
    if (m->owner == me) m->depth++;
    else if (first) { m->owner = me; m->depth = 1; }
    else ok = false;
    spin_unlock_irqrestore(&m->lock, f);
    if (ok && first && __builtin_expect(g_lockdep, 0)) lockdep_take(m->name, false, true, __builtin_return_address(0));
    return ok;
}

void kmutex_init(KMutex *m, const char *name)
{
    KMutex z = KMUTEX_INIT(0);
    *m = z;
    m->name = name;
}

bool kmutex_held(const KMutex *m)
{
    Thread *me = sched_current();
    return me && m->owner == me;
}
