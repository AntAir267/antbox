"""The replacement check's harness (rc.h, rc.c) against its own gate (cases/gate.c): a correct
replacement passes; a wrong result, a wrong stack cleanup, a stray byte, a deeper x87 stack, a
callee-saved register, the direction flag, a forbidden external effect and an unexpected decline are
each caught for that reason; a capture replays to the same verdicts and one missing a page the
original writes is invalid."""
import os
import tempfile
from pathlib import Path

import pytest

from tools.replace_check import build as B


@pytest.mark.skipif(os.name == "nt", reason="replay needs POSIX")
def test_the_gate():
    try:
        code, labels = B.assemble(B.HERE / "cases" / "gate.S")
        funcs = B.functions(labels, ["add3"])
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            (tmp / "standins.c").write_text(
                "#define RECOMP_GENERATED_CODE\n#define RECOMP_REG_LOCALS\n"
                "#include \"recomp_types.h\"\n" + B.lift(code, funcs))
            va = funcs["add3"][0]
            (tmp / "standins.h").write_text(
                "void sub_%08X(void);\n#define SUB_add3 sub_%08X\n" % (va, va))
            ran = B.compile_run(tmp, [tmp / "standins.c", B.HERE / "cases" / "gate.c",
                                      B.HERE / "rc.c", B.HERE / "rc_standalone.c"])
    except B.Missing as e:
        pytest.skip(str(e))
    out = ran.stdout + ran.stderr
    assert ran.returncode == 0, out
    assert "gate: 16 checks, 0 wrong" in out, out
    assert "INVALID (touched guest 0x00200000, outside the capture of add3)" in out, out
