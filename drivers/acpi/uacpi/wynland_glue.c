/*
 * WynlandOS - uACPI's kernel API: the AML interpreter (drivers/acpi/uacpi,
 * MIT, github.com/uACPI/uACPI) on this kernel.
 *
 * It runs in a thread of its own ("acpi"): the namespace is loaded and
 * initialised there, after the boot, so a firmware method that hangs or
 * spins holds up nothing else; then the same thread is the SCI's (polled
 * every 20 ms: the kernel routes no legacy interrupt but the timer, the
 * keyboard and the mouse) and runs the deferred work -- GPE methods,
 * Notify()s.
 *
 * This file sees only uACPI's headers: the kernel's own types.h defines
 * uint64_t as unsigned long long, <stdint.h> as unsigned long, and the two
 * cannot meet in one file. The kernel functions used are declared here,
 * with the same ABI.
 *
 * boot.cfg uacpi=0: not started (the tables are still parsed:
 * drivers/acpi/acpi.c).
 */
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>
#include <uacpi/event.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/status.h>
#include <uacpi/context.h>

typedef unsigned long long u64k;

extern void serial_write_string(const char *s);
extern void uint_to_str(u64k v, char *b);
extern void uint_to_hex(u64k v, char *b);
extern void *kmalloc(u64k size);
extern void kfree(void *p);
extern void *sched_current(void);
extern u64k sched_clock_ns(void);
extern void sched_sleep_ms(u64k ms);
extern void *thread_create(void (*entry)(void *), void *arg);
extern u64k acpi_rsdp_phys(void);
extern void *acpi_phys_map(u64k addr, u64k len);
extern _Bool acpi_pci_cfg_rw(unsigned short seg, unsigned char bus, unsigned char dev,
                             unsigned char fn, unsigned short off, int width,
                             unsigned int *val, _Bool write);

static void say(const char *s) { serial_write_string(s); }
static void say_dec(u64k v) { char b[24]; uint_to_str(v, b); serial_write_string(b); }

/* ---- the kernel API ------------------------------------------------------ */

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out)
{
    u64k r = acpi_rsdp_phys();
    if (!r) return UACPI_STATUS_NOT_FOUND;
    *out = r;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) { return acpi_phys_map(addr, len); }
void uacpi_kernel_unmap(void *addr, uacpi_size len) { (void)addr; (void)len; }   /* (kept mapped) */

void uacpi_kernel_log(uacpi_log_level lvl, const uacpi_char *msg)
{
    if (lvl > UACPI_LOG_TRACE) return;   /* (trace: only after the start, see acpi_thread()) */
    if (lvl == UACPI_LOG_TRACE) {
        /* of the trace, the GPEs and the events: not every field access
           and global-lock round of every method (hundreds a second) */
        static const char *const noise[] = { "global lock", "read from [", "write to [", 0 };
        for (int i = 0; noise[i]; i++)
            for (const char *p = msg; *p; p++) {
                const char *a = p, *b = noise[i];
                while (*b && *a == *b) { a++; b++; }
                if (!*b) return;
            }
    }
    say(lvl == UACPI_LOG_ERROR ? "uACPI error: " : lvl == UACPI_LOG_WARN ? "uACPI warn: " : "uACPI: ");
    say(msg);   /* (ends with "\n") */
}

void *uacpi_kernel_alloc(uacpi_size size) { return kmalloc(size ? size : 1); }
void *uacpi_kernel_alloc_zeroed(uacpi_size size)
{
    unsigned char *p = kmalloc(size ? size : 1);
    if (p) for (uacpi_size i = 0; i < size; i++) p[i] = 0;
    return p;
}
void uacpi_kernel_free(void *mem) { if (mem) kfree(mem); }

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) { return sched_clock_ns(); }
void uacpi_kernel_stall(uacpi_u8 usec)
{
    u64k end = sched_clock_ns() + (u64k)usec * 1000;
    while (sched_clock_ns() < end) __asm__ volatile("pause");
}
void uacpi_kernel_sleep(uacpi_u64 msec) { sched_sleep_ms(msec ? msec : 1); }

/* PCI configuration space: the handle is the address, packed */
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle *out)
{
    *out = (uacpi_handle)(((uacpi_uintptr)a.segment << 16 | (uacpi_uintptr)a.bus << 8 |
                           (uacpi_uintptr)a.device << 3 | a.function) + 1);
    return UACPI_STATUS_OK;
}
void uacpi_kernel_pci_device_close(uacpi_handle h) { (void)h; }

static uacpi_status pci_rw(uacpi_handle h, uacpi_size off, int w, unsigned int *v, _Bool wr)
{
    uacpi_uintptr a = (uacpi_uintptr)h - 1;
    if (!acpi_pci_cfg_rw((unsigned short)(a >> 16), (unsigned char)(a >> 8), (unsigned char)((a >> 3) & 31),
                         (unsigned char)(a & 7), (unsigned short)off, w, v, wr))
        return UACPI_STATUS_INVALID_ARGUMENT;
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_pci_read8(uacpi_handle h, uacpi_size o, uacpi_u8 *v)
{ unsigned int x = 0xFF; uacpi_status s = pci_rw(h, o, 1, &x, 0); *v = (uacpi_u8)x; return s; }
uacpi_status uacpi_kernel_pci_read16(uacpi_handle h, uacpi_size o, uacpi_u16 *v)
{ unsigned int x = 0xFFFF; uacpi_status s = pci_rw(h, o, 2, &x, 0); *v = (uacpi_u16)x; return s; }
uacpi_status uacpi_kernel_pci_read32(uacpi_handle h, uacpi_size o, uacpi_u32 *v)
{ unsigned int x = 0xFFFFFFFFu; uacpi_status s = pci_rw(h, o, 4, &x, 0); *v = x; return s; }
uacpi_status uacpi_kernel_pci_write8(uacpi_handle h, uacpi_size o, uacpi_u8 v)
{ unsigned int x = v; return pci_rw(h, o, 1, &x, 1); }
uacpi_status uacpi_kernel_pci_write16(uacpi_handle h, uacpi_size o, uacpi_u16 v)
{ unsigned int x = v; return pci_rw(h, o, 2, &x, 1); }
uacpi_status uacpi_kernel_pci_write32(uacpi_handle h, uacpi_size o, uacpi_u32 v)
{ unsigned int x = v; return pci_rw(h, o, 4, &x, 1); }

/* port I/O: the handle is the base port, plus one (never NULL) */
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle *out)
{
    if (base + len > 0x10000) return UACPI_STATUS_INVALID_ARGUMENT;
    *out = (uacpi_handle)(uacpi_uintptr)(base + 1);
    return UACPI_STATUS_OK;
}
void uacpi_kernel_io_unmap(uacpi_handle h) { (void)h; }
#define PORT(h, o) ((uacpi_u16)((uacpi_uintptr)(h) - 1 + (o)))
uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size o, uacpi_u8 *v)
{ __asm__ volatile("inb %1, %0" : "=a"(*v) : "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size o, uacpi_u16 *v)
{ __asm__ volatile("inw %1, %0" : "=a"(*v) : "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size o, uacpi_u32 *v)
{ __asm__ volatile("inl %1, %0" : "=a"(*v) : "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size o, uacpi_u8 v)
{ __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size o, uacpi_u16 v)
{ __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size o, uacpi_u32 v)
{ __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(PORT(h, o))); return UACPI_STATUS_OK; }

/* interrupts and spinlocks (an IRQ handler may take them: signal_semaphore) */
static inline unsigned long irq_save(void)
{
    unsigned long f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void irq_restore(unsigned long f) { if (f & 0x200) __asm__ volatile("sti" ::: "memory"); }

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) { return irq_save(); }
void uacpi_kernel_restore_interrupts(uacpi_interrupt_state s) { irq_restore(s); }

typedef struct { volatile int v; } GlueSpin;
uacpi_handle uacpi_kernel_create_spinlock(void) { return uacpi_kernel_alloc_zeroed(sizeof(GlueSpin)); }
void uacpi_kernel_free_spinlock(uacpi_handle h) { uacpi_kernel_free(h); }
uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle h)
{
    GlueSpin *l = h;
    unsigned long f = irq_save();
    while (__atomic_exchange_n(&l->v, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    return f;
}
void uacpi_kernel_unlock_spinlock(uacpi_handle h, uacpi_cpu_flags f)
{
    __atomic_store_n(&((GlueSpin *)h)->v, 0, __ATOMIC_RELEASE);
    irq_restore(f);
}

/* semaphores: a count; a waiter tries, then sleeps a millisecond and tries
   again (uACPI's waits are rare and short: its own locks, Acquire(),
   Wait()). Signalling never sleeps -- an interrupt may do it. */
typedef struct { volatile int units; } GlueSem;
uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial)
{
    GlueSem *s = uacpi_kernel_alloc_zeroed(sizeof *s);
    if (s) s->units = (int)initial;
    return s;
}
void uacpi_kernel_free_semaphore(uacpi_handle h) { uacpi_kernel_free(h); }
static _Bool sem_try(GlueSem *s)
{
    int u = __atomic_load_n(&s->units, __ATOMIC_ACQUIRE);
    while (u > 0)
        if (__atomic_compare_exchange_n(&s->units, &u, u - 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}
uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 timeout)
{
    GlueSem *s = h;
    if (sem_try(s)) return UACPI_STATUS_OK;
    if (!timeout) return UACPI_STATUS_TIMEOUT;
    u64k end = sched_clock_ns() + (u64k)timeout * 1000000ull;
    for (;;) {
        sched_sleep_ms(1);
        if (sem_try(s)) return UACPI_STATUS_OK;
        if (timeout != 0xFFFF && sched_clock_ns() >= end) return UACPI_STATUS_TIMEOUT;
    }
}
void uacpi_kernel_signal_semaphore(uacpi_handle h) { __atomic_fetch_add(&((GlueSem *)h)->units, 1, __ATOMIC_RELEASE); }

uacpi_thread_id uacpi_kernel_get_thread_id(void) { return (uacpi_thread_id)sched_current(); }

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *r)
{
    if (r->type == UACPI_FIRMWARE_REQUEST_TYPE_FATAL) {
        char b[24];
        say("uACPI: the firmware's Fatal(): type ");
        uint_to_hex(r->fatal.type, b); say(b);
        say(" code "); uint_to_hex(r->fatal.code, b); say(b);
        say("\n");
    }
    return UACPI_STATUS_OK;
}

/* the SCI: polled by the acpi thread (no legacy interrupt routing) */
static uacpi_interrupt_handler g_sci;
static uacpi_handle g_sci_ctx;
static uacpi_u32 g_sci_irq;
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler h,
                                                    uacpi_handle ctx, uacpi_handle *out)
{
    g_sci_irq = irq;
    g_sci_ctx = ctx;
    __atomic_store_n(&g_sci, h, __ATOMIC_RELEASE);
    *out = (uacpi_handle)(uacpi_uintptr)(irq + 1);
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler h, uacpi_handle irq)
{
    (void)h; (void)irq;
    __atomic_store_n(&g_sci, (uacpi_interrupt_handler)0, __ATOMIC_RELEASE);
    return UACPI_STATUS_OK;
}

/* deferred work: a ring the acpi thread runs */
#define WORK_RING 64
static struct { uacpi_work_handler fn; uacpi_handle ctx; } g_work[WORK_RING];
static unsigned g_work_head, g_work_tail;   /* head: next to run; tail: next free */
static GlueSpin g_work_lock;
static volatile int g_work_running;
static void *g_acpi_thread;

uacpi_handle uacpi_kernel_create_work_item(void) { return (uacpi_handle)1; }
void uacpi_kernel_free_work_item(uacpi_handle h) { (void)h; }
void uacpi_kernel_schedule_work(uacpi_work_type t, uacpi_handle item, uacpi_work_handler fn, uacpi_handle ctx)
{
    (void)t; (void)item;
    uacpi_cpu_flags f = uacpi_kernel_lock_spinlock(&g_work_lock);
    if (g_work_tail - g_work_head < WORK_RING) {
        g_work[g_work_tail % WORK_RING].fn = fn;
        g_work[g_work_tail % WORK_RING].ctx = ctx;
        g_work_tail++;
    } else {
        say("uACPI: the work ring is full, a GPE/Notify dropped\n");
    }
    uacpi_kernel_unlock_spinlock(&g_work_lock, f);
}
static _Bool run_one_work(void)
{
    uacpi_cpu_flags f = uacpi_kernel_lock_spinlock(&g_work_lock);
    if (g_work_head == g_work_tail) { uacpi_kernel_unlock_spinlock(&g_work_lock, f); return 0; }
    uacpi_work_handler fn = g_work[g_work_head % WORK_RING].fn;
    uacpi_handle ctx = g_work[g_work_head % WORK_RING].ctx;
    g_work_head++;
    g_work_running = 1;
    uacpi_kernel_unlock_spinlock(&g_work_lock, f);
    u64k t0 = sched_clock_ns();
    fn(ctx);
    u64k ms = (sched_clock_ns() - t0) / 1000000;
    if (ms >= 100) { say("uACPI: a GPE/Notify took "); say_dec(ms); say(" ms\n"); }
    g_work_running = 0;
    return 1;
}
uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    if (sched_current() == g_acpi_thread) { while (run_one_work()) {} return UACPI_STATUS_OK; }
    while (__atomic_load_n(&g_work_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_work_tail, __ATOMIC_ACQUIRE) ||
           g_work_running)
        sched_sleep_ms(1);
    return UACPI_STATUS_OK;
}

/* ---- the thread ---------------------------------------------------------- */

extern void wyn_ec_after_load(void);     /* wynland_ec.c */
extern void wyn_ec_after_init(void);
extern void wyn_power_report(void);
extern void wyn_power_start(void);       /* wynland_power.c */
extern void wyn_power_poll(void);

static _Bool g_uacpi_up;
_Bool uacpi_ready(void) { return g_uacpi_up; }

static uacpi_iteration_decision show_device(void *what, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(node);
    uacpi_u32 sta = 0;
    uacpi_eval_sta(node, &sta);
    say("uACPI:   "); say((const char *)what); say(" "); say(path ? path : "?");
    say(sta & 1 ? " (present)" : " (absent)");
    say("\n");
    if (path) uacpi_free_absolute_path(path);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static _Bool step(const char *what, uacpi_status st)
{
    if (st == UACPI_STATUS_OK) return 1;
    say("uACPI: "); say(what); say(" failed: "); say(uacpi_status_to_string(st)); say("\n");
    return 0;
}

static void acpi_thread(void *arg)
{
    (void)arg;
    g_acpi_thread = sched_current();
    /* interrupts on: a kernel thread starts with them off, and loading the
       tables (or a slow method later) stopped the boot core's clock */
    __asm__ volatile("sti" ::: "memory");
    sched_sleep_ms(2000);                 /* (after the drivers' bring-up) */
    u64k t0 = sched_clock_ns();
    say("uACPI: loading the namespace (the DSDT, the SSDTs)\n");
    if (!step("initialize", uacpi_initialize(0))) return;
    if (!step("namespace load", uacpi_namespace_load())) return;
    wyn_ec_after_load();                  /* (_INI and _REG read the EC) */
    if (!step("namespace initialize", uacpi_namespace_initialize())) return;
    wyn_ec_after_init();
    step("GPE initialization", uacpi_finalize_gpe_initialization());
    g_uacpi_up = 1;
    say("uACPI: up in "); say_dec((sched_clock_ns() - t0) / 1000000); say(" ms, SCI ");
    say_dec(g_sci_irq); say(g_sci ? " (polled)\n" : " (none)\n");

    static const struct { const char *hid, *what; } want[] = {
        { "PNP0C09", "embedded controller" },
        { "PNP0C0A", "battery" },
        { "ACPI0003", "AC adapter" },
        { "PNP0C0D", "lid" },
        { "PNP0C0C", "power button" },
        { "PNP0C0E", "sleep button" },
        { "ACPI000E", "wake timer" },
        { "INT33D5", "Intel HID events" },
        { "INTC1051", "Intel HID events" },
        { "PNP0C14", "WMI" },
    };
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        uacpi_find_devices(want[i].hid, show_device, (void *)want[i].what);
    wyn_power_report();
    wyn_power_start();                    /* the files: power_supply, the lid, /dev/acpi, the profile */
    /* from here on uACPI's trace lines too: which GPE ran which method,
       the fixed events -- what the firmware did before a hang */
    uacpi_context_set_log_level(UACPI_LOG_TRACE);

    u64k next_report = sched_clock_ns() + 300000000000ull;
    for (;;) {
        if (sched_clock_ns() >= next_report) {   /* every 5 minutes: the battery on the log */
            next_report = sched_clock_ns() + 300000000000ull;
            wyn_power_report();
        }
        uacpi_interrupt_handler h = __atomic_load_n(&g_sci, __ATOMIC_ACQUIRE);
        if (h) {
            unsigned long f = irq_save();   /* (as from an interrupt) */
            u64k t0 = sched_clock_ns();
            h(g_sci_ctx);
            u64k us = (sched_clock_ns() - t0) / 1000;
            irq_restore(f);
            if (us >= 20000) { say("uACPI: the SCI handler took "); say_dec(us / 1000); say(" ms\n"); }
        }
        while (run_one_work()) {}
        wyn_power_poll();
        sched_sleep_ms(20);
    }
}

static _Bool cfg_line(const char *cfg, const char *line)
{
    for (const char *p = cfg; *p; p++) {
        if (p != cfg && p[-1] != '\n') continue;
        const char *a = p, *b = line;
        while (*b && *a == *b) { a++; b++; }
        if (!*b && (*a == '\n' || *a == '\r' || !*a)) return 1;
    }
    return 0;
}

void uacpi_start(const char *cfg)
{
    if (cfg_line(cfg, "uacpi=0")) { say("uACPI: off (boot.cfg uacpi=0)\n"); return; }
    if (!acpi_rsdp_phys()) return;
    extern void wyn_power_config(int asus);   /* wynland_power.c: ASUS's WMI */
    wyn_power_config(!cfg_line(cfg, "asuswmi=0"));   /* (on unless asuswmi=0: its INIT came back fine on the laptop) */
    thread_create(acpi_thread, 0);
}

/* Before powering off, when uACPI is up: the firmware's _PTS(5) ("prepare
   to sleep"), as Linux and Windows run it -- laptops save things there,
   turn off a charging light. Returns false: the kernel's S5 follows
   (kernel/main.c, sys_poweroff()). */
#include <uacpi/sleep.h>
_Bool uacpi_poweroff(void)
{
    if (!g_uacpi_up) return 0;
    unsigned long fl;
    __asm__ volatile("pushfq; pop %0" : "=r"(fl));
    say(fl & 0x200 ? "uACPI: powering off (S5)\n" : "uACPI: powering off (S5), interrupts off\n");
    uacpi_status st = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
    if (st != UACPI_STATUS_OK) { say("uACPI: _PTS(5): "); say(uacpi_status_to_string(st)); say("\n"); }
    /* S5 itself: the kernel's own writes (drivers/acpi/acpi.c,
       acpi_poweroff()). uACPI's uacpi_enter_sleep_state() takes its event
       locks first, and from reboot(2) -- interrupts off --
       it never came back (QEMU stayed on). */
    say("uACPI: _PTS done\n");
    return 0;
}
