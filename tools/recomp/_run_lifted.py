"""Translate one synthetic function, compile it against the runtime header and
run it: registers in, registers out. For the sweep-2026-12-13 lifter tests
(test_sw_lifter.py); the harness is test_reg_locals.py's."""
import shutil
import subprocess
import tempfile
from pathlib import Path

from . import config
from .test_reg_locals import _CONFIG_GLOBALS, _ROOT
from .translator import FunctionTranslator

BASE = 0x00011000

_MAIN = r"""
#define RECOMP_GENERATED_CODE
@DEFINES@
#include "recomp_types.h"
#include <stdio.h>
#include <stdint.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
ptrdiff_t g_xbox_mem_offset;
void recomp_regs_mismatch(const char *reg, const char *func, int line,
                          uint32_t local, uint32_t global)
{ (void)reg; (void)func; (void)line; (void)local; (void)global; }
void recomp_ebp_changed(const char *func, int line, uint32_t ebp_in,
                        uint32_t seh_in)
{ (void)func; (void)line; (void)ebp_in; (void)seh_in; }
void sub_00011000(void);
@EXTRA@
@BODY@
int main(void) {
    static uint8_t guest[0x10000];
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    @MEM@
    g_esp = 0x8000u;
    @INIT@
    g_esp -= 4; *(uint32_t *)(guest + g_esp) = 0xDEADu;
    sub_00011000();
    printf("eax=%X ebx=%X ecx=%X edx=%X esi=%X edi=%X esp=%X\n",
           g_eax, g_ebx, g_ecx, g_edx, g_esi, g_edi, g_esp);
    return 0;
}
"""


def translate(code, reg_locals=True):
    """The C of `code` as the function at BASE."""
    saved = {k: getattr(config, k) for k in _CONFIG_GLOBALS}
    image = bytes(code).ljust(0x100, b"\xcc")
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="run-lifted")
    try:
        db = {BASE: {"start": f"0x{BASE:08X}", "end": BASE + len(code),
                     "_addr": BASE, "size": len(code)}}
        t = FunctionTranslator(image, db)
        t.reg_locals = reg_locals
        return t.translate_function(BASE, db[BASE])
    finally:
        for k, v in saved.items():
            setattr(config, k, v)


def run(code, regs=None, mem=None, reg_locals=True, opt="-O2", defines="",
        extra=""):
    """Run `code` (bytes of one function ending in ret) with `regs` (name ->
    value) and `mem` (guest address -> bytes). Returns the registers as ints."""
    import pytest
    cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
    if not cc:
        pytest.skip("C compiler unavailable")
    body = translate(code, reg_locals)
    init = " ".join(f"g_{r} = 0x{v & 0xFFFFFFFF:X}u;" for r, v in (regs or {}).items())
    memset = " ".join(
        f"{{ static const uint8_t b[] = {{{', '.join(str(x) for x in data)}}}; "
        f"for (unsigned i = 0; i < sizeof b; i++) guest[0x{addr:X}u + i] = b[i]; }}"
        for addr, data in (mem or {}).items())
    src = (_MAIN.replace("@DEFINES@", defines + ("\n#define RECOMP_REG_LOCALS\n"
                                                  if reg_locals else ""))
           .replace("@EXTRA@", extra)
           .replace("@BODY@", body).replace("@INIT@", init).replace("@MEM@", memset))
    with tempfile.TemporaryDirectory() as tmp:
        path, exe = Path(tmp) / "f.c", Path(tmp) / "f.exe"
        path.write_text(src)
        built = subprocess.run(
            [cc, "-w", opt, "-fwrapv", str(path), "-o", str(exe), "-lm",
             "-I", str(_ROOT / "templates" / "runtime"), "-I", str(_ROOT / "src")],
            capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-3000:] + "\n" + src
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
        assert ran.returncode == 0, ran.stdout + ran.stderr
    return {k: int(v, 16) for k, v in
            (kv.split("=") for kv in ran.stdout.split())}
