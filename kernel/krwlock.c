/*
 * WynlandOS - Sleeping reader/writer locks (include/wynland/krwlock.h)
 */
#include <wynland/krwlock.h>
#include <wynland/sched.h>
#include <wynland/lockdep.h>
#include <wynland/smp.h>

extern uint64_t timer_get_ms(void);
extern void stuck_rwlock(KRwLock *l, Thread *waiter);   /* kernel/stallwatch.c */
extern void serial_write_string(const char *);

static RwHeld *held(Thread *me, const KRwLock *l)
{
    for (int i = 0; i < RW_HELD; i++) if (me->rw_held[i].l == l) return &me->rw_held[i];
    return NULL;
}

static bool reader_may(const KRwLock *l, bool waited) { return !l->owner && (!l->wwait || (waited && l->pass)); }
static bool writer_may(const KRwLock *l, const Thread *me) { return !l->owner && !l->readers && !l->pass && (!l->heir || l->heir == me); }

/* Wait until it may be had; l->lock is held on entry and on return. */
static void wait_for(KRwLock *l, Thread *me, bool excl, uint64_t *f)
{
    uint32_t *want = excl ? &l->wwait : &l->rwait, *asleep = excl ? &l->wsleep : &l->rsleep;
    WaitQueue *q = excl ? &l->wq : &l->rq;
    const uint64_t t0 = sched_clock_ns(), ms0 = timer_get_ms();
    /* (not awake with the big lock: whoever has this one may want it) */
    const bool awake = g_cpu_count > 1 && g_bkl_owner != (int32_t)this_cpu()->id;
    bool told = false;
    (*want)++;
    while (!(excl ? writer_may(l, me) : reader_may(l, true))) {
        if (excl && !l->heir && sched_clock_ns() - t0 > 2000000) l->heir = me;
        if (sched_dying()) {            /* (not parked: it needs the lock to finish) */
            spin_unlock_irqrestore(&l->lock, *f);
            sched_yield();
            *f = spin_lock_irqsave(&l->lock);
            continue;
        }
        if (awake && sched_clock_ns() - t0 < 50000) {
            spin_unlock_irqrestore(&l->lock, *f);
            for (int i = 0; i < 32; i++) __asm__ volatile("pause");
            smp_tlb_poll();             /* (interrupts are off: a holder may wait for this core's answer) */
            *f = spin_lock_irqsave(&l->lock);
            continue;
        }
        (*asleep)++;
        waitqueue_wait_locked_nointr(q, timer_get_ms() + 3000, &l->lock);
        if (!told && timer_get_ms() - ms0 >= 3000) { told = true; stuck_rwlock(l, me); }
        spin_lock(&l->lock);
        (*asleep)--;
    }
    (*want)--;
    if (l->heir == me) l->heir = NULL;
    if (!excl && l->pass) l->pass--;
    if (l->pass > l->rwait) l->pass = l->rwait;
    me->mtx_wait_ns += sched_clock_ns() - t0;
    me->mtx_wait_name = l->name;
}

/* l->lock held: who goes next is woken once it is let go */
enum { WAKE_NONE, WAKE_READERS, WAKE_WRITER };
static int next_one(const KRwLock *l)
{
    if (l->owner) return WAKE_NONE;
    if (l->rsleep && (l->pass || !l->wwait)) return WAKE_READERS;
    if (l->wsleep && writer_may(l, l->heir)) return WAKE_WRITER;
    return WAKE_NONE;
}
static void wake(KRwLock *l, int who)
{
    if (who == WAKE_READERS) waitqueue_wake_all(&l->rq);
    else if (who == WAKE_WRITER) waitqueue_wake_one(&l->wq, __atomic_load_n(&l->heir, __ATOMIC_RELAXED));
}

void krw_lock_shared(KRwLock *l)
{
    Thread *me = sched_current();
    if (!me) return;
    if (l->owner == me) { l->depth++; return; }
    RwHeld *h = held(me, l);
    if (h) { h->n++; return; }
    if (__builtin_expect(g_lockdep, 0)) {
        lockdep_sleep(NULL);
        lockdep_take(l->name, false, false, __builtin_return_address(0));
    }
    h = held(me, NULL);
    if (!h) {                           /* (more kinds of them nested than there are) */
        serial_write_string("KRWLOCK: too many held at once\r\n");
        __asm__ volatile("ud2");
    }
    uint64_t f = spin_lock_irqsave(&l->lock);
    if (!reader_may(l, false)) wait_for(l, me, false, &f);
    l->readers++;
    int who = next_one(l);              /* (the last to pass, others asleep) */
    spin_unlock_irqrestore(&l->lock, f);
    *h = (RwHeld){ l, 1, false };
    wake(l, who);
}

void krw_unlock_shared(KRwLock *l)
{
    Thread *me = sched_current();
    if (!me) return;
    if (l->owner == me) { krw_unlock(l); return; }
    RwHeld *h = held(me, l);
    if (!h) { serial_write_string("KRWLOCK: let go by a thread that does not hold it\r\n"); return; }
    if (--h->n) return;
    h->l = NULL;
    if (__builtin_expect(g_lockdep, 0)) lockdep_drop(l->name, false);
    uint64_t f = spin_lock_irqsave(&l->lock);
    l->readers--;
    int who = next_one(l);
    spin_unlock_irqrestore(&l->lock, f);
    wake(l, who);
}

void krw_lock(KRwLock *l)
{
    Thread *me = sched_current();
    if (!me) return;
    if (l->owner == me) { l->depth++; return; }
    RwHeld *h = held(me, l);
    if (h) {
        static uint32_t said;
        if (said++ < 8) {
            extern void uint_to_hex(uint64_t v, char *b);
            char b[24];
            serial_write_string("KRWLOCK: wanted exclusively by a reader of it: ");
            serial_write_string(l->name);
            serial_write_string(" from ");
            uint_to_hex((uint64_t)(uintptr_t)__builtin_return_address(0), b);
            serial_write_string(b);
            serial_write_string("\r\n");
        }
        h->up = true;
    } else if (__builtin_expect(g_lockdep, 0)) {
        lockdep_sleep(NULL);
        lockdep_take(l->name, false, false, __builtin_return_address(0));
    }
    uint64_t f = spin_lock_irqsave(&l->lock);
    if (h) {
        l->readers--;
        int who = next_one(l);
        if (who != WAKE_NONE) {
            spin_unlock_irqrestore(&l->lock, f);
            wake(l, who);
            f = spin_lock_irqsave(&l->lock);
        }
    }
    if (l->wwait || !writer_may(l, me)) wait_for(l, me, true, &f);
    l->owner = me;
    l->depth = 1;
    spin_unlock_irqrestore(&l->lock, f);
}

void krw_unlock(KRwLock *l)
{
    Thread *me = sched_current();
    if (!me) return;
    if (l->owner != me) { serial_write_string("KRWLOCK: let go by a thread that does not own it\r\n"); return; }
    if (--l->depth) return;
    RwHeld *h = held(me, l);
    if (!h && __builtin_expect(g_lockdep, 0)) lockdep_drop(l->name, false);
    uint64_t f = spin_lock_irqsave(&l->lock);
    l->owner = NULL;
    if (h) { h->up = false; l->readers++; }   /* it was a reader before */
    l->pass = l->rwait;
    int who = next_one(l);
    spin_unlock_irqrestore(&l->lock, f);
    wake(l, who);
}

bool krw_shared(const KRwLock *l)
{
    Thread *me = sched_current();
    return me && l->owner != me && held(me, l);
}
