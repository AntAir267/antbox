"""
The code signature an API fast-path handler checks before its first call
(src/kernel/xbox_api_d3d.c, CodeSig; ANTBOX.md "API fast path, build-out").

A handler is written from one XDK function as two XBEs built with the same
XDK have it: the same code but for the addresses of D3D's globals and the
call targets. This compares the two bodies instruction by instruction and
prints the C initializer: the length, an FNV-1a 64 hash of the bytes with
those operands zeroed, the offsets of the 4-byte address operands (each
must differ between the two XBEs, and nothing else may) and of the rel32
call/jmp operands. No code bytes are printed or kept.

Usage:
    python -m tools.xdk.api_sig A.xbe VA_A B.xbe VA_B LENGTH
"""

import argparse
import os
import sys
from typing import List, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3


def fnv_masked(b: bytes, mask: List[bool]) -> int:
    """FNV-1a 64 of b with the masked bytes taken as 0 (xbox_api_d3d.c code_sig)."""
    h = FNV_OFFSET
    for k, x in enumerate(b):
        h ^= 0 if mask[k] else x
        h = (h * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def signature(a: bytes, va_a: int, b: bytes, va_b: int) -> Tuple[int, List[int], List[int]]:
    """(hash, address operand offsets, rel32 operand offsets) of two bodies of
    one length that are the same code but for address operands and call
    targets; ValueError otherwise."""
    import capstone
    if len(a) != len(b):
        raise ValueError("the bodies differ in length")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    ia, ib = list(md.disasm(a, va_a)), list(md.disasm(b, va_b))
    if [i.size for i in ia] != [i.size for i in ib] or sum(i.size for i in ia) != len(a):
        raise ValueError("not the same instructions, or the length is not whole instructions")
    mask = [False] * len(a)
    absl: List[int] = []
    rels: List[int] = []
    for x, y in zip(ia, ib):
        off = x.address - va_a
        if x.mnemonic != y.mnemonic:
            raise ValueError("+0x%X: %s / %s" % (off, x.mnemonic, y.mnemonic))
        if x.mnemonic in ("call", "jmp") and x.bytes[0] in (0xE8, 0xE9):
            rels.append(off + 1)
            for k in range(1, 5):
                mask[off + k] = True
            continue
        if x.bytes == y.bytes:
            continue
        d = [k for k in range(x.size) if x.bytes[k] != y.bytes[k]]
        lo = next((k for k in range(x.size - 4, -1, -1) if k <= d[0] and d[-1] < k + 4), None)
        if lo is None:
            raise ValueError("+0x%X: a difference that is not one 4-byte operand (%s %s / %s)"
                             % (off, x.mnemonic, x.op_str, y.op_str))
        absl.append(off + lo)
        for k in range(4):
            mask[off + lo + k] = True
    if fnv_masked(a, mask) != fnv_masked(b, mask):
        raise ValueError("internal: hashes differ")
    return fnv_masked(a, mask), absl, rels


def c_init(n: int, h: int, absl: List[int], rels: List[int]) -> str:
    def lst(v):
        return ", ".join("0x%X" % x for x in v) or "0"
    return "{ %d, 0x%016Xull, { %s }, %d, { %s }, %d }" % (n, h, lst(absl), len(absl), lst(rels), len(rels))


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("xbe_a")
    ap.add_argument("va_a")
    ap.add_argument("xbe_b")
    ap.add_argument("va_b")
    ap.add_argument("length")
    a = ap.parse_args(argv)
    from tools.xdk.image import Image
    va = [int(a.va_a, 16), int(a.va_b, 16)]
    n = int(a.length, 0)
    bodies = []
    for path, v in zip((a.xbe_a, a.xbe_b), va):
        img = Image.from_xbe(path)
        s = img.section_at(v)
        if s is None:
            sys.exit("0x%08X is in no section of %s" % (v, path))
        bodies.append(bytes(img.data[s.raw + v - s.va: s.raw + v - s.va + n]))
    try:
        h, absl, rels = signature(bodies[0], va[0], bodies[1], va[1])
    except ValueError as e:
        sys.exit(str(e))
    print(c_init(n, h, absl, rels))
    for o in absl:
        print("  +0x%02X: 0x%08X / 0x%08X" % (o, int.from_bytes(bodies[0][o:o + 4], "little"),
                                             int.from_bytes(bodies[1][o:o + 4], "little")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
