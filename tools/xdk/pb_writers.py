"""
Who writes a title's push buffer: RECOMP_TRACE=pb_writers's report joined
with the XDK names of the title's functions (the API fast-path pilot,
ANTBOX.md "API fast-path pilot (TD2002)").

Usage:
    python -m tools.xdk.pb_writers REPORT.csv [REPORT.csv ...] --xbe game.xbe
           [--names match.json ...] [--top N] [--json out.json]

REPORT.csv is src/kernel/nv2a_pb_writers.c's: one row per (writer, kind,
class) with method headers and their parameter words. --names are
tools.xdk.match / tools.xdk.oovpa_match --json outputs for the same XBE (the
first that names an address wins); without any, the hk21x tables are matched
here. Each writer is put in one group:

  d3d       a named D3D8 function (the fast path's candidates)
  lib       another named library function (XGRAPHC, D3DX8, ...)
  d3d-sec   unnamed, in a D3D section (a D3D function the matchers missed)
  game      unnamed, elsewhere: title code with D3D inlined into it
  host      a store with no recompiled function on the host stack
  untracked a word no trapped store wrote (before tracking, or missed)

Kinds: fresh (written since the last read), reread (read again with no
write between, e.g. a ring word the trap missed), incall (inside a
push-buffer subroutine: a static buffer, not attributed to a writer).
"""

import argparse
import csv
import json
import os
import sys
from collections import defaultdict
from typing import Callable, Dict, Iterable, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

CLASSES = ["draw", "vconst", "shader", "xform", "rstate", "tstate", "tex",
           "vbuf", "surf", "sync"]
GROUPS = ["d3d", "lib", "d3d-sec", "game", "host", "untracked"]


def read_report(path: str) -> Tuple[dict, List[dict]]:
    """The header line's fields and the rows."""
    meta: Dict[str, str] = {}
    rows: List[dict] = []
    with open(path, newline="") as f:
        lines = [l for l in f if l.strip()]
    for l in lines:
        if l.startswith("# pb_writers"):
            for kv in l[2:].split()[1:]:
                k, _, v = kv.partition("=")
                meta[k] = v
    body = [l for l in lines if not l.startswith("#")]
    for r in csv.DictReader(body):
        r["headers"] = int(r["headers"])
        r["words"] = int(r["words"])
        rows.append(r)
    return meta, rows


def read_reports(paths: Iterable[str]) -> Tuple[dict, List[dict]]:
    """Several runs' reports (one per run of the program) as one: rows
    concatenated (summarize sums them), header numbers summed, flips listed."""
    meta: Dict[str, str] = {}
    rows: List[dict] = []
    runs = 0
    for p in paths:
        m, r = read_report(p)
        rows += r
        runs += 1
        for k, v in m.items():
            if k in ("faults", "helper", "host", "flip"):
                meta[k] = str(int(meta.get(k, "0")) + int(v))
            else:
                meta[k] = v
    meta["runs"] = str(runs)
    return meta, rows


def load_names(paths: Iterable[str]) -> Dict[int, Tuple[str, str]]:
    """{va: (name, lib)} from matcher --json outputs, first one wins."""
    out: Dict[int, Tuple[str, str]] = {}
    for p in paths:
        with open(p) as f:
            d = json.load(f)
        fns = d.get("functions", d)
        for k, v in fns.items():
            va = int(k, 16)
            if va in out:
                continue
            if isinstance(v, dict):
                out[va] = (v.get("name", "?"), v.get("lib", ""))
            else:
                out[va] = (str(v), "")
    return out


def group_of(writer: str, names: Dict[int, Tuple[str, str]],
             section_of: Callable[[int], Optional[str]]) -> Tuple[str, str]:
    """(group, label) of a report's writer column."""
    if writer in ("host", "untracked"):
        return writer, writer
    va = int(writer, 16)
    sec = section_of(va) or "?"
    if va in names:
        name, lib = names[va]
        lib = lib.upper()
        g = "d3d" if lib.startswith("D3D8") or (not lib and name.startswith(("D3D", "Direct3D", "CDevice"))) \
            else "lib"
        return g, name
    if sec.upper().startswith("D3D") and not sec.upper().startswith("D3DX"):
        return "d3d-sec", "sub_%08X [%s]" % (va, sec)
    return "game", "sub_%08X [%s]" % (va, sec)


def summarize(rows: List[dict], names: Dict[int, Tuple[str, str]],
              section_of: Callable[[int], Optional[str]]) -> dict:
    """Totals per class and group (fresh and reread together; incall apart),
    and per writer."""
    by = defaultdict(lambda: [0, 0])          # (class, group) -> [headers, words]
    incall = defaultdict(lambda: [0, 0])      # class -> ...
    reread = defaultdict(lambda: [0, 0])      # group -> ...
    writers = defaultdict(lambda: defaultdict(lambda: [0, 0]))
    labels: Dict[str, Tuple[str, str]] = {}
    for r in rows:
        cls = r["class"]
        if r["kind"] == "incall":
            incall[cls][0] += r["headers"]
            incall[cls][1] += r["words"]
            continue
        g, label = group_of(r["writer"], names, section_of)
        labels[r["writer"]] = (g, label)
        by[(cls, g)][0] += r["headers"]
        by[(cls, g)][1] += r["words"]
        if r["kind"] == "reread":
            reread[g][0] += r["headers"]
            reread[g][1] += r["words"]
        writers[r["writer"]][cls][0] += r["headers"]
        writers[r["writer"]][cls][1] += r["words"]
    classes = {}
    for cls in CLASSES + ["all"]:
        row = {}
        for g in GROUPS:
            if cls == "all":
                h = sum(by[(c, g)][0] for c in CLASSES)
                w = sum(by[(c, g)][1] for c in CLASSES)
            else:
                h, w = by[(cls, g)]
            row[g] = {"headers": h, "words": w}
        th = sum(v["headers"] for v in row.values())
        tw = sum(v["words"] for v in row.values())
        classes[cls] = {"total": {"headers": th, "words": tw}, "groups": row}
    wl = []
    for wr, per in writers.items():
        g, label = labels[wr]
        h = sum(v[0] for v in per.values())
        w = sum(v[1] for v in per.values())
        wl.append({"writer": wr, "group": g, "name": label, "headers": h, "words": w,
                   "classes": {c: {"headers": v[0], "words": v[1]} for c, v in per.items()}})
    wl.sort(key=lambda x: -x["words"])
    return {"classes": classes, "writers": wl,
            "incall": {c: {"headers": v[0], "words": v[1]} for c, v in incall.items()},
            "reread": {g: {"headers": v[0], "words": v[1]} for g, v in reread.items()}}


def pct(a: int, b: int) -> str:
    return "%5.1f%%" % (100.0 * a / b) if b else "    -"


def render(s: dict, meta: dict, top: int = 25) -> str:
    out = []
    if meta:
        out.append("report: " + " ".join("%s=%s" % kv for kv in meta.items()))
    out.append("Method words by class and writer group (headers in brackets); incall not included:")
    out.append("%-8s %12s  " % ("class", "words [hdrs]") + " ".join("%9s" % g for g in GROUPS))
    for cls in CLASSES + ["all"]:
        c = s["classes"][cls]
        tw, th = c["total"]["words"], c["total"]["headers"]
        if not tw and not th:
            continue
        out.append("%-8s %12s  " % (cls, "%d [%d]" % (tw, th))
                   + " ".join("%9s" % pct(c["groups"][g]["words"], tw) for g in GROUPS))
    if s["incall"]:
        out.append("in push-buffer subroutines (static buffers, not attributed): "
                   + ", ".join("%s %d words" % (c, v["words"]) for c, v in sorted(s["incall"].items())))
    if s["reread"]:
        out.append("re-read without a write seen: "
                   + ", ".join("%s %d words" % (g, v["words"]) for g, v in sorted(s["reread"].items())))
    out.append("Top writers by words:")
    for w in s["writers"][:top]:
        main = sorted(w["classes"].items(), key=lambda kv: -kv[1]["words"])[:3]
        out.append("  %-9s %-46s %9d words %8d hdrs  %s" % (
            w["group"], w["name"][:46], w["words"], w["headers"],
            ", ".join("%s %d" % (c, v["words"]) for c, v in main)))
    return "\n".join(out)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("report", nargs="+", help="one or more reports of the same program: summed")
    ap.add_argument("--xbe", required=True)
    ap.add_argument("--names", action="append", default=[])
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--json")
    a = ap.parse_args(argv)

    from tools.xdk.image import Image
    img = Image.from_xbe(a.xbe)
    if a.names:
        names = load_names(a.names)
    else:
        from tools.xdk.match import match_image
        res = match_image(img)
        names = {va: (m.name, m.lib) for va, m in res.matches.items() if m.kind == "function"}

    def section_of(va: int) -> Optional[str]:
        s = img.section_at(va)
        return s.name if s else None

    meta, rows = read_reports(a.report)
    s = summarize(rows, names, section_of)
    print(render(s, meta, a.top))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"meta": meta, **s}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
