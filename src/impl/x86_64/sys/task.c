// task.c - tasks and a round-robin scheduler, on every core
//
// Each core has its own current task, idle task and time slice. A task that
// runs somewhere has running_on set, so no other core picks it. User
// programs may run on any core; kernel tasks (login, the idle tasks) only on
// the core they are pinned to. Everything here runs under the big kernel
// lock (sys/smp.h), which the switching core keeps across task_switch: the
// task it leaves cannot be picked elsewhere before its registers are saved.
#include "sys/task.h"
#include "sys/smp.h"
#include "core/gdt.h"
#include "core/exceptions.h"
#include "drivers/heap.h"
#include "drivers/paging.h"
#include "drivers/timer.h"
#include "lib/string.h"

extern void task_switch(uint64_t *save_rsp, uint64_t new_rsp);   // taskswitch.asm
extern void task_start_user(void);
extern void task_start_kernel(void);
extern void task_start_frame(void);

int bkl_depth_get(void);                  // sys/smp.c
void bkl_depth_set(int depth);
void bkl_switched(void);

#include "drivers/cpupower.h"

#define KSTACK_SIZE (64 * 1024)   // kernel commands run on it too (kcommand: TLS, FAT32)

static task_t tasks[MAX_TASKS];
static volatile int task_hi;              /* slots in use are below it: the scans stop there */
static task_t *cur[MAX_CPUS];
static task_t *idle_of[MAX_CPUS];
static int slice_left[MAX_CPUS];
static int next_pid = 2;
static uint8_t fpu_template[512] __attribute__((aligned(16)));   /* a clean x87/SSE state */

static uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void irq_restore(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

int task_running(void) { return cur[0] != 0; }
task_t *task_current(void) { return cur[cpu_index()]; }
uint64_t task_root_on(int cpu) { return cur[cpu] ? cur[cpu]->root : 0; }
task_t *task_at(int index) { return index >= 0 && index < MAX_TASKS ? &tasks[index] : 0; }

task_t *task_by_pid(int pid) {
    for (int i = 0; i < task_hi; i++)
        if (tasks[i].state != TASK_FREE && tasks[i].pid == pid) return &tasks[i];
    return 0;
}

static task_t *alloc_task(const char *name) {
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_FREE) continue;
        task_t *t = &tasks[i];
        memset(t, 0, sizeof(*t));
        if (i >= task_hi) task_hi = i + 1;
        k_snprintf(t->name, sizeof(t->name), "%s", name);
        t->root = paging_kernel_root();
        t->start_tick = get_tick();
        t->running_on = -1;
        t->wake_cpu = -1;
        t->bkl_depth = 1;                   /* a new task starts inside the kernel */
        memcpy(t->fpu, fpu_template, sizeof(t->fpu));
        return t;
    }
    return 0;
}

/* Kernel stack with the frame task_switch pops: r15 r14 r13 r12 rbp rbx, then
 * the return address. Returns the stack pointer to save in t->rsp. */
static uint64_t *initial_stack(task_t *t, uint64_t *top, void (*start)(void), uint64_t r12) {
    *--top = (uint64_t)start;   // task_switch's ret
    *--top = 0;                 // rbx
    *--top = 0;                 // rbp
    *--top = r12;               // r12
    *--top = 0;                 // r13
    *--top = 0;                 // r14
    *--top = 0;                 // r15
    t->rsp = (uint64_t)top;
    return top;
}

static int alloc_stack(task_t *t) {
    t->kstack = kmalloc(KSTACK_SIZE);
    if (!t->kstack) return -1;
    t->kstack_top = ((uint64_t)t->kstack + KSTACK_SIZE) & ~(uint64_t)15;
    return 0;
}

static volatile int freezing;

static inline uint64_t tsc_read(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

/* A task a busy core has just woken (or made) is that core's for AFFINE_US:
 * the waker usually blocks right away (the other end of a pipe, fork then
 * wait) and then runs it itself, its caches warm, instead of the two
 * bouncing between cores. A waker that goes on running gives it up after
 * that (Linux's affine, "sync" wake-ups). Only polling idle cores wait. */
#define AFFINE_US 20
static uint64_t affine_cycles;

static int affine_wait(const task_t *t, int me) {
    if (t->wake_cpu < 0 || t->wake_cpu == me) return 0;
    task_t *w = cur[t->wake_cpu];
    if (!w || w->is_idle) return 0;
    if (!affine_cycles) affine_cycles = timer_tsc_khz() * AFFINE_US / 1000;
    return tsc_read() - t->wake_tsc < affine_cycles;
}

/* Without the lock (a peek: schedule() looks again under it): a task this
 * core could run, or a sleeper whose time has come. `polling`: an idle
 * core's look while it polls (it leaves a just-woken task to its waker). */
static int look_for_work(int me, int polling) {
    uint32_t now = timer_ms();
    for (int i = 0, n = task_hi; i < n; i++) {
        task_t *t = &tasks[i];
        int s = *(volatile task_state_t *)&t->state;
        if (s == TASK_READY) {
            if (t == cur[me] || t->is_idle || t->running_on >= 0 || (t->frozen && freezing)) continue;
            if (polling && affine_wait(t, me)) continue;
            if (t->is_user || t->pinned == me) return 1;
        } else if ((s == TASK_SLEEPING || (s == TASK_BLOCKED && t->has_deadline)) &&
                   (int32_t)(now - t->wake_tick) >= 0) {
            return 1;
        }
    }
    return 0;
}

static int work_for(int me) { return look_for_work(me, 0); }

/* ---- Idle cores, and waking them ----------------------------------------
 * A task that became ready used to wait for an idle core's next timer
 * interrupt (up to a millisecond), or with every core busy for a slice to
 * end (up to 50 ms): a frame late, a stutter. Now a core that has just run
 * out of work looks for more for IDLE_POLL_US first (the other side of a
 * pipe or a futex usually comes back at once, and no interrupt between cores
 * is needed: a hypervisor makes those dear), then sleeps; task_woken kicks a
 * sleeping one awake (a store its MWAIT watches, else an interrupt), and with
 * none idle the busy cores make room at their next millisecond interrupt
 * (task_slice_over). As Linux's halt polling and wake-up preemption. */
#define IDLE_POLL_US 50
enum { IDLE_NO, IDLE_POLLING, IDLE_ASLEEP };
static volatile int idle_state[MAX_CPUS];
static volatile int preempt_wanted;
static int fast_wakeups = 1;                        /* `sched old`: none of this, to compare */

void task_fast_wakeups(int on) { fast_wakeups = on; }
int task_fast_wakeups_on(void) { return fast_wakeups; }

/* `t` was made ready (by task_wakeup or task_interrupt): a core for it.
 * `sync`: the waker is about to block (a pipe's other end, a child's end
 * waking its parent: task_wakeup_sync), so its core runs `t` next; no
 * other core is woken for it (that core would only take it away, or find
 * nothing), and a polling one takes it only after AFFINE_US. */
static void task_woken(task_t *t, int sync) {
    int me = cpu_index(), n = smp_cpu_count();
    if (n < 2 || !fast_wakeups) return;
    int busy = cur[me] && !cur[me]->is_idle;
    t->wake_cpu = busy ? me : -1;                   /* (look_for_work: its first go) */
    t->wake_tsc = tsc_read();
    if (sync && busy) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* its state before their idle_state: see idle_wait */
    for (int i = 0; i < n; i++)                     /* one that looks for work takes it */
        if (i != me && idle_state[i] == IDLE_POLLING && (t->is_user || t->pinned == i)) return;
    for (int i = 0; i < n; i++)
        if (i != me && idle_state[i] == IDLE_ASLEEP && (t->is_user || t->pinned == i) &&
            __sync_bool_compare_and_swap(&idle_state[i], IDLE_ASLEEP, IDLE_NO)) {
            smp_kick(i);
            return;
        }
    if (!t->is_user || !busy) return;
    /* No idle core: one running a program makes room now (an interrupt
     * that switches, as Linux's reschedule IPI), else at its next tick. */
    preempt_wanted = 1;
    for (int i = 0; i < n; i++)
        if (i != me && cur[i] && !cur[i]->is_idle && cur[i]->is_user) {
            smp_resched(i);
            return;
        }
}

int task_preempt_wanted(void) { return preempt_wanted; }

/* A woken task found no idle core: this busy core makes room for it (-> 1:
 * its slice ends now). Whoever looks first takes the request. */
static int take_preempt(int me) {
    if (!preempt_wanted) return 0;
    preempt_wanted = 0;
    if (!work_for(me)) return 0;                    /* (taken meanwhile, or not for this core) */
    slice_left[me] = 1;                             /* task_preempt switches */
    return 1;
}

int task_take_preempt(void) { return take_preempt(cpu_index()); }

/* Outside the kernel lock, until there is work for this core. */
static void idle_wait(int me, int just_worked) {
    uint64_t khz = timer_tsc_khz();
    if (just_worked && khz && fast_wakeups) {
        idle_state[me] = IDLE_POLLING;
        uint64_t end = tsc_read() + IDLE_POLL_US * khz / 1000;
        while (tsc_read() < end) {
            if (look_for_work(me, 1)) {
                idle_state[me] = IDLE_NO;
                return;
            }
            __asm__ volatile("pause");
        }
    }
    for (;;) {
        idle_state[me] = IDLE_ASLEEP;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* (the waker fences too: one of us sees the other) */
        cpu_idle_arm();                             /* MONITOR before the last look: a kick after it wakes us */
        __asm__ volatile("cli");
        if (work_for(me)) {
            __asm__ volatile("sti");
            break;
        }
        cpu_idle_sleep();                           /* STI; MWAIT or STI; HLT: a kick, or the next tick */
        if (work_for(me)) break;
    }
    idle_state[me] = IDLE_NO;
}

/* An idle core waits outside the kernel lock and takes it only when there
 * is something to run. The wait is MWAIT in a deep C-state where the CPU
 * has one (drivers/cpupower.h). */
void task_idle_loop(void) {
    int just_worked = 0;
    for (;;) {
        int me = cpu_index();
        if (!work_for(me)) {
            int depth = bkl_drop();
            idle_wait(me, just_worked);
            bkl_take(depth);
        }
        task_yield();
        just_worked = 1;                            /* (back here after running something, or a look) */
    }
}

void task_init(void) {
    __asm__ volatile("fninit; fxsave %0" : "=m"(fpu_template));
    // The code running now (kernel_main -> shell_run) becomes task 1: it logs
    // users in and starts their shell.
    task_t *shell = alloc_task("login");
    shell->pid = 1;
    shell->state = TASK_READY;
    shell->pinned = 0;
    shell->running_on = 0;
    cur[0] = shell;
    slice_left[0] = TASK_SLICE;

    task_t *idle = alloc_task("idle");
    idle->pid = 0;
    idle->is_idle = 1;
    idle->pinned = 0;
    if (alloc_stack(idle) != 0) kpanic("no memory for the idle task");
    // After the ret into task_start_kernel the stack must be 16-byte aligned for `call`.
    initial_stack(idle, (uint64_t *)idle->kstack_top, task_start_kernel, (uint64_t)task_idle_loop);
    idle->state = TASK_READY;
    idle_of[0] = idle;
}

void task_init_ap(int cpu) {
    uint64_t flags = irq_save();
    char name[16];
    k_snprintf(name, sizeof(name), "idle %d", cpu);
    task_t *t = alloc_task(name);
    if (!t) kpanic("no task slot for a core's idle task");
    t->pid = 0;
    t->is_idle = 1;
    t->pinned = cpu;
    t->running_on = cpu;
    t->state = TASK_READY;
    cur[cpu] = t;
    idle_of[cpu] = t;
    slice_left[cpu] = TASK_SLICE;
    irq_restore(flags);
}

task_t *task_create_user(const char *name, uint64_t root, uint64_t entry, uint64_t user_sp) {
    uint64_t flags = irq_save();
    task_t *t = alloc_task(name);
    if (!t || alloc_stack(t) != 0) {
        if (t) t->state = TASK_FREE;
        irq_restore(flags);
        return 0;
    }
    task_t *me = task_current();
    t->pid = next_pid++;
    t->root = root;
    t->is_user = 1;
    t->parent = me ? me->pid : 1;

    // iretq frame for task_start_user: rip, cs, rflags, rsp, ss.
    uint64_t *top = (uint64_t *)t->kstack_top;
    *--top = USER_SS;           // ss: user data, RPL 3
    *--top = user_sp;
    *--top = 0x202;             // rflags: IF
    *--top = USER_CS;           // cs: user code, RPL 3
    *--top = entry;
    initial_stack(t, top, task_start_user, 0);
    t->wake_cpu = cur[cpu_index()] && !cur[cpu_index()]->is_idle ? cpu_index() : -1;   /* its maker's core first */
    t->wake_tsc = tsc_read();
    t->state = TASK_READY;
    irq_restore(flags);
    return t;
}

static void schedule(void);

task_t *task_create_frame(const char *name, uint64_t root, const struct exc_frame *frame) {
    uint64_t flags = irq_save();
    task_t *t = alloc_task(name);
    if (!t || alloc_stack(t) != 0) {
        if (t) t->state = TASK_FREE;
        irq_restore(flags);
        return 0;
    }
    task_t *me = task_current();
    t->pid = next_pid++;
    t->root = root;
    t->is_user = 1;
    t->parent = me ? me->pid : 1;
    // The frame sits above task_switch's: task_start_frame pops it and irets.
    uint8_t *top = (uint8_t *)t->kstack_top - sizeof(struct exc_frame);
    memcpy(top, frame, sizeof(struct exc_frame));
    initial_stack(t, (uint64_t *)top, task_start_frame, 0);
    t->wake_cpu = cur[cpu_index()] && !cur[cpu_index()]->is_idle ? cpu_index() : -1;   /* its maker's core first */
    t->wake_tsc = tsc_read();
    t->state = TASK_READY;
    irq_restore(flags);
    return t;
}

int task_block(const void *chan, uint32_t timeout_ms) {
    task_t *me = task_current();
    if (!me) return -1;
    me->wait_chan = chan;
    me->has_deadline = timeout_ms != 0;
    me->wake_tick = timer_ms() + timeout_ms;   /* (milliseconds: idle cores look every one) */
    me->state = TASK_BLOCKED;
    schedule();
    int timed_out = me->wait_chan != 0;     /* task_wakeup clears it */
    me->wait_chan = 0;
    return timed_out ? -1 : 0;
}

static void wakeup(const void *chan, int sync) {
    uint64_t flags = irq_save();
    for (int i = 0; i < task_hi; i++)
        if (tasks[i].state == TASK_BLOCKED && tasks[i].wait_chan == chan) {
            tasks[i].wait_chan = 0;
            tasks[i].state = TASK_READY;
            task_woken(&tasks[i], sync);
        }
    irq_restore(flags);
}

void task_wakeup(const void *chan) { wakeup(chan, 0); }
void task_wakeup_sync(const void *chan) { wakeup(chan, 1); }

void task_interrupt(task_t *t) {
    uint64_t flags = irq_save();
    if (t->state == TASK_BLOCKED) {
        t->wait_chan = 0;
        t->state = TASK_READY;
        task_woken(t, 0);
    } else if (t->state == TASK_SLEEPING) {
        t->state = TASK_READY;
        task_woken(t, 0);
    }
    irq_restore(flags);
}

void kmutex_lock(kmutex_t *m) {
    task_t *me = task_current();
    if (!me) return;
    while (m->owner && m->owner != me) task_block(m, 0);
    m->owner = me;
    m->depth++;
}

void kmutex_unlock(kmutex_t *m) {
    if (!task_current() || !m->owner) return;
    if (--m->depth == 0) {
        m->owner = 0;
        task_wakeup(m);
    }
}

void task_freeze(int on) { freezing = on; }
int task_freezing(void) { return freezing; }

void task_freeze_point(void) {
    task_t *me = task_current();
    if (!freezing || !me || !me->is_user) return;
    me->frozen = 1;
    while (freezing) task_yield();                  /* (not picked while frozen) */
    me->frozen = 0;
}

static int may_run_here(const task_t *t, int me) {
    if (t->state != TASK_READY || t->running_on >= 0 || t->is_idle || (t->frozen && freezing)) return 0;
    return t->is_user || t->pinned == me;
}

static void schedule(void) {
    uint64_t flags = irq_save();
    int me = cpu_index();
    task_t *prev = cur[me];
    uint32_t now = timer_ms();
    int n = task_hi;
    for (int i = 0; i < n; i++)
        if ((tasks[i].state == TASK_SLEEPING || (tasks[i].state == TASK_BLOCKED && tasks[i].has_deadline))
            && (int32_t)(now - tasks[i].wake_tick) >= 0)
            tasks[i].state = TASK_READY;

    // Round robin from the task after this one; this core's idle task only if
    // nothing else can run (the task running now may go on: it is "ours").
    int start = (int)(prev - tasks);
    task_t *next = 0;
    for (int i = 1; i <= n; i++) {
        task_t *t = &tasks[(start + i) % n];
        if (t == prev ? (t->state == TASK_READY && !t->is_idle && !(t->frozen && freezing)) : may_run_here(t, me)) {
            next = t;
            break;
        }
    }
    if (!next) next = idle_of[me];

    slice_left[me] = TASK_SLICE;
    if (next != prev) {
        prev->running_on = -1;
        next->running_on = me;
        cur[me] = next;
        if (next->kstack_top) gdt_set_kernel_stack(next->kstack_top);
        paging_switch(next->root);
        prev->bkl_depth = bkl_depth_get();
        bkl_depth_set(next->bkl_depth);
        /* Its floating point registers go with the task (it may resume on another core). */
        __asm__ volatile("fxsave %0" : "=m"(prev->fpu));
        __asm__ volatile("fxrstor %0" : : "m"(next->fpu));
        /* And its thread pointer (IA32_FS_BASE): %fs:0 is its thread-local storage. */
        __asm__ volatile("wrmsr" : : "c"(0xC0000100u), "a"((uint32_t)next->fs_base),
                         "d"((uint32_t)(next->fs_base >> 32)));
        task_switch(&prev->rsp, next->rsp);
        bkl_switched();                                  /* (bklstat: the lock is held for prev now) */
        /* Back in prev: EFLAGS.AC (SMAP) does not travel with the task. */
        if (flags & (1u << 18)) user_access_begin();
        else user_access_end();
    }
    irq_restore(flags);
}

void task_yield(void) {
    if (task_current()) schedule();
}

void task_sleep(uint32_t ms) {
    task_t *me = task_current();
    if (!me) {
        sleep(ms);
        return;
    }
    me->wake_tick = timer_ms() + ms;
    me->state = TASK_SLEEPING;
    schedule();
}

void task_exit(int code) {
    __asm__ volatile("cli");
    task_t *me = task_current();
    me->exit_code = code;
    me->state = TASK_ZOMBIE;
    task_wakeup_sync(task_ended_chan(me));          /* wait() for this one (this core is about to switch) */
    task_t *parent = task_by_pid(me->parent);
    if (parent) task_wakeup_sync(task_child_chan(parent));   /* wait() for any child */
    paging_switch(paging_kernel_root());
    schedule();
    kpanic("a finished task was scheduled again");
    for (;;) { }
}

/* A kernel task's function returned (taskswitch.asm). */
void task_exit_kernel(void) {
    task_exit(0);
}

void task_reap(task_t *t) {
    if (!t || t->state != TASK_ZOMBIE || t->running_on >= 0) return;
    uint64_t flags = irq_save();
    kfree(t->kstack);
    t->kstack = 0;
    t->state = TASK_FREE;
    while (task_hi > 0 && tasks[task_hi - 1].state == TASK_FREE) task_hi--;
    irq_restore(flags);
}

void task_tick(void) {
    task_t *me = task_current();
    if (me) me->ticks++;
}

void task_preempt(void) {
    int me = cpu_index();
    if (cur[me] && --slice_left[me] <= 0) schedule();
}

/* A tick of a user program (no lock): 1 if its slice ends and another task
 * waits for a core, so task_preempt (under the lock) switches; otherwise
 * the slice goes on, or a new one starts when nobody else wants the core. */
int task_slice_over(void) {
    int me = cpu_index();
    if (take_preempt(me)) return 1;                 /* a woken task found no idle core */
    if (slice_left[me] > 1) {
        slice_left[me]--;
        return 0;
    }
    if (work_for(me)) return 1;
    slice_left[me] = TASK_SLICE;
    return 0;
}
