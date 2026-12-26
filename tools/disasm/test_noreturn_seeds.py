"""Noreturn calls end a body, and the routines kernel objects and __try scope
tables name are entries (sweep 2026-12-13 L224, L254; after
MisterAlex95/Xrecomp 96e99113 and b0eac087, MIT).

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
from tools.disasm.test_tail_call_and_table_pointers import Image as _Image  # noqa: E402
from tools.disasm.xrefs import XRefTracker  # noqa: E402
from tools.recomp.seh3 import EXCEPT_HANDLER3  # noqa: E402

TEXT = 0x10000
DATA = 0x20000
# Kernel thunk slots in .data: call [slot] reaches the import.
SLOT = {"PsTerminateSystemThread": DATA + 0x00, "KeInitializeApc": DATA + 0x04,
        "NtQueueApcThread": DATA + 0x08, "PsCreateSystemThreadEx": DATA + 0x0C}


class Image(_Image):
    def __init__(self, code, data):
        super().__init__(code, data)
        self.kernel_imports = [SimpleNamespace(name=n, thunk_addr=a)
                               for n, a in SLOT.items()]


def detect(code, data=b"\0" * 0x40):
    image = Image(bytes(code), bytes(data))
    engine = DisasmEngine(image)
    engine.linear_sweep(image.text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.detect_all([image.text])
    return det


def call(at, target):
    return b"\xe8" + struct.pack("<i", target - (at + 5))


def call_slot(name):
    return b"\xff\x15" + struct.pack("<I", SLOT[name])


def layout(*parts):
    """parts: (offset, bytes); the rest is nop, so nothing is padding by
    accident and no start comes from the int3-boundary rule unless asked."""
    code = bytearray(b"\x90" * 0x200)
    for off, raw in parts:
        code[off:off + len(raw)] = raw
    return code


def test_call_padded_with_int3_ends_the_body():
    # entry calls quit; quit = push 1; call do_exit; int3 x3; then `after`,
    # which nothing names. do_exit reads as returning (xor eax,eax; ret).
    quit_, do_exit, after = TEXT + 0x20, TEXT + 0x60, TEXT + 0x30
    code = layout(
        (0x00, call(TEXT, quit_) + call(TEXT + 5, do_exit) + b"\xc3"),
        (0x20, b"\x6a\x01" + call(quit_ + 2, do_exit) + b"\xcc" * 9),
        (0x30, bytes.fromhex("8b442404 40 c3")),
        (0x60, bytes.fromhex("33c0 c3")),
    )
    det = detect(code)
    assert after in det.functions
    assert det.functions[quit_].end == quit_ + 7


def test_call_followed_by_code_or_a_reached_int3_goes_on():
    # keep_going: jz over the call and its int3 -- the code after is the
    # body's. trapped: jz onto the int3 itself, a trap. after_code: no int3.
    keep, trapped, after_code, do_exit = (TEXT + 0x20, TEXT + 0x40,
                                          TEXT + 0x60, TEXT + 0x100)
    code = layout(
        (0x00, call(TEXT, keep) + call(TEXT + 5, trapped)
         + call(TEXT + 10, after_code) + call(TEXT + 15, do_exit) + b"\xc3"),
        # test eax,eax; jz +6; call do_exit; int3; xor eax,eax; inc eax; ret
        (0x20, bytes.fromhex("85c0 7406") + call(keep + 4, do_exit)
         + bytes.fromhex("cc 33c0 40 c3")),
        # test eax,eax; jz +5 (onto the int3); call do_exit; int3; mov eax,1; ret
        (0x40, bytes.fromhex("85c0 7405") + call(trapped + 4, do_exit)
         + bytes.fromhex("cc b801000000 c3")),
        (0x60, call(after_code, do_exit) + bytes.fromhex("b802000000 c3")),
        (0x100, bytes.fromhex("33c0 c3")),
    )
    det = detect(code)
    assert det.functions[after_code].end == after_code + 11
    assert not {keep + 10, trapped + 10, after_code + 5} & set(det.functions)


def test_noreturn_kernel_call_ends_the_body():
    # push 0; call [PsTerminateSystemThread], then straight into more code
    # nothing names.
    worker = TEXT + 0x20
    code = layout(
        (0x00, call(TEXT, worker) + b"\xc3"),
        (0x20, b"\x6a\x00" + call_slot("PsTerminateSystemThread")
         + bytes.fromhex("8b442404 c3")),
    )
    det = detect(code)
    assert det.functions[worker].end == worker + 8


def test_apc_routines_are_entries():
    # push routine; push 0; call [KeInitializeApc] (and NtQueueApcThread):
    # each routine is a loop (no ret) right after a ret, nothing else names it.
    setup = TEXT
    apc, queued = TEXT + 0x40, TEXT + 0x80
    code = layout(
        (0x00, b"\x68" + struct.pack("<I", apc) + b"\x6a\x00"
         + call_slot("KeInitializeApc")
         + b"\x68" + struct.pack("<I", queued) + call_slot("NtQueueApcThread")
         + b"\xc3"),
        (0x3F, b"\xc3" + bytes.fromhex("40 ebfd")),
        (0x7F, b"\xc3" + bytes.fromhex("48 ebfd")),
    )
    det = detect(code)
    assert setup in det.functions
    assert apc in det.functions
    assert queued in det.functions


def test_eh3_scope_table_filter_and_handler_are_entries():
    # An inline EH3 frame; the filter and the __except block sit after the
    # ret with no padding, named only by the scope table in .data. The
    # data-pointer pass already takes both (as aliases): this pins it, so
    # L224 needed no scope-table pass of its own.
    func, handler3 = TEXT, TEXT + 0x100
    scope = DATA + 0x20
    body = (bytes.fromhex("55 8bec 6aff 68") + struct.pack("<I", scope)
            + b"\x68" + struct.pack("<I", handler3)
            + bytes.fromhex("64a100000000 50 64892500000000")
            + bytes.fromhex("33c0 8be5 5d c3"))
    filt = func + len(body)
    exc = filt + 6
    code = layout(
        (0x00, body + bytes.fromhex("b801000000 c3")      # filter: mov eax,1; ret
         + bytes.fromhex("8b65e8 33c0 40 c3")),            # __except block
        (0x100, EXCEPT_HANDLER3 + b"\xc3"),
    )
    data = bytearray(0x40)
    data[0x20:0x2C] = struct.pack("<III", 0xFFFFFFFF, filt, exc)
    det = detect(code, data)
    found = set(det.functions) | set(det._alias_entries)
    assert filt in found and exc in found


def test_routine_through_two_wrappers_is_an_entry():
    # (L252, after MisterAlex95/Xrecomp 55e7cfa7, MIT.) creator hands its
    # argument to PsCreateSystemThreadEx; w1 and w2 each forward their own
    # [ebp+8]; main pushes the routine to w2, and main2 hands another to w1
    # through a register. Each routine is a loop right after a ret.
    creator, w1, w2, main, main2 = (TEXT + 0x20, TEXT + 0x40, TEXT + 0x60,
                                    TEXT + 0x80, TEXT + 0xA0)
    routine, routine2 = TEXT + 0xC1, TEXT + 0xD1

    def wrapper(at, target):
        # push ebp; mov ebp,esp; push [ebp+8]; call target; pop ebp; ret
        return bytes.fromhex("55 8bec ff7508") + call(at + 6, target) + b"\x5d\xc3"

    code = layout(
        (0x00, call(TEXT, main) + call(TEXT + 5, main2) + b"\xc3"),
        (0x20, bytes.fromhex("ff742404 6a00") + call_slot("PsCreateSystemThreadEx")
         + b"\xc3"),
        (0x40, wrapper(w1, creator)),
        (0x60, wrapper(w2, w1)),
        (0x80, b"\x68" + struct.pack("<I", routine) + call(main + 5, w2) + b"\xc3"),
        (0xA0, b"\xb8" + struct.pack("<I", routine2) + b"\x50"
         + call(main2 + 6, w1) + b"\xc3"),
        (0xC0, b"\xc3" + bytes.fromhex("40 ebfd")),
        (0xD0, b"\xc3" + bytes.fromhex("48 ebfd")),
    )
    det = detect(code)
    assert routine in det.functions
    assert routine2 in det.functions
