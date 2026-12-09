"""
The RenderWare catalogue: per-version signature tables of RW's library
functions (rw/<dir>/signatures.toml, the XDK tables' format), what each was
signed from, and the rule that says how far a match is trusted.

RenderWare is not an XDK library: it is linked into .text beside the game,
its version is the title's choice (3.2 to 3.7 on the titles at hand), and a
title links either the debug or the release libraries. So a table is kept
per RW version and library kind, the title's own version and kind are read
first (tools/rw/version.py), and every table is matched, the title's own
version first.

Confidence (the score; high >= 0.92, medium >= 0.8, as tools/xdk/match.py
draws them; func_id seeds only from high unless told otherwise):

  0.92 high    a unique whole-body byte match (masked bytes and callees) from
               a table of the title's version and library kind, for a name the
               table's confirmed.toml lists: it was also found once and only
               once in another title. Or a name confirmed in a title of this
               very version, whatever table found it.
  0.85 medium  a unique byte match from a table of the title's version and
               library kind, not yet seen in a second title; or a name
               confirmed in a title of another version (it is stable across
               versions, but this version was not checked).
  0.70 low     a byte match from another version or library kind, never
               confirmed: a lead to check.
  -0.05        when the name was picked among identical functions by link
               order (count/nth).
  0.50 low     a match by constants only.

A debug-RW title is also named from its own strings (debugnames.py): such a
name is high, and so is a table match it agrees with; where they disagree
neither names the address.

Debug and release: a debug RW library is unoptimised and pushes trace names,
so its bytes match nothing in a release title, and the other way round. [verified:
the 3.5.0.0 debug table (980 functions) finds no release-title function: 0
byte matches in 3.2.0.0, 3.4.0.5, 3.6.0.3 and 3.7.0.2 titles.] Debug titles
are named from their own strings instead (tools/rw/debugnames.py), which works
for any RW version.

Which names survive versions: only what a confirm run shows (confirmed.toml
lists, per name, the versions of the titles it was found in). Until a release
table exists there is nothing to show; see ANTBOX.md for what is pending.
"""

import os
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

from tools.xdk import tables as T
from tools.xdk import match as M

RW_DIR = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "rw"))
CATALOGUE = "catalogue.toml"
LIB = "RenderWare"

CONF_CONFIRMED = 0.92
CONF_SAME = 0.85
CONF_STABLE = 0.85
CONF_OTHER = 0.70
CONF_CONSTANTS = 0.50
NTH_PENALTY = 0.05


@dataclass
class Table:
    file: str
    version: str
    library: str              # "debug" or "release"
    signed: str = "game"
    verified: bool = False
    note: str = ""
    confirmed: Dict[str, List[str]] = field(default_factory=dict)   # name -> versions seen in


@dataclass
class Version:
    version: str
    value: int
    id_tag: str = ""
    library: str = "release"
    checked: str = ""


def load(rw_dir: str = RW_DIR) -> Tuple[List[Version], List[Table]]:
    path = os.path.join(rw_dir, CATALOGUE)
    if not os.path.exists(path):
        return [], []
    t = T._load_toml(path)
    versions = [Version(e["version"], int(e["value"]), e.get("id_tag", ""),
                        e.get("library", "release"), e.get("checked", ""))
                for e in t.get("version", [])]
    tables = []
    for e in t.get("table", []):
        if e.get("library") not in ("debug", "release"):
            raise ValueError("%s: table %s: library must be debug or release" % (CATALOGUE, e.get("file")))
        tb = Table(e["file"], e["version"], e["library"], e.get("signed", "game"),
                   bool(e.get("verified", False)), e.get("note", ""))
        conf = os.path.join(rw_dir, os.path.dirname(e["file"]), "confirmed.toml")
        if os.path.exists(conf):
            tb.confirmed = {k: list(v) for k, v in T._load_toml(conf).get("confirmed", {}).items()}
        tables.append(tb)
    return versions, tables


def score(table: Table, name: str, method: str, version: Optional[str], library: str) -> float:
    """The confidence policy above, for one match."""
    if method == "constants":
        return CONF_CONSTANTS
    same = table.version == version and table.library == library
    seen = table.confirmed.get(name, [])
    if (same and seen) or (version and version in seen):
        c = CONF_CONFIRMED
    elif same:
        c = CONF_SAME
    elif seen:
        c = CONF_STABLE
    else:
        c = CONF_OTHER
    if method == "bytes_nth":
        c -= NTH_PENALTY
    return c


def order(tables: List[Table], version: Optional[str], library: str) -> List[Table]:
    """The title's own version and kind first, then the same kind, then the rest."""
    return sorted(tables, key=lambda t: (t.version != version or t.library != library,
                                         t.library != library, t.version))


def scan(img, rw: Optional[dict] = None, rw_dir: str = RW_DIR, constants: bool = False,
         debug_names: bool = True) -> dict:
    """Match every catalogue table against a swept tools.xdk.image.Image.

    {"renderware": rw, "functions": {"0xVA": {name, lib, build, method,
     confidence, score, kind, len, source}}, "by_table": {file: n},
     "ambiguous": [...]} -- the shape of tools.xdk.match --json, so func_id
    (--rw-names) and tools.xdk.sign read it as they read the XDK matcher's."""
    from .version import detect_image
    if rw is None:
        rw = detect_image(img)
    version = rw.get("version") if rw else None
    library = "debug" if rw and rw.get("debug") else "release"
    _versions, tables = load(rw_dir)
    if not img.code:
        img.sweep()
    taken: Dict[str, Tuple[int, M.Match]] = {}
    contested = set()
    ambiguous: List[str] = []
    by_table: Dict[str, int] = {}
    for tb in order(tables, version, library):
        sf = T.load_sigs(os.path.join(rw_dir, tb.file))
        res = M.Result(0, [tb.file])
        symbols, method, sigs = M.scan_table(img, sf, res)
        ambiguous += ["%s: %s" % (tb.file, a) for a in res.ambiguous]
        n = 0
        for k, va in sorted(symbols.items()):
            m = method.get(k, "bytes")
            if not va or k in contested or k not in sf.symbols or m == "xtlid":
                continue
            if m == "constants" and not constants:
                continue
            s = sigs.get(k) or sf.symbols[k]
            mt = M.Match(va, k, LIB, 0, m, score(tb, k, m, version, library), "function",
                         s.len, tb.file)
            if k in taken:
                if taken[k][0] != va:
                    ambiguous.append("tables disagree on %s: 0x%X (%s) vs 0x%X (%s); named by neither"
                                     % (k, taken[k][0], taken[k][1].source, va, tb.file))
                    contested.add(k)
                    del taken[k]
                continue
            taken[k] = (va, mt)
            n += 1
        by_table[tb.file] = n
    funcs: Dict[int, M.Match] = {}
    by_va: Dict[int, List[M.Match]] = {}
    for va, mt in taken.values():
        by_va.setdefault(va, []).append(mt)
    for va, ms in sorted(by_va.items()):
        best = max(ms, key=lambda m: m.confidence)
        if len(ms) > 1 and sum(1 for m in ms if m.confidence == best.confidence) > 1:
            ambiguous.append("0x%X named %s; named by neither" % (va, " ".join(sorted(m.name for m in ms))))
            continue
        funcs[va] = best
    out_f = {}
    for va, m in sorted(funcs.items()):
        d = m.to_dict()
        d["build"] = next((t.version for t in tables if t.file == m.source), "")
        out_f["0x%08X" % va] = d
    if debug_names and rw and rw.get("debug"):
        # a debug-RW title names itself (debugnames.py): high on its own; a
        # table match it agrees with is two checks, high too; one it
        # contradicts is reported and named by neither
        from .debugnames import place
        placed, _why = place(img)
        n = 0
        for va, name in sorted(placed.items()):
            k = "0x%08X" % va
            cur = out_f.get(k)
            if cur is None:
                out_f[k] = {"name": name, "lib": LIB, "build": version, "method": "debug_name",
                            "confidence": "high", "score": CONF_CONFIRMED, "kind": "function",
                            "len": 0, "source": "tools/rw/debugnames.py"}
                n += 1
            elif cur["name"] == name:
                cur.update(method=cur["method"] + "+debug_name", confidence="high",
                           score=max(cur["score"], CONF_CONFIRMED))
            else:
                ambiguous.append("0x%X: %s by %s, %s by its debug name; named by neither"
                                 % (va, cur["name"], cur["source"], name))
                del out_f[k]
        by_table["debug names"] = n
    return {"renderware": rw, "functions": out_f, "by_table": by_table, "ambiguous": ambiguous,
            "by_confidence": _count(out_f)}


def _count(funcs: dict) -> Dict[str, int]:
    r: Dict[str, int] = {}
    for f in funcs.values():
        r[f["confidence"]] = r.get(f["confidence"], 0) + 1
    return r


def found_once(img, table_file: str, rw_dir: str = RW_DIR) -> Dict[str, int]:
    """Names one table finds by bytes, once each, in a swept image (for confirm)."""
    sf = T.load_sigs(os.path.join(rw_dir, table_file))
    res = M.Result(0, [table_file])
    found, _sigs = M.find_by_bytes(img, sf, res.report, res.ambiguous)
    return {k: va for k, va in found.items() if k in sf.symbols and sf.symbols[k].count == 1}


def confirmed_text(confirmed: Dict[str, List[str]], checked: List[str]) -> str:
    s = ("# Names of this table found once, and only once, by their bytes in another title, with the RW\n"
         "# versions of those titles (python -m tools.rw confirm). tools/rw/catalogue.py raises them to high.\n")
    for c in checked:
        s += "# checked: %s\n" % c
    s += "\n[confirmed]\n"
    for k in sorted(confirmed):
        s += '%s = [%s]\n' % (k, ", ".join('"%s"' % v for v in sorted(set(confirmed[k]))))
    return s
