"""The windowed decode and the per-function cache change speed, not answers.

disasm_windowed must yield exactly what Capstone's disasm() over the whole
buffer yields -- same addresses, sizes and bytes, and the same stop at bytes
that are no instruction -- including when an instruction straddles a window
edge or the buffer ends inside a window. disassemble_function must return an
equal list from the cache, and a list the caller may change without changing
the next answer.
"""

import random
import unittest

from capstone import Cs, CS_ARCH_X86, CS_MODE_32

from . import disasm as D


def _plain(cs, code, address):
    return [(i.address, i.size, bytes(i.bytes)) for i in cs.disasm(code, address)]


def _windowed(cs, code, address):
    return [(i.address, i.size, bytes(i.bytes))
            for i in D.disasm_windowed(cs, code, address)]


class WindowedDecodeTest(unittest.TestCase):
    def setUp(self):
        self.cs = Cs(CS_ARCH_X86, CS_MODE_32)

    def test_random_bytes(self):
        rng = random.Random(1234)
        for n in list(range(0, 40)) + [D._WINDOW - 1, D._WINDOW, D._WINDOW + 1,
                                        3 * D._WINDOW + 7, 5000]:
            for _ in range(20):
                code = bytes(rng.randrange(256) for _ in range(n))
                self.assertEqual(_plain(self.cs, code, 0x11000),
                                 _windowed(self.cs, code, 0x11000), code.hex())

    def test_long_instructions_across_every_window_edge(self):
        # 10- and 11-byte instructions (mov dword [disp32], imm32 with a
        # prefix) laid so one straddles each window boundary at some offset.
        insn = bytes.fromhex("66c705785634120100")   # mov word [0x12345678], 1
        big = bytes.fromhex("c7057856341201000000")  # mov dword [0x12345678], 1
        for lead in range(0, 16):
            code = b"\x90" * lead + (insn + big) * 200
            self.assertEqual(_plain(self.cs, code, 0x20000),
                             _windowed(self.cs, code, 0x20000))

    def test_stops_where_disasm_stops(self):
        # An invalid opcode (0F 0B is ud2, valid; 0F FF is not) just before,
        # at, and after a window edge.
        for at in (D._WINDOW - 20, D._WINDOW - 15, D._WINDOW - 3, D._WINDOW,
                   D._WINDOW + 2):
            code = bytearray(b"\x90" * (2 * D._WINDOW))
            code[at:at + 2] = b"\x0f\xff"
            self.assertEqual(_plain(self.cs, bytes(code), 0x1000),
                             _windowed(self.cs, bytes(code), 0x1000), at)


class FunctionCacheTest(unittest.TestCase):
    def test_cached_answer_is_equal_and_independent(self):
        d = D.Disassembler()
        # push ebp; mov ebp, esp; xor eax, eax; pop ebp; ret
        code = bytes.fromhex("5589e531c05dc3")
        first = d.disassemble_function(code, 0x11000, 0x11000 + len(code))
        first.pop()                               # the caller's own list
        again = d.disassemble_function(code, 0x11000, 0x11000 + len(code))
        self.assertEqual([i.mnemonic for i in again],
                         ["push", "mov", "xor", "pop", "ret"])
        # Different bytes at the same address are a different answer.
        other = bytes.fromhex("90c3")
        self.assertEqual([i.mnemonic for i in d.disassemble_function(
            other, 0x11000, 0x11002)], ["nop", "ret"])
        # So are different resync points.
        with_resync = d.disassemble_function(code, 0x11000, 0x11000 + len(code),
                                             resync={0x11002})
        self.assertIn(0x11002, [i.address for i in with_resync])
        self.assertNotIn(0x11002, [i.address for i in again])


if __name__ == "__main__":
    unittest.main()
