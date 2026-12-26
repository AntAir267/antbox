"""
The API fast path's hooks for one XBE: which of its functions xdk/api_fast.toml
lets AntBox run natively, and with what (ANTBOX.md "API fast-path pilot
(TD2002)"; src/kernel/nv2a_pb_api.h).

Usage:
    python -m tools.xdk.api_fast game.xbe [--json out.json]

tools/recomp --api-fast calls plan() and emits, at the top of each hooked
function, `if (g_recomp_api_fast && <handler>(<data>...)) return;`.

A function is hooked when the table lists it for the XBE's D3D8 build, the
matcher names it at medium confidence or better, and every data symbol the
handler needs was found. Anything else is reported and left alone. The data
name "self" passes the function's own address (a handler that checks the
function's code and reads the addresses it needs from it).
"""

import argparse
import json
import os
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

try:
    import tomllib
except ImportError:                      # Python < 3.11
    import tomli as tomllib              # type: ignore

TABLE = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "xdk", "api_fast.toml"))


@dataclass
class Hook:
    va: int
    name: str
    handler: str
    args: List[int] = field(default_factory=list)
    arg_names: List[str] = field(default_factory=list)

    def c_line(self) -> str:
        args = ", ".join("0x%08Xu" % a for a in self.args)
        return "    if (g_recomp_api_fast && %s(%s)) return; /* api-fast: %s */" % (
            self.handler, args, self.name)

    def c_decl(self) -> str:
        params = ", ".join("uint32_t" for _ in self.args) or "void"
        return "extern volatile int g_recomp_api_fast; int %s(%s);" % (self.handler, params)


def load_table(path: str = TABLE) -> List[dict]:
    with open(path, "rb") as f:
        return tomllib.load(f).get("function", [])


def plan(build: int, functions: Dict[int, Tuple[str, float]], data: Dict[str, int],
         table: List[dict], conventions: Optional[Dict[int, dict]] = None
         ) -> Tuple[Dict[int, Hook], List[str]]:
    """Hooks by function address, and a line per entry not hooked.
    functions: va -> (name, confidence 0..1); data: name -> va;
    conventions: the matcher's Result.conventions. A handler reads the
    stdcall frame, so a function whose convention moved is not hooked."""
    from tools.xdk.host_overrides import describe_convention
    conventions = conventions or {}
    by_name: Dict[str, List[Tuple[int, float]]] = {}
    for va, (name, conf) in functions.items():
        by_name.setdefault(name, []).append((va, conf))
    hooks: Dict[int, Hook] = {}
    notes: List[str] = []
    for e in table:
        name = e["name"]
        if build not in e.get("builds", []):
            notes.append("%s: not checked on XDK %d" % (name, build))
            continue
        found = [(va, c) for va, c in by_name.get(name, []) if c >= 0.8]
        if len(found) != 1:
            notes.append("%s: %s" % (name, "not found" if not found else "found %d times" % len(found)))
            continue
        missing = [d for d in e.get("data", []) if d != "self" and d not in data]
        if missing:
            notes.append("%s: data not found: %s" % (name, ", ".join(missing)))
            continue
        va = found[0][0]
        if conventions.get(va):
            notes.append("%s at 0x%08X: %s" % (name, va, describe_convention(conventions[va])))
            continue
        hooks[va] = Hook(va, name, e["handler"],
                         [va if d == "self" else data[d] for d in e.get("data", [])],
                         list(e.get("data", [])))
    return hooks, notes


def plan_xbe(xbe_path: str, table_path: str = TABLE) -> Tuple[Dict[int, Hook], List[str], int]:
    """Matches the XBE (tools.xdk.match, its build's tables) and plans."""
    from tools.xdk.image import Image
    from tools.xdk.match import match_image
    img = Image.from_xbe(xbe_path)
    res = match_image(img)
    if res is None or not getattr(res, "build", None):
        return {}, ["no XDK tables for this XBE"], 0
    fns = {va: (m.name, m.confidence) for va, m in res.matches.items() if m.kind == "function"}
    hooks, notes = plan(res.build, fns, dict(res.data), load_table(table_path),
                        getattr(res, "conventions", None))
    return hooks, notes, res.build


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("xbe")
    ap.add_argument("--table", default=TABLE)
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    hooks, notes, build = plan_xbe(a.xbe, a.table)
    print("XDK %d: %d hook(s)" % (build, len(hooks)))
    for h in hooks.values():
        print("  0x%08X %s -> %s(%s)" % (h.va, h.name, h.handler,
                                         ", ".join("%s=0x%08X" % kv for kv in zip(h.arg_names, h.args))))
    for n in notes:
        print("  not hooked: " + n)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"build": build, "hooks": {"0x%08X" % h.va: {"name": h.name, "handler": h.handler,
                                                                   "args": h.args} for h in hooks.values()},
                       "notes": notes}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
