"""vsh.py against microcode whose meaning is known: the instruction/word pairs in abaire/nv2a_vsh_cpu
test/disassembler/test_basic.cpp (unlicence, public domain), where the words are what the nv2a-vsh
assembler and the XDK wrote (compared on the fields the instruction uses: the
XDK leaves junk in the others)."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vsh  # noqa: E402

CASES = [
    ('mov oT2.xyzw, v11', [0, 0x0020161B, 0x0836106C, 0x2070F859]),
    ('mad oPos.xyz, R12, R1.x, c[59]', [0, 0x0087601B, 0xC400286C, 0x3070E801]),
    ('dp4 oPos.z, v0, c[100]', [0, 0x00EC801B, 0x0836186C, 0x20702801]),
    ('mad R0.z, R0.z, c[117].z, -c[117].w', [0, 0x008EA0AA, 0x05541FFC, 0x32000FF9]),
    ('arl a0, R0.x', [0, 0x01A00000, 0x0436106C, 0x20700FF9]),
    ('rcp oFog.xyzw, v0.w', [0, 0x0400001B, 0x083613FC, 0x2070F82D]),
    ('mul oPos.xyz, R12.xyz, c[58].xyz', [0, 0x0047401A, 0xC434186C, 0x2070E801]),
    ('mul R2.xyzw, R1, c[0] + mov oD1.xyzw, v4', [0, 0x0240081B, 0x1436186C, 0x2F20F825]),
    ('mov oD0.xyzw, v3 + rcp R1.w, R1.w', [0, 0x0420061B, 0x083613FC, 0x5011F819]),
    # The XDK's word has R10 in OUT_R; paired, the ILU writes R1 whatever it says.
    ('dp4 oPos.x, R6, c[96] + rsq R1.x, R2.x', [0, 0x08EC001B, 0x64361800, 0x90188801]),
    ('mov R1.x, v0 + mov R1.y, v0', [0, 0x0220001B, 0x0836006C, 0x28140001]),
    ('mov R2.x, v0 + mov R2.y, v0', [0, 0x0220001B, 0x0836006C, 0x28240001]),
    ('dp4 oPos.z, R6, c[98] + dp4 R0.x, R6, c[98]', [0, 0x00EC401B, 0x64365800, 0x28002801]),
    ('dph c[15].xy, v4, c[10]', [0, 0x00C1481B, 0x0836186C, 0x2070C079]),
    ('dp4 R11.y, R5, c[113] + mov oT2.xyz, R2', [0, 49160219, 1412831340, 2494621788 | 1]),
    ('rcp r3, r2', [0, 0x0400001b, 0x0836106c, 0x903f0ff9]),
    ('rcp r6, r12', [0, 0x0400001b, 0x0836106f, 0x106f0ff9]),
]


def normal(w):
    """The words with the fields the instruction does not use cleared: sources the ops do not read,
    OUT_R when no temp is written, the output address when no output is."""
    w = list(w)
    ilu, mac = (w[1] >> 25) & 7, (w[1] >> 21) & 15
    reads = set(vsh.MAC_SRCS.get(mac, '')) | ({'c'} if ilu else set())
    if 'a' not in reads:
        w[1] &= ~0x1FF
        w[2] &= ~(0xF << 28 | 3 << 26)
    if 'b' not in reads:
        w[2] &= ~(0x7FFF << 11)
    if 'c' not in reads:
        w[2] &= ~0x7FF
        w[3] &= ~(0xF << 28)
    if (w[2] >> 26) & 3 != 1:                       # a register number only a temp read uses
        w[2] &= ~(0xF << 28)
    if (w[2] >> 11) & 3 != 1:
        w[2] &= ~(0xF << 13)
    if (w[3] >> 28) & 3 != 1:
        w[2] &= ~3
        w[3] &= ~(3 << 30)
    if not (w[3] >> 24) & 15 and not (w[3] >> 16) & 15:
        w[3] &= ~(0xF << 20)
    if not (w[3] >> 12) & 15:
        w[3] &= ~(0x1FF << 3)
    return w


def test_known_microcode():
    for text, words in CASES:
        got = vsh.assemble(text)
        assert normal(got) == normal(words), '%s: %s != %s' % (text, ['0x%08X' % w for w in got],
                                                ['0x%08X' % w for w in words])


def test_names_and_macros():
    src = """
    #m matrix4 96
    #v vector 100
    %matmul4x4 r0 iPos #m
    mad r1.x, #v.x, r0.y, -#v.y
    """
    w = vsh.assemble(src)
    assert len(w) == 5 * 4
    assert (w[1] >> 13) & 0xFF == 96 and (w[13] >> 13) & 0xFF == 99   # rows of #m
    assert (w[17] >> 13) & 0xFF == 100


if __name__ == '__main__':
    test_known_microcode()
    test_names_and_macros()
    print('ok')
