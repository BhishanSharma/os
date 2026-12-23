; The system call entry points. Programs enter ring 3 through task_start_user
; (taskswitch.asm); while one runs, interrupts and system calls arrive on its
; kernel stack (TSS.rsp0, set by the scheduler; syscall_entry finds the same
; value in struct cpu_local, core/gdt.c, through GS: core/percpu.inc).
;
; Two ways in, one frame (struct exc_frame, core/exceptions.h): `syscall`
; (what userspace/include/os.h and the C library use) and `int 0x80` (programs
; built before; it still works). rax = number, arguments in rdi, rsi, rdx,
; r10, r8, r9; the result goes back in rax. `syscall` itself overwrites rcx
; (with the return address) and r11 (with rflags).
bits 64
%include "percpu.inc"

USER_SS equ 0x2B            ; GDT_USER_DATA | 3 (core/gdt.h)
USER_CS equ 0x33            ; GDT_USER_CODE | 3

; Frame offsets from rsp once every register is pushed.
F_R11    equ 32
F_RCX    equ 96
F_RIP    equ 136
F_CS     equ 144
F_RFLAGS equ 152
F_SS     equ 168

extern syscall_dispatch

%macro PUSH_REGS 0
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POP_REGS 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
%endmacro

%macro DISPATCH 0
    cld
    mov rdi, rsp            ; struct exc_frame*
    mov rbp, rsp
    and rsp, -16
    call syscall_dispatch   ; stores the result in frame->rax
    mov rsp, rbp
%endmacro

section .text

; int 0x80 (an interrupt gate: interrupts are off on entry).
global syscall_stub
syscall_stub:
    SWAPGS_IF_USER 8        ; GS = this core's data (core/percpu.inc)
    push qword 0            ; error code slot
    push qword 0x80         ; vector
    PUSH_REGS
    DISPATCH
    POP_REGS
    add rsp, 16
    SWAPGS_EXIT_IF_USER 8        ; the program's GS again
    iretq

; SYSCALL: the CPU switches neither stacks nor saves anything on one, so the
; first instructions build what the int 0x80 gate would have; SWAPGS reaches
; this core's struct cpu_local (core/gdt.c): the kernel stack, and a slot for
; the program's rsp. FMASK has cleared IF (and TF, DF, AC), so nothing
; interrupts the instructions that still run on the program's stack pointer.
global syscall_entry
syscall_entry:
    swapgs
    mov [gs:CPU_USER_RSP], rsp
    mov rsp, [gs:CPU_KSTACK]
    push qword USER_SS
    push qword [gs:CPU_USER_RSP]
    push r11                ; rflags
    push qword USER_CS
    push rcx                ; rip
    push qword 0            ; error code slot
    push qword 0x80         ; vector: the same frame as int 0x80
    PUSH_REGS
    DISPATCH
    cli                     ; (the call turned interrupts on): nothing may run
                            ; on the program's stack pointer below
    ; SYSRET when the frame still returns to where SYSCALL came from: rcx =
    ; rip, r11 = rflags (SYSRET loads rip and rflags from them), the user
    ; segments, and a canonical rip (Intel's SYSRET faults in ring 0, on the
    ; program's stack, on a non-canonical one). Otherwise (a signal handler
    ; to run, sigreturn, exec) iretq, which restores every register.
    mov rax, [rsp + F_RIP]
    cmp rax, [rsp + F_RCX]
    jne .iret
    shr rax, 47
    jnz .iret
    mov rax, [rsp + F_RFLAGS]
    cmp rax, [rsp + F_R11]
    jne .iret
    cmp qword [rsp + F_CS], USER_CS
    jne .iret
    cmp qword [rsp + F_SS], USER_SS
    jne .iret
    POP_REGS
    mov rsp, [rsp + 40]     ; past vector, error, rip, cs, rflags: the program's rsp
    swapgs                  ; the program's GS
    o64 sysret
.iret:
    POP_REGS
    add rsp, 16
    SWAPGS_EXIT_IF_USER 8
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits
