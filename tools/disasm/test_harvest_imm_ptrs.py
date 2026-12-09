"""--harvest-imm-ptrs: a code address that is an instruction's immediate and
lands right after a function's end is a function start.

BLACK pushes its callback 0x001D6EF0 as an argument (`push 1D6EF0h` at
0x001EDF4A). The callback is packed straight after a `ret 10h` with no
padding and reaches its first ret at its 75th instruction, past the 64 that
_pass_imm_ref_targets probes, so nothing started a function there and the
call through it failed to resolve.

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


def _rel(frm, to):
    return struct.pack("<i", to - frm)


def _detect(code, imm=True, data=b"\0" * 16, harvest=True):
    image = Image(code, data)
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.harvest_code_ptrs = harvest
    det.harvest_imm_ptrs = imm
    det.detect_all([image.text])
    return det


# A long frameless callback: its first ret is the 72nd instruction.
LONG_BODY = bytes.fromhex("8b442404") + b"\x40" * 70 + bytes.fromhex("c20400")

F2 = TEXT + 0x10       # pushes CB and calls F1
F1 = TEXT + 0x20       # ends in `ret 10h`
CB = F1 + 7            # straight after it, no padding, no prologue


def _callback_code(push=b"\x68"):
    """
        TEXT+0x00: call F2 ; ret ; int3 padding
        F2:  <push|mov eax,|cmp eax,> CB ; call F1 ; ret ; int3 padding
        F1:  push ebp ; mov ebp, esp ; pop ebp ; ret 10h
        CB:  mov eax, [esp+4] ; 70 x inc eax ; ret 4 ; int3 padding
    """
    code = b"\xe8" + _rel(TEXT + 5, F2) + b"\xc3"
    code += b"\xcc" * (F2 - TEXT - len(code))
    ins = push + struct.pack("<I", CB)
    code += ins
    code += b"\xe8" + _rel(F2 + len(ins) + 5, F1) + b"\xc3"
    code += b"\xcc" * (F1 - TEXT - len(code))
    code += bytes.fromhex("558bec5dc21000")
    assert TEXT + len(code) == CB
    code += LONG_BODY + b"\xcc" * 16
    return code


def test_pushed_callback_after_ret_10h_becomes_a_start():
    det = _detect(_callback_code())
    assert CB in det.functions, sorted(hex(a) for a in det.functions)
    assert det.functions[CB].detection_method == "imm_ptr"
    assert det.imm_harvested == {CB}
    assert CB in det.harvested
    # the function in front keeps its end
    assert det.functions[F1].end == CB
    assert det.functions[CB].end == CB + len(LONG_BODY)


def test_mov_forms_count():
    # mov eax, imm32 (B8) and mov dword ptr [esi], imm32 (C7 06)
    for form in (b"\xb8", b"\xc7\x06"):
        det = _detect(_callback_code(form))
        assert det.imm_harvested == {CB}, form.hex()


def test_the_immediate_pass_alone_misses_it():
    """The bug: the 64-instruction probe of _pass_imm_ref_targets never
    reaches the callback's ret, and the data harvest has no word naming it."""
    det = _detect(_callback_code(), imm=False)
    assert CB not in det.functions
    assert not det.imm_harvested


def test_arithmetic_immediates_are_not_pointers():
    # cmp eax, imm32 (3D): a constant compared against, not an address
    # moved around as a value
    det = _detect(_callback_code(b"\x3d"))
    assert not det.imm_harvested
    assert CB not in det.functions


def test_off_by_default():
    image = Image(_callback_code())
    det = FunctionDetector(DisasmEngine(image), image, XRefTracker(),
                           LabelManager())
    assert det.harvest_imm_ptrs is False


def test_runs_without_the_data_harvest():
    det = _detect(_callback_code(), harvest=False)
    assert det.imm_harvested == {CB}


def test_constant_inside_a_function_is_not_a_start():
    """An immediate landing in the middle of an instruction of a built
    function (an integer, not a pointer) starts nothing."""
    mid = CB + 2                       # inside `mov eax, [esp+4]`
    code = bytearray(_callback_code())
    off = F2 - TEXT + 1                # F2 pushes `mid` instead of CB
    code[off:off + 4] = struct.pack("<I", mid)
    det = _detect(bytes(code))
    assert mid not in det.functions
    assert mid not in det.imm_harvested


def test_constant_landing_mid_instruction_after_an_end_is_rejected():
    """Overlapping decodes: F starts one byte into a 5-byte `mov eax, imm32`
    the sweep decoded, is realigned as a call target, and its ret ends
    inside that mov. An immediate naming F's end is right after a function
    and in a gap, but inside an instruction the sweep decoded: rejected."""
    a = TEXT + 0x30
    f = a + 1
    end = f + 3                         # xor eax, eax ; ret
    code = b"\xe8" + _rel(TEXT + 5, f) + b"\xe8" + _rel(TEXT + 10, TEXT + 0x10)
    code += b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    code += b"\x68" + struct.pack("<I", end) + b"\xc3"     # g: push end ; ret
    code += b"\xcc" * (a - TEXT - len(code))
    code += b"\xb8" + bytes.fromhex("33c0c3") + LONG_BODY + b"\xcc" * 16
    det = _detect(code)
    assert f in det.functions
    assert det.functions[f].end == end
    assert det.engine.instruction_covering(end) is not None
    assert end not in det.imm_harvested


def test_immediate_equal_to_a_switch_arm_is_rejected():
    """A switch arm parked straight after its function's last ret looks
    exactly like a packed callback; an immediate naming it is still the
    switch's arm, not a start."""
    # f:  cmp eax, 1 ; ja +7 ; jmp [eax*4 + T] ; ret
    # A0: (long body) ; A1: mov eax, 6 ; ret ; T: dd A0, A1
    # g:  push A0 ; ret
    f = TEXT + 0x10
    g = TEXT + 0x100
    code = b"\xe8" + _rel(TEXT + 5, f) + b"\xe8" + _rel(TEXT + 10, g)
    code += b"\xc3"
    code += b"\xcc" * (0x10 - len(code))
    head_len = 3 + 2 + 7 + 1
    a0 = f + head_len
    a1 = a0 + len(LONG_BODY)
    tbl = a1 + 6
    code += bytes.fromhex("83f801") + b"\x77\x07"
    code += b"\xff\x24\x85" + struct.pack("<I", tbl) + b"\xc3"
    code += LONG_BODY + bytes.fromhex("b806000000c3")
    code += struct.pack("<2I", a0, a1)
    code += b"\xcc" * (g - TEXT - len(code))
    code += b"\x68" + struct.pack("<I", a0) + b"\xc3" + b"\xcc" * 8
    det = _detect(code, harvest=False)
    # the arm is right after f's ret, in a gap: only the arm gate stops it
    assert det.functions[f].end == a0
    assert a0 in det._switch_arms() | det._loose_switch_arms()
    assert a0 not in det.imm_harvested
    assert a0 not in det.functions
