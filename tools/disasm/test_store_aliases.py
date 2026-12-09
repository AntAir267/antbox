"""
Self-check: --store-aliases makes a callback stored mid-body an alias entry.

Run: python3 tools/disasm/test_store_aliases.py

`mov dword ptr [esi+0x10], cb` installs a callback into a struct slot that is
later called through, and cb can sit anywhere, even mid-body after ordinary
code (AlexXT/XboxXBERecomp fecb7db, 5c6c3f5, cc510ae, MIT: Halo 2's
0x310389). An immediate inside a function used to become an alias only on a
clean start. With --store-aliases a store is enough, on an instruction of the
body's own decode. Off by default: on MA2 and Maximum Chase many such stores
are NV2A push-buffer method headers that happen to be code addresses.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import FunctionDetector  # noqa: E402
from tools.disasm.labels import LabelManager  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402
from tools.disasm.xrefs import build_xrefs  # noqa: E402

BASE = 0x00010000
TEXT = BASE + 0x1000
CB = TEXT + 12


def detect(code, store_aliases):
    raw = bytes(0x1000) + code
    text = SectionInfo(".text", TEXT, len(code), 0x1000, len(code), False,
                       True, "")
    image = BinaryImage("t.xbe", raw, BASE, 0x1000 + len(code), TEXT, 0,
                        sections=[text])
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    det = FunctionDetector(engine, image, build_xrefs(engine, image),
                           LabelManager())
    det.store_aliases = store_aliases
    det.detect_all([text])
    return det


def owner(install, target=CB):
    """push ebp; mov ebp, esp; <install target>; xor eax, eax;
    cb: mov eax, 1; pop ebp; ret"""
    code = b"\x55\x8B\xEC" + install + target.to_bytes(4, "little")
    code += b"\x33\xC0"
    assert TEXT + len(code) == CB
    code += b"\xB8\x01\x00\x00\x00\x5D\xC3"
    return code + b"\xCC" * 16


STORE = b"\xC7\x46\x10"         # mov dword ptr [esi+0x10], imm32
LOAD = b"\x90\x90\xB8"          # nop; nop; mov eax, imm32


def test_store_makes_an_alias_with_the_flag():
    det = detect(owner(STORE), True)
    assert det.functions[TEXT].end == CB + 7, "the owner must not be clamped"
    assert CB in det.functions, sorted(hex(a) for a in det.functions)
    assert det.functions[CB].detection_method == "tail_jump_alias"


def test_off_by_default():
    assert CB not in detect(owner(STORE), False).functions


def test_a_register_load_is_not_a_store():
    assert CB not in detect(owner(LOAD), True).functions


def test_mid_instruction_target_is_refused():
    # cb+1 is inside `mov eax, 1`: not on the body's decode
    assert CB + 1 not in detect(owner(STORE, CB + 1), True).functions


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")
