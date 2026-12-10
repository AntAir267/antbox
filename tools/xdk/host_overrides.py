"""
By-name host overrides: library functions, named in the XBE by the XDK
matchers, whose recompiled body starts with a call to host code.

Usage:
    python -m tools.xdk.host_overrides game.xbe [--json out.json]

tools/recomp --host-overrides calls plan_xbe() and emits, at the top of each
overridden function,

    if (<handler>(<operands>...)) return; /* host override: <name> */

The table is xdk/host_overrides.toml. The handler (runtime C) runs with the
guest registers in g_eax... and the stack at g_esp, as the function would.
When it does the function's work it pops the frame as the function's `ret`
would and returns 1, and the recompiled body is skipped; when it returns 0 the
body runs (a handler can be a pure pre-hook that way).

This is the general form of the API fast path (tools/xdk/api_fast.py, which
is for D3D and switched at run time): no XDK-build list and no switch, but
each entry can check the function's own bytes. An operand is a dword read
from the function's code, given as [offset, "the opcode bytes before it"];
when those bytes are not there the function is not overridden and the report
says why. That way an operand such as a TLS offset the linker chose comes
from the very instruction that uses it.

A function is overridden when the matchers (tools/xdk/match.py's hk21x
tables merged with the OOVPA matcher, as tools.disasm --xdk-sigs runs them)
name exactly one address for it at medium confidence or better and every
operand reads.
"""

import argparse
import json
import os
import sys
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

try:
    import tomllib
except ImportError:                      # Python < 3.11
    import tomli as tomllib              # type: ignore

TABLE = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "xdk",
                                      "host_overrides.toml"))
MIN_CONFIDENCE = 0.8                     # tools.xdk.match's "medium"


@dataclass
class Override:
    va: int
    name: str
    handler: str
    args: List[int] = field(default_factory=list)

    def c_line(self) -> str:
        args = ", ".join("0x%08Xu" % a for a in self.args)
        return "    if (%s(%s)) return; /* host override: %s */" % (self.handler, args, self.name)

    def c_decl(self) -> str:
        params = ", ".join("uint32_t" for _ in self.args) or "void"
        return "int %s(%s);" % (self.handler, params)


def describe_convention(cv: dict) -> str:
    """Why a function with a non-standard convention is left alone."""
    if cv.get("oovpa"):
        from tools.xdk.ltcg import parse
        c = parse(cv["oovpa"])
        what = "LTCG convention (%s: %s)" % (cv["oovpa"], c.describe() if c else "?")
    else:
        me = cv.get("measured", {})
        what = "convention moved (reads %s, pops %s; reference reads %s, pops %s)" % (
            " ".join(me.get("regs", [])) or "none", "/".join(map(str, me.get("pops", []))) or "-",
            " ".join(me.get("ref_regs", [])) or "none",
            "/".join(map(str, me.get("ref_pops", []))) or "-")
    return what + ": the handler reads a stack frame"


def load_table(path: str = TABLE) -> List[dict]:
    with open(path, "rb") as f:
        return tomllib.load(f).get("function", [])


def _operands(entry: dict, va: int, read: Callable[[int, int], Optional[bytes]]
              ) -> Tuple[Optional[List[int]], str]:
    """The entry's operands at va, or (None, why)."""
    out = []
    for off, want in entry.get("operands", []):
        want_b = bytes.fromhex(want)
        got = read(va + off, len(want_b) + 4)
        if got is None or len(got) < len(want_b) + 4:
            return None, "cannot read +0x%X" % off
        if got[:len(want_b)] != want_b:
            return None, "+0x%X is %s, not %s" % (off, got[:len(want_b)].hex().upper(),
                                                   want.upper())
        out.append(int.from_bytes(got[len(want_b):len(want_b) + 4], "little"))
    return out, ""


def plan(functions: Dict[int, Tuple[str, float]], table: List[dict],
         read: Callable[[int, int], Optional[bytes]], build: int = 0,
         conventions: Optional[Dict[int, dict]] = None
         ) -> Tuple[Dict[int, Override], List[str]]:
    """Overrides by function address, and a line per entry not taken.
    functions: va -> (name, confidence 0..1); read(va, n): the image's bytes;
    conventions: the matchers' Result.conventions, va -> a non-standard
    calling convention known there (tools/xdk/ltcg.py). A handler reads the
    function's stdcall frame at g_esp, so such a function is not overridden
    unless its entry says `any_convention = true`."""
    conventions = conventions or {}
    by_name: Dict[str, List[Tuple[int, float]]] = {}
    for va, (name, conf) in functions.items():
        by_name.setdefault(name, []).append((va, conf))
    out: Dict[int, Override] = {}
    notes: List[str] = []
    for e in table:
        name = e["name"]
        builds = e.get("builds")
        if builds and build not in builds:
            notes.append("%s: not checked on XDK %d" % (name, build))
            continue
        found = [(va, c) for va, c in by_name.get(name, []) if c >= MIN_CONFIDENCE]
        if len(found) != 1:
            notes.append("%s: %s" % (name, "not found" if not found
                                     else "found %d times" % len(found)))
            continue
        va = found[0][0]
        cv = conventions.get(va)
        if cv and not e.get("any_convention"):
            notes.append("%s at 0x%08X: %s" % (name, va, describe_convention(cv)))
            continue
        args, why = _operands(e, va, read)
        if args is None:
            notes.append("%s at 0x%08X: %s" % (name, va, why))
            continue
        out[va] = Override(va, name, e["handler"], args)
    return out, notes


def plan_xbe(xbe_path: str, table_path: str = TABLE
             ) -> Tuple[Dict[int, Override], List[str], int]:
    """Names the XBE's library functions (both matchers) and plans."""
    from tools.xdk.match import match_for_detector
    from tools.xdk.image import Image
    with open(xbe_path, "rb") as f:
        data = f.read()
    res = match_for_detector(data)
    img = Image.from_bytes(data)

    def read(va: int, n: int) -> Optional[bytes]:
        sec = img.section_at(va) if hasattr(img, "section_at") else None
        if sec is None:
            for s in img.sections:
                if s.va <= va < s.va + s.vsize:
                    sec = s
                    break
        if sec is None or va + n > sec.va + min(sec.vsize, sec.rsize):
            return None
        off = sec.raw + (va - sec.va)
        return img.data[off:off + n]

    fns = {va: (m.name, m.confidence) for va, m in res.matches.items()
           if getattr(m, "kind", "function") == "function"}
    out, notes = plan(fns, load_table(table_path), read, getattr(res, "build", 0) or 0,
                      getattr(res, "conventions", None))
    return out, notes, getattr(res, "build", 0) or 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("xbe")
    ap.add_argument("--table", default=TABLE)
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    out, notes, build = plan_xbe(a.xbe, a.table)
    print("XDK %d: %d override(s)" % (build, len(out)))
    for o in out.values():
        print("  0x%08X %s -> %s(%s)" % (o.va, o.name, o.handler,
                                         ", ".join("0x%08X" % x for x in o.args)))
    for n in notes:
        print("  not overridden: " + n)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"build": build,
                       "overrides": {"0x%08X" % o.va: {"name": o.name, "handler": o.handler,
                                                       "args": o.args} for o in out.values()},
                       "notes": notes}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
