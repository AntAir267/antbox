"""Entry stubs: a call or jump target inside a known function runs that code.

A target the detector left inside another function's body used to get a stub
that popped the return address and returned, skipping the code there. Now the
containing function is translated again, entered with a goto at the target
(translator.py, entry_stub; after MisterAlex95/Xrecomp b60eee17, MIT). Tested by
behaviour: the caller calls into the middle of FUNC, the copy is compiled
against the real runtime header and run, with and without register locals.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from . import config
from .test_reg_locals import _CONFIG_GLOBALS, _HARNESS, _ROOT, _rel
from .translator import FunctionTranslator

BASE = 0x00011000
CALLER, FUNC = BASE, BASE + 0x40
INSIDE = FUNC + 5          # `add eax, 2`, no function starts there


def _image():
    img = bytearray(b"\xCC" * 0x80)

    def put(at, code):
        img[at - BASE:at - BASE + len(code)] = code

    c = bytearray(b"\xB8\x0A\x00\x00\x00")                     # mov eax, 10
    c += b"\xE8" + _rel(CALLER + len(c), 5, INSIDE)            # call INSIDE
    c += b"\x8B\xD8"                                           # mov ebx, eax
    c += b"\xE8" + _rel(CALLER + len(c), 5, FUNC)              # call FUNC
    c += b"\x03\xC3\xC3"                                       # add eax, ebx; ret
    put(CALLER, c)
    # FUNC: mov eax, 1; INSIDE: add eax, 2; ret
    put(FUNC, b"\xB8\x01\x00\x00\x00\x83\xC0\x02\xC3")
    return bytes(img)


_FUNCS = {CALLER: 0x15, FUNC: 9}


class EntryStubTest(unittest.TestCase):
    def setUp(self):
        self._saved = {k: getattr(config, k) for k in _CONFIG_GLOBALS}
        image = _image()
        config._install(
            [config.Section(".text", BASE, len(image), 0, len(image), True)],
            entry_point=BASE, kernel_thunk_addr=BASE, origin="entry-stub-test")
        self.image = image

    def tearDown(self):
        for k, v in self._saved.items():
            setattr(config, k, v)

    def _translate(self, reg_locals):
        db = {a: {"start": f"0x{a:08X}", "end": a + n, "_addr": a, "size": n}
              for a, n in _FUNCS.items()}
        t = FunctionTranslator(self.image, db)
        t.reg_locals = reg_locals
        bodies = {a: t.translate_function(a, db[a]) for a in db}
        self.assertIn(INSIDE, t.lifter.referenced_calls)
        name = t.lifter.referenced_calls[INSIDE]
        return t, bodies, name

    def test_stub_is_the_function_entered_at_the_target(self):
        t, _, name = self._translate(True)
        code = t.entry_stub(INSIDE, name)
        self.assertIsNotNone(code)
        self.assertIn(f"void {name}(void)\n", code)
        self.assertIn(f"goto loc_{INSIDE:08X};", code)
        self.assertIn(f"loc_{INSIDE:08X}: ;", code)
        self.assertNotIn(f"void sub_{FUNC:08X}(void)", code)

    def test_no_stub_off_an_instruction_or_outside_functions(self):
        t, _, _ = self._translate(True)
        self.assertIsNone(t.entry_stub(INSIDE + 1, "sub_x"))     # inside `add eax, 2`
        self.assertIsNone(t.entry_stub(BASE + 0x30, "sub_y"))    # between functions
        self.assertIsNone(t.entry_stub(FUNC, "sub_z"))           # a start is no entry

    def _run(self, reg_locals):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("C compiler unavailable")
        t, bodies, name = self._translate(reg_locals)
        stub = t.entry_stub(INSIDE, name)
        decls = [f"void sub_{a:08X}(void);" for a in bodies] + [f"void {name}(void);"]
        src = (_HARNESS
               .replace("@DEFINES@", "#define RECOMP_GENERATED_CODE\n"
                        + ("#define RECOMP_REG_LOCALS\n" if reg_locals else ""))
               .replace("@DECLS@", "\n".join(decls))
               .replace("@BODIES@", "\n".join(list(bodies.values()) + [stub])))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "es.c"
            path.write_text(src)
            exe = Path(tmp) / "es.exe"
            built = subprocess.run(
                [cc, "-w", "-O2", str(path), "-o", str(exe), "-lm",
                 "-I", str(_ROOT / "templates" / "runtime"), "-I", str(_ROOT / "src")],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr[-3000:] + "\n" + src)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout.strip()

    def test_the_code_at_the_target_runs(self):
        # 10 + 2 = 12 into ebx (the old stub left eax 10), then FUNC gives 3:
        # 15. Both register models, and esp back where the harness left it.
        for reg_locals in (False, True):
            self.assertEqual("eax=15 ebx=12 ecx=0 esi=55 edi=66 esp=8000",
                             self._run(reg_locals))


if __name__ == "__main__":
    unittest.main()
