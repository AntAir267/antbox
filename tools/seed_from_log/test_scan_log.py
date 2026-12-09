"""scan_log finds every runtime spelling of an address worth seeding."""
import unittest

from tools.seed_from_log.__main__ import scan_log


class ScanLogTest(unittest.TestCase):
    def test_stub_hit(self):
        log = "[STUB] unresolved 0x00011A40 reached, return 0x00012345 esp 0x00D0FF00\n"
        self.assertIn(0x11A40, scan_log(log))

    def test_icall_still_found(self):
        self.assertIn(0x301F0, scan_log("[ICALL] Failed to resolve VA 0x000301F0\n"))

    def test_both_in_one_log(self):
        log = ("[ICALL] Failed to resolve VA 0x00018120\n"
               "[STUB] unresolved 0x00086100 reached, return 0x0 esp 0x0\n")
        self.assertEqual({0x18120, 0x86100} & set(scan_log(log)), {0x18120, 0x86100})


if __name__ == "__main__":
    unittest.main()
