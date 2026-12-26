/*
 * WynlandOS - who stops the boot core (Linux's NMI watchdog, for finding
 * them rather than for panicking). The boot core runs the clock: with its
 * interrupts off for long, no millisecond sleeper wakes and no key is
 * delivered -- the GPU desktop read keys 150 ms late, "LATENCY" lines said
 * 100-1000 ms, and the culprit's name was nowhere.
 *
 * An application core watches the clock on its own 1 kHz tick; when it has
 * not moved for 30 ms, the boot core gets an NMI -- delivered with
 * interrupts off -- and the NMI's handler writes down where it was: the
 * instruction and the kernel return addresses on its stack. Printed later,
 * from a syscall, with the kernel's symbol names (kernel/module.c's table):
 *   STALL cpu0 30+ ms at func+0x1c <- caller+0x40 <- ...
 */
#include <wynland/types.h>
#include <wynland/idt.h>
#include <wynland/memlayout.h>
#include <wynland/smp.h>
#include <wynland/sched.h>
#include <wynland/process.h>
#include <wynland/kmutex.h>

extern void serial_write_string(const char *s);
extern void uint_to_hex(uint64_t v, char *buf);
extern uint64_t timer_get_ms(void);
extern const char *ksym_name(uint64_t addr, uint64_t *off);
extern char __text_end[];
extern void smp_nmi_cpu(uint32_t cpu);

extern uint32_t smp_cpu_by_apic(void);
void emergency_off(const char *why);

#define NSAMPLE 8
#define NCALLER 8
typedef struct { uint64_t at_ms, rip, caller[NCALLER]; uint32_t n; bool user; } Sample;
static Sample g_s[NSAMPLE];
static volatile uint32_t g_head, g_tail;
static volatile bool g_armed;                         /* an NMI sent, not handled yet */

/* the NMI, on the boot core */
void stall_nmi(InterruptRegisters *r)
{
    g_armed = false;
    uint32_t h = g_head;
    if (h - g_tail >= NSAMPLE) return;
    Sample *s = &g_s[h % NSAMPLE];
    s->at_ms = timer_get_ms();
    s->rip = r->rip;
    s->user = (r->cs & 3) != 0;
    s->n = 0;
    if (!s->user && r->rsp >= HHDM_BASE) {
        const uint64_t *sp = (const uint64_t *)(uintptr_t)r->rsp;
        for (int i = 0; i < 512 && s->n < NCALLER; i++) {
            uint64_t w = sp[i];
            if (w >= KERNEL_VMA + KERNEL_PHYS && w < (uint64_t)(uintptr_t)__text_end) s->caller[s->n++] = w;
        }
    }
    g_head = h + 1;
}

/* an application core's tick: is the clock moving? */
void stall_watch_tick(void)
{
    static uint64_t last;
    static uint32_t same;
    uint64_t now = timer_get_ms();
    if (now != last) { last = now; same = 0; return; }
    if (++same == 30 && !g_armed) {
        g_armed = true;
        smp_nmi_cpu(0);
    }
}

static void name(uint64_t a)
{
    char b[20];
    uint64_t off = 0;
    const char *n = ksym_name(a, &off);
    if (n && off < 0x10000) {
        serial_write_string(n);
        serial_write_string("+");
        uint_to_hex(off, b);
    } else {
        uint_to_hex(a, b);
    }
    serial_write_string(b);
}

/* from a syscall: what the NMIs caught */
void stall_report(void)
{
    /* one core prints, the others go on: called without the big kernel
       lock now (DRM's page flips, console writes), several cores at once
       printed the same samples interleaved -- the printing itself, at
       serial speed, then stopped the clock again and again */
    static volatile int busy;
    if (g_tail == g_head || __atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;
    while (g_tail != g_head) {
        Sample *s = &g_s[g_tail % NSAMPLE];
        serial_write_string("STALL cpu0 30+ ms at ");
        if (s->user) serial_write_string("(user code) ");
        name(s->rip);
        for (uint32_t i = 0; i < s->n; i++) { serial_write_string(" <- "); name(s->caller[i]); }
        serial_write_string("\r\n");
        g_tail++;
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

/* ---- locks waited for too long ------------------------------------------ */

static void who(const char *what, Thread *t)
{
    extern void uint_to_str(uint64_t v, char *b);
    char b[24];
    serial_write_string(what);
    if (!t) { serial_write_string("nobody\r\n"); return; }
    serial_write_string("tid "); uint_to_str(t->id, b); serial_write_string(b);
    serial_write_string(" "); serial_write_string(t->proc && t->proc->pid ? t->proc->exe_path : "(kernel)");
    serial_write_string(" syscall "); uint_to_str(t->last_syscall, b); serial_write_string(b);
    serial_write_string(" state "); uint_to_str((uint64_t)t->state, b); serial_write_string(b);
    serial_write_string(":");
    /* asleep: the return addresses on its kernel stack, the newest first
       (on a core: the stack moves on, what is there is a hint) */
    uint64_t lo = (uint64_t)(uintptr_t)t->stack_orig, sp = t->rsp;
    if (lo && sp >= lo && sp < lo + THREAD_STACK_SIZE) {
        int n = 0;
        for (; sp + 8 <= lo + THREAD_STACK_SIZE && n < 16; sp += 8) {
            uint64_t w = *(const uint64_t *)(uintptr_t)sp;
            if (w < KERNEL_VMA + KERNEL_PHYS || w >= (uint64_t)(uintptr_t)__text_end) continue;
            serial_write_string(n++ ? " <- " : " ");
            name(w);
        }
    }
    serial_write_string("\r\n");
}

/* a KMutex not had for 3 s (kernel/kmutex.c). Its owner cannot be gone: a
   thread leaves the kernel only with its mutexes given back. */
void stuck_mutex(KMutex *m, Thread *waiter)
{
    static volatile int n;
    if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) >= 24) return;
    Thread *o = m->owner;
    serial_write_string("STUCK: 3 s without the mutex ");
    serial_write_string(m->name ? m->name : "?");
    serial_write_string("\r\n");
    who("STUCK:   waits: ", waiter);
    who("STUCK:   holds: ", o);
}

void stuck_rwlock(KRwLock *l, Thread *waiter)
{
    extern void uint_to_str(uint64_t v, char *b);
    static volatile int n;
    if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) >= 24) return;
    char b[24];
    serial_write_string("STUCK: 3 s without the lock ");
    serial_write_string(l->name);
    serial_write_string(", readers "); uint_to_str(l->readers, b); serial_write_string(b);
    serial_write_string("\r\n");
    who("STUCK:   waits: ", waiter);
    who("STUCK:   holds: ", l->owner);
}

/* The big kernel lock held for 3 s in one go, from the clock of two cores
   (one may be the holder): where the holder is (an NMI), then the log to
   the stick -- its own thread needs the big lock for that. */
void bkl_watch_tick(void)
{
    extern uint64_t bkl_held_ms(int32_t *cpu);
    extern void sticklog_flush_irq(void);     /* (not the panic's: the lock may yet be given back) */
    static volatile int stage;                        /* 0 watching, 1 asked, 2 said */
    static uint64_t asked_at;
    int32_t cpu;
    uint64_t ms = bkl_held_ms(&cpu);
    if (ms < 3000 || cpu < 0) { if (stage == 2 && ms < 100) stage = 0; return; }
    int s0 = 0, s1 = 1;
    if (__atomic_compare_exchange_n(&stage, &s0, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        asked_at = __builtin_ia32_rdtsc();
        smp_nmi_cpu((uint32_t)cpu);
        return;
    }
    if (stage == 2 && ms > 15000) emergency_off("the big kernel lock held for 15 s");
    if (s0 == 1 && __builtin_ia32_rdtsc() - asked_at > 50000000ULL &&
        __atomic_compare_exchange_n(&stage, &s1, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        serial_write_string("STUCK: the big kernel lock held for 3 s; its core (an NMI, below as cpu0):\r\n");
        stall_report();
        who("STUCK:   its thread: ", g_cpus[cpu].current);
        sticklog_flush_irq();
    }
}

/* boot.cfg "stucktest=1": both of the above made to happen, 5 s each */
static KMutex g_test_mtx = KMUTEX_INIT("stucktest");
static void test_holder(void *a)
{
    (void)a;
    kmutex_lock(&g_test_mtx);
    sched_sleep_ms(5000);
    kmutex_unlock(&g_test_mtx);
    sched_sleep_ms(2000);
    bkl_lock();
    uint64_t t0 = __builtin_ia32_rdtsc();
    int32_t cpu;
    extern uint64_t bkl_held_ms(int32_t *c);
    while (bkl_held_ms(&cpu) < 5000 && __builtin_ia32_rdtsc() - t0 < 60000000000ULL) smp_tlb_poll();
    bkl_drop();
    serial_write_string("STUCK: the self-test is over\r\n");
}
static void test_waiter(void *a)
{
    (void)a;
    sched_sleep_ms(200);
    kmutex_lock(&g_test_mtx);
    kmutex_unlock(&g_test_mtx);
}
void stuck_selftest(void)
{
    thread_create(test_holder, NULL);
    thread_create(test_waiter, NULL);
}

/* ---- the power button when nothing else works --------------------------- */

/* In ACPI mode the button is the system's: the ACPI thread hears it
   (drivers/acpi/uacpi/wynland_ec.c) and starts `poweroff`. With the kernel
   stuck nobody did, the laptop stayed on until its power was cut, and the
   log said nothing of why. So the clock's interrupt, on every core, looks
   too: a press not taken for 3 s means that thread is gone. The other
   cores are stopped (an NMI), where each was and what every thread waits
   for goes to the log and the stick, and the machine turns off -- the
   disks are not written: what they need may be what is stuck. */
static volatile int g_emerg;
static struct { volatile bool in; uint64_t rip, rsp; bool user; } g_at[MAX_CPUS];

void emergency_nmi(InterruptRegisters *r)
{
    if (!g_emerg) return;
    uint32_t id = smp_cpu_by_apic();
    if (id < MAX_CPUS && !g_at[id].in) {
        g_at[id].rip = r->rip;
        g_at[id].rsp = r->rsp;
        g_at[id].user = (r->cs & 3) != 0;
        __atomic_store_n(&g_at[id].in, true, __ATOMIC_RELEASE);
    }
    for (;;) __asm__ volatile("cli; pause");
}

/* A core with its tick gone for 8 s while it runs at full speed: interrupts
   off for good (a spinning wait, a loop in a driver). With every core like
   that nothing above sees it -- a laptop stopped so twice, with nothing on
   the log. The hardware watchdog's NMI does (kernel/smp.c). */
#define DEAD_MS 8000
static struct { volatile uint32_t beat; uint32_t seen; bool asked; volatile bool on; uint64_t tsc; } g_wd[MAX_CPUS];

void emergency_off(const char *why);

void tick_seen(void)
{
    uint32_t id = this_cpu()->id;
    g_wd[id].beat++;
    if (!g_wd[id].asked && g_wd[id].beat > 5000) {      /* 5 s in: past the drivers' start */
        extern bool nmi_watchdog_start(void);
        g_wd[id].asked = true;
        bool on = nmi_watchdog_start();
        g_wd[id].on = on;
        if (id == 0) serial_write_string(on ? "watchdog: a counter's NMI on every core\r\n" : "watchdog: no counter for it here\r\n");
    }
}

void nmi_handler(InterruptRegisters *r)
{
    extern bool nmi_watchdog_hit(void);
    extern bool smp_gs_ok(uint32_t cpu);
    extern uint64_t net_tsc_ms(void);
    emergency_nmi(r);                                   /* (the machine being turned off: stays there) */
    uint32_t id = smp_cpu_by_apic();
    if (id < MAX_CPUS && g_wd[id].on && nmi_watchdog_hit()) {
        uint64_t now = __builtin_ia32_rdtsc(), per = net_tsc_ms();
        uint32_t beat = g_wd[id].beat;
        if (beat != g_wd[id].seen || !g_wd[id].tsc) { g_wd[id].seen = beat; g_wd[id].tsc = now; }
        else if (per && now - g_wd[id].tsc > per * DEAD_MS && (r->cs & 3) != 3 && smp_gs_ok(id)) {
            g_at[id].rip = r->rip;
            g_at[id].rsp = r->rsp;
            g_at[id].in = true;
            emergency_off("a core with its interrupts off for 8 s");
        }
        return;
    }
    stall_nmi(r);                       /* (asked for: stall_watch_tick(), bkl_watch_tick()) */
}

/* the same from a spinning wait itself (no counter needed) */
void spin_dead_check(uint64_t since, const char *what)
{
    extern uint64_t net_tsc_ms(void);
    uint64_t per = net_tsc_ms();
    if (!per || __builtin_ia32_rdtsc() - since < per * DEAD_MS || g_emerg) return;
    static char why[80];
    const char *a = "a spinlock waited for 8 s: ";
    int n = 0;
    while (*a && n < 78) why[n++] = *a++;
    while (what && *what && n < 78) why[n++] = *what++;
    why[n] = 0;
    emergency_off(why);
}

static void say_num(const char *s, uint64_t v)
{
    extern void uint_to_str(uint64_t v, char *b);
    char b[24];
    uint_to_str(v, b);
    serial_write_string(s);
    serial_write_string(b);
}

static void thread_line(Thread *t)
{
    KMutex *m = t->want_mtx;
    if (m) {
        Thread *o = m->owner;
        serial_write_string("STUCK: wants the mutex ");
        serial_write_string(m->name ? m->name : "?");
        if (o) say_num(", held by tid ", o->id);
        serial_write_string("\r\n");
    }
    who(t->proc && t->proc->pid ? "STUCK:  " : "STUCK:  kernel ", t);
}

void emergency_off(const char *why)
{
    extern void sticklog_last_flush(void);
    extern bool acpi_poweroff(void);
    extern void acpi_reset(void);
    extern uint64_t net_tsc_ms(void);
    extern bool g_lockdep;
    extern uint64_t bkl_held_ms(int32_t *cpu);
    int free = 0;
    if (!__atomic_compare_exchange_n(&g_emerg, &free, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    __asm__ volatile("cli");
    g_lockdep = false;
    Cpu *me = this_cpu();
    for (uint32_t i = 0; i < g_cpu_count; i++)
        if (&g_cpus[i] != me && g_cpus[i].online) smp_nmi_cpu(i);
    uint64_t t0 = __builtin_ia32_rdtsc();
    while (__builtin_ia32_rdtsc() - t0 < net_tsc_ms() * 100) __builtin_ia32_pause();

    extern void console_break_lock(void);
    console_break_lock();
    int32_t owner;
    uint64_t held = bkl_held_ms(&owner);
    serial_write_string("STUCK: ");
    serial_write_string(why);
    serial_write_string("\r\n");
    if (owner >= 0) { say_num("STUCK: the big kernel lock: core ", (uint64_t)owner); say_num(", for ms ", held); serial_write_string("\r\n"); }
    else serial_write_string("STUCK: the big kernel lock: free\r\n");
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        Cpu *c = &g_cpus[i];
        say_num("STUCK: core ", i);
        if (c == me) serial_write_string(" (this one)");
        if (c == me && !g_at[i].in) {
            const uint64_t *sp = __builtin_frame_address(0);
            uint64_t lo = c->current ? (uint64_t)(uintptr_t)c->current->stack_orig : 0, a = (uint64_t)(uintptr_t)sp;
            if (lo && a >= lo && a < lo + THREAD_STACK_SIZE)
                for (int n = 0; (uint64_t)(uintptr_t)(sp + 1) <= lo + THREAD_STACK_SIZE && n < 16; sp++)
                    if (*sp >= KERNEL_VMA + KERNEL_PHYS && *sp < (uint64_t)(uintptr_t)__text_end) { serial_write_string(" <- "); name(*sp); n++; }
        } else if (!g_at[i].in) serial_write_string(" did not answer the NMI");
        else {
            serial_write_string(g_at[i].user ? " in user code " : c->current == c->idle ? " idle " : " in the kernel ");
            name(g_at[i].rip);
            if (!g_at[i].user && g_at[i].rsp >= HHDM_BASE) {
                const uint64_t *sp = (const uint64_t *)(uintptr_t)g_at[i].rsp;
                uint64_t top = (g_at[i].rsp | (THREAD_STACK_SIZE - 1)) + 1;   /* (not past the stack's own size) */
                if (c->current && c->current->stack_orig) top = (uint64_t)(uintptr_t)c->current->stack_orig + THREAD_STACK_SIZE;
                for (int k = 0, n = 0; k < 512 && n < 16 && (uint64_t)(uintptr_t)(sp + k + 1) <= top; k++)
                    if (sp[k] >= KERNEL_VMA + KERNEL_PHYS && sp[k] < (uint64_t)(uintptr_t)__text_end) { serial_write_string(" <- "); name(sp[k]); n++; }
            }
        }
        if (c->current) say_num("; tid ", c->current->id);
        serial_write_string("\r\n");
    }
    sticklog_last_flush();              /* (this much first: the rest reads more memory) */
    extern void sched_each_thread(void (*f)(Thread *t));
    sched_each_thread(thread_line);
    serial_write_string("STUCK: turning off\r\n");
    sticklog_last_flush();
    extern void serial_drain(void);
    t0 = __builtin_ia32_rdtsc();
    while (__builtin_ia32_rdtsc() - t0 < net_tsc_ms() * 200) serial_drain();
    acpi_poweroff();
    acpi_reset();
    for (;;) __asm__ volatile("cli; hlt");
}

/* the clock's interrupt, on every core */
void button_watch_tick(void)
{
    extern bool acpi_button_latched(void);
    extern uint64_t net_tsc_ms(void);
    static volatile uint64_t next, since;
    static volatile bool seen_clear;     /* (a press that turned the machine on may still be latched) */
    extern uint64_t sched_clock_ns(void);
    uint64_t now = sched_clock_ns(), n = next, per = 1000000;   /* (not the TSC: the cores' differ) */
    if (!net_tsc_ms() || now < n || g_emerg) return;
    if (!__atomic_compare_exchange_n(&next, &n, now + per * 50, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    if (!acpi_button_latched()) { seen_clear = true; since = 0; return; }
    if (!seen_clear) return;
    if (!since) { since = now; return; }
    if (now > since && now - since > per * 3000) emergency_off("the power button, and nobody took the press for 3 s");
}

/* boot.cfg "stucktest=2": the big kernel lock taken for good, 20 s after
   the start; then the button must still turn the machine off */
static void test_forever(void *a)
{
    (void)a;
    sched_sleep_ms(20000);
    bkl_lock();
    serial_write_string("STUCK: the self-test has the big kernel lock for good\r\n");
    __asm__ volatile("cli");
    for (;;) smp_tlb_poll();
}
void stuck_selftest_forever(void) { thread_create(test_forever, NULL); }

/* boot.cfg "stucktest=3": a spinlock taken for good, every core spinning on
   it with its interrupts off -- no tick, no button */
static Spinlock g_test_spin = SPINLOCK_INIT("stucktest");
static void test_spin(void *a)
{
    (void)a;
    sched_sleep_ms(20000);
    bkl_drop();
    __asm__ volatile("cli");
    spin_lock(&g_test_spin);
    for (;;) smp_tlb_poll();
}
void stuck_selftest_spin(void) { for (uint32_t i = 0; i < 8; i++) thread_create(test_spin, NULL); }
