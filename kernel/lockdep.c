/*
 * WynlandOS - The locks' order, checked as it runs (include/wynland/lockdep.h)
 */
#include <wynland/lockdep.h>
#include <wynland/sched.h>
#include <wynland/smp.h>

extern void serial_write_string(const char *s);
extern void uint_to_hex(uint64_t val, char *buf);

bool g_lockdep;

#define CLASSES 64
static const char *g_name[CLASSES];
static uint32_t g_n;
static uint64_t g_after[CLASSES];           /* bit b of [a]: b was taken with a held */
static void *g_where[CLASSES][CLASSES];     /* the first time, from where */
static volatile uint32_t g_lock;            /* (a plain flag: a Spinlock would come back here) */
static uint32_t g_reports;

typedef struct { uint8_t c[LOCKDEP_HELD]; uint8_t n; } Held;
static Held g_cpu_held[MAX_CPUS];
static bool g_cpu_busy[MAX_CPUS];           /* reporting: the console's own locks are not looked at */

/* false: this core is writing a report (its console's own locks come here) */
static bool enter(uint64_t *flags)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    *flags = f;
    if (g_cpu_busy[this_cpu()->id]) {
        if (f & 0x200) __asm__ volatile("sti" ::: "memory");
        return false;
    }
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE)) { __builtin_ia32_pause(); smp_tlb_poll(); }
    return true;
}
static void leave(uint64_t f)
{
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

static bool same(const char *a, const char *b)
{
    if (a == b) return true;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int class_of(const char *name)
{
    for (uint32_t i = 0; i < g_n; i++) if (same(g_name[i], name)) return (int)i;
    if (g_n == CLASSES) return -1;
    g_name[g_n] = name;
    return (int)g_n++;
}

/* everything taken, sooner or later, under a */
static uint64_t reach(uint32_t a)
{
    uint64_t r = g_after[a], old = 0;
    while (r != old) {
        old = r;
        for (uint32_t i = 0; i < g_n; i++) if (r & (1ULL << i)) r |= g_after[i];
    }
    return r;
}

static void say_edge(uint32_t a, uint32_t b)
{
    char x[24];
    serial_write_string("LOCKDEP:   ");
    serial_write_string(g_name[a]);
    serial_write_string(" -> ");
    serial_write_string(g_name[b]);
    serial_write_string(" at ");
    uint_to_hex((uint64_t)(uintptr_t)g_where[a][b], x);
    serial_write_string(x);
    serial_write_string("\r\n");
}

/* the way from a to b that was seen already, link by link */
static void say_path(uint32_t a, uint32_t b)
{
    for (int guard = 0; a != b && guard < CLASSES; guard++) {
        uint32_t next = b;
        if (!(g_after[a] & (1ULL << b)))
            for (uint32_t i = 0; i < g_n; i++)
                if ((g_after[a] & (1ULL << i)) && i != a && (reach(i) & (1ULL << b))) { next = i; break; }
        say_edge(a, next);
        a = next;
    }
}

static Held *thread_held(void)
{
    Thread *t = sched_current();
    return t ? (Held *)t->lockdep_held : NULL;
}

void lockdep_take(const char *name, bool spin, bool tried, void *ip)
{
    uint64_t f;
    if (!enter(&f)) return;
    uint32_t cpu = this_cpu()->id;
    int b = class_of(name ? name : "?");
    Held *th = thread_held(), *ch = &g_cpu_held[cpu];
    if (b >= 0) {
        const Held *hs[2] = { th, ch };
        for (int k = 0; k < 2; k++) {
            if (!hs[k] || tried) continue;
            for (uint32_t i = 0; i < hs[k]->n; i++) {
                uint32_t a = hs[k]->c[i];
                if (a == (uint32_t)b || (g_after[a] & (1ULL << b))) continue;
                g_where[a][b] = ip;
                bool circle = (reach((uint32_t)b) & (1ULL << a)) != 0;
                if (circle && g_reports < 40) {
                    g_reports++;
                    g_cpu_busy[cpu] = true;
                    serial_write_string("LOCKDEP: a circle in the locks' order: now\r\n");
                    say_edge(a, (uint32_t)b);
                    serial_write_string("LOCKDEP:  but before\r\n");
                    say_path((uint32_t)b, a);
                    extern void lockdep_trace(void);
                    lockdep_trace();
                    g_cpu_busy[cpu] = false;
                }
                g_after[a] |= 1ULL << b;
            }
        }
        Held *h = spin ? ch : th;
        if (h && h->n < LOCKDEP_HELD - 1) h->c[h->n++] = (uint8_t)b;
    }
    leave(f);
}

void lockdep_drop(const char *name, bool spin)
{
    uint64_t f;
    if (!enter(&f)) return;
    {
        int b = class_of(name ? name : "?");
        Held *h = spin ? &g_cpu_held[this_cpu()->id] : thread_held();
        for (int i = h ? h->n - 1 : -1; i >= 0; i--) {
            if (h->c[i] != b) continue;
            for (uint32_t k = (uint32_t)i; k + 1 < h->n; k++) h->c[k] = h->c[k + 1];
            h->n--;
            break;
        }
    }
    leave(f);
}

void lockdep_trace(void);
void lockdep_sleep(const char *but)
{
    static uint64_t said;                   /* once per lock */
    uint64_t f;
    if (!enter(&f)) return;
    uint32_t cpu = this_cpu()->id;
    Held *h = &g_cpu_held[cpu];
    for (uint32_t i = 0; i < h->n; i++) {
        if (but && same(g_name[h->c[i]], but)) continue;
        if (said & (1ULL << h->c[i])) continue;
        said |= 1ULL << h->c[i];
        g_cpu_busy[cpu] = true;
        serial_write_string("LOCKDEP: a sleep with a spinlock held: ");
        serial_write_string(g_name[h->c[i]]);
        serial_write_string("\r\n");
        extern void lockdep_trace(void);
        lockdep_trace();
        g_cpu_busy[cpu] = false;
    }
    leave(f);
}

/* who called: the kernel's return addresses on the stack (tools/ksyms.py) */
void lockdep_trace(void)
{
    extern char kernel_text_lo[] __asm__("_kernel_start") __attribute__((weak));
    extern char __text_end[];
    Thread *t = sched_current();
    uint64_t *sp = (uint64_t *)__builtin_frame_address(0);
    uint64_t *end = t && t->stack_orig ? t->stack_orig + THREAD_STACK_SIZE / 8 : sp + 64;
    uint64_t hi = (uint64_t)(uintptr_t)__text_end;
    uint64_t lo = kernel_text_lo ? (uint64_t)(uintptr_t)kernel_text_lo : hi - 0x400000;
    if (sp > end || end - sp > THREAD_STACK_SIZE / 8) return;
    serial_write_string("LOCKDEP:  stack");
    for (int n = 0; sp < end && n < 24; sp++) {
        if (*sp < lo || *sp >= hi) continue;
        char x[24];
        uint_to_hex(*sp, x);
        serial_write_string(" ");
        serial_write_string(x);
        n++;
    }
    serial_write_string("\r\n");
}

void lockdep_start(void)
{
    g_lockdep = true;
    serial_write_string("LOCKDEP: watching the locks' order\r\n");
}
