/* The core is built for a kernel that patches its indirect calls and
   returns (retpolines): here plain jumps. */
.text
.irp r, rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15
.globl __x86_indirect_thunk_\r
__x86_indirect_thunk_\r:
    jmp *%\r
.endr
.globl __x86_return_thunk
__x86_return_thunk:
    ret
.section .note.GNU-stack,"",@progbits
