"""
RenderWare catalogue commands (tools/rw; the catalogue is rw/ at the repo root).

  python -m tools.rw scan game.xbe [--json rw.json] [--tsv rw_names.tsv] [--constants]
      What RW the title links (version, debug or release) and the RW
      functions the catalogue's tables name, with the confidence of each
      (tools/rw/catalogue.py). For a debug-RW title the names from its own
      strings (debugnames) are added. --tsv writes address/name/evidence
      rows, the ports' known_names.tsv format; --json is tools.xdk.match's
      shape, which func_id --rw-names reads.

  python -m tools.rw version game.xbe...
      Only the version check (fast: no sweep).

  python -m tools.rw debugnames game.xbe [--tsv out.tsv] [--json out.json]
      Name a debug-RW title's functions from RW's own name strings.

  python -m tools.rw sign game.xbe names --out rw/<dir>/signatures.toml
      Sign a table from a title whose RW functions are named: names is a
      {"0xVA": "name"} JSON, a tools.rw scan / tools.xdk.match --json, or a
      known_names.tsv (address, name, ...). Then list the table in
      rw/catalogue.toml and run confirm.

  python -m tools.rw confirm rw/<dir>/signatures.toml other.xbe...
      Match one table against other titles and write <dir>/confirmed.toml:
      each name found once by its bytes, with those titles' RW versions.
"""

import argparse
import json
import os
import sys

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.rw import catalogue as C  # noqa: E402
from tools.rw import debugnames as D  # noqa: E402
from tools.rw import version as V  # noqa: E402


def _image(path):
    from tools.xdk.image import Image
    return Image.from_xbe(path)


def version_line(rw) -> str:
    if not rw:
        return "no RenderWare"
    t = "RenderWare %s (%s libraries) [%s]" % (rw["version"] or "?", "debug" if rw["debug"] else "release",
                                               rw["status"])
    if rw["id_tags"]:
        t += "; $Id tags %s%s" % (" ".join("RW%s x%d" % kv for kv in rw["id_tags"].items()),
                                  "" if rw["id_agrees"] else " (disagree)")
    return t


def cmd_version(a) -> int:
    from tools.xbe_parser.xbe_parser import XBEParser
    for p in a.xbe:
        rw = V.detect_xbe(XBEParser(p).parse())
        print("%s: %s" % (os.path.basename(p), version_line(rw)))
        if rw and a.verbose:
            print("  candidates %s" % json.dumps(rw["candidates"]))
    return 0


def _write_tsv(path, rows):
    with open(path, "w", encoding="utf-8") as f:
        f.write("address\tname\tevidence\n")
        for va, name, ev in rows:
            f.write("%x\t%s\t%s\n" % (va, name, ev))


def cmd_scan(a) -> int:
    img = _image(a.xbe)
    rw = V.detect_image(img)
    print("%s: %s" % (os.path.basename(a.xbe), version_line(rw)))
    if not rw:
        if a.json:
            with open(a.json, "w") as f:
                json.dump({"renderware": None, "functions": {}}, f, indent=1)
        return 0
    img.sweep()
    out = C.scan(img, rw, a.rw_dir, a.constants)
    print("  named %d functions; by table %s; by confidence %s; %d ambiguous" % (
        len(out["functions"]), out["by_table"], out["by_confidence"], len(out["ambiguous"])))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(out, f, indent=1)
    if a.tsv:
        _write_tsv(a.tsv, [(int(k, 16), v["name"], "%s: RenderWare %s, %s (%s, %s)" % (
            "verified" if v["confidence"] == "high" else "guess", rw["version"], v["method"],
            v["source"], v["confidence"])) for k, v in out["functions"].items()])
    return 0


def cmd_debugnames(a) -> int:
    img = _image(a.xbe)
    placed, why = D.place(img)
    print("%s: %d RW functions named from their own name strings; skipped %s" % (
        os.path.basename(a.xbe), len(placed), why))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"0x%08X" % va: n for va, n in sorted(placed.items())}, f, indent=1)
    if a.tsv:
        _write_tsv(a.tsv, [(va, n, "verified: RW debug library; the function pushes its own name "
                                   "string (tools/rw/debugnames.py)") for va, n in sorted(placed.items())])
    return 0


def load_names(path):
    """{name: va} from a JSON ({va: name} or a matcher's --json) or a known_names.tsv."""
    if path.endswith(".tsv"):
        r = {}
        with open(path, encoding="utf-8") as f:
            for line in f:
                p = line.rstrip("\n").split("\t")
                if len(p) < 2 or p[0] == "address" or line.startswith("#"):
                    continue
                r[p[1]] = int(p[0], 16)
        return r
    from tools.xdk.sign import load_names as xl
    return xl(path, "high")[0]


def cmd_sign(a) -> int:
    from tools.xdk import sign as S
    from tools.xdk import tables as T
    img = _image(a.xbe)
    rw = V.detect_image(img)
    img.sweep()
    names = load_names(a.names)
    t = S.Title(img, names, {}, {}, label="title")
    sf, _ = S.sign([t])
    # no title or file name in the table: where it came from is the catalogue entry's business
    pre = ("# AntBox: RenderWare %s %s-library functions, signed by tools/rw (sign) from a title whose RW\n"
           "# functions were named%s. Names, masked hashes and lengths only. rw/catalogue.toml lists it.\n" % (
               rw["version"] if rw else "?", "debug" if rw and rw["debug"] else "release",
               " (" + a.note + ")" if a.note else ""))
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "w") as f:
        f.write(T.sig_file_text(sf, pre))
    n = sum(1 for k in sf.names if sf.symbols.get(k, T.Sig()).len)
    print("%s: %d of %d functions signed; %s" % (a.out, n, len(sf.names), version_line(rw)))
    for w in t.warnings[:20]:
        print("  " + w)
    return 0


def cmd_confirm(a) -> int:
    rel = os.path.relpath(os.path.abspath(a.table), a.rw_dir)
    _versions, tables = C.load(a.rw_dir)
    tb = next((t for t in tables if t.file == rel), None)
    confirmed = dict(tb.confirmed) if tb else {}
    checked = []
    for p in a.xbe:
        img = _image(p)
        rw = V.detect_image(img)
        if not rw or not rw["version"]:
            print("%s: no RenderWare version; skipped" % os.path.basename(p))
            continue
        img.sweep()
        found = C.found_once(img, rel, a.rw_dir)
        ver = rw["version"]
        for k in found:
            confirmed.setdefault(k, [])
            if ver not in confirmed[k]:
                confirmed[k].append(ver)
        line = "RenderWare %s %s title %08X: %d names found once" % (
            ver, "debug" if rw["debug"] else "release", img.title_id, len(found))
        checked.append(line)
        print("%s: %s" % (os.path.basename(p), line))
    out = os.path.join(os.path.dirname(os.path.abspath(a.table)), "confirmed.toml")
    with open(out, "w") as f:
        f.write(C.confirmed_text(confirmed, checked))
    print("%s: %d names confirmed" % (out, len(confirmed)))
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.rw", description="RenderWare catalogue")
    ap.add_argument("--rw-dir", default=C.RW_DIR, help="catalogue directory (default: rw/)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("scan")
    p.add_argument("xbe")
    p.add_argument("--json")
    p.add_argument("--tsv")
    p.add_argument("--constants", action="store_true", help="also match by constants (low confidence)")
    p = sub.add_parser("version")
    p.add_argument("xbe", nargs="+")
    p.add_argument("-v", "--verbose", action="store_true")
    p = sub.add_parser("debugnames")
    p.add_argument("xbe")
    p.add_argument("--json")
    p.add_argument("--tsv")
    p = sub.add_parser("sign")
    p.add_argument("xbe")
    p.add_argument("names")
    p.add_argument("--out", required=True)
    p.add_argument("--note", default="", help="one line on where the names came from (no title or path)")
    p = sub.add_parser("confirm")
    p.add_argument("table")
    p.add_argument("xbe", nargs="+")
    a = ap.parse_args(argv)
    return {"scan": cmd_scan, "version": cmd_version, "debugnames": cmd_debugnames,
            "sign": cmd_sign, "confirm": cmd_confirm}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
