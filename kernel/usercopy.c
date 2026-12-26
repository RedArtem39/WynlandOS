/*
 * WynlandOS - Safe user-memory access helpers
 * ============================================================
 * See include/wynland/usercopy.h for the rationale. Every function
 * here operates on the CURRENT process's page tables (CR3 doesn't
 * change across a syscall -- kernel/syscall.c already relies on that
 * fact via vmm_get_current_pml4()), so none of them take a pml4
 * argument except user_range_valid() itself, which a caller validating
 * a non-current address space (there are none today) could still use
 * directly.
 */
#include <wynland/usercopy.h>
#include <wynland/vmm.h>
#include <wynland/pmm.h>
#include <wynland/sched.h>
#include <wynland/lockdep.h>
#include <wynland/process.h>
#include <wynland/vma.h>
#include <wynland/smp.h>

extern void *memcpy(void *dest, const void *src, size_t n);
extern int uaccess_copy(void *dst, const void *src, uint64_t len);   /* kernel/uaccess.asm */

/* Highest exclusive address this kernel ever treats as a legitimate
   user address: bit 47 and above must be zero (the canonical lower
   half; the kernel lives in the upper one, include/wynland/memlayout.h).
   The PAGE_USER check below rejects anything else not the process's. */
#define USER_ADDR_LIMIT 0x0000800000000000ULL

/* A copy may fault, and the fault take the process's memory and sleep:
   said for every copy, not only for the few that do fault */
static inline int ucopy(void *dst, const void *src, uint64_t len)
{
    if (__builtin_expect(g_lockdep, 0)) {
        lockdep_sleep(NULL);
        lockdep_enter("memory");
        lockdep_leave("memory");
    }
    return uaccess_copy(dst, src, len);
}

static inline bool user_span_ok(uint64_t addr, uint64_t len)
{
    uint64_t end = addr + len;
    return end >= addr && end <= USER_ADDR_LIMIT;
}

static bool span_mapped(PageTable *pml4, uint64_t addr, uint64_t len, uint32_t required_access)
{
    if (len == 0) return true;
    uint64_t end = addr + len; /* exclusive */
    if (end < addr) return false;              /* addr+len overflow */
    if (end > USER_ADDR_LIMIT) return false;    /* non-canonical / kernel-half */

    uint64_t start_page = addr & ~(PAGE_SIZE - 1);
    uint64_t end_page = (end - 1) & ~(PAGE_SIZE - 1);

    for (uint64_t page = start_page; ; page += PAGE_SIZE) {
        uint64_t flags = vmm_get_page_flags(pml4, page);
        /* a lazy page nobody touched yet: give it its frame now (a read()
           into a fresh malloc'ed buffer must not fail with EFAULT). (Again:
           short of memory it may be in the swap before it is looked at.) */
        for (int tries = 0; !(flags & PAGE_PRESENT) && tries < 1000; tries++) {
            Thread *t = sched_current();
            uint32_t acc = (required_access & UACCESS_WRITE) ? VMA_PROT_WRITE : VMA_PROT_READ;
            if (pml4 != vmm_get_current_pml4() || !t || !t->proc || !vma_fault_in(t->proc, page, acc)) return false;
            flags = vmm_get_page_flags(pml4, page);
        }
        if (!(flags & PAGE_PRESENT) || !(flags & PAGE_USER)) return false;
        if ((required_access & UACCESS_WRITE) && !(flags & PAGE_WRITE) && !(flags & PAGE_COW)) {
            return false; /* read-only page (e.g. mprotect(PROT_READ), .text) */
        }
        if (page == end_page) break;
    }
    return true;
}

/* The old way: the memory is checked, then used as it is, in the big lock.
   The thread is counted at its address space until its system call ends,
   and munmap() and the like take the big lock when anybody is. */
#define MM_PROC(m) ((Process *)((uint8_t *)(m) - __builtin_offsetof(Process, mm_own)))

void user_raw_end(Thread *t)
{
    Process *p = t->raw_mm;
    if (!p) return;
    t->raw_mm = NULL;
    __atomic_sub_fetch(&p->mm_raw, 1, __ATOMIC_ACQ_REL);
}

bool user_raw_any(const KMutex *mm)
{
    return __atomic_load_n(&MM_PROC(mm)->mm_raw, __ATOMIC_ACQUIRE) != 0;
}

bool user_range_valid(PageTable *pml4, uint64_t addr, uint64_t len, uint32_t required_access)
{
    if (len == 0) return true;
    bkl_lock();
    Thread *t = sched_current();
    if (!t || !t->proc) return span_mapped(pml4, addr, len, required_access);
    /* the address space's lock over all of it: waiting for it, or for a page,
       lets the big lock go, and an unmapping came in between two pages.
       After it the big lock alone keeps them out. */
    KMutex *mm = t->proc->mm;
    kmutex_lock(mm);
    if (t->raw_mm != MM_PROC(mm)) {
        user_raw_end(t);
        t->raw_mm = MM_PROC(mm);
        __atomic_add_fetch(&t->raw_mm->mm_raw, 1, __ATOMIC_ACQ_REL);
    }
    bool ok = span_mapped(pml4, addr, len, required_access);
    kmutex_unlock(mm);
    return ok;
}

bool user_probe_write(uint64_t addr, uint64_t len)
{
    return span_mapped(vmm_get_current_pml4(), addr, len, UACCESS_WRITE);
}

bool user_probe_read(uint64_t addr, uint64_t len)
{
    return span_mapped(vmm_get_current_pml4(), addr, len, UACCESS_READ);
}

bool user_check_read(uint64_t addr, uint64_t len)
{
    return user_range_valid(vmm_get_current_pml4(), addr, len, UACCESS_READ);
}

bool user_prepare_write(uint64_t addr, uint64_t len)
{
    if (len == 0) return true;
    PageTable *pml4 = vmm_get_current_pml4();
    KMutex *mm = sched_current()->proc->mm;
    bkl_lock();
    kmutex_lock(mm);                           /* (one step with the check: see above) */
    bool ok = user_range_valid(pml4, addr, len, UACCESS_WRITE);
    uint64_t start_page = addr & ~(PAGE_SIZE - 1);
    uint64_t end_page = (addr + len - 1) & ~(PAGE_SIZE - 1);
    for (uint64_t page = start_page; ok; page += PAGE_SIZE) {
        ok = vmm_resolve_cow_page(pml4, page);
        if (page == end_page) break;
    }
    kmutex_unlock(mm);
    return ok;
}

/* Every copy goes through uaccess_copy() (kernel/uaccess.asm): a fault on
   it is resolved by the fault handler (demand paging, copy on write) or
   becomes -EFAULT. A check of the page tables first and a plain memcpy
   after is not enough even in the big lock: the check may bring in a file
   page, sleep on the filesystem's mutex and give the lock back -- another
   thread of the process then unmaps what was checked, and the memcpy was
   a kernel crash. */
int copy_from_user(void *kdst, const void *usrc, uint64_t len)
{
    if (!user_span_ok((uint64_t)(uintptr_t)usrc, len)) return -14;
    return len ? ucopy(kdst, usrc, len) : 0;
}

int copy_to_user(void *udst, const void *ksrc, uint64_t len)
{
    /* a write into a page still COW-shared after fork() gets its private
       copy in the fault handler (CR0.WP: kernel writes fault too) */
    if (!user_span_ok((uint64_t)(uintptr_t)udst, len)) return -14;
    return len ? ucopy(udst, ksrc, len) : 0;
}

int copy_out_any(void *dst, const void *ksrc, uint64_t len)
{
    if ((uint64_t)(uintptr_t)dst < USER_ADDR_LIMIT) return copy_to_user(dst, ksrc, len);
    if (len) memcpy(dst, ksrc, len);
    return 0;
}

int copy_in_any(void *kdst, const void *src, uint64_t len)
{
    if ((uint64_t)(uintptr_t)src < USER_ADDR_LIMIT) return copy_from_user(kdst, src, len);
    if (len) memcpy(kdst, src, len);
    return 0;
}

int64_t strncpy_from_user(char *dst, const void *usrc, uint64_t maxlen)
{
    if (maxlen == 0) return -22; /* -EINVAL */
    /* a page's piece at a time, through the faulting copy: a byte past
       the string's end in the same page is readable whenever the string is */
    uint64_t src = (uint64_t)(uintptr_t)usrc, i = 0;
    while (i < maxlen - 1) {
        uint64_t n = PAGE_SIZE - ((src + i) & (PAGE_SIZE - 1));
        if (n > maxlen - 1 - i) n = maxlen - 1 - i;
        if (!user_span_ok(src + i, n) || ucopy(dst + i, (const void *)(uintptr_t)(src + i), n) != 0) {
            dst[i] = '\0';
            return -14; /* -EFAULT */
        }
        for (uint64_t k = 0; k < n; k++)
            if (dst[i + k] == '\0') return (int64_t)(i + k);
        i += n;
    }
    /* maxlen - 1 bytes: all of it, when the end is the next one */
    char end;
    dst[maxlen - 1] = '\0';
    if (copy_from_user(&end, (const void *)(uintptr_t)(src + i), 1) != 0) return -14;
    return end ? -36 /* -ENAMETOOLONG */ : (int64_t)i;
}
