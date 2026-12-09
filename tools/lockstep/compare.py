#!/usr/bin/env python3
"""Compare two lockstep traces: where did the game's core part?

    python3 tools/lockstep/compare.py A.trace B.trace [--ignore LO-HI ...]
    python3 tools/lockstep/compare.py --info A.trace

A trace is what a run with RECOMP_DEBUG=lockstep=1 writes (src/platform/
lockstep.h, docs/pipeline/lockstep.md): per tick, the hashes of the title's
declared state in 4 KB chunks. Two runs whose game logic did the same thing
tick for tick give the same records. This names the first record where they
do not, with the chunks that differ and their guest addresses, and says
which ticks were not truly lockstepped (the clock ran free, or the state
never settled), since a difference there may be the gate's and not the
game's.

Exit status: 0 the same; 1 they differ (state, tick numbering, or length;
--prefix accepts a shorter trace that matches the other's start);
2 a trace cannot be read or the two hash different ranges.
"""
import argparse
import struct
import sys

MAGIC = b"AXLSTEP1"
FLAG_UNSETTLED = 1
FLAG_FREE = 2
FLAG_POINT = 4


class TraceError(Exception):
    pass


def flag_names(flags):
    out = [n for b, n in ((FLAG_UNSETTLED, "unsettled"), (FLAG_FREE, "free"),
                          (FLAG_POINT, "point")) if flags & b]
    return ",".join(out) if out else "-"


class Trace:
    """A parsed trace: its layout, and its records as (tick, flags, changes)."""

    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            data = f.read()
        if len(data) < 24 or data[:8] != MAGIC:
            raise TraceError(f"{path}: not a lockstep trace")
        self.version, self.chunk, self.mode, n = struct.unpack_from("<4I", data, 8)
        if self.version != 1:
            raise TraceError(f"{path}: trace version {self.version}, this reads 1")
        off = 24
        self.ranges = []
        for _ in range(n):
            if off + 32 > len(data):
                raise TraceError(f"{path}: header cut short")
            va, ln = struct.unpack_from("<2I", data, off)
            name = data[off + 8:off + 32].split(b"\0", 1)[0].decode("ascii", "replace")
            self.ranges.append((va, ln, name))
            off += 32
        # Chunk index -> (range name, guest lo, guest hi).
        self.chunks = []
        for va, ln, name in self.ranges:
            for o in range(0, ln, self.chunk):
                self.chunks.append((name, va + o, va + min(o + self.chunk, ln)))
        self.records = []
        self.truncated = False
        while off < len(data):
            if off + 12 > len(data):
                self.truncated = True
                break
            tick, flags, count = struct.unpack_from("<3I", data, off)
            off += 12
            if off + 12 * count > len(data):
                self.truncated = True
                break
            changes = []
            for _ in range(count):
                idx, h = struct.unpack_from("<IQ", data, off)
                off += 12
                if idx >= len(self.chunks):
                    raise TraceError(f"{path}: chunk {idx} past the {len(self.chunks)} declared")
                changes.append((idx, h))
            self.records.append((tick, flags, changes))

    def layout(self):
        return (self.chunk, tuple(self.ranges))


def write_trace(path, ranges, records, mode=1, chunk=4096):
    """Write a trace as lockstep.c does: ranges [(va, len, name)], records
    [(tick, flags, full list of chunk hashes)], each record holding the
    chunks changed since the one before. For tests and tools."""
    with open(path, "wb") as f:
        f.write(MAGIC + struct.pack("<4I", 1, chunk, mode, len(ranges)))
        for va, ln, name in ranges:
            f.write(struct.pack("<2I", va, ln) + name.encode()[:23].ljust(24, b"\0"))
        last = None
        for tick, flags, hashes in records:
            ch = [(i, h) for i, h in enumerate(hashes) if last is None or last[i] != h]
            f.write(struct.pack("<3I", tick, flags, len(ch)))
            for i, h in ch:
                f.write(struct.pack("<IQ", i, h))
            last = list(hashes)


def parse_ignore(text):
    lo, sep, hi = text.replace("+", "-+").partition("-")
    if not sep:
        raise argparse.ArgumentTypeError(f"{text}: not LO-HI or VA+LEN")
    lo = int(lo, 0)
    hi = lo + int(hi[1:], 0) if hi.startswith("+") else int(hi, 0)
    if hi <= lo:
        raise argparse.ArgumentTypeError(f"{text}: empty range")
    return lo, hi


def compare(a, b, ignore=(), prefix=False, show=8):
    """Returns (status, lines): status 0 same, 1 different."""
    lines = []
    if a.layout() != b.layout():
        raise TraceError("the traces hash different ranges:\n  A: %s\n  B: %s" % (
            ", ".join(f"{n} 0x{v:08X}+0x{l:X}" for v, l, n in a.ranges),
            ", ".join(f"{n} 0x{v:08X}+0x{l:X}" for v, l, n in b.ranges)))
    skip = {i for i, (_, lo, hi) in enumerate(a.chunks)
            if any(lo < ihi and ilo < hi for ilo, ihi in ignore)}
    sa = [None] * len(a.chunks)
    sb = [None] * len(b.chunks)
    flagged = {"A": [], "B": []}
    n = min(len(a.records), len(b.records))
    for k in range(n):
        ta, fa, ca = a.records[k]
        tb, fb, cb = b.records[k]
        for idx, h in ca:
            sa[idx] = h
        for idx, h in cb:
            sb[idx] = h
        for side, t, fl in (("A", ta, fa), ("B", tb, fb)):
            if fl & (FLAG_FREE | FLAG_UNSETTLED):
                flagged[side].append((t, fl))
        touched = sorted({i for i, _ in ca} | {i for i, _ in cb})
        diff = [i for i in touched if i not in skip and sa[i] != sb[i]]
        if ta != tb or diff:
            lines.append(f"first difference: record {k}, tick A {ta} / B {tb}"
                         f" (flags A {flag_names(fa)}, B {flag_names(fb)})")
            if ta != tb:
                lines.append("  the tick numbers differ: the runs released vblanks"
                             " differently (timing), not only state")
            if diff:
                lines.append(f"  {len(diff)} chunk(s) differ; first {min(show, len(diff))}:")
                for i in diff[:show]:
                    name, lo, hi = a.chunks[i]
                    lines.append(f"    chunk {i:5d}  {name:<12} 0x{lo:08X}-0x{hi:08X}"
                                 f"  A {sa[i]:016x}  B {sb[i]:016x}")
            lines += _flag_note(flagged)
            return 1, lines
    lines.append(f"the same for {n} record(s)" + (f" ({len(skip)} chunk(s) ignored)"
                                                     if skip else ""))
    lines += _flag_note(flagged)
    if len(a.records) != len(b.records) or a.truncated or b.truncated:
        lines.append(f"lengths: A {len(a.records)} record(s){' (cut short)' if a.truncated else ''},"
                     f" B {len(b.records)}{' (cut short)' if b.truncated else ''}")
        if not prefix:
            return 1, lines
    return 0, lines


def _flag_note(flagged):
    out = []
    for side in ("A", "B"):
        f = flagged[side]
        if f:
            free = sum(1 for _, fl in f if fl & FLAG_FREE)
            uns = sum(1 for _, fl in f if fl & FLAG_UNSETTLED)
            out.append(f"  note: {side} has {free} tick(s) whose clock ran free and {uns} that"
                       f" never settled, the first at tick {f[0][0]}: not lockstepped there")
    return out


def info(t):
    lines = [f"{t.path}: mode {t.mode}, {len(t.ranges)} range(s), {len(t.chunks)} chunks"
             f" of {t.chunk}, {len(t.records)} record(s){' (cut short)' if t.truncated else ''}"]
    for va, ln, name in t.ranges:
        lines.append(f"  {name:<12} 0x{va:08X}-0x{va + ln:08X}")
    if t.records:
        lines.append(f"  ticks {t.records[0][0]}..{t.records[-1][0]}")
    free = sum(1 for _, fl, _ in t.records if fl & FLAG_FREE)
    uns = sum(1 for _, fl, _ in t.records if fl & FLAG_UNSETTLED)
    lines.append(f"  flagged: {free} free, {uns} unsettled")
    return lines


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("a")
    ap.add_argument("b", nargs="?")
    ap.add_argument("--info", action="store_true", help="describe A only")
    ap.add_argument("--ignore", action="append", type=parse_ignore, default=[],
                    metavar="LO-HI", help="skip chunks touching this guest range"
                    " (LO-HI or VA+LEN; repeatable)")
    ap.add_argument("--prefix", action="store_true",
                    help="a shorter trace matching the other's start is the same")
    ap.add_argument("--show", type=int, default=8, help="differing chunks listed")
    args = ap.parse_args(argv)
    try:
        a = Trace(args.a)
        if args.info or not args.b:
            print("\n".join(info(a)))
            return 0
        status, lines = compare(a, Trace(args.b), args.ignore, args.prefix, args.show)
    except (TraceError, OSError) as e:
        print(f"compare.py: {e}", file=sys.stderr)
        return 2
    print("\n".join(lines))
    return status


if __name__ == "__main__":
    sys.exit(main())
