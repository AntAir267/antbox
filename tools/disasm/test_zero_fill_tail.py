"""
Self-check: an instruction that ends in a section's zero fill decodes whole.

Run: python3 tools/disasm/test_zero_fill_tail.py

The XBE loader maps a section's raw data and zero-fills it up to virtual_size,
and the linker trims trailing zeros from the raw data. So the last instruction
of a section can end in the fill: `mov dword ptr [eax], 0` is C7 00 00 00 00 00
and the file holds only C7 00. Decoding raw_size bytes lost it (and a read
across the raw end took the next section's file bytes instead of zeros).

The fill is decoded for that instruction only: nothing may start in it, since
zeros decode as `add [eax], al` and would seed phantom functions (see
loader.get_code_sections).
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402

BASE = 0x00010000
TEXT = BASE + 0x1000
# push ebp; mov ebp, esp; pop ebp; ret; then the trimmed `mov [eax], 0`
CODE = bytes.fromhex("558BEC5DC3" "C700")
# The file continues with another section's bytes, which must not be read
# as the tail of .text.
NEXT = bytes.fromhex("FFFFFFFFFFFFFFFF")


def _image():
    raw = bytearray(0x1000) + CODE + NEXT
    text = SectionInfo(".text", TEXT, 0x40, 0x1000, len(CODE), False, True,
                       "")
    return BinaryImage("test.xbe", bytes(raw), BASE, 0x2000, TEXT, 0,
                       sections=[text]), text


def test_trimmed_instruction_decodes_from_the_fill():
    image, text = _image()
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    last = engine.instructions.get(TEXT + 5)
    assert last is not None, sorted(engine.instructions)
    assert last.mnemonic == "mov" and last.size == 6, last


def test_nothing_starts_in_the_fill():
    image, text = _image()
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    assert all(a < TEXT + len(CODE) for a in engine.instructions), \
        sorted(hex(a) for a in engine.instructions)
    engine.decode_at(TEXT + len(CODE))
    assert all(a < TEXT + len(CODE) for a in engine.instructions)


def test_reads_past_the_raw_end_see_zeros():
    image, _ = _image()
    tail = image.read_bytes_at_va(TEXT + 5, 6)
    assert tail == bytes.fromhex("C70000000000"), tail.hex()
    assert image.read_u32_at_va(TEXT + 5) == 0xC7
    # Stops at the section's virtual end.
    assert len(image.read_bytes_at_va(TEXT + 5, 0x100)) == 0x40 - 5
    # Section data itself is unchanged: the fill is for decoding only.
    assert image.get_section_data(_image()[1]) == CODE


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")
