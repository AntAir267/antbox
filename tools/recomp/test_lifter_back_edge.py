"""--back-edge-yield: every loop back edge calls RECOMP_BACK_EDGE first, the
one guest CPU's safe point (RECOMP_DEBUG=cpu=one, src/kernel/kernel_cpu.c);
without the flag the output is what it was. After rtaranu/xboxrecomp's
translator (MIT; NOTICE)."""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp import config  # noqa: E402
from tools.recomp.translator import FunctionTranslator  # noqa: E402

BASE = 0x00010000

# L: dec eax ; jnz L ; ret
COUNT_DOWN = "4875fdc3"
# L: mov [eax],ecx ; cmp dword [ebx],0 ; jne L ; ret
STORE = "8908" + "833b00" + "75f9" + "c3"
# cmp eax,5 ; jge +2 (forward) ; nop ; nop ; ret
FORWARD = "83f805" + "7d02" + "9090" + "c3"


def _translate(hexcode, yield_=True):
    image = bytes.fromhex(hexcode)
    config._install(
        [config.Section(".text", BASE, len(image), 0, len(image), True)],
        entry_point=BASE, kernel_thunk_addr=BASE, origin="back-edge-test")
    db = {BASE: {"start": f"0x{BASE:08X}", "end": BASE + len(image),
                 "_addr": BASE, "size": len(image)}}
    t = FunctionTranslator(image, db)
    t.back_edge_yield = yield_
    return t.translate_function(BASE, db[BASE])


def test_a_loop_back_edge_calls_the_safe_point_first():
    code = _translate(COUNT_DOWN)
    assert ("{ RECOMP_BACK_EDGE(0x%08Xu); goto loc_%08X; }"
            % (BASE + 1, BASE)) in code, code


def test_a_loop_with_a_store_is_marked_too():
    assert "RECOMP_BACK_EDGE(" in _translate(STORE)


def test_a_forward_jump_is_left_alone():
    assert "RECOMP_BACK_EDGE" not in _translate(FORWARD)


def test_without_the_flag_the_output_is_unchanged():
    for code in (COUNT_DOWN, STORE, FORWARD):
        assert "RECOMP_BACK_EDGE" not in _translate(code, yield_=False)


def test_the_marked_edge_compiles_against_the_runtime_macro():
    import re
    import shutil
    import subprocess
    import tempfile
    import pytest

    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    hdr = open(os.path.join(os.path.dirname(__file__), "..", "..", "templates",
                            "runtime", "recomp_types.h"), encoding="utf-8").read()
    m = re.search(r"#define RECOMP_BACK_EDGE\(va\)[^\n]*\\\n[^\n]*\n", hdr)
    assert m, "RECOMP_BACK_EDGE not defined in recomp_types.h"
    stmt = next(ln for ln in _translate(COUNT_DOWN).splitlines()
                if "RECOMP_BACK_EDGE" in ln)
    src = ("#include <stdint.h>\n"
           "volatile int32_t g_xbox_guest_cpu_preempt;\n"
           "void xbox_CpuPreempt(uint32_t va) { (void)va; }\n"
           "#define RECOMP_REGS_OUT() ((void)0)\n"
           "#define RECOMP_REGS_IN() ((void)0)\n"
           + m.group(0) +
           "int f(uint32_t eax, uint32_t _fa) {\n"
           f"loc_{BASE:08X}: eax -= 1;\n" + stmt + "\n return 0; }\n")
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "t.c")
        open(c, "w").write(src)
        r = subprocess.run([cc, "-std=c11", "-Wall", "-Werror", "-c", c, "-o",
                            os.path.join(d, "t.o")], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr + src
