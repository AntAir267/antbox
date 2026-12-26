"""Function boundaries in titles with several sections of one name, and gap aliases.

Bink ships four sections named BINKYUY2 (MechAssault 2, Test Drive 2002). Two
places keyed sections by name, so every BINKYUY2 after the first read the first
one's bytes or end: _direct_jmp_target's byte cache and the data-pointer pass's
section ends (after dimitris-lagos/xboxrecomp 5cb8d45, MIT: sections by VA).

And a function address in a gap between bodies (a data-table pointer) ends
inside its own section's bytes, not at the next detected function, which let
it span the sections after it (after MisterAlex95/Xrecomp ca86c0f6, MIT).

Fixtures are synthetic: hand-assembled bytes, no game data.
"""
import os
import struct
import sys
from types import SimpleNamespace

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import FunctionDetector  # noqa: E402
from tools.disasm.labels import LabelManager  # noqa: E402
from tools.disasm.xrefs import XRefTracker  # noqa: E402

TEXT = 0x10000
DATA = 0x30000


class Image:
    """Sections by address; names may repeat."""

    def __init__(self, sections):
        # sections: [(name, va, bytes, executable)]
        self.sections = [SimpleNamespace(name=n, virtual_addr=va, virtual_size=len(b),
                                         raw_size=len(b), executable=x)
                         for n, va, b, x in sections]
        self.blobs = {va: b for _, va, b, _ in sections}
        self.base_address = TEXT
        self.entry_point = TEXT
        last = self.sections[-1]
        self.image_size = last.virtual_addr + last.virtual_size - TEXT

    def get_section_at_va(self, addr):
        for sec in self.sections:
            if sec.virtual_addr <= addr < sec.virtual_addr + sec.virtual_size:
                return sec
        return None

    def get_section_data(self, section):
        return self.blobs[section.virtual_addr]

    def get_decode_data(self, section):
        return self.get_section_data(section)

    def read_bytes_at_va(self, addr, size):
        sec = self.get_section_at_va(addr)
        if sec is None:
            return b""
        blob = self.blobs[sec.virtual_addr]
        return blob[addr - sec.virtual_addr:addr - sec.virtual_addr + size]

    def read_u32_at_va(self, addr):
        raw = self.read_bytes_at_va(addr, 4)
        return struct.unpack("<I", raw)[0] if len(raw) == 4 else None


def _detect(image, code_sections):
    engine = DisasmEngine(image)
    for sec in code_sections:
        engine.linear_sweep(sec)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.detect_all(code_sections)
    return det


def test_a_jmp_is_read_from_its_own_section_of_a_shared_name():
    first = b"\xeb\x00" + b"\xcc" * 14               # jmp +0 (to 0x10002)
    second = b"\x90" * 4 + b"\xeb\x04" + b"\xcc" * 10  # jmp +4 at 0x11004
    image = Image([("BINKYUY2", TEXT, first, True),
                   ("BINKYUY2", TEXT + 0x1000, second, True)])
    det = FunctionDetector(DisasmEngine(image), image, XRefTracker(), LabelManager())
    assert det._direct_jmp_target(TEXT) == TEXT + 2
    assert det._direct_jmp_target(TEXT + 0x1004) == TEXT + 0x100A


def _gap_image(second_name):
    """
        .text  TEXT+0x00: call KNOWN ; ret
               TEXT+0x10: KNOWN: xor eax, eax ; ret
               T1: inc eax ; ret      (right after KNOWN's ret)
               T2: inc ecx ; ret
               int3 x 12
        <second_name> TEXT+0x1000: T3: inc edx ; ret ; int3 x 14
        .data: KNOWN, T1, T2, T3     a handler table
    """
    known = TEXT + 0x10
    code = b"\xe8" + struct.pack("<i", known - (TEXT + 5)) + b"\xc3"
    code += b"\x90" * (0x10 - len(code))
    code += b"\x31\xc0\xc3"
    t1 = TEXT + len(code)
    code += b"\x40\xc3"
    t2 = TEXT + len(code)
    code += b"\x41\xc3" + b"\xcc" * 12
    t3 = TEXT + 0x1000
    other = b"\x42\xc3" + b"\xcc" * 14
    data = struct.pack("<IIII", known, t1, t2, t3)
    image = Image([(".text", TEXT, code, True), (second_name, t3, other, True),
                   (".data", DATA, data, False)])
    return image, (t1, t2, t3)


def test_gap_aliases_end_in_their_section():
    image, (t1, t2, t3) = _gap_image("BINK")
    det = _detect(image, image.sections[:2])
    for t in (t1, t2, t3):
        assert t in det.functions, sorted(hex(a) for a in det.functions)
    # Gap aliases overlap (T1 runs over T2, as aliases in a body share a
    # tail), but none past its section's bytes into the next section.
    assert t2 < det.functions[t1].end <= TEXT + len(image.blobs[TEXT])
    assert det.functions[t2].end <= TEXT + len(image.blobs[TEXT])
    assert det.functions[t3].end <= t3 + 16


def test_same_name_sections_each_end_their_own_aliases():
    image, (t1, t2, t3) = _gap_image(".text")
    det = _detect(image, image.sections[:2])
    assert t2 in det.functions and t3 in det.functions
    assert det.functions[t2].end <= TEXT + len(image.blobs[TEXT])
    assert det.functions[t3].end <= t3 + 16
