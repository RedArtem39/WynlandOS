/* WynlandOS - test-wyn 55: signals from CPU exceptions (what Wine is built on)
 *
 *  A  SIGSEGV from a read of an unmapped page: si_addr, TRAPNO 14, ERR;
 *     the handler steps over the instruction -- every register comes back,
 *     RCX and R11 too (a sysret would leave RIP/RFLAGS in them)
 *  B  SIGSEGV from a write to a read-only page: the handler mprotect()s it
 *     and returns -- the write runs again and lands (guard pages, stacks)
 *  C  SIGILL from ud2, D SIGTRAP from int3 (RIP after it), E SIGFPE from a
 *     division by zero
 *  F  int $0x80: -ENOSYS, no crash
 *  G  pthread_exit() from a signal handler in a thread: glibc unwinds
 *     through the signal frame (libgcc reads the ucontext at RSP) -- Wine
 *     ends threads this way
 *  H  a SIGSEGV with the handler blocked: the process dies of it (fork)
 *
 * Build: gcc -O1 -pthread -o faultsig faultsig.c   (glibc, dynamic: G needs libgcc_s)
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c, ...) do { if (c) printf("  ok   " __VA_ARGS__); else { printf("  FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static volatile int got_sig, got_code;
static volatile uint64_t got_addr, got_trap, got_err, got_rip;
static volatile int skip;          /* bytes to step over */
static char *ro_page;

static void handler(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = ucv;
    got_sig = sig; got_code = si->si_code; got_addr = (uint64_t)si->si_addr;
    got_trap = uc->uc_mcontext.gregs[REG_TRAPNO];
    got_err = uc->uc_mcontext.gregs[REG_ERR];
    got_rip = uc->uc_mcontext.gregs[REG_RIP];
    if (sig == SIGSEGV && ro_page && (char *)si->si_addr == ro_page) {
        mprotect(ro_page, 4096, PROT_READ | PROT_WRITE);   /* B: fix it, run again */
        return;
    }
    uc->uc_mcontext.gregs[REG_RIP] += skip;
}

/* A: a faulting read with every register set to a known value; after the
   handler returns (RIP + 3: "mov (%rax),%rax" is 48 8b 00), all of them
   must still hold it */
static int regs_survive(void) {
    uint64_t out[15];
    void *bad = (void *)0x10;
    skip = 3;
    __asm__ volatile(
        "push %%rbp\n"
        "push %%rbx\n"
        "push %%r12\n"
        "push %%r13\n"
        "push %%r14\n"
        "push %%r15\n"
        "push %[out]\n"
        "mov %[bad], %%rax\n"
        "mov $0x1111, %%rbx\n mov $0x2222, %%rcx\n mov $0x3333, %%rdx\n"
        "mov $0x4444, %%rsi\n mov $0x5555, %%rdi\n mov $0x6666, %%rbp\n"
        "mov $0x8888, %%r8\n  mov $0x9999, %%r9\n  mov $0xaaaa, %%r10\n"
        "mov $0xbbbb, %%r11\n mov $0xcccc, %%r12\n mov $0xdddd, %%r13\n"
        "mov $0xeeee, %%r14\n mov $0xffff, %%r15\n"
        ".byte 0x48, 0x8b, 0x00\n"              /* mov (%rax),%rax: faults */
        "xchg %%rax, (%%rsp)\n"                 /* rax <-> out pointer */
        "mov %%rbx, 8(%%rax)\n  mov %%rcx, 16(%%rax)\n mov %%rdx, 24(%%rax)\n"
        "mov %%rsi, 32(%%rax)\n mov %%rdi, 40(%%rax)\n mov %%rbp, 48(%%rax)\n"
        "mov %%r8, 56(%%rax)\n  mov %%r9, 64(%%rax)\n  mov %%r10, 72(%%rax)\n"
        "mov %%r11, 80(%%rax)\n mov %%r12, 88(%%rax)\n mov %%r13, 96(%%rax)\n"
        "mov %%r14, 104(%%rax)\n mov %%r15, 112(%%rax)\n"
        "pop %%rbx\n mov %%rbx, (%%rax)\n"      /* the faulting load's rax */
        "pop %%r15\n pop %%r14\n pop %%r13\n pop %%r12\n pop %%rbx\n pop %%rbp\n"
        :: [out] "r"(out), [bad] "r"(bad)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
    const uint64_t want[15] = { 0x10, 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666,
                                0x8888, 0x9999, 0xaaaa, 0xbbbb, 0xcccc, 0xdddd, 0xeeee, 0xffff };
    const char *nm[15] = { "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9",
                           "r10", "r11", "r12", "r13", "r14", "r15" };
    int bad_n = 0;
    for (int i = 0; i < 15; i++)
        if (out[i] != want[i]) { printf("       %s = %#lx, want %#lx\n", nm[i], (unsigned long)out[i], (unsigned long)want[i]); bad_n++; }
    return bad_n;
}

static void *thr(void *a) {
    (void)a;
    raise(SIGUSR1);                   /* its handler ends this thread */
    return (void *)1;                 /* never */
}
static void usr1(int s) { (void)s; pthread_exit((void *)42); }

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGILL, &sa, 0);
    sigaction(SIGTRAP, &sa, 0); sigaction(SIGFPE, &sa, 0);

    printf("A  SIGSEGV on a read, registers kept\n");
    int nbad = regs_survive();
    CHECK(got_sig == SIGSEGV, "signal %d", got_sig);
    CHECK(got_addr == 0x10, "si_addr %#lx", (unsigned long)got_addr);
    CHECK(got_code == 1, "si_code %d (SEGV_MAPERR)", got_code);
    CHECK(got_trap == 14, "TRAPNO %lu", (unsigned long)got_trap);
    CHECK((got_err & 2) == 0 && (got_err & 4), "ERR %#lx (read, user)", (unsigned long)got_err);
    CHECK(nbad == 0, "all 15 registers back after the handler");

    printf("B  write to a read-only page, fixed in the handler\n");
    ro_page = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    got_sig = 0;
    *(volatile char *)ro_page = 7;
    CHECK(got_sig == SIGSEGV && got_code == 2, "signal %d, si_code %d (SEGV_ACCERR)", got_sig, got_code);
    CHECK(got_err & 2, "ERR %#lx says write", (unsigned long)got_err);
    CHECK(ro_page[0] == 7, "the write ran again and landed");
    ro_page = 0;

    printf("C  ud2\n");
    got_sig = 0; skip = 2;
    __asm__ volatile("ud2");
    CHECK(got_sig == SIGILL && got_trap == 6, "signal %d, TRAPNO %lu", got_sig, (unsigned long)got_trap);

    printf("D  int3\n");
    got_sig = 0; skip = 0;
    uint64_t here;
    __asm__ volatile("lea 1f(%%rip), %0\n int3\n 1:" : "=r"(here));
    CHECK(got_sig == SIGTRAP && got_trap == 3, "signal %d, TRAPNO %lu", got_sig, (unsigned long)got_trap);
    CHECK(got_rip == here, "RIP right after the int3");

    printf("E  division by zero\n");
    got_sig = 0; skip = 2;       /* div %ecx: f7 f1 */
    __asm__ volatile("xor %%ecx, %%ecx\n mov $1, %%eax\n xor %%edx, %%edx\n div %%ecx" ::: "eax", "ecx", "edx", "cc");
    CHECK(got_sig == SIGFPE && got_trap == 0, "signal %d, TRAPNO %lu", got_sig, (unsigned long)got_trap);

    printf("F  int $0x80\n");
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "0"(243L) : "memory");
    CHECK(r < 0, "result %ld (an error, no crash)", r);

    printf("G  pthread_exit from a signal handler\n");
    signal(SIGUSR1, usr1);
    pthread_t th; void *ret = 0;
    pthread_create(&th, 0, thr, 0);
    pthread_join(th, &ret);
    CHECK(ret == (void *)42, "thread ended with %ld", (long)ret);

    printf("H  a fault with its signal blocked kills\n");
    pid_t p = fork();
    if (p == 0) {
        sigset_t m; sigemptyset(&m); sigaddset(&m, SIGSEGV);
        sigprocmask(SIG_BLOCK, &m, 0);
        *(volatile int *)0x10 = 1;
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "child status %#x", st);

    printf(fails ? "faultsig: %d FAILED\n" : "faultsig: all passed\n", fails);
    return fails != 0;
}
