/*
 * WynlandOS - what programs spend their time on, for some seconds: every
 * core's clock tick notes where the running thread is, every system call
 * how long it took. Off it costs one test of a flag per call and tick.
 *
 *   echo p > /proc/sysrq-trigger     from here on
 *   echo q > /proc/sysrq-trigger     stop
 *   /proc/wynprof                    the numbers, lines of
 *       M <ms>                       how long it ran
 *       T pid tid ran waited mutex ticks name    microseconds; ticks: seen running
 *       C pid tid call n us worst idle           call: its number (ioctl: 16 + request << 16);
 *                                                idle: ended by its timeout
 *       R pid tid address n          seen here (a kernel address: in the kernel)
 * /usr/bin/prof makes a report of it.
 */
#include <wynland/types.h>
#include <wynland/sched.h>
#include <wynland/process.h>
#include <wynland/heap.h>
extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *d, const void *s, size_t n);

extern void uint_to_str(uint64_t v, char *b);

#define NR 16384u
#define NC 4096u
#define NT 512u
typedef struct { uint64_t rip; uint32_t pid, tid, n; } Rip;
typedef struct { uint32_t pid, tid, call, n, idle; uint64_t ns, worst; } Call;
typedef struct { uint32_t pid, tid, ticks; bool set; uint64_t run0, run, wait0, wait, mtx0, mtx; char name[16]; } Thr;
static Rip *g_r;
static Call *g_c;
static Thr *g_t;
static volatile bool g_on;
static uint64_t g_from, g_ns;
static uint32_t g_lost;

static uint64_t mix(uint64_t h) { h *= 0x9E3779B97F4A7C15ull; return h ^ h >> 29; }

/* a place in a table, taken with its tid (the tables are written by all the
   cores at once: whoever sets tid first has it, the rest look further) */
static bool take(uint32_t *tid, uint32_t mine)
{
    uint32_t none = 0;
    return __atomic_compare_exchange_n(tid, &none, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static Thr *thr(const Thread *t)
{
    const uint32_t id = (uint32_t)t->id;
    for (uint32_t i = id % NT, k = 0; k < 64; k++, i = (i + 1) % NT) {
        Thr *e = &g_t[i];
        if (e->tid == id) return e;
        if (!e->tid && take(&e->tid, id)) {
            e->pid = (uint32_t)t->proc->pid;
            e->run0 = t->sum_exec; e->wait0 = t->core_wait_ns; e->mtx0 = t->mtx_wait_ns;
            e->run = e->run0; e->wait = e->wait0; e->mtx = e->mtx0;
            e->set = true;
            return e;
        }
        if (e->tid == id) return e;
    }
    return NULL;
}

/* the clock, in an interrupt */
void prof_tick(uint64_t rip)
{
    if (!g_on) return;
    const Thread *t = sched_current();
    if (!t || !t->proc || !t->proc->pid) return;
    const uint32_t id = (uint32_t)t->id;
    Thr *e = thr(t);
    if (e) __atomic_add_fetch(&e->ticks, 1, __ATOMIC_RELAXED);
    rip &= ~15ull;
    for (uint64_t i = mix(rip ^ (uint64_t)id << 40) % NR, k = 0; k < 64; k++, i = (i + 1) % NR) {
        Rip *r = &g_r[i];
        if (!r->tid && take(&r->tid, id)) { r->pid = (uint32_t)t->proc->pid; r->rip = rip; r->n = 1; return; }
        if (r->tid == id && r->rip == rip) { r->n++; return; }     /* (one core runs a thread) */
    }
    __atomic_add_fetch(&g_lost, 1, __ATOMIC_RELAXED);
}

uint64_t prof_call_begins(void) { return g_on ? sched_clock_ns() : 0; }

void prof_call(uint64_t began, uint64_t num, uint64_t a2, uint64_t ret)
{
    const Thread *t = sched_current();
    if (!g_on || !t || !t->proc) return;
    const uint64_t d = sched_clock_ns() - began;
    const uint32_t id = (uint32_t)t->id;
    const uint32_t call = (uint32_t)num | (num == 16 ? (uint32_t)(a2 & 0xFFFF) << 16 : 0);
    const bool idle = ret == (uint64_t)-110 || (!ret && (num == 7 || num == 23 || num == 270 || num == 271 || num == 232 || num == 281));
    Thr *e = thr(t);
    if (e && e->set) {
        e->run = t->sum_exec; e->wait = t->core_wait_ns; e->mtx = t->mtx_wait_ns;
        memcpy(e->name, t->comm, sizeof e->name);
    }
    for (uint64_t i = mix((uint64_t)call << 24 ^ id) % NC, k = 0; k < 64; k++, i = (i + 1) % NC) {
        Call *c = &g_c[i];
        if (!c->tid && take(&c->tid, id)) { c->pid = (uint32_t)t->proc->pid; c->call = call; }
        if (c->tid == id && c->call == call) {
            c->n++; c->idle += idle; c->ns += d;
            if (d > c->worst) c->worst = d;
            return;
        }
    }
    __atomic_add_fetch(&g_lost, 1, __ATOMIC_RELAXED);
}

/* (the tables stay once made: a tick may be in them) */
void prof_switch(bool on)
{
    if (!on) {
        if (g_on) { g_on = false; g_ns = sched_clock_ns() - g_from; }
        return;
    }
    g_on = false;
    if (!g_r) g_r = kmalloc(NR * sizeof *g_r);
    if (!g_c) g_c = kmalloc(NC * sizeof *g_c);
    if (!g_t) g_t = kmalloc(NT * sizeof *g_t);
    if (!g_r || !g_c || !g_t) return;
    sched_sleep_ms(5);
    memset(g_r, 0, NR * sizeof *g_r);
    memset(g_c, 0, NC * sizeof *g_c);
    memset(g_t, 0, NT * sizeof *g_t);
    g_lost = 0;
    g_from = sched_clock_ns();
    __atomic_store_n(&g_on, true, __ATOMIC_SEQ_CST);
}

static char *g_out;
static size_t g_len, g_cap;
static void s(const char *x) { while (*x && g_len + 1 < g_cap) g_out[g_len++] = *x++; }
static void u(uint64_t v) { char b[24]; uint_to_str(v, b); s(" "); s(b); }

/* (one reader at a time: root's tool) */
size_t prof_text(char *out, size_t cap)
{
    g_out = out; g_len = 0; g_cap = cap;
    if (g_on || !g_r) { s("off\n"); return g_len; }
    s("M"); u(g_ns / 1000000); u(g_lost); s("\n");
    for (uint32_t i = 0; i < NT; i++) {
        const Thr *e = &g_t[i];
        if (!e->tid) continue;
        s("T"); u(e->pid); u(e->tid); u((e->run - e->run0) / 1000); u((e->wait - e->wait0) / 1000);
        u((e->mtx - e->mtx0) / 1000); u(e->ticks); s(" ");
        for (uint32_t k = 0; k < 15 && e->name[k]; k++) { const char c[2] = { e->name[k] > ' ' ? e->name[k] : '_', 0 }; s(c); }
        s("\n");
    }
    for (uint32_t i = 0; i < NC; i++) {
        const Call *c = &g_c[i];
        if (!c->tid || !c->n) continue;
        s("C"); u(c->pid); u(c->tid); u(c->call); u(c->n); u(c->ns / 1000); u(c->worst / 1000); u(c->idle); s("\n");
    }
    for (uint32_t i = 0; i < NR; i++) {
        const Rip *r = &g_r[i];
        if (!r->tid || !r->n) continue;
        s("R"); u(r->pid); u(r->tid); u(r->rip); u(r->n); s("\n");
    }
    return g_len;
}
