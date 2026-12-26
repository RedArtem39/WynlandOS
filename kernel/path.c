/*
 * WynlandOS - paths in the kernel: buffers and kept strings (path.h).
 */
#include <wynland/path.h>
#include <wynland/heap.h>
#include <wynland/sched.h>
#include <wynland/smp.h>
#include <wynland/spinlock.h>

extern uint64_t timer_get_ms(void);
extern void *memcpy(void *dst, const void *src, uint64_t n);

/* A few buffers stay with each core: every stat() takes some */
#define KEEP 16
static struct { char *p[KEEP]; uint32_t n; } g_kept[MAX_CPUS];

static inline uint64_t irq_off(void) {
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void irq_back(uint64_t f) { if (f & 0x200) __asm__ volatile("sti" ::: "memory"); }

char *path_get(void) {
    uint64_t f = irq_off();
    uint32_t c = this_cpu()->id;
    char *p = g_kept[c].n ? g_kept[c].p[--g_kept[c].n] : NULL;
    irq_back(f);
    static int s_wait;
    while (!p && !(p = (char *)kmalloc(MAX_PATH))) sched_block_ms(&s_wait, timer_get_ms() + 5);
    return p;
}

void path_put(char *p) {
    if (!p) return;
    uint64_t f = irq_off();
    uint32_t c = this_cpu()->id;
    if (g_kept[c].n < KEEP) { g_kept[c].p[g_kept[c].n++] = p; p = NULL; }
    irq_back(f);
    if (p) kfree(p);
}

KStr *kstr_new(const char *s, uint32_t len) {
    KStr *k = (KStr *)kmalloc(sizeof(KStr) + (uint64_t)len + 1);
    if (!k) return NULL;
    k->refs = 1;
    k->len = len;
    memcpy(k->s, s, len);
    k->s[len] = 0;
    return k;
}

KStr *kstr_get(KStr *k) {
    if (k) __atomic_add_fetch(&k->refs, 1, __ATOMIC_RELAXED);
    return k;
}

void kstr_put(KStr *k) {
    if (k && __atomic_sub_fetch(&k->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(k);
}

static Spinlock g_slot_lock = SPINLOCK_INIT("strings");

KStr *kstr_read(KStr **slot) {
    uint64_t f = spin_lock_irqsave(&g_slot_lock);
    KStr *k = kstr_get(*slot);
    spin_unlock_irqrestore(&g_slot_lock, f);
    return k;
}

void kstr_set(KStr **slot, KStr *k) {
    uint64_t f = spin_lock_irqsave(&g_slot_lock);
    KStr *was = *slot;
    *slot = k;
    spin_unlock_irqrestore(&g_slot_lock, f);
    kstr_put(was);
}
