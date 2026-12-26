/*
 * WynlandOS - Symmetric multiprocessing: the other CPU cores
 * ==========================================================
 * See include/wynland/smp.h for the model (one kernel lock, user code on
 * every core). Here: the lock itself, the local APIC (each core's
 * interrupt controller: its timer, inter-processor interrupts), finding
 * the cores (ACPI MADT), starting them (INIT-SIPI-SIPI through
 * kernel/ap_trampoline.asm) and TLB shootdowns.
 */

#include <wynland/smp.h>
#include <wynland/sched.h>
#include <wynland/lockdep.h>
#include <wynland/vmm.h>
#include <wynland/heap.h>
#include <wynland/pmm.h>
#include <wynland/boot_info.h>
#include <wynland/acpi.h>

extern void serial_write_string(const char *str);
extern void uint_to_str(uint64_t val, char *buf);
extern uint64_t timer_get_ms(void);

Cpu g_cpus[MAX_CPUS];
volatile uint32_t g_cpu_count = 1;
volatile int32_t g_bkl_owner = 0;        /* the boot core holds it from the start */
volatile uint32_t g_deferred_due;
static volatile uint32_t g_bkl_waiters;
static volatile uint32_t g_bkl_rt;       /* of them real-time threads: the lock is theirs next */

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static inline uint64_t irq_save(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}

static inline void irq_restore(uint64_t f)
{
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

#define MSR_APIC_BASE       0x1B
#define MSR_PAT             0x277
#define MSR_EFER            0xC0000080
#define MSR_GS_BASE         0xC0000101
#define MSR_KERNEL_GS_BASE  0xC0000102

void smp_set_gs(Cpu *c)
{
    c->self = c;
    wrmsr(MSR_GS_BASE, (uint64_t)(uintptr_t)c);
    wrmsr(MSR_KERNEL_GS_BASE, 0);      /* the user's GS base: 0 */
}

/* ---- TLB shootdown, the receiving side ---------------------------------- */

static inline void tlb_poll(Cpu *c)
{
    uint32_t asked = __atomic_load_n(&c->tlb_asked, __ATOMIC_ACQUIRE);
    if (asked != c->tlb_done) {
        uint64_t fl = irq_save();       /* (the IPI's handler in between would have its newer number overwritten) */
        asked = __atomic_load_n(&c->tlb_asked, __ATOMIC_ACQUIRE);
        uint64_t cr3;
        __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
        __atomic_store_n(&c->tlb_done, asked, __ATOMIC_RELEASE);
        irq_restore(fl);
    }
}

void smp_tlb_poll(void)
{
    tlb_poll(this_cpu());
}

/* ---- the big kernel lock -------------------------------------------------- */

static inline bool bkl_try(int32_t me)
{
    int32_t expect = -1;
    return __atomic_compare_exchange_n(&g_bkl_owner, &expect, me, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* ---- who holds the lock how long (the thread dump prints it) ----------
   By the syscall the holding thread is in (its last one), 512: an idle
   core or an interrupt. Plus how long cores waited for it. */
#define BKL_PROF_KEYS 520   /* syscalls, 511 exception, 512 idle, 513+ read/write by kind */
static uint64_t g_bkl_t0;
static uint64_t g_hold_cyc[BKL_PROF_KEYS], g_hold_n[BKL_PROF_KEYS], g_hold_max[BKL_PROF_KEYS];
static volatile uint64_t g_wait_cyc;

/* since when, by the kernel's clock: the TSC is this core's own, another
   core's may be 200 ms off */
static volatile uint64_t g_bkl_since;
static inline uint64_t bkl_clock(void) { extern uint64_t sched_clock_ns(void); return sched_clock_ns(); }

/* how long the lock has been held in one go, ms, and by which core: for
   the watch over it (kernel/stallwatch.c); 0: free */
uint64_t bkl_held_ms(int32_t *cpu)
{
    int32_t o = g_bkl_owner;
    uint64_t t0 = g_bkl_since, now = bkl_clock();
    *cpu = o;
    return o < 0 || !t0 || now < t0 ? 0 : (now - t0) / 1000000;
}

static inline void bkl_took(void)
{
    g_bkl_t0 = __builtin_ia32_rdtsc();
    g_bkl_since = bkl_clock();
}

static inline void bkl_account(void)
{
    uint64_t dt = __builtin_ia32_rdtsc() - g_bkl_t0;
    Cpu *c = this_cpu();
    Thread *t = c->current;
    uint32_t k = (!t || t == c->idle || t->last_syscall >= 512) ? 512 : (uint32_t)t->last_syscall;
    if (c->prof_exc) { k = 511; c->prof_exc = false; }
    else if (t && t != c->idle && t->prof_sub && t->prof_sub < 7) k = 512 + t->prof_sub;
    g_hold_cyc[k] += dt;
    g_hold_n[k]++;
    if (dt > g_hold_max[k]) g_hold_max[k] = dt;
}

void bkl_profile_dump(void)
{
    extern uint64_t net_tsc_ms(void);
    extern void uint_to_str(uint64_t val, char *buf);
    uint64_t per_ms = net_tsc_ms();
    if (!per_ms) return;
    uint64_t total = 0;
    for (int k = 0; k < BKL_PROF_KEYS; k++) total += g_hold_cyc[k];
    char b[24];
    serial_write_string("kernel lock since the last dump: held ");
    uint_to_str(total / per_ms, b); serial_write_string(b);
    serial_write_string(" ms, waited for ");
    uint_to_str(g_wait_cyc / per_ms, b); serial_write_string(b);
    serial_write_string(" ms (all cores); disk commands ");
    {
        extern volatile uint64_t g_disk_cyc, g_disk_cmds;
        uint_to_str(g_disk_cyc / per_ms, b); serial_write_string(b);
        serial_write_string(" ms in ");
        uint_to_str(g_disk_cmds, b); serial_write_string(b);
        g_disk_cyc = g_disk_cmds = 0;
    }
    serial_write_string("; longest holders:\r\n");
    for (int shown = 0; shown < 10; shown++) {
        int best = -1;
        for (int k = 0; k < BKL_PROF_KEYS; k++)
            if (g_hold_cyc[k] && (best < 0 || g_hold_cyc[k] > g_hold_cyc[best])) best = k;
        if (best < 0) break;
        static const char *const subs[] = { "", "console", "file", "pty", "tcp/udp", "other", "seccomp process" };
        if (best > 512) { serial_write_string(best == 518 ? "  lock-free syscall of a " : "  read/write on "); serial_write_string(subs[best - 512]); }
        else serial_write_string(best == 512 ? "  idle/interrupt" : best == 511 ? "  exception (page fault)" : "  syscall ");
        if (best < 511) { uint_to_str((uint64_t)best, b); serial_write_string(b); }
        serial_write_string(": ");
        uint_to_str(g_hold_cyc[best] / per_ms, b); serial_write_string(b);
        serial_write_string(" ms in ");
        uint_to_str(g_hold_n[best], b); serial_write_string(b);
        serial_write_string(", longest ");
        uint_to_str(g_hold_max[best] * 1000 / per_ms, b); serial_write_string(b);
        serial_write_string(" us\r\n");
        g_hold_cyc[best] = 0;      /* shown: out of the next round, and reset */
        g_hold_n[best] = 0;
        g_hold_max[best] = 0;
    }
    for (int k = 0; k < BKL_PROF_KEYS; k++) g_hold_cyc[k] = g_hold_n[k] = g_hold_max[k] = 0;
    g_wait_cyc = 0;
}

/* Cores asleep (hlt) until the lock is free, a bit each: whoever releases
   it wakes them with an IPI. A waiter spins only briefly -- a virtual CPU
   spinning for long steals the host CPU from the emulator thread that
   serves the devices (virtio-gpu flushes then time out). */
static volatile uint32_t g_bkl_sleepers;
static void lapic_send_ipi(uint32_t apic_id, uint32_t icr);

static void bkl_sleep_while_held(Cpu *c)
{
    uint32_t bit = 1u << c->id;
    __atomic_or_fetch(&g_bkl_sleepers, bit, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_bkl_owner, __ATOMIC_SEQ_CST) != -1 && c->tlb_asked == c->tlb_done)
        __asm__ volatile("sti; hlt; cli" ::: "memory");   /* the wake IPI, a TLB IPI or the tick */
    __atomic_and_fetch(&g_bkl_sleepers, ~bit, __ATOMIC_SEQ_CST);
    tlb_poll(c);
}

/* The lock free again (a full barrier: a waiter that went to sleep after
   it looked is in g_bkl_sleepers by then), and the sleepers woken. */
static void bkl_release_raw(void)
{
    bkl_account();
    __atomic_exchange_n(&g_bkl_owner, -1, __ATOMIC_SEQ_CST);
    uint32_t s = __atomic_load_n(&g_bkl_sleepers, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; s && i < g_cpu_count; i++)
        if (s & (1u << i)) lapic_send_ipi(g_cpus[i].apic_id, VEC_IPI_WAKE);
}

void bkl_lock(void)
{
    Cpu *c = this_cpu();
    int32_t me = (int32_t)c->id;
    if (c->current && c->current != c->idle) c->current->bkl = true;
    if (g_bkl_owner == me) return;
    if (__builtin_expect(g_lockdep, 0)) lockdep_sleep(NULL);   /* a spinning wait for whoever wants that spinlock */
    __atomic_add_fetch(&g_bkl_waiters, 1, __ATOMIC_RELAXED);
    bool rt = c->current && c->current->rt_prio;
    if (rt) __atomic_add_fetch(&g_bkl_rt, 1, __ATOMIC_RELAXED);
    uint32_t spins = 0;
    uint64_t w0 = __builtin_ia32_rdtsc();
    while ((!rt && __atomic_load_n(&g_bkl_rt, __ATOMIC_RELAXED)) || !bkl_try(me)) {
        /* Interrupts on while waiting: the holder may wait for the clock
           (the boot core's PIT tick: a millisecond sleep, a timeout) or
           for this core to flush its TLB. A handler that comes in finds
           the lock busy and leaves its work (include/wynland/smp.h). */
        while (__atomic_load_n(&g_bkl_owner, __ATOMIC_RELAXED) != -1 ||
               (!rt && __atomic_load_n(&g_bkl_rt, __ATOMIC_RELAXED))) {
            __asm__ volatile("sti; pause; cli" ::: "memory");
            tlb_poll(c);
            if (++spins >= 2000) {
                spins = 0;
                bkl_sleep_while_held(c);
            }
        }
    }
    bkl_took();
    if (rt) __atomic_sub_fetch(&g_bkl_rt, 1, __ATOMIC_RELAXED);
    w0 = __builtin_ia32_rdtsc() - w0;
    g_wait_cyc += w0;
    if (c->current) {
        Thread *t = c->current;
        t->bkl_wait_cyc += w0;
        if ((uint32_t)(w0 >> 10) > t->bkl_wait_top) { t->bkl_wait_top = (uint32_t)(w0 >> 10); t->bkl_wait_sys = (uint32_t)t->last_syscall; }
    }
    __atomic_sub_fetch(&g_bkl_waiters, 1, __ATOMIC_RELAXED);
}

void bkl_release_mine(void)
{
    if (this_cpu()->current) this_cpu()->current->bkl = false;
    if (g_bkl_owner != (int32_t)this_cpu()->id) return;
    {   /* the running thread ran off the bottom of its kernel stack */
        Thread *t = this_cpu()->current;
        if (t && t->stack_orig && t->stack_orig[0] != KSTACK_GUARD) {
            extern void uint_to_str(uint64_t val, char *buf);
            char b[24];
            serial_write_string("SMP: KERNEL STACK OVERFLOW, thread ");
            uint_to_str(t->id, b);
            serial_write_string(b);
            serial_write_string("\r\n");
            t->stack_orig[0] = KSTACK_GUARD;
        }
    }
    if (g_deferred_due) smp_run_deferred();
    bkl_release_raw();
}

void bkl_irq_leave(void)
{
    if (g_bkl_owner != (int32_t)this_cpu()->id) return;
    if (g_deferred_due) smp_run_deferred();
    bkl_release_raw();
}

bool bkl_drop(void)
{
    Cpu *c = this_cpu();
    if (g_bkl_owner != (int32_t)c->id) return false;
    if (c->current) c->current->bkl = false;
    if (g_deferred_due) smp_run_deferred();
    bkl_release_raw();
    return true;
}

bool bkl_take(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f));
    const bool mine = g_bkl_owner == (int32_t)this_cpu()->id;
    if (!mine) bkl_lock();
    if (f & 0x200) __asm__ volatile("sti");
    return !mine;
}

void bkl_retake(bool had)
{
    if (had) bkl_lock();
}

void bkl_switch_out(void)
{
    if (g_bkl_owner == (int32_t)this_cpu()->id) bkl_release_raw();
}

int bkl_irq_enter(void)
{
    int32_t me = (int32_t)this_cpu()->id;
    if (g_bkl_owner == me) return 0;
    if (!bkl_try(me)) return -1;
    bkl_took();
    return 1;
}

void bkl_relax(void)
{
    if (g_cpu_count <= 1) return;
    Cpu *c = this_cpu();
    if (g_bkl_owner != (int32_t)c->id) return;
    if (g_deferred_due) smp_run_deferred();
    if (!g_bkl_waiters) return;
    uint64_t f = irq_save();
    bkl_release_raw();
    /* long enough for a spinning core to see it free and take it */
    for (int i = 0; i < 200 && __atomic_load_n(&g_bkl_owner, __ATOMIC_RELAXED) == -1; i++)
        __builtin_ia32_pause();
    bkl_lock();
    irq_restore(f);
}

void smp_run_deferred(void)
{
    if (!__atomic_exchange_n(&g_deferred_due, 0, __ATOMIC_ACQ_REL)) return;
    extern void irq_deferred_work(void);
    irq_deferred_work();
}

/* ---- local APIC ----------------------------------------------------------- */

#define LAPIC_ID        0x020
#define LAPIC_TPR       0x080
#define LAPIC_EOI       0x0B0
#define LAPIC_SVR       0x0F0
#define LAPIC_ICR_LO    0x300
#define LAPIC_ICR_HI    0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERR   0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR 0x390
#define LAPIC_TIMER_DIV 0x3E0

#define LVT_MASKED      (1u << 16)
#define LVT_PERIODIC    (1u << 17)

static volatile uint32_t *g_lapic;     /* xAPIC: registers in memory */
static bool g_x2apic;                  /* x2APIC: registers as MSRs 0x800+ */
static uint32_t g_lapic_per_ms;        /* timer counts per ms (divide by 16) */

static uint32_t lapic_read(uint32_t reg)
{
    if (g_x2apic) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return g_lapic[reg / 4];
}

static void lapic_write(uint32_t reg, uint32_t v)
{
    if (g_x2apic) { wrmsr(0x800 + (reg >> 4), v); return; }
    g_lapic[reg / 4] = v;
}

void lapic_eoi(void)
{
    if (g_lapic || g_x2apic) lapic_write(LAPIC_EOI, 0);
}

static uint32_t lapic_id(void)
{
    uint32_t v = lapic_read(LAPIC_ID);
    return g_x2apic ? v : v >> 24;
}

static void lapic_send_ipi(uint32_t apic_id, uint32_t icr);

/* an NMI to a core (kernel/stallwatch.c): delivery mode NMI */
void smp_nmi_cpu(uint32_t cpu)
{
    if (cpu < g_cpu_count) lapic_send_ipi(g_cpus[cpu].apic_id, 0x400);
}

/* which core this is, by its APIC: for an NMI, which cannot trust GS */
uint32_t smp_cpu_by_apic(void)
{
    uint32_t a = lapic_id();
    for (uint32_t i = 0; i < g_cpu_count; i++) if (g_cpus[i].apic_id == a) return i;
    return MAX_CPUS;
}

/* The hardware watchdog (Linux's NMI watchdog): a performance counter of
   the core's own cycles raises an NMI every 2^31 of them, interrupts off
   or not. kernel/stallwatch.c then looks whether the core's 1 kHz tick
   still comes. Intel's architectural counters only (CPUID 0xA). */
#define LAPIC_LVT_PERF 0x340
#define WD_START       0x80000001u     /* (a counter write is sign-extended from 32 bits) */
bool nmi_watchdog_start(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a < 0xA || b != 0x756E6547u) return false;                  /* "Genu"ineIntel */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xA), "c"(0));
    if ((a & 0xFF) < 2 || !((a >> 8) & 0xFF) || (b & 1)) return false;
    wrmsr(0x38F, rdmsr(0x38F) & ~1ULL);
    wrmsr(0x186, 0);
    wrmsr(0xC1, WD_START);
    wrmsr(0x390, 1);                                                /* no old overflow */
    lapic_write(LAPIC_LVT_PERF, 0x400);                             /* delivered as an NMI */
    wrmsr(0x186, 0x3C | (3u << 16) | (1u << 20) | (1u << 22));      /* unhalted cycles, user + kernel, INT, on */
    wrmsr(0x38F, rdmsr(0x38F) | 1);
    return true;
}
/* in the NMI: was it that counter's? (again from the start then) */
bool nmi_watchdog_hit(void)
{
    if (!(rdmsr(0x38E) & 1)) return false;
    wrmsr(0xC1, WD_START);
    wrmsr(0x390, 1);
    lapic_write(LAPIC_LVT_PERF, 0x400);                             /* (the APIC masked it) */
    return true;
}
bool smp_gs_ok(uint32_t cpu) { return rdmsr(MSR_GS_BASE) == (uint64_t)(uintptr_t)&g_cpus[cpu]; }

static void lapic_send_ipi(uint32_t apic_id, uint32_t icr)
{
    uint64_t f = irq_save();
    if (g_x2apic) {
        wrmsr(0x830, ((uint64_t)apic_id << 32) | icr);
    } else {
        while (lapic_read(LAPIC_ICR_LO) & (1u << 12)) __builtin_ia32_pause();
        lapic_write(LAPIC_ICR_HI, apic_id << 24);
        lapic_write(LAPIC_ICR_LO, icr);
        while (lapic_read(LAPIC_ICR_LO) & (1u << 12)) __builtin_ia32_pause();
    }
    irq_restore(f);
}

/* This core's APIC on: the spurious vector, everything accepted. The boot
   core keeps its LINT0 (ExtINT from the PIC, how the legacy IRQs come in)
   and gets no APIC timer -- the PIT is its clock; the others mask LINT0/1
   and tick on their own APIC timer (preemption). */
static void lapic_setup(bool boot_core)
{
    if (g_x2apic) {
        uint64_t b = rdmsr(MSR_APIC_BASE);
        if ((b & (3u << 10)) != (3u << 10)) wrmsr(MSR_APIC_BASE, b | (3u << 10));
    }
    lapic_write(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lapic_write(LAPIC_TPR, 0);
    if (boot_core) return;
    lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT1, LVT_MASKED);
    lapic_write(LAPIC_LVT_ERR, LVT_MASKED);
    lapic_write(LAPIC_TIMER_DIV, 0x3);              /* divide by 16 */
    lapic_write(LAPIC_LVT_TIMER, LVT_PERIODIC | VEC_LAPIC_TIMER);
    lapic_write(LAPIC_TIMER_INIT, g_lapic_per_ms ? g_lapic_per_ms : 100000);
}

static void delay_ms(uint32_t ms)
{
    uint64_t t0 = timer_get_ms();
    while (timer_get_ms() - t0 < ms) __builtin_ia32_pause();
}

/* The local APIC's registers mapped (xAPIC) or switched to MSRs (x2APIC,
   when the firmware turned it on): once, by whichever comes first --
   lapic_clock_takeover() at boot, or smp_init() */
static void lapic_map(void)
{
    uint64_t apic_base = rdmsr(MSR_APIC_BASE);
    g_x2apic = (apic_base & (1u << 10)) != 0;
    if (!g_x2apic && !g_lapic) {
        uint64_t phys = apic_base & 0xFFFFF000ULL;
        g_lapic = (volatile uint32_t *)vmm_map_mmio(phys, PAGE_SIZE);
    }
}

static void log_num(const char *a, uint64_t v, const char *b);
static inline void port_out8(uint16_t p, uint8_t v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t port_in8(uint16_t p) { uint8_t v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

/* No ticking PIT (kernel/clock.c): the boot core's APIC timer every
   millisecond, on the PIT's own vector -- kernel/irq.c's IRQ0 path keeps
   the clock as before, and acknowledges it at the APIC (g_clock_lapic). */
bool g_clock_lapic;

bool lapic_clock_takeover(uint64_t tsc_hz)
{
    if (!tsc_hz) return false;
    lapic_map();
    lapic_write(LAPIC_SVR, 0x100 | VEC_SPURIOUS);
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_TIMER_DIV, 0x3);              /* divide by 16 */
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | VEC_LAPIC_TIMER);
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    uint64_t t0 = __builtin_ia32_rdtsc();
    while (__builtin_ia32_rdtsc() - t0 < tsc_hz / 100) __builtin_ia32_pause();   /* 10 ms */
    uint32_t left = lapic_read(LAPIC_TIMER_CUR);
    lapic_write(LAPIC_TIMER_INIT, 0);
    g_lapic_per_ms = (0xFFFFFFFFu - left) / 10;
    if (!g_lapic_per_ms) return false;
    port_out8(0x21, port_in8(0x21) | 1);             /* the PIC's IRQ0: nothing comes anyway */
    g_clock_lapic = true;
    lapic_write(LAPIC_LVT_TIMER, LVT_PERIODIC | 0x20);
    lapic_write(LAPIC_TIMER_INIT, g_lapic_per_ms);
    log_num("Clock: the boot core's APIC timer, ", g_lapic_per_ms, " counts/ms\r\n");
    return true;
}

/* The APIC timer's rate: known already (it is the clock), else against
   the TSC's known rate, else against the PIT's millisecond clock (the
   boot core's own timer, one-shot and masked, counting down meanwhile). */
static void lapic_calibrate(void)
{
    extern uint64_t g_tsc_hz;
    if (g_clock_lapic) return;
    if (g_tsc_hz) {
        lapic_write(LAPIC_TIMER_DIV, 0x3);
        lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | VEC_LAPIC_TIMER);
        lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
        uint64_t t0 = __builtin_ia32_rdtsc();
        while (__builtin_ia32_rdtsc() - t0 < g_tsc_hz / 20) __builtin_ia32_pause();   /* 50 ms */
        uint32_t left = lapic_read(LAPIC_TIMER_CUR);
        lapic_write(LAPIC_TIMER_INIT, 0);
        g_lapic_per_ms = (0xFFFFFFFFu - left) / 50;
        return;
    }
    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | VEC_LAPIC_TIMER);
    uint64_t t0 = timer_get_ms();
    while (timer_get_ms() == t0) __builtin_ia32_pause();     /* a tick edge */
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    delay_ms(50);
    uint32_t left = lapic_read(LAPIC_TIMER_CUR);
    lapic_write(LAPIC_TIMER_INIT, 0);
    g_lapic_per_ms = (0xFFFFFFFFu - left) / 50;
}

/* ---- TLB shootdown, the sending side ------------------------------------- */

void tlb_shootdown(void *pml4)
{
    if (g_cpu_count <= 1) return;
    Cpu *me = this_cpu();
    uint64_t f = irq_save();
    uint32_t pending = 0, want[MAX_CPUS];
    /* the page table writes before the look at which tables each core has
       loaded: a core that loads them after this (the scheduler switches
       without the kernel lock) reads the new entries */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        Cpu *c = &g_cpus[i];
        if (c == me || !c->online) continue;
        if (pml4 && c->cr3 != V2P(pml4)) continue;
        want[i] = __atomic_add_fetch(&c->tlb_asked, 1, __ATOMIC_ACQ_REL);
        pending |= 1u << i;
        lapic_send_ipi(c->apic_id, VEC_IPI_TLB);
    }
    uint64_t t0 = __builtin_ia32_rdtsc();
    while (pending) {
        for (uint32_t i = 0; i < g_cpu_count; i++)
            if ((pending & (1u << i)) && (int32_t)(__atomic_load_n(&g_cpus[i].tlb_done, __ATOMIC_ACQUIRE) - want[i]) >= 0)
                pending &= ~(1u << i);
        if (!pending) break;
        __builtin_ia32_pause();
        tlb_poll(me);         /* another core may be asking this one: both would wait with interrupts off */
        if (__builtin_ia32_rdtsc() - t0 > 4000000000ULL) {   /* > ~1 s: a core with interrupts off for good */
            serial_write_string("SMP: TLB shootdown: a core does not answer\r\n");
            break;
        }
    }
    irq_restore(f);
}

void smp_kick_cpu(uint32_t cpu)
{
    if (cpu < g_cpu_count) lapic_send_ipi(g_cpus[cpu].apic_id, VEC_IPI_WAKE);
}

void smp_kick_idle(void)
{
    if (g_cpu_count <= 1) return;
    Cpu *me = this_cpu();
    for (uint32_t i = 0; i < g_cpu_count; i++) {
        Cpu *c = &g_cpus[i];
        if (c != me && c->online && c->current == c->idle) {
            lapic_send_ipi(c->apic_id, VEC_IPI_WAKE);
            return;
        }
    }
}

/* ---- ACPI: which cores exist --------------------------------------------- */

/* ---- starting the other cores --------------------------------------------- */

extern char ap_trampoline_start[], ap_trampoline_end[];
extern char ap_tr_cr3[], ap_tr_stack[], ap_tr_cpu[], ap_tr_entry[];
#define TR_VAR(base, sym) (*(volatile uint64_t *)P2V((base) + ((uintptr_t)(sym) - (uintptr_t)ap_trampoline_start)))

/* What every core must have like the boot core (control registers, the
   FPU components, the PAT's write-combining slot). */
static uint64_t g_bsp_cr0, g_bsp_cr4, g_bsp_xcr0, g_bsp_pat;

extern void gdt_load_ap(uint32_t id);
extern void idt_load(void);
extern void syscall_init_cpu(void);
extern Thread *sched_new_ap_idle(void);
extern void sched_idle_loop_ap(void) __attribute__((noreturn));
extern void gdt_update_tss_rsp0(uint64_t rsp0);

/* Do the cores' TSCs agree? The scheduler's clock is one rdtsc baseline
   for all of them (kernel/sched.c); on the laptop a thread's ready ->
   running time read ~200 ms negative, as if a core were that far behind.
   Each AP, once online, answers the boot core's pings with its TSC; the
   round trip's midpoint gives the offset, which the scheduler's clock
   takes off that core's TSC (g_tsc_off). The TSC itself is left alone:
   writing TSC_ADJUST (MSR 0x3B) to match the boot core's left the laptop
   unable to boot. */
static bool g_tsc_adjust;                             /* CPUID.7.0:EBX[1] */
static uint64_t g_bsp_tsc_adjust;
static volatile int64_t g_tsc_adjust_seen[MAX_CPUS];  /* each AP's (logged by the BSP) */
static volatile int64_t g_tsc_skew[MAX_CPUS];         /* AP's TSC minus the boot core's, cycles */
static volatile uint32_t g_ts_flag;                   /* 1: the boot core asks; 2: the AP answered */
static volatile uint64_t g_ts_ap;
#define TS_ROUNDS 16

static void tsc_adjust_probe(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    if (a < 7) return;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    if (!(b & (1u << 1))) return;
    g_tsc_adjust = true;
    g_bsp_tsc_adjust = rdmsr(0x3B);
}

void ap_main(Cpu *c) __attribute__((noreturn));
void ap_main(Cpu *c)
{
    if (g_tsc_adjust) g_tsc_adjust_seen[c->id] = (int64_t)rdmsr(0x3B);
    extern bool g_tsc_aux;
    if (g_tsc_aux) wrmsr(0xC0000103, c->id);          /* TSC_AUX: which core (kernel/sched.c rdtsc_now) */
    smp_set_gs(c);
    __asm__ volatile("mov %0, %%cr0" :: "r"(g_bsp_cr0));
    __asm__ volatile("mov %0, %%cr4" :: "r"(g_bsp_cr4));
    if (g_fpu_xsave)
        __asm__ volatile("xsetbv" :: "c"(0), "a"((uint32_t)g_bsp_xcr0), "d"((uint32_t)(g_bsp_xcr0 >> 32)));
    wrmsr(MSR_PAT, g_bsp_pat);
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1 | (g_page_nx_bit ? (1ULL << 11) : 0));

    gdt_load_ap(c->id);
    smp_set_gs(c);                     /* the segment reload cleared GS's base */
    idt_load();
    syscall_init_cpu();

    PageTable *k = vmm_get_kernel_pml4();
    c->cr3 = V2P(k);
    __asm__ volatile("mov %0, %%cr3" :: "r"(c->cr3) : "memory");

    __asm__ volatile("fninit");
    uint32_t mxcsr = 0x1F80;
    __asm__ volatile("ldmxcsr %0" :: "m"(mxcsr));

    Thread *idle = c->idle;
    c->current = idle;
    c->fx_user = thread_fx_user(idle);
    gdt_update_tss_rsp0(((uint64_t)(uintptr_t)idle->stack_orig + THREAD_STACK_SIZE) & ~0xFULL);

    lapic_setup(false);
    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
    for (int r = 0; r < TS_ROUNDS; r++) {             /* the boot core's pings (smp_init) */
        uint64_t t0 = __builtin_ia32_rdtsc();
        while (__atomic_load_n(&g_ts_flag, __ATOMIC_ACQUIRE) != 1)
            if (__builtin_ia32_rdtsc() - t0 > 300000000ULL) goto ts_done;   /* ~0.1 s: it gave up */
        g_ts_ap = __builtin_ia32_rdtsc();
        __atomic_store_n(&g_ts_flag, 2, __ATOMIC_RELEASE);
    }
ts_done:
    sched_idle_loop_ap();
}

/* Two free pages below 1 MB (the SIPI vector addresses 4 KB pages there;
   the kernel's physical allocator never hands out the first megabyte):
   the start-up code, and a copy of the kernel's PML4 a 32-bit CR3 load
   can reach. */
static uint64_t low_free_page(BootInfo *bi, uint64_t after)
{
    MemoryRegion *r = (MemoryRegion *)(uintptr_t)bi->mmap_addr;
    for (uint64_t a = after; a < 0x9F000; a += PAGE_SIZE) {
        for (uint32_t i = 0; i < bi->mmap_entries; i++)
            if (r[i].type == MEMORY_USABLE && a >= r[i].base && a + PAGE_SIZE <= r[i].base + r[i].size)
                return a;
    }
    return 0;
}

static void log_num(const char *a, uint64_t v, const char *b)
{
    char buf[24];
    serial_write_string(a);
    uint_to_str(v, buf);
    serial_write_string(buf);
    serial_write_string(b);
}

/* after the APs are up: what their TSC offsets were (the log) */
void smp_tsc_report(void)
{
    if (!g_tsc_adjust) { serial_write_string("SMP: no TSC_ADJUST\r\n"); return; }
    extern void uint_to_hex(uint64_t v, char *buf);
    char b[20];
    serial_write_string("SMP: TSC_ADJUST boot core ");
    uint_to_hex(g_bsp_tsc_adjust, b); serial_write_string(b);
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        serial_write_string(i == 1 ? ", the others had " : " ");
        uint_to_hex((uint64_t)g_tsc_adjust_seen[i], b); serial_write_string(b);
    }
    extern uint64_t g_tsc_hz;
    int64_t per_us = (int64_t)(g_tsc_hz / 1000000 ? g_tsc_hz / 1000000 : 1);
    serial_write_string("\r\nSMP: TSC skew to the boot core (taken off the clock), us:");
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        int64_t us = g_tsc_skew[i] / per_us;
        serial_write_string(us < 0 ? " -" : " +");
        uint_to_str((uint64_t)(us < 0 ? -us : us), b); serial_write_string(b);
    }
    serial_write_string("\r\n");
}

void smp_init(BootInfo *bi)
{
    tsc_adjust_probe();
    sched_clock_calibrate();      /* the scheduler's clock (kernel/sched.c) */
    lapic_map();
    Cpu *bsp = &g_cpus[0];
    bsp->apic_id = lapic_id();
    bsp->online = true;
    lapic_setup(true);

    const uint8_t *madt = (const uint8_t *)acpi_find_table("APIC");
    if (!madt) {
        serial_write_string("SMP: no ACPI MADT, one core\r\n");
        return;
    }

    uint64_t tramp = low_free_page(bi, 0x1000);
    uint64_t pml4c = tramp ? low_free_page(bi, tramp + PAGE_SIZE) : 0;
    uint64_t tr_len = (uint64_t)(ap_trampoline_end - ap_trampoline_start);
    if (!tramp || !pml4c || tr_len > PAGE_SIZE) {
        serial_write_string("SMP: no low memory for the start-up code, one core\r\n");
        return;
    }
    /* the start-up code turns paging on while running at its physical
       address: the kernel's PML4 (and so the copy) maps that page at
       itself -- the kernel's own, not any process's (their lower half is
       theirs alone) */
    PageTable *k = vmm_get_kernel_pml4();
    vmm_map_page(k, tramp, tramp, PAGE_WRITE);       /* executable, identity */
    memcpy(P2V(tramp), ap_trampoline_start, tr_len);
    memcpy(P2V(pml4c), k, PAGE_SIZE);
    TR_VAR(tramp, ap_tr_cr3) = pml4c;
    TR_VAR(tramp, ap_tr_entry) = (uint64_t)(uintptr_t)ap_main;

    __asm__ volatile("mov %%cr0, %0" : "=r"(g_bsp_cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(g_bsp_cr4));
    if (g_fpu_xsave) {
        uint32_t lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        g_bsp_xcr0 = ((uint64_t)hi << 32) | lo;
    }
    g_bsp_pat = rdmsr(MSR_PAT);

    lapic_calibrate();
    log_num("SMP: APIC timer ", g_lapic_per_ms, " counts/ms\r\n");

    uint32_t len = *(const uint32_t *)(madt + 4);
    for (uint32_t off = 44; off + 2 <= len; off += madt[off + 1]) {
        if (madt[off + 1] < 2) break;
        uint32_t apic, flags;
        if (madt[off] == 0) {                       /* processor local APIC */
            apic = madt[off + 3];
            flags = *(const uint32_t *)(madt + off + 4);
        } else if (madt[off] == 9) {                /* processor local x2APIC */
            apic = *(const uint32_t *)(madt + off + 4);
            flags = *(const uint32_t *)(madt + off + 8);
        } else continue;
        if (!(flags & 3) || apic == bsp->apic_id) continue;   /* neither enabled nor startable */
        if (g_cpu_count >= MAX_CPUS) break;

        uint32_t n = g_cpu_count;
        Cpu *c = &g_cpus[n];
        c->self = c;
        c->id = n;
        c->apic_id = apic;
        c->idle = sched_new_ap_idle();
        if (!c->idle) break;
        TR_VAR(tramp, ap_tr_stack) = ((uint64_t)(uintptr_t)c->idle->stack_orig + THREAD_STACK_SIZE) & ~0xFULL;
        TR_VAR(tramp, ap_tr_cpu) = (uint64_t)(uintptr_t)c;
        __sync_synchronize();

        lapic_send_ipi(apic, 0x4500);                       /* INIT */
        delay_ms(10);
        lapic_send_ipi(apic, 0x4600 | (uint32_t)(tramp >> 12));   /* SIPI */
        delay_ms(2);
        if (!c->online) lapic_send_ipi(apic, 0x4600 | (uint32_t)(tramp >> 12));
        for (int i = 0; i < 500 && !c->online; i++) delay_ms(1);
        if (!c->online) {
            log_num("SMP: core with APIC id ", apic, " did not start\r\n");
            continue;
        }
        /* This thread is not tied to the boot core: a core brought up a
           moment ago may have taken it from the run queue (it waits with
           interrupts on). Its TSC then is what the pings are timed by, so
           that core's own offset goes on top -- without it cores 2 and 3
           came out "+0" against core 1, ran ~198 ms ahead of the boot core
           and the whole desktop stuttered, in some boots only. Interrupts
           off: no move in the middle of a ping. */
        extern int64_t g_tsc_off[];
        uint64_t best = ~0ULL;
        for (int r = 0; r < TS_ROUNDS; r++) {         /* ping it (ap_main answers) */
            uint64_t fl = irq_save();
            uint32_t me = this_cpu()->id;
            if (r == 0 && me) log_num("SMP: the boot thread times the pings on core ", me, "\r\n");
            __atomic_store_n(&g_ts_flag, 0, __ATOMIC_RELEASE);
            uint64_t t0 = __builtin_ia32_rdtsc();
            __atomic_store_n(&g_ts_flag, 1, __ATOMIC_RELEASE);
            while (__atomic_load_n(&g_ts_flag, __ATOMIC_ACQUIRE) != 2)
                if (__builtin_ia32_rdtsc() - t0 > 30000000ULL) break;       /* ~10 ms */
            uint64_t t1 = __builtin_ia32_rdtsc();
            if (__atomic_load_n(&g_ts_flag, __ATOMIC_ACQUIRE) == 2 && t1 - t0 < best) {
                best = t1 - t0;
                g_tsc_skew[n] = (int64_t)(g_ts_ap - (t0 + (t1 - t0) / 2)) + g_tsc_off[me];
            }
            irq_restore(fl);
        }
        __atomic_store_n(&g_ts_flag, 0, __ATOMIC_RELEASE);
        if (best != ~0ULL) {
            __atomic_store_n(&g_tsc_off[n], g_tsc_skew[n], __ATOMIC_RELEASE);
        }
        __atomic_store_n(&g_cpu_count, n + 1, __ATOMIC_RELEASE);
    }
    log_num("SMP: ", g_cpu_count, g_cpu_count == 1 ? " core\r\n" : " cores online\r\n");
}
