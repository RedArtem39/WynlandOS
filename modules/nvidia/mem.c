/*
 * WynlandOS - nvidia.ko: memory: the core's pages, their kernel mappings,
 * a program's pages lent to the card, the card's registers
 *
 * The card sees physical addresses (no IOMMU remapping here). Memory it
 * reads past the CPU's caches is asked for as uncached or write-combined:
 * the frames' lines are flushed out of the caches once, and every mapping
 * made for it is of that kind. (Their other address, in the direct map, is
 * not used meanwhile; a line the CPU reads there by itself is clean and
 * never written back.)
 */
#include "canopy.h"
#include <wynland/vmm.h>
#include <wynland/pmm.h>
#include <wynland/process.h>
#include <wynland/vma.h>

/* ---- kernel addresses --------------------------------------------------- */

/* A part of the kernel half nothing else uses: include/wynland/memlayout.h.
   A range given back keeps its page tables and serves the next one of its
   size. A page nobody maps follows each. */
#define NV_VA_BASE 0xFFFFD00000000000ull

typedef struct NvVa { struct NvVa *next; uint64_t va, n; bool owns; } NvVa;
#define VA_HASH 256
static NvVa *g_used[VA_HASH], *g_free_va;
static uint64_t g_va_next = NV_VA_BASE;
static Spinlock g_va_lock = SPINLOCK_INIT("nvidia va");
#define HASH(va) ((((va) >> 12) * 0x9E3779B97F4A7C15ull) >> 56)

static NvVa *va_get(uint64_t n)
{
    uint64_t f = spin_lock_irqsave(&g_va_lock);
    NvVa **p = &g_free_va, *v;
    while ((v = *p) && v->n != n) p = &v->next;
    if (v) *p = v->next;
    spin_unlock_irqrestore(&g_va_lock, f);
    if (!v) {
        if (!(v = kmalloc(sizeof *v))) return NULL;
        v->n = n;
        v->va = __atomic_fetch_add(&g_va_next, (n + 1) << 12, __ATOMIC_RELAXED);
    }
    v->owns = false;
    return v;
}
static void va_put(NvVa *v)
{
    uint64_t f = spin_lock_irqsave(&g_va_lock);
    v->next = g_free_va;
    g_free_va = v;
    spin_unlock_irqrestore(&g_va_lock, f);
}
static void va_use(NvVa *v)
{
    uint64_t f = spin_lock_irqsave(&g_va_lock);
    NvVa **h = &g_used[HASH(v->va)];
    v->next = *h;
    *h = v;
    spin_unlock_irqrestore(&g_va_lock, f);
}
static NvVa *va_unuse(uint64_t va)
{
    uint64_t f = spin_lock_irqsave(&g_va_lock);
    NvVa **p = &g_used[HASH(va)], *v;
    while ((v = *p) && v->va != va) p = &v->next;
    if (v) *p = v->next;
    spin_unlock_irqrestore(&g_va_lock, f);
    return v;
}

uint64_t nv_cache_bits(uint32_t cache)
{
    if (cache == NV_MEMORY_CACHED) return 0;
    if (cache == NV_MEMORY_WRITECOMBINED) return PAGE_PAT;      /* PAT4: kernel/vmm.c */
    return PAGE_CACHE_DISABLE | PAGE_WRITE_THROUGH;
}

/* takes [0, n) of v's pages out, and frees them after every core forgot them */
static void unmap(NvVa *v, uint64_t n)
{
    PageTable *k = vmm_get_kernel_pml4();
    for (uint64_t i = 0; i < n;) {
        uint64_t f, end = i + 512 < n ? i + 512 : n;
        __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
        vmm_tlb_batch_begin();
        for (; i < end; i++) {
            uint64_t p = v->owns ? vmm_get_phys(k, v->va + (i << 12)) : 0;
            vmm_unmap_page(k, v->va + (i << 12));
            if (p) vmm_free_page_after_flush((void *)(uintptr_t)(p & ~0xFFFull));
        }
        vmm_tlb_batch_end();
        if (f & 0x200) __asm__ volatile("sti" ::: "memory");
    }
}

void *nv_vmap(const uint64_t *phys, uint64_t start, uint64_t n, uint32_t cache)
{
    if (!n) return NULL;
    NvVa *v = va_get(n);
    if (!v) return NULL;
    PageTable *k = vmm_get_kernel_pml4();
    const uint64_t bits = PAGE_WRITE | PAGE_NX | nv_cache_bits(cache);
    for (uint64_t i = 0; i < n; i++)
        if (!vmm_map_page(k, v->va + (i << 12), phys ? phys[i] : start + (i << 12), bits)) {
            unmap(v, i);
            va_put(v);
            return NULL;
        }
    va_use(v);
    return (void *)v->va;
}
void nv_vunmap(void *va)
{
    NvVa *v = va_unuse((uint64_t)va & ~0xFFFull);
    if (!v) { nv_say("unmapping %p, which is not mapped (from %p)", va, __builtin_return_address(0)); return; }
    unmap(v, v->n);
    va_put(v);
}

/* ---- os_alloc_mem(): big blocks (the firmware: 70 MB) of scattered pages,
   not of the kernel's heap */

#define BIG (64u << 10)

NV_STATUS os_alloc_mem(void **out, NvU64 size)
{
    if (!out) return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (size < BIG || nv_atomic()) {
        *out = kmalloc(size ? size : 1);
        return *out ? NV_OK : NV_ERR_NO_MEMORY;
    }
    const uint64_t n = NV_PAGES(size);
    NvVa *v = va_get(n);
    if (!v) return NV_ERR_NO_MEMORY;
    v->owns = true;
    PageTable *k = vmm_get_kernel_pml4();
    for (uint64_t i = 0; i < n; i++) {
        void *p = pmm_alloc_page();
        if (!p || !vmm_map_page(k, v->va + (i << 12), (uint64_t)p, PAGE_WRITE | PAGE_NX)) {
            if (p) pmm_free_page(p);
            unmap(v, i);
            va_put(v);
            return NV_ERR_NO_MEMORY;
        }
    }
    va_use(v);
    *out = (void *)v->va;
    return NV_OK;
}
void os_free_mem(void *p)
{
    if (!p) return;
    if ((uint64_t)p >= NV_VA_BASE && (uint64_t)p < g_va_next) nv_vunmap(p);
    else kfree(p);
}

/* ---- the card's registers and memory window ----------------------------- */

void *os_map_kernel_space(NvU64 start, NvU64 size, NvU32 mode)
{
    if (!size) return NULL;                           /* (address 0 is one: the BIOS's data) */
    const uint64_t off = start & 0xFFF;
    char *va = nv_vmap(NULL, start - off, NV_PAGES(size + off), mode);
    return va ? va + off : NULL;
}
void os_unmap_kernel_space(void *va, NvU64 size) { (void)size; if (va) nv_vunmap(va); }
void *os_map_device_paddr_range_protected(NvU64 p, NvU64 n) { (void)p; (void)n; return NULL; }

/* ---- pages for the core ------------------------------------------------- */

static NvAlloc *alloc_new(uint64_t n, uint32_t cache)
{
    void *p;
    if (!n || n > (1u << 28) || os_alloc_mem(&p, sizeof(NvAlloc) + n * 8) != NV_OK) return NULL;
    NvAlloc *a = p;
    memset(a, 0, sizeof *a);
    a->refs = 1;
    a->n = (uint32_t)n;
    a->cache = cache;
    return a;
}
static void alloc_put(NvAlloc *a)
{
    if (!a || __atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (a->owned) for (uint32_t i = 0; i < a->n; i++) pmm_free_page((void *)a->phys[i]);
    os_free_mem(a);
}

/* n frames in a row, on a boundary of their own size (2 MB at most), as
   Linux's allocator gives them: the card's big pages need it */
static uint64_t run_alloc(uint64_t n)
{
    uint64_t align = 1;
    while (align < n && align < 512) align <<= 1;
    if (n == 1) return (uint64_t)pmm_alloc_page();
    uint64_t got = n + align - 1, p = (uint64_t)pmm_alloc_contiguous((uint32_t)got);
    if (!p) return 0;
    uint64_t at = (p + (align << 12) - 1) & ~((align << 12) - 1);
    for (uint64_t q = p; q < p + (got << 12); q += 4096)
        if (q < at || q >= at + (n << 12)) pmm_free_page((void *)q);
    return at;
}

/* the frame's lines out of every cache: written back what was there */
static void flush_frame(uint64_t phys)
{
    const char *p = P2V(phys);
    for (int i = 0; i < 4096; i += 64) __asm__ volatile("clflush (%0)" :: "r"(p + i));
}

NV_STATUS nv_alloc_pages(nv_state_t *nv, NvU32 count, NvU64 page_size, NvBool contig, NvU32 cache, NvBool zeroed,
                         NvBool unencrypted, NvS32 node, NvU64 *pte, void **priv)
{
    (void)nv; (void)unencrypted; (void)node;
    if (!count || (!contig && !page_size)) return NV_ERR_INVALID_ARGUMENT;
    NvAlloc *a = alloc_new(count, cache);
    if (!a) return NV_ERR_NO_MEMORY;
    a->owned = true;
    uint64_t chunk = contig ? count : (page_size + 4095) >> 12;
    a->n = 0;
    while (a->n < count) {
        /* (a last piece shorter than the page asked for: as many as fit) */
        uint64_t take = chunk < count - a->n ? chunk : count - a->n;
        uint64_t p = run_alloc(take);
        if (!p) { alloc_put(a); return NV_ERR_NO_MEMORY; }
        for (uint64_t i = 0; i < take; i++) {
            uint64_t q = p + (i << 12);
            /* always zeroed: what the frame held was somebody's */
            memset(P2V(q), 0, 4096);
            if (cache != NV_MEMORY_CACHED) flush_frame(q);
            a->phys[a->n++] = q;
        }
    }
    (void)zeroed;
    __asm__ volatile("mfence" ::: "memory");
    for (uint32_t i = 0; i < (contig ? 1 : count); i++) pte[i] = a->phys[i];
    *priv = a;
    return NV_OK;
}
NV_STATUS nv_free_pages(nv_state_t *nv, NvU32 n, NvBool contig, NvU32 cache, void *priv)
{
    (void)nv; (void)n; (void)contig; (void)cache;
    alloc_put(priv);
    return NV_OK;
}
void nv_inc_alloc_refcount(void *a) { if (a) __atomic_add_fetch(&((NvAlloc *)a)->refs, 1, __ATOMIC_ACQ_REL); }
void nv_dec_alloc_refcount(nv_state_t *nv, void *a) { (void)nv; alloc_put(a); }

/* memory that is somebody else's, by its addresses */
static NV_STATUS foreign(const NvU64 *phys, uint64_t n, bool contig, uint32_t cache, void **priv)
{
    NvAlloc *a = alloc_new(n, cache);
    if (!a) return NV_ERR_NO_MEMORY;
    for (uint64_t i = 0; i < n; i++) a->phys[i] = contig ? phys[0] + (i << 12) : phys[i];
    *priv = a;
    return NV_OK;
}
NV_STATUS nv_alias_pages(nv_state_t *nv, NvU32 n, NvU64 page_size, NvU32 contig, NvU32 cache, NvU64 guest,
                         NvU64 *pte, NvBool carveout, void **priv)
{
    (void)nv; (void)page_size; (void)guest; (void)carveout;
    return foreign(pte, n, contig, cache, priv);
}
NV_STATUS nv_register_phys_pages(nv_state_t *nv, NvU64 *phys, NvU64 n, NvU32 cache, void **priv)
{
    (void)nv;
    return foreign(phys, n, false, cache, priv);
}
void nv_unregister_phys_pages(nv_state_t *nv, void *priv) { (void)nv; alloc_put(priv); }
NV_STATUS nv_register_peer_io_mem(nv_state_t *nv, NvU64 *phys, NvU64 n, void **priv)
{
    (void)nv;
    return foreign(phys, n, true, NV_MEMORY_UNCACHED, priv);
}
void nv_unregister_peer_io_mem(nv_state_t *nv, void *priv) { (void)nv; alloc_put(priv); }

NV_STATUS nv_get_num_phys_pages(void *priv, NvU32 *n) { *n = ((NvAlloc *)priv)->n; return NV_OK; }
/* (a page's token, Linux's struct page *, is its physical address here) */
NV_STATUS nv_get_phys_pages(void *priv, void *pages, NvU32 *n)
{
    NvAlloc *a = priv;
    if (*n > a->n) *n = a->n;
    memcpy(pages, a->phys, *n * 8ull);
    return NV_OK;
}

void *nv_alloc_kernel_mapping(nv_state_t *nv, void *priv, NvU64 index, NvU32 off, NvU64 size, void **out)
{
    (void)nv;
    NvAlloc *a = priv;
    const uint64_t n = NV_PAGES(size + off);
    *out = NULL;
    if (!n || index >= a->n || n > a->n - index) return NULL;
    /* one ordinary page: in the direct map. (A program's too: its frame is RAM.) */
    if (n == 1 && a->cache == NV_MEMORY_CACHED && (a->owned || a->user)) return (char *)P2V(a->phys[index]) + off;
    char *va = nv_vmap(&a->phys[index], 0, n, a->user ? NV_MEMORY_CACHED : a->cache);
    if (!va) return NULL;
    *out = va;
    return va + off;
}
void nv_free_kernel_mapping(nv_state_t *nv, void *priv, void *va, void *mapped)
{
    (void)nv; (void)priv; (void)va;
    if (mapped) nv_vunmap(mapped);
}
NV_STATUS nv_alloc_user_mapping(nv_state_t *nv, void *priv, NvU64 index, NvU32 off, NvU64 size, NvU32 prot,
                                NvU64 *addr, void **out)
{
    (void)nv; (void)size; (void)prot; (void)out;
    NvAlloc *a = priv;
    if (index >= a->n) return NV_ERR_INVALID_ARGUMENT;
    *addr = a->phys[index] + off;
    return NV_OK;
}
void nv_free_user_mapping(nv_state_t *nv, void *priv, NvU64 addr, void *p) { (void)nv; (void)priv; (void)addr; (void)p; }

/* ---- a program's own pages, lent to the card ---------------------------- */

/* Each page brought in, made the program's alone when the card is to
   write it, and held by a reference of ours: munmap(), swap and exit leave
   the frame alone while it is held. */
NV_STATUS os_lock_user_pages(void *address, NvU64 n, void **out, NvU32 flags)
{
    Process *p = sched_current() ? sched_current()->proc : NULL;
    const uint64_t at = (uint64_t)address & ~0xFFFull;
    const bool write = flags & 1;                     /* _LOCK_USER_PAGES_FLAGS_WRITE 0:0 */
    void *mem;
    if (!p || !p->pid || nv_atomic() || !n) return NV_ERR_NOT_SUPPORTED;
    if (at >= os_get_max_user_va() || n > (os_get_max_user_va() - at) >> 12) return NV_ERR_INVALID_ADDRESS;
    if (os_alloc_mem(&mem, n * 8) != NV_OK) return NV_ERR_NO_MEMORY;
    uint64_t *pg = mem, i = 0;
    for (; i < n; i++) {
        const uint64_t va = at + (i << 12);
        bool ok = false;
        for (int tries = 0; tries < 8 && !ok; tries++) {
            kmutex_lock(p->mm);
            uint64_t e = vmm_get_pte(p->pml4, va);
            if ((e & PAGE_PRESENT) && (e & PAGE_USER) && write && (e & PAGE_COW)) {
                if (!vmm_resolve_cow_page(p->pml4, va)) { kmutex_unlock(p->mm); break; }
                e = vmm_get_pte(p->pml4, va);
            }
            if ((e & PAGE_PRESENT) && (e & PAGE_USER) && (!write || (e & PAGE_WRITE))) {
                /* (only frames that count their owners: device memory has none) */
                if (!pmm_page_refcount((void *)(e & PAGE_ADDR_MASK))) { kmutex_unlock(p->mm); break; }
                pg[i] = e & PAGE_ADDR_MASK;
                pmm_page_incref((void *)pg[i]);
                ok = true;
            }
            kmutex_unlock(p->mm);
            if (!ok && !vma_fault_in(p, va, write ? VMA_PROT_WRITE : VMA_PROT_READ)) break;
        }
        if (!ok) break;
    }
    if (i < n) {
        while (i) pmm_free_page((void *)pg[--i]);
        os_free_mem(pg);
        return NV_ERR_INVALID_ADDRESS;
    }
    *out = pg;
    return NV_OK;
}
NV_STATUS os_unlock_user_pages(NvU64 n, void *array, NvU32 flags)
{
    (void)flags;
    uint64_t *pg = array;
    if (!pg) return NV_OK;
    for (uint64_t i = 0; i < n; i++) if (pg[i]) pmm_free_page((void *)pg[i]);
    os_free_mem(pg);
    return NV_OK;
}
NV_STATUS nv_register_user_pages(nv_state_t *nv, NvU64 n, NvU64 *phys, void *import, void **priv, NvBool unencrypted)
{
    (void)nv; (void)unencrypted;
    uint64_t *pg = *priv;
    NvAlloc *a = alloc_new(n, NV_MEMORY_CACHED);      /* (the program's mapping is) */
    if (!a) return NV_ERR_NO_MEMORY;
    a->user = true;
    a->user_pages = pg;
    a->import_priv = import;
    for (uint64_t i = 0; i < n; i++) a->phys[i] = phys[i] = pg[i];
    *priv = a;
    return NV_OK;
}
void nv_unregister_user_pages(nv_state_t *nv, NvU64 n, void **import, void **priv)
{
    (void)nv; (void)n;
    NvAlloc *a = *priv;
    *priv = a->user_pages;
    if (import) *import = a->import_priv;
    alloc_put(a);
}
/* device memory a program has mapped, given to a card by its address there:
   between two cards only */
NV_STATUS os_lookup_user_io_memory(void *address, NvU64 n, NvU64 **out)
{
    (void)address; (void)n; (void)out;
    return NV_ERR_INVALID_ADDRESS;
}

NV_STATUS os_alloc_pages_node(NvS32 node, NvU32 size, NvU32 flags, NvU64 *out)
{
    (void)node; (void)flags;
    *out = run_alloc(NV_PAGES((uint64_t)size));
    return *out ? NV_OK : NV_ERR_NO_MEMORY;
}
NV_STATUS os_get_page(NvU64 a) { pmm_page_incref((void *)(a & ~0xFFFull)); return NV_OK; }
NV_STATUS os_put_page(NvU64 a) { pmm_free_page((void *)(a & ~0xFFFull)); return NV_OK; }
NvU32 os_get_page_refcount(NvU64 a) { return pmm_page_refcount((void *)(a & ~0xFFFull)); }
NvU32 os_count_tail_pages(NvU64 a) { (void)a; return 1; }

/* ---- DMA: the bus's addresses are the physical ones --------------------- */

NvBool nv_requires_dma_remap(nv_state_t *nv) { (void)nv; return NV_FALSE; }
void nv_set_dma_address_size(nv_state_t *nv, NvU32 bits)
{
    NvU64 mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    nv->dma_mask = mask;
    nv_gpu(nv)->dma.addressable_range.limit = mask;
}
NV_STATUS nv_dma_map_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, NvBool contig, NvBool ro, void **priv)
{
    (void)d; (void)ro;
    NvAlloc *a = *priv;
    if (a) for (uint64_t i = 0; i < (contig ? 1 : n) && i < a->n; i++) va[i] = a->phys[i];
    *priv = NULL;
    return NV_OK;
}
NV_STATUS nv_dma_unmap_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, void **priv)
{
    (void)d; (void)n; (void)va;
    if (priv) *priv = NULL;
    return NV_OK;
}
NV_STATUS nv_dma_map_mmio(nv_dma_device_t *d, NvU64 n, NvU64 *va) { (void)d; (void)n; (void)va; return NV_OK; }
void nv_dma_unmap_mmio(nv_dma_device_t *d, NvU64 n, NvU64 va) { (void)d; (void)n; (void)va; }
void nv_dma_cache_invalidate(nv_dma_device_t *d, void *p) { (void)d; (void)p; }
NvBool nv_dma_is_map_resource_usable(nv_dma_device_t *d) { (void)d; return NV_FALSE; }
void nv_flush_coherent_cpu_cache_range(nv_state_t *nv, NvU64 va, NvU64 size) { (void)nv; (void)va; (void)size; }
