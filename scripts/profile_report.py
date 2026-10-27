#!/usr/bin/env python3
"""profile_report.py - tables from an HT2_PROFILE file (src/host/profiler.c).

    scripts/profile_report.py PROFILE [--bin build-aarch64/ht2] [--top 40]

--bin must be the unstripped binary of the build that ran: the PortMaster port
ships build-aarch64/ht2.aarch64, stripped from build-aarch64/ht2 (keep that
one). Addresses in other modules (libc, the GL driver) are shown per module,
since their symbols are on the device.

What it prints:
  - CPU per thread (samples are CPU time: a thread is only sampled while it runs)
  - per busy thread, the functions the samples landed in (self time)
  - for the main thread, the lifted guest function it was in (g_cur_func),
    which names the game code behind time spent in shims, libc or the driver
  - for the main thread's samples outside ht2, the caller in ht2 (aarch64 LR)
"""
import argparse
import bisect
import collections
import json
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_symbols(binary):
    nm = shutil.which("nm") or shutil.which("llvm-nm")
    out = subprocess.run([nm, "-n", "--defined-only", binary], capture_output=True,
                         text=True, check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[1] in "tTwW" and not p[2].startswith("$"):
            addrs.append(int(p[0], 16))
            names.append(p[2])
    return addrs, names


def load_guest_names():
    try:
        with open(os.path.join(ROOT, "work", "names.json")) as f:
            raw = json.load(f)
        return {int(k, 16) if isinstance(k, str) else int(k): v for k, v in raw.items()}
    except (OSError, ValueError, AttributeError):
        return {}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("--bin", default=os.path.join(ROOT, "build-aarch64", "ht2"))
    ap.add_argument("--top", type=int, default=40)
    a = ap.parse_args()

    addrs, names = load_symbols(a.bin)
    exe = os.path.basename(a.bin)
    guest = load_guest_names()

    def sym(loc):
        mod, _, off = loc.rpartition("+")
        if mod.startswith("ht2"):
            i = bisect.bisect_right(addrs, int(off, 16)) - 1
            return names[i] if i >= 0 else "ht2:?"
        return "[%s]" % mod

    def gname(cur):
        v = int(cur, 16)
        if v == 0:
            return "(none)"
        n = guest.get(v)
        return "sub_%08X%s" % (v, " [%s]" % n if n else "")

    pid, threads, samples = None, {}, []
    with open(a.profile) as f:
        for line in f:
            p = line.split()
            if not p or p[0] == "#":
                continue
            if p[0] == "pid":
                pid = int(p[1])
            elif p[0] == "thread":
                threads[int(p[1])] = " ".join(p[2:])
            elif p[0] == "s" and len(p) >= 5:
                samples.append((int(p[1]), p[2], p[3], p[4]))
    if not samples:
        sys.exit("no samples in %s" % a.profile)
    if exe != "ht2" and not exe.startswith("ht2"):
        print("note: --bin %s does not look like ht2" % a.bin)

    N = len(samples)
    per_thread = collections.Counter(s[0] for s in samples)
    print("%d samples. CPU per thread (share of all samples):" % N)
    for tid, c in per_thread.most_common():
        tag = " (main)" if tid == pid else ""
        print("  %5.1f%%  %6d  %s%s" % (100 * c / N, tid, threads.get(tid, "?"), tag))

    def table(title, counter, total, top):
        print("\n== %s" % title)
        for k, c in counter.most_common(top):
            print("  %5.1f%%  %s" % (100 * c / total, k))

    for tid, c in per_thread.most_common():
        if c < 0.05 * N:
            continue
        mine = [s for s in samples if s[0] == tid]
        name = "%s %d%s" % (threads.get(tid, "?"), tid, " (main)" if tid == pid else "")
        table("%s: self, by function (share of this thread)" % name,
              collections.Counter(sym(s[2]) for s in mine), len(mine), a.top)
        mods = collections.Counter(s[2].rpartition("+")[0] for s in mine)
        table("%s: by module" % name, mods, len(mine), 10)

    main_s = [s for s in samples if s[0] == pid] or samples
    M = len(main_s)
    lifted = sum(1 for s in main_s if sym(s[2]).startswith("sub_"))
    in_ht2 = sum(1 for s in main_s if s[2].startswith("ht2"))
    print("\n== main thread, where the time is: lifted game code %.1f%%, "
          "rest of ht2 (runtime, shims, renderer) %.1f%%, other modules %.1f%%"
          % (100 * lifted / M, 100 * (in_ht2 - lifted) / M, 100 * (M - in_ht2) / M))
    table("main thread: guest function active (g_cur_func), inclusive of shims/libc it called",
          collections.Counter(gname(s[1]) for s in main_s), M, a.top)
    outside = [s for s in main_s if not s[2].startswith("ht2")]
    if outside and any(s[3] != "?+0x0" for s in outside):
        table("main thread, samples outside ht2: module <- caller in ht2 (LR)",
              collections.Counter("%s <- %s" % (sym(s[2]), sym(s[3])) for s in outside),
              M, a.top)


if __name__ == "__main__":
    main()
