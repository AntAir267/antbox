"""A small synthetic XBE for the tools/xdk tests: named sections, library
versions, a kernel thunk table and an optional .XTLID, enough for
tools/xbe_parser to read. Not a valid title."""

import struct
from typing import List, Optional, Tuple

BASE = 0x00010000
HDR = 0x1000

PRELOAD_EXEC = 0x6  # executable | preload


def build(sections: List[Tuple[str, int, bytes]],
          libraries: List[Tuple[str, int, int]] = (("XAPILIB", 5849, 0),),
          kernel: Optional[Tuple[str, List[int]]] = None,
          flags=None) -> bytes:
    """sections: (name, va, bytes) in VA order; libraries: (name, build, qfe);
    kernel: (section name, [ordinals]) puts a thunk table at that section's
    start. Raw data is laid out after the header page in the same order."""
    flags = flags or {}
    hdr = bytearray(HDR)
    cert = 0x200
    shdr = 0x400
    names = 0x800
    libs = 0xC00
    raw = HDR
    body = b""
    end_va = BASE + HDR
    hdr[0:4] = b"XBEH"
    struct.pack_into("<I", hdr, 0x104, BASE)
    struct.pack_into("<I", hdr, 0x108, HDR)
    struct.pack_into("<I", hdr, 0x110, 0x178)
    struct.pack_into("<I", hdr, 0x118, BASE + cert)
    struct.pack_into("<I", hdr, 0x11C, len(sections))
    struct.pack_into("<I", hdr, 0x120, BASE + shdr)
    first_va = sections[0][1] if sections else BASE + HDR
    struct.pack_into("<I", hdr, 0x128, first_va ^ 0xA8FC57AB)
    struct.pack_into("<I", hdr, 0x160, len(libraries))
    struct.pack_into("<I", hdr, 0x164, BASE + libs)
    struct.pack_into("<I", hdr, cert, 0x1D0)
    struct.pack_into("<I", hdr, cert + 8, 0x54455354)
    no = names
    for i, (name, va, data) in enumerate(sections):
        o = shdr + i * 56
        struct.pack_into("<IIIIII", hdr, o, flags.get(name, PRELOAD_EXEC), va, len(data),
                         raw, len(data), BASE + no)
        hdr[no:no + len(name) + 1] = name.encode() + b"\0"
        no += len(name) + 1
        body += data
        raw += len(data)
        end_va = max(end_va, va + len(data))
    for i, (name, bld, qfe) in enumerate(libraries):
        o = libs + i * 16
        hdr[o:o + 8] = name.encode().ljust(8, b"\0")
        struct.pack_into("<HHHH", hdr, o + 8, 1, 0, bld, qfe)
    kt = 0
    if kernel:
        sec = [s for s in sections if s[0] == kernel[0]][0]
        kt = sec[1]
    struct.pack_into("<I", hdr, 0x158, kt ^ 0x5B6D40B6)
    struct.pack_into("<I", hdr, 0x10C, end_va - BASE)
    return bytes(hdr) + body


def thunks(ordinals: List[int]) -> bytes:
    return b"".join(struct.pack("<I", 0x80000000 | o) for o in ordinals) + b"\0\0\0\0"


def xtlid(pairs: List[Tuple[int, int]]) -> bytes:
    return b"".join(struct.pack("<II", i, va) for i, va in pairs)
