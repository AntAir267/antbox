"""A switch arm right after a ret is never a gap function.

MSVC lays a switch's arms back to back, each ending in its own ret, so the
next arm sits straight after a ret with no padding -- exactly what the gap
pass looks for -- and a constant-returning arm (`mov eax, n; ret`) probes as a
whole small function. Started there, it clamps the function that dispatches
to it and leaves the arms past it owned by nothing (apexJCL/xboxrecomp
804060e, 609be93, MIT: SSX 3's memcpy). _pass_jump_table_followers already
refuses arms; the gap pass now does too.

The arm is put in a gap by hand (the owner's end cut short), the state a
mis-sized owner leaves; on MA2 and Maximum Chase no arm reached the pass.
Synthetic bytes.

Run: python3 tools/disasm/test_gap_prologue_arm.py
"""
import os
import struct
import sys
from types import SimpleNamespace

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import Function, FunctionDetector  # noqa: E402
from tools.disasm.labels import LabelManager  # noqa: E402
from tools.disasm.xrefs import XRefTracker  # noqa: E402

BASE = 0x10000


class Image:
    base_address = BASE
    entry_point = BASE

    def __init__(self, data):
        self.data = data
        self.image_size = len(data)
        self.section = SimpleNamespace(name=".text", virtual_addr=BASE,
                                       virtual_size=len(data), executable=True)
        self.sections = [self.section]

    def get_section_at_va(self, addr):
        return self.section if BASE <= addr < BASE + len(self.data) else None

    def get_section_data(self, section):
        return self.data

    def get_decode_data(self, section):
        return self.data

    def read_bytes_at_va(self, addr, size):
        return self.data[addr - BASE:addr - BASE + size]

    def read_u32_at_va(self, addr):
        off = addr - BASE
        if off < 0 or off + 4 > len(self.data):
            return None
        return struct.unpack_from("<I", self.data, off)[0]


def _fixture():
    """cmp eax, 2; ja arm0; jmp [eax*4 + TABLE]; arms (mov eax, n; ret);
    int3 to a dword; TABLE."""
    head_len = 3 + 2 + 7
    arms = [BASE + head_len + 6 * i for i in range(3)]
    after_arms = arms[-1] + 6
    table = after_arms + (-after_arms) % 4
    code = b"\x83\xf8\x02" + b"\x77" + bytes([arms[0] - (BASE + 5)])
    code += b"\xff\x24\x85" + struct.pack("<I", table)
    for i in range(3):
        code += b"\xb8" + struct.pack("<I", i + 1) + b"\xc3"
    code += b"\xcc" * (table - after_arms)
    code += b"".join(struct.pack("<I", a) for a in arms)
    code += b"\xcc" * 16
    return code, arms


def test_arm_after_a_ret_is_not_a_gap_start():
    code, arms = _fixture()
    image = Image(code)
    engine = DisasmEngine(image)
    engine.linear_sweep(image.section)
    engine.resync_jump_tables()
    assert set(arms) <= set(engine.jump_table_entries(
        min(engine.jump_tables))), "fixture: table not measured"
    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    # The owner cut short after its first arm: arms 1 and 2 are in a gap,
    # each straight after a ret.
    det.functions = {BASE: Function(BASE, arms[1], "sub_owner")}
    assert engine.probes_as_constant_stub(arms[1]), "fixture: arm must probe"
    det._pass_gap_prologues([image.section])
    assert not set(arms) & set(det._candidates), det._candidates


if __name__ == "__main__":
    test_arm_after_a_ret_is_not_a_gap_start()
    print("ok")
