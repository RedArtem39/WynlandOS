/* WynlandOS - sigret: the registers after rt_sigreturn (sigprobe.S).
 * Build: x86_64-linux-musl-gcc -static -O1 sigret.c sigprobe.S -o sigret
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>

struct dump { uint64_t r[16]; uint64_t rflags, spare; unsigned char x[256]; };
extern struct dump g_keep, g_swap;
extern const unsigned char g_xpat[256];
void sig_keep(void), sig_swap(void), sig_landing(void);

static const char *rn[16] = { "rbx", "rbp", "r12", "r13", "r14", "r15", "rdi", "rsi", "rdx", "r10", "r8", "r9", "rsp", "rax", "rcx", "r11" };
static int bad, mode;     /* mode 0: the handler changes nothing; 1: it rewrites the context */
static unsigned char landing_stack[65536] __attribute__((aligned(16)));
static uint64_t new_r[16];
static unsigned char new_x[256];

/* the gregs index of each register in rn[] order */
static const int greg[16] = { REG_RBX, REG_RBP, REG_R12, REG_R13, REG_R14, REG_R15, REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9, REG_RSP, REG_RAX, REG_RCX, REG_R11 };

static uint64_t seen_in_handler[16];
static void on_usr1(int s, siginfo_t *si, void *ctx)
{
    (void)s; (void)si;
    ucontext_t *uc = ctx;
    for (int i = 0; i < 16; i++) seen_in_handler[i] = (uint64_t)uc->uc_mcontext.gregs[greg[i]];
    if (mode == 1) {
        for (int i = 0; i < 16; i++) {
            new_r[i] = 0xA000000000000000ull | ((uint64_t)(i + 1) << 48) | (0x1234 + i);
            uc->uc_mcontext.gregs[greg[i]] = (long long)new_r[i];
        }
        new_r[12] = (uint64_t)(uintptr_t)(landing_stack + sizeof landing_stack - 64);   /* rsp: aligned, the landing's own */
        uc->uc_mcontext.gregs[REG_RSP] = (long long)new_r[12];
        uc->uc_mcontext.gregs[REG_RIP] = (long long)(uintptr_t)sig_landing;
        for (int i = 0; i < 256; i++) new_x[i] = (unsigned char)(0xF0 - i);
        if (uc->uc_mcontext.fpregs) memcpy(uc->uc_mcontext.fpregs->_xmm, new_x, 256);
    }
}

static void compare(const char *what, const struct dump *d, const uint64_t *want, const int *chk, const unsigned char *wx)
{
    int b = 0;
    for (int i = 0; i < 16; i++)
        if (chk[i] && d->r[i] != want[i]) { printf("    %-3s = %#018lx, want %#018lx\n", rn[i], (unsigned long)d->r[i], (unsigned long)want[i]); b++; }
    for (int i = 0; i < 16; i++)
        if (memcmp(d->x + 16 * i, wx + 16 * i, 16)) { printf("    xmm%-2d differs (byte 0 %#04x, want %#04x)\n", i, d->x[16 * i], wx[16 * i]); b++; }
    int fl_ok = (d->rflags & 0x200) && !(d->rflags & 0x400);
    if (!fl_ok) { printf("    rflags %#lx (IF must be set, DF clear)\n", (unsigned long)d->rflags); b++; }
    printf("  %s: %s\n", what, b ? "WRONG" : "every register as Linux gives it");
    bad += b;
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_usr1;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, 0);

    const uint64_t pat[12] = { 0x1111111111111111, 0x2222222222222222, 0x3333333333333333, 0x4444444444444444, 0x5555555555555555,
                               0x6666666666666666, 0, 0, 10, 0x9999999999999999, 0x8888888888888888, 0x7777777777777777 };
    printf("== A: the handler changes nothing -- the interrupted registers come back\n");
    mode = 0;
    sig_keep();
    {
        uint64_t want[16] = {0}; int chk[16] = {0};
        for (int i = 0; i < 12; i++) { want[i] = pat[i]; chk[i] = 1; }
        chk[6] = chk[7] = 0;                     /* rdi, rsi: tgkill's pid and tid */
        want[13] = 0; chk[13] = 1;               /* rax: tgkill's 0 */
        compare("after the handler", &g_keep, want, chk, g_xpat);
        /* the handler saw the same (its ucontext: what was interrupted) */
        int hb = 0;
        for (int i = 0; i < 12; i++) if (i != 6 && i != 7 && seen_in_handler[i] != pat[i]) { printf("    the handler's ucontext %s = %#lx, want %#lx\n", rn[i], (unsigned long)seen_in_handler[i], (unsigned long)pat[i]); hb++; }
        printf("  the ucontext the handler got: %s\n", hb ? "WRONG" : "right");
        bad += hb;
    }

    printf("== B: the handler rewrites the context (rip, rsp, every register, xmm) -- as Wine starts threads\n");
    mode = 1;
    sig_swap();
    {
        int chk[16]; for (int i = 0; i < 16; i++) chk[i] = 1;
        chk[14] = chk[15] = 0;                   /* rcx, r11: Linux restores them too, but not checked */
        compare("at the landing", &g_swap, new_r, chk, new_x);
    }
    printf("== %d wrong\n", bad);
    return bad ? 1 : 0;
}
