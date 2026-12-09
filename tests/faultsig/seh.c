/* WynlandOS - a Windows program's own exceptions under Wine (test-wyn 54):
 * an access violation, a breakpoint, a divide error, each caught by a
 * vectored handler that steps over the instruction; then a write to a
 * PAGE_GUARD page (STATUS_GUARD_PAGE_VIOLATION once, then the write lands).
 * Build: x86_64-w64-mingw32-gcc -O1 -o seh.exe seh.c
 */
#include <windows.h>
#include <stdio.h>

static volatile DWORD seen[8];
static volatile int nseen;

static LONG CALLBACK veh(EXCEPTION_POINTERS *e) {
    DWORD c = e->ExceptionRecord->ExceptionCode;
    if (nseen < 8) seen[nseen++] = c;
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: e->ContextRecord->Rip += 3; return EXCEPTION_CONTINUE_EXECUTION;
    case EXCEPTION_BREAKPOINT:       e->ContextRecord->Rip += 1; return EXCEPTION_CONTINUE_EXECUTION;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: e->ContextRecord->Rip += 2; return EXCEPTION_CONTINUE_EXECUTION;
    case STATUS_GUARD_PAGE_VIOLATION: return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(void) {
    int fails = 0;
    AddVectoredExceptionHandler(1, veh);
    /* mov (%rax),%rax with rax = 0x10: 48 8b 00 */
    __asm__ volatile("mov $0x10, %%rax\n .byte 0x48, 0x8b, 0x00" ::: "rax", "memory");
    /* int3 (Windows: RIP reported at the int3 itself) */
    __asm__ volatile("int3");
    /* div %ecx with ecx = 0: f7 f1 */
    __asm__ volatile("xor %%ecx,%%ecx\n mov $1,%%eax\n xor %%edx,%%edx\n div %%ecx" ::: "eax", "ecx", "edx", "cc");
    char *g = VirtualAlloc(0, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD);
    g[0] = 5;
    g[1] = 6;   /* the guard went off with the first touch */
    DWORD want[4] = { EXCEPTION_ACCESS_VIOLATION, EXCEPTION_BREAKPOINT, EXCEPTION_INT_DIVIDE_BY_ZERO, STATUS_GUARD_PAGE_VIOLATION };
    const char *nm[4] = { "access violation", "breakpoint", "divide by zero", "guard page" };
    for (int i = 0; i < 4; i++) {
        int ok = i < nseen && seen[i] == want[i];
        printf("  %s %s (%08lx)\n", ok ? "ok  " : "FAIL", nm[i], i < nseen ? (unsigned long)seen[i] : 0ul);
        fails += !ok;
    }
    if (g[0] != 5 || g[1] != 6) { printf("  FAIL guard page write lost\n"); fails++; }
    /* a C++-style try: SEH unwinding through RtlUnwindEx via __try-less longjmp-free path */
    printf(fails ? "seh: %d FAILED\n" : "seh: all passed\n", fails);
    return fails;
}
