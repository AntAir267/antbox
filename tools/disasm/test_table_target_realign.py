"""A table-named function the linear sweep stepped over by one byte (sweep
2026-12-13 L198; after MisterAlex95/Xrecomp 1f021dc9, MIT).

Burnout 3's XPP section starts with zero-filled class-driver tables; the
sweep came out of the zeros one byte early and decoded `00 55 8B` (add
[ebp-0x75], dl), so the XID driver's Init, `push ebp; mov ebp, esp` named
only by a table word, was no instruction boundary and was dropped.

Fixtures are synthetic: hand-assembled bytes, no game data.
"""
import struct

from tools.disasm.engine import DisasmEngine
from tools.disasm.functions import FunctionDetector
from tools.disasm.labels import LabelManager
from tools.disasm.test_tail_call_and_table_pointers import Image, TEXT
from tools.disasm.xrefs import XRefTracker

TARGET = TEXT + 0x23
# push ebp; mov ebp, esp; sub esp, 0x60; push esi; xor esi, esi;
# pop esi; mov esp, ebp; pop ebp; ret
INIT = bytes.fromhex("558bec83ec605633f65e8be55dc3")
NO_PROLOGUE = bytes.fromhex("31c040c3")       # xor eax, eax; inc eax; ret


def section(body, before=b"\x00"):
    # The section opens with zero fill to TARGET-1, then `before`, the body,
    # padding, and the entry point (a ret) last.
    code = bytearray(b"\x00" * (TARGET - TEXT - 1))
    code += before + body + b"\xcc" * 16 + b"\xc3" + b"\xcc" * 15
    return bytes(code)


def _detect(code, data):
    image = Image(code, data)
    image.entry_point = TEXT + len(code) - 16
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.detect_all([image.text])
    return det


def table():
    return struct.pack("<I", TARGET) + b"\0" * 12


def test_prologue_one_byte_past_zero_fill_becomes_an_entry():
    det = _detect(section(INIT), table())
    assert TARGET in det.engine.instructions
    assert TARGET in det.functions or TARGET in det._alias_entries


def test_no_prologue_or_code_before_is_still_dropped():
    for code in (section(NO_PROLOGUE), section(INIT, before=b"\x05")):
        det = _detect(code, table())
        assert TARGET not in det.functions
        assert TARGET not in det._alias_entries
