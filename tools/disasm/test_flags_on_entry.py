"""
Self-check: an immediate that names code reading flags it never set is not a
function start.

Run: python3 tools/disasm/test_flags_on_entry.py

No caller hands a function its flags. An address whose first instructions
read one before anything writes it -- a jcc, an adc, a setcc -- is the rest of
another body, entered by a branch from code that did the compare. Taken as a
start it splits that body and the compare is lost (spriteice/xboxrecomp
3d838fd: JSRF's IOCTL code 0x74004 named such a jne, MIT).

_starts_clean already refuses the jcc right after another body's cmp. This is
the shape it cannot see: an out-of-line block after a ret, padded with nops.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import FunctionDetector  # noqa: E402
from tools.disasm.labels import LabelManager  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402
from tools.disasm.xrefs import build_xrefs  # noqa: E402

BASE = 0x00010000
TEXT = BASE + 0x1000


def imm32(v):
    return v.to_bytes(4, "little")


def detect(code):
    raw = bytes(0x1000) + code
    text = SectionInfo(".text", TEXT, len(code), 0x1000, len(code), False,
                       True, "")
    image = BinaryImage("t.xbe", raw, BASE, 0x1000 + len(code), TEXT, 0,
                        sections=[text])
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    engine.resync_jump_tables()
    det = FunctionDetector(engine, image, build_xrefs(engine, image),
                           LabelManager())
    det.detect_all([text])
    return det


def _image(target_body):
    """F at TEXT takes the address of the block at TEXT+0x10, which sits
    after F's ret and nop padding."""
    target = TEXT + 0x10
    code = b"\x55\x8B\xEC"                     # push ebp; mov ebp, esp
    code += b"\xB8" + imm32(target)            # mov eax, target
    code += b"\x5D\xC3"                        # pop ebp; ret
    code += b"\x90" * (0x10 - len(code))
    code += target_body
    return code, target


def test_flag_reader_is_not_a_start():
    # jne +3; xor eax, eax; ret; mov al, 1; ret
    code, target = _image(b"\x75\x03\x33\xC0\xC3\xB0\x01\xC3")
    det = detect(code)
    assert target not in det.functions, "a jne block became a function"


def test_carry_reader_is_not_a_start():
    # adc eax, 0; ret
    code, target = _image(b"\x83\xD0\x00\xC3")
    assert target not in detect(code).functions


def test_flag_writer_first_is_a_start():
    # cmp ecx, 1; jne +3; xor eax, eax; ret; mov al, 1; ret
    code, target = _image(b"\x83\xF9\x01\x75\x03\x33\xC0\xC3\xB0\x01\xC3")
    assert target in detect(code).functions


def test_engine_probe():
    code, target = _image(b"\x9C\x58\xC3")     # pushfd; pop eax; ret
    det = detect(code)
    assert not det.engine.reads_flags_on_entry(target), "pushfd saves flags"
    assert target in det.functions
    # inc leaves CF: inc eax; adc ebx, 0 reads a carry nobody set
    code, target = _image(b"\x40\x83\xD3\x00\xC3")
    assert detect(code).engine.reads_flags_on_entry(target)
    # fcomip defines ZF/PF/CF before the ja
    code, target = _image(b"\xDF\xF1\x77\x01\xC3\xC3")
    assert not detect(code).engine.reads_flags_on_entry(target)


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")
