"""Segment register push/pop moves esp by the operand size.

In 32-bit code `push es` takes a full dword (Intel SDM, PUSH), so a function
that brackets a string op with push es / pop es keeps its frame offsets.
Only a 66-prefixed form moves esp by 2.
"""

from tools.recomp.disasm import Operand
from tools.recomp.lifter import Instruction, Lifter


def _lift(mnemonic, reg, hexbytes):
    insn = Instruction(0x1000, len(hexbytes) // 2, mnemonic, reg, hexbytes)
    insn.operands = [Operand(type="reg", reg=reg)]
    return " ".join(Lifter().lift_instruction(insn))


def test_segment_push_is_a_dword():
    for reg, hexbytes in (("es", "06"), ("cs", "0e"), ("ss", "16"),
                          ("ds", "1e"), ("fs", "0fa0"), ("gs", "0fa8")):
        out = _lift("push", reg, hexbytes)
        assert out.startswith("PUSH32(esp, 0 /* seg:"), (reg, out)


def test_segment_pop_is_a_dword():
    for reg, hexbytes in (("es", "07"), ("ds", "1f"), ("fs", "0fa1")):
        out = _lift("pop", reg, hexbytes)
        assert "POP32(esp, _tmp)" in out, (reg, out)


def test_prefixed_segment_push_pop_is_a_word():
    assert _lift("push", "es", "6606").startswith("esp -= 2;")
    assert _lift("pop", "es", "6607").startswith("esp += 2;")
