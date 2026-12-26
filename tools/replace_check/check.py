"""The replacement rule's check (D11, 2026-12-21): every hand-written replacement of a lifted
guest function declares its effects class and has a test that runs it against the lifted original
from the same inputs (or says why it cannot, and names the integration test that stands for it).

  python -m tools.replace_check                 the toolkit's replacements (xdk/api_fast.toml,
                                                xdk/host_overrides.toml, src/ handlers)
  python -m tools.replace_check --game DIR      a game repo's own: DIR/replacements.toml against
                                                the overrides its recomp_lookup_manual returns

Exit 0 when every replacement passes the rule, 1 otherwise (each problem is printed).
"""
import argparse
import re
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

try:
    import tomllib
except ImportError:                       # Python < 3.11
    import tomli as tomllib               # type: ignore

ROOT = Path(__file__).resolve().parents[2]

# The effects classes (D11 write-up), as the tables spell them.
CLASSES = {
    "regs": "registers only",
    "private": "guest memory only the function owns",
    "shared": "guest memory other code reads",
    "external": "kernel, GPU, MMIO or synchronisation effects (modelled or integration-tested)",
    "fix": "a deliberate difference from the original (a documented fix, its own regression test)",
}
# Only these may skip the differential test: the others can always run twice from a snapshot.
MAY_SKIP = {"external", "fix"}

TABLES = [ROOT / "xdk" / "api_fast.toml", ROOT / "xdk" / "host_overrides.toml"]


def _load(path: Path, key: str) -> List[dict]:
    with open(path, "rb") as f:
        return tomllib.load(f).get(key, [])


def _code(path: Path) -> str:
    """A test file's text without its comments (and, for Python, its docstrings): a name or a
    harness call that appears only in a comment is not a test."""
    text = path.read_text(errors="replace")
    if path.suffix == ".py":
        text = re.sub(r'(?s)("""|\'\'\').*?\1', " ", text)
        return re.sub(r"#[^\n]*", " ", text)
    return _strip_comments(text)


def _is_check(text: str, py: bool) -> bool:
    """Does the test code use the replacement check: a Python test that imports tools.replace_check
    and runs a program, or C that includes rc.h and calls rc_run?"""
    if py:
        return bool(re.search(r"^\s*(from|import)\s+tools\.replace_check", text, re.M))
    return '#include "rc.h"' in text and "rc_run(" in text


def check_entry(e: dict, fn: str, base: Path, where: str) -> List[str]:
    """Problems with one replacement entry. fn: the replacement's C name (a handler or a game's
    function); base: the directory test paths are relative to."""
    out = []
    eff = e.get("effects")
    if eff not in CLASSES:
        out.append("%s: effects %r is not one of %s" % (where, eff, ", ".join(CLASSES)))
    t = e.get("test")
    if not t:
        out.append("%s: no test" % where)
        return out
    path = base / t
    if not path.is_file():
        out.append("%s: test %s does not exist" % (where, t))
        return out
    text = _code(path)
    if not re.search(r"\b%s\b" % re.escape(fn), text):
        out.append("%s: test %s does not name %s outside its comments" % (where, t, fn))
    diff = e.get("differential")
    if diff is None:
        if not _is_check(text, path.suffix == ".py"):
            out.append("%s: test %s does not run the replacement check (rc.h / tools.replace_check);"
                       " if it cannot, say why in differential = \"no: ...\"" % (where, t))
    else:
        if not (isinstance(diff, str) and diff.startswith("no:") and len(diff) > 10):
            out.append("%s: differential must be \"no: <why>\"" % where)
        if eff not in MAY_SKIP:
            out.append("%s: class %s can be run twice from a snapshot: it needs the differential test"
                       % (where, eff))
    return out


def _defined(name: str, src: Path) -> bool:
    """A definition (the parameter list followed by a body), not a declaration."""
    pat = re.compile(r"^\w[\w \*]*\b%s\s*\([^;{]*\)\s*\{" % re.escape(name), re.M)
    return any(pat.search(_strip_comments(p.read_text(errors="replace")))
               for p in src.rglob("*.c"))


def check_toolkit(root: Path = ROOT, tables: Optional[List[Path]] = None) -> Tuple[int, List[str]]:
    """(replacements, problems) for the toolkit's own."""
    problems, n = [], 0
    listed = set()
    for table in tables or [root / "xdk" / "api_fast.toml", root / "xdk" / "host_overrides.toml"]:
        for e in _load(table, "function"):
            n += 1
            h = e.get("handler", "?")
            listed.add(h)
            where = "%s %s (%s)" % (table.name, e.get("name", "?"), h)
            problems += check_entry(e, h, root, where)
            if not _defined(h, root / "src"):
                problems.append("%s: handler %s is not defined under src/" % (where, h))
    # A handler in the API fast path's files that no table lists is a replacement without a test.
    for p in sorted((root / "src").rglob("xbox_api_*.c")):
        for m in re.finditer(r"^int\s+(xbox_api_\w+)\s*\(", p.read_text(errors="replace"), re.M):
            if m.group(1) not in listed:
                n += 1
                problems.append("%s: %s is a handler no table lists (no effects, no test)"
                                % (p.relative_to(root), m.group(1)))
    return n, problems


# recomp_lookup_manual's overrides in a game's C: `if (xbox_va == 0x...) return fn;`,
# `case 0x...: return fn;`, and table rows `{ 0x..., fn }`.
_RET = re.compile(r"(?:==\s*|case\s+)(0x[0-9A-Fa-f]+)[uUlL]*\s*\)?\s*:?\s*\{?\s*return\s+"
                  r"(?:\(\s*recomp_func_t\s*\)\s*)?&?(\w+)\s*;")
_RET_REV = re.compile(r"\(\s*(0x[0-9A-Fa-f]+)[uUlL]*\s*==\s*\w+\s*\)\s*\{?\s*return\s+"
                      r"(?:\(\s*recomp_func_t\s*\)\s*)?&?(\w+)\s*;")
_TERN = re.compile(r"==\s*(0x[0-9A-Fa-f]+)[uUlL]*\s*\)?\s*\?\s*(?:\(\s*recomp_func_t\s*\)\s*)?&?(\w+)\s*:")
_ROW = re.compile(r"\{\s*(0x[0-9A-Fa-f]+)[uUlL]*\s*,\s*(?:\(\s*recomp_func_t\s*\)\s*)?&?(\w+)\s*\}")


def _strip_comments(text: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", " ", text, flags=re.S)


def manual_overrides(game: Path) -> Dict[int, str]:
    """va -> function for every override in the files that define recomp_lookup_manual."""
    out = {}
    for p in game.rglob("*.c"):
        if any(part in ("build", "antbox", ".git", "third_party") for part in p.relative_to(game).parts):
            continue
        text = _strip_comments(p.read_text(errors="replace"))
        if not re.search(r"recomp_func_t\s+recomp_lookup_manual\s*\(", text):
            continue
        for m in list(_RET.finditer(text)) + list(_RET_REV.finditer(text)) + list(_TERN.finditer(text)) + list(_ROW.finditer(text)):
            fn = m.group(2)
            if fn in ("NULL", "0"):
                continue
            out[int(m.group(1), 16)] = fn
    return out


def check_game(game: Path) -> Tuple[int, List[str]]:
    """(replacements, problems) for a game repo: replacements.toml's [[replacement]] entries
    (va, function, effects, test[, differential]) against its recomp_lookup_manual."""
    problems = []
    if not game.is_dir():
        return 0, ["%s is not a directory" % game]
    table = game / "replacements.toml"
    entries = _load(table, "replacement") if table.is_file() else []
    declared = {}
    for e in entries:
        fn = e.get("function", "?")
        va = e.get("va")
        where = "replacements.toml %s" % fn
        if not isinstance(va, int):
            problems.append("%s: va missing" % where)
        else:
            declared[va] = fn
        problems += check_entry(e, fn, game, where)
    found = manual_overrides(game)
    for va, fn in sorted(found.items()):
        if va not in declared:
            problems.append("recomp_lookup_manual: 0x%08X -> %s is not in replacements.toml"
                            " (no effects, no test)" % (va, fn))
        elif declared[va] != fn:
            problems.append("recomp_lookup_manual: 0x%08X -> %s, replacements.toml says %s"
                            % (va, fn, declared[va]))
    return len(set(found) | set(declared)), problems


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m tools.replace_check", description=__doc__.split("\n")[0])
    ap.add_argument("--game", type=Path, help="a game repo: check its own replacements")
    a = ap.parse_args(argv)
    if a.game:
        n, problems = check_game(a.game.resolve())
        what = "%s's replacements" % a.game.name
    else:
        n, problems = check_toolkit()
        what = "toolkit replacements"
    for p in problems:
        print("replace_check: " + p)
    print("replace_check: %d %s, %d problem(s)%s" % (n, what, len(problems),
                                                     "" if problems else ": every one has its test"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
