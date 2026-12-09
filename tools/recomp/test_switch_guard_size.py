"""
Self-check: a switch table is sized by the bounds check in front of it.

Run: python3 tools/recomp/test_switch_guard_size.py

MSVC guards a dense switch with

    cmp  eax, 2
    ja   default            ; eax is 0..2 below here
    jmp  [eax*4 + table]

so the table has exactly three entries. The readers used to take entries until
one stopped looking like an arm, up to 256, so a table followed by another
in-function address (the next table, a pointer array) gained a fourth arm that
the index can never select. The bounds check now sets the size; a jmp without
one keeps the old reader.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp import config  # noqa: E402
from tools.recomp.disasm import Disassembler  # noqa: E402
from tools.recomp.lifter import switch_guard_counts  # noqa: E402
from tools.recomp.translator import FunctionTranslator  # noqa: E402

BASE = 0x00010000
TABLE = BASE + 16


def _install(image):
    config._install(
        [config.Section(".text", BASE, len(image), 0x0000, len(image), True)],
        entry_point=BASE, kernel_thunk_addr=BASE, origin="switch-guard-test")


def _image(guard):
    """guard; jmp [eax*4 + TABLE]; table of 3 arms + one stray in-function
    dword (the default arm's address); arms; default."""
    code = guard
    code += b"\xFF\x24\x85" + TABLE.to_bytes(4, "little")
    code += b"\x90" * (TABLE - BASE - len(code))
    arms = [TABLE + 16 + 6 * n for n in range(3)]
    default = TABLE + 16 + 18
    code += b"".join(a.to_bytes(4, "little") for a in arms)
    code += default.to_bytes(4, "little")          # not part of the table
    for n in range(3):
        code += b"\xB8" + n.to_bytes(4, "little") + b"\xC3"
    code += b"\x33\xC0\xC3"                        # default: xor eax,eax; ret
    return code, arms, default


def _ja_guard(default):
    # cmp eax, 2; ja default -- ja is rel8 from BASE+5
    return b"\x83\xF8\x02\x77" + bytes([default - (BASE + 5)])


def _translate(image):
    _install(image)
    db = {BASE: {"start": f"0x{BASE:08X}", "end": BASE + len(image),
                 "_addr": BASE, "size": len(image)}}
    return FunctionTranslator(image, db).translate_function(BASE, db[BASE])


def test_guard_sizes_the_lifted_switch():
    _, _, default = _image(b"\x90" * 5)
    code, arms, _ = _image(_ja_guard(default))
    out = _translate(code)
    assert "switch: 3 entries" in out, out
    for arm in arms:
        assert f"if (_jt == 0x{arm:08X}u)" in out, f"arm {arm:#x} missing"
    assert f"if (_jt == 0x{default:08X}u)" not in out, \
        "the dword after the table became an arm"


def test_unguarded_table_keeps_the_old_reader():
    # Without a bounds check nothing proves the size: the stray in-function
    # dword is still read as an arm, as before.
    code, _, _ = _image(b"\x90" * 5)
    out = _translate(code)
    assert "switch: 4 entries" in out, out


def _counts(raw):
    _install(raw + b"\x00" * 64)
    insns = Disassembler().disassemble_function(raw, BASE, BASE + len(raw))
    return switch_guard_counts(insns)


def test_guard_shapes():
    jmp = b"\xFF\x24\x85" + TABLE.to_bytes(4, "little")
    # ja: imm+1 entries
    assert list(_counts(b"\x83\xF8\x07\x77\x10" + jmp).values()) == [8]
    # jae: imm entries
    assert list(_counts(b"\x83\xF8\x07\x73\x10" + jmp).values()) == [7]
    # compare on another register: no proof
    assert _counts(b"\x83\xF9\x07\x77\x10" + jmp) == {}
    # signed branch: a negative index passes it, no proof
    assert _counts(b"\x83\xF8\x07\x7F\x10" + jmp) == {}
    # index rewritten between check and jmp (byte index table): no proof
    assert _counts(b"\x83\xF8\x07\x77\x17"
                   b"\x0F\xB6\x80" + TABLE.to_bytes(4, "little") + jmp) == {}


def test_recovered_cfg_reader_honours_the_guard():
    code, arms, _ = _image(b"\x90" * 5)
    _install(code)
    db = {BASE: {"start": f"0x{BASE:08X}", "end": BASE + len(code),
                 "_addr": BASE, "size": len(code)}}
    tr = FunctionTranslator(code, db)
    end = BASE + len(code)
    assert tr._read_local_jump_table(TABLE, BASE, end, guard=3) == arms
    assert len(tr._read_local_jump_table(TABLE, BASE, end)) == 4


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")
