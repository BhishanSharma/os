#include "drivers/timer.h"
#include "sys/smp.h"
#include "sys/task.h"
#include "lib/print.h"
#include "../lib/ports.h"
#include "core/idt.h"
#include "drivers/pic.h"
#include "drivers/apic.h"
#include <stdint.h>


typedef struct registers {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rsp, rbx, rdx, rcx, rax;
    uint64_t int_no;    // Interrupt number (optional)
    uint64_t err_code;  // Error code (for some interrupts)
} registers_t;


static volatile uint32_t tick = 0;
static volatile uint32_t ms_count, sub;
static void (*poll_hook)(void);
static void (*fast_hook)(void);

void timer_set_fast_hook(void (*hook)(void)) { fast_hook = hook; }

/* ---- The clock: the TSC ----------------------------------------------------
 * Counting interrupts loses time whenever one is late or merged: interrupts
 * off for a while, an SMI, and above all a hypervisor, which delivers timer
 * interrupts when it gets round to it (under Windows' WHPX the count fell
 * 30% behind). So the milliseconds come from the time stamp counter (every
 * core's runs at one rate, synchronised), at the rate the most reliable
 * source gives: the hypervisor itself, CPUID 0x15 (the crystal), or PIT
 * channel 2 counted down by polling (no interrupt needed). Without an
 * invariant TSC (and no hypervisor to vouch for it) the interrupts count. */
static uint64_t tsc_base, ms_mult, tsc_khz;
static const char *tsc_source = "timer interrupts";

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static void cpuid(uint32_t leaf, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

static uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

/* 50 ms of PIT channel 2 in mode 0 (its gate and OUT pin are in port 0x61),
 * as Linux calibrates: -> kHz, 0 if the PIT never counts down. */
static uint64_t pit_tsc_khz(void) {
    const uint32_t count = 59659;                   /* 50 ms of 1.193182 MHz */
    uint8_t saved = inb(0x61);
    outb(0x61, (uint8_t)((saved & ~0x02) | 0x01));  /* gate on, speaker off */
    outb(0x43, 0xB0);                               /* channel 2, both bytes, mode 0 */
    outb(0x42, (uint8_t)(count & 0xFF));
    outb(0x42, (uint8_t)(count >> 8));
    uint64_t t0 = rdtsc();
    uint32_t spins = 0;
    while (!(inb(0x61) & 0x20))                     /* OUT2 rises at zero */
        if (++spins > 5000000) {
            outb(0x61, saved);
            return 0;
        }
    uint64_t t1 = rdtsc();
    outb(0x61, saved);
    return (t1 - t0) * 1193182ull / count / 1000;
}

static uint64_t detect_tsc_khz(void) {
    uint32_t r[4];
    cpuid(0, r);
    uint32_t max_leaf = r[0];
    cpuid(1, r);
    int hypervisor = (r[2] >> 31) & 1;
    if (hypervisor) {
        cpuid(0x40000000, r);
        uint32_t hv_max = r[0];
        int hyperv = r[1] == 0x7263694D && r[2] == 0x666F736F && r[3] == 0x76482074;   /* "Microsoft Hv" */
        if (hyperv && hv_max >= 0x40000003) {
            cpuid(0x40000003, r);
            if (r[0] & (1u << 11)) {                /* AccessFrequencyMsrs */
                uint64_t hz = rdmsr(0x40000022);    /* HV_X64_MSR_TSC_FREQUENCY */
                if (hz > 1000000) { tsc_source = "TSC (rate from Hyper-V)"; return hz / 1000; }
            }
        } else if (hv_max >= 0x40000010) {          /* KVM, VMware: the rate in kHz */
            cpuid(0x40000010, r);
            if (r[0] > 1000) { tsc_source = "TSC (rate from the hypervisor)"; return r[0]; }
        }
    } else {
        cpuid(0x80000000, r);
        int invariant = 0;
        if (r[0] >= 0x80000007) {
            cpuid(0x80000007, r);
            invariant = (r[3] >> 8) & 1;
        }
        if (!invariant) return 0;                   /* it changes speed: count interrupts */
    }
    if (max_leaf >= 0x15) {
        cpuid(0x15, r);                             /* TSC = crystal * EBX / EAX */
        if (r[0] && r[1] && r[2]) {
            tsc_source = "TSC (rate from CPUID 0x15)";
            return (uint64_t)r[2] / 1000 * r[1] / r[0];
        }
    }
    uint64_t khz = pit_tsc_khz();
    if (khz) tsc_source = "TSC (rate measured against the PIT)";
    return khz;
}

/* After timer_init: from now on the milliseconds come from the TSC, going on
 * from where the interrupts had counted. */
static void tsc_clock_init(void) {
    uint64_t khz = detect_tsc_khz();
    if (khz < 1000) return;
    tsc_khz = khz;
    ms_mult = ~0ULL / khz;                          /* ms = tsc * 2^64 / khz, by one multiply */
    tsc_base = rdtsc() - (uint64_t)ms_count * khz;
}

uint64_t timer_tsc_khz(void) { return tsc_khz; }

int timer_clock_params(uint64_t *base, uint64_t *mult) {
    if (!ms_mult) return 0;
    *base = tsc_base;
    *mult = ms_mult;
    return 1;
}
const char *timer_clock_source(void) { return tsc_source; }

uint32_t timer_ms(void) {
    if (!ms_mult) return ms_count;
    uint64_t d = rdtsc() - tsc_base;
    return (uint32_t)(((unsigned __int128)d * ms_mult) >> 64);
}
static void (*more_hooks[4])(void);

void timer_set_poll_hook(void (*hook)(void)) {
    poll_hook = hook;
}

void timer_add_poll_hook(void (*hook)(void)) {
    for (int i = 0; i < 4; i++)
        if (!more_hooks[i] || more_hooks[i] == hook) {
            more_hooks[i] = hook;
            return;
        }
}

// Called on every timer interrupt (IRQ0)
void isr_timer(registers_t regs) {
    apic_timer_ack();
    ms_count++;
    if (fast_hook && bkl_try_enter()) {             /* not inside kernel code: no waiting */
        fast_hook();
        bkl_leave();
    }
    if (++sub < TIMER_HW_FREQ / TIMER_FREQ) return;
    sub = 0;
    tick++;                          /* outside the kernel lock: the clock never waits */
    bkl_enter();
    task_tick();
    if (poll_hook) poll_hook();
    for (int i = 0; i < 4 && more_hooks[i]; i++) more_hooks[i]();
    bkl_leave();
}

// Initialize PIT (Programmable Interval Timer)
void timer_init() {
    uint32_t divisor = 1193182 / TIMER_HW_FREQ;

    outb(0x43, 0x36); // Command byte
    outb(0x40, (uint8_t)(divisor & 0xFF));      // Low byte
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF)); // High byte
    enable_irq(0);
    tsc_clock_init();
    kprintf("timer: clock from the %s, %lu kHz\n", tsc_source, (unsigned long)tsc_khz);
}

// Get total tick count
uint32_t get_tick() {
    return tick;
}

// Get uptime in seconds
uint32_t get_seconds() {
    return tick / TIMER_FREQ;
}

// Simple busy-wait sleep
void sleep(uint32_t ms) {
    if (task_running()) {      // let other tasks run meanwhile
        task_sleep(ms);
        return;
    }
    uint32_t target_ticks = tick + (ms * TIMER_FREQ) / 1000;
    while (tick < target_ticks) {
        cpu_wait();          // until the next interrupt (other cores may use the kernel)
    }
}
