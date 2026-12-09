"""tools/check_tls_refs.py: .refptr reads of .tls symbols in a PE are found, nothing else is.

The end-to-end cases link a tiny PE with the host's own binutils (GNU as for ELF, objcopy to pe-x86-64, ld -m i386pep),
so they need no MinGW compiler; they are skipped where those binutils cannot make a PE.
"""
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tools.check_tls_refs import main, refptr_reads

# g_fp_stack and g_ok live in .tls, g_plain in .data. The .refptr cells are local labels in .text so that GNU as
# resolves the rip-relative loads itself (objcopy cannot carry an ELF PC32 relocation over to PE).
ASM = """
        .section .tls$,"aw"
        .globl g_fp_stack
g_fp_stack:
        .quad 0
        .globl g_ok
g_ok:
        .quad 0
        .data
        .globl g_plain
g_plain: .quad 0
        .text
        .globl _start
_start:
{body}
        ret
        .p2align 3
.refptr.g_fp_stack:
        .quad g_fp_stack
.refptr.g_plain:
        .quad g_plain
"""
BAD = "        movq .refptr.g_fp_stack(%rip), %rax\n        movq .refptr.g_plain(%rip), %rax"
GOOD = "        movq .refptr.g_plain(%rip), %rax"


def _link_pe(tmp_path, body):
    tools = [shutil.which(t) for t in ("as", "objcopy", "ld", "objdump", "nm")]
    if not all(tools):
        pytest.skip("needs GNU binutils")
    if "i386pep" not in subprocess.run(["ld", "-V"], capture_output=True, text=True).stdout:
        pytest.skip("ld cannot link a PE (no i386pep emulation)")
    src = tmp_path / "t.s"
    src.write_text(ASM.format(body=body))
    try:
        subprocess.run(["as", "--64", "-o", tmp_path / "t.o", src], check=True, capture_output=True)
        subprocess.run(["objcopy", "-O", "pe-x86-64", tmp_path / "t.o", tmp_path / "t.obj"], check=True,
                       capture_output=True)
        subprocess.run(["ld", "-m", "i386pep", "-e", "_start", "-o", tmp_path / "t.exe", tmp_path / "t.obj"],
                       check=True, capture_output=True)
    except subprocess.CalledProcessError as e:
        pytest.skip(f"host binutils cannot make the PE fixture: {e.stderr!r}")
    return str(tmp_path / "t.exe")


def test_refptr_read_of_tls_symbol_fails(tmp_path, capsys):
    exe = _link_pe(tmp_path, BAD)
    assert main([exe]) == 1
    err = capsys.readouterr().err
    assert "1 read(s)" in err
    assert "_start:" in err and "<.refptr.g_fp_stack>" in err
    assert "g_plain" not in err          # a .refptr to ordinary data is fine


def test_clean_image_passes(tmp_path, capsys):
    exe = _link_pe(tmp_path, GOOD)
    assert main([exe]) == 0
    assert "no global address reads" in capsys.readouterr().out


def test_image_without_tls_has_nothing_to_check(capsys):
    # The interpreter running this is an ELF/Mach-O/PE without .tls on every host this runs on.
    exe = sys.executable
    if not shutil.which("objdump") or not shutil.which("nm"):
        pytest.skip("needs objdump and nm")
    out = subprocess.run(["objdump", "-h", exe], capture_output=True, text=True)
    if out.returncode or " .tls " in out.stdout:
        pytest.skip("objdump cannot read the interpreter, or it has a .tls section")
    assert main([exe]) == 0
    assert "nothing to check" in capsys.readouterr().out


def test_refptr_reads_names_the_function():
    lines = [
        "0000000140001000 <sub_00036EC0>:",
        "   140001000:\tmov    0x9(%rip),%rax        # 140001010 <.refptr.g_fp_stack>",
        "   140001007:\tmov    0xa(%rip),%rax        # 140001018 <.refptr.g_other>",
        "0000000140001100 <sub_00040000>:",
        "   140001100:\tmov    %gs:0x58,%rax",
        "   140001109:\tmov    0x9(%rip),%rax        # 140001010 <.refptr.g_fp_stack>",
    ]
    bad = refptr_reads(lines, {"g_fp_stack", "g_eax"})
    assert len(bad) == 2
    assert bad[0].startswith("sub_00036EC0: ") and bad[1].startswith("sub_00040000: ")
    assert refptr_reads(lines, {"g_eax"}) == []
