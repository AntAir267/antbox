"""
LTCG calling conventions of XDK library functions, read from
XbSymbolDatabase's symbol names, and checked against what AntBox's own
matcher measures in a title.

Usage:
    python -m tools.xdk.ltcg                 # every __LTCG_ variant in the database
    python -m tools.xdk.ltcg game.xbe [--json out.json]

With link-time code generation the compiler gives a library function the
convention it likes per title: arguments in registers, fewer stack bytes. The
database registers such a variant with SYM_FUN_LTCG, whose name says the
convention (OOVPA.h STACK and PARAM_TOKEN_*):

    D3DDevice_SetTransform_0__LTCG_eax1_edx2
      _0          the function pops 0 stack bytes (its ret's operand)
      eax1 edx2   argument 1 in eax, argument 2 in edx; the others are pushed

So the database, not a guess, says which library functions use a
non-standard convention in LTCG builds. This module reads that, and in a title
compares it with tools/xdk/match.py's "drift" (names found not by their bytes
whose ret size or entry registers differ from the table's reference; a
convention change).

Why it matters to AntBox: recompiled code keeps every guest register, so a
call between two recompiled functions is right whatever the convention. What
reads arguments itself does not: host overrides and API fast-path handlers
(xdk/host_overrides.toml, xdk/api_fast.toml) read a stdcall frame at g_esp.
Both refuse a function whose convention is known to differ
(Result.conventions, filled by both matchers).

The names are ODbL-1.0 data (third_party/XbSymbolDatabase/NOTICE.md): what
this prints is ODbL-1.0-derived; nothing derived is stored in the repository.
"""

import argparse
import json
import os
import re
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk.image import REGS  # noqa: E402

# PARAM_TOKEN_*: a part of a register still names it (dl is in edx)
_PART = {"al": "eax", "ah": "eax", "ax": "eax", "bl": "ebx", "bh": "ebx", "bx": "ebx",
         "cl": "ecx", "ch": "ecx", "cx": "ecx", "dl": "edx", "dh": "edx", "dx": "edx",
         "si": "esi", "di": "edi", "bp": "ebp"}
_NAME = re.compile(r"^(?P<base>.*?)(?:_(?P<stack>\d+))?__LTCG(?P<regs>(?:_[a-z]+\d+)*)$")


@dataclass
class Conv:
    """A convention from a symbol name: stack bytes popped (None: the name
    does not say) and register arguments (register, argument position)."""
    stack: Optional[int] = None
    args: List[Tuple[str, int]] = field(default_factory=list)

    def regs(self) -> List[str]:
        """The full registers that carry arguments (unk: unknown, left out)."""
        out = []
        for r, _i in self.args:
            r = _PART.get(r, r)
            if r in REGS and r not in out:
                out.append(r)
        return out

    def describe(self) -> str:
        a = " ".join("%s=arg%d" % (r, i) for r, i in self.args) or "no register argument"
        return a + ("" if self.stack is None else ", pops %d" % self.stack)


def parse(full: str) -> Optional[Conv]:
    """The convention a database name gives, None for a standard one."""
    m = _NAME.match(full)
    if not m:
        return None
    c = Conv(int(m.group("stack")) if m.group("stack") is not None else None)
    for tok in re.findall(r"_([a-z]+)(\d+)", m.group("regs")):
        c.args.append((tok[0], int(tok[1])))
    return c


def base_name(full: str) -> str:
    m = _NAME.match(full)
    return m.group("base") if m else full


def variants(tables=None) -> Dict[str, List[Tuple[str, List[int], Conv]]]:
    """Every __LTCG variant in the database: plain name -> [(full name,
    revisions, convention)], by table."""
    from tools.xdk import oovpa_read as R
    tables = tables if tables is not None else R.load()
    out: Dict[str, List[Tuple[str, List[int], Conv]]] = {}
    for tname, t in sorted(tables.items()):
        for s in t.symbols:
            c = parse(s.full)
            if c is None:
                continue
            out.setdefault(s.name, []).append((s.full, [v for v, _o in s.revisions], c))
    return out


def shape_agrees(c: Conv, regs: List[str], pops: List[int]) -> Tuple[bool, str]:
    """Does a measured shape (registers read before written, ret operands)
    fit the convention a name gives? Registers the name says are arguments
    must be read; the stack bytes must be the ret's."""
    want = set(c.regs())
    got = set(regs)
    why = []
    if not want <= got:
        why.append("does not read %s" % " ".join(sorted(want - got)))
    if got - want:
        why.append("also reads %s" % " ".join(sorted(got - want)))
    if c.stack is not None and pops and any(p != c.stack for p in pops):
        why.append("pops %s, the name says %d" % ("/".join(map(str, pops)), c.stack))
    return not why, "; ".join(why)


def check(res, known: Optional[Dict[str, List[Tuple[str, List[int], Conv]]]] = None) -> dict:
    """In one title's merged matcher result (tools.xdk.match.match_for_detector):
    each function with a known non-standard convention, where it came from,
    and whether the database's name and the measured shape agree. A shape
    measured where the OOVPAs found nothing is compared with the database's
    variants of that name (known: variants(); "fits")."""
    from tools.xdk.oovpa_match import plain
    if known is None:
        known = variants()
    by_plain = {plain(k): v for k, v in known.items()}
    rows = []
    for va, cv in sorted(res.conventions.items()):
        row = {"va": "0x%08X" % va, "name": cv.get("name", ""), "oovpa": cv.get("oovpa"),
               "measured": cv.get("measured")}
        oo, me = cv.get("oovpa"), cv.get("measured")
        if oo and me:
            ok, why = shape_agrees(parse(oo) or Conv(), me["regs"], me["pops"])
            row["agree"] = ok
            if why:
                row["why"] = why
        elif me:
            fits = [f for f, _r, c in by_plain.get(plain(row["name"]), [])
                    if shape_agrees(c, me["regs"], me["pops"])[0]]
            row["fits"] = fits
        rows.append(row)
    return {
        "functions": rows,
        "both": sum(1 for r in rows if "agree" in r),
        "agree": sum(1 for r in rows if r.get("agree")),
        "oovpa_only": sum(1 for r in rows if r["oovpa"] and not r["measured"]),
        "measured_only": sum(1 for r in rows if r["measured"] and not r["oovpa"]),
        "measured_fits": sum(1 for r in rows if r.get("fits")),
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.xdk.ltcg", description=__doc__.split("\n")[1])
    ap.add_argument("xbe", nargs="?")
    ap.add_argument("--json", default=None)
    a = ap.parse_args(argv)
    if not a.xbe:
        v = variants()
        n = sum(len(x) for x in v.values())
        print("%d LTCG variants of %d functions (names are ODbL-1.0-derived)" % (n, len(v)))
        for name, rows in sorted(v.items()):
            for full, revs, c in rows:
                print("  %-44s %-24s %s" % (name, ",".join(map(str, revs)), c.describe()))
        if a.json:
            with open(a.json, "w") as f:
                json.dump({k: [{"full": f_, "revisions": r, "stack": c.stack, "args": c.args}
                               for f_, r, c in rows] for k, rows in v.items()}, f, indent=1)
        return 0
    from tools.xdk.match import match_for_detector
    with open(a.xbe, "rb") as f:
        res = match_for_detector(f.read())
    c = check(res)
    print("%s: %d functions with a non-standard convention; database and measured shape "
          "both known for %d, agree on %d; database only %d, measured only %d (%d fit a "
          "database variant of the name)" % (
              os.path.basename(a.xbe), len(c["functions"]), c["both"], c["agree"],
              c["oovpa_only"], c["measured_only"], c["measured_fits"]))
    for r in c["functions"]:
        me = r["measured"]
        print("  %s %-40s %-46s %s%s" % (
            r["va"], r["name"], r["oovpa"] or "-",
            ("reads %s, pops %s" % (" ".join(me["regs"]) or "none", "/".join(map(str, me["pops"])) or "-"))
            if me else "-",
            ("  ok" if r["agree"] else "  DIFFERS: " + r.get("why", "")) if "agree" in r
            else ("  fits " + ", ".join(r["fits"])) if r.get("fits")
            else "  no database variant fits" if "fits" in r else ""))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(c, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
