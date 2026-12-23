#!/bin/sh
# The Linux side of the benchmark: a stock Alpine "virt" kernel and an
# initramfs whose only program is bench (userspace/programs/bench.c built for
# Linux, statically, as /init). Run in Docker by tests/bench/run_bench.py:
#
#   docker run --rm -v "$PWD":/src alpine:3.20 sh /src/tests/bench/build-linux.sh
#
# Output: build/bench/linux/vmlinuz and build/bench/linux/initramfs.cpio.gz
set -eu
OUT=/src/build/bench/linux
mkdir -p "$OUT"
apk update -q && apk add -q gcc musl-dev linux-headers cpio >/dev/null

# The kernel, as Alpine ships it (not installed: only its image is needed).
cd /tmp
apk fetch -q linux-virt
tar -xzf linux-virt-*.apk boot/vmlinuz-virt 2>/dev/null
cp boot/vmlinuz-virt "$OUT/vmlinuz"
tar -xzf linux-virt-*.apk .PKGINFO 2>/dev/null
grep '^pkgver' .PKGINFO | sed 's/pkgver = /linux-virt /' > "$OUT/version.txt"

# /init = bench.
rm -rf /tmp/root && mkdir -p /tmp/root
gcc -O2 -static -pthread -o /tmp/root/init /src/userspace/programs/bench.c
cd /tmp/root
find . | cpio -o -H newc 2>/dev/null | gzip -9 > "$OUT/initramfs.cpio.gz"
echo "linux: $(cat "$OUT/version.txt"), initramfs $(wc -c < "$OUT/initramfs.cpio.gz") bytes"
