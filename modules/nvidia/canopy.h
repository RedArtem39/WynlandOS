/*
 * WynlandOS - nvidia.ko: NVIDIA's open driver on the Canopy kernel
 * ================================================================
 * NVIDIA publishes its driver's core (open-gpu-kernel-modules, MIT): the
 * resource manager, nv-kernel.o, and the display engine,
 * nv-modeset-kernel.o. Neither knows the system it runs on: what they need
 * of it they call by name (os_alloc_mem(), nv_alloc_pages(), ...). This
 * directory is those functions for Canopy, and the device files on top.
 * NVIDIA's part is linked as it is (tools/nvidia.sh fetches and builds it).
 *
 * It is a module (kernel/module.c): only a machine with such a card loads
 * it; the kernel itself does not change.
 *
 * Interrupts. Canopy runs system calls and kernel threads with interrupts
 * off; the core works for seconds at a time (starting the card's firmware),
 * so it is entered with them on: NV_CORE(). A thread is not taken off its
 * core in the kernel, only the interrupt handlers run in between. Whether
 * the core may sleep is therefore not told by the interrupt flag but
 * counted: nv_atomic(), a spinlock of the core's held or its interrupt
 * handler running on this CPU.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/spinlock.h>
#include <wynland/waitqueue.h>
#include <wynland/sched.h>
#include <wynland/smp.h>
#include <wynland/heap.h>

#include <nvtypes.h>
#include <nvstatus.h>
#include <stdarg.h>
#include <os-interface.h>
#include <nv.h>

extern void serial_write_string(const char *s);
extern uint64_t timer_get_ms(void);
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

/* os.c */
typedef struct { int depth; int isr; } NvCpu;
extern NvCpu g_nvcpu[MAX_CPUS];
bool nv_atomic(void);                                 /* may not sleep now */
int  nv_format(char *out, size_t cap, const char *fmt, va_list ap);
void nv_say(const char *fmt, ...);                    /* a line on the kernel log */
NORETURN void nv_halt(const char *what, const char *name);

/* the core's functions are called inside these */
static inline uint64_t nv_core_enter(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; sti" : "=r"(f) :: "memory", "cc");
    return f;
}
static inline void nv_core_leave(uint64_t *f)
{
    if (!(*f & 0x200)) __asm__ volatile("cli" ::: "memory");
}
#define NV_CORE() uint64_t _nvf __attribute__((cleanup(nv_core_leave), unused)) = nv_core_enter()

/* params.c */
uint32_t nv_param(const char *name);
int      nv_params_text(char *out, size_t cap);       /* /proc/driver/nvidia/params */

/* ---- mem.c ---- */

#define NV_PAGES(bytes) (((bytes) + 4095) >> 12)
/* n pages at one kernel address, by their physical addresses (phys) or
   from `start` on; cache: NV_MEMORY_* */
void *nv_vmap(const uint64_t *phys, uint64_t start, uint64_t n, uint32_t cache);
void  nv_vunmap(void *va);                            /* what nv_vmap() gave (any address in its first page) */
uint64_t nv_cache_bits(uint32_t cache);               /* its page-table bits */

/* memory of the core's: nv_alloc_pages() and the others that make one */
typedef struct NvAlloc {
    int32_t  refs;
    uint32_t n, cache;
    bool     owned, user;                             /* the frames are ours to free; pinned pages of a program */
    void    *user_pages, *import_priv;
    uint64_t phys[];
} NvAlloc;

/* ---- sched.c ---- */

struct os_work_queue {
    Spinlock lock; WaitQueue wq, idle;
    struct NvWork { struct NvWork *next; void (*fn)(void *); void *arg; } *head, **tail;
    uint32_t pending;
    bool     unloading;
};
struct os_work_queue *nv_queue_new(void);             /* with a thread of its own */
bool nv_queue(struct os_work_queue *q, void (*fn)(void *), void *arg);   /* from anywhere */
bool nv_thread(void (*fn)(void *), void *arg);        /* the kernel's, not the caller's process */
bool nv_sched_init(void);

/* ---- gpu.c ---- */

struct nv_dma_device { struct { NvU64 start, limit; } addressable_range; };

typedef struct NvGpu {
    nv_state_t nv;                                    /* first: the core's pointers are this */
    nv_dma_device_t dma;
    struct NvGpu *next;
    uint32_t minor;
    uint8_t  bus, slot, func;
    bool     ready;                                   /* rm_init_adapter() went well */
    volatile bool lost;
    /* interrupts */
    struct os_work_queue *bh;
    volatile bool bh_queued, bh2_queued;
    uint64_t irqs;
    /* the 1 s timer */
    volatile uint64_t rc_due;                         /* ns; 0 off */
    /* mappings of its memory in programs */
    void    *mmap_lock;
    bool     safe_to_mmap, revoked;
} NvGpu;
extern NvGpu *g_nvgpus, g_nvctl;
static inline NvGpu *nv_gpu(nv_state_t *nv) { return (NvGpu *)nv; }
int  nv_probe(void);                                  /* the cards; how many started */

/* ---- dev.c ---- */
bool nvkms_start(void);                               /* nvkms.c: the display engine */
bool nv_files(void);                                  /* the device files, once the cards are up */
