"""66-prefixed MMX opcodes are Pentium III MMX (sweep 2026-12-13 L133, D1 of
the 2026-12-21 decisions; tools/recomp/pentium3.py says why). The lifter
reads `66 0F FC /r` as `paddb mm, mm/m64`, as the Xbox CPU (no SSE2) does,
not as SSE2's `paddb xmm, xmm/m128`."""
import re

import pytest

from ._run_lifted import run, translate
from .pentium3 import PENTIUM3_MMX_OPCODES, mmx_without_opsize

RET = b"\xc3"
_MM_GLOBALS = "RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;"

# One plain (unprefixed) encoding per Pentium III MMX opcode, register and
# memory forms: [esi] / [esi+1] (unaligned, as MMX allows).
_PLAIN = [
    "0ffcc1", "0ffc06", "0ffd4e01", "0ffec1", "0ff8c1", "0ff9c1", "0ffac1",
    "0fecc1", "0fedc1", "0fe8c1", "0fe9c1", "0fdcc1", "0fddc1", "0fd8c1",
    "0fd9c1", "0fd5c1", "0fe5c1", "0ff5c1", "0fe0c1", "0fe3c1", "0feac1",
    "0feec1", "0fdac1", "0fdec1", "0fe4c1", "0f74c1", "0f75c1", "0f76c1",
    "0f64c1", "0f65c1", "0f66c1", "0f60c1", "0f61c1", "0f62c1", "0f68c1",
    "0f69c1", "0f6ac1", "0f63c1", "0f67c1", "0f6bc1", "0ff6c1", "0fdbc1",
    "0fdfc1", "0febc1", "0fefd3",
    "0ff1c1", "0fd1c1", "0fe1c1", "0ff2c1", "0fd2c1", "0fe2c1", "0ff3c1",
    "0fd3c1",
    "0f71d004", "0f71e003", "0f71f002", "0f72d004", "0f72e003", "0f72f002",
    "0f73d004", "0f73f002",
    "0f6ec8", "0f7ec8", "0f6e0e", "0f6fc1", "0f6f0e", "0f6f4e01", "0f7f0e",
    "0fe70e", "0f70c11b", "0fc5c103", "0fc4c105", "0fd7c1", "0ff7c1",
]


def test_every_mapped_opcode_is_tested():
    # emms (0F 77) has its own test: Capstone rejects 66 0F 77 outright
    assert {bytes.fromhex(p)[1] for p in _PLAIN} | {0x77} == PENTIUM3_MMX_OPCODES


def _mm_lines(c):
    """The statements of a lift that touch mm registers, comments off."""
    c = re.sub(r"/\*.*?\*/", "", c, flags=re.S)
    c = re.sub(r"//[^\n]*", "", c)
    return [ln.strip() for ln in c.splitlines()
            if re.search(r"\bmm[0-7]\b|MMX_", ln)]


@pytest.mark.parametrize("plain", _PLAIN)
def test_66_prefixed_mmx_opcode_lifts_as_the_mmx_instruction(plain):
    code = bytes.fromhex(plain)
    want = _mm_lines(translate(code + RET))
    got = translate(b"\x66" + code + RET)
    assert want, plain
    assert _mm_lines(got) == want, got
    assert not re.search(r"\bxmm[0-7]\b|XMM_", got), got


@pytest.mark.parametrize("reg_locals", [False, True])
def test_66_emms_is_emms_and_the_decode_goes_on(reg_locals):
    # Capstone has no instruction for 66 0F 77, so the function's decode
    # used to stop there and drop the rest
    c = translate(bytes.fromhex("660f77 0ffcc1") + RET, reg_locals)
    assert "emms" in c and "MMX_PADDB(mm0, mm1)" in c and "return" in c, c
    got = run(bytes.fromhex("660f77 b805000000") + RET, reg_locals=reg_locals,
              extra=_MM_GLOBALS)                    # emms; mov eax, 5
    assert got["eax"] == 5


def test_66_with_other_prefixes_and_order():
    # ds: 66 paddb mm0,[esi] and 66 ds: ... -- the 66 goes, the rest stays
    want = _mm_lines(translate(bytes.fromhex("3e0ffc06") + RET))
    for code in ("3e660ffc06", "663e0ffc06", "66660ffc06"):
        assert _mm_lines(translate(bytes.fromhex(code) + RET)) == want, code


@pytest.mark.parametrize("code, keep", [
    ("660fd4c1", "xmm0"),        # paddq: SSE2 only, no Pentium III form
    ("660ff4c1", "xmm0"),        # pmuludq
    ("660ffbc1", "xmm0"),        # psubq
    ("660f6cc1", "xmm0"),        # punpcklqdq
    ("660f73d804", "xmm0"),      # psrldq (73 /3)
    ("660f73f804", "xmm0"),      # pslldq (73 /7)
    ("f30f6fc1", "xmm0"),        # movdqu: F3, not 66
    ("660f28c1", "xmm0"),        # movapd: an SSE opcode, not MMX
])
def test_other_forms_are_left_alone(code, keep):
    from .disasm import Disassembler
    raw = bytes.fromhex(code)
    insn = Disassembler().disassemble_function(raw, 0x1000, 0x1000 + len(raw))[0]
    assert insn.size == len(raw)
    assert [o.reg for o in insn.operands if o.type == "reg"][0] == keep, insn
    c = re.sub(r"/\*.*?\*/", "", translate(raw + RET), flags=re.S)
    assert keep in c


@pytest.mark.parametrize("reg_locals", [False, True])
def test_66_paddb_runs_on_mm_registers_and_8_bytes(reg_locals):
    # movq mm0,[esi]; 66 paddb mm0,[esi+9] (unaligned m64); movd eax,mm0;
    # psrlq mm0,32; movd edx,mm0. As SSE2 the paddb wrote xmm0 and eax/edx
    # were the untouched mm0's.
    code = bytes.fromhex("0f6f06 660ffc4609 0f7ec0 0f73d020 0f7ec2") + RET
    a = bytes(range(1, 9))
    b = bytes([0x10] * 8) + b"\xEE" * 8
    got = run(code, {"esi": 0x1000}, mem={0x1000: a, 0x1009: b},
              reg_locals=reg_locals, extra=_MM_GLOBALS)
    assert got["eax"] == 0x14131211 and got["edx"] == 0x18171615, got


def test_mmx_without_opsize_rule():
    f = lambda h: (mmx_without_opsize(bytes.fromhex(h)) or b"").hex() or None
    assert f("660ffcc1") == "0ffcc1"
    assert f("26660ffc06") == "260ffc06"
    assert f("0ffcc1") is None                  # no 66
    assert f("66f30f6fc1") is None              # F3 picks another instruction
    assert f("f0660ffc06") is None              # lock: #UD
    assert f("660f73d804") is None              # psrldq
    assert f("660f73d004") == "0f73d004"        # psrlq imm
    assert f("6689c1") is None                  # mov cx,ax
    assert f("660f") is None and f("66") is None
    assert f("660f77") == "0f77"                # emms: no ModRM
    assert f("660ffc") is None                  # paddb needs its ModRM
    assert f("660fe7c1") is None                # movntq: memory only
    assert f("660fd701") is None                # pmovmskb: registers only
    assert f("660f711004") is None              # psrlw imm: registers only
    assert f("660ff7c1") == "0ff7c1"            # maskmovq mm, mm
    assert not PENTIUM3_MMX_OPCODES & {0xD4, 0xF4, 0xFB, 0x6C, 0x6D, 0xD6}


def test_decoder_records_them_for_the_regen_census():
    from .disasm import Disassembler
    d = Disassembler()
    code = bytes.fromhex("0ffcc1 660ffcc1 660fd4c1") + RET
    insns = d.disassemble_function(code, 0x1000, 0x1000 + len(code))
    assert [i.mnemonic for i in insns[:3]] == ["paddb", "paddb", "paddq"]
    assert insns[1].op_str == "mm0, mm1" and insns[1].size == 4
    assert insns[1].bytes_hex == "660ffcc1"
    assert d.pentium3_mmx == {0x1003}
