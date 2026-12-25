/*
 * WynlandOS - memfd_create() and timerfd objects.
 *
 * memfd: an anonymous, resizable file made of individually allocated
 * physical pages (not one contiguous block like SYS_shm_create's
 * segments, so a large memfd never needs a large contiguous run). The
 * memfd holds one pmm reference per page; every MAP_SHARED mapping takes
 * its own reference per page (kernel/syscall.c's mmap branch) and maps
 * them PAGE_SHARED_MAP | PAGE_SHARED_REF, so pages outlive a ftruncate()
 * shrink or the last close for as long as some process still maps them.
 * munmap()/process teardown drop a PAGE_SHARED_REF mapping's reference and
 * fork() takes one for the child, so the frames are freed with the last
 * of (memfd, mappings).
 * Growing after mapping is fine (existing mappings keep their pages);
 * shrinking doesn't revoke existing mappings of the cut-off pages (Linux
 * would SIGBUS on access there) -- documented gap, nobody relies on it.
 *
 * timerfd: expirations are computed lazily from the 1 kHz clock whenever
 * the timer is read or polled; a blocked read() sleeps until the next
 * expiry, and do_poll() clamps its own sleep to that expiry (it can't be
 * woken by the timer itself -- nothing fires an interrupt for it).
 */
#include <wynland/types.h>
#include <wynland/heap.h>
#include <wynland/pmm.h>
#include <wynland/sched.h>
#include <wynland/process.h>
#include <wynland/spinlock.h>
#include <wynland/usercopy.h>
#include <wynland/unix_socket.h>

extern uint64_t timer_get_ms(void);

#define EAGAIN 11
#define ENOMEM 12
#define ENOSPC 28
#define EINVAL 22
#define EFBIG  27
#define ENFILE 23
#define EPERM  1

/* memfd seals (fcntl F_ADD_SEALS / F_GET_SEALS), as Linux's */
#define SEAL_SEAL         0x01
#define SEAL_SHRINK       0x02
#define SEAL_GROW         0x04
#define SEAL_WRITE        0x08
#define SEAL_FUTURE_WRITE 0x10

#define MEMFD_SLOTS     16384
#define MEMFD_MAX_PAGES (1u << 22)   /* 16 GiB per memfd; no page is taken before its first use */

typedef struct {
    int       refs;
    uint64_t  size;
    uint32_t  npages;     /* ceil(size / 4K): pages[] entries in use */
    uint32_t  cap;        /* capacity of pages[] */
    uint64_t *pages;      /* physical addresses; 0: not touched yet (taken on first use) */
    uint32_t  seals;      /* SEAL_*: what may no longer happen to it */
    char      name[64];
} MemFd;

static MemFd *g_memfd[MEMFD_SLOTS];

static MemFd *mslot(int idx) {
    if (idx < 0 || idx >= MEMFD_SLOTS) return NULL;
    return g_memfd[idx];
}

int memfd_new(const char *name) {
    for (int i = 0; i < MEMFD_SLOTS; i++) {
        if (g_memfd[i]) continue;
        MemFd *m = (MemFd *)kmalloc(sizeof(MemFd));
        if (!m) return -ENOMEM;
        memset(m, 0, sizeof(MemFd));
        m->refs = 1;
        m->seals = SEAL_SEAL;   /* no sealing unless memfd_create(MFD_ALLOW_SEALING) */
        int k = 0;
        if (name) while (name[k] && k < (int)sizeof(m->name) - 1) { m->name[k] = name[k]; k++; }
        m->name[k] = '\0';
        g_memfd[i] = m;
        return i;
    }
    return -ENFILE;
}

void memfd_ref(int idx) {
    MemFd *m = mslot(idx);
    if (m) m->refs++;
}

void memfd_unref(int idx) {
    MemFd *m = mslot(idx);
    if (!m) return;
    if (--m->refs > 0) return;
    for (uint32_t i = 0; i < m->npages; i++)
        if (m->pages[i]) pmm_free_page((void *)(uintptr_t)m->pages[i]);
    if (m->pages) kfree(m->pages);
    kfree(m);
    g_memfd[idx] = NULL;
}

/* Firefox maps another process's shared memory only when it can no longer
   shrink (F_SEAL_SHRINK: no SIGBUS under it) -- "Shared memory
   PlatformHandle is not safe to map" without seals */
void memfd_allow_sealing(int idx) {
    MemFd *m = mslot(idx);
    if (m) m->seals &= ~(uint32_t)SEAL_SEAL;
}

int64_t memfd_add_seals(int idx, uint32_t seals) {
    MemFd *m = mslot(idx);
    if (!m) return -EINVAL;
    if (seals & ~(uint32_t)(SEAL_SEAL | SEAL_SHRINK | SEAL_GROW | SEAL_WRITE | SEAL_FUTURE_WRITE)) return -EINVAL;
    if (m->seals & SEAL_SEAL) return -EPERM;
    m->seals |= seals;
    return 0;
}

int64_t memfd_get_seals(int idx) {
    MemFd *m = mslot(idx);
    return m ? (int64_t)m->seals : -EINVAL;
}

/* may it be mapped shared and writable (no write seal)? */
bool memfd_writable(int idx) {
    MemFd *m = mslot(idx);
    return m && !(m->seals & (SEAL_WRITE | SEAL_FUTURE_WRITE));
}

static Spinlock g_memfd_lock = SPINLOCK_INIT("memfd");   /* pages[] against a fault on another core */

/* one line to the kernel log: what, how big (MB), whose */
static void memfd_say(const char *what, uint64_t size) {
    extern void serial_write_string(const char *s);
    extern void uint_to_str(uint64_t v, char *b);
    char b[32];
    serial_write_string(what);
    uint_to_str(size >> 20, b); serial_write_string(b);
    serial_write_string(" MB, free ");
    uint_to_str(pmm_get_free_memory() >> 20, b); serial_write_string(b);
    serial_write_string(" MB");
    Thread *t = sched_current();
    if (t && t->proc) { serial_write_string(", by "); serial_write_string(t->proc->exe_path); }
    serial_write_string("\r\n");
}

int64_t memfd_truncate(int idx, uint64_t size) {
    MemFd *m = mslot(idx);
    if (!m) return -EINVAL;
    if ((size < m->size && (m->seals & SEAL_SHRINK)) || (size > m->size && (m->seals & SEAL_GROW))) return -EPERM;
    uint64_t want = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (want > MEMFD_MAX_PAGES) return -EFBIG;

    if (want > m->cap) {
        uint32_t ncap = m->cap ? m->cap : 16;
        while (ncap < want) ncap *= 2;
        uint64_t *np = (uint64_t *)kmalloc((size_t)ncap * sizeof(uint64_t));
        if (!np) return -ENOMEM;
        uint64_t lf = spin_lock_irqsave(&g_memfd_lock);
        for (uint32_t i = 0; i < m->npages; i++) np[i] = m->pages[i];
        uint64_t *old = m->pages;
        m->pages = np;
        m->cap = ncap;
        spin_unlock_irqrestore(&g_memfd_lock, lf);
        if (old) kfree(old);
    }
    if (size >= (256ull << 20) && m->size < (256ull << 20)) memfd_say("memfd: a big one, ", size);
    /* as on Linux, no page is taken here: each one is, zeroed, when it is
       first written, read through a mapping or mapped (memfd_page_get) --
       the pages used to be taken (and zeroed) all at once, and a program
       that sized a memfd "for later" took all the RAM: the kernel had none
       left for page tables and died (laptop, 2026-11-15) */
    uint64_t lf = spin_lock_irqsave(&g_memfd_lock);
    for (uint32_t i = m->npages; i < want; i++) m->pages[i] = 0;
    while (m->npages > want) {
        uint64_t ph = m->pages[--m->npages];
        if (ph) pmm_free_page((void *)(uintptr_t)ph);
    }
    m->npages = (uint32_t)want;
    /* zero the tail of a partial last page so a later grow reads zeros */
    if (size < m->size && (size % PAGE_SIZE) && m->npages > 0 && m->pages[m->npages - 1]) {
        uint8_t *last = (uint8_t *)P2V(m->pages[m->npages - 1]);
        memset(last + size % PAGE_SIZE, 0, PAGE_SIZE - size % PAGE_SIZE);
    }
    spin_unlock_irqrestore(&g_memfd_lock, lf);
    m->size = size;
    return 0;
}

uint64_t memfd_size(int idx) {
    MemFd *m = mslot(idx);
    return m ? m->size : 0;
}

/* the frame of page `page_index`, taken (zeroed) on its first use; 0 past
   the end, or when there is no RAM to spare */
uint64_t memfd_page_get(int idx, uint64_t page_index) {
    MemFd *m = mslot(idx);
    if (!m || page_index >= m->npages) return 0;
    uint64_t ph = m->pages[page_index];
    if (ph) return ph;
    void *p = pmm_alloc_user_page();
    if (!p) {
        extern bool mem_wait(void);           /* the file cache first, then a wait for the reclaim thread */
        do p = pmm_alloc_user_page(); while (!p && mem_wait());
        if (!p) { memfd_say("memfd: no RAM for a page of ", m->size); return 0; }
        m = mslot(idx);                       /* (it may have slept) */
        if (!m || page_index >= m->npages) { pmm_free_page(p); return 0; }
    }
    memset(P2V((uint64_t)(uintptr_t)p), 0, PAGE_SIZE);
    uint64_t lf = spin_lock_irqsave(&g_memfd_lock);
    if (page_index < m->npages && !m->pages[page_index]) {
        m->pages[page_index] = (uint64_t)(uintptr_t)p;
        p = NULL;
    }
    ph = page_index < m->npages ? m->pages[page_index] : 0;
    spin_unlock_irqrestore(&g_memfd_lock, lf);
    if (p) pmm_free_page(p);              /* another core took it first, or it shrank */
    return ph;
}

uint64_t memfd_page_phys(int idx, uint64_t page_index) {
    return memfd_page_get(idx, page_index);
}

bool memfd_find_phys(uint64_t phys, int *idx, uint64_t *page_index) {
    for (int i = 0; i < MEMFD_SLOTS; i++) {
        MemFd *m = g_memfd[i];
        if (!m) continue;
        for (uint32_t p = 0; p < m->npages; p++)
            if (m->pages[p] && m->pages[p] == phys) { *idx = i; *page_index = p; return true; }
    }
    return false;
}

int64_t memfd_pread(int idx, uint64_t off, void *buf, uint64_t len) {
    MemFd *m = mslot(idx);
    if (!m) return -EINVAL;
    if (off >= m->size) return 0;
    if (len > m->size - off) len = m->size - off;
    uint64_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t in = pos % PAGE_SIZE;
        uint64_t take = PAGE_SIZE - in;
        if (take > len - done) take = len - done;
        uint64_t ph = m->pages[pos / PAGE_SIZE];
        static const uint8_t zeros[PAGE_SIZE];                   /* not touched yet: zeros */
        if (copy_out_any((uint8_t *)buf + done, ph ? (uint8_t *)P2V(ph) + in : zeros, take) != 0)
            return done ? (int64_t)done : -14;                   /* -EFAULT */
        done += take;
    }
    return (int64_t)done;
}

int64_t memfd_pwrite(int idx, uint64_t off, const void *buf, uint64_t len) {
    MemFd *m = mslot(idx);
    if (!m) return -EINVAL;
    if (m->seals & (SEAL_WRITE | SEAL_FUTURE_WRITE)) return -EPERM;
    if (len == 0) return 0;
    if (off + len > m->size) {
        int64_t r = memfd_truncate(idx, off + len);
        if (r < 0) return r;
    }
    uint64_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t in = pos % PAGE_SIZE;
        uint64_t take = PAGE_SIZE - in;
        if (take > len - done) take = len - done;
        uint64_t ph = memfd_page_get(idx, pos / PAGE_SIZE);
        if (!ph) return done ? (int64_t)done : -ENOSPC;   /* no RAM for the page (Linux shmem: ENOSPC) */
        if (copy_in_any((uint8_t *)P2V(ph) + in, (const uint8_t *)buf + done, take) != 0)
            return done ? (int64_t)done : -14;             /* -EFAULT */
        done += take;
    }
    return (int64_t)done;
}

/* ---------------------------------------------------------------- */

#define TIMERFD_SLOTS 4096

typedef struct {
    int       refs;
    int       clockid;
    uint64_t  next_ms;      /* absolute monotonic ms of the next expiry; 0 = disarmed */
    uint64_t  interval_ms;
    uint64_t  pending;      /* expirations not yet read */
    WaitQueue wq;
} TimerFd;

static TimerFd *g_timerfd[TIMERFD_SLOTS];
/* the slots and what is in them: timers are set, read and waited for
   without the big kernel lock (PipeWire's sound loop). Then g_wq_lock. */
static Spinlock g_timer_lock = SPINLOCK_INIT("timerfd");

static TimerFd *tslot(int idx) {
    if (idx < 0 || idx >= TIMERFD_SLOTS) return NULL;
    return g_timerfd[idx];
}

/* the _l ones: g_timer_lock held */
static void update_l(TimerFd *t) {
    if (!t->next_ms) return;
    uint64_t now = timer_get_ms();
    if (now < t->next_ms) return;
    if (t->interval_ms) {
        uint64_t n = 1 + (now - t->next_ms) / t->interval_ms;
        t->pending += n;
        t->next_ms += n * t->interval_ms;
    } else {
        t->pending++;
        t->next_ms = 0;
    }
}

static void gettime_l(TimerFd *t, uint64_t *value_ms, uint64_t *interval_ms) {
    update_l(t);
    uint64_t now = timer_get_ms();
    *value_ms = !t->next_ms ? 0 : t->next_ms > now ? t->next_ms - now : 1;
    *interval_ms = t->interval_ms;
}

int timerfd_new(int clockid) {
    TimerFd *t = (TimerFd *)kmalloc(sizeof(TimerFd));
    if (!t) return -ENOMEM;
    memset(t, 0, sizeof(TimerFd));
    t->refs = 1;
    t->clockid = clockid;
    int got = -ENFILE;
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    for (int i = 0; i < TIMERFD_SLOTS; i++)
        if (!g_timerfd[i]) { g_timerfd[i] = t; got = i; break; }
    spin_unlock_irqrestore(&g_timer_lock, f);
    if (got < 0) kfree(t);
    return got;
}

void timerfd_ref(int idx) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    if (t) t->refs++;
    spin_unlock_irqrestore(&g_timer_lock, f);
}

void timerfd_unref(int idx) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    bool last = t && --t->refs <= 0;
    if (last) g_timerfd[idx] = NULL;
    spin_unlock_irqrestore(&g_timer_lock, f);
    if (last) kfree(t);
}

int timerfd_clock(int idx) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    int c = t ? t->clockid : -1;
    spin_unlock_irqrestore(&g_timer_lock, f);
    return c;
}

void timerfd_gettime(int idx, uint64_t *value_ms, uint64_t *interval_ms) {
    *value_ms = 0; *interval_ms = 0;
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    if (t) gettime_l(t, value_ms, interval_ms);
    spin_unlock_irqrestore(&g_timer_lock, f);
}

int64_t timerfd_settime(int idx, uint64_t value_ms, uint64_t interval_ms, bool abs,
                        uint64_t *old_value_ms, uint64_t *old_interval_ms) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    if (!t) { spin_unlock_irqrestore(&g_timer_lock, f); return -EINVAL; }
    if (old_value_ms) gettime_l(t, old_value_ms, old_interval_ms);
    t->pending = 0;
    t->interval_ms = interval_ms;
    if (value_ms == 0) {
        t->next_ms = 0;
    } else {
        uint64_t now = timer_get_ms();
        t->next_ms = abs ? value_ms : now + value_ms;
        if (t->next_ms == 0) t->next_ms = 1; /* 0 means disarmed */
    }
    waitqueue_wake_all(&t->wq);
    spin_unlock_irqrestore(&g_timer_lock, f);
    waitqueue_wake_all(&g_poll_any_wq);
    return 0;
}

int64_t timerfd_read(int idx, uint64_t *count, bool nonblock) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    if (!t) { spin_unlock_irqrestore(&g_timer_lock, f); return -EINVAL; }
    t->refs++;
    int64_t ret;
    for (;;) {
        update_l(t);
        if (t->pending) {
            *count = t->pending;
            t->pending = 0;
            ret = 8;
            break;
        }
        if (nonblock) { ret = -EAGAIN; break; }
        if (sched_dying() || signal_actionable(sched_current())) { ret = -4; break; }   /* -EINTR */
        /* next_ms 0 == SCHED_NO_DEADLINE: sleep until a settime() wakes us
           (on the queue before the lock goes: none is missed) */
        waitqueue_wait_locked(&t->wq, t->next_ms, &g_timer_lock);
        spin_lock(&g_timer_lock);
    }
    spin_unlock_irqrestore(&g_timer_lock, f);
    timerfd_unref(idx);
    return ret;
}

uint32_t timerfd_poll(int idx, WaitQueue **wq, uint64_t *wake_ms) {
    uint64_t f = spin_lock_irqsave(&g_timer_lock);
    TimerFd *t = tslot(idx);
    uint32_t r = UPOLLERR;
    if (t) {
        update_l(t);
        *wq = &t->wq;
        *wake_ms = t->next_ms;
        r = t->pending ? UPOLLIN : 0;
    }
    spin_unlock_irqrestore(&g_timer_lock, f);
    return r;
}
