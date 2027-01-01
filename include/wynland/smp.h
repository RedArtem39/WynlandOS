/*
 * WynlandOS - Symmetric multiprocessing (several CPU cores)
 * =========================================================
 * Every core runs user code and kernel code on its own, at the same time as
 * the others. There is no lock around the kernel as a whole (there was one,
 * the "big kernel lock", until 2026-12-26): each piece of data has its own
 * -- a spinlock (include/wynland/spinlock.h), a mutex that sleeps
 * (kmutex.h), a reader/writer lock (krwlock.h).
 *
 * The order they are taken in, outermost first:
 *   the GPU drivers' mutexes, Process.mm, the swap's and the open files'
 *   positions, g_fs_lock, the inode, the allocator, the block cache, the
 *   disk; then the spinlocks: tasks_lock, siglock, the wait queues', the
 *   run queue's.
 * boot.cfg "lockdep=1" checks it as the system runs (kernel/lockdep.c).
 *
 * In the kernel a thread keeps its core until it sleeps or yields: the
 * clock switches threads only when it interrupts user code. System calls
 * and exceptions run with interrupts off, so a long one lets them in now
 * and then ("sti; nop; cli", no spinlock held).
 */
#pragma once

#include <wynland/types.h>
#include <wynland/boot_info.h>

#define MAX_CPUS 16

/* Interrupt vectors of the local APIC (above the PIC's 0x20..0x2F) */
#define VEC_LAPIC_TIMER  0x40   /* each AP's own 1 kHz clock: preemption */
#define VEC_IPI_WAKE     0x41   /* "a thread is ready": out of the idle hlt */
#define VEC_IPI_TLB      0x42   /* page tables changed: flush the TLB */
#define VEC_GPU          0x50   /* the Intel GPU's MSI (drivers/gpu/i915.c) */
#define VEC_MODULE       0x51   /* a loaded module's device (kernel/irq.c) */
void irq_module_handler(void (*fn)(void));
#define VEC_SPURIOUS     0xFF

struct Thread;

/* One per core, reached through GS (IA32_GS_BASE while in the kernel; the
   entry stubs swapgs on every user/kernel transition). The first fields
   are read by assembly at fixed offsets (CPU_* in kernel/percpu.inc). */
typedef struct Cpu {
    struct Cpu *self;            /* gs:0  -- this_cpu() */
    uint64_t user_rsp;           /* gs:8  -- syscall_entry's scratch */
    uint64_t kstack;             /* gs:16 -- kernel stack top of the running thread */
    uint8_t *fx_user;            /* gs:24 -- its user FPU image */
    uint32_t id;                 /* gs:32 -- index in g_cpus */
    uint32_t apic_id;
    struct Thread *current;      /* the thread running here */
    struct Thread *idle;         /* this core's idle thread (never runs elsewhere) */
    uint64_t cr3;                /* the page tables loaded here */
    /* tlb_shootdown()s asked of this core, and the last one it has flushed
       for. Numbers, not a flag: with two cores asking at once the flag one
       set between the flush and its clearing was lost */
    volatile uint32_t tlb_asked, tlb_done;
    volatile bool online;
    /* the clock found this core in the kernel: the thread is looked at again
       on its way back to user code (sched_resched()) */
    volatile bool resched;
    /* where its 1 kHz ticks went (kernel/irq.c tick_account; /proc/stat) */
    volatile uint64_t ticks_user, ticks_sys, ticks_idle;
    volatile bool polling;    /* idle, but awake and looking at the run queue (kernel/sched.c idle_loop()) */
    uint32_t poll_us;         /* how long it looks (0: not) */
    volatile bool kicked;     /* idle, and work was already given to it: the next one goes to another core */
} Cpu;

extern Cpu g_cpus[MAX_CPUS];
extern volatile uint32_t g_cpu_count;      /* cores online */

static inline Cpu *this_cpu(void)
{
    Cpu *c;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(c));
    return c;
}

/* GS base of this core (boot: before anything reads this_cpu()) */
void smp_set_gs(Cpu *c);

/* answer a pending TLB flush request (loops waiting with interrupts off) */
void smp_tlb_poll(void);

/* Bring up the other cores (ACPI MADT, INIT-SIPI-SIPI); each ends up in
   its own idle loop, picking threads like the boot core does. */
void smp_init(BootInfo *bi);

/* Page tables `pml4` changed (an entry that was present): every other
   core that has them loaded flushes its TLB before this returns. NULL:
   shared kernel mappings, every core. */
void tlb_shootdown(void *pml4);

/* A thread became ready: wake an idle core (hlt) to run it. */
void smp_kick_idle(uint32_t last);   /* last: 1 + the core the thread ran on, 0: none */
/* A core made to look around: its thread has a signal to take. */
void smp_kick_cpu(uint32_t cpu);

/* Local APIC end of interrupt / vectors 0x40+ (kernel/irq.c calls it) */
void lapic_eoi(void);
