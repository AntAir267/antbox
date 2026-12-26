#!/usr/bin/env python3
"""Line-level profile of lifted code from RECOMP_TRACE=frametime's <file>.pcs.

The frametime sampler (src/kernel/kernel_frametime.c) counts every sampled host
pc of a running guest thread; <csv>.pcs lists them as `module+0xOFFSET count`.
Pcs in BIN are symbolised (lifted code and the runtime); other modules (libc,
the Vulkan driver) are counted by name.
This turns them into source lines of the generated C (the binary needs -g, as
RelWithDebInfo builds have), with addr2line's inline chain: a pc in an inlined
callee or header helper is reported at the generated line that called it, too.

    python3 tools/perf/pcs_lines.py BIN FT.csv.pcs [--minus EARLIER.pcs] [--top 40]

The sampler rewrites <csv>.pcs every 1024 flips with the counts so far, so a copy
taken during a run and given as --minus leaves only what came after it (a menu's
or a film's loop left out of a gameplay profile).

Prints the hottest generated lines (with their text) and the hottest innermost
lines (header helpers such as MEM32 or fp_push show there). perf-less: the farm's
Ubuntu PCs have perf_event_paranoid 4.
"""
import argparse
import collections
import os
import shutil
import subprocess
import sys


def parse_pcs(path, module=None):
    """[(offset, count)] for pcs in `module` (a file name; None: every one),
    and {other module: count}."""
    out, other = [], collections.Counter()
    with open(path) as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            loc, n = line.split()
            mod, _, off = loc.rpartition("+")
            if module is not None and mod != module:
                other[mod or "?"] += int(n)
                continue
            out.append((int(off, 16), int(n)))
    return out, other


def symbolize(binary, offsets, prog):
    """{offset: [(func, file, line), ...]} innermost first (addr2line -i order)."""
    res = {}
    chunk = 4000
    for i in range(0, len(offsets), chunk):
        part = offsets[i:i + chunk]
        p = subprocess.run([prog, "-a", "-i", "-f", "-e", binary] + ["0x%x" % o for o in part],
                           capture_output=True, text=True, check=True)
        cur = None
        lines = p.stdout.splitlines()
        j = 0
        while j < len(lines):
            l = lines[j]
            if l.startswith("0x"):
                cur = int(l, 16)
                res[cur] = []
                j += 1
                continue
            func = l
            loc = lines[j + 1] if j + 1 < len(lines) else "??:0"
            j += 2
            fn, _, ln = loc.rpartition(":")
            ln = ln.split()[0] if ln else "0"
            res[cur].append((func, fn, int(ln) if ln.isdigit() else 0))
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("binary")
    ap.add_argument("pcs")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--addr2line", default=None)
    ap.add_argument("--minus", default=None, help="an earlier .pcs of the same run")
    a = ap.parse_args(argv)
    prog = a.addr2line or shutil.which("llvm-addr2line-20") or shutil.which("llvm-addr2line") \
        or "addr2line"
    module = os.path.basename(a.binary)
    pcs, other = parse_pcs(a.pcs, module)
    if a.minus:
        before_pcs, before_other = parse_pcs(a.minus, module)
        before = dict(before_pcs)
        pcs = [(o, n - before.get(o, 0)) for o, n in pcs if n > before.get(o, 0)]
        other = collections.Counter({m: n - before_other.get(m, 0) for m, n in other.items()
                                     if n > before_other.get(m, 0)})
    total = (sum(n for _, n in pcs) + sum(other.values())) or 1
    sym = symbolize(a.binary, [o for o, _ in pcs], prog)
    gen = collections.Counter()      # outermost frame in a generated file
    inner = collections.Counter()    # innermost frame
    funcs = collections.Counter()
    for off, n in pcs:
        chain = sym.get(off) or [("??", "??", 0)]
        f0, fn0, ln0 = chain[0]
        inner[(os.path.basename(fn0), ln0, f0)] += n
        outer = chain[-1]
        funcs[outer[0]] += n
        for func, fn, ln in reversed(chain):
            if "/gen/" in fn or os.path.basename(fn).startswith("recomp_0"):
                gen[(fn, ln, func)] += n
                break
    cache = {}

    def text(fn, ln):
        if fn not in cache:
            try:
                with open(fn, errors="replace") as f:
                    cache[fn] = f.read().split("\n")
            except OSError:
                cache[fn] = []
        src = cache[fn]
        return src[ln - 1].strip()[:110] if 0 < ln <= len(src) else ""

    print(f"# {total} running samples on guest threads, {len(pcs)} pcs in {module}")
    for mod, n in other.most_common(6):
        print(f"{100.0 * n / total:6.2f}% (in {mod})")
    print("## functions (outermost frame)")
    for (fn), n in funcs.most_common(a.top // 2):
        print(f"{100.0 * n / total:6.2f}% {fn}")
    print("## generated lines (inline chain's outermost generated frame)")
    for (fn, ln, func), n in gen.most_common(a.top):
        print(f"{100.0 * n / total:6.2f}% {os.path.basename(fn)}:{ln} {func}: {text(fn, ln)}")
    print("## innermost lines")
    for (fn, ln, func), n in inner.most_common(a.top):
        print(f"{100.0 * n / total:6.2f}% {fn}:{ln} {func}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
