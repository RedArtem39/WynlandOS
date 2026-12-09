/* WynlandOS - sys32test: the raw syscall, every register exactly as given.
 *
 *   long raw6(long nr, long a1, long a2, long a3, long a4, long a5, long a6)
 *
 * No libc wrapper in between: a wrapper may narrow an int argument and
 * hide the garbage the test puts in a register's upper half. */
    .text
    .globl raw6
    .type raw6, @function
raw6:
    mov %rdi, %rax          /* the number */
    mov %rsi, %rdi          /* a1 */
    mov %rdx, %rsi          /* a2 */
    mov %rcx, %rdx          /* a3 */
    mov %r8, %r10           /* a4 (the kernel's fourth is r10, not rcx) */
    mov %r9, %r8            /* a5 */
    mov 8(%rsp), %r9        /* a6, from the stack */
    syscall
    ret
    .size raw6, .-raw6
    .section .note.GNU-stack, "", @progbits
