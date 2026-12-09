"""
Self-check: a function's bytes past its section's raw end are zeros.

Run: python3 tools/recomp/test_zero_fill_func_bytes.py

The disassembler now decodes an instruction that ends in a section's zero fill
(tools/disasm/test_zero_fill_tail.py), so a function's end can lie past the
raw data. The translator must read zeros there, as the XBE loader maps, not
the next section's file bytes.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp import config  # noqa: E402
from tools.recomp.translator import FunctionTranslator  # noqa: E402

BASE = 0x00010000
# xor eax, eax; mov dword ptr [eax], 0 trimmed to C7 00; then junk that
# belongs to another section in the file.
CODE = bytes.fromhex("33C0C700")
JUNK = bytes.fromhex("FFFFFFFFFFFFFFFF")


def test_bytes_past_the_raw_end_are_zero():
    image = CODE + JUNK
    config._install(
        [config.Section(".text", BASE, 0x40, 0x0000, len(CODE), True)],
        entry_point=BASE, kernel_thunk_addr=BASE, origin="zero-fill-test")
    end = BASE + 8
    db = {BASE: {"start": f"0x{BASE:08X}", "end": end, "_addr": BASE,
                 "size": 8}}
    tr = FunctionTranslator(image, db)
    assert tr._read_func_bytes(BASE, end) == bytes.fromhex("33C0C70000000000")
    # Wholly inside the raw data: unchanged.
    assert tr._read_func_bytes(BASE, BASE + 2) == CODE[:2]


if __name__ == "__main__":
    test_bytes_past_the_raw_end_are_zero()
    print("ok")
