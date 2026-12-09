"""div/idiv, cwd, register xadd and the carry out of rol/ror, run on this host.

Ported from upstream xboxrecomp v0.19.0 (tools/recomp/test_narrow_forms.py,
WNBDEV #348 e91222552 and sp00nznet b4271776f; MIT), built here against the
real templates/runtime/recomp_types.h instead of a private preamble.

- 32-bit div/idiv read the divisor again after writing eax, so `div eax`
  gave the wrong remainder and `div [eax+8]` read through the quotient;
- cwd had no lift (RECOMP_UNIMPL, a silent no-op in a title);
- rol/ror never wrote CF, so a setc, jc or adc after one read whatever carry
  came before it.

The 8/16-bit div/idiv and register-xadd fixtures were already right in AntBox
(own fixes, 2026-11); they stay as controls. Each fixture is lifted, compiled
and run over boundary inputs, and every register it can write is compared
with what x86 defines. Inputs that would raise #DE on the CPU are left out.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

import pytest

from . import config
from .translator import FunctionTranslator

_RUNTIME = Path(__file__).resolve().parents[2] / "templates" / "runtime"

VALUES = (0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff,
          0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff, 0x12345678)
EDX = (0, 1, 0xffff0000, 0xffffffff)


def _sx(value, bits):
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def _tdiv(n, d):
    """C/x86 division: the quotient truncates toward zero."""
    q = abs(n) // abs(d)
    q = q if (n < 0) == (d < 0) else -q
    return q, n - q * d


def _div8(a, c, d):
    n, v = a & 0xffff, c & 0xff
    if not v or n // v > 0xff:
        return None
    return (a & 0xffff0000) | (n % v) << 8 | n // v, c, d


def _idiv8(a, c, d):
    n, v = _sx(a, 16), _sx(c, 8)
    if not v:
        return None
    q, r = _tdiv(n, v)
    if not -0x80 <= q <= 0x7f:
        return None
    return (a & 0xffff0000) | (r & 0xff) << 8 | q & 0xff, c, d


def _div16(a, c, d):
    n, v = (d & 0xffff) << 16 | a & 0xffff, c & 0xffff
    if not v or n // v > 0xffff:
        return None
    return (a & 0xffff0000) | n // v, c, (d & 0xffff0000) | n % v


def _idiv16(a, c, d):
    n, v = _sx((d & 0xffff) << 16 | a & 0xffff, 32), _sx(c, 16)
    if not v:
        return None
    q, r = _tdiv(n, v)
    if not -0x8000 <= q <= 0x7fff:
        return None
    return (a & 0xffff0000) | q & 0xffff, c, (d & 0xffff0000) | r & 0xffff


def _div32_self(a, c, d):
    n, v = d << 32 | a, a
    if not v or n // v > 0xffffffff:
        return None
    return n // v, c, n % v


def _idiv32_self(a, c, d):
    n, v = _sx(d << 32 | a, 64), _sx(a, 32)
    if not v:
        return None
    q, r = _tdiv(n, v)
    if not -0x80000000 <= q <= 0x7fffffff:
        return None
    return q & 0xffffffff, c, r & 0xffffffff


def _cwd(a, c, d):
    return a, c, (d & 0xffff0000) | (0xffff if a & 0x8000 else 0)


def _xadd32(a, c, d):
    return (a + c) & 0xffffffff, a, d


def _rol32_setc(a, c, d):
    r = (a << 1 | a >> 31) & 0xffffffff
    return r, c, (d & 0xffffff00) | r & 1


def _ror8_setc(a, c, d):
    r = (a & 0xff) >> 1 | (a & 1) << 7
    return (a & 0xffffff00) | r, c, (d & 0xffffff00) | r >> 7


def _rol_cl_adc(a, c, d):
    # stc; rol eax, cl; adc edx, 0: a zero masked count leaves CF (1) alone.
    n = c & 31
    r = ((a << n) | (a >> (32 - n))) & 0xffffffff if n else a
    cf = (r & 1) if n else 1
    return r, c, (d + cf) & 0xffffffff


# (name, code before the ret, reference)
FIXTURES = (
    ("div_r8", "f6f1", _div8),                  # div cl
    ("idiv_r8", "f6f9", _idiv8),                # idiv cl
    ("div_r16", "66f7f1", _div16),              # div cx
    ("idiv_r16", "66f7f9", _idiv16),            # idiv cx
    ("div_eax", "f7f0", _div32_self),           # div eax: divisor read once
    ("idiv_eax", "f7f8", _idiv32_self),         # idiv eax
    ("cwd", "6699", _cwd),
    ("xadd_r32", "0fc1c8", _xadd32),            # xadd eax, ecx
    ("rol_r32_setc", "d1c00f92c2", _rol32_setc),      # rol eax, 1; setc dl
    ("ror_r8_setc", "d0c80f92c2", _ror8_setc),        # ror al, 1; setc dl
    ("rol_cl_adc", "f9d3c083d200", _rol_cl_adc),      # stc; rol eax, cl; adc edx, 0
)

_MAIN = r'''
#include <stdio.h>
static const struct { unsigned f; uint32_t a, c, d, ra, rc, rd; } cases[] = {
%s
};
int main(void) {
  unsigned bad = 0;
  for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    eax = cases[i].a; ecx = cases[i].c; edx = cases[i].d; esp = 1024;
    fixtures[cases[i].f]();
    if (eax != cases[i].ra || ecx != cases[i].rc || edx != cases[i].rd) {
      if (bad++ < 20)
        printf("%%s eax=%%08x ecx=%%08x edx=%%08x: got %%08x %%08x %%08x, x86 %%08x %%08x %%08x\n",
               names[cases[i].f], cases[i].a, cases[i].c, cases[i].d,
               eax, ecx, edx, cases[i].ra, cases[i].rc, cases[i].rd);
    }
  }
  printf("%%u of %%u wrong\n", bad, (unsigned)(sizeof cases / sizeof cases[0]));
  return bad != 0;
}
'''


def _lift(name, code_hex):
    base = 0x10000
    image = bytes.fromhex(code_hex + "c3")
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="narrow-forms")
    db = {base: {"start": hex(base), "end": base + len(image), "_addr": base,
                 "size": len(image)}}
    c = FunctionTranslator(image, db).translate_function(base, db[base])
    assert "RECOMP_UNIMPL" not in c, (name, c)
    return c.replace("sub_00010000", "fixture_" + name)


def _compiler():
    return shutil.which("clang") or shutil.which("gcc")


def test_narrow_forms_match_x86_compiled():
    cc = _compiler()
    if not cc:
        pytest.skip("C compiler unavailable")
    code = ('#include "recomp_types.h"\n'
            "uint32_t eax, ebx, ecx, edx, esi, edi, esp;\n"
            "ptrdiff_t g_xbox_mem_offset;\n"
            "void recomp_unimpl(const char *t, uint32_t va) { (void)t; (void)va; }\n")
    code += "".join(_lift(name, hx) for name, hx, _ in FIXTURES)
    rows = []
    for index, (_name, _hx, reference) in enumerate(FIXTURES):
        for a in VALUES:
            for c in VALUES:
                for d in EDX:
                    out = reference(a, c, d)
                    if out is not None:
                        rows.append("{%d,0x%xu,0x%xu,0x%xu,0x%xu,0x%xu,0x%xu}"
                                    % (index, a, c, d, *out))
    code += "static void (*fixtures[])(void) = {%s};\n" % ",".join(
        "fixture_" + name for name, _, _ in FIXTURES)
    code += "static const char *names[] = {%s};\n" % ",".join(
        '"%s"' % name for name, _, _ in FIXTURES)
    code += _MAIN % ",\n".join(rows)
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / "test.c"
        source.write_text(code)
        exe = Path(temp) / ("test.exe" if os.name == "nt" else "test")
        built = subprocess.run([cc, "-w", "-O1", "-I", str(_RUNTIME), str(source),
                                "-o", str(exe), "-lm"], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-4000:]
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
