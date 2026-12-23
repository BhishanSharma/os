# Performance: Terminal OS against Linux

`tests/bench/run_bench.py` runs the same microbenchmarks (`userspace/programs/bench.c`,
in the manner of lmbench) on Terminal OS and on Linux, on the same virtual
machine, and prints them side by side.

```text
python tests/bench/run_bench.py                    both, then the comparison
python tests/bench/run_bench.py --os --label=after Terminal OS only, saved as results-after.json
python tests/bench/run_bench.py --linux --mitigations-off --label=linux
python tests/bench/run_bench.py --compare build/bench/results-before.json \
    build/bench/results-after.json build/bench/results-linux.json
```

## How it is measured

* **One machine for both.** QEMU with Windows' hypervisor (WHPX, `-accel whpx`),
  so the instructions run on the real processor (here an Intel Core i5-1235U),
  4 cores, 1 GiB, CPU model `Cascadelake-Server-v5`. WHPX refuses `host` and
  `max`; on this model Linux picks the mitigations it picks on a current Intel
  laptop (Enhanced IBRS, BHI clearing on system calls, no page table isolation).
* **Linux as a distribution ships it**: Alpine's `linux-virt` 6.6 LTS kernel,
  untouched, with the benchmark (built with musl, static) as `/init`
  (`tests/bench/build-linux.sh`, in Docker). A second run boots the same kernel
  with `mitigations=off`, Linux's best case. The comparison column takes the
  faster of the two Linux runs.
* **Timing.** Each test finds a count that runs for 200 ms or more, then runs
  it three more times; the fastest run counts (lmbench's way: on a virtual
  machine noise only adds time). The clock is the TSC: on Linux at the rate
  `clock_gettime` gives (Hyper-V's reference clock), on Terminal OS at the rate
  two seconds of the hardware clock (RTC) give, so a kernel clock that runs
  slow cannot flatter the results. Both report the same rate (2495 MHz).
* **Same work.** The same C file on both systems: `getpid` and `fcntl(F_GETFD)`
  as raw system calls; `stat`, `open`+`close` and a 4 KiB `read` of the
  benchmark's own file; a signal sent to itself and caught; one byte there and
  back through two pipes between two processes; a futex hand-over between two
  threads; the first touch of fresh zeroed pages (Linux with
  `MADV_NOHUGEPAGE`: 4 KiB pages, as on Terminal OS); map and unmap 1 MiB;
  `fork`+`exit`+`wait`; `fork`+`exec`+`exit`+`wait`; 64 KiB pipe writes.
* **One sitting.** A laptop changes speed with its power state (on battery
  Windows holds the processor back, and other programs take their share), so
  numbers from different sittings do not compare: every column of a table is
  measured back to back, with nothing else heavy running. A Linux run that
  comes out slower with `mitigations=off` than with them on was disturbed:
  run it again.
* **`pipe1` and `futex1`**: the same round trips with both sides held on one core
  (`sched_setaffinity` on Linux). Linux otherwise wakes the other side on
  another core, and under a hypervisor that interrupt costs tens of
  microseconds; Terminal OS keeps both on the core already.

## Results

2026-11-08, one sitting, laptop on battery (Windows throttled it, so the
absolute numbers are slower than plugged in; the columns were measured back to
back). `before` is commit 3c9f14b, `after` this work. Lower is better, except
`pipebw`.

| test | before | after | Linux 6.6 | Linux, mitigations=off | after vs the faster Linux |
|---|---|---|---|---|---|
| null (getpid) | 300.6 ns | 70.0 ns | 161.3 ns | 120.7 ns | 1.72x faster |
| call (fcntl) | 654.0 ns | 154.6 ns | 173.3 ns | 337.2 ns | 1.12x faster |
| clock | 222.5 ns | 15.0 ns | 30.9 ns | 55.1 ns | 2.06x faster |
| stat | 2659.8 ns | 1275.8 ns | 758.4 ns | 1171.2 ns | 1.68x slower |
| open+close | 36458.7 ns | 9606.3 ns | 1469.1 ns | 2565.1 ns | 6.54x slower |
| read 4 KiB | 2038.0 ns | 381.9 ns | 741.5 ns | 1247.9 ns | 1.94x faster |
| signal | 1343.1 ns | 537.8 ns | 1871.6 ns | 3604.7 ns | 3.48x faster |
| pipe (cores) | 3660.1 ns | 2523.3 ns | 43973.4 ns | 120661.1 ns | (hypervisor effect) |
| futex (cores) | 2612.7 ns | 1274.0 ns | 43265.8 ns | 135289.5 ns | (hypervisor effect) |
| pipe1 (one core) | - | 2453.1 ns | 4036.4 ns | 7412.6 ns | 1.65x faster |
| futex1 (one core) | - | 1250.7 ns | 2656.0 ns | 5683.5 ns | 2.12x faster |
| fault | 12065.7 ns | 2107.8 ns | 1734.7 ns | 3345.2 ns | 1.22x slower |
| mmap 1 MiB | 1971.6 ns | 1723.5 ns | 2655.6 ns | 5338.7 ns | 1.54x faster |
| fork | 15463712.5 ns | 121495.0 ns | 222753.6 ns | 384471.5 ns | 1.83x faster |
| exec | 14913834.1 ns | 195743.7 ns | 252805.9 ns | 483773.3 ns | 1.29x faster |
| pipebw | 402.7 MB/s | 9238.0 MB/s | 552.2 MB/s | 1751.1 MB/s | 5.28x faster |

The `mitigations=off` column of this sitting is slower than the default one in
most rows: the laptop slowed down during it. Over three sittings (the others
plugged in or less throttled) the verdicts that held every time:

* **Faster than Linux every time:** null call (1.7-2.3x), clock (2x), 4 KiB read
  (1.4-1.9x), signal (2.7-3.5x), mmap (1.5-1.7x), `pipe1` (1.65x), `futex1`
  (2.1x), pipe bandwidth (5-6x).
* **Slower every time:** `open` (6.5-8x) and `stat` (1.7-1.9x).
* **Within the noise** (either way from one sitting to the next): the locked
  call, the page fault, `fork`, `exec`. The best Linux run of a quiet sitting
  had `fork` at 79 us and `exec` at 117 us against 105 and 175 here.

For a clean table: power on the mains, nothing else running, then
`python tests/bench/run_bench.py --mitigations-off`.

## What made the difference

Measured first (`before`: the kernel of commit 3c9f14b), then changed:

| Change | Where | What it bought |
|---|---|---|
| `wait()` slept 10-20 ms between looks at its child; a child's end now wakes it | `sys/task.c` `task_exit`, `sys/process.c` `wait_for`, `sys_wait` | `fork`+`wait` 14.7 ms -> 0.1 ms. Every shell command, pipeline and `make` waited up to 20 ms per child |
| System calls by `syscall`/`sysret` instead of `int 0x80`/`iretq` (`int 0x80` still works) | `core/usermode.asm`, `core/gdt.c` (user data before user code in the GDT, for SYSRET) | the null call 223 -> about 55 ns |
| Each core's data behind GS (`swapgs` on every way in from ring 3 and out); `cpu_index()` was an RDTSCP (30-40 cycles), several per system call | `core/percpu.inc`, every entry stub, `sys/smp.c` | locked calls 488 -> about 140 ns |
| `memcpy`/`memset`/`memmove`: `rep movsq`/`rep stosq` (and `movsb`/`stosb` for the last 0-7 bytes) instead of byte loops, in the kernel and the C library. Quad words, not all bytes: as fast on the hardware, and QEMU's TCG, which repeats string instructions an element at a time, drew the desktop 1.5-2x slower with `movsb` | `lib/string.c`, `drivers/memory.c`, `userspace/lib/string.c` | 4 KiB read 3.4 -> 0.37 us; every page zeroed, every pipe, every frame |
| The clock from the TSC (rate from the hypervisor, CPUID 0x15, or PIT channel 2), not by counting timer interrupts | `drivers/timer.c` | under WHPX the old clock fell 30% behind (interrupts arrive late or merged); `uptime` and every timeout are right now |
| Programs read the clock themselves (`rdtsc` and one multiply, as Linux's vDSO); one `SYSTEM_CLOCK` call gives the rate | `userspace/lib/os.c`, `SYSTEM_CLOCK` | 207 -> 11 ns |
| The page allocator hands out the pages freed last first (cache-hot; under a hypervisor already backed by the host) | `drivers/physmem.c` | page fault 18.9 -> about 1.6 us |
| Pipes: a 64 KiB ring copied in at most two `memcpy`s (was 16 KiB, a byte and a `%` at a time) | `sys/pipe.c` | pipe bandwidth |
| `bklstat`'s hold times (two TSC reads on every take of the kernel lock) only from `bklstat reset` on | `sys/smp.c` | locked calls |

## Read this before quoting a number

* **These are microbenchmarks of the kernel's paths**, the kind lmbench measures.
  They say nothing about what Linux is far ahead in: drivers, file systems
  under load, many cores, memory pressure, networking at speed.
* **Terminal OS has no Spectre/Meltdown mitigations at all.** Linux with
  `mitigations=off` is the fair comparison for raw paths; the default column is
  what users run.
* **The pipe and futex round trips** between cores are a hypervisor effect:
  under WHPX an interrupt between cores costs tens of microseconds, and Linux
  wakes the other side on another core. On bare metal Linux does them in a few
  microseconds. `pipe1` and `futex1` (both on one core) are the fair ones.
* **The clock** on Terminal OS counts milliseconds; Linux's `clock_gettime` gives
  nanoseconds (and reads a seqlock and the Hyper-V page).
* **Where Linux is still faster**: `open` (Terminal OS reads a file of up to 1 MiB
  whole when it is opened, and there is no page cache), `stat` (no cache of
  path lookups: every one walks the directories), `fork`/`exec` (a little).
  A page cache and a directory entry cache are the next work.
* **Only in a VM so far.** On the laptop itself (`bench` is on the stick) the
  numbers will differ, Linux's too.
