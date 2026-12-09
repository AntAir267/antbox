"""block_tail_jump: a direct jmp names its target, anything else names none;
the answer and the section bytes are built once.

Upstream xboxrecomp #390 (ef9ee55b, rtaranu, MIT): the probes asked the same
questions every pass (with --xdk-sigs a Wreckless disasm went 7 s -> 32 s).
AntBox has no _probes_as_tail_body, so upstream's _Proven view is not taken.
Fixtures are synthetic: hand-assembled bytes, no game data.
"""

import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402

VA = 0x00011000


def _image(code, virtual_size=None, raw_size=None):
    sec = SectionInfo(name=".text", virtual_addr=VA,
                      virtual_size=virtual_size or 0x1000,
                      raw_addr=0, raw_size=raw_size or len(code), writable=False,
                      executable=True, flags="")
    img = BinaryImage(filepath="", raw_data=code, base_address=VA - 0x1000,
                      image_size=len(code), entry_point=VA,
                      kernel_thunk_addr=0, sections=[sec])
    return img, sec


def _tail(code, max_insns=256):
    return DisasmEngine(_image(code)[0]).block_tail_jump(VA, max_insns=max_insns)


def test_near_jmp_names_its_target():
    code = b"\x55\xe9" + struct.pack("<i", 0x100)       # push ebp; jmp rel32
    assert _tail(code) == VA + 6 + 0x100


def test_short_jmp_backwards_names_its_target():
    assert _tail(b"\x90\x90\xeb\xfc") == VA              # nop; nop; jmp -4


def test_indirect_jmp_names_nothing():
    assert _tail(b"\x90\xff\xe0") is None                       # jmp eax
    assert _tail(b"\x90\xff\x25" + struct.pack("<I", VA)) is None  # jmp [VA]


def test_ret_block_names_nothing():
    assert _tail(b"\x90\xc3\xeb\x00") is None


def test_jmp_past_the_limit_names_nothing():
    code = b"\x90\x90\x90\xeb\x00"
    assert _tail(code, max_insns=3) is None
    assert _tail(code, max_insns=4) == VA + 5


def test_section_data_is_built_once():
    # The file goes on past the section, so a slice is a fresh copy each time.
    img, sec = _image(b"\x90\xc3\xcc\xcc", virtual_size=0x20, raw_size=2)
    first = img.get_section_data(sec)
    assert img.get_section_data(sec) is first
    assert first == b"\x90\xc3"


def test_block_tail_jump_decodes_a_block_once():
    img, _ = _image(b"\x90\xeb\xfd")                    # nop; jmp VA
    engine = DisasmEngine(img)
    calls = []
    inner = engine._block_tail_jump
    engine._block_tail_jump = lambda *a: calls.append(a) or inner(*a)
    assert engine.block_tail_jump(VA) == VA
    assert engine.block_tail_jump(VA) == VA
    assert len(calls) == 1
    assert engine.block_tail_jump(VA, max_insns=1) is None   # another question
    assert len(calls) == 2
