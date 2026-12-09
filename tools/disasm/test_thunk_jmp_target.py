"""A call target that is only a direct jmp makes the jmp's target a function.

XAPI's XInitDevices is a five-byte `jmp USBD_Init`, and in the XPP section
USBD_Init sits right after a USB descriptor table. The linear sweep walks the
table as code and comes out of phase, so the body's first instruction is never
decoded: the tail jump lands inside a decoded instruction, nothing makes it a
start, and the lifter leaves a stub (BLACK, 0x0027D058, 2026-12-07). The call
pass now follows such a thunk to its target and realigns there when the bytes
probe as a function body. Only targets reached this way are decoded; the
table is not decoded anew.

Fixtures are synthetic: hand-assembled bytes, no game data.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))

from test_tail_call_and_table_pointers import TEXT, _detect  # noqa: E402

TABLE = TEXT + 0x10
BODY = TEXT + 0x18
THUNK = TEXT + 0x30


def _image(call_thunk=True):
    """
        TEXT+0x00: call THUNK ; ret            (or two nops and a ret)
        TEXT+0x10: table: 01 00 00 00 3C D0 27 B8   (the B8 swallows BODY's start)
        TEXT+0x18: BODY:  push ebp ; lea ebp, [esp-0x70] ; xor eax, eax ; leave ; ret
        TEXT+0x30: THUNK: jmp BODY
    """
    if call_thunk:
        code = b"\xe8" + struct.pack("<i", THUNK - (TEXT + 5)) + b"\xc3"
    else:
        code = b"\x90\x90\xc3"
    code += b"\xcc" * (0x10 - len(code))
    code += bytes.fromhex("010000003cd027b8")
    code += bytes.fromhex("558d6c249033c0c9c3")
    code += b"\xcc" * (0x30 - len(code))
    code += b"\xe9" + struct.pack("<i", BODY - (THUNK + 5))
    code += b"\xcc" * 11
    return code


def test_a_thunks_target_after_a_table_is_a_function():
    det = _detect(_image())
    assert THUNK in det.functions
    assert BODY in det.functions, sorted(hex(a) for a in det.functions)
    assert det.functions[BODY].end == BODY + 9
    # whatever the boundary passes make of the table (here: a start after
    # int3 padding), it no longer runs through BODY: it stops at the end of
    # the instruction that straddles BODY's start
    t = det.functions.get(TABLE)
    assert t is None or t.end <= BODY + 4


def test_without_a_caller_the_table_is_left_alone():
    det = _detect(_image(call_thunk=False))
    assert BODY not in det.functions


def test_an_entry_jmp_inside_its_own_body_does_not_split_it():
    # f: jmp TEST ; LOOP: inc eax ; TEST: cmp eax, 10 ; jl LOOP ; ret
    f = TEXT + 0x40
    code = b"\xe8" + struct.pack("<i", f - (TEXT + 5)) + b"\xc3"
    code += b"\xcc" * (0x40 - len(code))
    code += b"\xeb\x01" + b"\x40" + b"\x83\xf8\x0a" + b"\x7c\xfa" + b"\xc3"
    code += b"\xcc" * 16
    det = _detect(code)
    assert f in det.functions
    assert f + 3 not in det.functions
    assert det.functions[f].end == f + 9
