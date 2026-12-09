"""C++ catch continuations through the whole translator (AntBox's integration
of MarkPremier 3f45f572/6e9ab402).

A synthetic image: a function links a try-block registration whose handler
thunk is `mov eax, FuncInfo; jmp ...`, FuncInfo's one try block has one catch
funclet `mov eax, CONT; ret`, and CONT sits after the function's `ret` where
nothing jumps to it. Before, CONT was dropped as unreachable (no label, no
code) and the CRT's `jmp eax` was a plain indirect tail jump. Now the
registration arms the anchor, CONT keeps its block and label, and the
_JumpToContinuation epilogue calls recomp_eh_continue.
"""
import struct

from . import config
from .translator import FunctionTranslator

BASE = 0x10000
FUNC, CONT = BASE, BASE + 0x16
THUNK, FUNCLET, JTC = BASE + 0x100, BASE + 0x110, BASE + 0x120
FUNCINFO, TRYMAP, HANDLERS = BASE + 0x180, BASE + 0x1A0, BASE + 0x1C0


def _image():
    image = bytearray(b"\xCC" * 0x200)

    def put(va, data):
        image[va - BASE:va - BASE + len(data)] = data

    put(FUNC, b"\x6A\xFF"                                   # push -1
              + b"\x68" + struct.pack("<I", THUNK)          # push THUNK
              + b"\x64\xA1\x00\x00\x00\x00"                 # mov eax, fs:[0]
              + b"\x50"                                     # push eax
              + b"\x64\x89\x25\x00\x00\x00\x00"             # mov fs:[0], esp
              + b"\xC3")                                    # ret
    put(CONT, b"\xB8\x07\x00\x00\x00\xC3")                  # mov eax, 7; ret
    put(THUNK, b"\xB8" + struct.pack("<I", FUNCINFO) + b"\xE9\x00\x00\x00\x00")
    put(FUNCLET, b"\xB8" + struct.pack("<I", CONT) + b"\xC3")
    put(JTC, bytes.fromhex("8b63fc8b6dfcffe0"))
    put(FUNCINFO, struct.pack("<5I", 0x19930520, 0, 0, 1, TRYMAP))
    put(TRYMAP, struct.pack("<5I", 0, 0, 1, 1, HANDLERS))
    put(HANDLERS, struct.pack("<4I", 0, 0, 0, FUNCLET))
    return bytes(image)


def _translator():
    image = _image()
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="cxx-eh-translate")
    db = {FUNC: {"start": hex(FUNC), "end": CONT + 6, "_addr": FUNC, "size": CONT + 6 - FUNC},
          JTC: {"start": hex(JTC), "end": JTC + 8, "_addr": JTC, "size": 8}}
    return FunctionTranslator(image, db), db


def test_catch_continuation_keeps_its_block_and_the_anchor_branches_to_it():
    translator, db = _translator()
    code = translator.translate_function(FUNC, db[FUNC])
    assert "setjmp(*recomp_eh_anchor(esp))" in code, code
    assert f"if (g_eh_target == 0x{CONT:08X}u) goto loc_{CONT:08X};" in code, code
    assert f"loc_{CONT:08X}:" in code, code
    assert "eax = 0x7" in code or "eax = 7" in code, code
    # The anchor comes after the registration is linked.
    assert code.index("MEM32(XBOX_FS_BASE) = esp;") < code.index("recomp_eh_anchor"), code


def test_jump_to_continuation_becomes_the_native_continue():
    translator, db = _translator()
    code = translator.translate_function(JTC, db[JTC])
    assert "recomp_eh_continue(eax, ebx);" in code, code


def test_a_function_without_try_blocks_is_unchanged():
    translator, db = _translator()
    translator._cxx_eh = ({}, set())          # nothing found in the image
    code = translator.translate_function(FUNC, db[FUNC])
    assert "recomp_eh_anchor" not in code
    assert f"loc_{CONT:08X}:" not in code
