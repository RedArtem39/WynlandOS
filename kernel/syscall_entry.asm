global syscall_entry
extern syscall_dispatcher
extern signal_deliver_check
extern syscall_lock
extern bkl_release_mine
extern signal_take_iret
%include "fpu.inc"
%include "percpu.inc"

section .text
syscall_entry:
    ; 1. This core's data (GS), save user stack and switch to kernel stack
    swapgs
    mov [gs:CPU_USER_RSP], rsp
    mov rsp, [gs:CPU_KSTACK]

    ; ABI-alignment pad: 16 GPR pushes + 1 "push rsp" (7th arg) below is an
    ; ODD number of qword pushes, which leaves RSP at (16-aligned - 8) right
    ; before `call syscall_dispatcher` -- violating the SysV requirement that
    ; RSP be 16-aligned immediately before a CALL. This single extra qword
    ; restores that, so callees relying on ABI-guaranteed alignment (e.g.
    ; GCC-emitted `movaps` stack spills) don't fault. Popped back out below,
    ; symmetrically, before restoring user RIP/RFLAGS/RSP.
    sub rsp, 8

    ; 2. Push user state (RIP, RFLAGS, RSP) onto the kernel stack
    push qword [gs:CPU_USER_RSP]     ; User RSP
    push r11                         ; User RFLAGS
    push rcx                         ; User RIP
    
    ; Save all caller/callee-saved registers
    push rbp
    push rbx
    push rdi
    push rsi
    push rdx
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; 2b. Save the caller's x87/SSE state: kernel C code uses SSE registers
    ; too, and user code (glibc) relies on them surviving a syscall. RBX was
    ; saved above and is free here; RAX (the syscall number) is untouched.
    mov rbx, [gs:CPU_FX_USER]
    push rax
    push rdx
    FPU_SAVE rbx
    pop rdx
    pop rax

    ; 2c. The kernel lock (include/wynland/smp.h): other cores may be in
    ; the kernel -- for most syscalls (kernel/syscall.c syscall_lock()).
    ; The call clobbers the argument registers: back from the saved frame
    ; (r10 at +40, r9 +48, r8 +56, rdx +64, rsi +72, rdi +80).
    push rax                 ; also aligns the stack for the call
    mov rdi, rax
    call syscall_lock
    pop rax
    mov r10, [rsp + 40]
    mov r9,  [rsp + 48]
    mov r8,  [rsp + 56]
    mov rdx, [rsp + 64]
    mov rsi, [rsp + 72]
    mov rdi, [rsp + 80]

    ; 3. Setup arguments for syscall_dispatcher(num, a1, a2, a3, a4, a5)
    mov r9, r8         ; a5 (User R8 -> R9)
    mov r8, r10        ; a4 (User R10 -> R8)
    mov rcx, rdx       ; a3 (User RDX -> RCX)
    mov rdx, rsi       ; a2 (User RSI -> RDX)
    mov rsi, rdi       ; a1 (User RDI -> RSI)
    mov rdi, rax       ; num (User RAX -> RDI)
    
    push rsp           ; 7th argument: SyscallRegs* (on stack)
    call syscall_dispatcher
    add rsp, 8         ; Clean up 7th argument

    ; 3b. Phase 22b signal delivery point. Runs after the dispatcher, before
    ; the saved user context is popped back -- so it can patch that context
    ; in place and sysret lands straight in a signal handler. Only RDI/RBX/
    ; RAX/EFLAGS are touched here; every other register is dead anyway
    ; (popped back from the struct below). The syscall's result goes along
    ; as the 2nd argument: a delivered handler's frame keeps it, and
    ; rt_sigreturn hands it back in RAX to the interrupted code.
    mov rbx, rax              ; stash syscall return value
    mov rdi, rsp              ; SyscallRegs*
    mov rsi, rax              ; syscall result
    sub rsp, 8                ; ABI alignment (the dispatcher call has its
    call signal_deliver_check ; 7th-argument push for the same purpose)
    add rsp, 8               ; RAX: the result -- or the call's number, to make it again

    ; Interrupts off for the way out, whatever the handler left: below,
    ; `pop rsp` switches to the USER stack while still in ring 0, and an
    ; IRQ taken there pushes its frame onto that stack (no stack switch at
    ; CPL 0) -- corrupting live user data. sysret reloads RFLAGS from R11.
    cli

    ; 3b'. A whole context rt_sigreturn put back (a fault's: RCX and R11
    ; are live there, sysret would overwrite them): out by iretq below.
    ; R12 says which way (it is popped back from the frame either way);
    ; the RCX to leave with waits in the core's syscall scratch slot.
    mov rbx, rax
    sub rsp, 8
    call signal_take_iret    ; RAX: 1 = iretq, RDX: its RCX
    add rsp, 8
    mov r12, rax
    mov [gs:CPU_USER_RSP], rdx
    mov rax, rbx

    ; 3c. The kernel lock goes back (before the FPU state: C code may use
    ; SSE), then the user's x87/SSE state (possibly replaced by
    ; rt_sigreturn or reset by execve). RDI is restored from the stack below.
    mov rbx, rax
    sub rsp, 8
    call bkl_release_mine
    add rsp, 8
    mov rdi, [gs:CPU_FX_USER]
    FPU_RESTORE rdi
    mov rax, rbx

    test r12, r12
    jnz .iret_exit

    ; 4. Restore all registers
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdx
    pop rsi
    pop rdi
    pop rbx
    pop rbp

    ; Note: no compensating `add rsp,8` is needed for the alignment pad
    ; pushed above -- the kernel stack pointer is unconditionally
    ; re-initialized from the core's kstack on the next syscall entry
    ; (see top of this function), and `pop rsp` below immediately switches
    ; RSP back to the user stack anyway, so the pad qword is simply
    ; abandoned along with the rest of this frame.

    ; 5. Restore user execution context
    pop rcx                          ; Restore User RIP
    pop r11                          ; Restore User RFLAGS
    and r11, ~0x3000                 ; IOPL 0: user code gets no port I/O, cli or sti
    pop rsp                          ; Restore User RSP

    ; 6. Return to User Mode (Ring 3), with the user's GS base
    swapgs
    o64 sysret

    ; the whole-context way out: an iretq frame built under SyscallRegs,
    ; every register from it, RCX from the scratch slot
.iret_exit:
    mov rcx, rsp
    push qword 0x1B                  ; SS
    push qword [rcx + 15*8]          ; RSP
    mov r11, [rcx + 14*8]
    and r11, ~0x3000                 ; IOPL 0
    or r11, 0x200                    ; interrupts on
    push r11                         ; RFLAGS
    push qword 0x23                  ; CS
    push qword [rcx + 13*8]          ; RIP
    mov r15, [rcx + 0]
    mov r14, [rcx + 8]
    mov r13, [rcx + 16]
    mov r12, [rcx + 24]
    mov r11, [rcx + 32]
    mov r10, [rcx + 40]
    mov r9,  [rcx + 48]
    mov r8,  [rcx + 56]
    mov rdx, [rcx + 64]
    mov rsi, [rcx + 72]
    mov rdi, [rcx + 80]
    mov rbx, [rcx + 88]
    mov rbp, [rcx + 96]
    mov rcx, [gs:CPU_USER_RSP]
    swapgs
    iretq
