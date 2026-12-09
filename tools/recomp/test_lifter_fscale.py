"""FSCALE with special and out-of-range scales, compiled and run.

`fp_top() = ldexp(fp_top(), (int)fp_st1())` converted an unbounded double to
int: undefined for NaN, inf and |st1| > INT_MAX (an x86 host gives INT_MIN, so
1 * 2^1e300 came out 0, not inf), and the x87's answers for the special
operands were never produced. The lifter now emits recomp_fscale
(templates/runtime/recomp_types.h; from MarkPremier 9ddfaef5, MIT).

The fixture compiles the lifter's own line with fp_top()/fp_st1() bound to two
doubles, so it fails against the old emission.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import pytest

from .disasm import Instruction
from .lifter import Lifter

_RUNTIME = Path(__file__).resolve().parents[2] / "templates" / "runtime"

# (st0, st1, expected st0) per Intel's FSCALE table; "nan" is any NaN.
CASES = (
    ("3.0", "2.0", "12.0"),
    ("3.0", "2.9", "12.0"),             # truncated toward zero
    ("3.0", "-2.9", "0.75"),
    ("1.0", "1e300", "INFINITY"),       # (int)1e300 is INT_MIN on x86: 0
    ("-1.0", "1e300", "-INFINITY"),
    ("1.0", "-1e300", "0.0"),
    ("2.0", "INFINITY", "INFINITY"),
    ("-2.0", "INFINITY", "-INFINITY"),
    ("0.0", "INFINITY", "nan"),         # 0 * 2^+inf: invalid
    ("2.0", "-INFINITY", "0.0"),
    ("-2.0", "-INFINITY", "-0.0"),
    ("INFINITY", "-INFINITY", "nan"),   # inf * 2^-inf: invalid
    ("INFINITY", "3.0", "INFINITY"),
    ("NAN", "1.0", "nan"),
    ("1.0", "NAN", "nan"),
    ("1.0", "1023.0", "0x1p1023"),
)


def _lifted_line():
    return " ".join(Lifter().lift_instruction(Instruction(0, 2, "fscale", "", "")))


def test_fscale_emits_the_bounded_helper():
    text = _lifted_line()
    assert "recomp_fscale(fp_top(), fp_st1())" in text
    assert "(int)fp_st1()" not in text


def test_fscale_matches_the_x87_compiled():
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    rows = ",\n".join(f"{{{a}, {b}, {want}, {1 if want == 'nan' else 0}}}"
                      .replace("nan,", "0.0,") for a, b, want in CASES)
    code = r'''#include "recomp_types.h"
#include <stdio.h>
static double A, B;
#define fp_top() A
#define fp_st1() B
static void lifted(void) { %s }
static const struct { double a, b, want; int nan; } cases[] = {
%s
};
int main(void) {
    int bad = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        A = cases[i].a; B = cases[i].b;
        lifted();
        int ok = cases[i].nan ? (A != A)
               : (A == cases[i].want && signbit(A) == signbit(cases[i].want));
        if (!ok) { printf("fscale(%%g, %%g) = %%g, want %%g\n", cases[i].a,
                          cases[i].b, A, cases[i].want); bad++; }
    }
    return bad != 0;
}
''' % (_lifted_line(), rows)
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / "test.c"
        source.write_text(code)
        exe = Path(temp) / ("test.exe" if os.name == "nt" else "test")
        built = subprocess.run([cc, "-w", "-O1", "-I", str(_RUNTIME), str(source),
                                "-o", str(exe), "-lm"], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-4000:]
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
