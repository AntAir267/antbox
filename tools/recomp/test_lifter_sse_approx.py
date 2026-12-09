"""RCPSS/RSQRTSS (and the packed forms) give the Pentium III's approximation.

The lifter emitted exact 1.0f / x and 1.0f / sqrtf(x). The CPU answers from
tables with ~12 bits, and titles refine that with a Newton step, so exact
maths changes the last bits of every result: PGR2's recorded demos drifted the
cars into the barrier (AinslieSimons/XboxXBERecomp 42dff518, MIT). The tables
now in recomp_types.h match Intel for all 2^32 inputs [upstream's claim,
checked under Rosetta 2 there; this host is AMD, whose own rcpss differs, so
it is not used as the oracle here].

Checks: the lifter emits the helpers; known Intel answers (1.0 -> 0x3F7FF000
for both, as upstream records); special operands; the relative error stays
within Intel's documented bound |e| <= 1.5 * 2^-12 over a sweep of every
2^11-th input; and the packed helpers agree with the scalar ones. Against
the exact form, 1.0 -> 0x3F800000 fails the first check.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import pytest

from .disasm import Instruction, Operand
from .lifter import Lifter

_RUNTIME = Path(__file__).resolve().parents[2] / "templates" / "runtime"


def _emit(m):
    ops = [Operand(type="reg", reg="xmm0"), Operand(type="reg", reg="xmm1")]
    insn = Instruction(0, 4, m, "xmm0, xmm1", "", operands=ops)
    return " ".join(Lifter().lift_instruction(insn))


def test_scalar_forms_emit_the_table_helpers():
    assert "recomp_sse_rsqrt(" in _emit("rsqrtss")
    assert "recomp_sse_rcp(" in _emit("rcpss")
    for m in ("rsqrtss", "rcpss"):
        assert "1.0f /" not in _emit(m)


_MAIN = r'''
#include <stdio.h>
#include <math.h>
#include <string.h>
static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float flt(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static int bad;
static void want(const char *what, uint32_t got, uint32_t exp) {
    if (got != exp) { printf("%s: %08x, want %08x\n", what, got, exp); bad++; }
}
RecompXmm xmm0, xmm1;
int main(void) {
    /* The lifter's own lines, run on xmm1 = {v, ...}. */
    xmm1 = XMM_ZERO(); xmm1.f[0] = 1.0f; xmm0 = XMM_ZERO();
    LIFTED_RCP;   want("rcpss 1.0", bits(xmm0.f[0]), 0x3F7FF000u);
    LIFTED_RSQRT; want("rsqrtss 1.0", bits(xmm0.f[0]), 0x3F7FF000u);
    want("rcp +0", recomp_sse_rcp_bits(0u), 0x7F800000u);
    want("rcp -0", recomp_sse_rcp_bits(0x80000000u), 0xFF800000u);
    want("rcp +inf", recomp_sse_rcp_bits(0x7F800000u), 0u);
    want("rcp huge -> 0", recomp_sse_rcp_bits(0x7F000000u), 0u);
    want("rsqrt -1", recomp_sse_rsqrt_bits(0xBF800000u), 0xFFC00000u);
    want("rsqrt +inf", recomp_sse_rsqrt_bits(0x7F800000u), 0u);
    want("rsqrt snan quieted", recomp_sse_rsqrt_bits(0x7F800001u), 0x7FC00001u);
    for (uint32_t u = 0x00800000u; u < 0x7F000000u; u += 0x800u) {
        float x = flt(u);
        double r = recomp_sse_rcp(x), q = recomp_sse_rsqrt(x);
        if (r != 0.0 && fabs(r * x - 1.0) > 1.5 / 4096.0) {
            printf("rcp %08x: rel err %g\n", u, r * x - 1.0); if (++bad > 20) return 1; }
        if (fabs(q * sqrt((double)x) - 1.0) > 1.5 / 4096.0) {
            printf("rsqrt %08x: rel err %g\n", u, q * sqrt((double)x) - 1.0); if (++bad > 20) return 1; }
    }
    {
        RecompXmm v = XMM_ZERO(), a = XMM_ZERO(), r, q;
        v.f[0] = 3.0f; v.f[1] = 0.1f; v.f[2] = 1e-20f; v.f[3] = 12345.678f;
        r = XMM_RCP(a, v); q = XMM_RSQRT(a, v);
        for (int i = 0; i < 4; i++) {
            want("rcpps lane", bits(r.f[i]), recomp_sse_rcp_bits(bits(v.f[i])));
            want("rsqrtps lane", bits(q.f[i]), recomp_sse_rsqrt_bits(bits(v.f[i])));
        }
    }
    return bad != 0;
}
'''


def test_tables_compiled():
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    code = ('#include "recomp_types.h"\n'
            f"#define LIFTED_RCP {_emit('rcpss')}\n"
            f"#define LIFTED_RSQRT {_emit('rsqrtss')}\n" + _MAIN)
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / "test.c"
        source.write_text(code)
        exe = Path(temp) / ("test.exe" if os.name == "nt" else "test")
        built = subprocess.run([cc, "-w", "-O1", "-I", str(_RUNTIME), str(source),
                                "-o", str(exe), "-lm"], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-4000:]
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
