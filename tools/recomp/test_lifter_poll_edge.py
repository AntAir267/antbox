"""With --poll-edges a poll loop's back edge calls RECOMP_POLL_EDGE with
the address it reads: one block that jumps back to its own start and only
reads memory, does register arithmetic and compares. Any other loop keeps
RECOMP_BACK_EDGE. From rtaranu/xboxrecomp 8cd1aa24 (MIT; NOTICE), the flag
adapted (--poll-edges, off by default)."""

from tools.recomp import config
from tools.recomp.translator import FunctionTranslator

BASE = 0x10000

# D3D's KickOff: L: test dword [eax+0x100410], 0x10000 ; jne L ; ret
KICKOFF = "f78010041000" + "00000100" + "75f4" + "c3"
# D3D's wait for pushbuffer room: L: mov ecx,[edx] ; mov edi,esi ;
# sub edi,ecx ; cmp eax,edi ; jb L ; ret
ROOM = "8b0a" + "8bfe" + "2bf9" + "3bc7" + "72f6" + "c3"
# A store in the loop: L: mov [eax],ecx ; cmp dword [ebx],0 ; jne L ; ret
STORE = "8908" + "833b00" + "75f9" + "c3"
# The address register is written inside: L: mov eax,[eax] ; test eax,eax ;
# jne L ; ret (a list walk, not a poll)
CHASE = "8b00" + "85c0" + "75fa" + "c3"
# No memory read: L: dec eax ; jnz L ; ret
COUNT_DOWN = "4875fdc3"
# A segment override: L: cmp dword fs:[0], 0 ; jne L ; ret
FS = "64833d0000000000" + "75f6" + "c3"


def _translate(hexcode, poll=True, yield_=True):
    image = bytes.fromhex(hexcode)
    config._install(
        [config.Section(".text", BASE, len(image), 0, len(image), True)],
        entry_point=BASE, kernel_thunk_addr=BASE, origin="poll-edge-test")
    db = {BASE: {"start": f"0x{BASE:08X}", "end": BASE + len(image),
                 "_addr": BASE, "size": len(image)}}
    t = FunctionTranslator(image, db)
    t.back_edge_yield = yield_
    t.poll_edges = poll
    return t.translate_function(BASE, db[BASE])


def _edge(code):
    return next(ln for ln in code.splitlines() if "_EDGE(" in ln).strip()


def test_without_poll_edges_a_poll_is_a_plain_back_edge():
    code = _translate(KICKOFF, poll=False)
    assert "RECOMP_POLL_EDGE" not in code and "RECOMP_BACK_EDGE" in code, code


def test_with_neither_flag_the_output_is_unchanged():
    code = _translate(KICKOFF, poll=False, yield_=False)
    assert "_EDGE(" not in code, code


def test_the_poll_edge_compiles_against_the_runtime_macro():
    import os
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
    m = re.search(r"#define RECOMP_POLL_EDGE\(va, addr\)[^\n]*\\\n[^\n]*\n", hdr)
    assert m, "RECOMP_POLL_EDGE not defined in recomp_types.h"
    src = ("#include <stdint.h>\n"
           "volatile int32_t g_xbox_guest_cpu_preempt, g_xbox_guest_cpu_ready;\n"
           "void xbox_CpuPoll(uint32_t va, uint32_t a) { (void)va; (void)a; }\n"
           "#define RECOMP_REGS_OUT() ((void)0)\n"
           "#define RECOMP_REGS_IN() ((void)0)\n"
           + m.group(0) +
           "#define CMP_NE(a, b) ((a) != (b))\n"
           "int f(uint32_t eax, uint32_t _fa, uint32_t _fb) {\n"
           f"loc_{BASE:08X}: ;\n    " + _edge(_translate(KICKOFF))
           + "\n return 0; }\n")
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "t.c")
        open(c, "w").write(src)
        r = subprocess.run([cc, "-std=c11", "-Wall", "-Werror", "-c", c, "-o",
                            os.path.join(d, "t.o")], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr + src


def test_kickoff_is_a_poll_of_its_register():
    code = _translate(KICKOFF)
    assert ("RECOMP_POLL_EDGE(0x%08Xu, (uint32_t)(eax + 0x100410u))" % (BASE + 10)) in code, code
    assert "RECOMP_BACK_EDGE" not in code


def test_the_wait_for_room_is_a_poll_of_the_pointer_it_reads():
    code = _translate(ROOM)
    assert ("RECOMP_POLL_EDGE(0x%08Xu, (uint32_t)(edx))" % (BASE + 8)) in code, code


def test_a_loop_with_a_store_is_not_a_poll():
    assert "RECOMP_BACK_EDGE" in _edge(_translate(STORE))


def test_a_loop_that_writes_its_address_register_is_not_a_poll():
    assert "RECOMP_BACK_EDGE" in _edge(_translate(CHASE))


def test_a_loop_with_no_read_is_not_a_poll():
    assert "RECOMP_BACK_EDGE" in _edge(_translate(COUNT_DOWN))


def test_a_read_through_fs_is_not_a_poll():
    assert "RECOMP_BACK_EDGE" in _edge(_translate(FS))
