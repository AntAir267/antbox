"""Tail-jump targets the sweep decoded out of phase, and branches only data
decoded into (sweep 2026-12-13 L75, L76; after MisterAlex95/Xrecomp
2674824f and afb99af0, MIT).

Fixtures are synthetic: hand-assembled bytes, no game data.
"""
import struct

from tools.disasm.engine import DisasmEngine
from tools.disasm.functions import FunctionDetector
from tools.disasm.labels import LabelManager
from tools.disasm.loader import BinaryImage, SectionInfo

BASE = 0x10000


def detector(code, known=()):
    text = SectionInfo(".text", BASE, len(code), 0, len(code), False, True, "")
    image = BinaryImage("synthetic", bytes(code), BASE, len(code), BASE, 0, [text])
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    det = FunctionDetector(engine, image, None, LabelManager())
    for addr in known:
        det._add_candidate(addr, 1.0, "known")
    det.detect_all([text])
    return det, engine


def test_out_of_phase_tail_target_in_a_gap_becomes_a_start():
    # jmp good; [mov eax, imm32; ret]; jmp bad; [mov ecx, imm32; ret; ret]
    # good = BASE+17 is `xor eax,eax; mov [ecx],eax; ret` hidden in the
    # second mov's immediate; bad = BASE+7 is inside the first body.
    good, bad = BASE + 17, BASE + 7
    code = (b"\xe9" + struct.pack("<i", good - BASE - 5)
            + bytes.fromhex("b833c08901c3")
            + b"\xe9" + struct.pack("<i", bad - (BASE + 16))
            + bytes.fromhex("b933c08901c3c3"))
    det, engine = detector(code, known=(BASE + 5, BASE + 11))
    assert good in det.functions
    assert engine.instructions[good].mnemonic == "xor"
    assert bad not in det.functions
    assert det.functions[BASE + 5].end == BASE + 11


def test_jmp_only_data_decodes_into_adds_no_start():
    # f: jmp over; <inline data that decodes as `jmp phantom`>; over: ret.
    # The walk keeps the data inside f's range, and nothing reaches it.
    # Before, the phantom's target became a start. A known start at +0x20
    # bounds f, so the phantom's target lies in a gap.
    phantom = BASE + 0x40
    code = bytearray(b"\x90" * 0x60)
    code[0:2] = b"\xeb\x05"
    code[2:7] = b"\xe9" + struct.pack("<i", phantom - (BASE + 7))
    code[7] = 0xC3
    code[0x20] = 0xC3
    code[0x40:0x44] = bytes.fromhex("33c040c3")
    det, _ = detector(code, known=(BASE + 0x20,))
    assert det.functions[BASE].end == BASE + 8
    assert phantom not in det.functions



def test_tail_target_of_a_start_found_by_a_later_pass(monkeypatch):
    # g: mov ecx, 5; jmp h. h: xor eax, eax; ret, reached only by g's jmp.
    # g is found by a pass after the tail-jump loop (here: the immediates
    # pass, made to add it), so the loop must run again after those passes
    # (MechAssault 2's sub_003271CB, an immediate, -> 0x0009C1D0).
    g, h = BASE + 0x20, BASE + 0x40
    code = bytearray(b"\x90" * 0x60)
    code[0] = 0xC3
    code[0x20:0x25] = b"\xb9" + struct.pack("<I", 5)
    code[0x25:0x2A] = b"\xe9" + struct.pack("<i", h - (BASE + 0x2A))
    code[0x30] = 0xC3                     # a known start bounds g
    code[0x40:0x43] = bytes.fromhex("33c0c3")

    def late(self, sections):
        if g in self._candidates:
            return False
        self._add_candidate(g, 1.0, "imm_ref_target")
        return True
    monkeypatch.setattr(FunctionDetector, "_pass_imm_ref_targets", late)
    det, _ = detector(code, known=(BASE, BASE + 0x30))
    assert g in det.functions
    assert h in det.functions or h in det._alias_entries
