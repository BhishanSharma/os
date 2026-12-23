// bench - kernel microbenchmarks in the manner of lmbench (lat_syscall,
// lat_pipe, lat_proc, lat_pagefault, lat_sig, bw_pipe). The same file builds
// for Linux (gcc -O2 -static -pthread), so tests/bench/run_bench.py can run
// both on the same virtual machine and compare them.
//
//   bench          every test
//   bench NAME...  only those (see the table at the end)
//
// Each test first finds a count of operations that runs for at least 200 ms,
// then runs that count three more times; the fastest run is reported (as
// lmbench does: on a virtual machine the noise only ever adds time). Lines
// "BENCH name value unit" are for the script; the rest is for people.
#ifdef __linux__
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <os.h>
#endif

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static uint64_t tsc_khz;        /* measured at the start, on both systems (they should agree) */
static char self[256];          /* this program, for the exec test */
static int bench_fd = -1;       /* this program, opened: the file tests read it */
static char buf[65536];

/* ---- What differs between the two systems -------------------------------- */
#ifdef __linux__
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t ms_now(void) { return now_ns() / 1000000; }
static long raw_getpid(void) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"((long)SYS_getpid) : "rcx", "r11", "memory");
    return r;
}
static long raw_fdflags(int fd) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"((long)SYS_fcntl), "D"((long)fd), "S"((long)F_GETFD)
                     : "rcx", "r11", "memory");
    return r;
}
static int do_stat(const char *p) { struct stat st; return stat(p, &st); }
static int do_open(const char *p) { return open(p, O_RDONLY); }
static int do_fork(void) { return fork(); }
static void do_exit(int c) { _exit(c); }
static void do_wait(int pid) { int st; waitpid(pid, &st, 0); }
static void do_exec(void) {
    char *argv[] = { self, "-x", 0 };
    execv(self, argv);
}
static void *map_anon(size_t len) {
    void *p = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 0;
    madvise(p, len, MADV_NOHUGEPAGE);      /* 4 KiB pages, as on Terminal OS */
    return p;
}
static void unmap(void *p, size_t len) { munmap(p, len); }
static void send_self(int sig) { kill(getpid(), sig); }
static void on_signal(int sig, void (*fn)(int)) { signal(sig, fn); }
static void fwait(volatile int *a, int v) { syscall(SYS_futex, a, FUTEX_WAIT_PRIVATE, v, 0, 0, 0); }
static void fwake(volatile int *a) { syscall(SYS_futex, a, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); }
typedef pthread_t thread_t;
static void *thread_tramp(void *arg) { ((void (*)(void))arg)(); return 0; }
static thread_t start_thread(void (*fn)(void)) {
    pthread_t t;
    pthread_create(&t, 0, thread_tramp, (void *)fn);
    return t;
}
static void join_thread(thread_t t) { pthread_join(t, 0); }
/* Both sides on one core (children and threads inherit it), or any again. */
static void pin_one_core(int on) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (on) {
        CPU_SET(0, &set);
    } else {
        for (int i = 0; i < CPU_SETSIZE; i++) CPU_SET(i, &set);
    }
    sched_setaffinity(0, sizeof set, &set);
}
static long clock_read(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_nsec; }
static int ncpus(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
static const char *os_name(void) {
    static struct utsname u;
    static char s[160];
    uname(&u);
    snprintf(s, sizeof s, "Linux %s", u.release);
    return s;
}
#else
static uint64_t ms_now(void) { return uptime_ms(); }
static uint64_t now_ns(void) {
    uint64_t d = rdtsc();
    return d / tsc_khz * 1000000ull + d % tsc_khz * 1000000ull / tsc_khz;
}
static long raw_getpid(void) { return os_syscall(SYS_GETPID, 0, 0, 0); }
static long raw_fdflags(int fd) { return os_syscall(SYS_FDFLAGS, fd, -1, 0); }
static int do_stat(const char *p) { struct os_stat st; return stat(p, &st); }
static int do_open(const char *p) { return open(p, OPEN_READ); }
static int do_fork(void) { return fork(); }
static void do_exit(int c) { exit(c); }
static void do_wait(int pid) { int st; wait(pid, &st, 0); }
static void do_exec(void) {
    char *argv[] = { self, "-x", 0 };
    exec(self, argv);
}
static void *map_anon(size_t len) { return mmap(len, PROT_READ | PROT_WRITE, -1); }
static void unmap(void *p, size_t len) { (void)len; munmap(p); }
static void send_self(int sig) { sigsend(getpid(), sig); }
static void on_signal(int sig, void (*fn)(int)) { signal(sig, fn); }
static void fwait(volatile int *a, int v) { futex(FUTEX_WAIT, a, v); }
static void fwake(volatile int *a) { futex(FUTEX_WAKE, a, 1); }
typedef int thread_t;
static void thread_tramp(void *arg) { ((void (*)(void))arg)(); thread_exit(0); }
static thread_t start_thread(void (*fn)(void)) { return thread_create(thread_tramp, (void *)fn); }
static void join_thread(thread_t t) { int st; wait(t, &st, 0); }
/* No affinity on Terminal OS: a pipe's or a futex's two sides stay on the
 * core that wakes the other already (the woken task runs where its waker
 * blocks), so the pinned tests are the same tests. */
static void pin_one_core(int on) { (void)on; }
static long clock_read(void) { return (long)uptime_ms(); }
static int ncpus(void) { return cpu_count(); }
static const char *os_name(void) { return "Terminal OS"; }
#endif

/* ---- The tests: each does n operations ----------------------------------- */
static volatile long sink;

static void t_null(long n) { for (long i = 0; i < n; i++) sink += raw_getpid(); }
static void t_call(long n) { for (long i = 0; i < n; i++) sink += raw_fdflags(bench_fd); }
static void t_clock(long n) { for (long i = 0; i < n; i++) sink += clock_read(); }
static void t_stat(long n) { for (long i = 0; i < n; i++) sink += do_stat(self); }
static void t_open(long n) {
    for (long i = 0; i < n; i++) {
        int fd = do_open(self);
        if (fd >= 0) close(fd);
    }
}
static void t_read(long n) {
    for (long i = 0; i < n; i++) {
        lseek(bench_fd, 0, SEEK_SET);
        sink += read(bench_fd, buf, 4096);
    }
}

/* One byte there and back between two processes (lat_pipe). */
static void t_pipe(long n) {
    int a[2], b[2];
    char c = 'x';
    pipe(a);
    pipe(b);
    fflush(stdout);
    int pid = do_fork();
    if (pid == 0) {
        for (long i = 0; i < n; i++) {
            if (read(a[0], &c, 1) != 1) break;
            write(b[1], &c, 1);
        }
        do_exit(0);
    }
    for (long i = 0; i < n; i++) {
        write(a[1], &c, 1);
        if (read(b[0], &c, 1) != 1) break;
    }
    do_wait(pid);
    close(a[0]); close(a[1]); close(b[0]); close(b[1]);
}

/* 64 KiB writes from a child to its parent (bw_pipe): n writes. */
#define BW_CHUNK 65536
static void t_pipebw(long n) {
    int p[2];
    pipe(p);
    fflush(stdout);
    int pid = do_fork();
    if (pid == 0) {
        close(p[0]);
        for (long i = 0; i < n; i++) {
            long left = BW_CHUNK;
            while (left > 0) {
                long w = write(p[1], buf + (BW_CHUNK - left), (size_t)left);
                if (w <= 0) do_exit(1);
                left -= w;
            }
        }
        do_exit(0);
    }
    close(p[1]);
    static char in[BW_CHUNK];
    long want = n * BW_CHUNK;
    while (want > 0) {
        long r = read(p[0], in, BW_CHUNK);
        if (r <= 0) break;
        want -= r;
    }
    do_wait(pid);
    close(p[0]);
}

static void t_fork(long n) {
    fflush(stdout);
    for (long i = 0; i < n; i++) {
        int pid = do_fork();
        if (pid == 0) do_exit(0);
        do_wait(pid);
    }
}

static void t_exec(long n) {
    fflush(stdout);
    for (long i = 0; i < n; i++) {
        int pid = do_fork();
        if (pid == 0) {
            do_exec();
            do_exit(1);
        }
        do_wait(pid);
    }
}

/* The first touch of a fresh page of zeroed memory: n pages. */
#define FAULT_CHUNK (4096L * 4096)              /* 16 MiB at a time */
static void t_fault(long n) {
    while (n > 0) {
        long pages = n < FAULT_CHUNK / 4096 ? n : FAULT_CHUNK / 4096;
        char *p = map_anon((size_t)pages * 4096);
        if (!p) return;
        for (long i = 0; i < pages; i++) p[i * 4096] = 1;
        unmap(p, (size_t)pages * 4096);
        n -= pages;
    }
}

static void t_mmap(long n) {
    for (long i = 0; i < n; i++) {
        void *p = map_anon(1 << 20);
        if (p) unmap(p, 1 << 20);
    }
}

static volatile long caught;
static void handler(int sig) { (void)sig; caught++; }
static void t_signal(long n) {
    for (long i = 0; i < n; i++) send_self(SIGUSR1);
}

/* Two threads hand a turn back and forth with futex wait and wake. */
static volatile int turn;               /* 0 the first thread's, 1 the second's, 2 stop */
static void ponger(void) {
    for (;;) {
        while (turn == 0) fwait(&turn, 0);
        if (turn == 2) return;
        turn = 0;
        fwake(&turn);
    }
}
static void t_futex(long n) {
    turn = 0;
    thread_t t = start_thread(ponger);
    for (long i = 0; i < n; i++) {
        turn = 1;
        fwake(&turn);
        while (turn == 1) fwait(&turn, 1);
    }
    turn = 2;
    fwake(&turn);
    join_thread(t);
}

/* The same two, with both sides held on one core. On Linux the scheduler
 * otherwise wakes the other side on another core, and under a hypervisor the
 * interrupt between cores costs tens of microseconds (on bare metal a few). */
static void t_pipe1(long n) { pin_one_core(1); t_pipe(n); pin_one_core(0); }

/* Wake-up latency: how long a thread that was woken waits before it runs.
 * The waker keeps its own core busy (it spins until the other answers), so
 * the woken one must run on another core: an idle one (`wake`), or, with a
 * spinning thread on every core (`wakebusy`), one taken from a busy thread.
 * Only the time from the wake to the answer counts (own_time); between
 * rounds the waker waits 200 us, so the other side's core is asleep again
 * (past any polling before it sleeps): the wake from sleep is measured. */
static uint64_t own_time;                 /* set: the test timed itself */
static volatile int wk_seq, wk_ack, spin_stop;
static void wake_target(void) {
    int seen = 0;
    for (;;) {
        while (wk_seq == seen) fwait(&wk_seq, seen);
        seen = wk_seq;
        wk_ack = seen;
        if (seen < 0) return;
    }
}
static void spinner(void) { while (!spin_stop) sink++; }
static void pause_us(uint64_t us) {
    uint64_t end = rdtsc() + us * tsc_khz / 1000;
    while (rdtsc() < end) { }
}
static void wake_rounds(long n) {
    wk_seq = wk_ack = 0;
    thread_t t = start_thread(wake_target);
    pause_us(2000);
    uint64_t total = 0;
    for (long i = 1; i <= n; i++) {
        uint64_t t0 = now_ns();
        wk_seq = (int)i;
        fwake(&wk_seq);
        while (wk_ack != (int)i) { }
        total += now_ns() - t0;
        pause_us(200);
    }
    wk_seq = -1;
    fwake(&wk_seq);
    join_thread(t);
    own_time = total;
}
static void t_wake(long n) { wake_rounds(n); }
static void t_wakebusy(long n) {
    thread_t sp[16];
    int k = ncpus() - 1;                  /* with the waker: every core busy */
    if (k > 16) k = 16;
    spin_stop = 0;
    for (int i = 0; i < k; i++) sp[i] = start_thread(spinner);
    pause_us(20000);                      /* (they are all running) */
    wake_rounds(n);
    spin_stop = 1;
    for (int i = 0; i < k; i++) join_thread(sp[i]);
}
static void t_futex1(long n) { pin_one_core(1); t_futex(n); pin_one_core(0); }

struct test {
    const char *name, *what;
    void (*fn)(long);
    long bytes;                 /* per operation, for a bandwidth; 0: a latency */
};

static const struct test tests[] = {
    { "null",    "system call that does nothing (getpid)",        t_null,   0 },
    { "call",    "system call on a descriptor (fcntl F_GETFD)",   t_call,   0 },
    { "clock",   "read the clock (clock_gettime / uptime)",       t_clock,  0 },
    { "stat",    "stat a file",                                   t_stat,   0 },
    { "open",    "open and close a file",                         t_open,   0 },
    { "read",    "seek and read 4 KiB of a cached file",          t_read,   0 },
    { "signal",  "send yourself a signal and catch it",           t_signal, 0 },
    { "pipe",    "pipe round trip between two processes",         t_pipe,   0 },
    { "futex",   "futex round trip between two threads",          t_futex,  0 },
    { "pipe1",   "pipe round trip, both on one core",             t_pipe1,  0 },
    { "futex1",  "futex round trip, both on one core",            t_futex1, 0 },
    { "wake",    "wake-up latency: a thread woken for an idle core", t_wake,  0 },
    { "wakebusy", "wake-up latency, every core busy",             t_wakebusy, 0 },
    { "fault",   "first touch of a page of fresh memory",         t_fault,  0 },
    { "mmap",    "map and unmap 1 MiB",                           t_mmap,   0 },
    { "fork",    "fork, exit, wait",                              t_fork,   0 },
    { "exec",    "fork, exec, exit, wait",                        t_exec,   0 },
    { "pipebw",  "pipe bandwidth, 64 KiB writes",                 t_pipebw, BW_CHUNK },
};

static uint64_t time_it(void (*fn)(long), long n) {
    own_time = 0;
    uint64_t t = now_ns();
    fn(n);
    uint64_t took = now_ns() - t;
    return own_time ? own_time : took;
}

/* -> nanoseconds per operation */
static double measure(void (*fn)(long)) {
    long n = 1;
    uint64_t t;
    for (;;) {
        t = time_it(fn, n);
        if (t >= 200000000ull || n >= (1L << 30)) break;
        long next = t < 2000000 ? n * 16 : (long)((double)n * 250000000.0 / (double)t);
        n = next > n ? next : n * 2;
    }
    uint64_t best = t;
    for (int i = 0; i < 3; i++) {
        uint64_t u = time_it(fn, n);
        if (u < best) best = u;
    }
    return (double)best / (double)n;
}

/* The TSC's rate against the system's clock (500 ms). On Linux that is the
 * timing itself. On Terminal OS the timing is the TSC at the rate the
 * hardware clock gives instead (two seconds of the RTC, which the host keeps:
 * a kernel whose clock counts timer interrupts, which a hypervisor delivers
 * late, would flatter every result); both rates are printed. */
static uint64_t clock_khz;

static void calibrate(void) {
    uint64_t m = ms_now();
    while (ms_now() == m) { }
    uint64_t t0 = rdtsc(), m0 = ms_now();
    while (ms_now() - m0 < 500) { }
    uint64_t t1 = rdtsc(), m1 = ms_now();
    tsc_khz = clock_khz = (t1 - t0) / (m1 - m0);
#ifndef __linux__
    struct os_time a, b;
    gettime_utc(&a);
    do gettime_utc(&b); while (b.second == a.second);   /* a second starts */
    uint64_t r0 = rdtsc();
    for (int edges = 0; edges < 2; ) {
        a = b;
        gettime_utc(&b);
        if (b.second != a.second) edges++;
    }
    tsc_khz = (rdtsc() - r0) / 2000;
#endif
}

static int wanted(int argc, char **argv, const char *name) {
    if (argc < 2) return 1;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "-x") == 0) return 0;     /* the exec test's child */
#ifdef __linux__
    int init = getpid() == 1;               /* the benchmark's own Linux: no shell, no /dev */
    if (init) {
        mkdir("/dev", 0755);
        mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
        int fd = open("/dev/console", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
    }                                       /* (tests to run: after "--" on the kernel's command line) */
    snprintf(self, sizeof self, "%s", argv[0]);
#else
    os_syscall(SYS_EXEPATH, (long)self, sizeof self, 0);
#endif
    bench_fd = do_open(self);
    if (bench_fd < 0) {
        printf("bench: cannot open %s\n", self);
        return 1;
    }
    for (unsigned i = 0; i < sizeof buf; i++) buf[i] = (char)i;
    on_signal(SIGUSR1, handler);

    calibrate();
    printf("BENCH-START os=\"%s\" cpus=%d tsc_mhz=%lu clock_mhz=%lu\n", os_name(), ncpus(),
           (unsigned long)(tsc_khz / 1000), (unsigned long)(clock_khz / 1000));
    fflush(stdout);
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        const struct test *t = &tests[i];
        if (!wanted(argc, argv, t->name)) continue;
        double ns = measure(t->fn);
        if (t->bytes)
            printf("BENCH %-7s %10.1f MB/s  %s\n", t->name, (double)t->bytes * 1000.0 / ns, t->what);
        else
            printf("BENCH %-7s %10.1f ns    %s\n", t->name, ns, t->what);
        fflush(stdout);
    }
    printf("BENCH-END\n");
    fflush(stdout);
#ifdef __linux__
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
#endif
    return 0;
}
