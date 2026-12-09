"""
Name the RenderWare functions of a title linked with RW's debug libraries,
from RW's own name strings.

A debug RW library function announces itself: on entry and again on return
it pushes the address of its own name ("RwFrameCreate", "_rwStreamOpen") for
RW's trace and error reporting. Release libraries do not, so this names
debug builds only (tools/rw/version.py says which a title has).

Rules, all from the XBE alone:
  - a name is a NUL-delimited string Rw*/Rp*/Rt*/_rw*/_rp*/_rt* followed by
    a capital letter (RW's API and internal naming);
  - its references are push imm32 (68 <VA>) in code sections;
  - every reference falls in one function: the nearest frame prologue
    (55 8B EC) above it, and no prologue between the references;
  - that prologue is at most MAX_ENTRY bytes above the first reference
    (the entry push is near the top of the function);
  - at least MIN_PUSHES references (entry and return): a name pushed once is
    as often a message or a class name as a function's own;
  - one name per function and one function per name: anything claimed twice
    is dropped.

[verified on one debug title (RW 3.5.0.0): 1,170 names placed; all 982 of
an independent placement (the same pushes, checked against the title's link
map and its order) agree, none is put elsewhere; the other 188 have no
second check. tools/rw/test_rw.py checks the rules on a synthetic image.]

Usage:
    python -m tools.rw debugnames game.xbe [--tsv out.tsv] [--json out.json]
"""

import bisect
import re
import struct
from typing import Dict, List, Tuple

from .version import NAME_RX

MAX_ENTRY = 0x80
MIN_PUSHES = 2
PROLOGUE = b"\x55\x8B\xEC"


def name_strings(img) -> Dict[int, str]:
    """{VA: name} of every RW-looking name string in the image's sections."""
    out = {}
    for s in img.sections:
        b = img.data[s.raw:s.raw + min(s.rsize, s.vsize)]
        for m in NAME_RX.finditer(b):
            out[s.va + m.start()] = m.group(0).decode("ascii")
    return out


def code_sections(img) -> List[Tuple[int, bytes]]:
    from tools.xdk.image import guess_code
    names = set(guess_code(img.sections))
    return [(s.va, img.data[s.raw:s.raw + min(s.rsize, s.vsize)])
            for s in img.sections if s.name in names]


def place(img, min_pushes: int = MIN_PUSHES, max_entry: int = MAX_ENTRY) -> Tuple[Dict[int, str], Dict[str, int]]:
    """({function VA: name}, {reason skipped: count})."""
    names = name_strings(img)
    pushes: Dict[int, List[int]] = {}
    starts: List[int] = []
    for va, b in code_sections(img):
        for m in re.finditer(rb"\x68", b):
            o = m.start()
            if o + 5 <= len(b):
                v = struct.unpack_from("<I", b, o + 1)[0]
                if v in names:
                    pushes.setdefault(v, []).append(va + o)
        starts += [va + m.start() for m in re.finditer(re.escape(PROLOGUE), b)]
    starts.sort()
    why: Dict[str, int] = {}

    def skip(r):
        why[r] = why.get(r, 0) + 1

    by_name: Dict[str, int] = {}
    claims: Dict[int, List[str]] = {}
    for sva, name in sorted(names.items()):
        refs = sorted(pushes.get(sva, []))
        if len(refs) < min_pushes:
            skip("pushed fewer than %d times" % min_pushes)
            continue
        ks = {bisect.bisect_right(starts, r) - 1 for r in refs}
        if len(ks) != 1:
            skip("pushed from several functions")
            continue
        k = ks.pop()
        if k < 0 or refs[0] - starts[k] > max_entry:
            skip("no prologue close above the first push")
            continue
        by_name.setdefault(name, starts[k])
        if by_name[name] != starts[k]:
            by_name[name] = -1
        claims.setdefault(starts[k], []).append(name)
    out: Dict[int, str] = {}
    for name, va in by_name.items():
        if va < 0:
            skip("name placed in two functions")
            continue
        if len(set(claims[va])) > 1:
            skip("function claimed by two names")
            continue
        out[va] = name
    return out, why
