; Switching between tasks (sys/task.c).
;
; task_switch saves the callee-saved registers on the current kernel stack,
; stores the stack pointer, loads the next task's and pops its registers. A
; task that has never run starts with a stack that "returns" into
; task_start_user (iretq into the program, the frame is already on the stack)
; or task_start_kernel (calls the function left in r12).
bits 64
%include "percpu.inc"

USER_DATA equ 0x2B          ; GDT_USER_DATA | 3 (core/gdt.h)

section .text

; void task_switch(uint64_t *save_rsp, uint64_t new_rsp)
global task_switch
task_switch:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp
    mov rsp, rsi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

extern bkl_user_entry
extern smap_entry
global task_start_user
task_start_user:
    sub rsp, 8              ; (16-byte alignment for the call)
    call bkl_user_entry     ; leaving the kernel: let other cores in
    add rsp, 8
    mov ax, USER_DATA
    mov ds, ax
    mov es, ax
    xor eax, eax
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    SWAPGS_EXIT_IF_USER 8        ; (to the program: its GS, core/percpu.inc)
    iretq                   ; rip, cs, rflags, rsp, ss prepared by task_create_user

; A task made by task_create_frame: its whole register frame (struct
; exc_frame) is on the stack after task_switch's ret.
global task_start_frame
task_start_frame:
    mov rbx, rsp
    and rsp, -16
    call bkl_user_entry
    mov rsp, rbx
    mov ax, USER_DATA
    mov ds, ax
    mov es, ax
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
    add rsp, 16             ; vector, error code
    SWAPGS_EXIT_IF_USER 8        ; (to the program: its GS, core/percpu.inc)
    iretq

extern task_exit_kernel
global task_start_kernel
task_start_kernel:
    call smap_entry         ; (the core may have come from a system call)
    sti
    call r12
    call task_exit_kernel   ; does not return

section .note.GNU-stack noalloc noexec nowrite progbits
