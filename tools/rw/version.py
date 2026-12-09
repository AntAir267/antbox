"""
Which RenderWare an XBE links: its exact library version and whether the RW
library is a debug build, from the XBE's bytes alone.

Version
    RenderWare compares and writes its own version, rwLIBRARYCURRENTVERSION
    (0x3MRBB for 3.M.R.BB: 3.7.0.2 is 0x37002), when it reads or writes a
    stream chunk header. That leaves the value as a 32-bit immediate in a few
    instruction forms: push imm32 (68), cmp eax, imm32 (3D), cmp r32, imm32
    (81 F8+r) and, in unoptimised (debug) code, cmp [ebp+d8], imm32 (81 7D d8).
    A value counts when it shows in at least two of these forms. The version
    is the one pushed most (it is written into chunk headers); the others are
    only compared, the oldest stream version the library still reads [guess:
    from where they sit, next to the version check]. It is verified when it is
    pushed at least twice and no other candidate is. [verified: right on five
    titles, 3.2.0.0, 3.4.0.5, 3.5.0.0 (debug), 3.6.0.3 and 3.7.0.2; the
    counts are in tools/rw/test_rw.py.]

    The $Id: //RenderWare/RW<nn>Active/rwsdk/... source-ID strings, when the
    title keeps them, give the major and minor only (RW36 = 3.6); the report
    says whether they agree. Two of the five titles had none.

Debug library
    RenderWare's debug libraries push each API function's own name (Rw*, Rp*,
    Rt*, _rw*) for their trace and error messages; release libraries carry no
    such names. More than MIN_DEBUG_NAMES of them in the image means a debug
    RW build. [verified on the same five titles: 1,000+ in the debug one,
    none in the four release ones.]

Only numbers and names are reported; nothing from the XBE is stored.
"""

import collections
import re
import struct
from typing import Dict, List, Optional

# rwLIBRARYCURRENTVERSION range: 3.1.0.0 .. 3.F.F.FF
V_MIN, V_MAX = 0x31000, 0x3FFFF

# instruction forms the version immediate shows in: (name, regex before the imm32)
FORMS = (
    ("push", rb"\x68"),
    ("cmp eax", rb"\x3D"),
    ("cmp r32", rb"\x81[\xF9-\xFF]"),
    ("cmp [ebp+d8]", rb"\x81\x7D[\x00-\xFF]"),
)
_FORM_RX = [(n, re.compile(p + rb"([\x00-\xFF]{2}\x03\x00)", re.S)) for n, p in FORMS]

ID_RX = re.compile(rb"//RenderWare/RW([0-9]+)Active/rwsdk/")
NAME_RX = re.compile(rb"(?<=\x00)(?:Rw|Rp|Rt|_rw|_rp|_rt)[A-Z][A-Za-z0-9]{3,}(?=\x00)")
MIN_DEBUG_NAMES = 100


def version_text(v: int) -> str:
    return "3.%d.%d.%d" % ((v >> 12) & 0xF, (v >> 8) & 0xF, v & 0xFF)


def version_value(text: str) -> int:
    """'3.7.0.2' -> 0x37002."""
    p = [int(x) for x in text.split(".")]
    if len(p) != 4 or p[0] != 3:
        raise ValueError("not a RenderWare 3.x version: %r" % text)
    return 0x30000 | (p[1] << 12) | (p[2] << 8) | p[3]


def candidates(code: List[bytes]) -> Dict[int, Dict[str, int]]:
    """{value: {form: uses}} of every 3.x version immediate in the code."""
    out: Dict[int, Dict[str, int]] = collections.defaultdict(dict)
    for b in code:
        for name, rx in _FORM_RX:
            for m in rx.finditer(b):
                v = struct.unpack("<I", m.group(1))[0]
                if V_MIN <= v <= V_MAX:
                    out[v][name] = out[v].get(name, 0) + 1
    return dict(out)


def detect(data: bytes, code: List[bytes]) -> Optional[dict]:
    """The RenderWare a title links, or None when nothing says RW.

    data: the whole XBE; code: the bytes of its code sections.
    {"version", "value", "forms", "candidates", "id_tags", "id_agrees",
     "debug", "debug_names", "status"}"""
    cands = {v: f for v, f in candidates(code).items() if len(f) >= 2}
    tags = collections.Counter(m.group(1).decode() for m in ID_RX.finditer(data))
    names = len(set(NAME_RX.findall(data)))
    if not cands and not tags:
        return None
    best = None
    pushed = {v: f.get("push", 0) for v, f in cands.items() if f.get("push", 0)}
    if pushed:
        best = max(pushed, key=lambda v: (pushed[v], len(cands[v]), v))
    out = {
        "version": version_text(best) if best else None,
        "value": "0x%05X" % best if best else None,
        "forms": cands.get(best, {}),
        "candidates": {"0x%05X" % v: f for v, f in sorted(cands.items())},
        "id_tags": dict(sorted(tags.items())),
        "id_agrees": None,
        "debug": names > MIN_DEBUG_NAMES,
        "debug_names": names,
    }
    if best and tags:
        mm = "3%d" % ((best >> 12) & 0xF)
        out["id_agrees"] = set(tags) == {mm}
    # verified: pushed twice or more, and nothing else is
    if best and pushed[best] >= 2 and not any(n >= 2 for v, n in pushed.items() if v != best) \
            and out["id_agrees"] is not False:
        out["status"] = "verified"
    elif best:
        out["status"] = "ambiguous"
    else:
        out["status"] = "tag only"
    return out


def detect_image(img) -> Optional[dict]:
    """detect() for a tools.xdk.image.Image (swept or not)."""
    from tools.xdk.image import guess_code
    names = set(guess_code(img.sections))
    code = [img.data[s.raw:s.raw + min(s.rsize, s.vsize)] for s in img.sections if s.name in names]
    return detect(img.data, code)


def detect_xbe(xbe) -> Optional[dict]:
    """detect() for a parsed tools.xbe_parser XBE (XBEParser.parse())."""
    from tools.xdk.image import Section, guess_code
    secs = [Section(s.name, s.virtual_addr, s.virtual_size, s.raw_addr, s.raw_size, s.flags)
            for s in xbe.sections]
    names = set(guess_code(secs))
    code = [xbe.raw_data[s.raw:s.raw + min(s.rsize, s.vsize)] for s in secs if s.name in names]
    return detect(xbe.raw_data, code)
