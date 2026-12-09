"""pminub, pmaxub and pmulhuw on mm registers (upstream #350, Jawschamp
a35054843, MIT): the Pentium III's SSE-integer additions reached
RECOMP_UNIMPL. Lifted, compiled against recomp_types.h and run against
lane-by-lane references. (maskmovq was already lifted in AntBox.)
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


def _lift(m):
    insn = Instruction(0, 3, m, "mm0, mm1", "")
    insn.operands = [Operand(type="reg", reg="mm0"), Operand(type="reg", reg="mm1")]
    return " ".join(Lifter().lift_instruction(insn))


def test_lifted_not_unimplemented():
    for m in ("pminub", "pmaxub", "pmulhuw"):
        assert "RECOMP_UNIMPL" not in _lift(m), m


def test_lanes_compiled():
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    a = 0x80FF7F0102FE0010
    b = 0x7F00FF0201FF1000
    def lanes(v, n): return [(v >> (i * 64 // n)) & ((1 << (64 // n)) - 1) for i in range(n)]
    def pack(xs, n): return sum(x << (i * 64 // n) for i, x in enumerate(xs))
    want = {
        "pminub": pack([min(x, y) for x, y in zip(lanes(a, 8), lanes(b, 8))], 8),
        "pmaxub": pack([max(x, y) for x, y in zip(lanes(a, 8), lanes(b, 8))], 8),
        "pmulhuw": pack([(x * y) >> 16 for x, y in zip(lanes(a, 4), lanes(b, 4))], 4),
    }
    body = "".join(
        f"  mm0.q = 0x{a:016X}ull; mm1.q = 0x{b:016X}ull; {_lift(m)}\n"
        f"  if (mm0.q != 0x{w:016X}ull) {{ printf(\"{m} %016llx\\n\","
        f" (unsigned long long)mm0.q); bad++; }}\n"
        for m, w in want.items())
    code = ('#define RECOMP_GENERATED_CODE\n#include "recomp_types.h"\n#include <stdio.h>\n'
            "RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;\n"
            "int main(void) { int bad = 0;\n"
            + body + "  return bad; }\n")
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / "t.c"
        source.write_text(code)
        exe = Path(temp) / ("t.exe" if os.name == "nt" else "t")
        built = subprocess.run([cc, "-w", "-O1", "-I", str(_RUNTIME), str(source),
                                "-o", str(exe), "-lm"], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-3000:]
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
        assert ran.returncode == 0, ran.stdout + ran.stderr
