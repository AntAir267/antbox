#!/usr/bin/env python3
"""
Narrow guest memory dumps down to the addresses that hold a value.

The runtime's scanner (RECOMP_DEBUG=memscan=<file>, src/kernel/memscan.h)
writes a dump with "dump <path>". Take one, change the value in the game,
take another, and so on; then:

    python3 tools/memscan_diff.py --type u32 a.bin b.bin c.bin \\
        --start 3 --step eq=2 --step decby=1

--start keeps the slots of the first dump holding that value (every slot
without it). Each --step compares one dump with the one before it, in
order; a dump with no step of its own is compared with "changed". Steps:
eq ne lt le gt ge =V (the new dump's value), changed, unchanged, inc, dec,
incby decby =V (the change). Types: u8 u16 u32 s8 s16 s32 f32 (slots aligned
to their size). Floats compare within a relative 1e-6, as the runtime does.

The dumps must cover the same region (the scanner's range when dumped).
"""

import argparse
import json
import math
import struct
import sys
from typing import Dict, List, Optional, Tuple

MAGIC = b"XRMEMDMP"
TYPES = {"u8": "B", "u16": "H", "u32": "I", "s8": "b", "s16": "h", "s32": "i", "f32": "f"}
NEEDS_VALUE = {"eq", "ne", "lt", "le", "gt", "ge", "incby", "decby"}
OPS = NEEDS_VALUE | {"changed", "unchanged", "inc", "dec"}


def read_dump(path: str) -> Tuple[int, bytes]:
    with open(path, "rb") as f:
        head = f.read(16)
        if len(head) != 16 or head[:8] != MAGIC:
            raise ValueError("%s: not a memscan dump" % path)
        base, size = struct.unpack_from("<II", head, 8)
        data = f.read(size)
    if len(data) != size:
        raise ValueError("%s: cut short (%d of %d bytes)" % (path, len(data), size))
    return base, data


def parse_value(t: str, s: str) -> float:
    return float(s) if t == "f32" else float(int(s, 0))


def same(t: str, a: float, b: float) -> bool:
    if t == "f32":
        if math.isnan(a) or math.isnan(b):
            return False
        return abs(a - b) <= 1e-6 * max(abs(b), 1.0)
    return a == b


def keep(t: str, op: str, now: float, was: float, v: float) -> bool:
    if op == "eq":
        return same(t, now, v)
    if op == "ne":
        return not same(t, now, v)
    if op == "lt":
        return now < v
    if op == "le":
        return now <= v or same(t, now, v)
    if op == "gt":
        return now > v
    if op == "ge":
        return now >= v or same(t, now, v)
    both_nan = t == "f32" and math.isnan(now) and math.isnan(was)
    if op == "changed":
        return not same(t, now, was) and not both_nan
    if op == "unchanged":
        return same(t, now, was) or both_nan
    if op == "inc":
        return now > was
    if op == "dec":
        return now < was
    if op == "incby":
        return same(t, now - was, v)
    if op == "decby":
        return same(t, was - now, v)
    raise ValueError(op)


def parse_step(t: str, s: str) -> Tuple[str, float]:
    op, _, val = s.partition("=")
    if op not in OPS:
        raise ValueError("unknown step %s (%s)" % (op, " ".join(sorted(OPS))))
    if op in NEEDS_VALUE:
        if not val:
            raise ValueError("step %s needs =value" % op)
        return op, parse_value(t, val)
    return op, 0.0


def scan(dumps: List[Tuple[int, bytes]], t: str, start: Optional[str],
         steps: List[str]) -> Tuple[List[int], List[List[float]]]:
    """Addresses left, and each one's value in every dump."""
    fmt = "<" + TYPES[t]
    size = struct.calcsize(fmt)
    base = dumps[0][0]
    for b, d in dumps[1:]:
        if b != base or len(d) != len(dumps[0][1]):
            raise ValueError("the dumps cover different regions")
    first = dumps[0][1]
    lead = (-base) % size
    n = (len(first) - lead) // size
    views = [memoryview(d)[lead:lead + n * size].cast(TYPES[t]) for _, d in dumps]
    if start is not None:
        v = parse_value(t, start)
        if t != "f32":
            # exact: let bytes.find do the work
            packed = struct.pack(fmt, int(v))
            raw = first[lead:lead + n * size]
            idx, i = [], raw.find(packed)
            while i >= 0:
                if i % size == 0:
                    idx.append(i // size)
                i = raw.find(packed, i + 1)
        else:
            idx = [i for i, x in enumerate(views[0]) if same(t, x, v)]
    else:
        idx = range(n)
    parsed = [parse_step(t, s) for s in steps]
    for k in range(1, len(views)):
        op, v = parsed[k - 1] if k - 1 < len(parsed) else ("changed", 0.0)
        now, was = views[k], views[k - 1]
        idx = [i for i in idx if keep(t, op, now[i], was[i], v)]
    addrs = [base + lead + i * size for i in idx]
    values = [[float(vw[i]) for vw in views] for i in idx]
    return addrs, values


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("dumps", nargs="+")
    ap.add_argument("--type", default="u32", choices=sorted(TYPES))
    ap.add_argument("--start", help="keep the first dump's slots holding this value")
    ap.add_argument("--step", action="append", default=[], help="op[=value], one per later dump")
    ap.add_argument("--max", type=int, default=50, help="addresses printed (default 50)")
    ap.add_argument("--json", help="write every address and its values here")
    a = ap.parse_args(argv)
    if len(a.step) > len(a.dumps) - 1:
        ap.error("%d steps for %d dumps: one step per dump after the first" % (len(a.step), len(a.dumps)))
    try:
        dumps = [read_dump(p) for p in a.dumps]
        addrs, values = scan(dumps, a.type, a.start, a.step)
    except ValueError as e:
        print("memscan_diff: %s" % e, file=sys.stderr)
        return 1
    print("%d candidates (%s, %d dumps)" % (len(addrs), a.type, len(dumps)))
    for va, vs in list(zip(addrs, values))[:a.max]:
        print("  0x%08X  %s" % (va, " -> ".join(("%g" if a.type == "f32" else "%d") % v for v in vs)))
    if len(addrs) > a.max:
        print("  ... %d more" % (len(addrs) - a.max))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"type": a.type, "candidates": {"0x%08X" % va: vs for va, vs in zip(addrs, values)}},
                      f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
