"""A small 32-bit x86 encoder: just enough to spell the instruction forms the
difftest runs. Every encoding it produces is checked back through Capstone by
the tests (test_difftest.py), so a slip here shows up as a wrong mnemonic, not
as a puzzling divergence."""
import struct
from dataclasses import dataclass

R32 = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
R16 = ("ax", "cx", "dx", "bx", "sp", "bp", "si", "di")
R8 = ("al", "cl", "dl", "bl", "ah", "ch", "dh", "bh")

EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI = range(8)


@dataclass(frozen=True)
class Mem:
    """[base + index*scale + disp]; base/index are register numbers or None."""
    base: object = None
    index: object = None
    scale: int = 1
    disp: int = 0

    def regs(self):
        return {r for r in (self.base, self.index) if r is not None}


def imm8(v):
    return struct.pack("<B", v & 0xFF)


def imm16(v):
    return struct.pack("<H", v & 0xFFFF)


def imm32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def modrm(reg, rm):
    """ModRM (+SIB, +disp) for a register field and an r/m that is either a
    register number or a Mem."""
    reg &= 7
    if isinstance(rm, int):
        return bytes([0xC0 | (reg << 3) | (rm & 7)])
    m = rm
    if m.base is None and m.index is None:
        return bytes([(reg << 3) | 5]) + imm32(m.disp)
    disp = m.disp
    if disp == 0 and m.base is not None and m.base != EBP:
        mod, dbytes = 0, b""
    elif -128 <= disp <= 127 and m.base is not None:
        mod, dbytes = 1, imm8(disp)
    else:
        mod, dbytes = 2, imm32(disp)
    if m.index is None and m.base != ESP:
        return bytes([(mod << 6) | (reg << 3) | m.base]) + dbytes
    ss = {1: 0, 2: 1, 4: 2, 8: 3}[m.scale]
    index = 4 if m.index is None else m.index
    assert m.index != ESP, "esp cannot be an index"
    if m.base is None:
        # [index*scale + disp32]: mod 00, base 101
        return (bytes([(reg << 3) | 4, (ss << 6) | (index << 3) | 5])
                + imm32(disp))
    return bytes([(mod << 6) | (reg << 3) | 4,
                  (ss << 6) | (index << 3) | m.base]) + dbytes


def op(opcode, reg, rm, *, p66=False, prefix=b"", tail=b""):
    """prefix + [66] + opcode + modrm(reg, rm) + tail."""
    if isinstance(opcode, int):
        opcode = bytes([opcode])
    return prefix + (b"\x66" if p66 else b"") + opcode + modrm(reg, rm) + tail


def absmem(addr):
    return Mem(disp=addr)
