"""x87 locals (--fp-locals): the x87 state in each function's C locals behaves as the globals.

A speed change and nothing else, so tested by behaviour: an x87 value crosses
calls both ways (the caller's st(0) into the callee, the callee's result back),
a compare's status word is read with fnstsw after a call, and fninit and
fnsave (helpers that read the globals) run in the middle; translated with and
without the option, compiled against the real runtime header, run, and the
memory the guest wrote and the x87 globals must come out the same.
"""

import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from . import config
from .test_reg_locals import _CONFIG_GLOBALS, _ROOT, _rel
from .translator import FunctionTranslator, FP_LOCALS_DECL

BASE = 0x00011000
CALLER, ADDC, CMPS = BASE, BASE + 0x40, BASE + 0x80
A, C, OUT, STATUS, SAVE = 0x2000, 0x2004, 0x2008, 0x200C, 0x2100


def _image():
    img = bytearray(b"\xCC" * 0xC0)

    def put(at, code):
        img[at - BASE:at - BASE + len(code)] = code

    c = bytearray(b"\xD9\x05" + struct.pack("<I", A))        # fld dword [A]
    c += b"\xE8" + _rel(CALLER + len(c), 5, ADDC)              # call ADDC (st0 += [C])
    c += b"\xD9\x1D" + struct.pack("<I", OUT)                  # fstp dword [OUT]
    c += b"\xE8" + _rel(CALLER + len(c), 5, CMPS)              # call CMPS (compare, leave CC)
    c += b"\xDF\xE0"                                           # fnstsw ax
    c += b"\xA3" + struct.pack("<I", STATUS)                   # mov [STATUS], eax
    c += b"\xC3"
    put(CALLER, c)
    # ADDC: fadd dword [C]; fld1; fsave [SAVE]; frstor [SAVE]; faddp st(1); ret
    put(ADDC, b"\xD8\x05" + struct.pack("<I", C) + b"\xD9\xE8"
        + b"\xDD\x35" + struct.pack("<I", SAVE) + b"\xDD\x25" + struct.pack("<I", SAVE)
        + b"\xDE\xC1\xC3")
    # CMPS: fld dword [A]; fcomp dword [OUT]; ret   (A < OUT: C0 set)
    put(CMPS, b"\xD9\x05" + struct.pack("<I", A) + b"\xD8\x1D" + struct.pack("<I", OUT)
        + b"\xC3")
    return bytes(img)


_FUNCS = {CALLER: 0x1E, ADDC: 0x17, CMPS: 0x0D}

_HARNESS = r"""
#define RECOMP_GENERATED_CODE
@DEFINES@
#include "recomp_types.h"
#include <stdio.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top, g_fp_cmp;
RECOMP_TLS uint16_t g_fp_cc, g_fp_control_word = 0x027F;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80;
ptrdiff_t g_xbox_mem_offset;
static uint8_t guest[0x10000];
@DECLS@
@BODIES@
int main(void) {
    float a = 1.5f, c = 2.25f;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    memcpy(guest + 0x2000, &a, 4); memcpy(guest + 0x2004, &c, 4);
    g_esp = 0x8000u; g_esp -= 4; *(uint32_t *)(guest + g_esp) = 0xDEADu;
    g_fp_top = 0;
    sub_00011000();
    float out; memcpy(&out, guest + 0x2008, 4);
    printf("out=%g status=%04X top=%d cc=%X esp=%X\n", out,
           *(uint32_t *)(guest + 0x200C) & 0xFFFF, g_fp_top, g_fp_cc, g_esp);
    return 0;
}
"""


class FpLocalsTest(unittest.TestCase):
    def setUp(self):
        self._saved = {k: getattr(config, k) for k in _CONFIG_GLOBALS}
        image = _image()
        config._install(
            [config.Section(".text", BASE, len(image), 0, len(image), True)],
            entry_point=BASE, kernel_thunk_addr=BASE, origin="fp-locals-test")
        self.image = image

    def tearDown(self):
        for k, v in self._saved.items():
            setattr(config, k, v)

    def _translate(self, fp_locals):
        db = {a: {"start": f"0x{a:08X}", "end": a + n, "_addr": a, "size": n}
              for a, n in _FUNCS.items()}
        t = FunctionTranslator(self.image, db)
        t.reg_locals = True
        t.fp_locals = fp_locals
        return {a: t.translate_function(a, db[a]) for a in db}

    def test_text(self):
        on = self._translate(True)
        off = self._translate(False)
        for a in _FUNCS:
            self.assertIn(FP_LOCALS_DECL, on[a])
            self.assertNotIn("_fps", off[a])
        # fsave/frstor read and write the globals: bracketed.
        self.assertIn("recomp_fp_locals_out(_fps, _fpt, _fpcmp, _fpcc); recomp_fnsave(", on[ADDC])
        self.assertIn("recomp_frstor(", on[ADDC])
        # Every return writes the x87 locals back.
        self.assertIn("recomp_fp_locals_out(_fps, _fpt, _fpcmp, _fpcc); return; }", on[CMPS])

    def _run(self, fp_locals):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("C compiler unavailable")
        bodies = self._translate(fp_locals)
        src = (_HARNESS
               .replace("@DEFINES@", "#define RECOMP_REG_LOCALS")
               .replace("@DECLS@", "\n".join(f"void sub_{a:08X}(void);" for a in bodies))
               .replace("@BODIES@", "\n".join(bodies.values())))
        outs = []
        with tempfile.TemporaryDirectory() as tmp:
            for opt in ("-O0", "-O2"):
                path = Path(tmp) / "fl.c"
                path.write_text(src)
                exe = Path(tmp) / "fl.exe"
                built = subprocess.run(
                    [cc, "-w", opt, str(path), "-o", str(exe), "-lm",
                     "-I", str(_ROOT / "templates" / "runtime"), "-I", str(_ROOT / "src")],
                    capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr[-3000:] + "\n" + src)
                ran = subprocess.run([str(exe)], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                outs.append(ran.stdout.strip())
        self.assertEqual(outs[0], outs[1])
        return outs[0]

    def test_locals_and_globals_agree(self):
        # 1.5 + 2.25 + 1 = 4.75; 1.5 < 4.75: C0 (status bit 8), read by
        # fnstsw in the caller after the call; TOP back at 0.
        want = "out=4.75 status=0100 top=0 cc=100 esp=8000"
        self.assertEqual(want, self._run(False))
        self.assertEqual(want, self._run(True))


if __name__ == "__main__":
    unittest.main()
