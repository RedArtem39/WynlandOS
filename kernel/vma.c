/*
 * WynlandOS - Virtual Memory Area (VMA) list implementation
 */
#include <wynland/vma.h>
#include <wynland/process.h>
#include <wynland/heap.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>
#include <wynland/vfs.h>
#include <wynland/swap.h>
#include <wynland/spinlock.h>
#include <wynland/kmutex.h>
#include <wynland/sched.h>
#include <wynland/lockdep.h>
#include <wynland/unix_socket.h>
#include <wynland/kfile.h>
extern uint64_t timer_get_ms(void);
#include <wynland/smp.h>

extern void *memcpy(void *dest, const void *src, size_t n);
_Static_assert(sizeof(VfsFile) <= sizeof(((VmaFile *)0)->vf), "VmaFile.vf too small for a VfsFile");

static void file_ref(VmaFile *f) { if (f) __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED); }
extern bool ext2_pin_inode(uint32_t inum);
extern void ext2_unpin_inode(uint32_t inum);

static void file_release(VmaFile *f)
{
    const VfsFile *cf = (const VfsFile *)f->vf;
    if (cf->node.first_cluster == MEMFD_FD) memfd_unref((int)cf->current_cluster);
    else ext2_unpin_inode(cf->node.first_cluster);
    kfree(f);
}

static void file_unref(VmaFile *f)
{
    if (f && __atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0) file_release(f);
}

VmaFile *vma_file_memfd(const void *f)
{
    VmaFile *vf = (VmaFile *)kmalloc(sizeof(VmaFile));
    if (!vf) return NULL;
    memcpy(vf->vf, f, sizeof(VfsFile));
    ((VfsFile *)vf->vf)->path = NULL;       /* the fd's, not ours */
    vf->refs = 0;
    memfd_ref((int)((const VfsFile *)f)->current_cluster);
    return vf;
}

void vma_file_discard(VmaFile *f)
{
    if (f && !f->refs) file_release(f);
}

/* NULL when the inode cannot be pinned (pin table full): the caller then
   reads the file eagerly instead */
VmaFile *vma_file_new(const void *f)
{
    if (!ext2_pin_inode(((const VfsFile *)f)->node.first_cluster)) return NULL;
    VmaFile *vf = (VmaFile *)kmalloc(sizeof(VmaFile));
    if (!vf) { ext2_unpin_inode(((const VfsFile *)f)->node.first_cluster); return NULL; }
    memcpy(vf->vf, f, sizeof(VfsFile));
    ((VfsFile *)vf->vf)->path = NULL;       /* the fd's, not ours */
    vf->refs = 0;
    return vf;
}

void vma_file_put(VmaFile *f) { file_unref(f); }

void vma_free(VMA *v)
{
    if (!v) return;
    file_unref(v->file);
    kfree(v);
}

void vma_free_list(Process *proc)
{
    proc->vma_cache = NULL;
    for (VMA *v = proc->vma_list; v; ) {
        VMA *n = v->next;
        vma_free(v);
        v = n;
    }
    proc->vma_list = NULL;
}

VMA *vma_insert(Process *proc, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags)
{
    VMA *v = (VMA *)kmalloc(sizeof(VMA));
    if (!v) return NULL;
    v->start = start;
    v->end = end;
    v->prot = prot;
    v->flags = flags | (proc->mlock_future ? VMA_LOCKED : 0);
    v->file = NULL;
    v->file_off = 0;
    v->file_len = 0;
    v->next = proc->vma_list;
    proc->vma_list = v;
    return v;
}

VMA *vma_insert_file(Process *proc, uint64_t start, uint64_t end, uint32_t prot,
                     uint32_t flags, VmaFile *file, uint64_t off, uint64_t len)
{
    VMA *v = vma_insert(proc, start, end, prot, flags);
    if (!v) return NULL;
    v->file = file;
    file_ref(file);
    v->file_off = off;
    v->file_len = len;
    return v;
}

void vma_clone_list(Process *to, Process *from)
{
    for (VMA *pv = from->vma_list; pv; pv = pv->next) {
        VMA *v = vma_insert(to, pv->start, pv->end, pv->prot, pv->flags & ~(uint32_t)VMA_LOCKED);
        if (!v) return;
        v->file = pv->file;
        file_ref(pv->file);
        v->file_off = pv->file_off;
        v->file_len = pv->file_len;
    }
}

/* The list is unsorted and a WebKit process has thousands of entries:
   every page fault and user-pointer check walked it. Faults come in runs
   over the same mapping -- the last hit answers most of them. (Only freeing
   a node clears the cache; a split just changes the cached node's range,
   which is checked here.) */
VMA *vma_find(Process *proc, uint64_t addr)
{
    VMA *c = proc->vma_cache;
    if (c && addr >= c->start && addr < c->end) return c;
    for (VMA *v = proc->vma_list; v; v = v->next) {
        if (addr >= v->start && addr < v->end) { proc->vma_cache = v; return v; }
    }
    return NULL;
}

extern void serial_write_string(const char *str);
extern void uint_to_hex(uint64_t val, char *buf);
extern int copy_from_user(void *kdst, const void *usrc, uint64_t len);

bool vma_print_addr(Process *proc, uint64_t addr)
{
    if (!proc) return false;
    __attribute__((cleanup(kmutex_unlock_at))) KMutex *mm = proc->mm;
    kmutex_lock(mm);
    VMA *v = vma_find(proc, addr);
    if (!v || !(v->flags & VMA_FILE) || !v->file) return false;
    const VfsFile *vf = (const VfsFile *)(const void *)v->file->vf;
    char buf[24];
    serial_write_string(vf->node.name);
    serial_write_string("+");
    uint_to_hex(addr - v->start + v->file_off, buf);
    serial_write_string(buf);
    return true;
}

void vma_print_stack(Process *proc, uint64_t rsp)
{
    /* no frame pointers in most libraries: every stack word that points
       into a file's executable mapping is a probable return address */
    int shown = 0;
    for (int k = 0; k < 2048 && shown < 20; k++) {
        uint64_t w;
        if (copy_from_user(&w, (const void *)(rsp + 8 * (uint64_t)k), 8) != 0) break;
        kmutex_lock(proc->mm);
        VMA *v = vma_find(proc, w);
        const bool code = v && (v->prot & VMA_PROT_EXEC) && (v->flags & VMA_FILE);
        kmutex_unlock(proc->mm);
        if (!code) continue;
        serial_write_string("  stack: ");
        vma_print_addr(proc, w);
        serial_write_string("\r\n");
        shown++;
    }
}

/* Read-ahead for file-backed faults: one disk request fills this many
   pages. Read page by page, a big library took tens of thousands of
   separate disk commands (each polled with interrupts off) where the old
   whole-file read took a few hundred; startup got slower than before. */
#define FILE_READAHEAD_PAGES 32

/* read-ahead buffers of that many pages: a fault takes a free one */
#define RA_BUFS 8
static uint8_t *g_ra[RA_BUFS];
static bool g_ra_busy[RA_BUFS];
static int ra_take(void)
{
    for (int i = 0; i < RA_BUFS; i++) {
        if (__atomic_exchange_n(&g_ra_busy[i], true, __ATOMIC_ACQUIRE)) continue;
        if (g_ra[i] || (g_ra[i] = (uint8_t *)kmalloc(FILE_READAHEAD_PAGES * PAGE_SIZE))) return i;
        __atomic_store_n(&g_ra_busy[i], false, __ATOMIC_RELEASE);
        break;
    }
    return -1;
}
static void ra_give(const int *i) { if (*i >= 0) __atomic_store_n(&g_ra_busy[*i], false, __ATOMIC_RELEASE); }

static uint64_t pte_flags_for(const VMA *v)
{
    uint64_t f = PAGE_USER;
    if (v->prot & VMA_PROT_WRITE) f |= PAGE_WRITE;
    if (!(v->prot & VMA_PROT_EXEC)) f |= PAGE_NX;
    return f;
}

static void pcache_shrink(uint32_t want);

static void *zeroed_frame(void)
{
    void *frame = pmm_alloc_user_page();
    if (!frame) { pcache_shrink(1024); frame = pmm_alloc_user_page(); }   /* cached file pages first */
    if (!frame) return NULL;
    /* zeroed through the kernel's direct map, before the process can see it */
    uint64_t *z = (uint64_t *)P2V((uint64_t)(uintptr_t)frame);
    for (uint32_t i = 0; i < PAGE_SIZE / 8; i++) z[i] = 0;
    return frame;
}

/* ---- the page cache ------------------------------------------------------
   One frame per (inode, page of the file), shared by every process mapping
   that file: libWPEWebKit (124 MB) was read from the disk again by every
   WebKit process, and held once per process in RAM. A cached frame is
   mapped read-only with PAGE_COW -- a write (a private .data page, an
   mprotect to writable) gets the process its own copy and never touches
   the cache. The cache holds one reference on each frame; writing to the
   file, truncating it or deleting it drops that inode's pages
   (pcache_drop_inode(), drivers/fs/ext2.c). When memory runs low, pages no
   process maps any more are given back (pcache_shrink()). */
#define PCACHE_BUCKETS 8192
#define PCACHE_INODES  1024
/* at most a quarter of RAM */
static uint32_t pcache_max_pages(void)
{
    static uint32_t max;
    if (!max) max = (uint32_t)(pmm_get_total_memory() / PAGE_SIZE / 4);
    return max;
}

/* Each entry is on two lists: its hash bucket (lookups) and its inode's
   pages (dropping a file's pages without walking the whole table -- that
   ran on every write() to any file, with interrupts off). pprev pointers
   make unlinking O(1). */
typedef struct PCEntry {
    uint32_t inum;
    uint32_t index;              /* page of the file */
    void    *frame;
    struct PCEntry *next, **pprev;            /* bucket */
    struct PCEntry *inext, **ipprev;          /* inode's pages */
} PCEntry;

typedef struct PCInode {
    uint32_t inum;
    PCEntry *pages;
    struct PCInode *next;
} PCInode;

static PCEntry *g_pcache[PCACHE_BUCKETS];
static PCInode *g_pcinodes[PCACHE_INODES];
static uint32_t g_pcache_pages;
/* the lists above; a frame found comes with a reference of the finder's */
static Spinlock g_pcache_lock = SPINLOCK_INIT("pcache");

static unsigned pcache_bucket(uint32_t inum, uint32_t index)
{
    uint64_t h = ((uint64_t)inum << 32 | index) * 0x9E3779B97F4A7C15ULL;
    return (unsigned)(h >> 51) & (PCACHE_BUCKETS - 1);
}

static PCInode **pcache_inode_slot(uint32_t inum)
{
    PCInode **pp = &g_pcinodes[(inum * 2654435761u) >> 22 & (PCACHE_INODES - 1)];
    while (*pp && (*pp)->inum != inum) pp = &(*pp)->next;
    return pp;
}

static void *pcache_get(uint32_t inum, uint32_t index)
{
    void *frame = NULL;
    uint64_t f = spin_lock_irqsave(&g_pcache_lock);
    for (PCEntry *e = g_pcache[pcache_bucket(inum, index)]; e; e = e->next)
        if (e->inum == inum && e->index == index) { frame = e->frame; pmm_page_incref(frame); break; }
    spin_unlock_irqrestore(&g_pcache_lock, f);
    return frame;
}

/* off both lists, the frame's reference dropped, the entry freed */
static void pcache_remove(PCEntry *e)
{
    *e->pprev = e->next;
    if (e->next) e->next->pprev = e->pprev;
    *e->ipprev = e->inext;
    if (e->inext) e->inext->ipprev = e->ipprev;
    pmm_free_page(e->frame);     /* mappings keep theirs */
    kfree(e);
    g_pcache_pages--;
}

/* forget an inode record whose page list emptied */
static void pcache_inode_gc(uint32_t inum)
{
    PCInode **pp = pcache_inode_slot(inum);
    if (*pp && !(*pp)->pages) { PCInode *n = *pp; *pp = n->next; kfree(n); }
}

/* give back cached pages nobody maps (refcount 1: only the cache) */
static void pcache_shrink(uint32_t want)
{
    static unsigned cursor;      /* resume where the last pass stopped */
    uint32_t freed = 0;
    for (unsigned n = 0; n < PCACHE_BUCKETS && freed < want; n++) {
        unsigned b = (cursor + n) & (PCACHE_BUCKETS - 1);
        if (!__atomic_load_n(&g_pcache[b], __ATOMIC_RELAXED)) continue;
        uint64_t f = spin_lock_irqsave(&g_pcache_lock);
        PCEntry *e = g_pcache[b];
        while (e && freed < want) {
            PCEntry *next = e->next;
            if (pmm_page_refcount(e->frame) <= 1) {
                uint32_t inum = e->inum;
                pcache_remove(e);
                pcache_inode_gc(inum);
                freed++;
            }
            e = next;
        }
        spin_unlock_irqrestore(&g_pcache_lock, f);
        if (freed >= want) { cursor = b; break; }
    }
}

/* the cache takes a reference on `frame` */
static void pcache_put(uint32_t inum, uint32_t index, void *frame)
{
    /* full: make room -- but when nothing could be given back (every page
       in use), stop trying for a while instead of walking the whole table
       on every page fault with interrupts off (that slowed the machine down
       by half) */
    static uint32_t skip;
    if (g_pcache_pages >= pcache_max_pages()) {
        if (skip) { skip--; return; }
        uint32_t before = g_pcache_pages;
        pcache_shrink(1024);
        if (g_pcache_pages == before) { skip = 4096; return; }
    }
    if (pmm_page_refcount(frame) >= 60000) return;             /* near the 16-bit count's top */
    PCEntry *e = (PCEntry *)kmalloc(sizeof(PCEntry));
    if (!e) return;
    uint64_t f = spin_lock_irqsave(&g_pcache_lock);
    PCInode **slot = pcache_inode_slot(inum);
    if (!*slot) {
        PCInode *n = (PCInode *)kmalloc(sizeof(PCInode));
        if (!n) { spin_unlock_irqrestore(&g_pcache_lock, f); kfree(e); return; }
        n->inum = inum;
        n->pages = NULL;
        n->next = NULL;
        *slot = n;
    }
    e->inum = inum;
    e->index = index;
    e->frame = frame;
    pmm_page_incref(frame);
    PCEntry **head = &g_pcache[pcache_bucket(inum, index)];
    e->next = *head;
    e->pprev = head;
    if (*head) (*head)->pprev = &e->next;
    *head = e;
    PCEntry **ihead = &(*slot)->pages;
    e->inext = *ihead;
    e->ipprev = ihead;
    if (*ihead) (*ihead)->ipprev = &e->inext;
    *ihead = e;
    g_pcache_pages++;
    spin_unlock_irqrestore(&g_pcache_lock, f);
}

uint32_t pcache_pages(void) { return g_pcache_pages; }

/* about how many of them no program maps: every 64th bucket looked at, at
   most once a second */
uint32_t pcache_unused_pages(void)
{
    static uint64_t when;
    static uint32_t part_all, part_unused;
    uint64_t now = timer_get_ms();
    if (!when || now - when > 1000) {
        static unsigned from;
        when = now ? now : 1;
        part_all = part_unused = 0;
        from = (from + 1) & 63;
        uint64_t f = spin_lock_irqsave(&g_pcache_lock);
        for (unsigned b = from; b < PCACHE_BUCKETS; b += 64)
            for (PCEntry *e = g_pcache[b]; e; e = e->next) {
                part_all++;
                if (pmm_page_refcount(e->frame) <= 1) part_unused++;
            }
        spin_unlock_irqrestore(&g_pcache_lock, f);
    }
    return part_all ? (uint32_t)((uint64_t)g_pcache_pages * part_unused / part_all) : 0;
}

extern KMutex g_swap_mutex;               /* kernel/swap.c */
extern void swap_lock_lending(void);
extern bool swap_borrow(KMutex *mm, bool *locked);

/* ---- when RAM runs out -----------------------------------------------------
   memd_thread() keeps some free: cached file pages nobody maps go first.
   With nothing left to give, the program that takes the most is ended
   (Linux's OOM killer; oom_score_adj counts -- Chromium marks its tabs with
   it), not whoever happens to touch the next page: that was the shell or
   the compositor as often as not. */
static uint64_t g_oom_ms;                 /* when the last one was ended */
static volatile bool g_oom_want;          /* a program waited 3 s for a page: somebody has to go */

static bool ends_with(const char *s, const char *tail)
{
    uint32_t n = 0, m = 0;
    while (s[n]) n++;
    while (tail[m]) m++;
    if (m > n) return false;
    for (uint32_t i = 0; i < m; i++) if (s[n - m + i] != tail[i]) return false;
    return true;
}

/* the pages only this process has */
static uint64_t own_pages(PageTable *pml4)
{
    uint64_t n = 0, end = 0x0000800000000000ULL;
    for (uint64_t a = vmm_next_mapped(pml4, 0, end); a < end; a = vmm_next_mapped(pml4, a + PAGE_SIZE, end)) {
        uint64_t pte = vmm_get_pte(pml4, a);
        if (!(pte & PAGE_USER)) continue;
        if ((pte & PAGE_SHARED_REF) || pmm_page_refcount((void *)(uintptr_t)(pte & PAGE_ADDR_MASK)) <= 1) n++;
    }
    return n;
}

static bool oom_kill(void)
{
    Process *best = NULL;
    int64_t best_score = 0;
    bool busy = false;
    uint64_t best_pages = 0, total = pmm_get_total_memory() / PAGE_SIZE;
    for (Process *p = process_list_head(); p; p = p->next) {
        if (p->pid <= 2 || !p->pml4 || p->exited || p->vfork_shared || p->oom_score_adj <= -1000) continue;
        if (ends_with(p->exe_path, "/zerp2") || ends_with(p->exe_path, "/wynlogin") || ends_with(p->exe_path, "/init")) continue;
        /* (its memory held by a thread of its own that waits for a page: the
           hungry one is just the one to look at) */
        KMutex *mm = p->mm;
        bool got;
        if (!swap_borrow(mm, &got)) { busy = true; continue; }
        uint64_t n = p->mm == mm && p->pml4 && !p->exited ? own_pages(p->pml4) : 0;
        if (got) kmutex_unlock(mm);
        int64_t score = (int64_t)(n * 1000 / (total ? total : 1)) + p->oom_score_adj;
        if (ends_with(p->exe_path, "/quickshell") || ends_with(p->exe_path, "/qs")) score -= 300;   /* the desktop itself */
        if (n < 2048 || (best && score <= best_score)) continue;     /* under 8 MB: nothing to win */
        best = p; best_score = score; best_pages = n;
    }
    /* One could not be looked at, its memory being changed just now -- and
       that is the hungry one as a rule: another look in a moment, a few times
       (a python of 100 MB was ended for a program that had 1100). */
    static uint32_t s_again;
    if (busy && s_again < 25) { s_again++; g_oom_want = true; return false; }
    s_again = 0;
    if (!best) return false;
    char b[24];
    extern void uint_to_str(uint64_t val, char *buf);
    serial_write_string("OOM: out of memory, ending ");
    serial_write_string(best->exe_path);
    serial_write_string(", pid "); uint_to_str(best->pid, b); serial_write_string(b);
    serial_write_string(", its own "); uint_to_str(best_pages * PAGE_SIZE >> 20, b); serial_write_string(b);
    serial_write_string(" MB\r\n");
    uint64_t f = tasks_lock();
    signal_send_locked(best, 9, NULL);
    tasks_unlock(f);
    g_oom_ms = timer_get_ms();
    return true;
}

static uint64_t mem_low(void)             /* below it the cache shrinks, up to twice it */
{
    uint64_t l = pmm_get_total_memory() / 32;
    return l < (64ull << 20) ? 64ull << 20 : l > (256ull << 20) ? 256ull << 20 : l;
}

/* a program's page could not be had: room made, or a moment waited for the
   thread below. False: give up (15 s of it, or the program is being ended).
   After 3 s that thread is told to end somebody: a few pages coming and
   going kept it from seeing that nothing was left, and the program died of
   a SIGSEGV instead. */
bool mem_wait(void)
{
    Thread *t = sched_current();
    uint64_t now = timer_get_ms();
    if (!t || sched_dying()) return false;
    if (!t->mem_wait_ms || now - t->mem_wait_ms > 25000) t->mem_wait_ms = now;
    if (now - t->mem_wait_ms > 15000) return false;
    if (now - t->mem_wait_ms > 3000) g_oom_want = true;
    uint32_t before = g_pcache_pages;
    pcache_shrink(1024);
    if (g_pcache_pages == before) {
        t->mem_waiting = true;
        __atomic_store_n(&t->mm_lent, true, __ATOMIC_RELEASE);
        sched_sleep_ms(5);
        kmutex_lock(&g_swap_mutex);           /* (whoever took it for lent is done) */
        __atomic_store_n(&t->mm_lent, false, __ATOMIC_RELEASE);
        kmutex_unlock(&g_swap_mutex);
        t->mem_waiting = false;
    }
    return true;
}

void memd_thread(void *arg)
{
    (void)arg;
    bkl_drop();                           /* (a thread starts with it) */
    uint32_t dry = 0;                     /* looks in a row with no memory and nothing to give */
    for (;;) {
        uint64_t low = mem_low(), free = pmm_get_free_memory();
        sched_sleep_ms(free < 2 * low ? 20 : 100);
        free = pmm_get_free_memory();
        if (free < low) {
            while (free < 2 * low) {
                uint32_t before = g_pcache_pages;
                pcache_shrink(1024);
                free = pmm_get_free_memory();
                if (g_pcache_pages == before) break;
                sched_yield();
            }
        }
        /* the programs' part is gone (pmm_alloc_user_page()) */
        uint64_t keep = pmm_get_total_memory() / 16 < (32ull << 20) ? pmm_get_total_memory() / 16 : 32ull << 20;
        dry = free < keep + (2ull << 20) ? dry + 1 : 0;
        /* a program bigger than the RAM keeps it full while its pages go to
           the swap and come back: slow, not out of memory. (It was ended
           after a second of that, two thirds of the swap still free.) */
        static uint64_t swapped_out;
        if (swap_progress(&swapped_out)) dry = 0;
        if ((dry >= (swap_enabled() ? 50u : 5u) || g_oom_want) && timer_get_ms() - g_oom_ms > 1500) {
            dry = 0;
            g_oom_want = false;
            if (free < low) { kmutex_lock(&g_swap_mutex); bkl_lock(); oom_kill(); bkl_drop(); kmutex_unlock(&g_swap_mutex); }       /* (may want another look: g_oom_want) */
        }
    }
}

void pcache_drop_inode(uint32_t inum)
{
    for (bool more = true; more; ) {     /* (a big file's: the lock let go now and then) */
        more = false;
        uint64_t f = spin_lock_irqsave(&g_pcache_lock);
        PCInode **slot = pcache_inode_slot(inum);
        if (*slot) {                 /* most writes: a file never mapped -- nothing here */
            for (int n = 0; (*slot)->pages && n < 256; n++) pcache_remove((*slot)->pages);
            if ((*slot)->pages) more = true;
            else {
                PCInode *n = *slot;
                *slot = n->next;
                kfree(n);
            }
        }
        spin_unlock_irqrestore(&g_pcache_lock, f);
    }
}

/* PTE flags for a cached frame: never writable in place; copy on write
   only where the mapping allows writes (a COW bit on a read-only mapping
   made a write to it succeed with a private copy instead of faulting) */
static uint64_t cached_pte_flags(const VMA *v)
{
    uint64_t f = pte_flags_for(v) & ~PAGE_WRITE;
    if (v->prot & VMA_PROT_WRITE) f |= PAGE_COW;
    return f;
}

/* a cached page into the process: shared, read-only (copy on write when
   writable); a frame with too many sharers is copied instead. The finder's
   reference on it becomes the mapping's. */
static void map_cached(Process *proc, VMA *v, uint64_t page, void *frame)
{
    if (pmm_page_refcount(frame) >= 60000) {
        void *own = pmm_alloc_page();
        if (own) {
            memcpy(P2V((uint64_t)(uintptr_t)own), P2V((uint64_t)(uintptr_t)frame), PAGE_SIZE);
            vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)own, pte_flags_for(v));
            pmm_free_page(frame);
            return;
        }
    }
    vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)frame, cached_pte_flags(v));
}

/* ---- MAP_SHARED file pages ----
   A page of a file mapped MAP_SHARED is one frame for every shared
   mapping of it, in every process, mapped writable where the mapping
   allows (PAGE_SHARED_MAP | PAGE_SHARED_REF: fork shares it, munmap and
   exit drop their reference). Private mappings of the file map it copy on
   write, so they see what was written. The table keeps a reference on the
   frame and on the file (which keeps the inode, even an unlinked one).
   Written back to the file: by msync(), and by the flusher thread once no
   mapping is left -- then the entry goes. (Each mapping used to get a
   private copy: a JIT writing code through one mapping of a file and
   running it through another -- GStreamer's orc -- ran zeros, and a
   Wayland keymap written by the compositor reached no client.) read()
   and write() go to the disk, not to these frames: a file being changed
   through a shared mapping shows the change to read() after the writeback. */
typedef struct ShEntry {
    uint32_t inum, index;          /* page `index` of inode `inum` */
    void *frame;
    VmaFile *file;                 /* for the writeback; holds the inode */
    bool writable;                 /* mapped writable once: may differ from the disk */
    struct ShEntry *next;
} ShEntry;
#define SHMAP_BUCKETS 256
static ShEntry *g_shmap[SHMAP_BUCKETS];

static ShEntry **sh_slot(uint32_t inum, uint32_t index)
{
    ShEntry **pp = &g_shmap[(inum * 2654435761u ^ index * 40503u) & (SHMAP_BUCKETS - 1)];
    while (*pp && ((*pp)->inum != inum || (*pp)->index != index)) pp = &(*pp)->next;
    return pp;
}

extern int64_t ext2_inode_size(uint32_t inum);

static Spinlock g_sh_lock = SPINLOCK_INIT("shared pages");   /* the table; only the flusher takes entries out */

/* the shared frame of a page with a new reference on it, or NULL; atomic
   against the flusher, which frees entries nothing maps */
static void *sh_get(uint32_t inum, uint32_t index, bool writable)
{
    uint64_t f = spin_lock_irqsave(&g_sh_lock);
    ShEntry *e = *sh_slot(inum, index);
    void *frame = NULL;
    if (e) {
        pmm_page_incref(e->frame);
        if (writable) e->writable = true;
        frame = e->frame;
    }
    spin_unlock_irqrestore(&g_sh_lock, f);
    return frame;
}

/* the frame's bytes to the file (up to the file's current end: a page
   past it is not written, the file does not grow). Disk I/O. */
static void sh_writeback(uint32_t inum, uint32_t index, void *frame, VmaFile *file)
{
    int64_t size = ext2_inode_size(inum);
    uint64_t off = (uint64_t)index * PAGE_SIZE;
    if (size < 0 || off >= (uint64_t)size) return;
    uint64_t n = (uint64_t)size - off;
    if (n > PAGE_SIZE) n = PAGE_SIZE;
    /* a copy of the file: its own offset (faults seek the shared one);
       written only if the descriptor was open for writing (mmap() and
       mprotect() let no other mapping write) */
    VfsFile w;
    memcpy(&w, file->vf, sizeof w);
    if (!(w.flags & VFS_O_WRITE)) return;
    if (vfs_seek(&w, (int64_t)off, 0) >= 0) vfs_write(&w, P2V((uint64_t)(uintptr_t)frame), (uint32_t)n);
}

/* a shared page into the process: the one frame, created from the file
   on the first touch of any mapping */
static bool fault_in_shared(Process *proc, VMA *v, uint64_t page)
{
    VfsFile *cf = (VfsFile *)v->file->vf;
    uint32_t inum = cf->node.first_cluster;
    uint64_t in_vma = page - v->start;
    uint32_t index = (uint32_t)((v->file_off + in_vma) / PAGE_SIZE);
    const bool writable = (v->prot & VMA_PROT_WRITE) != 0;
    void *frame = sh_get(inum, index, writable);
    if (!frame) {
        void *fresh = zeroed_frame();
        if (!fresh) return false;
        VfsFile r;                                   /* its own offset */
        memcpy(&r, cf, sizeof r);
        if (vfs_seek(&r, (int64_t)(v->file_off + in_vma), 0) >= 0) vfs_read(&r, P2V((uint64_t)(uintptr_t)fresh), PAGE_SIZE);
        ShEntry *e = (ShEntry *)kmalloc(sizeof(ShEntry));
        if (!e) { pmm_free_page(fresh); return false; }
        e->inum = inum;
        e->index = index;
        e->frame = fresh;              /* the table's reference */
        e->file = v->file;
        e->writable = writable;
        e->next = NULL;
        uint64_t f = spin_lock_irqsave(&g_sh_lock);   /* (someone else's may be there by now) */
        ShEntry **slot = sh_slot(inum, index);
        if (*slot) {
            frame = (*slot)->frame;
            pmm_page_incref(frame);
            if (writable) (*slot)->writable = true;
        } else {
            *slot = e;
            file_ref(v->file);
            pmm_page_incref(fresh);    /* the mapping's reference */
            frame = fresh;
            e = NULL;
        }
        spin_unlock_irqrestore(&g_sh_lock, f);
        if (e) { pmm_free_page(fresh); kfree(e); }
    }
    vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)frame,
                 pte_flags_for(v) | PAGE_SHARED_MAP | PAGE_SHARED_REF);
    return true;
}

void shmap_flush_unmapped(void)
{
    for (unsigned b = 0; b < SHMAP_BUCKETS; b++) {
        for (ShEntry **pp = &g_shmap[b]; *pp; ) {
            ShEntry *e = *pp;
            if (pmm_page_refcount(e->frame) > 1) { pp = &e->next; continue; }   /* still mapped */
            if (e->writable) {
                e->writable = false;
                sh_writeback(e->inum, e->index, e->frame, e->file);       /* may sleep: then look again */
                if (pmm_page_refcount(e->frame) > 1 || e->writable) { pp = &g_shmap[b]; continue; }
            }
            uint64_t rflags = spin_lock_irqsave(&g_sh_lock);
            /* unlink exactly e (the bucket may have changed while writing) */
            ShEntry **q = &g_shmap[b];
            while (*q && *q != e) q = &(*q)->next;
            bool gone = *q == e && pmm_page_refcount(e->frame) <= 1 && !e->writable;
            if (gone) *q = e->next;
            spin_unlock_irqrestore(&g_sh_lock, rflags);
            if (gone) {
                pmm_free_page(e->frame);
                file_unref(e->file);
                kfree(e);
            }
            pp = &g_shmap[b];          /* the bucket again, from its start */
        }
    }
}

void shmap_sync_range(Process *proc, uint64_t start, uint64_t end)
{
    /* sixteen pages at a time, each with references of ours: the process's
       memory is not held while the disk works */
    enum { N = 16 };
    struct { uint32_t inum, index; void *frame; VmaFile *file; } w[N];
    uint64_t page = start & ~(uint64_t)(PAGE_SIZE - 1);
    KMutex *mm = proc->mm;
    while (page < end) {
        uint32_t n = 0;
        kmutex_lock(mm);
        while (page < end && n < N) {
            /* the mapping this page is in, or the next one above it */
            VMA *v = NULL;
            for (VMA *c = proc->vma_list; c; c = c->next)
                if ((c->flags & VMA_SHARED) && c->file && c->end > page && c->start < end && (!v || c->start < v->start)) v = c;
            if (!v) { page = end; break; }
            if (page < v->start) page = v->start;
            const uint32_t inum = ((VfsFile *)v->file->vf)->node.first_cluster;
            const uint64_t z = v->end < end ? v->end : end;
            for (; page < z && n < N; page += PAGE_SIZE) {
                uint32_t index = (uint32_t)((v->file_off + (page - v->start)) / PAGE_SIZE);
                uint64_t f = spin_lock_irqsave(&g_sh_lock);
                ShEntry *e = *sh_slot(inum, index);
                if (e && e->writable) {
                    pmm_page_incref(e->frame);
                    file_ref(e->file);
                    w[n].inum = inum; w[n].index = index; w[n].frame = e->frame; w[n].file = e->file;
                    n++;
                }
                spin_unlock_irqrestore(&g_sh_lock, f);
            }
        }
        kmutex_unlock(mm);
        for (uint32_t i = 0; i < n; i++) {
            sh_writeback(w[i].inum, w[i].index, w[i].frame, w[i].file);
            pmm_free_page(w[i].frame);
            file_unref(w[i].file);
        }
    }
}

/* file-backed: the faulting page and the following not-yet-present pages
   of the same VMA, read in one go (up to the mapped length; past it, and
   past the end of the file, pages stay zero) */
static bool fault_in_file_held(Process *proc, VMA *v, uint64_t page)
{
    if (v->flags & VMA_SHARED) return fault_in_shared(proc, v, page);
    /* whole pages of an ext2 file go through the page cache */
    VfsFile *cf = (VfsFile *)v->file->vf;
    uint32_t inum = cf->node.first_cluster;
    uint64_t in_vma0 = page - v->start;
    bool cacheable = inum != 0 && inum < 0xFFFFFF00u && !(v->file_off & (PAGE_SIZE - 1)) &&
                     in_vma0 + PAGE_SIZE <= v->file_len;
    /* a page some mapping shares: this private one sees it, copy on write */
    if (!(v->file_off & (PAGE_SIZE - 1))) {
        void *sf = sh_get(inum, (uint32_t)((v->file_off + in_vma0) / PAGE_SIZE), false);
        if (sf) {
            if (vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)sf, cached_pte_flags(v))) return true;
            pmm_free_page(sf);
            return false;
        }
    }
    if (cacheable) {
        void *hit = pcache_get(inum, (uint32_t)((v->file_off + in_vma0) / PAGE_SIZE));
        if (hit) {
            map_cached(proc, v, page, hit);
            /* fault-around: the cached pages after it too, as the disk
               path maps a whole read-ahead -- one page per fault made a
               warm cache slower than the disk */
            for (uint32_t i = 1; i < FILE_READAHEAD_PAGES; i++) {
                uint64_t a = page + (uint64_t)i * PAGE_SIZE;
                uint64_t in_a = a - v->start;
                /* (a page in swap is this process's own, changed copy:
                   never the file's again) */
                if (a >= v->end || in_a + PAGE_SIZE > v->file_len ||
                    (vmm_get_pte_raw(proc->pml4, a) & (PAGE_PRESENT | PAGE_SWAPPED))) break;
                void *next = pcache_get(inum, (uint32_t)((v->file_off + in_a) / PAGE_SIZE));
                if (!next) break;
                map_cached(proc, v, a, next);
            }
            return true;
        }
    }

    const int ra __attribute__((cleanup(ra_give))) = ra_take();
    uint8_t *const ra_buf = ra < 0 ? NULL : g_ra[ra];

    uint32_t npages = 1;
    if (ra_buf) {
        while (npages < FILE_READAHEAD_PAGES) {
            uint64_t a = page + (uint64_t)npages * PAGE_SIZE;
            if (a >= v->end || (vmm_get_pte_raw(proc->pml4, a) & (PAGE_PRESENT | PAGE_SWAPPED))) break;
            npages++;
        }
    }

    uint64_t in_vma = page - v->start;
    uint64_t want = 0;
    if (in_vma < v->file_len) {
        want = v->file_len - in_vma;
        if (want > (uint64_t)npages * PAGE_SIZE) want = (uint64_t)npages * PAGE_SIZE;
    }

    uint8_t *buf = ra_buf;
    uint8_t *single = NULL;
    if (!buf) {                       /* no read-ahead buffer: just this page */
        single = (uint8_t *)zeroed_frame();
        if (!single) return false;
        buf = (uint8_t *)P2V((uint64_t)(uintptr_t)single);
    }

    int32_t got = 0;
    if (want) {
        VfsFile f;                    /* (its own offset: others fault on the same file) */
        memcpy(&f, cf, sizeof f);
        if (vfs_seek(&f, (int64_t)(v->file_off + in_vma), 0) >= 0)
            got = vfs_read(&f, buf, (uint32_t)want);
        if (got < 0) got = 0;
    }

    if (single) {
        for (uint64_t i = (uint64_t)got; i < PAGE_SIZE; i++) buf[i] = 0;
        if (vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)single, pte_flags_for(v))) return true;
        pmm_free_page(single);
        return false;
    }

    for (uint32_t i = 0; i < npages; i++) {
        uint64_t off = (uint64_t)i * PAGE_SIZE;
        uint64_t in_vma_i = in_vma + off;
        bool cache_it = cacheable && in_vma_i + PAGE_SIZE <= v->file_len && off + PAGE_SIZE <= (uint64_t)got;
        uint32_t index = (uint32_t)((v->file_off + in_vma_i) / PAGE_SIZE);
        if (cache_it && i > 0) {
            void *hit = pcache_get(inum, index);   /* read-ahead over a cached page */
            if (hit) { map_cached(proc, v, page + off, hit); continue; }
        }
        uint8_t *frame = (uint8_t *)pmm_alloc_user_page();
        if (!frame) { pcache_shrink(256); frame = (uint8_t *)(i ? pmm_alloc_user_page() : pmm_alloc_page()); }
        if (!frame) {
            if (i == 0) return false;     /* out of memory: the access faults for real */
            break;                        /* read-ahead is only a bonus */
        }
        uint8_t *fv = (uint8_t *)P2V((uint64_t)(uintptr_t)frame);
        for (uint64_t k = 0; k < PAGE_SIZE; k++)
            fv[k] = off + k < (uint64_t)got ? buf[off + k] : 0;
        if (cache_it) {
            pcache_put(inum, index, frame);
            if (pmm_page_refcount(frame) > 1) {      /* cached: share it */
                if (!vmm_map_page(proc->pml4, page + off, (uint64_t)(uintptr_t)frame, cached_pte_flags(v))) { pmm_free_page(frame); return i > 0; }
                continue;
            }
        }
        if (!vmm_map_page(proc->pml4, page + off, (uint64_t)(uintptr_t)frame, pte_flags_for(v))) { pmm_free_page(frame); return i > 0; }
    }
    return true;
}

/* What is read and what goes into the page cache: one step for whoever
   writes to the file (drivers/fs/ext2.c) */
static bool fault_in_file(Process *proc, VMA *v, uint64_t page)
{
    extern void ext2_hold_data(uint32_t inum), ext2_drop_data(uint32_t inum);
    const uint32_t inum = ((const VfsFile *)v->file->vf)->node.first_cluster;
    const bool disk = inum && inum < 0xFFFFFF00u;
    if (disk) ext2_hold_data(inum);
    bool ok = fault_in_file_held(proc, v, page);
    if (disk) ext2_drop_data(inum);
    return ok;
}

/* A page in swap, and making room when RAM is out, need the swap's mutex --
   and taking it may sleep: it is taken first, and everything looked up
   again after (the loop). The process's own memory lock is held throughout. */
bool mem_wait(void);

static bool fault_in(Process *proc, uint64_t addr, uint32_t access);

bool vma_fault_fast(Process *proc, uint64_t addr, uint32_t access, uint64_t err)
{
    if (!proc->pml4) return false;
    uint64_t page = addr & ~(uint64_t)(PAGE_SIZE - 1);
    if (err & 1) {                                       /* there: a write to a page shared by fork()? */
        if (!(err & 2) || !(vmm_get_page_flags(proc->pml4, page) & PAGE_COW)) return false;
        return vmm_resolve_cow_page(proc->pml4, page);
    }
    VMA *v = vma_find(proc, addr);
    if (!v || (v->flags & (VMA_GUARD | VMA_MEMFD)) || (v->prot & access) != access) return false;
    uint64_t raw = vmm_get_pte_raw(proc->pml4, page);
    if (raw & PAGE_PRESENT) return true;                 /* another of its threads was first */
    if (pte_swapped(raw) || !(v->flags & VMA_LAZY) || ((v->flags & VMA_FILE) && v->file)) return false;
    void *frame = pmm_alloc_user_page();                 /* (making room when RAM is out: the full way) */
    if (!frame) return false;
    memset(P2V((uint64_t)(uintptr_t)frame), 0, PAGE_SIZE);
    if (vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)frame, pte_flags_for(v))) return true;
    pmm_free_page(frame);
    return false;
}

bool vma_fault_in(Process *proc, uint64_t addr, uint32_t access)
{
    if (!proc) return false;
    KMutex *mm = proc->mm;
    kmutex_lock(mm);
    bool ok = fault_in(proc, addr, access);
    kmutex_unlock(mm);
    return ok;
}

static bool fault_in(Process *proc, uint64_t addr, uint32_t access)
{
    if (!proc || !proc->pml4) return false;
    { Thread *ct = sched_current(); if (ct) ct->fault_sigbus = false; }
    uint64_t page = addr & ~(uint64_t)(PAGE_SIZE - 1);
    bool locked = false, ok = false;
    int why = 0;   /* a failure's reason, for the log: 1 no VMA, 2 not lazy, 3 access, 4 swap in, 5 file, 6 no memory */
    /* (under memory pressure the pages a reclaim frees can go to another
       core's allocations first: a few rounds) */
    for (int tries = 0; tries < 1000; tries++) {
        VMA *v = vma_find(proc, addr);
        uint64_t raw = vmm_get_pte_raw(proc->pml4, page);
        bool swapped = pte_swapped(raw);
        if (!v || (v->flags & VMA_GUARD)) { why = 1; break; }
        if ((v->prot & access) != access) { why = 3; break; }   /* PROT_NONE, or no write/exec */

        /* Present by now: another core's thread of this process faulted on
           the same page and filled it while this one waited for the kernel
           lock -- also in a region that is not demand-paged (brk's heap: a
           page brought back from swap). The access just runs again (a
           permission problem faults anew, with the present bit set). */
        if (raw & PAGE_PRESENT) { ok = true; break; }
        if (!swapped && !(v->flags & VMA_LAZY)) { why = 2; break; }

        /* a memfd's shared view: its one frame for the page (taken now if
           nobody touched it yet), held by this mapping like an eager one */
        if (!swapped && (v->flags & VMA_MEMFD) && v->file) {
            const VfsFile *mf = (const VfsFile *)v->file->vf;
            uint64_t phys = memfd_page_get((int)mf->current_cluster, (v->file_off + (page - v->start)) / PAGE_SIZE);
            if (!phys) {                         /* past its end, or no RAM: SIGBUS (Linux) */
                Thread *ct = sched_current();
                if (ct) ct->fault_sigbus = true;
                why = 6;
                break;
            }
            /* (its reference: the mapping's) */
            ok = vmm_map_page(proc->pml4, page, phys, pte_flags_for(v) | PAGE_SHARED_MAP | PAGE_SHARED_REF);
            if (!ok) { pmm_free_page((void *)(uintptr_t)phys); why = 6; }
            break;
        }
        bool is_file = !swapped && (v->flags & VMA_FILE) && v->file;
        if (swapped && !locked && !kmutex_held(&g_swap_mutex)) {
            swap_lock_lending();
            locked = true;
            continue;                          /* everything again */
        }
        if (swapped) { ok = swap_in(proc, v, page); why = 4; break; }
        if (is_file) { ok = fault_in_file(proc, v, page); why = 5; break; }

        void *frame = zeroed_frame();
        if (!frame) {
            /* no RAM at all: some goes out to swap (the reclaim thread was
               too slow), then all of it again */
            why = 6;
            if (swap_enabled()) {
                if (!locked && !kmutex_held(&g_swap_mutex)) { swap_lock_lending(); locked = true; }
                if (swap_reclaim(256)) continue;
            }
            /* nothing to put out (or the swap is full): a moment for
               memd_thread() to end the biggest program, the swap
               let go meanwhile */
            if (locked) { kmutex_unlock(&g_swap_mutex); locked = false; }
            if (!mem_wait()) break;            /* out of memory: the access faults for real */
            continue;
        }
        ok = vmm_map_page(proc->pml4, page, (uint64_t)(uintptr_t)frame, pte_flags_for(v));
        if (ok) break;
        pmm_free_page(frame);                  /* (no memory for a page table) */
        why = 6;
        if (locked) { kmutex_unlock(&g_swap_mutex); locked = false; }
        if (!mem_wait()) break;
    }
    if (locked) kmutex_unlock(&g_swap_mutex);
    if (ok) { Thread *ct = sched_current(); if (ct) ct->mem_wait_ms = 0; }     /* (the next wait is another one) */
    if (!ok && why >= 4) {   /* the kernel failing the program, not the program's own fault */
        extern void uint_to_hex(uint64_t val, char *buf);
        char b[24];
        serial_write_string(why == 4 ? "VMA: a page could not come back from swap at " :
                            why == 5 ? "VMA: a file page could not be read at " : "VMA: no memory for a page at ");
        uint_to_hex(addr, b); serial_write_string(b);
        serial_write_string("\r\n");
    }
    return ok;
}

/* Ensure a VMA boundary exists exactly at `addr`, splitting whichever VMA
   currently straddles it (if any) into two nodes with identical prot/flags.
   No-op if addr already falls on a boundary or inside no VMA. On OOM,
   leaves the list unsplit -- callers only use this to make a subsequent
   full-vs-partial-coverage check exact, they degrade to "partial coverage"
   rather than corrupting anything if it can't allocate. */
static void vma_split_at(Process *proc, uint64_t addr)
{
    for (VMA *v = proc->vma_list; v; v = v->next) {
        if (addr > v->start && addr < v->end) {
            VMA *tail = (VMA *)kmalloc(sizeof(VMA));
            if (!tail) return;
            tail->start = addr;
            tail->end = v->end;
            tail->prot = v->prot;
            tail->flags = v->flags;
            /* the file view continues where the head stops */
            uint64_t cut = addr - v->start;
            tail->file = v->file;
            file_ref(v->file);
            tail->file_off = v->file_off + cut;
            tail->file_len = v->file_len > cut ? v->file_len - cut : 0;
            if (v->file_len > cut) v->file_len = cut;
            tail->next = proc->vma_list;
            proc->vma_list = tail;
            v->end = addr;
            return;
        }
    }
}

/* Can b be appended to a (a->end == b->start)? Same prot and flags, and a
   file view that continues: b starts where a's file bytes end, a fully
   backed. */
static bool vma_mergeable(const VMA *a, const VMA *b)
{
    if (a->end != b->start || a->prot != b->prot || a->flags != b->flags || a->file != b->file) return false;
    if (!a->file) return true;
    return a->file_len == a->end - a->start && b->file_off == a->file_off + a->file_len;
}

/* Glue v to its neighbours where they match: mprotect() splits mappings
   and nothing joined them again -- JavaScriptCore and WebKit's allocator
   flip permissions all the time, and a process ended up with thousands of
   VMAs. */
static void vma_merge_around(Process *proc, VMA *v)
{
    for (int pass = 0; pass < 2; pass++) {
        VMA *prev = NULL;
        for (VMA *n = proc->vma_list; n; prev = n, n = n->next) {
            if (n == v) continue;
            VMA *keep, *gone;
            if (vma_mergeable(v, n)) { keep = v; gone = n; }
            else if (vma_mergeable(n, v)) { keep = n; gone = v; }
            else continue;
            keep->end = gone->end;
            if (keep->file) keep->file_len += gone->file_len;
            /* unlink `gone` */
            VMA **pp = &proc->vma_list;
            while (*pp && *pp != gone) pp = &(*pp)->next;
            if (*pp) *pp = gone->next;
            if (proc->vma_cache == gone) proc->vma_cache = NULL;
            vma_free(gone);
            v = keep;
            (void)prev;
            break;
        }
    }
}

bool vma_protect_range(Process *proc, uint64_t start, uint64_t end, uint32_t new_prot)
{
    vma_split_at(proc, start);
    vma_split_at(proc, end);

    uint64_t covered = 0;
    VMA *changed[4];
    int nchanged = 0;
    for (VMA *v = proc->vma_list; v; v = v->next) {
        if (v->start >= start && v->end <= end && v->start < v->end) {
            v->prot = new_prot;
            covered += (v->end - v->start);
            if (nchanged < 4) changed[nchanged++] = v;
        }
    }
    /* merge only while the changed nodes are few (the usual case); a node
       merged away is never used again from `changed` */
    if (nchanged == 1) vma_merge_around(proc, changed[0]);
    return covered == (end - start);
}

bool vma_lock_range(Process *proc, uint64_t start, uint64_t end, bool on)
{
    vma_split_at(proc, start);
    vma_split_at(proc, end);
    uint64_t covered = 0;
    for (VMA *v = proc->vma_list; v; v = v->next) {
        if (v->start < start || v->end > end || v->start >= v->end) continue;
        v->flags = on ? v->flags | VMA_LOCKED : v->flags & ~(uint32_t)VMA_LOCKED;
        covered += v->end - v->start;
    }
    return covered == end - start;
}

void vma_unmap_range(Process *proc, uint64_t start, uint64_t end)
{
    vma_split_at(proc, start);
    vma_split_at(proc, end);

    VMA *prev = NULL;
    VMA *v = proc->vma_list;
    while (v) {
        VMA *next = v->next;
        if (v->start >= start && v->end <= end && v->start < v->end) {
            if (prev) prev->next = next; else proc->vma_list = next;
            if (proc->vma_cache == v) proc->vma_cache = NULL;
            vma_free(v);
        } else {
            prev = v;
        }
        v = next;
    }
}
