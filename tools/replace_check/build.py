"""Build a replacement check: assemble stand-in originals, lift them with tools/recomp, compile them
with the harness (rc.c), the replacement and a case driver, and run it.

A toolkit test (test_api_d3d.py) uses all of it. A game's test needs only rc.h/rc.c: its lifted
originals are already in its generated C (ANTBOX.md, "How a game tests its replacements").
"""
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
BASE = 0x00011000

_CONFIG_GLOBALS = (
    "_SECTIONS", "SECTIONS", "_configured_from",
    "TEXT_VA_START", "TEXT_VA_END", "RDATA_VA_START", "RDATA_VA_END",
    "DATA_VA_START", "DATA_VA_END", "KERNEL_THUNK_ADDR", "ENTRY_POINT",
)


class Missing(Exception):
    """A tool the check needs is not installed (the test skips)."""


def _tool(*names: str) -> str:
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    raise Missing("none of " + ", ".join(names))


def assemble(src: Path) -> Tuple[bytes, Dict[str, int]]:
    """GNU as --32: the .text bytes (placed at BASE) and every label's offset in them."""
    as_ = _tool("as", "x86_64-linux-gnu-as", "i686-linux-gnu-as")
    objcopy = _tool("objcopy", "x86_64-linux-gnu-objcopy")
    nm = _tool("nm", "x86_64-linux-gnu-nm")
    with tempfile.TemporaryDirectory() as tmp:
        obj, binf = Path(tmp) / "s.o", Path(tmp) / "s.bin"
        r = subprocess.run([as_, "--32", "-o", str(obj), str(src)], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError("as: " + r.stderr)
        subprocess.run([objcopy, "-O", "binary", "-j", ".text", str(obj), str(binf)], check=True)
        syms = subprocess.run([nm, str(obj)], capture_output=True, text=True, check=True).stdout
        code = binf.read_bytes()
    labels = {}
    for line in syms.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tT":
            labels[parts[2]] = int(parts[0], 16)
    return code, labels


def functions(labels: Dict[str, int], names: Iterable[str]) -> Dict[str, Tuple[int, int]]:
    """name -> (va, size) from the `name` and `name_end` labels."""
    out = {}
    for n in names:
        if n not in labels or n + "_end" not in labels:
            raise KeyError("stand-in %s has no %s/%s_end labels" % (n, n, n))
        out[n] = (BASE + labels[n], labels[n + "_end"] - labels[n])
    return out


def lift(code: bytes, funcs: Dict[str, Tuple[int, int]],
         api_hooks: Optional[Dict[str, Tuple[str, List[int]]]] = None,
         reg_locals: bool = True) -> str:
    """The lifted C of every function, through the real translator. api_hooks: name -> (handler,
    args): the hook tools/recomp --api-fast puts at the top of the body (inert while
    g_recomp_api_fast is 0, which is how a case runs the original). reg_locals: registers as C
    locals, as regen builds them (the file then defines RECOMP_REG_LOCALS before recomp_types.h)."""
    from tools.recomp import config
    from tools.recomp.translator import FunctionTranslator
    from tools.xdk.api_fast import Hook

    image = bytes(code).ljust(len(code) + 0x10, b"\xcc")
    saved = {k: getattr(config, k) for k in _CONFIG_GLOBALS}
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="replace-check")
    try:
        db = {va: {"start": "0x%08X" % va, "end": va + n, "_addr": va, "size": n}
              for va, n in funcs.values()}
        t = FunctionTranslator(image, db)
        t.reg_locals = reg_locals
        if api_hooks:
            t.api_fast = {funcs[n][0]: Hook(funcs[n][0], n, h, list(a))
                          for n, (h, a) in api_hooks.items()}
        bodies = [t.translate_function(va, db[va]) for va in sorted(db)]
    finally:
        for k, v in saved.items():
            setattr(config, k, v)
    decls = "\n".join("void sub_%08X(void);" % va for va in sorted(db))
    return decls + "\n" + "\n".join(bodies)


def fnv_masked(code: bytes, masked: Iterable[int]) -> int:
    """xbox_api_d3d.c's code_sig hash: FNV-1a 64 of the bytes, the masked ones as 0."""
    m = set(masked)
    h = 0xCBF29CE484222325
    for k, b in enumerate(code):
        h ^= 0 if k in m else b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def code_sig(code: bytes, labels: Dict[str, int], fn: str, want_abs: List[int]) -> str:
    """A CodeSig initializer for stand-in `fn` from its <fn>_absN/<fn>_relN labels. Each abs
    operand must hold want_abs[N] (a check on the stand-in itself)."""
    start, end = labels[fn], labels[fn + "_end"]
    body = code[start:end]

    def offs(kind: str) -> List[int]:
        out, i = [], 0
        while "%s_%s%d" % (fn, kind, i) in labels:
            out.append(labels["%s_%s%d" % (fn, kind, i)] - 4 - start)
            i += 1
        return out

    ab, rel = offs("abs"), offs("rel")
    if len(ab) != len(want_abs):
        raise ValueError("%s: %d address operands, want %d" % (fn, len(ab), len(want_abs)))
    for o, w in zip(ab, want_abs):
        got = int.from_bytes(body[o:o + 4], "little")
        if got != w:
            raise ValueError("%s +0x%X holds 0x%08X, not 0x%08X" % (fn, o, got, w))
    if ab != sorted(ab) or rel != sorted(rel) or len(ab) > 8 or len(rel) > 6:
        raise ValueError("%s: operands out of order or too many" % fn)
    masked = [o + k for o in ab + rel for k in range(4)]
    h = fnv_masked(body, masked)
    return "{ %d, 0x%016XULL, { %s }, %d, { %s }, %d }" % (
        len(body), h, ", ".join("0x%X" % o for o in ab) or "0", len(ab),
        ", ".join("0x%X" % o for o in rel) or "0", len(rel))


def c_bytes(name: str, data: bytes) -> str:
    rows = [", ".join("0x%02X" % b for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return "static const unsigned char %s[%d] = {\n    %s\n};\n" % (name, len(data), ",\n    ".join(rows))


def compile_run(tmp: Path, sources: List[Path], defines: Iterable[str] = (),
                includes: Iterable[Path] = (), args: Iterable[str] = ()) -> subprocess.CompletedProcess:
    """Compile the sources into one program in tmp and run it."""
    cc = _tool("clang", "gcc", "cc")
    exe = tmp / "rc_case"
    inc = [str(HERE), str(tmp), str(ROOT / "templates" / "runtime"), str(ROOT / "src"),
           str(ROOT / "src" / "kernel"), str(ROOT / "src" / "platform"), str(ROOT / "include")]
    inc += [str(p) for p in includes]
    cmd = [cc, "-w", "-O1", "-fwrapv", "-g", "-o", str(exe)]
    cmd += ["-I" + i for i in inc]
    cmd += ["-D" + d for d in defines]
    cmd += [str(s) for s in sources]
    if os.name != "nt":
        cmd.append("-lm")
    built = subprocess.run(cmd, capture_output=True, text=True)
    if built.returncode:
        raise RuntimeError("build failed:\n" + built.stderr[-6000:])
    return subprocess.run([str(exe), *args], capture_output=True, text=True, cwd=str(tmp))


def summary(stdout: str) -> Tuple[int, int]:
    """(cases, failed) from rc_summary's last line."""
    m = re.findall(r": (\d+) cases, (\d+) failed", stdout)
    if not m:
        raise AssertionError("no summary line:\n" + stdout)
    return int(m[-1][0]), int(m[-1][1])
