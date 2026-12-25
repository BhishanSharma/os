# Terminal OS

A hobby operating system for x86_64, written from scratch in C and NASM.
It boots with its own UEFI loader on real laptops and in VMs, runs on every
CPU core, and starts programs in ring 3, each in its own address space with
threads, `fork`/`exec` and shared memory. On top sit a graphical desktop (a
window server with GPU-drawn glass on Intel graphics, a login window and apps
such as Finder, Terminal, Paint, Music and Video), a shell, FAT32 on NVMe,
and a network stack with Wi-Fi, TCP and HTTPS.

## Quick start

You need **Docker** (to build), **QEMU** (to run) and **Git**.
Full instructions for Windows, Linux and macOS are in [docs/SETUP.md](docs/SETUP.md).

```bash
git clone https://github.com/BhishanSharma/os.git
cd os

docker build buildenv -t myos-buildenv                  # once
docker run --rm -v "$PWD":/root/env myos-buildenv make build-x86_64
```

On Windows (PowerShell) one script does everything, including creating the
test disk and launching QEMU:

```powershell
.\build.ps1
```

The USB stick image ends up at `dist/x86_64/terminalos.img` (`make iso` still builds the old GRUB ISO, for virtual machines without UEFI).

## What works

| Area           | Status                                                                           |
| -------------- | -------------------------------------------------------------------------------- |
| Boot           | Its own UEFI loader (`loader/`, TERMOS.EFI): reads the kernel and the gzipped RAM disk, keeps the firmware's screen mode, leaves the firmware and starts the kernel in long mode with Multiboot2-style boot information. `install` puts it on the SSD and adds "Terminal OS" to the firmware's boot menu (F12) through UEFI runtime services; press S at boot for one CPU core |
| Display        | Framebuffer console (BIOS and UEFI) or VGA text, boot screen, status bar, 8 themes, scrollback; output mirrored to COM1; `resolution`/`font`, follows the VirtualBox window |
| Mouse          | PS/2 mouse with wheel (and VirtualBox mouse integration): pointer, wheel scrolls the output, drag to select, Ctrl+C copies the selection, Ctrl+V pastes; programs read it with `getmouse` (try `paint`) |
| Exceptions     | Handlers for CPU vectors 0-31, panic screen with register dump, stack guard page  |
| Input          | PS/2 keyboard and mouse; USB keyboards and mice (xHCI driver); I2C laptop touchpads (HID over I2C, Precision Touchpad gestures: tap to click, two-finger scroll, press-and-drag to select); command history, arrow keys |
| Real hardware  | Boots from a USB stick on UEFI laptops: falls back to the local APIC timer when the PIT gives no interrupts, reads the hardware clock as local time (as Windows keeps it), assigns PCI addresses the firmware left out, reads ACPI tables |
| Memory         | A higher-half kernel: every program has the whole lower half (128 TiB) of its own address space; the kernel, a direct map of all RAM and the device registers are in the upper half. A kernel heap (`kmalloc`, up to 1 GiB) and every other page of RAM for programs, so all of the RAM is used |
| CPU cores      | SMP: the other cores are started from the ACPI MADT (INIT-SIPI-SIPI, a real-mode trampoline at 0x8000) and run user programs in parallel; the kernel runs under one big lock, released while it waits. `cpus` shows them; safe mode (S at boot, `nosmp`) keeps one |
| Power          | ACPI through [uACPI](https://github.com/uACPI/uACPI) (MIT, vendored in `infrastructure/third_party/uacpi`), which runs the firmware's AML: `shutdown` and the power button switch off (S5); the battery (charge, health, time left) and charger are read through the embedded controller, shown in the status bar and by `battery`. ACPI events are polled from the idle loop |
| Interrupts     | 8259 PIC for legacy devices, plus PCI MSI / MSI-X through the local APIC for USB (xHCI), NVMe and Intel Wi-Fi (`interrupts` counts them); the timer polls stay as a backstop |
| Desktop        | `windowserver` composites the programs' shared-memory windows, with the Rail, Launcher and Dock; `loginwindow` signs you in; apps live in `apps/` (see [docs/APPS.md](docs/APPS.md)); on Intel Gen12 graphics the blur and fades run on the GPU ([docs/GPU.md](docs/GPU.md)) |
| User space     | Programs run in ring 3, each with its own address space; preemptive multitasking with background jobs (`&`, `jobs`, `ps`, `fg`, `kill`); system calls (`int 0x80`) including `spawn`/`wait`, a small C library; the shell itself is a user program started at login; faults, Ctrl+C and `kill` end only the program. See [docs/USERSPACE.md](docs/USERSPACE.md) |
| Power          | Sleep: the power button, closing the lid, `suspend` or the menu's Sleep switch the screen off and pause the programs; the power button, opening the lid or any key wake it. Shut Down and Restart are in the Terminal OS menu (`shutdown`, `reboot`) |
| Storage        | NVMe SSDs (polled or MSI-X, GPT/MBR partitions), ATA PIO, and the RAM disk loaded at boot. A VFS with mounts and real paths (`/A/B/C.TXT`, `..`, across mounts); FAT32 read/write with long file names (VFAT, up to 255 characters, case kept, Windows-compatible `~1` aliases), and ext2/ext3 (Linux's) with its journal: a crash or power cut leaves every change done or not done, never half way, and files have owners and Unix permissions (`ls -l`, `chmod`, `chown`, `mv`). Booted from a USB stick of more than 1.2 GB, the first start makes an ext3 data partition in the stick's free space (from 1 GiB to the end) that becomes `/`: files, accounts and Wi-Fi settings survive reboots, and writing a new image to the stick keeps them. On a laptop, a FAT32 partition labelled TERMINALOS (made in Windows) takes that role instead; every other partition is read-only |
| Users          | Login prompt, root and normal accounts (`useradd`, `passwd`, `su`), salted password hashes, users may only change files in their home folder |
| Shell          | ~30 commands (files, memory, disk, themes), see [docs/SHELL.md](docs/SHELL.md)   |
| Editor         | Line-based text editor (`edit <file>`)                                           |
| Scripts        | Shell scripts with variables (`sh <file>`)                                       |
| C subset       | `compile <file.c>` runs a tiny C subset on a stack VM (`printf` of a literal, `return N`) |
| Networking     | RTL8139 / RTL8168 / Intel e1000 and Wi-Fi; DHCP, DNS, `ping`; TCP with 16 connections at once, retransmission (with backoff and fast retransmit), windows, listening sockets; `download` over HTTP or HTTPS (BearSSL TLS 1.2); socket system calls for programs (`fetch`, `httpd` web server); see [docs/NETWORKING.md](docs/NETWORKING.md) |
| Wi-Fi          | Intel AX101/AX201/AX211 ("So" family, iwlwifi firmware loaded from the RAM disk): scans, joins open and WPA2-Personal (AES) networks, then serves the network stack like an Ethernet card (DHCP, ping, DNS, HTTPS downloads). The WPA2 handshake is in `net/wpa.c`; the card encrypts. The joined network is saved in `/WIFI.CFG` and rejoined at boot and after a drop. Legacy 802.11a/g rates for now (up to 54 Mbit/s). Other chips: detection only (`wifi` names them) |
| Sound          | Intel High Definition Audio (also the "smart sound" DSP controllers, used as plain HDA): codec graph walk from the speaker/headphone pins to a DAC, 48 kHz 16-bit stereo DMA playback; `beep`, `play` for WAV files (resampled), `volume`; programs stream sound through a system call |
| Video          | `video <file.mpg>`: MPEG-1 video with MP2 sound, decoded by [pl_mpeg](https://github.com/phoboslab/pl_mpeg) (MIT, `infrastructure/third_party/pl_mpeg`) in a user program, scaled to the screen, sound in sync; the file is read from disk as it plays. Space pauses, Left/Right seek 10 s. Convert any video on a PC: `ffmpeg -i in.mp4 -c:v mpeg1video -q:v 4 -c:a mp2 -b:a 192k -f mpeg out.mpg` |

See [docs/KNOWN-ISSUES.md](docs/KNOWN-ISSUES.md) for the honest list of rough edges.

## Documentation

| Doc                                      | What's in it                                              |
| ---------------------------------------- | --------------------------------------------------------- |
| [docs/SETUP.md](docs/SETUP.md)           | Set up a build environment (Windows / Linux / macOS)      |
| [docs/APPS.md](docs/APPS.md)             | Writing a desktop app (and [CONTRIBUTING.md](CONTRIBUTING.md)) |
| [docs/DEVELOPING.md](docs/DEVELOPING.md) | Daily workflow, debugging, adding commands and drivers    |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Boot flow, memory map, interrupts, source layout       |
| [docs/SHELL.md](docs/SHELL.md)           | Every shell command, editor keys, scripting, C subset     |
| [docs/USERSPACE.md](docs/USERSPACE.md)   | User programs: running them, writing your own, how ring 3 works |
| [docs/KNOWN-ISSUES.md](docs/KNOWN-ISSUES.md) | Bugs, limits and ideas for what to do next            |
| [docs/NETWORKING.md](docs/NETWORKING.md) | Network stack roadmap (towards `download <url>`)          |
| [docs/PERFORMANCE.md](docs/PERFORMANCE.md) | Microbenchmarks against Linux on the same VM (`tests/bench`), and what is still slower |

## Everyday commands

```text
make help            list every target
make build-x86_64    build the USB image      (inside Docker)
make DEBUG=1 ...     build with debug symbols
make disk            create disk.img          (host: needs dosfstools + mtools)
make run             boot in QEMU             (host)
make debug           boot paused for gdb      (host)
make clean
make test            unit tests (network, TCP, WPA2) and the system tests' disks (inside Docker)
make test-os         system tests: boots it in QEMU and checks boot, files, programs,
                     crashes, NVMe, video and sound, install, HTTPS, BIOS boot (host)
```

## Hardware (real or virtual)

x86_64 CPU, BIOS or UEFI boot, PS/2 keyboard (QEMU and most laptops provide one). Files live on
an IDE/ATA disk if there is one, otherwise on a 40 MiB FAT32 RAM disk that GRUB loads from the
boot medium (changes are lost at reboot; files for it go in `targets/x86_64/ramdisk/`). The ISO boots both ways; the console is drawn into the framebuffer GRUB
provides (Terminus 8x16 font, scaled up on large screens, as many columns and rows as fit), falling
back to 80x25 VGA text mode without one. Network: RTL8139 (QEMU), Intel PRO/1000 e1000 (VirtualBox,
QEMU `-device e1000`) or RTL8168/8111 (most PCs; not yet tested on hardware).
QEMU is the supported way to run it; `.\build.ps1 -Uefi` boots it with UEFI firmware.

**VirtualBox.** Create a VM (type "Other/Unknown (64-bit)", 512 MB RAM, BIOS or EFI), attach
`dist\x86_64\kernel.iso` as an optical drive, and keep the default network card (Intel PRO/1000 MT
Desktop, NAT). Turn on "Hardware Clock in UTC Time" (`VBoxManage modifyvm <vm> --rtc-use-utc on`),
or the clock is 5:30 ahead. After a rebuild, just restart the VM: the ISO is replaced in place.
Resize the VM window and the console follows: the OS asks VirtualBox's guest device for the window
size (what Guest Additions do) and switches the screen mode, so a bigger window means more rows and
columns (View > Auto-resize Guest Display must be on; give the VM 64 MB of video memory). Under QEMU
or anywhere else, `resolution 1280x800` changes the mode by hand and `font 1`..`font 4` the text size.

To try a real UEFI PC: write `dist\x86_64\terminalos.img` to a USB stick in DD/raw mode (e.g. Rufus
"DD Image"), turn off Secure Boot (the loader is unsigned) and boot from USB (F12 on Acer
laptops). To keep it: run `install` (as root). It lists the SSD's partitions and installs on
one you pick: a FAT32 partition labelled TERMINALOS (your files on it are kept) or an empty,
never-formatted one (it formats it). Windows' partitions are never offered. It then adds
"Terminal OS" to the end of the PC's boot menu, so Windows stays the default; `bootmenu`
lists the entries. Make the partition in Windows' Disk Management first (Shrink C:, New
Simple Volume).

Without installing, the stick keeps your files itself: on the first start it adds an ext3
partition ("TERMOS DATA") after the first GiB and makes it `/`, with the system files at
`/SYS`. Homes are private to their user (`drwx------`), `/TMP` is everyone's, and only root
reads `/PASSWD`. Windows does not show that partition; Linux mounts it as ext3.

---

Made with coffee and stubbornness.


### HTTPS downloads

ACPI uses uACPI, vendored in `infrastructure/third_party/uacpi` (MIT licence, version in `infrastructure/third_party/uacpi/VERSION`) and compiled into the kernel.

The shell `download` command supports HTTPS using BearSSL TLS 1.2 with SNI and X.509 validation. The Docker build environment fetches upstream BearSSL and cross-builds its static library.
