"""--harvest-code-ptrs: a code pointer in data that lands right after a
function's end is a function start.

XPP's USB class-driver callbacks (BLACK, 0x0027CF20-0x0027D057) are named only
by a descriptor table, sit straight after the previous function's ret with no
padding, and have no prologue, so no other pass starts a function there. The
table is in a code section, in bytes no function covers, and some of its
words are not pointers at all: 0x0027D02C holds 0x000A0200, the middle of an
instruction in .text.

Fixtures are synthetic: hand-assembled bytes, no game data.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.dirname(__file__))

from test_tail_call_and_table_pointers import TEXT, Image  # noqa: E402
from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import FunctionDetector  # noqa: E402
from tools.disasm.labels import LabelManager  # noqa: E402
from tools.disasm.xrefs import XRefTracker  # noqa: E402

F1 = TEXT + 0x10       # called; ends in `ret 8`
CB1 = TEXT + 0x1B      # straight after F1's ret, no padding, no prologue
CB2 = TEXT + 0x24      # straight after CB1's ret
TABLE = TEXT + 0x2C    # a descriptor table in the code section
MID_F1 = F1 + 2        # inside F1's `mov esi, [esp+8]`
MID_CB1 = CB1 + 3      # inside CB1's `mov ecx, [eax+0x66]`


def _code():
    """
        TEXT+0x00: call F1 ; ret ; int3 padding
        TEXT+0x10: F1:  push esi ; mov esi, [esp+8] ; mov eax, [esi] ; pop esi ; ret 8
        TEXT+0x1B: CB1: mov eax, ecx ; mov ecx, [eax+0x66] ; mov [eax+0x10], ecx ; ret
        TEXT+0x24: CB2: mov eax, ecx ; xor eax, eax ; ret 4
        TEXT+0x2B: 00
        TEXT+0x2C: table: 0, CB1, 0, MID_F1, TABLE+4, 0, 0, 0
    """
    code = b"\xe8" + struct.pack("<i", F1 - (TEXT + 5)) + b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    code += bytes.fromhex("568b7424088b065ec20800")
    assert TEXT + len(code) == CB1
    code += bytes.fromhex("8bc18b4866894810c3")
    assert TEXT + len(code) == CB2
    code += bytes.fromhex("8bc133c0c20400")
    code += b"\x00"
    assert TEXT + len(code) == TABLE
    code += struct.pack("<8I", 0, CB1, 0, MID_F1, TABLE + 4, 0, 0, 0)
    return code


def _data():
    return struct.pack("<4I", CB2, MID_F1, MID_CB1, TABLE + 8)


def _detect(harvest):
    image = Image(_code(), _data())
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.harvest_code_ptrs = harvest
    det.detect_all([image.text])
    return det


def test_callbacks_after_a_ret_become_starts():
    det = _detect(True)
    for cb in (CB1, CB2):
        assert cb in det.functions, sorted(hex(a) for a in det.functions)
        assert det.functions[cb].detection_method == "code_ptr"
    assert det.functions[CB1].end == CB2
    assert det.functions[CB2].end == CB2 + 7
    assert det.harvested == {CB1, CB2}


def test_the_function_in_front_keeps_its_end():
    assert _detect(True).functions[F1].end == CB1


def test_mid_instruction_and_mid_table_values_are_not_starts():
    det = _detect(True)
    # the 0x000A0200 trap: lands inside an instruction of a detected function
    assert MID_F1 not in det.functions
    # inside a callback this pass found
    assert MID_CB1 not in det.functions
    # in a gap, but nothing ends in front of it
    assert TABLE + 4 not in det.functions
    assert TABLE + 8 not in det.functions


def test_off_by_default():
    det = _detect(False)
    assert not det.harvested
    for cb in (CB1, CB2):
        f = det.functions.get(cb)
        assert f is None or f.detection_method != "code_ptr"
    image = Image(_code(), _data())
    assert FunctionDetector(DisasmEngine(image), image, XRefTracker(),
                            LabelManager()).harvest_code_ptrs is False


def test_not_after_a_switch_dispatch():
    """An arm parked after `jmp [eax*4 + table]` is the switch's, not a
    callback, even when the table was never measured."""
    # f: cmp eax, 1 ; ja +0 ; jmp [eax*4 + T] ; A0: mov eax, 5 ; ret ;
    #    A1: mov eax, 6 ; ret ; T: dd A0, A1
    f = TEXT + 0x10
    code = b"\xe8" + struct.pack("<i", f - (TEXT + 5)) + b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    body = bytes.fromhex("83f801") + b"\x77\x00"          # ja to the jmp
    jmp_at = f + len(body)
    a0 = jmp_at + 7
    a1 = a0 + 6
    tbl = a1 + 6
    body += b"\xff\x24\x85" + struct.pack("<I", tbl)
    body += bytes.fromhex("b805000000c3") + bytes.fromhex("b806000000c3")
    code += body + struct.pack("<2I", a0, a1) + b"\xcc" * 8
    data = struct.pack("<2I", a0, a1)
    image = Image(code, data)
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.harvest_code_ptrs = True
    det.detect_all([image.text])
    assert a0 not in det.harvested and a1 not in det.harvested


def test_not_an_out_of_line_tail():
    """A block after a ret inside its own function looks like a packed
    callback too; the function in front does not end there, so no start."""
    # f: test eax, eax ; jz tail ; ret ; tail: xor eax, eax ; ret
    f = TEXT + 0x10
    tail = f + 5
    code = b"\xe8" + struct.pack("<i", f - (TEXT + 5)) + b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    code += bytes.fromhex("85c07401c333c0c3") + b"\xcc" * 8
    image = Image(code, struct.pack("<I", tail))
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.harvest_code_ptrs = True
    det.detect_all([image.text])
    assert det.functions[f].end == tail + 3
    assert tail not in det.harvested


def test_not_on_padding_in_front_of_a_table():
    """A junk word that lands on the `lea ecx, [ecx]` after a ret, in front of
    a table, is not a start (DS2 0x00080019, MA2 0x00040326)."""
    f = TEXT + 0x10
    pad = f + 3
    code = b"\xe8" + struct.pack("<i", f - (TEXT + 5)) + b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    code += bytes.fromhex("33c0c3") + bytes.fromhex("8d4900")
    code += struct.pack("<3I", TEXT + 0x40, TEXT + 0x40, TEXT + 0x40)
    code += b"\xcc" * (0x40 - (len(code)))
    code += bytes.fromhex("33c0c3") + b"\xcc" * 13
    image = Image(code, struct.pack("<I", pad))
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.harvest_code_ptrs = True
    det.detect_all([image.text])
    assert det.functions[f].end == pad
    assert pad not in det.harvested
