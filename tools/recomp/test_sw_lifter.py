"""Lifter fixes from the 2026-12-13 sweep (branch sw-lifter): each case is a
real byte sequence translated, compiled against recomp_types.h and run, under
both register models. The finds are named by their sweep line (L238...)."""
import pytest

from ._run_lifted import run, translate

RET = b"\xc3"
# The tail every flag case below ends with: `jcc +1; ret; inc edx; ret`, so
# edx comes back 1 when the branch was taken and 0 when not (edx starts 0).
# `inc` is 0x40 + register: 0x46 counts in esi instead.
def taken_if(jcc_opcode, inc=0x42):
    return bytes([jcc_opcode, 0x01]) + RET + bytes([inc]) + RET


@pytest.mark.parametrize("reg_locals", [False, True])
@pytest.mark.parametrize("eax, ebx, taken", [(8, 0, 1), (0, 8, 0)])
def test_bt_carry_is_the_bit_at_the_bt(reg_locals, eax, ebx, taken):
    # L238 (after MisterAlex95/Xrecomp adcda7d7, MIT): bt eax,3; mov eax,ebx;
    # jc -- the carry is eax's bit 3 at the bt, not ebx's at the jc.
    code = bytes.fromhex("0fbae003 8bc3") + taken_if(0x72)
    assert run(code, {"eax": eax, "ebx": ebx, "edx": 0},
               reg_locals=reg_locals)["edx"] == taken


@pytest.mark.parametrize("reg_locals", [False, True])
def test_bt_bit_string_carry_survives_a_base_change(reg_locals):
    # bt [esi], ecx; mov esi, edi; jc -- esi pointed at a set bit, edi at 0.
    code = bytes.fromhex("0fa30e 8bf7") + taken_if(0x72)
    regs = {"esi": 0x1000, "edi": 0x2000, "ecx": 3, "edx": 0}
    assert run(code, regs, mem={0x1000: b"\x08"},
               reg_locals=reg_locals)["edx"] == 1


# L239 (after MisterAlex95/Xrecomp 2db4a566, MIT): rol/ror write CF and OF
# only; ZF/SF/PF stay the previous setter's.
@pytest.mark.parametrize("reg_locals", [False, True])
@pytest.mark.parametrize("prefix, jcc, regs, taken", [
    ("85c0 d1c1", 0x74, {"eax": 0, "ecx": 1}, 1),            # test; rol ecx,1; jz
    ("85c0 d1c1", 0x74, {"eax": 5, "ecx": 0}, 0),
    ("39d0 d1c9", 0x75, {"eax": 3, "edx": 3, "ecx": 2}, 0),   # cmp; ror ecx,1; jnz
    ("39d0 d1c9", 0x78, {"eax": 1, "edx": 3, "ecx": 2}, 1),   # cmp; ror; js
    ("39d0 c1c105", 0x76, {"eax": 3, "edx": 3, "ecx": 0}, 1),  # cmp; rol ecx,5; jbe (ZF)
    ("39d0 d1c1", 0x77, {"eax": 3, "edx": 3, "ecx": 0x80000000}, 0),  # ja: CF=1
    ("85c0 d3c1", 0x74, {"eax": 0, "ecx": 0}, 1),            # rol ecx,cl (cl=0)
])
def test_rotate_keeps_the_flags_it_does_not_write(reg_locals, prefix, jcc,
                                                   regs, taken):
    code = bytes.fromhex(prefix) + taken_if(jcc, inc=0x46)
    assert run(code, {**regs, "esi": 0},
               reg_locals=reg_locals)["esi"] == taken


# L243 (after MisterAlex95/Xrecomp 6500aa7c, MIT): a shift by cl that is
# zero keeps every flag the compare before it set.
@pytest.mark.parametrize("reg_locals", [False, True])
@pytest.mark.parametrize("shift, jcc, regs, taken", [
    ("d3e2", 0x74, {"eax": 3, "ebx": 3, "ecx": 0, "edx": 5}, 1),   # shl edx,cl; jz: cmp's ZF
    ("d3e2", 0x74, {"eax": 3, "ebx": 3, "ecx": 1, "edx": 5}, 0),   # count 1: the shift's ZF
    ("d3e2", 0x74, {"eax": 3, "ebx": 3, "ecx": 32, "edx": 5}, 1),  # 32 masks to 0
    ("d3ea", 0x72, {"eax": 1, "ebx": 3, "ecx": 0, "edx": 4}, 1),   # shr; jc: cmp's CF
    ("d3fa", 0x7c, {"eax": 1, "ebx": 3, "ecx": 0, "edx": 4}, 1),   # sar; jl: cmp's SF^OF
    ("d3fa", 0x7c, {"eax": 1, "ebx": 3, "ecx": 1, "edx": 4}, 0),
])
def test_shift_by_zero_cl_keeps_the_compare_flags(reg_locals, shift, jcc,
                                                   regs, taken):
    code = bytes.fromhex("39d8") + bytes.fromhex(shift) + taken_if(jcc, inc=0x46)
    assert run(code, {**regs, "esi": 0},
               reg_locals=reg_locals)["esi"] == taken


# L246 (after MisterAlex95/Xrecomp 5c936f3b, MIT): a REPE/REPNE compare
# reads each (volatile) element once, for ZF and CF both.
@pytest.mark.parametrize("code, reads", [
    ("f3a6 1bc0 c3", ("MEM8(esi)", "MEM8(edi)")),        # repe cmpsb; sbb
    ("f3a7 1bc0 c3", ("MEM32(esi)", "MEM32(edi)")),      # repe cmpsd; sbb
    ("f2ae 1bc0 c3", ("MEM8(edi)",)),                    # repne scasb; sbb
])
def test_rep_compare_reads_each_element_once(code, reads):
    c = translate(bytes.fromhex(code))
    loop = c[c.index("while (ecx != 0)"):c.index("/* rep")]
    assert "_cf = (_ea < _eb);" in loop
    for read in reads:
        assert loop.count(read) == 1, loop


# L249 (after MisterAlex95/Xrecomp 0b5e398d, MIT): bsf/bsr through
# RECOMP_BSF32/BSR32. eax starts 0x77 so a zero source shows it untouched;
# esi counts the jz (ZF = source is zero).
@pytest.mark.parametrize("reg_locals", [False, True])
@pytest.mark.parametrize("code, src, want", [
    ("0fbcc1", 0x00000001, 0), ("0fbcc1", 0x80000000, 31), ("0fbcc1", 0x00F0, 4),
    ("0fbdc1", 0x00000001, 0), ("0fbdc1", 0x80000000, 31), ("0fbdc1", 0x00F0, 7),
    ("0fbcc1", 0, 0x77), ("0fbdc1", 0, 0x77),
    ("660fbcc1", 0x12340100, 0x0008), ("660fbdc1", 0x1234F000, 0x000F),  # 16-bit
])
def test_bit_scans(reg_locals, code, src, want):
    got = run(bytes.fromhex(code) + taken_if(0x74, inc=0x46),
              {"eax": 0x77, "ecx": src, "esi": 0}, reg_locals=reg_locals)
    assert got["eax"] & (0xFFFF if code.startswith("66") else 0xFFFFFFFF) == want
    assert got["esi"] == (1 if src & (0xFFFF if code.startswith("66") else ~0) == 0 else 0)


def _run_c(body, flags=()):
    """Compile `body` (a main) against recomp_types.h and run it."""
    import shutil
    import subprocess
    import tempfile
    from pathlib import Path
    from .test_reg_locals import _ROOT
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    src = ("#define RECOMP_GENERATED_CODE\n#include \"recomp_types.h\"\n"
           "#include <stdio.h>\n#include <string.h>\n#include <math.h>\n"
           "RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;\n"
           "RECOMP_TLS uint32_t g_ebp, g_seh_ebp;\nptrdiff_t g_xbox_mem_offset;\n"
           + body)
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = Path(tmp) / "t.c", Path(tmp) / "t"
        c.write_text(src)
        built = subprocess.run([cc, "-w", *flags, str(c), "-o", str(exe), "-lm",
                                "-I", str(_ROOT / "templates" / "runtime"),
                                "-I", str(_ROOT / "src")],
                               capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-3000:]
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
    return ran


# L147 (after MisterAlex95/Xrecomp 54a7a3ae, MIT): pmaddwd's sum wraps, with
# no signed overflow in C (trapped here by the sanitizer), -fwrapv or not.
@pytest.mark.parametrize("flags", [
    ("-O2",), ("-O2", "-fwrapv"),
    ("-O0", "-fsanitize=signed-integer-overflow",
     "-fsanitize-trap=signed-integer-overflow"),
])
def test_pmaddwd_sum_wraps(flags):
    ran = _run_c(r"""
int main(void) {
    RecompMmx a, b, r;
    a.w[0] = a.w[1] = a.w[2] = a.w[3] = (int16_t)0x8000;
    b = a;
    r = MMX_PMADDWD(a, b);
    a.w[2] = 3; a.w[3] = -4; b.w[2] = 5; b.w[3] = 6;
    RecompMmx s = MMX_PMADDWD(a, b);
    printf("%08X %08X %d\n", r.ud[0], r.ud[1], s.d[1]);
    return 0;
}
""", flags)
    if "-fsanitize-trap=signed-integer-overflow" in flags and ran.returncode != 0 \
            and "unrecognized" in (ran.stderr or ""):
        pytest.skip("no trapping sanitizer")
    assert ran.returncode == 0, ran.stderr
    assert ran.stdout.split() == ["80000000", "80000000", "-9"]


# L222 (after MisterAlex95/Xrecomp 16f5deb2, MIT): an indirect tail jmp whose
# target cannot run pops what the jumper's own `ret N` pops.
_LOOKUP_STUBS = r"""
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup_kernel(uint32_t va) { (void)va; return 0; }
void recomp_icall_fail_log(uint32_t va) { (void)va; }
void recomp_icall_trace_publish(void) {}
"""


@pytest.mark.parametrize("reg_locals", [False, True])
@pytest.mark.parametrize("ret, popped", [("c20800", 12), ("c3", 4)])
def test_failed_indirect_tail_jmp_pops_the_jumpers_ret_n(reg_locals, ret, popped):
    # test ecx,ecx; jz L; mov eax,[ecx]; jmp [eax+8]; L: ret 8 (or ret).
    # ecx -> a vtable at 0x2000 whose slot 2 is 0x00DEAD00: nothing there.
    code = bytes.fromhex("85c9 7405 8b01 ff6008") + bytes.fromhex(ret)
    got = run(code, {"ecx": 0x1000}, mem={0x1000: (0x2000).to_bytes(4, "little"),
                                          0x2008: (0x00DEAD00).to_bytes(4, "little")},
              reg_locals=reg_locals, extra=_LOOKUP_STUBS)
    assert got["esp"] == 0x8000 - 4 + popped


# L255 (after MisterAlex95/Xrecomp b73b6ec2, MIT): recomp_fp_round24's range
# test on the bits, bit for bit the old fabs-and-compares test.
@pytest.mark.parametrize("opt", ["-O0", "-O2"])
def test_fp_round24_matches_the_old_test(opt):
    ran = _run_c(r"""
static double old_round24(double x) {
    double ax = fabs(x);
    int e;
    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0
        || x != x || ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);
    return ldexp((double)(float)x, e);
}
static int same(double x) {
    double a = old_round24(x), b = recomp_fp_round24(x);
    uint64_t ua, ub;
    memcpy(&ua, &a, 8); memcpy(&ub, &b, 8);
    if (a != a && b != b) return 1;          /* any NaN: the same class */
    return ua == ub;
}
int main(void) {
    static const uint64_t edges[] = {
        0, 0x8000000000000000ull, 0x3810000000000000ull, 0x380FFFFFFFFFFFFFull,
        0x47EFFFFFE0000000ull, 0x47EFFFFFE0000001ull, 0x47F0000000000000ull,
        0x7FF0000000000000ull, 0xFFF0000000000000ull, 0x7FF8000000000000ull,
        0x0000000000000001ull, 0x7FEFFFFFFFFFFFFFull, 0x3FF0000000000000ull,
        0xB810000000000000ull, 0xC7EFFFFFE0000000ull, 0x36A0000000000000ull };
    uint64_t s = 0x9E3779B97F4A7C15ull, bad = 0, n = 0;
    for (unsigned i = 0; i < sizeof edges / sizeof edges[0]; i++, n++) {
        double x; memcpy(&x, &edges[i], 8); bad += !same(x);
    }
    for (unsigned i = 0; i < 2000000; i++, n++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        /* half the draws near the float range, half anywhere */
        uint64_t u = (i & 1) ? s : (0x3700000000000000ull + (s % 0x1200000000000000ull))
                                   | (s & 0x8000000000000000ull);
        double x; memcpy(&x, &u, 8); bad += !same(x);
    }
    printf("%llu %llu\n", (unsigned long long)bad, (unsigned long long)n);
    return 0;
}
""", (opt,))
    assert ran.returncode == 0, ran.stderr
    bad, n = ran.stdout.split()
    assert bad == "0" and int(n) > 2000000


# L267 (after MisterAlex95/Xrecomp 9fbecab7, MIT): recomp_fist's limit is a
# constant, and the generated code builds with -fno-math-errno.
@pytest.mark.parametrize("flags", [("-O2",), ("-O2", "-fno-math-errno"), ("-O0",)])
def test_fist_limits(flags):
    ran = _run_c(r"""
int main(void) {
    /* RC: 0x000 nearest, 0x400 down, 0x800 up, 0xC00 toward zero */
    printf("%lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld\n",
        (long long)recomp_fist(32767.4, 0x000, 16),
        (long long)recomp_fist(32767.5, 0x000, 16),       /* rounds to 32768: out */
        (long long)recomp_fist(-32768.4, 0x000, 16),
        (long long)recomp_fist(-32768.6, 0x000, 16),
        (long long)recomp_fist(2147483647.9, 0xC00, 32),
        (long long)recomp_fist(2147483647.1, 0x800, 32),  /* up to 2^31: out */
        (long long)recomp_fist(-2147483648.9, 0xC00, 32),
        (long long)recomp_fist(9223372036854774784.0, 0x000, 64),
        (long long)recomp_fist(9223372036854775808.0, 0x000, 64),
        (long long)recomp_fist(NAN, 0x000, 32),
        (long long)recomp_fist(-INFINITY, 0x000, 16));
    return 0;
}
""", flags)
    assert ran.returncode == 0, ran.stderr
    assert ran.stdout.split() == [
        "32767", "-32768", "-32768", "-32768", "2147483647", "-2147483648",
        "-2147483648", "9223372036854774784", "-9223372036854775808",
        "-2147483648", "-32768"]


def test_generated_code_is_built_without_math_errno():
    from .test_reg_locals import _ROOT
    text = (_ROOT / "CMakeLists.txt").read_text()
    assert "-fno-math-errno" in text
    assert "ldexp" not in translate_fist_header()


def translate_fist_header():
    """recomp_fist's body in the runtime header."""
    from .test_reg_locals import _ROOT
    h = (_ROOT / "templates" / "runtime" / "recomp_types.h").read_text()
    start = h.index("static inline int64_t recomp_fist(")
    return h[start:h.index("}", start)]


# L387 (after rtaranu/xboxrecomp 13ab687e, MIT): flush-to-zero set by LDMXCSR
# reaches the host's MXCSR; 1e-20f squared is then 0, not a denormal.
@pytest.mark.parametrize("mxcsr, want", [(0x9F80, 0), (0x1F80, 0x000116C2)])
def test_ldmxcsr_flush_to_zero(mxcsr, want):
    # ldmxcsr [esi]; movss xmm0,[esi+12]; movss xmm1,[esi+12]; mulss xmm0,xmm1;
    # movss [esi+8],xmm0; ldmxcsr [esi+4]; mov eax,[esi+8]
    code = bytes.fromhex("0fae16 f30f10460c f30f104e0c f30f59c1 f30f114608"
                         " 0fae5604 8b4608 c3")
    mem = {0x1000: mxcsr.to_bytes(4, "little") + (0x1F80).to_bytes(4, "little")
           + bytes(4) + (0x1E3CE508).to_bytes(4, "little")}
    got = run(code, {"esi": 0x1000}, mem=mem, extra=_SSE_STATE)
    assert got["eax"] == want


_SSE_STATE = r"""
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
"""
