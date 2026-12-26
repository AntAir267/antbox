"""Regressions for the lifter divergences tools/difftest found against Unicorn.

Each test lifts the instruction bytes that showed the divergence and pins
the emitted C. The behavioural check -- run in both engines from random
states and compare -- is tools/difftest/test_difftest.py::test_regression,
which needs unicorn; these need nothing.
"""
import os
import re
import unittest

from . import config
from .translator import FunctionTranslator

BASE = 0x10000
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
HEADER = os.path.join(ROOT, "templates", "runtime", "recomp_types.h")


_saved = {}


def setUpModule():
    _saved.update(vars(config))


def tearDownModule():
    for k, v in _saved.items():       # the next module expects the layout it had
        setattr(config, k, v)


def _lift(hexs, full=False):
    image = bytes.fromhex(hexs)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="test")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image), "_addr": BASE,
                 "size": len(image)}}
    out = FunctionTranslator(image, db).translate_function(BASE, db[BASE])
    return out if full else out[out.index("loc_"):]


class DifftestFixes(unittest.TestCase):
    def test_seto_setno_cmovo_cmovno_are_lifted(self):
        # add ecx,edx; seto dl; cmovno eax,ecx -- all three were RECOMP_UNIMPL.
        c = _lift("01d1" "0f90c2" "0f41c1" "c3")
        self.assertNotIn("RECOMP_UNIMPL", c)
        self.assertIn("/* seto */", c)
        self.assertIn("/* cmovno */", c)

    def test_narrow_mul_publishes_cf_of(self):
        # mul bl; setb al: CF/OF = high half nonzero (was the stale _flags).
        c = _lift("f6e3" "0f92c0" "c3")
        self.assertIn("_fa = ((_r >> 8) != 0)", c)
        self.assertIn("((_fa != 0)) ? 1 : 0); /* setb */", c)

    def test_three_operand_imul_feeds_cf(self):
        # imul ecx,ecx,7; sbb eax,eax: sbb read a _cf imul never wrote.
        c = _lift("6bc907" "1bc0" "c3")
        self.assertLess(c.index("_cf = (int)_fa;"), c.index("sbb"))

    def test_xadd_of_is_the_add_overflow(self):
        c = _lift("0fc1d1" "0f90c0" "c3")
        self.assertIn("(_fa - _fb)", c.split("/* seto */")[0].splitlines()[-1])

    def test_bt16_register_offset_is_mod_16(self):
        c = _lift("660fa3fe" "0f92c0" "c3")
        self.assertIn("(LO16(edi) & 15)", c)

    def test_shld_publishes_cf_and_of(self):
        c = _lift("0fa4f707" "0f92c0" "0f90c1" "c3")
        self.assertIn("_cf = (int)((_o >> (32u - _c)) & 1u)", c)
        self.assertIn("_fb = ((_o ^ _fa) >> 31) & 1u", c)
        self.assertIn("(_cf) ? 1 : 0); /* setb */", c)

    def test_shift_by_immediate_zero_keeps_the_flags(self):
        # add eax,ecx; shl edx,0; sete al: ZF is still the add's.
        c = _lift("03c1" "c1e200" "0f94c0" "c3")
        self.assertIn("shl by 0: no effect", c)
        self.assertIn("((_fa == 0)) ? 1 : 0); /* sete */", c)

    def test_bare_cmps_with_a_carry_reader_declares_cf(self):
        # cmpsb; adc eax,eax did not compile: _cf undeclared.
        out = _lift("a6" "13c0" "c3")
        self.assertIn("_cf = (_ea < _eb);", out)

    def test_rotate_publishes_of(self):
        c = _lift("d1c2" "0f90c0" "c3")
        self.assertIn("_fro = (((_rv >> 31) ^ _rv) & 1u)", c)
        self.assertIn("((_fro != 0)) ? 1 : 0); /* seto */", c)

    def test_scalar_double_uses_the_double_lane(self):
        c = _lift("f20f58d7" "f20f10ca" "f30f5aca" "f20f51c1" "c3")
        self.assertIn("xmm2.d[0] = xmm2.d[0] + xmm7.d[0]; /* addsd */", c)
        self.assertIn("xmm1.d[0] = xmm2.d[0]; /* movsd */", c)
        self.assertIn("xmm1.d[0] = (double)xmm2.f[0]; /* cvtss2sd */", c)
        self.assertIn("xmm0.d[0] = sqrt(xmm1.d[0]); /* sqrtsd */", c)

    def test_comiss_signed_conditions_see_of_sf_clear(self):
        # comiss xmm1,xmm2; setl al: SF = OF = 0, so "less" is never true.
        c = _lift("0f2fca" "0f9cc0" "c3")
        self.assertIn("(0) ? 1 : 0); /* setl */", c)

    def test_clang_byte_word_fixup_is_off_for_generated_code(self):
        # clang 20 turned `mov al, [eax]` into a zero extension (BW_FIXUP)
        with open(os.path.join(ROOT, "CMakeLists.txt")) as f:
            self.assertIn("--fixup-byte-word-insts=false", f.read())

    def test_generated_code_is_built_without_fp_contraction(self):
        # gcc -O2 on an FMA host fused mulps+addps (tools/difftest seq)
        with open(os.path.join(ROOT, "CMakeLists.txt")) as f:
            self.assertIn("-ffp-contract=off", f.read())

    def test_cvtps2pi_rounds_by_the_guest_mxcsr(self):
        with open(HEADER) as f:
            text = f.read()
        body = text[text.index("static inline int32_t MMX_CVT_F2I"):]
        body = body[:body.index("}")]
        self.assertIn("recomp_cvt_si32((double)v, g_mxcsr, truncate)", body)

    # ---- found by tools/difftest seq (instruction sequences), 2026-12-11 ----

    def test_flag_preserving_instructions_keep_the_setter(self):
        # test eax,eax; xlatb; je +0 -- xlatb (and movnt*, xorpd, cvtpi2ps,
        # in/out, l/mfence, rdtsc) leave EFLAGS alone; the lift dropped the
        # setter at them, so the je read the _flags fallback.
        for mid in ("d7",                  # xlatb
                    "0f2b5b10",            # movntps [ebx+0x10], xmm3
                    "660f57d3",            # xorpd xmm2, xmm3
                    "0f2aca",              # cvtpi2ps xmm1, mm2
                    "0faee8",              # lfence
                    "0f31"):               # rdtsc
            c = _lift("85c0" + mid + "7400" "c3")
            self.assertNotIn("_flags /* je", c, mid)
            self.assertIn("CMP_EQ(_fa, _fb)) goto", c, mid)

    def test_fcomi_writes_cf_for_sbb(self):
        # sub eax,ecx; fucomip st(1); sbb eax,eax: sbb read the sub's _cf.
        c = _lift("2bc1" "dfe9" "1bc0" "c3")
        self.assertIn("_cf = (g_fp_cmp < 0 || g_fp_cmp == 2);", c)
        self.assertLess(c.index("_cf = (g_fp_cmp"), c.index("sbb"))

    def test_comiss_writes_cf_for_adc(self):
        # sub eax,ecx; comiss xmm1,xmm2; adc eax,0
        c = _lift("2bc1" "0f2fca" "83d000" "c3")
        self.assertIn("_cf = !(_fca >= _fcb);", c)
        self.assertLess(c.index("_cf = !(_fca"), c.index("adc"))

    def test_cmpxchg_writes_cf_for_rcr(self):
        # btr ebx,0; cmpxchg eax,edx; rcr edx,16: rcr read btr's carry.
        c = _lift("0fbaf300" "0fb1d0" "c1da10" "c3")
        self.assertIn("_cf = (int)(_fa < _fb);", c)
        self.assertLess(c.index("_cf = (int)(_fa < _fb);"), c.index("rcr"))

    def test_zero_count_double_shift_keeps_the_shl_setter_and_its_cf(self):
        # shl si,4; shld esi,edi,0; seto al: seto reads shl's OF (CF ^ top
        # bit) through _cf, which has to be declared.
        c = _lift("66c1e604" "0fa4fe00" "0f90c0" "c3", full=True)
        self.assertIn("int _cf", c)

    def test_join_edge_condition_never_reads_an_undeclared_cf(self):
        # shl ah,4; js +1; inc esi; jl +0: the join's per-edge jl condition
        # for the shl edge is OF = CF ^ top bit, but nothing declared _cf.
        c = _lift("c0e404" "7801" "46" "7c00" "c3", full=True)
        if "_cf" in c.replace("int _cf", ""):
            self.assertIn("int _cf", c)

    def test_fsw_compare_keeps_the_fcomi_result_for_its_reader(self):
        # fucomi st(2); fucomp st(1); sete al with st0 = st1 = 1.0, st2 = 0.0:
        # sete reads the fucomi's ZF (0: st0 > st2). An FSW compare (fcom,
        # fucomp, ficom, ftst) writes only C3/C2/C0 (SDM FCOM/FUCOM: "EFLAGS
        # not affected"), but the lift answered the fcomi family's readers
        # from the value the fucomp had just overwritten, so sete gave 1
        # (tools/difftest seq, 2026-12-11). Also fcomip st(1); fcom m32; jbe.
        for code, fsw, reader in (("dbea" "dde9" "0f94c0" "c3", "/* fucomp", "/* sete"),
                                  ("dff1" "d81540000100" "7600" "c3", "/* fcom ", "/* jbe")):
            c = _lift(code)
            lines = c.splitlines()
            fsw_line = next(l for l in lines if fsw in l)
            read_line = next(l for l in lines if reader in l)
            cond = read_line[:read_line.index(reader)]
            for name in set(re.findall(r"\b(?:g_fp_cmp|_f[a-z_]*)\b", cond)):
                self.assertIsNone(re.search(r"\b%s\s*=(?!=)" % name, fsw_line),
                                  f"{fsw_line} overwrites {name}, which {read_line} reads")

    def test_mul_jbe_and_ja_are_decided_by_cf(self):
        # imul ecx,ebx,3; cmovbe eax,edx; seta cl: after mul/imul only CF = OF
        # is defined (SDM), and CF = 1 decides jbe (taken) and ja (not taken)
        # whatever the undefined ZF is. Both read the _flags fallback.
        c = _lift("6bcb03" "0f46c2" "0f97c1" "c3")
        self.assertNotIn("_flags /* cmovbe", c)
        self.assertNotIn("_flags /* seta", c)


class CoverageFixes(unittest.TestCase):
    """Forms `python -m tools.difftest cover` found stubbed or wrong (2026-12-12).

    The behavioural checks are test_difftest.py::test_cover_regression.
    """

    def assertLifted(self, hexs):
        c = _lift(hexs + "c3")
        self.assertNotIn("RECOMP_UNIMPL", c, hexs)
        return c

    def test_bt_word_bit_offset_is_signed_16_bit(self):
        # bt word [eax],cx; setb dl: the register offset is a signed 16-bit
        # value (SDM BT, bit-string addressing), not ecx.
        self.assertIn("(int16_t)", self.assertLifted("660fa308" "0f92c2"))

    def test_push_imm16_after_a_segment_prefix_moves_esp_by_2(self):
        # cs: then 66: push 5. The 66 is not the first byte.
        self.assertIn("esp -= 2;", self.assertLifted("2e666a05"))
        self.assertIn("esp -= 2;", self.assertLifted("666a05"))
        self.assertNotIn("esp -= 2;", self.assertLifted("6a05"))

    def test_enter_emits_only_what_its_level_needs(self):
        c = self.assertLifted("c8100000")          # enter 0x10, 0
        self.assertIn("esp -= 16u;", c)
        self.assertNotIn("for (", c)
        c = self.assertLifted("c8080003")          # enter 8, 3
        self.assertIn("_i < 3u", c)
        self.assertIn("PUSH32(esp, _frame);", c)
        self.assertIn("RECOMP_UNIMPL", _lift("66c8100000" "c3"))  # 16-bit frame

    def test_word_pusha_popa(self):
        self.assertIn("/* pushaw */", self.assertLifted("6660"))
        self.assertIn("/* popaw */", self.assertLifted("6661"))

    def test_pause_rep_lods_lock_adc_sbb(self):
        for hexs in ("f390", "f3ac", "f366ad", "f3ad", "f01108", "f01908"):
            self.assertLifted(hexs)

    def test_packed_bcd_load_store(self):
        self.assertIn("recomp_fbld(", self.assertLifted("df20"))
        self.assertIn("recomp_fbstp(", self.assertLifted("df30"))

    def test_sse2_packed_double(self):
        # addpd, mulpd, andpd, orpd, cmpltpd, shufpd, movmskpd, unpcklpd,
        # movlpd/movhpd load, cmpsd (scalar compare, not the string op).
        for hexs in ("660f58c1", "660f59c1", "660f54c1", "660f56c1",
                     "660fc2c101", "660fc6c101", "660f50c1", "660f14c1",
                     "660f1200", "660f1600", "f20fc2c101"):
            self.assertLifted(hexs)

    def test_aam_aad_publish_their_flags_through_g_eflags(self):
        # aad 10; je +0: je reads ZF from the image aad wrote.
        c = self.assertLifted("d50a" "7400")
        self.assertIn("/* aad", c)
        self.assertIn("(g_eflags & 0x040u)", c)
        self.assertIn("% 7u", self.assertLifted("d407"))     # aam 7
        self.assertIn("RECOMP_UNIMPL", _lift("d400" "c3"))    # aam 0: #DE

    def test_word_pushf_popf_move_esp_by_2(self):
        # 66 9C / 66 9D: FLAGS only, 2 bytes; popf keeps g_eflags' upper half.
        c = self.assertLifted("669c")
        self.assertIn("esp -= 2; MEM16(esp) = (uint16_t)recomp_pushfd(", c)
        c = self.assertLifted("669d" "7400")
        self.assertIn("(g_eflags & 0xFFFF0000u) | MEM16(esp); esp += 2;", c)
        self.assertIn("(g_eflags & 0x040u)", c)       # je reads the popped ZF
        # add then pushf: the tracked setter's flags go into the low word.
        self.assertIn("/* pushf (add) */", self.assertLifted("01c8" "669c"))

    def test_sse2_integer_and_conversions(self):
        # paddq, pmuludq, psadbw, packuswb, punpckhqdq, pshufd, psrldq,
        # psraw by xmm, cvtps2pd, cvtdq2ps, cvttpd2dq, cvtpd2pi, cvtpi2pd.
        for hexs in ("660fd4c1", "660ff4c1", "660ff6c1", "660f67c1",
                     "660f6dc1", "660f70c11b", "660f73d904", "660fe1c1",
                     "0f5ac1", "0f5bc1", "660fe6c1", "660f2dc1", "660f2ac1"):
            self.assertLifted(hexs)
        # movdqa/movdqu load and store, movnti, movq2dq, pinsrw, pextrw,
        # pmovmskb, maskmovdqu.
        for hexs in ("660f6f00", "f30f7f00", "0fc308", "f30fd6c1",
                     "660fc4c003", "660fc5c103", "660fd7c1", "660ff7c1"):
            self.assertLifted(hexs)
        # The MMX forms of the shared names still go to the MMX lifter.
        for hexs in ("0ff1c1", "0f71f003", "0f60c1", "0fd4c1"):
            self.assertNotIn("XMM_", self.assertLifted(hexs))


if __name__ == "__main__":
    unittest.main()
