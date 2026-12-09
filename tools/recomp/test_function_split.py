"""--split-functions: a split function computes exactly what the whole one did.

Upstream xboxrecomp #392 (b7bb42b0, rtaranu, MIT) and its tests, with
d57363ec / d367062c; AntBox adds the reg-verify and other-declaration
whole cases and a translator run with register locals (AntBox's default).
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import pytest

from . import config
from .function_split import split_function
from .translator import FunctionTranslator


def compiler():
    import shutil
    return shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")


def command(cc, sources, output):
    return [cc, "-w", "-O1", *map(str, sources), "-o", str(output)]

# Loops, a back edge across a cut, a switch whose arms jump to other chunks,
# a mid-function return, locals carried both ways, &_cf as a call argument,
# a goto named only in a comment.
LOOPS = """/**
 * sub_00001000
 */
void sub_00001000(void)
{
    uint32_t ebp = 0;
    int _cf = 0; /* carry flag */
    uint32_t _fa = 0, _fb = 0;
    ebp = g_ebp;

loc_00001000: ;
    eax = 0;
    _cf = 1;
loc_00001002: ;
    if (++steps > 10000) return;
    eax += ecx;
    ebp += 1;
    _fa = eax; _fb = ecx;
    if (eax & 1) goto loc_00001010;
    ecx -= 1;
    if (ecx) goto loc_00001002;
    goto loc_00001020;
loc_00001010: ;
    switch (ecx & 3) {
    case 0: ecx -= 1; goto loc_00001002;
    case 1: goto loc_00001020;
    default: break;
    }
    eax ^= (uint32_t)_cf + _fa;
    if (ecx > 100) return;
    ecx -= 1;
    (void)0; /* goto loc_00001099 - dead code, label not in function */
    if (ecx) goto loc_00001002;
loc_00001020: ;
    edx = ebp + (uint32_t)rot(&_cf) + _fb;
    _cf ^= 1;
    if (_cf && edx) eax += edx;
loc_00001030: ;
    eax = eax * 3u + 1u;
    ecx = ecx & 0xffu;
    edx ^= eax;
}
"""

# One basic block: cuts fall between statements, at synthetic labels.
STRAIGHT = """/**
 * sub_00002000
 */
void sub_00002000(void)
{
    uint32_t ebp = 0;
    ebp = g_ebp;

loc_00002000: ;
""" + "".join(
    f"    eax = eax * {k + 3}u + ecx;\n"
    f"    {{ uint32_t _t = eax ^ ebp; ecx += _t >> {k % 7}; }}\n"
    f"    ebp += eax;\n" for k in range(30)) + """    edx = ebp;
}
"""

# The lifter's direction-flag string ops: `if (...) { }` and `else { }` on two
# top-level lines, one statement that no cut may separate.
DF = """/**
 * sub_00004000
 */
void sub_00004000(void)
{
    uint32_t ebp = 0;
    ebp = g_ebp;

loc_00004000: ;
""" + "".join(
    f"    eax = eax * {k + 3}u + ecx;\n"
    f"    if (!g_df) {{ edx += eax; ecx += {k}u; }}\n"
    f"    else {{ edx -= eax; ecx -= {k}u; }}\n" for k in range(20)) + """    ebp += edx;
    edx ^= ebp;
}
"""


def _entry_variant(code, label):
    """What entry_stub makes of a function: renamed, entered at a label."""
    code = code.replace("void sub_00001000(void)", "void sub_00001008(void)")
    first = code.find("\nloc_")
    return (code[:first] + f"\n    /* entered at */\n    goto {label};\n"
            + code[first:])


def test_small_function_untouched():
    code, how = split_function(LOOPS, 1000)
    assert how == "small" and code == LOOPS


def test_split_structure():
    code, how = split_function(LOOPS, 12)
    kind, chunks, cross = how.split(":")
    assert kind == "split" and int(chunks) >= 3, how
    assert "struct sub_00001000_st { uint32_t next; uint32_t ebp; int _cf; " \
           "uint32_t _fa; uint32_t _fb; };" in code
    assert re.search(r"static RECOMP_NOINLINE void sub_00001000_c0\(", code)
    assert f" * Split into {chunks} chunks" in code
    # The comment is not a jump and is left as it was.
    assert "(void)0; /* goto loc_00001099 - dead code" in code
    # The whole function's code survives, rewritten only at jumps.
    assert code.count("eax = eax * 3u + 1u;") == 1


@pytest.mark.parametrize("reason,line", [
    ("setjmp", "    if (setjmp(g_jmp_buf)) { return; }"),
    ("address of _cf", "    g_ptr = (uintptr_t)&_cf;"),
    ("declaration in body", "    uint32_t _late = eax;"),
])
def test_left_whole(reason, line):
    code = LOOPS.replace("    eax = eax * 3u + 1u;\n",
                         line + "\n    eax = eax * 3u + 1u;\n")
    out, how = split_function(code, 12)
    assert how == f"whole:{reason}" and out == code


def test_straight_line_cut_between_statements():
    code, how = split_function(STRAIGHT, 30)
    assert how.startswith("split:"), how
    assert "sub_00002000_split1: ;" in code
    # Never inside the braces of a block-scoped temporary.
    for chunk in re.split(r"(?m)^static RECOMP_NOINLINE void sub_00002000_c\d+\(struct sub_00002000_st \*_s\)$",
                          code)[1:]:
        body = chunk.split("\n}\n")[0]           # without the closing brace
        assert body.count("{") - 1 == body.count("}"), body


def test_no_cut_before_else():
    for n in range(4, 61):
        code, how = split_function(DF, n)
        assert how.startswith("split:"), (n, how)
        assert not re.search(r"(?m)^\w+: ;\n\s*else\b", code), (n, code)


def test_tiny_thresholds_finish():
    # Chunks of one line: each cut must still move past the one before it.
    # In a child process, so a regression fails instead of hanging.
    src = ("from tools.recomp.function_split import split_function\n"
           "from tools.recomp.test_function_split import LOOPS\n"
           "print([split_function(LOOPS, n)[1].split(':')[0] for n in (1, 2, 3)])\n")
    r = subprocess.run([sys.executable, "-c", src], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parents[2], timeout=30)
    assert r.stdout.strip() == "['split', 'split', 'split']", r.stdout + r.stderr


def test_cuts_avoid_loops():
    # The loop at loc_00001002 runs to loc_00001020's back edges; a cut that
    # no back edge spans exists past it, at loc_00001020 or later.
    code, _ = split_function(LOOPS, 40)
    cuts = re.findall(r"case 0x(\d)0000u: goto (\w+);", code)
    firsts = [lab for k, lab in cuts]
    assert "loc_00001002" not in firsts[1:] and "loc_00001010" not in firsts[1:], code


HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#define RECOMP_NOINLINE
static uint32_t eax, ecx, edx, g_ebp, g_df, steps;
static uintptr_t g_ptr;
static int rot(int *cf) { int v = *cf; *cf = !v; return v; }
"""


def _compare(cases):
    """cases: {tag: (whole code, split code, function name)}; runs both forms
    over the same inputs and compares the register results."""
    cc = compiler()
    if not cc:
        pytest.skip("C compiler unavailable")
    out = {}
    for form in (0, 1):
        src = HARNESS
        main = "int main(void) {"
        for tag, (whole, split, name) in cases.items():
            src += (whole, split)[form]
            main += f"""
    for (uint32_t i = 1; i < 60; i++) {{
        eax = 7; ecx = i; edx = 0; g_ebp = i * 5; g_df = i & 1; steps = 0;
        {name}();
        printf("{tag} %u %08x %08x %08x %u\\n", (unsigned)i,
               (unsigned)eax, (unsigned)ecx, (unsigned)edx, (unsigned)steps);
    }}"""
        src += main + "\n    return 0;\n}\n"
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "t.c"
            source.write_text(src)
            exe = Path(temp) / "t.exe"
            r = subprocess.run(command(cc, [source], exe), capture_output=True,
                               text=True)
            assert r.returncode == 0, r.stdout + r.stderr + src
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            out[form] = r.stdout
    assert out[0] == out[1]
    assert out[0].count("\n") == 59 * len(cases)


def test_split_runs_the_same():
    cases = {}
    for n in (12, 20, 40):
        code, how = split_function(LOOPS, n)
        assert how.startswith("split:"), how
        tag = f"loops{n}"
        rename = lambda c: c.replace("sub_00001000", f"sub_{tag}")
        cases[tag] = (rename(LOOPS), rename(code), f"sub_{tag}")
    for n in (30, 60):
        code, how = split_function(STRAIGHT, n)
        assert how.startswith("split:"), how
        tag = f"straight{n}"
        rename = lambda c: c.replace("sub_00002000", f"sub_{tag}")
        cases[tag] = (rename(STRAIGHT), rename(code), f"sub_{tag}")
    for n in (8, 20):
        code, how = split_function(DF, n)
        assert how.startswith("split:"), how
        tag = f"df{n}"
        rename = lambda c: c.replace("sub_00004000", f"sub_{tag}")
        cases[tag] = (rename(DF), rename(code), f"sub_{tag}")
    # Entry variants: entered mid-function, in a chunk other than the first.
    for label in ("loc_00001010", "loc_00001020", "loc_00001030"):
        whole = _entry_variant(LOOPS, label)
        code, how = split_function(whole, 12)
        assert how.startswith("split:"), how
        tag = f"entry{label[-4:]}"
        rename = lambda c: c.replace("sub_00001008", f"sub_{tag}")
        cases[tag] = (rename(whole), rename(code), f"sub_{tag}")
    _compare(cases)


def test_translator_option():
    # mov eax,1; then 40 x (add eax,ecx; jnz +0); ret -- many labels.
    image = bytes.fromhex("b801000000" + "01c87500" * 40 + "c3")
    base = 0x10000
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="function-split")
    db = {base: {"start": hex(base), "end": base + len(image), "_addr": base,
                 "size": len(image)}}
    t = FunctionTranslator(image, db)
    whole = t.translate_function(base, db[base])
    assert "_st" not in whole
    t.split_lines = 60
    split = t.translate_function(base, db[base])
    assert "struct sub_00010000_st" in split, split
    assert t.split_report["split"] == 1 and t.split_report["chunks"] >= 2


@pytest.mark.parametrize("reason,line", [
    ("reg-verify", "    RECOMP_EBP_ENTRY();"),
    ("prologue declaration", "    RecompXmm _x;"),
])
def test_left_whole_for_the_prologue(reason, line):
    code = LOOPS.replace("    ebp = g_ebp;\n", line + "\n    ebp = g_ebp;\n", 1)
    out, how = split_function(code, 12)
    assert how == f"whole:{reason}" and out == code


def test_translator_option_with_register_locals():
    # The same image with AntBox's default register locals: every register is
    # a local carried through the chunk struct.
    image = bytes.fromhex("b801000000" + "01c87500" * 40 + "c3")
    base = 0x10000
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="function-split")
    db = {base: {"start": hex(base), "end": base + len(image), "_addr": base,
                 "size": len(image)}}
    t = FunctionTranslator(image, db)
    t.reg_locals = True
    t.split_lines = 60
    split = t.translate_function(base, db[base])
    m = re.search(r"struct sub_00010000_st \{ uint32_t next; ([^}]*)\};", split)
    assert m, split
    for reg in ("eax", "ecx", "esp"):
        assert f"uint32_t {reg};" in m.group(1), m.group(1)
    assert t.split_report["split"] == 1 and t.split_report["chunks"] >= 2


_REG_LOCALS_HARNESS = r"""
#define RECOMP_GENERATED_CODE 1
#define RECOMP_REG_LOCALS 1
#include "recomp_types.h"
#include <stdio.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp;
ptrdiff_t g_xbox_mem_offset;
static uint8_t s_mem[0x100];
@FUNC@
int main(void) {
    unsigned i;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)s_mem;
    for (i = 0; i < 9; i++) {
        g_eax = 0; g_ecx = i * 0x01010101u; g_esp = 0x80;
        sub_00010000();
        printf("%u %08x %08x %08x\n", i, (unsigned)g_eax, (unsigned)g_ecx, (unsigned)g_esp);
    }
    return 0;
}
"""


def test_translator_split_with_register_locals_runs_the_same():
    """The translator's own output, whole and split, against the runtime
    header: the register locals go through the chunk struct and come back."""
    cc = compiler()
    if not cc:
        pytest.skip("C compiler unavailable")
    root = Path(__file__).resolve().parents[2]
    image = bytes.fromhex("b801000000" + "01c87500" * 40 + "c3")
    base = 0x10000
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="function-split")
    db = {base: {"start": hex(base), "end": base + len(image), "_addr": base,
                 "size": len(image)}}
    t = FunctionTranslator(image, db)
    t.reg_locals = True
    forms = [t.translate_function(base, db[base])]
    t.split_lines = 60
    forms.append(t.translate_function(base, db[base]))
    assert "struct sub_00010000_st" in forms[1]
    out = []
    for code in forms:
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "t.c"
            source.write_text(_REG_LOCALS_HARNESS.replace("@FUNC@", code))
            exe = Path(temp) / "t.exe"
            r = subprocess.run([cc, "-w", "-O1", "-I", str(root / "templates" / "runtime"),
                                "-I", str(root / "src"), str(source), "-o", str(exe), "-lm"],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr[-3000:] + code
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            out.append(r.stdout)
    assert out[0] == out[1] and out[0].count("\n") == 9
