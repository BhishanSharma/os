// task.h - tasks and the scheduler
//
// A task is a kernel stack plus saved registers: the shell (the boot context),
// the idle task, and one per running user program. Kernel code is never
// preempted: it gives up the CPU only where it waits (task_yield, keyboard,
// sleep). User code is preempted by the timer every TASK_SLICE ticks. So the
// kernel's drivers and file system need no locks.
#ifndef TASK_H
#define TASK_H

#include <stdint.h>
#include "sys/users.h"

#define MAX_TASKS   256       /* threads count: a browser has dozens */
#define TASK_SLICE  5         /* timer ticks (50 ms) a program runs before the next one */

typedef enum { TASK_FREE, TASK_READY, TASK_SLEEPING, TASK_ZOMBIE, TASK_BLOCKED } task_state_t;

typedef struct task {
    int pid;
    task_state_t state;
    char name[16];
    uint8_t *kstack;          /* kmalloc'd kernel stack (0 for the boot task) */
    uint64_t kstack_top;
    uint64_t rsp;             /* saved while not running */
    uint64_t root;            /* page tables (CR3); the kernel's for kernel tasks */
    int is_user;              /* runs a user program */
    int parent;               /* pid that waits for it */
    int exit_code;
    uint32_t wake_tick;       /* TASK_SLEEPING until then; TASK_BLOCKED's deadline (timer_ms) */
    const void *wait_chan;    /* TASK_BLOCKED on this (task_block) */
    int has_deadline;
    int is_thread;            /* a second (third...) thread of a program */
    uint32_t ticks;           /* timer ticks spent running (for ps) */
    uint32_t start_tick;
    int kill_code;            /* nonzero: end the program at the next chance */
    user_t user;              /* who runs it */
    void *process;            /* sys/process.c state of a user program */
    int running_on;           /* the core running it now, -1 if none (sys/smp.h) */
    int pinned;               /* kernel tasks: the only core that may run it */
    int is_idle;
    int frozen;               /* stopped at its return to user mode while the computer sleeps */
    int bkl_depth;            /* its kernel-lock nesting while switched out */
    int sysno;                /* the system call it is in, + 1 (0: none): `bklstat` */
    uint64_t fs_base;         /* user programs: the thread pointer (thread-local storage) */
    int wake_cpu;             /* the busy core that woke or made it (-1: none): it gets first go */
    uint64_t wake_tsc;        /* when (sys/task.c look_for_work) */
    uint8_t fpu[512] __attribute__((aligned(16)));   /* x87/SSE registers (fxsave) */
} task_t;

/* Without the kernel lock, at a user program's tick: is the computer going
 * to sleep; is its slice over with another task waiting for the core. */
int task_freezing(void);
int task_slice_over(void);

/* A core's idle task, for ever: runs what there is, else waits outside the
 * kernel lock (core 0's idle task; each other core's after it starts). */
void task_idle_loop(void) __attribute__((noreturn));

/* The boot context becomes task 1 ("shell"); also starts the idle task (pid 0). */
void task_init(void);
/* A core that just started: its boot context becomes its idle task. */
void task_init_ap(int cpu);
int task_running(void);       /* 1 once task_init has run */

task_t *task_current(void);
uint64_t task_root_on(int cpu);       /* the address space core `cpu` runs (lock held) */
task_t *task_by_pid(int pid);
task_t *task_at(int index);   /* 0..MAX_TASKS-1, for ps; FREE slots included */

/* A user program: `root` page tables, starts at `entry` with stack `user_sp`.
 * The task is READY when this returns. 0 if there is no free slot or memory. */
task_t *task_create_user(const char *name, uint64_t root, uint64_t entry, uint64_t user_sp);

/* A user task that starts from a full register frame (struct exc_frame from
 * core/exceptions.h): fork's child, a new thread. */
struct exc_frame;
task_t *task_create_frame(const char *name, uint64_t root, const struct exc_frame *frame);

/* Wait queues. task_block: sleep until task_wakeup(chan) (all waiters on
 * chan), task_interrupt, or `timeout_ms` (0 = no limit). Returns 0 when woken,
 * -1 on timeout. Callers check their condition and block under the kernel
 * lock, and loop: a wake-up is a hint, not a promise. */
int task_block(const void *chan, uint32_t timeout_ms);
void task_wakeup(const void *chan);
/* The same when the caller is about to block (the other end of a pipe): the
 * woken stay for this core, no other is woken for them (Linux's sync wake-up). */
void task_wakeup_sync(const void *chan);
/* 1: a task was woken with no idle core for it; the next millisecond
 * interrupt on a busy core lets it in (sys/smp.c ap_timer_interrupt). */
int task_preempt_wanted(void);
int task_take_preempt(void);       /* -> 1: end this core's slice now (then task_preempt) */
/* `sched old|new`: idle polling, kicks and wake-up preemption off or on. */
void task_fast_wakeups(int on);
int task_fast_wakeups_on(void);
/* What a waiter for a task's end blocks on: that task (task_ended_chan), or
 * any child of a parent (task_child_chan). task_exit wakes both at once, so a
 * wait() returns when the child ends, not at the waiter's next poll. */
static inline const void *task_ended_chan(const task_t *t) { return (const char *)t + 1; }
static inline const void *task_child_chan(const task_t *parent) { return (const char *)parent + 2; }
void task_interrupt(task_t *t);            /* wake it from any sleep (kill) */

/* A lock that sleeps: the holder may wait (disk, network) without holding
 * up other tasks that do not need it. Recursive for its holder. Before
 * task_init it does nothing. */
typedef struct { task_t *owner; int depth; } kmutex_t;
void kmutex_lock(kmutex_t *m);
void kmutex_unlock(kmutex_t *m);

void task_yield(void);                     /* let others run, stay ready */
void task_sleep(uint32_t ms);              /* not scheduled for `ms` */
void task_exit(int code) __attribute__((noreturn));   /* becomes a zombie */
void task_reap(task_t *t);                 /* free a zombie's slot and stack */

/* Timer interrupt: account the tick to the running task. */
void task_tick(void);
/* Timer interrupt that interrupted user code: switch if its slice is used up. */
void task_preempt(void);

/* Sleep: programs stop at their next return to user mode (where they hold no
 * kernel lock) until thawed; kernel tasks go on (the idle loop watches for
 * the wake-up). */
void task_freeze(int on);
void task_freeze_point(void);             /* at each return to user mode */

#endif
