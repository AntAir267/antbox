"""x87/SSE state save and restore: FNSTENV/FLDENV and FXSAVE/FXRSTOR.

Upstream xboxrecomp #353 (451a8847, Jaws, MIT). Until then AntBox lifted
FNSAVE/FRSTOR, FNINIT and FXTRACT but FNSTENV, FLDENV, FXSAVE and FXRSTOR fell
to RECOMP_UNIMPL, so state saved around a routine was never stored and a later
restore loaded whatever the memory held. They now lift onto runtime helpers
built from the state the model tracks (the control word, TOP, C3..C0, the eight
registers, MXCSR and the XMM file), with the tag word derived from TOP; the
FNSAVE image gains that tag word and the reserved halves the CPU fills with
ones. What is approximated is written down in recomp_types.h.

The emitted text is checked, then the lifted C is compiled against the real
runtime header and run against hand-worked images (the checks are upstream's,
on AntBox's recomp_f80_load/store and fxtract lift). Upstream's native
side-by-side run on an x86-64 host is not ported.
"""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from .disasm import BasicBlock, Instruction, Operand
from .lifter import Lifter, lift_basic_block
from .translator import FP_STACK_MACROS

_ROOT = Path(__file__).resolve().parents[2]


def _insn(mnemonic, op_str="", operands=(), raw=""):
    instruction = Instruction(0, max(len(raw) // 2, 2), mnemonic, op_str, raw)
    instruction.operands = list(operands)
    return instruction


def _mem(base="eax", disp=0, size=4):
    return Operand(type="mem", mem_base=base, mem_disp=disp, mem_size=size)


def _lift(mnemonic, op_str="", operands=(), raw=""):
    return "\n".join(Lifter().lift_instruction(_insn(mnemonic, op_str, operands, raw)))


class FpEnvLiftTest(unittest.TestCase):
    def test_fninit_resets_through_the_runtime(self):
        self.assertEqual(_lift("fninit"), "recomp_fninit(); /* fninit */")
        self.assertEqual(_lift("finit"), "recomp_fninit(); /* finit */")

    def test_environment_forms_pick_the_layout_from_the_66_prefix(self):
        for mnemonic, raw, helper, short in (
                ("fnstenv", "d930", "recomp_fnstenv", 0),
                ("fnstenv", "66d930", "recomp_fnstenv", 1),
                ("fstenv", "d930", "recomp_fnstenv", 0),
                ("fldenv", "d920", "recomp_fldenv", 0),
                ("fldenv", "66d920", "recomp_fldenv", 1),
                ("fnsave", "dd30", "recomp_fnsave", 0),
                ("fnsave", "66dd30", "recomp_fnsave", 1),
                ("fsave", "dd30", "recomp_fnsave", 0),
                ("frstor", "66dd20", "recomp_frstor", 1)):
            with self.subTest(mnemonic=mnemonic, raw=raw):
                out = _lift(mnemonic, "[eax]", [_mem(size=28)], raw)
                self.assertTrue(out.startswith(f"{helper}(eax, {short});"), out)

    def test_a_disp8_of_0x66_is_not_a_prefix(self):
        out = _lift("fnstenv", "[eax + 0x66]", [_mem(disp=0x66, size=28)], "d97066")
        self.assertTrue(out.startswith("recomp_fnstenv(eax + 0x66, 0);"), out)

    def test_fxsave_and_fxrstor(self):
        self.assertTrue(_lift("fxsave", "[esp]", [_mem("esp")], "0fae0424")
                        .startswith("recomp_fxsave(esp);"))
        self.assertTrue(_lift("fxrstor", "[eax + 0x10]", [_mem(disp=16)], "0fae4810")
                        .startswith("recomp_fxrstor(eax + 0x10);"))

    def test_none_is_unimplemented(self):
        for args in (("fnstenv", "[eax]", [_mem(size=28)], "d930"),
                     ("fldenv", "[eax]", [_mem(size=28)], "d920"),
                     ("fxsave", "[eax]", [_mem()], "0fae00"),
                     ("fxrstor", "[eax]", [_mem()], "0fae08")):
            with self.subTest(mnemonic=args[0]):
                self.assertNotIn("RECOMP_UNIMPL", _lift(*args))

    def test_register_operands_stay_unimplemented(self):
        self.assertIn("RECOMP_UNIMPL",
                      _lift("fxsave", "eax", [Operand(type="reg", reg="eax")]))

    def test_a_compare_survives_them(self):
        # None of these writes EFLAGS, so a jcc after them still reads the
        # cmp before them.
        insns = [_insn("cmp", "eax, ecx", [Operand(type="reg", reg="eax"),
                                           Operand(type="reg", reg="ecx")]),
                 _insn("fxsave", "[esp]", [_mem("esp")], "0fae0424"),
                 _insn("fnstenv", "[esp]", [_mem("esp", size=28)], "d93424"),
                 _insn("fninit"),
                 _insn("jb", "0x20", [Operand(type="imm", imm=0x20)])]
        for i, insn in enumerate(insns):
            insn.address = 2 * i
        insns[-1].jump_target = 0x20
        stmts, setter = lift_basic_block(Lifter(), BasicBlock(start=0, instructions=insns))
        self.assertEqual(setter[0], "cmp")
        self.assertNotIn("RECOMP_UNIMPL", "\n".join(stmts))


def _lifted_function(name, *args):
    body = Lifter().lift_instruction(_insn(*args))
    return f"static void {name}(void) {{\n    " + "\n    ".join(body) + "\n}\n"


_PRELUDE = r'''
#define RECOMP_GENERATED_CODE 1
#include "recomp_types.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
RECOMP_TLS uint32_t g_seh_ebp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS int g_fp_cmp;
RECOMP_TLS uint16_t g_fp_cc;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
ptrdiff_t g_xbox_mem_offset;
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
static uint8_t g_guest[0x1000] __attribute__((aligned(16)));
''' + "\n".join(FP_STACK_MACROS) + "\n"


def _lifted_set():
    mem28, mem4 = _mem(size=28), _mem()
    return "".join((
        _lifted_function("l_fninit", "fninit"),
        _lifted_function("l_ftst", "ftst"),
        _lifted_function("l_fnstenv", "fnstenv", "[eax]", [mem28], "d930"),
        _lifted_function("l_fnstenv16", "fnstenv", "[eax]", [mem28], "66d930"),
        _lifted_function("l_fldenv", "fldenv", "[eax]", [mem28], "d920"),
        _lifted_function("l_fldenv16", "fldenv", "[eax]", [mem28], "66d920"),
        _lifted_function("l_fnsave", "fnsave", "dword ptr [eax]", [mem4], "dd30"),
        _lifted_function("l_frstor", "frstor", "dword ptr [eax]", [mem4], "dd20"),
        _lifted_function("l_fxsave", "fxsave", "[eax]", [mem4], "0fae00"),
        _lifted_function("l_fxrstor", "fxrstor", "[eax]", [mem4], "0fae08"),
    ))


_MODEL_CHECKS = r'''
#define G(a) (g_guest + (a))
static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, G(a), 4); return v; }
static uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, G(a), 2); return v; }
static void wr16(uint32_t a, uint16_t v) { memcpy(G(a), &v, 2); }

int main(void) {
    unsigned i;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)g_guest;

    /* FNINIT then FNSTENV: the documented reset image, reserved halves set. */
    g_fp_control_word = 0x0C7Fu; g_fp_top = 5; g_fp_cc = 0x4500u;
    l_fninit();
    if (g_fp_control_word != 0x037F || g_fp_top != 0 || g_fp_cc != 0) return __LINE__;
    memset(g_guest, 0xAA, sizeof g_guest);
    eax = 0; l_fnstenv();
    if (rd32(0) != 0xFFFF037Fu || rd32(4) != 0xFFFF0000u || rd32(8) != 0xFFFFFFFFu) return __LINE__;
    if (rd32(12) || rd32(16) || rd32(20) || rd32(24) != 0xFFFF0000u) return __LINE__;
    if (g_guest[28] != 0xAA) return __LINE__;          /* 28 bytes, no more */

    /* Two values: physical 7 = 1.5 (valid), 6 = -0.0 (zero); after a compare. */
    fp_push(1.5); fp_push(-0.0); l_ftst();
    g_fp_control_word = 0x0360u;                        /* exceptions unmasked */
    eax = 0x40; l_fnstenv16();
    if (rd16(0x40) != 0x0360 || rd16(0x42) != (0x3000 | 0x4000)) return __LINE__;
    if (rd16(0x44) != 0x1FFF || g_guest[0x40 + 14] != 0xAA) return __LINE__;
    if (g_fp_control_word != 0x037F) return __LINE__;   /* FNSTENV masks */

    /* Specials and the empty/valid split around TOP. */
    fp_push((double)INFINITY); fp_push((double)NAN); fp_push(0x1p-1074);
    eax = 0; l_fnstenv();
    /* physical 7 valid, 6 zero, 5 special, 4 special, 3 valid, 0-2 empty */
    if (rd16(8) != (0x003F | (0u << 6) | (2u << 8) | (2u << 10) | (1u << 12) | (0u << 14)))
        return __LINE__;

    /* FLDENV takes CW, TOP and C3..C0 and leaves the registers alone. */
    memcpy(G(0x80), G(0), 28);
    wr16(0x84, (uint16_t)(0x3000 | 0x4100 | 0x00FF));
    l_fninit(); eax = 0x80; l_fldenv();
    if (g_fp_top != 6 || g_fp_cc != 0x4100 || g_fp_cmp != 0) return __LINE__;
    if (fp_top() != 0.0 || !signbit(fp_top()) || fp_st1() != 1.5) return __LINE__;
    if (g_fp_control_word != 0x037F) return __LINE__;
    memset(G(0x90), 0, 14);
    wr16(0x90, 0x0A7Fu);
    wr16(0x92, 0x3800u | 0x0100u | 0x0001u);           /* C0, and a flag dropped */
    eax = 0x90; l_fldenv16();
    if (g_fp_control_word != 0x0A7F || g_fp_top != 7 || g_fp_cc != 0x0100
        || g_fp_cmp != -1) return __LINE__;

    /* FNSAVE/FRSTOR round trip through the shared environment code. */
    l_fninit(); fp_push(2.0); fp_push(-3.25); g_fp_control_word = 0x027F;
    memset(g_guest, 0xAA, sizeof g_guest);
    eax = 0x100; l_fnsave();
    if (g_fp_control_word != 0x037F || g_fp_top != 0) return __LINE__;
    if (rd16(0x108) != 0x0FFF || g_guest[0x100 + 108] != 0xAA) return __LINE__;
    g_fp_stack[6] = g_fp_stack[7] = 99.0;
    eax = 0x100; l_frstor();
    if (g_fp_control_word != 0x027F || g_fp_top != 6 || fp_top() != -3.25
        || fp_st1() != 2.0) return __LINE__;

    /* FXSAVE: header, abridged tags, MXCSR, registers in stack order, XMM,
     * and nothing written at or past byte 288. */
    for (i = 0; i < 4; ++i) {
        g_xmm0.u[i] = 0x10101010u * i; g_xmm7.u[i] = 0xC0DE0000u + i;
    }
    g_mxcsr = 0x3F81u;
    memset(g_guest, 0xAA, sizeof g_guest);
    eax = 0x200; l_fxsave();
    if (rd16(0x200) != 0x027F || rd16(0x202) != 0x3000 || g_guest[0x204] != 0xC0
        || g_guest[0x205] != 0) return __LINE__;
    for (i = 6; i < 24; ++i) if (g_guest[0x200 + i]) return __LINE__;
    if (rd32(0x218) != 0x3F81u || rd32(0x21C) != 0) return __LINE__;
    if (rd32(0x220) != 0 || rd32(0x224) != 0xD0000000u || rd16(0x228) != 0xC000) return __LINE__;
    for (i = 0x22A; i < 0x230; ++i) if (g_guest[i]) return __LINE__;
    if (rd32(0x230 + 4) != 0x80000000u || rd16(0x230 + 8) != 0x4000) return __LINE__;
    if (rd32(0x2A4) != 0x10101010u || rd32(0x31C) != 0xC0DE0003u) return __LINE__;
    for (i = 0x200 + 288; i < 0x400; ++i) if (g_guest[i] != 0xAA) return __LINE__;
    if (g_fp_top != 6 || g_fp_control_word != 0x027F) return __LINE__;  /* no reset */

    /* FXRSTOR brings all of it back. */
    l_fninit(); g_mxcsr = 0x1F80u; memset(&g_xmm0, 0, 16); memset(&g_xmm7, 0, 16);
    eax = 0x200; l_fxrstor();
    if (g_fp_top != 6 || g_fp_control_word != 0x027F || g_mxcsr != 0x3F81u) return __LINE__;
    if (fp_top() != -3.25 || fp_st1() != 2.0) return __LINE__;
    if (g_xmm0.u[3] != 0x30303030u || g_xmm7.u[2] != 0xC0DE0002u) return __LINE__;
    puts("OK");
    return 0;
}
'''


class FpEnvRuntimeTest(unittest.TestCase):
    def test_helpers_build_the_documented_images(self):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("C compiler unavailable")
        src = _PRELUDE + _lifted_set() + _MODEL_CHECKS
        with tempfile.TemporaryDirectory(prefix="fpenv-") as tmp:
            path, exe = Path(tmp) / "fpenv.c", Path(tmp) / "fpenv.exe"
            path.write_text(src)
            cmd = [cc, "-w", "-O2", str(path), "-o", str(exe),
                   "-I", str(_ROOT / "templates" / "runtime"), "-I", str(_ROOT / "src")]
            if os.name != "nt":
                cmd.append("-lm")
            built = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr[-3000:])
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual((ran.returncode, ran.stdout.strip()), (0, "OK"),
                             f"check on line {ran.returncode} failed")


if __name__ == "__main__":
    unittest.main()
