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
  - with call chains (a build with -DHT2_FRAME_POINTERS=ON): inclusive time per
    function on the main thread, and with --focus FN its callers and callees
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


def load_base(binary):
    """The profiler writes ht2 PCs as offsets from the module's load base
    (dladdr's dli_fbase). For a PIE that base is the link address 0, for a
    non-PIE executable (the aarch64 build, -no-pie) it is the lowest PT_LOAD
    address, 0x400000, which nm's addresses already include."""
    import struct
    with open(binary, "rb") as f:
        h = f.read(64)
        if h[:4] != b"\x7fELF" or h[4] != 2 or struct.unpack_from("<H", h, 16)[0] != 2:
            return 0  # not a 64-bit ET_EXEC: PIE or shared, offsets are link addresses
        phoff, = struct.unpack_from("<Q", h, 32)
        phentsize, phnum = struct.unpack_from("<HH", h, 54)
        f.seek(phoff)
        ph = f.read(phentsize * phnum)
    loads = [struct.unpack_from("<Q", ph, i * phentsize + 16)[0]
             for i in range(phnum) if struct.unpack_from("<I", ph, i * phentsize)[0] == 1]
    return min(loads) if loads else 0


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
    ap.add_argument("--focus", action="append", default=[],
                    help="function (e.g. sub_005DB5C0): its callers and callees, inclusive")
    ap.add_argument("--tree", type=float, metavar="PCT",
                    help="top-down call tree of the main thread, nodes of at least PCT%%; "
                         "a function already on the path (recursion) is folded into it")
    ap.add_argument("--root", help="with --tree: start the tree at this function")
    a = ap.parse_args()

    addrs, names = load_symbols(a.bin)
    base = load_base(a.bin)
    exe = os.path.basename(a.bin)
    guest = load_guest_names()

    def sym(loc):
        mod, _, off = loc.rpartition("+")
        if mod.startswith("ht2"):
            i = bisect.bisect_right(addrs, int(off, 16) + base) - 1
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
                chain = tuple(p[6:]) if len(p) > 5 and p[5] == "|" else ()
                samples.append((int(p[1]), p[2], p[3], p[4], chain))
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


    # Call chains: the PC's function, then one per return address (minus one,
    # so a call at the end of a function is not taken for the next one).
    chained = [s for s in main_s if s[4]]
    if not chained:
        return
    def retsym(loc):
        mod, _, off = loc.rpartition("+")
        return sym("%s+%x" % (mod, int(off, 16) - 1))
    def label(fn):
        if fn.startswith("sub_"):
            try:
                n = guest.get(int(fn[4:], 16))
            except ValueError:
                n = None
            if n:
                return "%s [%s]" % (fn, n)
        return fn
    stacks = [[sym(s[2])] + [retsym(r) for r in s[4]] for s in chained]
    C = len(stacks)
    incl = collections.Counter()
    for st in stacks:
        for fn in set(st):
            incl[fn] += 1
    print("\n== main thread, inclusive (%d samples with a call chain, %.0f%% of main)"
          % (C, 100 * C / M))
    for fn, c in incl.most_common(a.top):
        print("  %5.1f%%  %s" % (100 * c / C, label(fn)))
    for focus in a.focus:
        callers, callees, n = collections.Counter(), collections.Counter(), 0
        for st in stacks:
            if focus not in st:
                continue
            n += 1
            i = st.index(focus)          # innermost occurrence
            callees[st[i - 1] if i > 0 else "(self)"] += 1
            j = len(st) - 1 - st[::-1].index(focus)   # outermost occurrence
            callers[st[j + 1] if j + 1 < len(st) else "(top)"] += 1
        print("\n== %s: %.1f%% inclusive" % (label(focus), 100 * n / C))
        print("  callers (of the outermost call):")
        for fn, c in callers.most_common(10):
            print("    %5.1f%%  %s" % (100 * c / C, label(fn)))
        print("  callees (from the innermost call), inclusive:")
        for fn, c in callees.most_common(25):
            print("    %5.1f%%  %s" % (100 * c / C, label(fn)))
    if a.tree is not None:
        tree = {}
        for st in stacks:
            path = []
            for fn in reversed(st):          # outermost first
                if fn in path:               # recursion: stay at the first occurrence
                    path = path[:path.index(fn) + 1]
                    continue
                path.append(fn)
            if a.root:
                if a.root not in path:
                    continue
                path = path[path.index(a.root):]
            node = tree
            for fn in path:
                ent = node.setdefault(fn, [0, {}])
                ent[0] += 1
                node = ent[1]
        lim = a.tree * C / 100
        print("\n== main thread, top-down (nodes >= %.1f%%; %% of chained samples)" % a.tree)
        def walk(node, depth):
            for fn, (c, kids) in sorted(node.items(), key=lambda kv: -kv[1][0]):
                if c < lim:
                    continue
                selfc = c - sum(k[0] for k in kids.values())
                print("  %5.1f%% %5.1f%%  %s%s" % (100 * c / C, 100 * selfc / C,
                                                  "  " * depth, label(fn)))
                walk(kids, depth + 1)
        walk(tree, 0)


if __name__ == "__main__":
    main()
