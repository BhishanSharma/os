// smp.h - several CPU cores
//
// The boot core starts the others (from the ACPI MADT's list) with the
// INIT-SIPI-SIPI sequence; they climb from 16-bit real mode to long mode
// through a small trampoline at 0x8000 and join the scheduler. User programs
// then run in parallel on every core.
//
// Kernel code is not written for parallelism (it guards its data by turning
// interrupts off), so it runs under one big kernel lock: whichever core is in
// kernel mode holds it (recursively: interrupts on the holding core nest).
// It is let go while kernel code waits (cpu_wait) and when a core returns to
// a user program. Device interrupts all go to the boot core; the other cores
// only take their own timer interrupt (for preemption).
#ifndef SMP_H
#define SMP_H

#include <stdint.h>

#define MAX_CPUS 16

/* Start the other cores. `enabled` 0 (the `nosmp` boot option) keeps one.
 * Returns how many cores run. Call after the timer and the local APIC. */
int smp_init(int enabled);

int smp_cpu_count(void);
int cpu_index(void);               /* 0 = the boot core */
/* Wake core `cpu` if it sleeps in its idle loop (a store its MWAIT watches,
 * or an interrupt): a task became ready for it (sys/task.c). */
void smp_kick(int cpu);
/* Make busy core `cpu` let a woken task in now, not at its next tick (an
 * interrupt; it switches if task_take_preempt says so). */
void smp_resched(int cpu);

/* The big kernel lock (no-ops while one core runs). */
void bkl_enter(void);
void bkl_leave(void);
/* 1: the lock is now this core's (free before, not held by the code this
 * interrupt stopped); 0: skip, someone is busy. Pair with bkl_leave. */
int bkl_try_enter(void);

/* Let other cores into the kernel while this one copies memory only it uses
 * (the screen's frame): bkl_drop -> its nesting, bkl_take(it) to come back. */
int bkl_drop(void);
void bkl_take(int depth);

/* `bklstat`: how long each core waited for the lock, and who held it how
 * long (by the system call its task was in). reset: start counting again,
 * hold times too (they cost every system call two TSC reads, so they are
 * off until then); bkl_stats_timing_off: `bklstat off`. */
void bkl_stats_print(int reset);
void bkl_stats_timing_off(void);

/* Wait for an interrupt, letting other cores into the kernel meanwhile.
 * Use instead of `hlt` in kernel code. Turns interrupts on. */
void cpu_wait(void);

/* After the lock's owner removed or write-protected pages of address space
 * `root` (and invlpg'd them here): every other core running it flushes its
 * TLB before this returns. Call before the pages can be handed out again.
 * `root` 0: every core (a change to the kernel's half, which all share). */
void tlb_shootdown(uint64_t root);

/* `cpus`: every core, what it runs. */
void smp_print(void);

#endif
