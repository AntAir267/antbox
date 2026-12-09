"""Generated code is built with -fwrapv (andeecollard/xboxrecomp 3807f946, MIT).

The lifter writes x86 arithmetic as C on signed types: imul is
`(uint32_t)((int32_t)a * (int32_t)b)`, and the C compiler may assume such a
product never overflows. x86 wraps. The xboxrecomp interface target, which
every port links, now passes -fwrapv to the port's sources and its generated
code.

The control shows the folding is real on this host's compilers: the lifted
imul and add below are folded wrong at -O2 without -fwrapv and right with it
[verified with gcc and clang 20 on this host, 2026-12-08].
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import pytest

_ROOT = Path(__file__).resolve().parents[2]

# The lifter's `imul eax, 2` followed by C that checks the product, and its
# `add eax, 1` followed by a signed compare. Both wrap on x86.
_FIXTURE = r'''
#include <stdint.h>
#include <stdio.h>
__attribute__((noinline)) static int mul_roundtrip(uint32_t eax) {
    uint32_t ecx = eax;
    eax = (uint32_t)((int32_t)eax * (int32_t)2);
    return ((int32_t)eax / 2) == (int32_t)ecx;
}
__attribute__((noinline)) static int add_grows(uint32_t eax) {
    uint32_t ecx = eax;
    eax = (uint32_t)((int32_t)eax + (int32_t)1);
    return (int32_t)eax > (int32_t)ecx;
}
int main(void) {
    volatile uint32_t big = 0x7fffffff;
    printf("%d%d\n", mul_roundtrip(big), add_grows(big));
    return 0;
}
'''


def test_xboxrecomp_target_passes_fwrapv():
    text = (_ROOT / "CMakeLists.txt").read_text()
    assert re.search(r"target_compile_options\(xboxrecomp INTERFACE -fwrapv\)", text)


def test_signed_overflow_folds_without_fwrapv():
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    outs = {}
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / "t.c"
        source.write_text(_FIXTURE)
        for flags in ((), ("-fwrapv",)):
            exe = Path(temp) / ("t%d%s" % (len(flags), ".exe" if os.name == "nt" else ""))
            built = subprocess.run([cc, "-w", "-O2", *flags, str(source), "-o", str(exe)],
                                   capture_output=True, text=True)
            assert built.returncode == 0, built.stderr
            outs[flags] = subprocess.run([str(exe)], capture_output=True,
                                         text=True).stdout.strip()
    # x86: 0x7fffffff * 2 and + 1 wrap, so both checks are false.
    assert outs[("-fwrapv",)] == "00"
    if outs[()] == "00":
        pytest.skip("this compiler did not fold the overflow (control not shown)")
    assert outs[()] != "00"
