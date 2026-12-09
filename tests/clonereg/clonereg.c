/* WynlandOS - clonereg: the registers a clone/clone3 child starts with,
 * against Linux's (probe.S). Wine starts its threads on what the registers
 * hold; a kernel that zeroes or mixes one up breaks it there.
 * Build: x86_64-linux-musl-gcc -static -O1 clonereg.c probe.S -o clonereg
 */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct dump { uint64_t r[16]; uint64_t rflags, fsbase; unsigned char x[256]; uint64_t done; };
extern struct dump g_child, g_parent;
extern void *g_shared;
extern uint64_t g_rsp_at_call;
extern const unsigned char g_xmm_pattern[256];
long clone_probe(long nr, long a1, long a2, long a3, long a4, long a5);

static const char *rn[16] = { "rbx", "rbp", "r12", "r13", "r14", "r15", "rdi", "rsi", "rdx", "r10", "r8", "r9", "rsp", "rax", "rcx", "r11" };
static const uint64_t pat[6] = { 0x1111111111111111, 0x2222222222222222, 0x3333333333333333, 0x4444444444444444, 0x5555555555555555, 0x6666666666666666 };

struct clone_args { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };

static int bad_total;

/* what each register should hold: [i] = value, ok[i] = 0 when not checked */
static void check(const char *who, const uint64_t *r, const uint64_t *want, const int *chk, const unsigned char *x)
{
    int bad = 0;
    for (int i = 0; i < 16; i++) {
        if (!chk[i]) continue;
        if (r[i] != want[i]) { printf("    %s %-3s = %#018lx, want %#018lx\n", who, rn[i], (unsigned long)r[i], (unsigned long)want[i]); bad++; }
    }
    for (int i = 0; i < 16; i++)
        if (memcmp(x + 16 * i, g_xmm_pattern + 16 * i, 16)) {
            printf("    %s xmm%-2d differs (first byte %#04x, want %#04x)\n", who, i, x[16 * i], g_xmm_pattern[16 * i]); bad++;
        }
    if (!bad) printf("    %s: every register as Linux gives it\n", who);
    bad_total += bad;
}

static void run(const char *name, int nr, uint64_t flags, int with_stack, int is_thread)
{
    printf("== %s\n", name);
    struct dump *sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, sizeof *sh);
    g_shared = sh;
    static char stk[4][65536] __attribute__((aligned(16)));
    static int si;
    char *stack = with_stack ? stk[si++ & 3] + sizeof stk[0] : 0;
    static uint64_t tlsblock[64];
    uint64_t tls = is_thread ? (uint64_t)(uintptr_t)tlsblock : 0;
    long a1, a2, a3 = 0, a4 = 0, a5 = 0;
    struct clone_args ca;
    if (nr == 56) { a1 = (long)flags; a2 = (long)stack; a5 = (long)tls; }
    else {
        memset(&ca, 0, sizeof ca);
        ca.flags = flags & ~0xffull; ca.exit_signal = flags & 0xff;
        if (with_stack) { ca.stack = (uint64_t)(uintptr_t)(stack - sizeof stk[0]); ca.stack_size = sizeof stk[0]; }
        ca.tls = tls;
        a1 = (long)&ca; a2 = sizeof ca;
    }
    long r = clone_probe(nr, a1, a2, a3, a4, a5);
    struct dump parent = g_parent;            /* (before anything else runs) */
    if (r < 0) { printf("    the call failed: %ld\n", r); bad_total++; return; }
    /* the child: done within 3 s */
    for (int i = 0; i < 300 && !__atomic_load_n(&sh->done, __ATOMIC_ACQUIRE); i++) { struct timespec t = { 0, 10000000 }; nanosleep(&t, 0); }
    if (!is_thread) waitpid(r, 0, __WALL);
    if (!sh->done) { printf("    the child never got to its registers (hung or crashed)\n"); bad_total++; return; }

    uint64_t want[16] = {0}; int chk[16] = {0};
    for (int i = 0; i < 6; i++) { want[i] = pat[i]; chk[i] = 1; }
    want[6] = a1; want[7] = a2; want[8] = a3; want[9] = a4; want[10] = a5; want[11] = 0x7777777777777777;
    for (int i = 6; i < 12; i++) chk[i] = 1;
    /* the child's rsp: the new stack (clone: as given; clone3: stack + size) or the parent's */
    want[12] = with_stack ? (uint64_t)(uintptr_t)stack : g_rsp_at_call; chk[12] = 1;
    want[13] = 0; chk[13] = 1;
    check("child ", sh->r, want, chk, sh->x);
    printf("    child  rflags %#lx (IF %s, DF %s)%s\n", (unsigned long)sh->rflags, sh->rflags & 0x200 ? "set" : "CLEAR",
           sh->rflags & 0x400 ? "SET" : "clear", (sh->rflags & 0x200) && !(sh->rflags & 0x400) ? "" : "  <-- wrong");
    if (!(sh->rflags & 0x200) || (sh->rflags & 0x400)) bad_total++;
    if (is_thread) {
        printf("    child  fs base %#lx, want the tls %#lx%s\n", (unsigned long)sh->fsbase, (unsigned long)tls, sh->fsbase == tls ? "" : "  <-- wrong");
        if (sh->fsbase != tls) bad_total++;
    }
    uint64_t pw[16]; memcpy(pw, want, sizeof pw);
    pw[12] = g_rsp_at_call; pw[13] = (uint64_t)r;
    check("parent", parent.r, pw, chk, parent.x);
    munmap(sh, 4096);
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    const uint64_t thr = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS;
    run("clone, as fork (SIGCHLD, no stack)", 56, SIGCHLD, 0, 0);
    run("clone, as vfork (CLONE_VM|CLONE_VFORK, a stack)", 56, CLONE_VM | CLONE_VFORK | SIGCHLD, 1, 0);
    run("clone, a thread (CLONE_VM|THREAD|SETTLS..., a stack)", 56, thr, 1, 1);
    run("clone3, a thread (as glibc's pthread_create)", 435, thr, 1, 1);
    run("clone3, as fork", 435, SIGCHLD, 0, 0);
    printf("== %d wrong\n", bad_total);
    return bad_total ? 1 : 0;
}
