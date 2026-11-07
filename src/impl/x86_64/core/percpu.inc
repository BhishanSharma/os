; percpu.inc - GS in the kernel: this core's struct cpu_local (core/gdt.c)
;
; While the kernel runs, GS points at its core's struct cpu_local; while a
; program runs, GS is the program's, and IA32_KERNEL_GS_BASE keeps the other.
; Every way in from ring 3 swaps them (SWAPGS) and every way back out swaps
; them again, so cpu_index() is one load (gs:CPU_INDEX) instead of an RDTSCP.
; The entries that cannot have come from ring 3 (NMI and the other IST
; vectors inside the few instructions around a SWAPGS) are the fatal ones.

%define CPU_KSTACK    0     ; the kernel stack of the task on this core (= TSS.rsp0)
%define CPU_USER_RSP  8     ; syscall_entry keeps the program's rsp here
%define CPU_INDEX     16    ; this core's number (cpu_index())

; [rsp + %1] = the CS of the CPU's interrupt frame: swap when that frame came
; from ring 3 (the way in: interrupt gates have turned interrupts off).
%macro SWAPGS_IF_USER 1
    test byte [rsp + %1], 3
    jz %%kernel
    swapgs
%%kernel:
%endmacro

; The way out, when the frame goes back to ring 3. Interrupts off first: the
; handler may have turned them on (a system call does, a fault that read a
; disk did), and one arriving between the SWAPGS and the IRETQ would run the
; kernel with the program's GS. (IRETQ brings back the program's IF.)
%macro SWAPGS_EXIT_IF_USER 1
    cli
    test byte [rsp + %1], 3
    jz %%kernel
    swapgs
%%kernel:
%endmacro
