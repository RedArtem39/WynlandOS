/* WynlandOS - sigret: the registers after a signal handler returns
 * (rt_sigreturn), against Linux's.
 *
 *   void sig_keep(void)   case A: every register and xmm0-15 loaded with a
 *                         known value, kill(getpid(), SIGUSR1) raw, then all
 *                         of them stored into g_keep -- the handler changed
 *                         nothing, so all must be as loaded (rax: kill's 0,
 *                         rcx/r11: the syscall instruction's)
 *   void sig_swap(void)   case B: the same signal, but the handler rewrites
 *                         the saved context -- every register, xmm, and
 *                         rip/rsp to sig_landing on a stack of its own. On
 *                         the way back the kernel must load exactly that:
 *                         sig_landing stores what it finds into g_swap,
 *                         then returns to sig_swap's caller.
 * Wine starts threads and switches contexts this way: a kernel that
 * returns with zeros (or the old values) breaks it there. */

    .set DUMP, 8 * 18 + 256              /* r[16] (rax..r15 below), rflags, spare, xmm[16] */

    .bss
    .align 16
    .globl g_keep, g_swap, g_saved_rsp
g_keep: .zero DUMP
g_swap: .zero DUMP
g_saved_rsp: .quad 0

    .section .rodata
    .align 16
    .globl g_xpat
g_xpat:                                  /* xmm i, byte j: 0x10*i + j + 1 */
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp j, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .byte (0x10 * \i + \j + 1) & 0xff
    .endr
    .endr

/* store every register into \d (order: rbx rbp r12 r13 r14 r15 rdi rsi rdx
   r10 r8 r9 rsp rax rcx r11), rflags, xmm0-15 */
    .macro STORE d
    mov %rbx, \d + 0(%rip)
    mov %rbp, \d + 8(%rip)
    mov %r12, \d + 16(%rip)
    mov %r13, \d + 24(%rip)
    mov %r14, \d + 32(%rip)
    mov %r15, \d + 40(%rip)
    mov %rdi, \d + 48(%rip)
    mov %rsi, \d + 56(%rip)
    mov %rdx, \d + 64(%rip)
    mov %r10, \d + 72(%rip)
    mov %r8,  \d + 80(%rip)
    mov %r9,  \d + 88(%rip)
    mov %rsp, \d + 96(%rip)
    mov %rax, \d + 104(%rip)
    mov %rcx, \d + 112(%rip)
    mov %r11, \d + 120(%rip)
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu %xmm\i, \d + 144 + 16 * \i (%rip)
    .endr
    pushfq
    pop %rax
    mov %rax, \d + 128(%rip)
    .endm

    .macro LOAD_PATTERNS
    movabs $0x1111111111111111, %rbx
    movabs $0x2222222222222222, %rbp
    movabs $0x3333333333333333, %r12
    movabs $0x4444444444444444, %r13
    movabs $0x5555555555555555, %r14
    movabs $0x6666666666666666, %r15
    movabs $0x7777777777777777, %r9
    movabs $0x8888888888888888, %r8
    movabs $0x9999999999999999, %r10
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu g_xpat + 16 * \i (%rip), %xmm\i
    .endr
    .endm

    .text
    .macro SAVE_CALLEE
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    .endm
    .macro RESTORE_CALLEE
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    .endm

/* raise SIGUSR1 at ourselves: rdi/rsi/rdx are kill's; tgkill keeps it on this thread */
    .macro RAISE
    mov $39, %eax                        /* getpid */
    syscall
    mov %rax, %rdi
    mov $186, %eax                       /* gettid */
    syscall
    mov %rax, %rsi
    mov $10, %edx                        /* SIGUSR1 */
    LOAD_PATTERNS
    mov $234, %eax                       /* tgkill(pid, tid, SIGUSR1) */
    syscall
    .endm

    .globl sig_keep
    .type sig_keep, @function
sig_keep:
    SAVE_CALLEE
    RAISE
    STORE g_keep
    RESTORE_CALLEE
    ret
    .size sig_keep, .-sig_keep

    .globl sig_swap
    .type sig_swap, @function
sig_swap:
    SAVE_CALLEE
    mov %rsp, g_saved_rsp(%rip)
    RAISE
    ud2                                  /* never: the handler sends us to sig_landing */
    .size sig_swap, .-sig_swap

    .globl sig_landing
    .type sig_landing, @function
sig_landing:
    STORE g_swap                         /* (its stack: the handler's choice -- pushfq is fine there) */
    mov g_saved_rsp(%rip), %rsp
    RESTORE_CALLEE
    ret
    .size sig_landing, .-sig_landing
    .section .note.GNU-stack, "", @progbits
