/*
 * WynlandOS - nvidia.ko: the core's threads: work queues, its timers
 */
#include "canopy.h"
#include <wynland/process.h>

bool nv_thread(void (*fn)(void *), void *arg) { return thread_create_ex(fn, arg, process_kernel()) != NULL; }

/* ---- work queues -------------------------------------------------------- */

static void queue_main(void *arg)
{
    struct os_work_queue *q = arg;
    for (;;) {
        uint64_t f = spin_lock_irqsave(&q->lock);
        while (!q->head) {
            waitqueue_wait_locked_nointr(&q->wq, SCHED_NO_DEADLINE, &q->lock);
            spin_lock(&q->lock);
        }
        struct NvWork *w = q->head;
        if (!(q->head = w->next)) q->tail = &q->head;
        spin_unlock_irqrestore(&q->lock, f);
        { NV_CORE(); w->fn(w->arg); }
        kfree(w);
        f = spin_lock_irqsave(&q->lock);
        if (!--q->pending) waitqueue_wake_all(&q->idle);
        spin_unlock_irqrestore(&q->lock, f);
    }
}
struct os_work_queue *nv_queue_new(void)
{
    struct os_work_queue *q = kmalloc(sizeof *q);
    if (!q) return NULL;
    memset(q, 0, sizeof *q);
    spin_init(&q->lock, "nvqueue");
    q->tail = &q->head;
    if (!nv_thread(queue_main, q)) { kfree(q); return NULL; }
    return q;
}
bool nv_queue(struct os_work_queue *q, void (*fn)(void *), void *arg)
{
    struct NvWork *w = kmalloc(sizeof *w);
    if (!w) return false;
    *w = (struct NvWork){ NULL, fn, arg };
    uint64_t f = spin_lock_irqsave(&q->lock);
    *q->tail = w;
    q->tail = &w->next;
    q->pending++;
    waitqueue_wake_all(&q->wq);
    spin_unlock_irqrestore(&q->lock, f);
    return true;
}

static struct os_work_queue *g_queue;                 /* the one for work of no card in particular */
static void work_item(void *item) { rm_execute_work_item(NULL, item); }

NV_STATUS os_queue_work_item(struct os_work_queue *q, void *item)
{
    return nv_queue(q ? q : g_queue, work_item, item) ? NV_OK : NV_ERR_NO_MEMORY;
}
NV_STATUS os_flush_work_queue(struct os_work_queue *q, NvBool unload)
{
    if (!q) q = g_queue;
    if (nv_atomic()) return NV_ERR_ILLEGAL_ACTION;
    uint64_t f = spin_lock_irqsave(&q->lock);
    q->unloading = unload;
    while (q->pending) {
        if (sched_dying()) {
            spin_unlock_irqrestore(&q->lock, f);
            sched_yield();
            f = spin_lock_irqsave(&q->lock);
            continue;
        }
        waitqueue_wait_locked_nointr(&q->idle, SCHED_NO_DEADLINE, &q->lock);
        spin_lock(&q->lock);
    }
    q->unloading = false;
    spin_unlock_irqrestore(&q->lock, f);
    return NV_OK;
}
NvBool os_is_queue_flush_ongoing(struct os_work_queue *q) { return (q ? q : g_queue)->unloading; }

/* ---- timers ------------------------------------------------------------- */

/* One thread runs them all, to the millisecond; Linux runs them in its
   timer interrupt, to the microsecond: nothing the core times so needs it. */
struct nv_nano_timer {
    struct nv_nano_timer *next;
    nv_state_t *nv;
    void *event;
    uint64_t due;                                     /* ns, 0: not set */
    bool running;
};
static struct nv_nano_timer *g_timers;
static Spinlock g_tlock = SPINLOCK_INIT("nvidia timers");
static WaitQueue g_twq;
static Thread *g_tthread;

static void timer_main(void *arg)
{
    (void)arg;
    g_tthread = sched_current();
    uint64_t f = spin_lock_irqsave(&g_tlock);
    for (;;) {
        uint64_t now = sched_clock_ns(), next = now + 1000000000ull;
        struct nv_nano_timer *t;
        NvGpu *g;
        for (t = g_timers; t; t = t->next) {
            if (t->due && t->due <= now) break;
            if (t->due && t->due < next) next = t->due;
        }
        if (t) {
            t->due = 0;
            t->running = true;
            spin_unlock_irqrestore(&g_tlock, f);
            { NV_CORE(); rm_run_nano_timer_callback(NULL, t->nv, t->event); }
            f = spin_lock_irqsave(&g_tlock);
            t->running = false;
            continue;
        }
        for (g = g_nvgpus; g; g = g->next) {
            if (g->rc_due && g->rc_due <= now) break;
            if (g->rc_due && g->rc_due < next) next = g->rc_due;
        }
        if (g) {
            NV_STATUS s;
            spin_unlock_irqrestore(&g_tlock, f);
            { NV_CORE(); s = g->lost ? NV_ERR_GPU_IS_LOST : rm_run_rc_callback(NULL, &g->nv); }
            f = spin_lock_irqsave(&g_tlock);
            if (g->rc_due) g->rc_due = s == NV_OK ? sched_clock_ns() + 1000000000ull : 0;
            continue;
        }
        waitqueue_wait_locked_nointr(&g_twq, timer_get_ms() + (next - now + 999999) / 1000000, &g_tlock);
        spin_lock(&g_tlock);
    }
}

void nv_create_nano_timer(nv_state_t *nv, void *event, nv_nano_timer_t **out)
{
    struct nv_nano_timer *t = kmalloc(sizeof *t);
    *out = t;
    if (!t) return;
    *t = (struct nv_nano_timer){ .nv = nv, .event = event };
    uint64_t f = spin_lock_irqsave(&g_tlock);
    t->next = g_timers;
    g_timers = t;
    spin_unlock_irqrestore(&g_tlock, f);
}
void nv_start_nano_timer(nv_state_t *nv, nv_nano_timer_t *t, NvU64 ns)
{
    (void)nv;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    t->due = sched_clock_ns() + ns;
    waitqueue_wake_all(&g_twq);
    spin_unlock_irqrestore(&g_tlock, f);
}
/* once it returns the timer's function does not run (its own thread may
   cancel it from inside) */
void nv_cancel_nano_timer(nv_state_t *nv, nv_nano_timer_t *t)
{
    (void)nv;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    t->due = 0;
    while (t->running && sched_current() != g_tthread && !nv_atomic()) {
        spin_unlock_irqrestore(&g_tlock, f);
        sched_sleep_ms(1);
        f = spin_lock_irqsave(&g_tlock);
    }
    spin_unlock_irqrestore(&g_tlock, f);
}
void nv_destroy_nano_timer(nv_state_t *nv, nv_nano_timer_t *t)
{
    nv_cancel_nano_timer(nv, t);
    uint64_t f = spin_lock_irqsave(&g_tlock);
    for (struct nv_nano_timer **p = &g_timers; *p; p = &(*p)->next) if (*p == t) { *p = t->next; break; }
    bool busy = t->running;
    spin_unlock_irqrestore(&g_tlock, f);
    if (!busy) kfree(t);                              /* (destroyed by its own function: left) */
}

NvS32 nv_start_rc_timer(nv_state_t *nv)
{
    if (nv->rc_timer_enabled) return -1;
    nv->rc_timer_enabled = 1;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    nv_gpu(nv)->rc_due = sched_clock_ns() + 1000000000ull;
    spin_unlock_irqrestore(&g_tlock, f);
    return 0;
}
NvS32 nv_stop_rc_timer(nv_state_t *nv)
{
    if (!nv->rc_timer_enabled) return -1;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    nv_gpu(nv)->rc_due = 0;
    spin_unlock_irqrestore(&g_tlock, f);
    nv->rc_timer_enabled = 0;
    return 0;
}

bool nv_sched_init(void)
{
    return (g_queue = nv_queue_new()) && nv_thread(timer_main, NULL);
}
