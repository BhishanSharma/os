# Known issues and next steps

Found while reading the code for the documentation. Items that have been dealt with
move to the "Fixed" section below so you can see what changed and where.

## Open problems

1. **The "C compiler" is a stub.** It only understands `main` with `printf("...")` and
   `return N`. Tokenizing handles more than the code generator does.
2. **FAT32:** long names are ASCII only (other characters show as `?`); `ls` shows at
   most 128 entries, `tree` 32; `cat` refuses files over 1 MB. FAT32 volumes cannot
   rename (`mv` says so) and have no owners: there the home-folder rule decides.
3. **System calls read program memory directly.** After `user_range_ok` the kernel
   dereferences the pointer itself, so SMAP guards everything except the system call
   window (`user_access_begin`/`user_access_end` around `syscall_dispatch`). Narrower
   `copy_from_user`/`copy_to_user` helpers would close that window too.
4. **ext3:** a file deleted while a program still reads it (or has it mapped) is read
   from freed blocks; Linux keeps such a file until it is closed. Files are written whole
   at `close`, as on FAT32, so the largest file is 4 GB.
5. **Host unit tests under Docker Desktop:** AddressSanitizer can die at start ("DEADLYSIGNAL"
   over and over) under 32-bit mmap randomisation. `setarch -R` (the Makefile's NOASLR)
   needs `docker run --security-opt seccomp=unconfined ...`.

### A forked program can see its parent's writes, when a thread is writing

`vmtest`'s "fork while a thread writes on another core" fails about once in ten
runs under QEMU (two VMs at once: 10 of 103 runs before the desktop work of
December 2026, 9 of 103 after it), so the system test `kernel` fails now and
then. `vm_fork` makes the pages read-only and flushes the other cores' TLBs, but
somewhere a write of the parent's thread still reaches the shared page. The
cause is not found. Programs that fork with one thread are not affected.

### Time & Keyboard: what it does not do

Summer time has rows of its own in the list; it does not start by itself. The
German and French keys that are dead keys elsewhere (^, `, ´) give their
character at once. Letters outside ASCII work in the desktop's text fields and
TextEdit, not in Terminal, the text console or file names on FAT32.

### No system updates

A new version is installed by writing the USB stick again. Updates from the
network need a signing key, a place that serves them and a way back to the old
version when the new one does not start.

## Fixed

### Three ways a program could get around or stop the kernel (fixed)

* A sandboxed app without the network could still download through the kernel's own
  shell (`kcommand("download ...")`). `kcommand` now returns `SYSERR_PERM` in a sandbox.
* A debug trap (a program can set EFLAGS.TF itself) took the big kernel lock and never
  gave it back, which froze the other cores. `exception_handler` now leaves the lock.
* Appending to a file of more than 2 GiB made `file_grow` double a 32-bit size to 0 and
  loop forever with the lock held. It now fails with `SYSERR_NOMEM`.

System tests: `attack` and `user` (`user/programs/attack.c`).

### SMAP, and kernel mappings on other cores (fixed)

SMAP is on where the CPU has it: the kernel can touch program memory only during a
system call; every interrupt and exception stub turns EFLAGS.AC off (a program can set
it), and `schedule` gives each task its own AC back. A stray access panics with
"SMAP: the kernel touched program memory ... outside a system call". `map_page`,
`unmap_page` and `map_large_page` now call `tlb_shootdown(0)` (every core) when they
change or remove an entry that was there.

### TLB entries left on other cores (fixed)

`munmap`, copy-on-write faults and `fork` ran `invlpg` only on the calling core, so a
sibling thread on another core could keep using a page after it was freed and handed
to another program. `tlb_shootdown(root)` now interrupts every core running that
address space (vector 0x42) and waits until each has reloaded CR3; cores spinning for
the kernel lock with interrupts off answer by polling.

### A system call's buffer unmapped while it waited (fixed)

Blocking calls let go of the kernel lock, so another thread could `munmap` a buffer the
call had already checked; the kernel then faulted in ring 0 and panicked. Kernel faults
on program addresses now page the memory in, or put a scratch page there, let the call
finish and end the program with exit code 139.

### Networking stopped at ICMP (fixed)

DHCP, DNS, TCP, HTTP and HTTPS (BearSSL) now work; see [NETWORKING.md](NETWORKING.md).

### NIC receive ring and missing transmit path (fixed)

`rtl8139.c` had no way to send, never read the MAC, and its receive code was wrong for packets
that cross the end of the 8 KiB ring: the chip was configured with the WRAP bit **off** (it wraps
at 8192), but the code wrapped at 8192+16 and copied the second half from the wrong place. The
card is now in WRAP mode (the chip writes a packet contiguously past the end of the ring; the
buffer has 1536+16 bytes of slack for that), the ring is walked with `CR.BUFE`, a corrupt header
restarts the receiver instead of reading garbage, and the per-packet `kprintf` that spammed the
shell is gone. Added `rtl8139_send()` (four TX descriptors, interrupt-safe), `rtl8139_get_mac()`,
packet counters and an RX callback. `memcpy`/`memcmp` were added to `string.c` and declared next
to `memset` in `string.h`.

### Outdated `help` (fixed)

`help` listed `exec`, `load` and `elfinfo` (not implemented) and omitted 16 real commands. It now lists all 37 commands the shell dispatches, grouped as in SHELL.md.

### Kernel image almost out of mapped memory (fixed)

`kernel_main()` used to map a hard-coded `0x100000-0x120000` (128 KiB) while the image was
about 120 KiB, so adding code silently pushed `.bss` or the boot stack outside the mapped
range (triple fault, no message). Now `linker.ld` places every section explicitly and exports
`kernel_start`/`kernel_end`; `kernel_main()` maps exactly that range. The linker also
`ASSERT`s that the image stays below the heap at 2 MiB, so overgrowth is a build error
instead of a boot loop, and `make size` reports the remaining headroom (about 900 KiB).
Verified by padding the kernel with 800 KB of data/bss: it boots, while the old code
triple-faulted.

### No CPU exception handlers (fixed)

Any fault used to be a triple fault: QEMU reset with no message. Now:

* `core/exc_stubs.asm` has stubs for vectors 0-31 (normalising the error code), and
  `core/exceptions.c` prints a red **panic screen**: vector, mnemonic, decoded cause (page
  fault flags and `CR2`, GP selector / "IDT vector N has no handler"), `RIP`/`RSP`/`RFLAGS`, all
  general registers, `CR0/CR3/CR4`, the top of the stack and the `addr2line` command to find
  the code. `#DB`/`#BP` just report and resume. `kpanic("msg")` gives the same screen for
  "can't happen" bugs in kernel code.
* The panic code writes straight to VGA and COM1 and uses neither `kprintf` nor the heap, so it
  works even when those are what crashed. All kernel output is now mirrored to COM1 (see
  `-Serial` / `make run`).
* A real GDT with a TSS (`core/gdt.c`) gives `#DF`, NMI and `#MC` their own IST stack.
* The boot stack now has an unmapped **guard page** below it, so a stack overflow faults
  (reported as "KERNEL STACK OVERFLOW") instead of silently corrupting memory. The guard page
  immediately exposed a real bug: `ls` and `tree` kept a `fat32_file_info_t files[32]` (8.6 KB)
  on the old 16 KB stack and had been overflowing it unnoticed. Those arrays now come from
  `kmalloc`, and the boot stack is 32 KB.
* `crash <div0|ud|gp|pf|null|stack|int3|irq|panic>` triggers each case on purpose. All were
  verified in QEMU. Not covered: a fault *before* `idt_init()` runs (first lines of
  `kernel_main`, and the 32-bit boot code, which prints its own `ERR:` codes) still resets;
  `build.ps1 -Log` remains the tool for those.

### Fixed in `0001-source-fixes.patch`

* **Out-of-bounds IDT write (fixed).** `idt_set_entry(0x20 + 0xFF, ...)` wrote vector
   287 into a 256-entry table. The NIC handler was never actually installed at its real
   vector. Now uses `0x20 + rtl8139_get_irq()`.
* **NIC interrupts could hang the PIC (fixed).** QEMU's RTL8139 uses IRQ 11 (slave PIC).
   The cascade line (IRQ2) was never unmasked and the NIC stub only sent EOI to the
   master. `enable_irq()` now unmasks the cascade for IRQ 8-15 and the stub EOIs both PICs.
* **Misaligned stack in interrupt stubs (fixed).** The stubs called C with `rsp`
   misaligned by 8, which can crash on SSE instructions emitted for varargs code such as
   `kprintf`. Each call is now wrapped in `sub rsp, 8` / `add rsp, 8`.
* **Implicit declarations (fixed).** `enable_irq` and `rtl8139_probe_init` were
    called without prototypes. Added `drivers/pic.h` and fixed includes.
* **Red zone (fixed in Makefile).** Interrupt handlers corrupt the 128-byte red zone
    below `rsp` that leaf functions may use. The build now passes `-mno-red-zone`.

## Smaller things

* `pic_remap()`: variables `a1`/`a2` unused; `enable_irq()` lives in `keyboard.c`.
* Splash text says "Terminmal OS" in the source in this snapshot (typo).
* ATA driver polls the status register forever (no timeouts) and handles only the primary
  master drive.
* `isr_timer(registers_t regs)` takes a struct by value, which copies stack garbage.
  It should take no arguments.
* Linker warning "LOAD segment with RWX permissions": cosmetic for now. `linker.ld` now has
  separate `.text`/`.rodata`/`.data`/`.bss` sections, but they share one RWX segment; use
  `PHDRS` plus page-aligned sections and per-segment page flags in `paging.c` for real W^X.
* Remaining compiler warnings (`make` output): unused variables, signed/unsigned comparisons,
  a `const` discard at `shell.c:507`. Fix them, then enable `make WERROR=1` in CI.
* `buildenv/Dockerfile` runs `apt-get upgrade -y`, so images are not reproducible, and the
  base image is a third-party image. Pin it by digest, or build your own cross-compiler stage.

## Ideas, roughly in order of payoff

1. Read the memory size from the Multiboot2 info instead of hard-coding it.
2. Table-driven shell commands (`{name, help, handler}`), so `help` can never drift.
3. NIC transmit + ARP, then UDP, then a tiny TCP.
4. Make the compiler real: expressions, locals, `if`/`while`, functions.
5. Userspace: ring 3 segments in the GDT, a syscall gate, ELF loader (the `exec` placeholder in `help`).
