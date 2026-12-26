"""A memory read-modify-write reads its operand once.

Guest memory operands lift to volatile MEMn accesses, so every textual read is
a load of its own. The RMW lifts read a memory destination for the carry,
again for the new value and a third time, after the store, for the flag
snapshot; a memory source for _fb, the carry and the value. x86 reads the
operand once: with another guest thread writing the word, or a trapped device
register behind it, the extra loads could see other values and the flags then
described a result that was never written. The lifts now load the operand
into a local once and take the carry, the stored value and the snapshot from
it (apexJCL/xboxrecomp 035f8a6e, MIT). Register-only forms are unchanged.

Each case lifts real bytes followed by a carry reader (setb al), so the carry
is emitted, and counts the loads and stores of the memory operand. The
behaviour (same results and flags as before) is the difftest's to check:
tools/difftest runs these forms against Unicorn.
"""
import re
import unittest

from . import config
from .translator import FunctionTranslator

BASE = 0x10000
_saved = {}


def setUpModule():
    _saved.update(vars(config))


def tearDownModule():
    for k, v in _saved.items():       # the next module expects the layout it had
        setattr(config, k, v)


def _lift(hexs):
    image = bytes.fromhex(hexs)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="test")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image), "_addr": BASE,
                 "size": len(image)}}
    out = FunctionTranslator(image, db).translate_function(BASE, db[BASE])
    return out[out.index("loc_"):]


_ACCESS = re.compile(r"\bMEM(8|16|32)\((esi(?: \+ 4)?)\)(\s*=(?!=))?")


def _loads_stores(code):
    loads = stores = 0
    for m in _ACCESS.finditer(code):
        if m.group(3):
            stores += 1
        else:
            loads += 1
    return loads, stores


SETB = "0f92c0"     # setb al: reads CF, so the carry is lifted
RET = "c3"

# (bytes, what): memory destination, one load and one store.
DEST = [
    ("014604", "add [esi+4], eax"),
    ("832e01", "sub dword [esi], 1"),
    ("2106", "and [esi], eax"),
    ("0906", "or [esi], eax"),
    ("3106", "xor [esi], eax"),
    ("0006", "add byte [esi], al"),
    ("66 0106".replace(" ", ""), "add word [esi], ax"),
    ("ff06", "inc dword [esi]"),
    ("fe0e", "dec byte [esi]"),
    ("f71e", "neg dword [esi]"),
    ("1106", "adc [esi], eax"),
    ("1906", "sbb [esi], eax"),
    ("c12603", "shl dword [esi], 3"),
    ("d32e", "shr dword [esi], cl"),
    ("d03e", "sar byte [esi], 1"),
    ("0fa40604", "shld [esi], eax, 4"),
    ("0fac0604", "shrd [esi], eax, 4"),
]

# Memory source, register destination: one load, no store.
SOURCE = [
    ("034604", "add eax, [esi+4]"),
    ("2b06", "sub eax, [esi]"),
    ("1306", "adc eax, [esi]"),
    ("1b06", "sbb eax, [esi]"),
]


class RmwReadOnce(unittest.TestCase):
    def test_memory_destination_is_loaded_once(self):
        for hexs, what in DEST:
            with self.subTest(what):
                code = _lift(hexs + SETB + RET)
                self.assertNotIn("RECOMP_UNIMPL", code)
                self.assertEqual(_loads_stores(code), (1, 1), code)

    def test_memory_source_is_loaded_once(self):
        for hexs, what in SOURCE:
            with self.subTest(what):
                code = _lift(hexs + SETB + RET)
                self.assertEqual(_loads_stores(code), (1, 0), code)

    def test_snapshot_is_the_stored_value(self):
        # The flags describe what was written, not a read-back.
        code = _lift("014604" + SETB + RET)
        self.assertIn("MEM32(esi + 4) = _rr;", code)
        self.assertIn("_fa = (uint32_t)(_rr)", code)

    def test_register_forms_are_unchanged(self):
        code = _lift("01c8" + SETB + RET)          # add eax, ecx
        self.assertNotIn("_rd", code)
        self.assertNotIn("_rr", code)
        self.assertIn("eax = eax + ecx;", code)


if __name__ == "__main__":
    unittest.main()
