#include "core/gdt.h"
#include "sys/smp.h"

struct tss {
    uint32_t reserved0;
    uint64_t rsp[3];          // rsp[0]: kernel stack for interrupts that arrive in ring 3
    uint64_t reserved1;
    uint64_t ist[7];          // interrupt stack table
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

extern void gdt_flush(const void* gdtr);     // gdt_load.asm

// null, code, data, TSS of core 0 (16 bytes), user data, user code, then a
// TSS (16 bytes) for each further core.
#define GDT_ENTRIES (7 + 2 * (MAX_CPUS - 1))
static uint64_t gdt[GDT_ENTRIES];
static struct tss tss[MAX_CPUS];
static uint8_t fatal_stack[8192] __attribute__((aligned(16)));   // core 0; the others get one from the heap

// Each core's own data, at GS while the kernel runs (core/percpu.inc: every
// entry from ring 3 does SWAPGS, every way back again). The offsets are
// percpu.inc's. One cache line per core.
struct cpu_local {
    uint64_t kstack;          // gs:0   the running task's kernel stack (= TSS.rsp0), for syscall_entry
    uint64_t user_rsp;        // gs:8   syscall_entry keeps the program's rsp here
    int32_t index;            // gs:16  cpu_index()
} __attribute__((aligned(64)));
static struct cpu_local cpu_local[MAX_CPUS];

static uint16_t tss_selector(int cpu) {
    return (uint16_t)(cpu == 0 ? GDT_TSS : (7 + 2 * (cpu - 1)) * 8);
}

static void set_tss_descriptor(int cpu) {
    struct tss *t = &tss[cpu];
    t->iomap_base = sizeof(*t);               // no I/O permission bitmap
    uint64_t base = (uint64_t)t, limit = sizeof(*t) - 1;
    int i = tss_selector(cpu) / 8;
    gdt[i] = (limit & 0xFFFF)
           | ((base & 0xFFFFFF) << 16)
           | (0x89ULL << 40)                  // present, 64-bit TSS (available)
           | (((limit >> 16) & 0xF) << 48)
           | (((base >> 24) & 0xFF) << 56);
    gdt[i + 1] = base >> 32;
}

static void load(int cpu) {
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) gdtr = {
        sizeof(gdt) - 1, (uint64_t)gdt
    };
    gdt_flush(&gdtr);
    __asm__ volatile("ltr %0" : : "r"(tss_selector(cpu)));
}

void gdt_init(void) {
    gdt[0] = 0;
    gdt[1] = 0x0020980000000000ULL;           // 64-bit code: P, S, exec, L
    gdt[2] = 0x0000920000000000ULL;           // data: P, S, writable
    gdt[5] = 0x0000F20000000000ULL;           // user data: as gdt[2] with DPL 3
    gdt[6] = 0x0020F80000000000ULL;           // user code: as gdt[1] with DPL 3
    for (int cpu = 0; cpu < MAX_CPUS; cpu++) set_tss_descriptor(cpu);
    tss[0].ist[IST_FATAL - 1] = (uint64_t)(fatal_stack + sizeof(fatal_stack));
    load(0);
    syscall_cpu_init(0);
}

void gdt_init_ap(int cpu, uint64_t fatal_stack_top) {
    tss[cpu].ist[IST_FATAL - 1] = fatal_stack_top;
    load(cpu);
    syscall_cpu_init(cpu);
}

void gdt_set_kernel_stack(uint64_t top) {
    int cpu = cpu_index();
    tss[cpu].rsp[0] = top;
    cpu_local[cpu].kstack = top;
}

#define MSR_EFER           0xC0000080
#define MSR_STAR           0xC0000081
#define MSR_LSTAR          0xC0000082
#define MSR_FMASK          0xC0000084
#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

static uint64_t rdmsr64(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void wrmsr64(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

extern void syscall_entry(void);           // core/syscall.asm

void syscall_cpu_init(int cpu) {
    wrmsr64(MSR_EFER, rdmsr64(MSR_EFER) | 1);                 // SCE: SYSCALL and SYSRET on
    // SYSCALL: CS = 0x08, SS = 0x10. SYSRET (64-bit): SS = 0x23 + 8, CS = 0x23 + 16.
    wrmsr64(MSR_STAR, (uint64_t)(GDT_USER_DATA - 8 + 3) << 48 | (uint64_t)GDT_KERNEL_CODE << 32);
    wrmsr64(MSR_LSTAR, (uint64_t)syscall_entry);
    // Cleared on entry: TF, IF (as the int 0x80 gate), DF, NT and AC (SMAP:
    // a program may set AC; the kernel turns it on only where it means to).
    wrmsr64(MSR_FMASK, 0x100 | 0x200 | 0x400 | 0x4000 | 0x40000);
    // GS: this core's struct cpu_local while in the kernel; a program starts
    // with GS 0 (swapped in on the way out to it).
    cpu_local[cpu].index = cpu;
    wrmsr64(MSR_GS_BASE, (uint64_t)&cpu_local[cpu]);
    wrmsr64(MSR_KERNEL_GS_BASE, 0);
}
