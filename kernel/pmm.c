/*
 * WynlandOS - Physical Memory Manager (PMM) Implementation
 */

#include <wynland/spinlock.h>
#include <wynland/pmm.h>
#include <wynland/boot_info.h>
#include <wynland/memlayout.h>

extern uint8_t __kernel_end[];
extern void serial_write_string(const char *str);

static uint8_t  *bitmap = NULL;
static uint16_t *refcount = NULL;  /* per page frame; 0 = untracked/exclusive owner path via bitmap alone.
                                     16 bits: a page-cache frame (libc's code) is mapped into every
                                     process -- one byte wrapped at 256 sharers and freed a live frame */
static uint64_t total_pages = 0;
static uint64_t free_pages = 0;
static uint64_t total_mem_size = 0;
static uint64_t total_usable_memory = 0;

/* Helpers for bitmap operations */
static inline void bitmap_set(uint64_t page_index)
{
    bitmap[page_index / 8] |= (1 << (page_index % 8));
}

static inline void bitmap_clear(uint64_t page_index)
{
    bitmap[page_index / 8] &= ~(1 << (page_index % 8));
}

static inline bool bitmap_test(uint64_t page_index)
{
    return (bitmap[page_index / 8] & (1 << (page_index % 8))) != 0;
}

void pmm_init(BootInfo *boot_info)
{
    MemoryRegion *regions = (MemoryRegion *)(uintptr_t)boot_info->mmap_addr;
    uint32_t region_count = boot_info->mmap_entries;

    /* 1. Find the highest physical memory address to size our bitmap and sum usable memory */
    uint64_t highest_address = 0;
    total_usable_memory = 0;
    for (uint32_t i = 0; i < region_count; i++) {
        uint64_t limit = regions[i].base + regions[i].size;
        if (limit > highest_address) {
            highest_address = limit;
        }
        if (regions[i].type == MEMORY_USABLE) {
            total_usable_memory += regions[i].size;
        }
    }

    total_mem_size = highest_address;
    total_pages = highest_address / PAGE_SIZE;
    uint64_t bitmap_size = (total_pages + 7) / 8;

    /* 2. Find a free memory region large enough to store the bitmap */
    uint64_t bitmap_phys_addr = 0;
    for (uint32_t i = 0; i < region_count; i++) {
        if (regions[i].type == MEMORY_USABLE && regions[i].size >= bitmap_size + 2 * total_pages + 2 * PAGE_SIZE) {
            /* Keep it aligned above the kernel region to be safe, and in the
               first 64 GB: the loader's tables map no more (boot/boot.c) */
            if (regions[i].base >= 0x100000 && regions[i].base + regions[i].size <= (64ULL << 30)) {
                bitmap_phys_addr = regions[i].base;
                break;
            }
        }
    }

    /* Fallback if no safe high memory is found, try any usable region */
    if (bitmap_phys_addr == 0) {
        for (uint32_t i = 0; i < region_count; i++) {
            if (regions[i].type == MEMORY_USABLE && regions[i].size >= bitmap_size + 2 * total_pages + 2 * PAGE_SIZE) {
                bitmap_phys_addr = regions[i].base;
                break;
            }
        }
    }

    bitmap = (uint8_t *)P2V(bitmap_phys_addr);

    /* 3. Mark the entire memory space as used/reserved by default (bits = 1) */
    memset(bitmap, 0xFF, bitmap_size);
    free_pages = 0;

    /* 4. Mark all MEMORY_USABLE regions as free (bits = 0) */
    for (uint32_t i = 0; i < region_count; i++) {
        if (regions[i].type == MEMORY_USABLE) {
            uint64_t start_page = regions[i].base / PAGE_SIZE;
            uint64_t page_count = regions[i].size / PAGE_SIZE;

            for (uint64_t p = 0; p < page_count; p++) {
                uint64_t idx = start_page + p;
                if (idx < total_pages) {
                    bitmap_clear(idx);
                    free_pages++;
                }
            }
        }
    }

    /* 5. Manually reserve the first 1MB of memory (contains BIOS/UEFI tables, stack, etc.) */
    uint64_t first_mb_pages = 0x100000 / PAGE_SIZE;
    for (uint64_t i = 0; i < first_mb_pages; i++) {
        if (i < total_pages) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                free_pages--;
            }
        }
    }

    /* 6. Manually reserve the kernel memory space [0x100000, __kernel_end] */
    uint64_t kernel_start_page = 0x100000 / PAGE_SIZE;
    uint64_t kernel_end_phys = ((uint64_t)__kernel_end - KERNEL_VMA + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t kernel_end_page = kernel_end_phys / PAGE_SIZE;

    for (uint64_t i = kernel_start_page; i < kernel_end_page; i++) {
        if (i < total_pages) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                free_pages--;
            }
        }
    }

    /* 7. Manually reserve the memory occupied by the PMM bitmap itself */
    uint64_t bitmap_start_page = bitmap_phys_addr / PAGE_SIZE;
    uint64_t bitmap_end_page = (bitmap_phys_addr + bitmap_size + PAGE_SIZE - 1) / PAGE_SIZE;

    for (uint64_t i = bitmap_start_page; i < bitmap_end_page; i++) {
        if (i < total_pages) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                free_pages--;
            }
        }
    }

    /* 8. Home the per-frame refcount table (one byte per page, used by
       fork()'s COW sharing -- see vmm_cow_clone_user_pages()) right after
       the bitmap in the same region -- both are tiny (KB-scale) compared to
       any usable region large enough to hold the bitmap in the first place,
       so this avoids a second region search and its edge cases entirely. */
    uint64_t refcount_size = total_pages * sizeof(uint16_t);
    uint64_t refcount_phys_addr = (bitmap_phys_addr + bitmap_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    refcount = (uint16_t *)P2V(refcount_phys_addr);
    memset(refcount, 0, refcount_size);

    uint64_t refcount_start_page = refcount_phys_addr / PAGE_SIZE;
    uint64_t refcount_end_page = (refcount_phys_addr + refcount_size + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint64_t i = refcount_start_page; i < refcount_end_page; i++) {
        if (i < total_pages) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                free_pages--;
            }
        }
    }
}

/* The frame number of a physical address. A kernel pointer here is a bug
   (pmm deals in physical addresses; P2V()/V2P() convert): said once, with
   the caller, and converted. */
static uint64_t frame_of(void *addr, void *caller)
{
    uint64_t a = (uint64_t)(uintptr_t)addr;
    if (a >= HHDM_BASE) {
        static int said;
        if (said++ < 8) {
            extern void uint_to_hex(uint64_t val, char *buf);
            char b[32];
            serial_write_string("PMM: BUG a kernel pointer, not a physical address: ");
            uint_to_hex(a, b); serial_write_string(b);
            serial_write_string(" from ");
            uint_to_hex((uint64_t)(uintptr_t)caller, b); serial_write_string(b);
            serial_write_string("\r\n");
        }
        a = V2P(addr);
    }
    return a / PAGE_SIZE;
}

/* Where the search for a free frame starts: the byte of the last frame
   handed out, moved back when a lower one is freed. Every allocation used
   to scan the bitmap from the start, a byte at a time, with interrupts
   off -- with a few GB in use that was ~50 us per page fault, and WebKit
   takes hundreds of thousands of them. */
static uint64_t g_alloc_hint;

/* The bitmap and the refcounts: callers run on several cores, some outside
   the big kernel lock (kernel/spinlock.h). Never held across anything that
   could fault or sleep. */
static Spinlock g_pmm_lock = SPINLOCK_INIT("pmm");

void *pmm_alloc_page(void)
{
    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);

    void *result = NULL;
    uint64_t bitmap_bytes = (total_pages + 7) / 8;
    uint64_t start = g_alloc_hint < bitmap_bytes ? g_alloc_hint : 0;
    for (uint64_t n = 0; n < bitmap_bytes; n++) {
        uint64_t i = start + n;
        if (i >= bitmap_bytes) i -= bitmap_bytes;
        /* eight full bytes at once */
        if ((i & 7) == 0 && i + 8 <= bitmap_bytes && n + 8 <= bitmap_bytes &&
            *(const uint64_t *)(const void *)(bitmap + i) == ~0ULL) {
            n += 7;
            continue;
        }
        if (bitmap[i] != 0xFF) { /* At least one free bit */
            for (int bit = 0; bit < 8; bit++) {
                uint64_t idx = i * 8 + bit;
                if (idx >= total_pages) {
                    break;
                }
                if (!bitmap_test(idx)) {
                    bitmap_set(idx);
                    free_pages--;
                    refcount[idx] = 1;
                    g_alloc_hint = i;
                    result = (void *)(idx * PAGE_SIZE);
                    goto cleanup;
                }
            }
        }
    }

cleanup:
    spin_unlock_irqrestore(&g_pmm_lock, rflags);
    /*
    if (result) {
        serial_write_string("PMM Alloc: ");
        char buf[32];
        extern void uint_to_hex(uint64_t val, char *buf);
        uint_to_hex((uint64_t)(uintptr_t)result, buf);
        serial_write_string(buf);
        serial_write_string("\r\n");
    }
    */
    return result;
}

void *pmm_alloc_contiguous(uint32_t count)
{
    if (count == 0) return NULL;

    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);

    void *result = NULL;
    /* A run of free frames, from where the last one was found (next fit),
       then from the start; a byte of eight used frames skipped at once.
       (Bit by bit from frame 0 it took 30+ ms with the lock and
       interrupts off: the stall watchdog caught it under the GPU's
       buffer allocations.) */
    static uint64_t hint;
    for (int pass = 0; pass < 2 && !result; pass++) {
        uint64_t from = pass ? 0 : hint, to = pass ? hint + count : total_pages;
        if (to > total_pages) to = total_pages;
        uint32_t run = 0;
        uint64_t start_idx = 0;
        for (uint64_t idx = from; idx < to; ) {
            if ((idx & 7) == 0 && idx + 8 <= to && bitmap[idx / 8] == 0xFF) { run = 0; idx += 8; continue; }
            if (!bitmap_test(idx)) {
                if (run == 0) start_idx = idx;
                if (++run == count) {
                    /* Found contiguous range! Mark all as allocated */
                    for (uint64_t j = start_idx; j < start_idx + count; j++) {
                        bitmap_set(j);
                        refcount[j] = 1;
                    }
                    free_pages -= count;
                    result = (void *)(start_idx * PAGE_SIZE);
                    hint = start_idx + count;
                    break;
                }
            } else {
                run = 0;
            }
            idx++;
        }
    }

    spin_unlock_irqrestore(&g_pmm_lock, rflags);
    return result;
}

void pmm_free_page(void *addr)
{
    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);

    uint64_t idx = frame_of(addr, __builtin_return_address(0));
    if (idx < total_pages) {
        if (bitmap_test(idx)) {
            if (refcount[idx] > 1) {
                /* Still shared (COW) -- drop this owner's reference, keep
                   the frame allocated for the remaining owner(s). */
                refcount[idx]--;
            } else {
                bitmap_clear(idx);
                refcount[idx] = 0;
                free_pages++;
                if (idx / 8 < g_alloc_hint) g_alloc_hint = idx / 8;
            }
        }
    }

    spin_unlock_irqrestore(&g_pmm_lock, rflags);
}

void pmm_page_incref(void *addr)
{
    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);

    uint64_t idx = frame_of(addr, __builtin_return_address(0));
    if (idx < total_pages && bitmap_test(idx)) {
        if (refcount[idx] == 0xFFFF) {
            /* saturated: never wrap (a wrap frees a frame still in use);
               callers check pmm_page_refcount() first and copy instead */
            extern void serial_write_string(const char *);
            serial_write_string("PMM: refcount saturated\r\n");
        } else {
            refcount[idx]++;
        }
    }

    spin_unlock_irqrestore(&g_pmm_lock, rflags);
}

/* a page table's worth of frames (physical addresses) at once: the lock
   taken once, not once a page -- fork() and exit go over whole programs */
void pmm_incref_many(const uint64_t *phys, uint32_t n)
{
    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t idx = phys[i] / PAGE_SIZE;
        if (idx < total_pages && bitmap_test(idx) && refcount[idx] != 0xFFFF) refcount[idx]++;
    }
    spin_unlock_irqrestore(&g_pmm_lock, rflags);
}

void pmm_free_many(const uint64_t *phys, uint32_t n)
{
    uint64_t rflags = spin_lock_irqsave(&g_pmm_lock);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t idx = phys[i] / PAGE_SIZE;
        if (idx >= total_pages || !bitmap_test(idx)) continue;
        if (refcount[idx] > 1) { refcount[idx]--; continue; }
        bitmap_clear(idx);
        refcount[idx] = 0;
        free_pages++;
        if (idx / 8 < g_alloc_hint) g_alloc_hint = idx / 8;
    }
    spin_unlock_irqrestore(&g_pmm_lock, rflags);
}

uint32_t pmm_page_refcount(void *addr)
{
    uint64_t idx = frame_of(addr, __builtin_return_address(0));
    if (idx < total_pages && bitmap_test(idx)) {
        return refcount[idx];
    }
    return 0;
}

/* a frame for a program's memory: none of the last 32 MB (a sixteenth of a
   small machine's RAM), which are the kernel's own -- a page table or a
   heap block it cannot have stops the machine, a program that waits a
   moment (kernel/vma.c, mem_wait()) does not */
void *pmm_alloc_user_page(void)
{
    uint64_t keep = total_usable_memory / 16 < (32ull << 20) ? total_usable_memory / 16 : 32ull << 20;
    if (free_pages * PAGE_SIZE < keep) return NULL;
    return pmm_alloc_page();
}

uint64_t pmm_get_total_memory(void)
{
    return total_usable_memory;
}

uint64_t pmm_get_free_memory(void)
{
    return free_pages * PAGE_SIZE;
}

uint64_t pmm_get_used_memory(void)
{
    return total_usable_memory - (free_pages * PAGE_SIZE);
}
