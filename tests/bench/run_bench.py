#!/usr/bin/env python3
"""Benchmarks: Terminal OS against Linux on the same virtual machine.

    python tests/bench/run_bench.py                 both, then the comparison
    python tests/bench/run_bench.py --os            Terminal OS only
    python tests/bench/run_bench.py --linux         Linux only
    python tests/bench/run_bench.py --mitigations-off   Linux also with mitigations=off
    python tests/bench/run_bench.py --tcg           without hardware virtualization (slow, not comparable)
    python tests/bench/run_bench.py null pipe       only these tests
    python tests/bench/run_bench.py --os --image=build/bench/baseline.img --label=before
                                                    another stick image, under its own name
    python tests/bench/run_bench.py --compare A.json B.json ...
                                                    saved runs (build/bench/results-LABEL.json) side by
                                                    side, as a Markdown table

Both systems run userspace/programs/bench.c (lmbench-style microbenchmarks) on
QEMU with the same CPU model, cores and memory, with Windows' hypervisor
(WHPX) so the instructions run on the real processor. Linux is Alpine's stock
"virt" kernel (6.6 LTS), as a distribution ships it, with the benchmark as
/init (tests/bench/build-linux.sh, in Docker). Results: build/bench/results.json.

Before: `make build-x86_64` (or build.ps1), and Docker for the Linux side.
"""
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tests", "qemu"))
import run_tests as rt                                    # noqa: E402 (Machine, login, usb_stick)

OUT = os.path.join(ROOT, "build", "bench")
LINUX = os.path.join(OUT, "linux")
CPUS, MEM = 4, "1G"
# A CPU model WHPX runs (not "max" or "host": the hypervisor refuses them) on
# which Linux picks the mitigations it picks on a current Intel laptop
# (Enhanced IBRS, BHI clearing; no page table isolation). Both systems get it.
CPU = "Cascadelake-Server-v5"
LINE = re.compile(r"BENCH (\w+)\s+([0-9.]+) (ns|MB/s)")


def accel(tcg):
    return "tcg" if tcg else "whpx"


def parse(text):
    start = re.search(r'BENCH-START os="([^"]*)"(.*)', text)
    res = {m.group(1): (float(m.group(2)), m.group(3)) for m in LINE.finditer(text)}
    info = {}
    if start:
        info = {"os": start.group(1)}
        info.update({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", start.group(2))})
    return info, res


def run_os(tests, tcg, image=None):
    rt.OUT = OUT
    os.makedirs(OUT, exist_ok=True)
    if image:
        rt.USB_IMG = os.path.abspath(image)
    m = rt.Machine("bench-os", rt.usb_stick(), mem=MEM, cpus=CPUS, nic=False, cpu=CPU, accel=accel(tcg))
    try:
        rt.login(m, 300)
        out = m.run("bench " + " ".join(tests), 900)
    finally:
        m.stop()
    return parse(out)


def build_linux():
    if os.path.exists(os.path.join(LINUX, "vmlinuz")) and os.path.getmtime(os.path.join(LINUX, "initramfs.cpio.gz")) \
            > os.path.getmtime(os.path.join(ROOT, "user", "programs", "bench.c")):
        return
    print("building the Linux side (Docker) ...", flush=True)
    src = ROOT.replace("\\", "/")
    env = dict(os.environ, MSYS_NO_PATHCONV="1")
    subprocess.run(["docker", "run", "--rm", "-v", src + ":/src", "alpine:3.20", "sh",
                    "/src/tests/bench/build-linux.sh"], check=True, env=env)


def run_linux(tests, tcg, extra=""):
    build_linux()
    serial = os.path.join(OUT, "linux%s.serial.txt" % ("-" + extra.split("=")[0] if extra else ""))
    if os.path.exists(serial):
        os.remove(serial)
    # The test names go to /init as arguments (after "--" on the kernel's command line).
    append = "console=ttyS0 quiet " + extra + (" -- " + " ".join(tests) if tests else "")
    cmd = [rt.find_qemu(), "-cpu", CPU, "-accel", accel(tcg), "-smp", str(CPUS), "-m", MEM, "-display", "none",
           "-no-reboot", "-monitor", "none", "-serial", "file:" + serial, "-kernel", os.path.join(LINUX, "vmlinuz"),
           "-initrd", os.path.join(LINUX, "initramfs.cpio.gz"), "-append", append]
    err = open(serial.replace(".serial.txt", ".stderr.txt"), "wb")   # (a pipe nobody reads fills up and stops QEMU)
    p = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.DEVNULL, stderr=err)
    end = time.time() + 900
    text = ""
    while time.time() < end:
        try:
            with open(serial, "rb") as f:
                text = f.read().decode("latin-1").replace("\r", "")
        except FileNotFoundError:
            pass
        if "BENCH-END" in text or p.poll() is not None:
            break
        time.sleep(0.5)
    if p.poll() is None:
        p.kill()
    return parse(text)


def table(results):
    names = [n for n in ("Terminal OS", "Linux", "Linux, mitigations=off") if n in results]
    tests = []
    for n in names:
        for t in results[n][1]:
            if t not in tests:
                tests.append(t)
    head = "%-8s" % "test" + "".join("%24s" % n for n in names)
    if "Terminal OS" in results and "Linux" in results:
        head += "   Terminal OS vs Linux"
    print(head)
    print("-" * len(head))
    wins = 0
    for t in tests:
        row = "%-8s" % t
        unit = None
        for n in names:
            v = results[n][1].get(t)
            if v:
                unit = v[1]
            row += "%24s" % ("%.1f %s" % v if v else "-")
        a = results.get("Terminal OS", ({}, {}))[1].get(t)
        b = results.get("Linux", ({}, {}))[1].get(t)
        if a and b and a[0] > 0 and b[0] > 0:
            faster = b[0] / a[0] if unit == "ns" else a[0] / b[0]   # > 1: Terminal OS is faster
            wins += faster > 1
            row += "   %s" % ("%.2fx faster" % faster if faster >= 1 else "%.2fx slower" % (1 / faster))
        print(row)
    if "Terminal OS" in results and "Linux" in results:
        print("\nTerminal OS is faster in %d of %d tests." % (wins, len(tests)))


def compare(paths):
    """One table from saved runs: build/bench/results-LABEL.json, in the order given."""
    cols, rows = [], []
    for path in paths:
        with open(path) as f:
            saved = json.load(f)
        label = os.path.basename(path)[len("results-"):-len(".json")] if os.path.basename(path).startswith("results-") else path
        for name, run in saved["results"].items():
            cols.append(("%s (%s)" % (name, label) if name == "Terminal OS" else name, run["tests"]))
    for _, tests in cols:
        for t in tests:
            if t not in rows:
                rows.append(t)
    best_linux = [c for c in cols if c[0].startswith("Linux")]
    ours = [c for c in cols if c[0].startswith("Terminal OS")]
    print("| test | " + " | ".join(c[0] for c in cols) + (" | Terminal OS vs best Linux |" if ours and best_linux else " |"))
    print("|---" * (len(cols) + 1 + (1 if ours and best_linux else 0)) + "|")
    wins = 0
    for t in rows:
        cells = []
        unit = None
        for _, tests in cols:
            v = tests.get(t)
            if v:
                unit = v[1]
            cells.append(("%.1f %s" % (v[0], v[1])) if v else "-")
        line = "| %s | %s |" % (t, " | ".join(cells))
        if ours and best_linux:
            a = ours[-1][1].get(t)
            ls = [c[1].get(t) for c in best_linux if c[1].get(t)]
            if a and ls:
                b = (min if unit == "ns" else max)(x[0] for x in ls)
                faster = b / a[0] if unit == "ns" else a[0] / b
                wins += faster >= 1
                line += " %s |" % ("**%.2fx faster**" % faster if faster >= 1 else "%.2fx slower" % (1 / faster))
        print(line)
    if ours and best_linux:
        print("\nTerminal OS (%s) is faster than the faster Linux in %d of %d tests." % (ours[-1][0], wins, len(rows)))


def option(argv, name):
    for a in argv:
        if a.startswith(name + "="):
            return a.split("=", 1)[1]
    return None


def main(argv):
    if "--compare" in argv:
        compare([a for a in argv if not a.startswith("--")])
        return 0
    tcg = "--tcg" in argv
    tests = [a for a in argv if not a.startswith("--")]
    only_os, only_linux = "--os" in argv, "--linux" in argv
    image, label = option(argv, "--image"), option(argv, "--label")
    os.makedirs(OUT, exist_ok=True)
    path = os.path.join(OUT, "results%s.json" % ("-" + label if label else ""))
    results = {}
    if not only_linux:
        print("Terminal OS ...", flush=True)
        results["Terminal OS"] = run_os(tests, tcg, image)
    if not only_os:
        print("Linux ...", flush=True)
        results["Linux"] = run_linux(tests, tcg)
        if "--mitigations-off" in argv:
            print("Linux, mitigations=off ...", flush=True)
            results["Linux, mitigations=off"] = run_linux(tests, tcg, "mitigations=off")
    for n, (info, _) in results.items():
        print("%s: %s" % (n, info))
    print()
    table(results)
    with open(path, "w") as f:
        json.dump({"accel": "tcg" if tcg else "whpx", "cpus": CPUS, "mem": MEM, "when": time.strftime("%Y-%m-%d %H:%M"),
                   "results": {n: {"info": i, "tests": r} for n, (i, r) in results.items()}}, f, indent=1)
    print("\nSaved: " + path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
