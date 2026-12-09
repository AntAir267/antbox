"""
The C runtime in the XDK tables: which signed names are LIBC/LIBCMT, which
library a title links them from, and which build's tables sign which.

    python -m tools.xdk.crt [--xdk DIR] [--json out.json]

The CRT is linked into every title's .text with XAPI, so the tables sign its
functions under sec = ".text" like XAPI's own. xdk/crt_names.toml lists the
names that are the CRT's; with it the matcher (match.py) gives those matches
the title's C runtime library (LIBCMT or LIBC from its library list) rather
than XAPILIB, and tools/func_id seeds them as crt ahead of its fixed byte
patterns (tools/func_id/config.py CRT_SIGNATURES), which stay the fallback
for titles of builds without CRT signatures.

The report: per table, how many CRT names it signs, whether the table was
checked on its build (SOURCES.toml verified: signed from a title of the
build, or checked against the build's libraries), and the CRT names
signed somewhere else that this build's tables lack.
"""

import argparse
import json
import os
import sys
from typing import Dict, List, Optional

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk import tables as T  # noqa: E402

CRT_NAMES_FILE = "crt_names.toml"

# The title's C runtime library, first present wins (the XBE library list).
CRT_LIBS = ("LIBCMT", "LIBC", "LIBCMTD", "LIBCD")

_cache: Dict[str, frozenset] = {}


def crt_names(xdk_dir: str = T.XDK_DIR) -> frozenset:
    """The names xdk/crt_names.toml lists (empty when the file is absent)."""
    if xdk_dir not in _cache:
        p = os.path.join(xdk_dir, CRT_NAMES_FILE)
        _cache[xdk_dir] = frozenset(T._load_toml(p).get("names", [])) if os.path.exists(p) else frozenset()
    return _cache[xdk_dir]


def is_crt(name: str, xdk_dir: str = T.XDK_DIR) -> bool:
    return name in crt_names(xdk_dir)


def crt_lib(library_names: List[str]) -> str:
    """The C runtime library of a title with these libraries; LIBC when it
    lists none (an XBE need not list LIBC)."""
    have = {n.upper() for n in library_names}
    for n in CRT_LIBS:
        if n in have:
            return n
    return "LIBC"


def coverage(xdk_dir: str = T.XDK_DIR) -> dict:
    """{"names": n, "tables": [{build, file, verified, signed: [...]}],
    "builds": {build: {"signed", "verified_signed", "missing"}}}."""
    names = crt_names(xdk_dir)
    rows = []
    for b in T.available_builds(xdk_dir):
        for src in T.tables_for(b, xdk_dir):
            sf = T.load_sigs(os.path.join(xdk_dir, src.file))
            signed = sorted(k for k, s in sf.symbols.items() if k in names and s.len)
            rows.append({"build": b, "file": src.file, "verified": src.verified, "signed": signed})
    everywhere = sorted({n for r in rows for n in r["signed"]})
    builds = {}
    for r in rows:
        e = builds.setdefault(r["build"], {"signed": set(), "verified_signed": set()})
        e["signed"] |= set(r["signed"])
        if r["verified"]:
            e["verified_signed"] |= set(r["signed"])
    out = {}
    for b, e in sorted(builds.items()):
        out[b] = {"signed": sorted(e["signed"]), "verified_signed": sorted(e["verified_signed"]),
                  "missing": [n for n in everywhere if n not in e["signed"]]}
    return {"names": len(names), "signed_anywhere": everywhere, "tables": rows, "builds": out}


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(prog="tools.xdk.crt", description=__doc__.split("\n")[1])
    ap.add_argument("--xdk", default=T.XDK_DIR, help="table directory (default: xdk/)")
    ap.add_argument("--json", default=None, help="write the report here")
    ap.add_argument("-v", "--verbose", action="store_true", help="list the names")
    a = ap.parse_args(argv)
    c = coverage(a.xdk)
    print("%d CRT names (xdk/%s); %d signed by some table" % (
        c["names"], CRT_NAMES_FILE, len(c["signed_anywhere"])))
    for r in c["tables"]:
        print("  %-36s %4d CRT signatures%s" % (
            r["file"], len(r["signed"]), "" if r["verified"] else "  (not checked on its build: see its SOURCES note)"))
        if a.verbose and r["signed"]:
            print("      " + " ".join(r["signed"]))
    print("Per build: CRT signatures from a table checked on the build / any table / missing (signed for another build)")
    for b, e in c["builds"].items():
        print("  %5d  %4d / %4d / %4d" % (b, len(e["verified_signed"]), len(e["signed"]), len(e["missing"])))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(c, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
