"""A C++ catch continuation, translated, compiled and run end to end.

Guest code (synthetic, MSVC's shapes): F links a try-block registration
(push -1 / push thunk / mov eax, fs:[0] / push eax / mov fs:[0], esp),
reserves a local slot below the registration and saves esp there, where
_JumpToContinuation reads it ([ebx-4], as MSVC's [ebp-10h]), and calls G. G plays
the part of a throw that a catch funclet handled: it loads the continuation
into eax and jumps to the CRT's _JumpToContinuation (mov esp, [ebx-4] /
mov ebp, [ebp-4] / jmp eax). The continuation CONT, after F's ret, returns
7; the ordinary path returns 1.

The translated C runs against recomp_types.h and the anchor stack taken
verbatim from src/kernel/xbox_memory_layout.c. Without the EH lift, the
`jmp eax` is an indirect tail jump to an address with no body, and F
returns 1 (or the run fails); with it, the native frames of G and JTC
unwind by longjmp and F resumes at CONT with esp where the guest left it.
"""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

import pytest

from . import config
from .translator import FunctionTranslator

_ROOT = Path(__file__).resolve().parents[2]
_RUNTIME = _ROOT / "templates" / "runtime"

BASE = 0x10000
F, G, JTC = BASE, BASE + 0x40, BASE + 0x60
THUNK, FUNCLET = BASE + 0x100, BASE + 0x110
FUNCINFO, TRYMAP, HANDLERS = BASE + 0x180, BASE + 0x1A0, BASE + 0x1C0


def _image():
    image = bytearray(b"\xCC" * 0x200)

    def put(va, data):
        image[va - BASE:va - BASE + len(data)] = data
        return va + len(data)

    end = put(F, b"\x6A\xFF"                                # push -1
                 + b"\x68" + struct.pack("<I", THUNK)       # push THUNK
                 + b"\x64\xA1\x00\x00\x00\x00"              # mov eax, fs:[0]
                 + b"\x50"                                  # push eax
                 + b"\x64\x89\x25\x00\x00\x00\x00"          # mov fs:[0], esp
                 + b"\x8B\xDC"                              # mov ebx, esp
                 + b"\x83\xEC\x04"                          # sub esp, 4 (the slot)
                 + b"\x89\x63\xFC")                         # mov [ebx-4], esp
    call_end = end + 5
    end = put(end, b"\xE8" + struct.pack("<i", G - call_end))   # call G
    end = put(end, b"\xB8\x01\x00\x00\x00"                  # mov eax, 1
                   b"\x83\xC4\x10\xC3")                     # add esp, 16; ret
    cont = end
    end = put(end, b"\xB8\x07\x00\x00\x00"                  # CONT: mov eax, 7
                   b"\x83\xC4\x10\xC3")                     # add esp, 16; ret
    f_end = end
    end = put(G, b"\x8B\xEB"                                # mov ebp, ebx
                 + b"\xB8" + struct.pack("<I", cont))       # mov eax, CONT
    put(end, b"\xE9" + struct.pack("<i", JTC - (end + 5)))  # jmp JTC
    put(JTC, bytes.fromhex("8b63fc8b6dfcffe0"))
    put(THUNK, b"\xB8" + struct.pack("<I", FUNCINFO) + b"\xE9\x00\x00\x00\x00")
    put(FUNCLET, b"\xB8" + struct.pack("<I", cont) + b"\xC3")
    put(FUNCINFO, struct.pack("<5I", 0x19930520, 0, 0, 1, TRYMAP))
    put(TRYMAP, struct.pack("<5I", 0, 0, 1, 1, HANDLERS))
    put(HANDLERS, struct.pack("<4I", 0, 0, 0, FUNCLET))
    return bytes(image), cont, f_end


def _runtime_block():
    """recomp_eh_anchor / recomp_eh_continue / recomp_eh_lost, verbatim."""
    text = (_ROOT / "src" / "kernel" / "xbox_memory_layout.c").read_text()
    start = text.index("#define RECOMP_EH_ANCHORS")
    end = text.index("/* Watchdog: dump the guest call stack")
    return text[start:end]


_HARNESS = r'''
#define RECOMP_GENERATED_CODE
%(reg_locals)s
#include "recomp_types.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp, g_eflags;
RECOMP_TLS uint32_t g_fs_base = 0x8000;
ptrdiff_t g_xbox_mem_offset;
static uint8_t guest[0x20000];
void recomp_unimpl(const char *t, uint32_t va) { (void)t; (void)va; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup_kernel(uint32_t va) { (void)va; return 0; }
static int failed_tail;
void recomp_icall_fail_log(uint32_t va) { (void)va; failed_tail++; }
void recomp_icall_trace_publish(void) {}
%(protos)s
%(runtime)s
%(code)s
int main(void) {
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    g_esp = 0x10000; g_ebx = 0x1234;
    g_esp -= 4; *(uint32_t *)(guest + g_esp) = 0xAAAAu;   /* F's return address */
    %(entry)s();
    printf("eax=%%u esp=%%x tail=%%d\n", g_eax, g_esp, failed_tail);
    return !(g_eax == 7 && g_esp == 0x10000 && failed_tail == 0);
}
'''


def _run(reg_locals):
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    image, cont, f_end = _image()
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="cxx-eh-compiled")
    db = {F: {"start": hex(F), "end": f_end, "_addr": F, "size": f_end - F},
          G: {"start": hex(G), "end": G + 12, "_addr": G, "size": 12},
          JTC: {"start": hex(JTC), "end": JTC + 8, "_addr": JTC, "size": 8}}
    translator = FunctionTranslator(image, db)
    translator.reg_locals = reg_locals
    code = "\n".join(translator.translate_function(a, db[a]) for a in (F, G, JTC))
    assert f"loc_{cont:08X}:" in code, code
    names = sorted(set(re.findall(r"\bsub_[0-9A-F]{8}\b", code)))
    protos = "\n".join(f"void {n}(void);" for n in names)
    source = _HARNESS % {"protos": protos, "runtime": _runtime_block(),
                         "code": code, "entry": f"sub_{F:08X}",
                         "reg_locals": "#define RECOMP_REG_LOCALS" if reg_locals else ""}
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "t.c"
        path.write_text(source)
        exe = Path(temp) / ("t.exe" if os.name == "nt" else "t")
        built = subprocess.run([cc, "-w", "-O2", "-I", str(_RUNTIME), str(path),
                                "-o", str(exe), "-lm"], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr[-3000:]
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
        assert ran.returncode == 0, ran.stdout + ran.stderr + code


def test_catch_continuation_resumes_its_function():
    _run(reg_locals=False)


def test_catch_continuation_resumes_its_function_with_register_locals():
    _run(reg_locals=True)
