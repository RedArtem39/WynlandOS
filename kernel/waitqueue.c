/*
 * WynlandOS - Generic wait queue implementation
 *
 * Every queue's list is under g_wq_lock (one lock for all of them: the
 * lists are short and touched briefly). A waiter is on its queue and
 * BLOCKED before the lock goes (sched_block_unlock_ex()), so a waker that
 * takes the lock after the waiter's last look at its condition finds it.
 * Lock order: an object's own lock (a pipe's) -> g_wq_lock -> the
 * scheduler's.
 */
#include <wynland/waitqueue.h>
#include <wynland/sched.h>
#include <wynland/spinlock.h>
#include <wynland/smp.h>

static Spinlock g_wq_lock = SPINLOCK_INIT("waitqueue");
static volatile uint64_t g_wake_seq;
static PollNode *g_poll[POLL_BUCKETS];                /* who sleeps for which queues (g_wq_lock) */
static volatile uint32_t g_poll_seq[POLL_BUCKETS];    /* their wake-ups so far */

static inline uint32_t bucket(const WaitQueue *q)
{
    const uint64_t h = ((uint64_t)(uintptr_t)q >> 3) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 56);
}

uint64_t waitqueue_lock_irqsave(void) { return spin_lock_irqsave(&g_wq_lock); }
void waitqueue_unlock_irqrestore(uint64_t f) { spin_unlock_irqrestore(&g_wq_lock, f); }

uint64_t waitqueue_seq(void)
{
    return __atomic_load_n(&g_wake_seq, __ATOMIC_SEQ_CST);
}

uint64_t waitqueue_wakes(const WaitQueue *q)
{
    return __atomic_load_n(&q->wakes, __ATOMIC_SEQ_CST);
}

/* Not asleep: the caller looks again at once -- and again, for as long as
   others keep waking somebody (a build's programs starting and ending). In
   a system call, with interrupts off: the boot core's clock stood for up to
   0.8 s. A moment for the interrupts, and the core to who waits for it. */
static void look_again(uint64_t f)
{
    __asm__ volatile("sti; nop; cli" ::: "memory");
    if (this_cpu()->resched) { this_cpu()->resched = false; sched_schedule(); }
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

static void queue_push(WaitQueue *q, Thread *t) {
    t->wq_next = NULL;
    t->wq_head = &q->head;
    if (!q->head) {
        q->head = t;
        return;
    }
    Thread *tail = q->head;
    while (tail->wq_next) tail = tail->wq_next;
    tail->wq_next = t;
}

/* Mirrors futex.c's self_unlink(): the waiter removes itself from the
   queue after resuming, regardless of whether it got here via a real
   wake or a timeout -- covers both without the scheduler needing to know
   queue internals. g_wq_lock held. */
static void self_unlink(WaitQueue *q, Thread *t) {
    Thread **pp = &q->head;
    while (*pp) {
        if (*pp == t) {
            *pp = t->wq_next;
            t->wq_next = NULL;
            t->wq_head = NULL;
            return;
        }
        pp = &(*pp)->wq_next;
    }
}

/* held: a lock of the caller's to let go once parked (NULL: none). seq:
   don't sleep at all if a wake-up happened since the caller read
   waitqueue_seq() (has_seq) -- or, own, the queue's waitqueue_wakes(). */
static int64_t wait_common(WaitQueue *q, uint64_t deadline, uint64_t deadline_ms,
                           Spinlock *held, bool has_seq, uint64_t seq, bool intr, bool own)
{
    Thread *t = sched_current();
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    spin_lock(&g_wq_lock);
    if (held) spin_unlock(held);
    if (has_seq && __atomic_load_n(own ? &q->wakes : &g_wake_seq, __ATOMIC_SEQ_CST) != seq) {
        spin_unlock(&g_wq_lock);
        look_again(f);
        return 0;   /* something changed meanwhile: the caller looks again */
    }
    queue_push(q, t);
    int64_t result = sched_block_unlock_ex((void *)q, deadline, deadline_ms, &g_wq_lock, intr);
    spin_lock(&g_wq_lock);
    self_unlink(q, t);
    spin_unlock(&g_wq_lock);
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
    return result;
}

int64_t waitqueue_wait(WaitQueue *q, uint64_t deadline) {
    return wait_common(q, deadline, SCHED_NO_DEADLINE, NULL, false, 0, true, false);
}

int64_t waitqueue_wait_ms(WaitQueue *q, uint64_t deadline_ms) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, NULL, false, 0, true, false);
}

int64_t waitqueue_wait_ms_seq(WaitQueue *q, uint64_t deadline_ms, uint64_t seq) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, NULL, true, seq, true, false);
}

int64_t waitqueue_wait_ms_wakes(WaitQueue *q, uint64_t deadline_ms, uint64_t wakes) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, NULL, true, wakes, true, true);
}

int64_t waitqueue_wait_locked(WaitQueue *q, uint64_t deadline_ms, Spinlock *held) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, held, false, 0, true, false);
}

int64_t waitqueue_wait_locked_nointr(WaitQueue *q, uint64_t deadline_ms, Spinlock *held) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, held, false, 0, false, false);
}

int64_t waitqueue_wait_ms_nointr(WaitQueue *q, uint64_t deadline_ms, uint64_t seq, bool has_seq) {
    return wait_common(q, SCHED_NO_DEADLINE, deadline_ms, NULL, has_seq, seq, false, false);
}

void waitqueue_wake_one(WaitQueue *q, Thread *who) {
    uint64_t f = spin_lock_irqsave(&g_wq_lock);
    for (Thread *t = q->head; t; t = t->wq_next) {
        if ((who && t != who) || t->state != THREAD_STATE_BLOCKED || t->wq != (void *)q) continue;
        sched_unblock(t, 0);
        break;
    }
    spin_unlock_irqrestore(&g_wq_lock, f);
}

void waitqueue_wake_all(WaitQueue *q) {
    uint64_t f = spin_lock_irqsave(&g_wq_lock);
    __atomic_add_fetch(&g_wake_seq, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&q->wakes, 1, __ATOMIC_SEQ_CST);
    Thread *t = q->head;
    while (t) {
        Thread *next = t->wq_next;
        if (t->state == THREAD_STATE_BLOCKED && t->wq == (void *)q) {
            sched_unblock(t, 0);
        }
        t = next;
    }
    const uint32_t b = bucket(q);
    g_poll_seq[b]++;
    for (PollNode *n = g_poll[b]; n; n = n->next)
        if (n->wq == q && n->t->state == THREAD_STATE_BLOCKED && n->t->wq == n->t->poll_set) sched_unblock(n->t, 0);
    spin_unlock_irqrestore(&g_wq_lock, f);
}

/* ---- several queues at once ---- */

extern void *kmalloc(size_t n);
extern void kfree(void *p);

void pollset_init(PollSet *s)
{
    s->nodes = s->own;
    s->heap = NULL;
    s->n = 0;
    s->cap = POLL_OWN;
    s->blind = false;
}

void pollset_begin(PollSet *s)
{
    s->n = 0;
    s->blind = false;
    for (uint32_t i = 0; i < POLL_BUCKETS; i++) s->seq[i] = g_poll_seq[i];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void pollset_add(PollSet *s, WaitQueue *q)
{
    if (!q) { s->blind = true; return; }
    for (uint32_t i = s->n; i-- > 0 && s->n - i <= 8;) if (s->nodes[i].wq == q) return;
    if (s->n == s->cap) {
        PollNode *m = kmalloc(2 * s->cap * sizeof *m);
        if (!m) { s->blind = true; return; }
        for (uint32_t i = 0; i < s->n; i++) m[i] = s->nodes[i];
        if (s->heap) kfree(s->heap);
        s->nodes = s->heap = m;
        s->cap *= 2;
    }
    s->nodes[s->n++].wq = q;
}

static void unlink_all(PollSet *s)                   /* (g_wq_lock) */
{
    for (uint32_t i = 0; i < s->n; i++) {
        PollNode *n = &s->nodes[i];
        for (PollNode **pp = &g_poll[bucket(n->wq)]; *pp; pp = &(*pp)->next)
            if (*pp == n) { *pp = n->next; break; }
    }
}

int64_t pollset_wait(PollSet *s, uint64_t deadline_ms)
{
    Thread *t = sched_current();
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    spin_lock(&g_wq_lock);
    for (uint32_t i = 0; i < s->n; i++) {
        const uint32_t b = bucket(s->nodes[i].wq);
        if (g_poll_seq[b] != s->seq[b]) {            /* woken since the caller began to look */
            spin_unlock(&g_wq_lock);
            look_again(f);
            return 0;
        }
    }
    for (uint32_t i = 0; i < s->n; i++) {
        PollNode *n = &s->nodes[i];
        PollNode **at = &g_poll[bucket(n->wq)];
        n->t = t;
        n->next = *at;
        *at = n;
    }
    t->poll_set = s;
    const int64_t r = sched_block_unlock_ex(s, SCHED_NO_DEADLINE, deadline_ms, &g_wq_lock, true);
    spin_lock(&g_wq_lock);
    unlink_all(s);
    t->poll_set = NULL;
    spin_unlock(&g_wq_lock);
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
    return r;
}

void pollset_end(PollSet *s)
{
    if (s->heap) kfree(s->heap);
    s->heap = NULL;
}

void pollset_forget(Thread *t)
{
    uint64_t f = spin_lock_irqsave(&g_wq_lock);
    PollSet *s = t->poll_set;
    if (s) unlink_all(s);
    t->poll_set = NULL;
    spin_unlock_irqrestore(&g_wq_lock, f);
    if (s) pollset_end(s);
}

void waitqueue_wake_pollers(void)
{
    uint64_t f = spin_lock_irqsave(&g_wq_lock);
    for (uint32_t b = 0; b < POLL_BUCKETS; b++) {
        g_poll_seq[b]++;
        for (PollNode *n = g_poll[b]; n; n = n->next)
            if (n->t->state == THREAD_STATE_BLOCKED && n->t->wq == n->t->poll_set) sched_unblock(n->t, 0);
    }
    spin_unlock_irqrestore(&g_wq_lock, f);
}
