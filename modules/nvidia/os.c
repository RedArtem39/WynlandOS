/*
 * WynlandOS - nvidia.ko: the core's os_* functions: memory, strings, time,
 * locks, the running thread, facts about the machine
 * (NVIDIA's own for Linux: kernel-open/nvidia/os-interface.c)
 */
#include "canopy.h"
#include <wynland/process.h>
#include <wynland/usercopy.h>
#include <wynland/random.h>
#include <wynland/rtc.h>

NvU64  os_page_size  = 4096;
NvU64  os_max_page_size = 4096ull << 10;
NvU64  os_page_mask  = ~0xFFFull;
NvU8   os_page_shift = 12;
NvBool os_cc_enabled, os_cc_sev_snp_enabled, os_cc_sme_enabled, os_cc_snp_vtom_enabled, os_cc_tdx_enabled;
NvBool os_tdisp_enabled, os_dma_buf_enabled, os_imex_channel_is_supported;
nv_cap_t *nvidia_caps_root;

NvCpu g_nvcpu[MAX_CPUS];

bool nv_atomic(void)
{
    const Cpu *c = this_cpu();
    return !c->current || c->current == c->idle || g_nvcpu[c->id].depth || g_nvcpu[c->id].isr;
}

/* ---- memory (os_alloc_mem(): mem.c) ------------------------------------------------------------- */

void *os_mem_copy(void *d, const void *s, NvU32 n) { return memcpy(d, s, n); }
void *os_mem_set(void *d, NvU8 c, NvU32 n) { return memset(d, c, n); }
NvS32 os_mem_cmp(const NvU8 *a, const NvU8 *b, NvU32 n)
{
    for (; n; n--, a++, b++) if (*a != *b) return *a - *b;
    return 0;
}

NV_STATUS os_memcpy_from_user(void *d, const void *s, NvU32 n) { return copy_from_user(d, s, n) ? NV_ERR_INVALID_ADDRESS : NV_OK; }
NV_STATUS os_memcpy_to_user(void *d, const void *s, NvU32 n)   { return copy_to_user(d, s, n) ? NV_ERR_INVALID_ADDRESS : NV_OK; }

/* ---- strings ------------------------------------------------------------ */

NvU32 os_string_length(const char *s) { NvU32 n = 0; while (s[n]) n++; return n; }
char *os_string_copy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) { } return r; }
NvS32 os_string_compare(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
NvU32 os_strtoul(const char *s, char **end, NvU32 base)
{
    while (*s == ' ' || *s == '\t') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x') { s += 2; base = 16; }
    else if (!base) base = *s == '0' ? 8 : 10;
    NvU32 v = 0;
    for (;; s++) {
        NvU32 d = *s >= '0' && *s <= '9' ? (NvU32)(*s - '0') : (*s | 32) >= 'a' && (*s | 32) <= 'z' ? (NvU32)((*s | 32) - 'a' + 10) : 99;
        if (d >= base) break;
        v = v * base + d;
    }
    if (end) *end = (char *)s;
    return v;
}

/* printf as the core uses it: no floating point. Returns the whole length,
   like vsnprintf(). */
int nv_format(char *out, size_t cap, const char *fmt, va_list ap)
{
    size_t n = 0;
#define PUT(c) do { if (n + 1 < cap) out[n] = (c); n++; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') { PUT(*fmt); continue; }
        bool left = false, zero = false, alt = false;
        char sign = 0;
        for (fmt++;; fmt++) {
            if (*fmt == '-') left = true;
            else if (*fmt == '0') zero = true;
            else if (*fmt == '#') alt = true;
            else if (*fmt == '+') sign = '+';
            else if (*fmt == ' ') { if (!sign) sign = ' '; }
            else break;
        }
        int width = 0, prec = -1, size = 0;
        if (*fmt == '*') { width = va_arg(ap, int); if (width < 0) { left = true; width = -width; } fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') {
            prec = 0; fmt++;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        for (;; fmt++) {
            if (*fmt == 'l' || *fmt == 'z' || *fmt == 'j' || *fmt == 't' || *fmt == 'q' || *fmt == 'L') size = 8;
            else if (*fmt == 'h') size = size == 2 ? 1 : 2;
            else break;
        }
        char c = *fmt;
        if (!c) break;
        if (c == '%') { PUT('%'); continue; }
        if (c == 'c') {
            char ch = (char)va_arg(ap, int);
            for (int i = 1; !left && i < width; i++) PUT(' ');
            PUT(ch);
            for (int i = 1; left && i < width; i++) PUT(' ');
            continue;
        }
        if (c == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = 0;
            while ((prec < 0 || len < prec) && s[len]) len++;
            for (int i = len; !left && i < width; i++) PUT(' ');
            for (int i = 0; i < len; i++) PUT(s[i]);
            for (int i = len; left && i < width; i++) PUT(' ');
            continue;
        }
        uint64_t v;
        uint32_t base = 10;
        const char *digits = "0123456789abcdef";
        char pre[3]; int npre = 0;
        if (c == 'd' || c == 'i') {
            int64_t s = size == 8 ? va_arg(ap, int64_t) : va_arg(ap, int);
            if (size == 2) s = (int16_t)s;
            if (size == 1) s = (int8_t)s;
            if (s < 0) pre[npre++] = '-'; else if (sign) pre[npre++] = sign;
            v = s < 0 ? 0 - (uint64_t)s : (uint64_t)s;
        } else if (c == 'u' || c == 'x' || c == 'X' || c == 'o' || c == 'p') {
            v = size == 8 || c == 'p' ? va_arg(ap, uint64_t) : va_arg(ap, unsigned);
            if (size == 2) v = (uint16_t)v;
            if (size == 1) v = (uint8_t)v;
            if (c == 'x' || c == 'X' || c == 'p') base = 16;
            if (c == 'o') base = 8;
            if (c == 'X') digits = "0123456789ABCDEF";
            if (c == 'p' || (alt && base == 16 && v)) { pre[npre++] = '0'; pre[npre++] = c == 'X' ? 'X' : 'x'; }
        } else {                                      /* not known: as it stands, its argument unread */
            PUT('%'); PUT(c);
            continue;
        }
        char d[24]; int nd = 0;
        while (v) { d[nd++] = digits[v % base]; v /= base; }
        int min = prec >= 0 ? prec : 1;
        if (zero && !left && prec < 0 && width - npre > min) min = width - npre;
        int body = (nd > min ? nd : min) + npre;
        for (int i = body; !left && i < width; i++) PUT(' ');
        for (int i = 0; i < npre; i++) PUT(pre[i]);
        for (int i = nd; i < min; i++) PUT('0');
        while (nd) PUT(d[--nd]);
        for (int i = body; left && i < width; i++) PUT(' ');
    }
#undef PUT
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return (int)n;
}

NvS32 os_vsnprintf(char *b, NvU32 cap, const char *fmt, va_list ap) { return nv_format(b, cap, fmt, ap); }
NvS32 os_snprintf(char *b, NvU32 cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = nv_format(b, cap, fmt, ap);
    va_end(ap);
    return n;
}

/* ---- the log ------------------------------------------------------------ */

static NvU32 g_dbg = NV_DBG_ERRORS;                   /* printed from this level on */

/* the core ends its lines with \n; the serial log wants \r\n */
static void vsay(const char *fmt, va_list ap, bool line)
{
    char b[400];
    nv_format(b, sizeof b - 3, fmt, ap);
    NvU32 n = os_string_length(b);
    bool nl = n && b[n - 1] == '\n';
    if (nl) n--;
    if (nl || line) { b[n++] = '\r'; b[n++] = '\n'; }
    b[n] = 0;
    serial_write_string(b);
}
void nv_say(const char *fmt, ...) { va_list ap; va_start(ap, fmt); serial_write_string("nvidia: "); vsay(fmt, ap, true); va_end(ap); }

int nv_vprintf(NvU32 level, const char *fmt, va_list ap) { if (level >= g_dbg) vsay(fmt, ap, false); return 0; }
int nv_printf(NvU32 level, const char *fmt, ...) { va_list ap; va_start(ap, fmt); nv_vprintf(level, fmt, ap); va_end(ap); return 0; }
int nv_dev_vprintf(nv_state_t *nv, NV_LOG_LEVEL level, const char *fmt, va_list ap)
{
    if (level < NV_LOG_LEVEL_WARNING) return 0;
    if (nv) nv_printf(NV_DBG_ERRORS, "NVRM: GPU %04x:%02x:%02x.%x: ", nv->pci_info.domain, nv->pci_info.bus, nv->pci_info.slot, nv->pci_info.function);
    vsay(fmt, ap, false);
    return 0;
}
void out_string(const char *s) { nv_printf(NV_DBG_ERRORS, "%s", s); }
void os_dbg_init(void) { }
void os_dbg_set_level(NvU32 l) { g_dbg = l; }
void os_dbg_breakpoint(void) { nv_say("the core asked for a breakpoint"); }
void os_dump_stack(void) { }

/* The core cannot go on. The thread stops here, whatever it holds: what
   comes after would work on what is broken, or on the card's memory. */
NORETURN void nv_halt(const char *what, const char *name)
{
    nv_say("STOPPED: %s%s (called from %p). The card is not usable until a restart.",
           what, name ? name : "", __builtin_return_address(0));
    for (;;) {
        if (!nv_atomic()) sched_sleep_ms(1000);
        else __asm__ volatile("sti; hlt");
    }
}
void os_bug_check(NvU32 code, const char *msg) { nv_say("bug check 0x%x", code); nv_halt("bug check: ", msg); }

/* ---- time --------------------------------------------------------------- */

NV_STATUS os_get_system_time(NvU32 *s, NvU32 *us)
{
    uint64_t t = rtc_get_unix_time_ns();
    *s = (NvU32)(t / 1000000000ull);
    *us = (NvU32)(t % 1000000000ull / 1000);
    return NV_OK;
}
NvU64 os_get_monotonic_time_ns(void) { return sched_clock_ns(); }
NvU64 os_get_monotonic_time_ns_hr(void) { return sched_clock_ns(); }
NvU64 os_get_monotonic_tick_resolution_ns(void) { return 1; }
extern uint64_t g_tsc_hz;
NvU64 os_get_cpu_frequency(void) { return g_tsc_hz; }

static void spin_ns(uint64_t ns)
{
    for (uint64_t end = sched_clock_ns() + ns; sched_clock_ns() < end;) {
        __asm__ volatile("pause");
        smp_tlb_poll();                               /* (interrupts may be off) */
    }
}
NV_STATUS os_delay_us(NvU32 us) { spin_ns(us * 1000ull); return NV_OK; }
NV_STATUS os_delay(NvU32 ms)
{
    if (nv_atomic()) { spin_ns(ms * 1000000ull); return NV_OK; }
    /* at least so long: the clock's ticks are 1 ms, and a dying thread's
       sleep ends at once (what the card needs it needs all the same) */
    for (uint64_t end = sched_clock_ns() + ms * 1000000ull, now; (now = sched_clock_ns()) < end;) {
        if (sched_dying() || end - now < 1000000) { spin_ns(end - now < 1000000 ? end - now : 1000000); if (sched_dying()) sched_yield(); }
        else sched_sleep_ms((end - now) / 1000000);
    }
    return NV_OK;
}

/* ---- the running thread, the CPUs --------------------------------------- */

static struct Process *proc(void) { Thread *t = sched_current(); return t ? t->proc : NULL; }
NvU32 os_get_current_process(void) { return proc() ? (NvU32)proc()->pid : 0; }
void os_get_current_process_name(char *b, NvU32 cap)
{
    Thread *t = sched_current();
    const char *n = t && t->comm[0] ? t->comm : proc() && proc()->pid ? proc()->exe_path : "kernel";
    for (const char *p = n; *p; p++) if (*p == '/') n = p + 1;
    if (cap) os_snprintf(b, cap < 16 ? cap : 16, "%s", n);
}
NV_STATUS os_get_current_thread(NvU64 *id) { Thread *t = sched_current(); *id = t ? t->id : 0; return NV_OK; }
NvU32 os_get_current_process_flags(void)
{
    return (proc() && proc()->pid ? 0 : OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD) | (sched_dying() ? OS_CURRENT_PROCESS_FLAG_EXITING : 0);
}
NvU32 os_get_cpu_count(void) { return g_cpu_count ? g_cpu_count : 1; }
NvU32 os_get_cpu_number(void) { return this_cpu()->id; }
NvBool os_is_isr(void) { return g_nvcpu[this_cpu()->id].isr != 0; }
NvBool os_semaphore_may_sleep(void) { return !nv_atomic(); }
NV_STATUS os_schedule(void) { if (!nv_atomic()) sched_yield(); return NV_OK; }
extern bool nv_is_root(void);                         /* dev.c */
NV_STATUS os_get_euid(NvU32 *e) { *e = nv_is_root() ? 0 : 1000; return NV_OK; }
NvBool os_is_administrator(void) { return nv_is_root(); }
NvBool os_check_access(RsAccessRight r) { (void)r; return nv_is_root(); }
NvU64 os_get_max_user_va(void) { return 0x7FFFFFFFF000ull; }

void *os_get_pid_info(void)
{
    NvU32 *p = kmalloc(sizeof *p);
    if (p) *p = os_get_current_process();
    return p;
}
void os_put_pid_info(void *p) { if (p) kfree(p); }
NV_STATUS os_find_ns_pid(void *p, NvU32 *ns)
{
    if (!p || !ns) return NV_ERR_INVALID_ARGUMENT;
    *ns = *(NvU32 *)p;
    return NV_OK;
}
NvBool os_is_init_ns(void) { return NV_TRUE; }

/* ---- the machine -------------------------------------------------------- */

NV_STATUS os_get_version_info(os_version_info *v)
{
    v->os_major_version = 6; v->os_minor_version = 8; v->os_build_number = 0;
    v->os_build_version_str = "6.8.0-wynland"; v->os_build_date_plus_str = "Canopy";
    return NV_OK;
}
NV_STATUS os_get_is_openrm(NvBool *b) { *b = NV_TRUE; return NV_OK; }
NvBool os_is_efi_enabled(void) { return NV_TRUE; }
NvBool os_is_xen_dom0(void) { return NV_FALSE; }
NvBool os_is_vgx_hyper(void) { return NV_FALSE; }
NvBool os_is_grid_supported(void) { return NV_FALSE; }
NvU32  os_get_grid_csp_support(void) { return 0; }
NvBool os_is_nvswitch_present(void) { return NV_FALSE; }
NvBool os_supports_kernel_suspend_notifiers(void) { return NV_FALSE; }
NvBool nv_is_chassis_notebook(void) { return NV_FALSE; }
NvBool nv_acpi_is_battery_present(void) { return NV_FALSE; }
NvBool nv_platform_supports_s0ix(void) { return NV_FALSE; }
NV_STATUS os_get_random_bytes(NvU8 *b, NvU16 n) { random_bytes(b, n); return NV_OK; }

NV_STATUS os_flush_cpu_cache_all(void) { __asm__ volatile("wbinvd" ::: "memory"); return NV_OK; }
NV_STATUS os_flush_user_cache(void) { return NV_OK; }
void os_flush_cpu_write_combine_buffer(void) { __asm__ volatile("sfence" ::: "memory"); }
void os_disable_console_access(void) { }
void os_enable_console_access(void) { }

NvU8  os_io_read_byte(NvU32 p)  { NvU8 v;  __asm__ volatile("inb %w1, %b0" : "=a"(v) : "Nd"(p)); return v; }
NvU16 os_io_read_word(NvU32 p)  { NvU16 v; __asm__ volatile("inw %w1, %w0" : "=a"(v) : "Nd"(p)); return v; }
NvU32 os_io_read_dword(NvU32 p) { NvU32 v; __asm__ volatile("inl %w1, %k0" : "=a"(v) : "Nd"(p)); return v; }
void os_io_write_byte(NvU32 p, NvU8 v)   { __asm__ volatile("outb %b0, %w1" :: "a"(v), "Nd"(p)); }
void os_io_write_word(NvU32 p, NvU16 v)  { __asm__ volatile("outw %w0, %w1" :: "a"(v), "Nd"(p)); }
void os_io_write_dword(NvU32 p, NvU32 v) { __asm__ volatile("outl %k0, %w1" :: "a"(v), "Nd"(p)); }

/* ---- locks -------------------------------------------------------------- */

NV_STATUS os_alloc_spinlock(void **out)
{
    Spinlock *l = kmalloc(sizeof *l);
    if (!l) return NV_ERR_NO_MEMORY;
    spin_init(l, "nvidia");
    *out = l;
    return NV_OK;
}
void os_free_spinlock(void *l) { kfree(l); }
NvU64 os_acquire_spinlock(void *l)
{
    uint64_t f = spin_lock_irqsave(l);
    g_nvcpu[this_cpu()->id].depth++;
    return f;
}
void os_release_spinlock(void *l, NvU64 f)
{
    g_nvcpu[this_cpu()->id].depth--;
    spin_unlock_irqrestore(l, f);
}

/* A lock that sleeps, of n units: a mutex has one, a semaphore as many as
   it is made with, a reader/writer lock RW_FREE -- a reader takes one, a
   writer all of them. One kind for all three;
   the core gives a semaphore back from another thread than took it, so
   Canopy's own mutexes, which know their owner, do not do. */
typedef struct { Spinlock lock; WaitQueue wq; int64_t n; uint32_t writers, asleep, hungry; bool rw; } NvSem;
#define RW_FREE (1ll << 32)

static NvSem *sem_new(int64_t n, bool rw)
{
    NvSem *s = kmalloc(sizeof *s);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    spin_init(&s->lock, "nvsem");
    s->n = n;
    s->rw = rw;
    return s;
}
/* `take` of it, all at once. A waiting writer goes before new readers.
   The core holds most of its locks for microseconds: whoever comes looks a
   while before it sleeps (a wake-up on another CPU costs far more). One that
   waited 2 ms is next, whoever comes. */
static NV_STATUS sem_down(NvSem *s, int64_t take, bool wait)
{
    const bool writer = s->rw && take == RW_FREE;
    bool hungry = false;
    uint64_t f = spin_lock_irqsave(&s->lock), t0 = 0;
    if (writer && wait) s->writers++;
    while (s->n < take || (!hungry && ((s->rw && !writer && s->writers) || (wait && s->hungry)))) {
        if (!wait) { spin_unlock_irqrestore(&s->lock, f); return NV_ERR_TIMEOUT_RETRY; }
        uint64_t now = sched_clock_ns();
        if (!t0) t0 = now;
        const bool atomic = nv_atomic();
        if (atomic || sched_dying() || (g_cpu_count > 1 && now - t0 < 40000)) {
            /* (a dying thread is not parked, and must have it all the same) */
            spin_unlock_irqrestore(&s->lock, f);
            if (!atomic && now - t0 >= 40000) sched_yield();
            else for (int i = 0; i < 40; i++) { __asm__ volatile("pause"); smp_tlb_poll(); }
            f = spin_lock_irqsave(&s->lock);
            continue;
        }
        if (!hungry && now - t0 > 2000000) { hungry = true; s->hungry++; continue; }
        s->asleep++;
        waitqueue_wait_locked_nointr(&s->wq, hungry ? SCHED_NO_DEADLINE : timer_get_ms() + 3, &s->lock);
        spin_lock(&s->lock);
        s->asleep--;
    }
    s->n -= take;
    if (writer && wait) s->writers--;
    if (hungry) s->hungry--;
    spin_unlock_irqrestore(&s->lock, f);
    return NV_OK;
}
static void sem_up(NvSem *s, int64_t give)
{
    uint64_t f = spin_lock_irqsave(&s->lock);
    s->n += give;
    if (s->asleep) waitqueue_wake_all(&s->wq);
    spin_unlock_irqrestore(&s->lock, f);
}

NV_STATUS os_alloc_mutex(void **out) { *out = sem_new(1, false); return *out ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_mutex(void *m) { kfree(m); }
NV_STATUS os_acquire_mutex(void *m) { return sem_down(m, 1, true); }
NV_STATUS os_cond_acquire_mutex(void *m) { return sem_down(m, 1, false); }
void os_release_mutex(void *m) { sem_up(m, 1); }
void *os_alloc_semaphore(NvU32 n) { return sem_new(n, false); }
void os_free_semaphore(void *s) { kfree(s); }
NV_STATUS os_acquire_semaphore(void *s) { return sem_down(s, 1, true); }
NV_STATUS os_cond_acquire_semaphore(void *s) { return sem_down(s, 1, false); }
NV_STATUS os_release_semaphore(void *s) { sem_up(s, 1); return NV_OK; }
void *os_alloc_rwlock(void) { return sem_new(RW_FREE, true); }
void os_free_rwlock(void *l) { kfree(l); }
NV_STATUS os_acquire_rwlock_read(void *l) { return sem_down(l, 1, true); }
NV_STATUS os_acquire_rwlock_write(void *l) { return sem_down(l, RW_FREE, true); }
NV_STATUS os_cond_acquire_rwlock_read(void *l) { return sem_down(l, 1, false); }
NV_STATUS os_cond_acquire_rwlock_write(void *l) { return sem_down(l, RW_FREE, false); }
void os_release_rwlock_read(void *l) { sem_up(l, 1); }
void os_release_rwlock_write(void *l) { sem_up(l, RW_FREE); }

/* waiting for an event that happens once: from then on nobody waits (Linux's
   complete_all()) */
struct os_wait_queue { Spinlock lock; WaitQueue wq; bool set; };
NV_STATUS os_alloc_wait_queue(os_wait_queue **out)
{
    os_wait_queue *q = kmalloc(sizeof *q);
    if (!q) return NV_ERR_NO_MEMORY;
    memset(q, 0, sizeof *q);
    spin_init(&q->lock, "nvwait");
    *out = q;
    return NV_OK;
}
void os_free_wait_queue(os_wait_queue *q) { kfree(q); }
static void wait_event(os_wait_queue *q, bool intr)
{
    uint64_t f = spin_lock_irqsave(&q->lock);
    while (!q->set) {
        if (sched_dying()) {
            if (intr) break;
            spin_unlock_irqrestore(&q->lock, f);
            sched_yield();
            f = spin_lock_irqsave(&q->lock);
            continue;
        }
        int64_t r = intr ? waitqueue_wait_locked(&q->wq, SCHED_NO_DEADLINE, &q->lock)
                         : waitqueue_wait_locked_nointr(&q->wq, SCHED_NO_DEADLINE, &q->lock);
        spin_lock(&q->lock);
        if (r && intr) break;
    }
    spin_unlock_irqrestore(&q->lock, f);
}
void os_wait_uninterruptible(os_wait_queue *q) { wait_event(q, false); }
void os_wait_interruptible(os_wait_queue *q) { wait_event(q, true); }
void os_wake_up(os_wait_queue *q)
{
    uint64_t f = spin_lock_irqsave(&q->lock);
    q->set = true;
    waitqueue_wake_all(&q->wq);
    spin_unlock_irqrestore(&q->lock, f);
}
