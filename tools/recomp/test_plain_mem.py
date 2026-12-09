"""Plain guest memory (--plain-mem) behaves exactly as volatile memory.

translator.PLAIN_MEM_DECL and RECOMP_PLAIN_MEM in recomp_types.h: the
title's own functions get plain, may_alias guest accesses through a guest
base copied to a local at entry, XDK library functions stay volatile, and
every backward goto is a compiler barrier. That is a speed change and
nothing else, so, as test_reg_locals does for register locals, small
functions -- a loop that stores to a guest global each round, a call with
stack arguments, a library-section function reading what the loop stored --
are translated both ways, with and without register locals, compiled
against the real runtime header and run; registers, stack and guest memory
must come out the same.

Skips the compiled half if no C compiler is on PATH.
"""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from . import config
from .translator import FunctionTranslator, PLAIN_MEM_DECL, _backedge_barriers

_ROOT = Path(__file__).resolve().parents[2]
BASE = 0x00011000
LIB_BASE = BASE + 0x100            # a "D3D" section: XDK library code
GLOBAL = 0x00012000                # a guest global the loop stores to

# CALLER: push 5; push 7; call SUM; add esp, 8; mov ebx, eax; call LIB;
#         mov eax, ebx; ret
# SUM:    mov ecx, [esp+4]; xor eax, eax;
#    L:   add eax, ecx; mov [GLOBAL], eax; dec ecx; jnz L;
#         add eax, [esp+8]; ret        (7+6+...+1 = 28 stored, then + 5 = 33)
# LIB:    mov eax, [GLOBAL]; mov [GLOBAL+4], eax; ret
CALLER, SUM, LIB = BASE, BASE + 0x40, LIB_BASE


def _rel(frm, size, to):
    return (to - (frm + size)).to_bytes(4, "little", signed=True)


def _image():
    img = bytearray(b"\xCC" * 0x120)

    def put(at, code):
        img[at - BASE:at - BASE + len(code)] = code

    c = bytearray(b"\x6A\x05\x6A\x07")                     # push 5; push 7
    c += b"\xE8" + _rel(CALLER + len(c), 5, SUM)           # call SUM
    c += b"\x83\xC4\x08\x8B\xD8"                           # add esp,8; mov ebx,eax
    c += b"\xE8" + _rel(CALLER + len(c), 5, LIB)           # call LIB
    c += b"\x8B\xC3\xC3"                                   # mov eax,ebx; ret
    put(CALLER, c)
    g = GLOBAL.to_bytes(4, "little")
    s = bytearray(b"\x8B\x4C\x24\x04\x31\xC0")             # mov ecx,[esp+4]; xor eax,eax
    loop = SUM + len(s)
    s += b"\x01\xC8" + b"\xA3" + g + b"\x49"               # add eax,ecx; mov [G],eax; dec ecx
    s += b"\x75" + (loop - (SUM + len(s) + 2)).to_bytes(1, "little", signed=True)
    s += b"\x03\x44\x24\x08\xC3"                           # add eax,[esp+8]; ret
    put(SUM, s)
    put(LIB, b"\xA1" + g + b"\xA3" + (GLOBAL + 4).to_bytes(4, "little") + b"\xC3")
    return bytes(img)


_FUNCS = {CALLER: 0x1A, SUM: 0x15, LIB: 0x0B}

_CONFIG_GLOBALS = (
    "_SECTIONS", "SECTIONS", "_configured_from",
    "TEXT_VA_START", "TEXT_VA_END", "RDATA_VA_START", "RDATA_VA_END",
    "DATA_VA_START", "DATA_VA_END", "KERNEL_THUNK_ADDR", "ENTRY_POINT",
)

_HARNESS = r"""
@DEFINES@
#include "recomp_types.h"
#include <stdio.h>
#include <stdlib.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
ptrdiff_t g_xbox_mem_offset;
void recomp_regs_mismatch(const char *reg, const char *func, int line,
                          uint32_t local, uint32_t global)
{ (void)reg; (void)func; (void)line; (void)local; (void)global; }
void recomp_ebp_changed(const char *func, int line, uint32_t ebp_in,
                        uint32_t seh_in)
{ (void)func; (void)line; (void)ebp_in; (void)seh_in; }
@DECLS@
@BODIES@
int main(void) {
    static uint8_t guest[0x20000];
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    g_esp = 0x8000u; g_ebx = 0x1234u; g_esi = 0x55u; g_edi = 0x66u;
    g_esp -= 4; *(uint32_t *)(guest + g_esp) = 0xDEADu;   /* return address */
    sub_00011000();
    printf("eax=%u ebx=%u ecx=%u esi=%X edi=%X esp=%X g=%u g4=%u\n",
           g_eax, g_ebx, g_ecx, g_esi, g_edi, g_esp,
           *(uint32_t *)(guest + 0x12000u), *(uint32_t *)(guest + 0x12004u));
    return 0;
}
"""


class PlainMemTest(unittest.TestCase):
    def setUp(self):
        self._saved = {k: getattr(config, k) for k in _CONFIG_GLOBALS}
        image = _image()
        config._install(
            [config.Section(".text", BASE, 0x100, 0, 0x100, True),
             config.Section("D3D", LIB_BASE, 0x20, 0x100, 0x20, True)],
            entry_point=BASE, kernel_thunk_addr=BASE, origin="plain-mem-test")
        self.image = image

    def tearDown(self):
        for k, v in self._saved.items():
            setattr(config, k, v)

    def _translate(self, plain_mem, reg_locals=True):
        db = {a: {"start": f"0x{a:08X}", "end": a + n, "_addr": a, "size": n}
              for a, n in _FUNCS.items()}
        t = FunctionTranslator(self.image, db)
        t.reg_locals = reg_locals
        t.plain_mem = plain_mem
        return {a: t.translate_function(a, db[a]) for a in db}

    # -- the text --

    def test_off_is_unchanged(self):
        for c in self._translate(False).values():
            self.assertNotIn("recomp_mbase", c)
            self.assertNotIn("RECOMP_BACKEDGE", c)
            self.assertNotIn("RECOMP_MEMQ", c)

    def test_base_local_barrier_and_library_switch(self):
        c = self._translate(True)
        for body in c.values():
            self.assertIn(PLAIN_MEM_DECL, body)
        # The loop's back edge, and only it, carries the barrier.
        self.assertEqual(c[SUM].count("RECOMP_BACKEDGE();"), 1, c[SUM])
        self.assertRegex(c[SUM], r"\{ RECOMP_BACKEDGE\(\); goto loc_[0-9A-F]+; \}")
        self.assertNotIn("RECOMP_BACKEDGE", c[CALLER])
        # Library code: volatile and the USER-area form around the body,
        # the game form back after it; game code has neither.
        lib = c[LIB]
        self.assertLess(lib.index("#define RECOMP_MEMQ volatile"),
                        lib.index("void sub_00011100(void)"))
        self.assertIn("#define RECOMP_GPTR(addr) RECOMP_LIB_GPTR(addr)", lib)
        self.assertTrue(lib.rstrip().endswith(
            "#define RECOMP_GPTR(addr) RECOMP_GAME_GPTR(addr)"), lib)
        self.assertNotIn("RECOMP_MEMQ", c[SUM])

    def test_backedge_is_textual(self):
        out = _backedge_barriers([
            "    goto loc_00000020;",              # forward: no barrier
            "loc_00000010: ;",
            "    if (x) goto loc_00000010;",       # backward
            "loc_00000020: ;",
            "    goto loc_00000010; /* up */",     # backward, lower address
            "    #define M() goto loc_00000010;",  # preprocessor: untouched
        ])
        self.assertEqual("    goto loc_00000020;", out[0])
        self.assertEqual("    if (x) { RECOMP_BACKEDGE(); goto loc_00000010; }", out[2])
        self.assertEqual("    { RECOMP_BACKEDGE(); goto loc_00000010; } /* up */", out[4])
        self.assertEqual("    #define M() goto loc_00000010;", out[5])

    # -- the behaviour --

    def _run(self, plain_mem, reg_locals=True, guard=False):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("C compiler unavailable")
        bodies = self._translate(plain_mem, reg_locals)
        defines = "#define RECOMP_GENERATED_CODE\n"
        if reg_locals:
            defines += "#define RECOMP_REG_LOCALS\n"
        if plain_mem:
            defines += "#define RECOMP_PLAIN_MEM\n"
        if guard:
            defines += "#define RECOMP_PLAIN_MEM_GUARD\n"
        src = (_HARNESS.replace("@DEFINES@", defines)
               .replace("@DECLS@", "\n".join(f"void sub_{a:08X}(void);" for a in bodies)
                        + ("\nvoid recomp_plain_mem_guard_hit(const char *f, uint32_t a)"
                           " { printf(\"guard %s %X\\n\", f, a); }" if guard else ""))
               .replace("@BODIES@", "\n".join(bodies.values())))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "pm.c"
            path.write_text(src)
            exe = Path(tmp) / "pm.exe"
            cmd = [cc, "-w", "-O2", str(path), "-o", str(exe),
                   "-I", str(_ROOT / "templates" / "runtime"), "-I", str(_ROOT / "src")]
            if os.name != "nt":
                cmd.append("-lm")
            built = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr[-3000:] + "\n" + src)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout.strip()

    def test_plain_and_volatile_agree(self):
        expect = "eax=33 ebx=33 ecx=0 esi=55 edi=66 esp=8000 g=28 g4=28"
        for reg_locals in (True, False):
            with self.subTest(reg_locals=reg_locals):
                self.assertEqual(expect, self._run(False, reg_locals))
                self.assertEqual(expect, self._run(True, reg_locals))

    def test_guard_is_silent_off_the_device_window(self):
        self.assertEqual("eax=33 ebx=33 ecx=0 esi=55 edi=66 esp=8000 g=28 g4=28",
                         self._run(True, guard=True))


if __name__ == "__main__":
    unittest.main()
