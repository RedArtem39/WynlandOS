/* WynlandOS - clonereg: what a child of clone/clone3 finds in its registers.
 *
 *   long clone_probe(long nr, long a1, long a2, long a3, long a4, long a5)
 *     nr 56 (clone: a1 flags, a2 stack, a3 parent_tid, a4 child_tid, a5 tls)
 *     or 435 (clone3: a1 struct clone_args *, a2 its size)
 *
 * Every general register and xmm0-15 is loaded with a known value, then the
 * syscall. The child's very first instructions store its registers -- as
 * the kernel gave them -- into g_child, then rflags and its fs base, then
 * copy it all to *g_shared (memory both sides see, a fork's too), mark it
 * done and exit (exit(2): the thread alone, for a thread). The parent stores
 * its own registers after the call the same way (into g_parent) and returns
 * the syscall's result.
 *
 * Linux: the child has the parent's registers as they were at the syscall,
 * except rax (0), rcx and r11 (the syscall instruction's), rsp (the new
 * stack, when one is given); xmm the same. */

    .set DUMP_SIZE, 8 * 18 + 256 + 8      /* r[16], rflags, fsbase, xmm[16], done */

    .bss
    .align 16
    .globl g_child, g_parent, g_shared, g_rsp_at_call
g_child:  .zero DUMP_SIZE
g_parent: .zero DUMP_SIZE
g_shared: .quad 0
g_rsp_at_call: .quad 0

    .section .rodata
    .align 16
    .globl g_xmm_pattern
g_xmm_pattern:                          /* xmm i, byte j: 0x10*i + j + 1 */
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp j, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .byte (0x10 * \i + \j + 1) & 0xff
    .endr
    .endr

    .text
    .globl clone_probe
    .type clone_probe, @function
clone_probe:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rdi, %rax                      /* the number */
    mov %rsi, %rdi                      /* a1 */
    mov %rdx, %rsi                      /* a2 */
    mov %rcx, %rdx                      /* a3 */
    mov %r8, %r10                       /* a4 */
    mov %r9, %r8                        /* a5 */
    movabs $0x1111111111111111, %rbx
    movabs $0x2222222222222222, %rbp
    movabs $0x3333333333333333, %r12
    movabs $0x4444444444444444, %r13
    movabs $0x5555555555555555, %r14
    movabs $0x6666666666666666, %r15
    movabs $0x7777777777777777, %r9
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu g_xmm_pattern + 16 * \i (%rip), %xmm\i
    .endr
    mov %rsp, g_rsp_at_call(%rip)
    syscall
    test %rax, %rax
    jnz .Lparent

    /* ---- the child: nothing touched before this */
    mov %rbx,  g_child + 0(%rip)
    mov %rbp,  g_child + 8(%rip)
    mov %r12,  g_child + 16(%rip)
    mov %r13,  g_child + 24(%rip)
    mov %r14,  g_child + 32(%rip)
    mov %r15,  g_child + 40(%rip)
    mov %rdi,  g_child + 48(%rip)
    mov %rsi,  g_child + 56(%rip)
    mov %rdx,  g_child + 64(%rip)
    mov %r10,  g_child + 72(%rip)
    mov %r8,   g_child + 80(%rip)
    mov %r9,   g_child + 88(%rip)
    mov %rsp,  g_child + 96(%rip)
    mov %rax,  g_child + 104(%rip)
    mov %rcx,  g_child + 112(%rip)
    mov %r11,  g_child + 120(%rip)
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu %xmm\i, g_child + 144 + 16 * \i (%rip)
    .endr
    pushfq                              /* (the child's stack: given, or the parent's copy) */
    pop %rax
    mov %rax, g_child + 128(%rip)
    mov $158, %eax                      /* arch_prctl(ARCH_GET_FS, &fsbase) */
    mov $0x1003, %edi
    lea g_child + 136(%rip), %rsi
    syscall
    mov g_shared(%rip), %rdi            /* all of it where the parent sees it */
    test %rdi, %rdi
    jz 1f
    lea g_child(%rip), %rsi
    mov $(DUMP_SIZE - 8), %ecx
    rep movsb
    movq $1, (%rdi)                     /* the "done" word, last */
1:  mov $60, %eax                       /* exit(0): the thread, or the process */
    xor %edi, %edi
    syscall
    ud2

.Lparent:
    mov %rbx,  g_parent + 0(%rip)
    mov %rbp,  g_parent + 8(%rip)
    mov %r12,  g_parent + 16(%rip)
    mov %r13,  g_parent + 24(%rip)
    mov %r14,  g_parent + 32(%rip)
    mov %r15,  g_parent + 40(%rip)
    mov %rdi,  g_parent + 48(%rip)
    mov %rsi,  g_parent + 56(%rip)
    mov %rdx,  g_parent + 64(%rip)
    mov %r10,  g_parent + 72(%rip)
    mov %r8,   g_parent + 80(%rip)
    mov %r9,   g_parent + 88(%rip)
    mov %rsp,  g_parent + 96(%rip)
    mov %rax,  g_parent + 104(%rip)
    mov %rcx,  g_parent + 112(%rip)
    mov %r11,  g_parent + 120(%rip)
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu %xmm\i, g_parent + 144 + 16 * \i (%rip)
    .endr
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
    .size clone_probe, .-clone_probe
    .section .note.GNU-stack, "", @progbits
