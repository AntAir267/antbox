"""--join-flags: every reader after a join whose edges set the flags
differently, not only the first one.

_edge_flag_plan answers a join's first reader from a per-edge local; a second
reader, in the join or a block after it, compiled against `_flags`, which
nothing assigns. With --join-flags the join reads g_eflags and each edge
writes the bits needed there. The fixtures are compiled against the real
runtime header and run on this host for every input pair (the shape of
apexJCL/xboxrecomp 6a09f50's test_flag_join_eflags.py, MIT; fresh fixtures).
"""
from pathlib import Path

import pytest

from . import config
from ._c_harness import _build_and_run
from .translator import FunctionTranslator

_RUNTIME = Path(__file__).resolve().parents[2] / "templates" / "runtime"
BASE = 0x10000

# All: test ecx,ecx; jz alt; cmp eax,edx; jmp join; nop;
#      alt: add ebx,esi; join: ...
# so the join is reached with a cmp on one edge and an add on the other,
# which do not merge.
_HEAD = "85c9" "7405" "39d0" "eb03" "90" "01f3"
_FIXTURES = {
    # join: setne al; setl dl; ret -- two readers in the join itself.
    "two_in_join": _HEAD + "0f95c0" "0f9cc2" "c3",
    # join: jne x; setl dl; ret; x: setg dl; ret -- the second reader is in
    # a block after the join, on both of its exits.
    "after_join": _HEAD + "7504" "0f9cc2" "c3" "0f9fc2" "c3",
    # join: mov edi,edi; setb al; setbe dl; ret -- carry readers, after an
    # instruction that leaves the flags alone.
    "carry_reader": _HEAD + "89ff" "0f92c0" "0f96c2" "c3",
    # xor edi,edi; cmp eax,edx; head: jle out; inc edi; sub eax,1;
    # jmp head; out: setl cl; ret -- a loop head reached by the cmp and by
    # the back edge's sub, its jle answered per edge, and the setl after the
    # loop reading the flags of whichever of the two ended it.
    "loop_exit": "31ff" "39d0" "7e06" "47" "83e801" "ebf8" "0f9cc1" "c3",
}

_MAIN = r'''
#include <stdio.h>
uint32_t eax, ebx, ecx, edx, esi, edi, esp;
RECOMP_TLS uint32_t g_eflags;
ptrdiff_t g_xbox_mem_offset;
static int fails;
static void check(const char *what, uint32_t a, uint32_t b, uint32_t c,
                  uint32_t s, uint32_t got, uint32_t want)
{
    if (got != want) {
        fprintf(stderr, "%s a=%x b=%x c=%x s=%x: got %x want %x\n",
                what, a, b, c, s, got, want);
        fails++;
    }
}
/* The flags each edge leaves: cmp eax,edx when ecx != 0, else add ebx,esi. */
static void flags(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t s,
                  int *zf, int *sf, int *of, int *cf)
{
    if (c) {
        uint32_t r = a - d;
        *zf = r == 0; *sf = (int32_t)r < 0; *cf = a < d;
        *of = (int)((((a ^ d) & (a ^ r)) >> 31) & 1u);
    } else {
        uint32_t r = b + s;
        *zf = r == 0; *sf = (int32_t)r < 0; *cf = r < b;
        *of = (int)(((~(b ^ s) & (b ^ r)) >> 31) & 1u);
    }
}
int main(void)
{
    static const uint32_t v[] = {0, 1, 2, 0x7fffffffu, 0x80000000u,
                                 0xfffffffeu, 0xffffffffu};
    for (unsigned i = 0; i < 7; i++)
    for (unsigned j = 0; j < 7; j++)
    for (unsigned c = 0; c < 2; c++) {
        uint32_t a = v[i], d = v[j], b = v[j], s = v[i];
        int zf, sf, of, cf;
        flags(a, b, c, d, s, &zf, &sf, &of, &cf);

        eax = a; edx = d; ebx = b; esi = s; ecx = c; g_eflags = 0x2;
        two_in_join();
        check("two_in_join setne", a, b, c, s, eax & 0xff, !zf);
        check("two_in_join setl", a, b, c, s, edx & 0xff, sf != of);

        eax = a; edx = d; ebx = b; esi = s; ecx = c; g_eflags = 0x8c5;
        after_join();
        check("after_join", a, b, c, s, edx & 0xff,
              zf ? (sf != of) : (!zf && sf == of));

        eax = a; edx = d; ebx = b; esi = s; ecx = c; g_eflags = 0x2;
        carry_reader();
        check("carry_reader setb", a, b, c, s, eax & 0xff, cf);
        check("carry_reader setbe", a, b, c, s, edx & 0xff, cf || zf);
    }
    static const uint32_t pairs[][2] = {
        {0, 0}, {1, 0}, {5, 2}, {2, 5}, {0x80000000u, 1},
        {3, 0xffffffffu}, {0xfffffffeu, 0xfffffffcu}};
    for (unsigned k = 0; k < sizeof pairs / sizeof pairs[0]; k++) {
        uint32_t x = pairs[k][0], d = pairs[k][1], it = 0;
        int zf = x == d, lt = (int32_t)x < (int32_t)d;
        while (!(zf || lt)) {
            it++;
            zf = x - 1 == 0; lt = (int32_t)x < 1;
            x -= 1;
        }
        eax = pairs[k][0]; edx = d; ecx = 0xabcdef00u; g_eflags = 0x2;
        loop_exit();
        check("loop_exit count", pairs[k][0], d, 0, 0, edi, it);
        check("loop_exit setl", pairs[k][0], d, 0, 0, ecx, 0xabcdef00u | lt);
    }
    return fails ? 1 : 0;
}
'''


def _translate(hexs, join_flags):
    image = bytes.fromhex(hexs)
    config._install([config.Section(".text", BASE, len(image), 0,
                                    len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE,
                    origin="flag-join-eflags")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image),
                 "_addr": BASE, "size": len(image)}}
    t = FunctionTranslator(image, db)
    t.join_flags = join_flags
    return t.translate_function(BASE, db[BASE]), t


@pytest.mark.parametrize("name", sorted(_FIXTURES))
def test_off_keeps_the_fallback(name):
    # Without the switch the second reader still reads `_flags`: the case
    # this exists for, and proof the default output is unchanged.
    code, _ = _translate(_FIXTURES[name], False)
    assert "_flags /*" in code, code
    assert "flags for the join" not in code


@pytest.mark.parametrize("name", sorted(_FIXTURES))
def test_on_answers_every_reader(name):
    code, t = _translate(_FIXTURES[name], True)
    assert "_flags /*" not in code, code
    assert "flags for the join" in code, code
    assert t.flag_fallbacks.join_blocks == 1


def test_function_without_fallback_is_unchanged():
    # Both edges compare with cmp: the states merge, nothing falls back, and
    # the switch changes nothing.
    image = "85c9" "7405" "39d0" "eb03" "90" "39f3" "0f95c0" "0f9cc2" "c3"
    off, _ = _translate(image, False)
    on, t = _translate(image, True)
    assert off == on
    assert t.flag_fallbacks.join_blocks == 0


def test_unanswerable_edge_keeps_the_fallback():
    # alt: imul ebx,esi; join: setne al; setb dl; ret -- the lifter has no
    # flag rule for imul, so its edge cannot write them and the join is
    # refused, not half-written.
    image = "85c9" "7405" "39d0" "eb04" "90" "0fafde" "0f95c0" "0f92c2" "c3"
    code, t = _translate(image, True)
    assert "_flags /* setb" in code, code
    assert "flags for the join" not in code
    assert t.flag_fallbacks.join_blocks == 0


def test_joins_compiled_and_run():
    code = (f'#include "{_RUNTIME / "recomp_types.h"}"\n'
            'extern uint32_t eax, ebx, ecx, edx, esi, edi, esp;\n')
    for name, hexs in _FIXTURES.items():
        c, _ = _translate(hexs, True)
        assert "RECOMP_UNIMPL" not in c, (name, c)
        code += c.replace("sub_00010000", name)
    ran = _build_and_run(code + _MAIN)
    assert ran.returncode == 0, ran.stdout + ran.stderr
