"""tools/xdk/api_sig.py: the code signatures the API fast-path handlers check
(src/kernel/xbox_api_d3d.c code_sig hashes the same way)."""
import pytest

from tools.xdk import api_sig as S


def body(glob: int, call_from: int, target: int, imm: int = 0x41E9C) -> bytes:
    # mov eax, [glob]; mov dword [eax], imm; call target; ret 4
    rel = (target - (call_from + 11 + 5)) & 0xFFFFFFFF
    return (b"\xA1" + glob.to_bytes(4, "little")
            + b"\xC7\x00" + imm.to_bytes(4, "little")
            + b"\xE8" + rel.to_bytes(4, "little") + b"\xC2\x04\x00")


def test_same_code_other_addresses():
    a = body(0x000F9500, 0x000E8000, 0x000EDE90)
    b = body(0x000BD3E0, 0x000AE000, 0x000B1DE0)
    h, absl, rels = S.signature(a, 0x000E8000, b, 0x000AE000)
    assert absl == [1] and rels == [12]
    mask = [False] * len(a)
    for o in absl + rels:
        for k in range(4):
            mask[o + k] = True
    assert h == S.fnv_masked(a, mask) == S.fnv_masked(b, mask)
    assert S.c_init(len(a), h, absl, rels).startswith("{ %d, 0x%016Xull, { 0x1 }, 1, { 0xC }, 1 }"
                                                      % (len(a), h))


def test_a_different_constant_is_not_an_address():
    a = body(0x000F9500, 0x1000, 0x2000, imm=0x41E9C)
    b = body(0x000F9500, 0x1000, 0x2000, imm=0x41EA0)
    # the differing operand is still one 4-byte operand, so it is masked: the
    # signature names it as an address the handler reads and checks
    h, absl, rels = S.signature(a, 0x1000, b, 0x1000)
    assert absl == [7]


def test_other_instructions_refused():
    a = body(0x000F9500, 0x1000, 0x2000)
    b = b"\x90" + a[1:]
    with pytest.raises(ValueError):
        S.signature(a, 0x1000, b, 0x1000)
    with pytest.raises(ValueError):
        S.signature(a, 0x1000, a[:-1], 0x1000)
