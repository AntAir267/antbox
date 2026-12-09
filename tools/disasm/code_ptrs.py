"""
Indirect-call targets the disassembler missed, found statically: dwords in
the XBE's data that point into code where no function starts.

    python -m tools.disasm.code_ptrs game.xbe functions.json [--out seeds.json] [--json report.json]

A vtable, a handler table or a callback registered by address is only ever
reached through a pointer; when nothing in the code names it, the
disassembler never starts a function there and the title's first call
through it fails at run time (recomp_icall_feedback finds it then, one run
at a time). This reads every dword of the data sections (.rdata, .data and
any section not executable; Xbox linkers mark .rdata and .data executable,
so code is told by name, as tools/disasm does) and keeps
those that point into an executable section where no function starts and
the bytes decode (six instructions, or up to a ret/jmp/call). One is taken
when it
  - starts at a 16-byte boundary right after padding or a return (cc, 90,
    c3, or c2 nn nn before it): where the linker puts a function; or
  - is 16-byte aligned and sits within two dwords of a pointer to a known
    function start (a vtable or a table of handlers).
An address inside a known function is never a seed: a start there would cut
that function short (see tools/disasm --seed-functions). Those after padding
are listed apart under "inside" to be checked by hand: there the function
the detector has probably runs over two.

The disassembler's own --harvest-code-ptrs takes the same words (and a code
section's words no function covers) for the case this misses: a target at no
alignment, straight after a function's ret or jmp, as XPP packs its USB
callbacks (FunctionDetector._pass_harvest_code_ptrs). It reads the
detector's decoded instructions and bodies, which this report does not have.

--out writes the seeds in --seed-functions form ([{"start": "0x..."}]), a
file of its own, kept apart from measured seeds (icall_targets.json).
`python -m tools.doctor --code-ptrs XBE` reports the counts.

The rules are HP3-Recompiled's port/tools/scan_code_ptrs.py
(Barthes-Recompiled/HP3-Recompiled ecd59ade, MIT, (c) 2026 MiddleDucky and
the barthes_recompiled contributors); here the code sections come from the
disassembler's own rule rather than a list of names, every data section is read, and
addresses inside a function are reported instead of seeded.
"""

import argparse
import bisect
import json
import os
import struct
import sys
from typing import Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.loader import DATA_SECTION_NAMES  # noqa: E402
from tools.xbe_parser.xbe_parser import SECTION_EXECUTABLE, SECTION_INSERTED_FILE, XBEParser  # noqa: E402

PAD_BYTES = (0xCC, 0x90, 0xC3)
DECODE_INSNS = 6


def is_code(s) -> bool:
    """A section the disassembler reads as code: executable and not one of the
    PE data sections, which Xbox linkers mark executable too (the same rule
    as tools/disasm/loader.py get_code_sections)."""
    return bool(s.flags & SECTION_EXECUTABLE) and s.raw_size > 0 and s.name not in DATA_SECTION_NAMES


def is_data(s) -> bool:
    """A section whose dwords are read: the PE data sections and anything not
    executable, but not an inserted file (the title image)."""
    return s.raw_size > 0 and not s.flags & SECTION_INSERTED_FILE and not is_code(s)


class _Code:
    def __init__(self, xbe):
        self.data = xbe.raw_data
        self.spans = sorted((s.virtual_addr, s.virtual_addr + min(s.raw_size, s.virtual_size), s.raw_addr)
                            for s in xbe.sections if is_code(s))
        self._starts = [lo for lo, _, _ in self.spans]
        import capstone
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)

    def offset(self, va: int) -> Optional[int]:
        i = bisect.bisect_right(self._starts, va) - 1
        if i >= 0:
            lo, hi, raw = self.spans[i]
            if lo <= va < hi:
                return raw + va - lo
        return None

    def decodes(self, va: int) -> bool:
        off = self.offset(va)
        if off is None:
            return False
        n = 0
        for ins in self.md.disasm(self.data[off:off + 64], va):
            n += 1
            if ins.mnemonic in ("ret", "retn", "jmp", "call") or n >= DECODE_INSNS:
                return True
        return False

    def after_pad(self, va: int) -> bool:
        off = self.offset(va)
        if off is None or va & 0xF or self.offset(va - 1) is None:
            return False
        if self.data[off - 1] in PAD_BYTES:
            return True
        return self.offset(va - 3) is not None and self.data[off - 3] == 0xC2


def _functions(functions) -> Tuple[set, List[Tuple[int, int]]]:
    starts, spans = set(), []
    for f in functions:
        s = int(f["start"], 16)
        e = int(f.get("end", f["start"]), 16)
        starts.add(s)
        spans.append((s, e))
    spans.sort()
    return starts, spans


def _inside(spans: List[Tuple[int, int]], va: int) -> bool:
    i = bisect.bisect_right(spans, (va, 1 << 32)) - 1
    return i >= 0 and spans[i][0] < va < spans[i][1]


def scan(xbe, functions) -> Dict:
    """{"seeds": [va...], "inside": [va...], "stats": {...}} for a parsed XBE
    (XBEParser.parse()) and the disassembler's functions.json list."""
    code = _Code(xbe)
    known, spans = _functions(functions)
    seeds, inside = set(), set()
    words = pointing = 0
    for s in xbe.sections:
        if not is_data(s):
            continue
        raw = xbe.raw_data[s.raw_addr:s.raw_addr + min(s.raw_size, s.virtual_size or s.raw_size)]
        vals = [v for (v,) in struct.iter_unpack("<I", raw[:len(raw) // 4 * 4])]
        words += len(vals)
        for i, v in enumerate(vals):
            if v in known or code.offset(v) is None:
                continue
            pointing += 1
            pad = code.after_pad(v)
            table = (v & 0xF) == 0 and any(0 <= j < len(vals) and vals[j] in known
                                           for j in (i - 2, i - 1, i + 1, i + 2))
            if not (pad or table) or not code.decodes(v):
                continue
            if _inside(spans, v):
                if pad:
                    inside.add(v)
                continue
            seeds.add(v)
    return {
        "seeds": sorted(seeds),
        "inside": sorted(inside),
        "stats": {"data_words": words, "point_into_code": pointing,
                  "seeds": len(seeds), "inside": len(inside)},
    }


def scan_files(xbe_path: str, functions_path: str) -> Dict:
    with open(functions_path, encoding="utf-8") as f:
        functions = json.load(f)
    return scan(XBEParser(xbe_path).parse(), functions)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.disasm.code_ptrs", description=__doc__.strip().splitlines()[0])
    ap.add_argument("xbe")
    ap.add_argument("functions", help="the disassembler's functions.json")
    ap.add_argument("--out", help="write the seeds here, in --seed-functions form")
    ap.add_argument("--json", help="write the whole result here")
    a = ap.parse_args(argv)
    r = scan_files(a.xbe, a.functions)
    st = r["stats"]
    print("%d data words, %d point into code where no function starts: %d seeds, "
          "%d after padding inside a function (check by hand)" % (
              st["data_words"], st["point_into_code"], st["seeds"], st["inside"]))
    for va in r["inside"][:20]:
        print("  inside a function: 0x%08X" % va)
    if a.out:
        with open(a.out, "w") as f:
            json.dump([{"start": "0x%08X" % va} for va in r["seeds"]], f, indent=1)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"seeds": ["0x%08X" % v for v in r["seeds"]],
                       "inside": ["0x%08X" % v for v in r["inside"]], "stats": st}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
