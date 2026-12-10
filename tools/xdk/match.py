"""
Name XDK library functions in an XBE from per-build signature tables.

Usage:
    python -m tools.xdk.match game.xbe [--build N] [--json out.json]
                                       [--known names.json] [--xdk DIR]

The tables (xdk/<build>/signatures.toml) and the matching rules are hk21x's
(hk21x/XboxXBERecomp tools/symbols/main.cpp, commit db977b4, MIT,
(c) 2026 TGP482; see xdk/NOTICE), reimplemented here, in order:

  1. bytes: masked hash of the function's first len bytes (image addresses and
     rel32 targets masked), then the hashes of its rel32 callees in order; for
     lookalikes ("deep") the callees' callees too. count/nth picks one of
     identical functions by link order. One address claimed by two names keeps
     the one whose callees' callees match.
  2. .XTLID veto: a byte match the image's own .XTLID lists under another
     export id is that export's body, not this one (maxscipio a9800b5, now in
     hk21x: IDirectSoundBuffer_PlayEx and _StopEx are one thunk to different
     callees).
  3. .XTLID: a name the bytes did not find, at the address .XTLID gives its id.
  4. constants: a name still missing, at the unclaimed function start whose
     sorted constants share >= 3 values, score >= 0.6 and lead every rival by
     0.2 both ways. Without LTCG a start that pops other bytes or reads other
     registers than the reference is refused.
  5. drift: names found not by their bytes whose ret size or entry registers
     differ from the reference are reported (an LTCG convention change).

A name a table's SOURCES.toml entry lists under unverified (found wrong or not
unique when the table was checked) is matched at that lower confidence too.

Extra tables of the same build (SOURCES.toml, after the primary) are matched
by bytes too. A name they find where the primary found nothing is taken at
lower confidence; one they place elsewhere than the primary is reported and
named by neither.

Output: {va: {name, lib, build, method, confidence}} and an ambiguity report.
"""

import argparse
import json
import os
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk.image import Image, REGS  # noqa: E402
from tools.xdk import tables as T  # noqa: E402
from tools.xdk import crt  # noqa: E402

# a match by constants needs this many in common, this score, and this lead
# over every rival (main.cpp kMinConstants, kAccept, kLead)
K_MIN_CONSTANTS = 3
K_ACCEPT = 0.6
K_LEAD = 0.2
K_SLOT = 4

# confidence by method; functions.py uses these as candidate confidences
CONF_BYTES = 0.97       # unique byte match, primary table checked on a title
CONF_BYTES_NTH = 0.92   # one of identical functions, picked by link order
CONF_XTLID = 0.95       # the image's own export table says so
CONF_UNVERIFIED = 0.85  # byte match from a proxy table or an extra table
CONF_CONSTANTS = 0.6


def conf_label(c: float) -> str:
    return "high" if c >= 0.92 else "medium" if c >= 0.8 else "low"


# library section -> library name in the XBE's library list, first present wins
_SECTION_LIBS = {
    "D3D": ("D3D8", "D3D8LTCG"), "D3DX": ("D3DX8",), "XGRPH": ("XGRAPHC", "XGRAPHCL"),
    "DSOUND": ("DSOUND",), "XPP": ("XAPILIB",), ".text": ("XAPILIB", "LIBCMT", "LIBC"),
    "XACTENG": ("XACTENG", "XACTENLT"), "XNET": ("XNETS", "XNET"),
    "XONLINE": ("XONLINES", "XONLINE"), "WMADEC": ("WMADEC",), "XMV": ("XMV",),
    "WMVDEC": ("WMVDEC",),
}


@dataclass
class Match:
    va: int
    name: str
    lib: str
    build: int
    method: str
    confidence: float
    kind: str = "function"   # or "anchor"
    len: int = 0
    source: str = ""

    def to_dict(self) -> dict:
        return {"name": self.name, "lib": self.lib, "build": self.build,
                "method": self.method, "confidence": conf_label(self.confidence),
                "score": self.confidence, "kind": self.kind, "len": self.len,
                "source": self.source}


@dataclass
class Result:
    build: int
    tables: List[str]
    matches: Dict[int, Match] = field(default_factory=dict)
    data: Dict[str, int] = field(default_factory=dict)
    ambiguous: List[str] = field(default_factory=list)
    report: List[str] = field(default_factory=list)
    drift: List[str] = field(default_factory=list)
    missing: List[str] = field(default_factory=list)
    # va -> a non-standard calling convention known there (tools/xdk/ltcg.py):
    # "measured": the drift below, {regs, pops, ref_regs, ref_pops};
    # "oovpa": the XbSymbolDatabase __LTCG name the OOVPA matcher found there
    conventions: Dict[int, dict] = field(default_factory=dict)

    def by_method(self) -> Dict[str, int]:
        r: Dict[str, int] = {}
        for m in self.matches.values():
            if m.kind == "function":
                r[m.method] = r.get(m.method, 0) + 1
        return r

    def to_dict(self) -> dict:
        return {
            "build": self.build, "tables": self.tables,
            "functions": {"0x%08X" % va: m.to_dict() for va, m in sorted(self.matches.items())},
            "data": {k: "0x%08X" % v for k, v in sorted(self.data.items()) if v},
            "ambiguous": self.ambiguous, "report": self.report, "drift": self.drift,
            "missing": self.missing, "by_method": self.by_method(),
            "conventions": {"0x%08X" % va: c for va, c in sorted(self.conventions.items())},
        }


# -- the hk21x pipeline ---------------------------------------------------------

def similar(a: List[int], b: List[int]) -> float:
    """Share of the constants two functions have in common, repeats counted."""
    i = j = both = 0
    while i < len(a) and j < len(b):
        if a[i] < b[j]:
            i += 1
        elif b[j] < a[i]:
            j += 1
        else:
            both += 1
            i += 1
            j += 1
    return 0.0 if both < K_MIN_CONSTANTS else both / (len(a) + len(b) - both)


def calls_match(img: Image, va: int, s: T.Sig, deep: bool) -> bool:
    out = img.external_targets(va, s.len)
    if len(out) != len(s.calls):
        return False
    for t, c in zip(out, s.calls):
        if not c.len:
            continue
        if img.hash(t, c.len) != c.hash:
            return False
        if deep and not c.leaf and not calls_match(img, t, c, False):
            return False
    return True


def find(img: Image, sigs: List[T.Sig], refine: bool = True) -> List[List[int]]:
    """Every sweep start whose masked bytes and callees match, per signature."""
    by_sec: Dict[str, Dict[int, Dict[int, List[int]]]] = {}
    for i, s in enumerate(sigs):
        if s.len:
            by_sec.setdefault(s.sec, {}).setdefault(s.len, {}).setdefault(s.hash, []).append(i)
    r: List[List[int]] = [[] for _ in sigs]
    for c in img.code:
        groups = [g for g in (by_sec.get(c.name), by_sec.get("")) if g]
        for g in groups:
            for n in sorted(g):
                idx = g[n]
                for o, h in img.find_hashes(c, n, idx):
                    va = c.va + o
                    for i in idx[h]:
                        if calls_match(img, va, sigs[i], False):
                            r[i].append(va)
    for hits in r:
        hits.sort()
    if refine:
        for i, s in enumerate(sigs):
            if len(r[i]) <= 1 and not s.deep:
                continue
            deep = [va for va in r[i] if calls_match(img, va, s, True)]
            # when no hit passes, the shallow hits stay unless the signature is deep
            if deep or s.deep:
                r[i] = deep
    return r


def find_by_bytes(img: Image, sf: T.SigFile, report: List[str],
                  ambiguous: List[str]) -> Tuple[Dict[str, int], Dict[str, T.Sig]]:
    v: List[T.Sig] = []
    n: List[str] = []
    for m in (sf.symbols, sf.anchors):
        for k in sorted(m):
            if m[k].len:
                v.append(m[k])
                n.append(k)
    hits = find(img, v)
    found: Dict[str, int] = {}
    for i, s in enumerate(v):
        h = hits[i]
        if len(h) == 1 and s.count == 1:
            found[n[i]] = h[0]
        elif s.count > 1 and len(h) == s.count:
            found[n[i]] = h[s.nth]
        elif len(h) > 1:
            ambiguous.append("ambiguous %s: %s" % (n[i], " ".join("0x%X" % a for a in h)))
    # one address claimed by several names: keep the one whose callees'
    # callees also match
    claims: Dict[int, List[int]] = {}
    for i in range(len(v)):
        if n[i] in found:
            claims.setdefault(found[n[i]], []).append(i)
    for va, who in sorted(claims.items()):
        if len(who) < 2:
            continue
        ok = [i for i in who if calls_match(img, va, v[i], True)]
        for i in who:
            if len(ok) != 1 or ok[0] != i:
                found.pop(n[i], None)
        ambiguous.append("0x%X claimed by %s, %s" % (
            va, " ".join(n[i] for i in who),
            "kept " + n[ok[0]] if len(ok) == 1 else "dropped all"))
    return found, {n[i]: v[i] for i in range(len(v))}


def name_symbols(img: Image, sf: T.SigFile, found: Dict[str, int],
                 report: List[str]) -> Tuple[Dict[str, int], set, set]:
    """Every [symbols] name: by bytes, else .XTLID, else 0. Returns the
    names vetoed by .XTLID and those found by it."""
    symbols = {k: (found.get(k, 0) if k in sf.symbols else 0) for k in sf.names}
    exports = img.exports()
    vetoed = set()
    for k in sorted(symbols):
        va = symbols[k]
        want = sf.symbols[k].xtlid if va and k in sf.symbols else 0
        if not want:
            continue
        ids = [i for i, e in exports if e == va]
        if ids and want not in ids:
            report.append("%s not at 0x%X: .XTLID lists it under another export id" % (k, va))
            symbols[k] = 0
            vetoed.add(k)
    by_xtlid = set()
    for k in sorted(symbols):
        if symbols[k] or k not in sf.symbols or not sf.symbols[k].xtlid:
            continue
        for i, e in exports:
            if i and i == sf.symbols[k].xtlid:
                symbols[k] = e
                by_xtlid.add(k)
                report.append("%s found by .XTLID 0x%X" % (k, i))
                break
    return symbols, vetoed, by_xtlid


def extent_before(img: Image, va: int, starts: List[int]) -> int:
    import bisect
    c = img.code_at(va)
    if c is None:
        return 0
    i = bisect.bisect_right(starts, va)
    bound = starts[i] if i < len(starts) else 0xFFFFFFFF
    return img.extent(va, min(bound, c.va + len(c)))


def shape_at(img: Image, bounds: List[int], va: int) -> T.Sig:
    s = T.Sig()
    if img.code_at(va) is not None:
        img.trace(va, extent_before(img, va, bounds), s)
    return s


def convention(s: T.Sig) -> str:
    r = ("reads " + " ".join(REGS[i] for i in range(8) if s.regs >> i & 1)) if s.regs \
        else "reads no register"
    for i, v in enumerate(s.ret):
        r += (" or " if i else ", pops ") + str(v)
    return r + (", leaves by jump" if not s.ret else "")


def moved(s: T.Sig, c: T.Sig) -> bool:
    """Other ret bytes or entry registers than the reference: arguments moved."""
    same_ret = c.ret == s.ret or not c.ret or not s.ret
    return s.shape and not (c.regs == s.regs and same_ret)


def find_by_constants(img: Image, sf: T.SigFile, symbols: Dict[str, int],
                      bounds: List[int], claimed: List[Tuple[int, int]],
                      report: List[str]) -> Dict[str, int]:
    import bisect
    named = [k for k in sorted(sf.symbols) if len(sf.symbols[k].k) >= K_MIN_CONSTANTS]
    want_secs = {sf.symbols[k].sec for k in named if not symbols.get(k)}
    if not want_secs:
        return {}
    cstarts = [a for a, _ in claimed]
    starts: Dict[str, List[Tuple[int, T.Sig]]] = {s: [] for s in want_secs}
    for va in img.starts():
        c = img.code_at(va)
        if c is None or c.name not in starts:
            continue
        i = bisect.bisect_right(cstarts, va)
        unclaimed = i == 0 or va >= claimed[i - 1][1]
        if unclaimed:
            starts[c.name].append((va, shape_at(img, bounds, va)))
    by_name = [[0.0, 0.0, 0] for _ in named]
    by_start: Dict[int, List] = {}

    def add(rank, v, w):
        if v > rank[0]:
            rank[1] = rank[0]
            rank[0] = v
            rank[2] = w
        else:
            rank[1] = max(rank[1], v)

    for i, k in enumerate(named):
        s = sf.symbols[k]
        for j, (va, shp) in enumerate(starts.get(s.sec, [])):
            score = similar(s.k, shp.k)
            add(by_name[i], score, j)
            add(by_start.setdefault(va, [0.0, 0.0, 0]), score, i)
    matches = {}
    for i, k in enumerate(named):
        best, nxt, who = by_name[i]
        if symbols.get(k) or best < K_ACCEPT or best - nxt < K_LEAD:
            continue
        va = starts[sf.symbols[k].sec][who][0]
        # accepted only when the start's own best match is this name, by K_LEAD too
        rv = by_start[va]
        if rv[2] != i or rv[0] - rv[1] < K_LEAD:
            continue
        matches[k] = va
        report.append("%s found by constants (%.2f) at 0x%X" % (k, best, va))
    return matches


def lib_of(img: Image, sec: str) -> str:
    have = {l.name for l in img.libraries}
    key = sec if sec in _SECTION_LIBS else ("BINK" if sec.startswith("BINK") else sec)
    for name in _SECTION_LIBS.get(key, ()):
        if name in have:
            return name
    return key


def wanted_builds(img: Image) -> List[int]:
    """The D3D8 or XAPILIB build picks the table first, then any library's."""
    want = []
    for pick in ("D3D8", "D3D8LTCG", "XAPILIB"):
        want += [l.build for l in img.libraries if l.name == pick]
    want += [l.build for l in img.libraries]
    return want


def pick_build(img: Image, xdk_dir: str = T.XDK_DIR) -> Optional[int]:
    have = set(T.available_builds(xdk_dir))
    for b in wanted_builds(img):
        if b in have:
            return b
    return None


def scan_table(img: Image, sf: T.SigFile, res: Result) -> Tuple[Dict[str, int], Dict[str, str], Dict[str, T.Sig]]:
    """hk21x's Scan on one table: name -> va and name -> method."""
    report = res.report
    found, sigs = find_by_bytes(img, sf, report, res.ambiguous)
    symbols, _vetoed, by_xtlid = name_symbols(img, sf, found, report)
    method = {}
    for k, va in symbols.items():
        if not va:
            continue
        if k in by_xtlid:
            method[k] = "xtlid"
        else:
            method[k] = "bytes_nth" if sf.symbols[k].count > 1 else "bytes"
    for k, va in found.items():
        if k in sf.anchors and k not in sf.symbols:
            method[k] = "bytes"
    claimed: Dict[int, int] = {}
    for k, va in found.items():
        s = sf.symbols.get(k) or sf.anchors.get(k)
        claimed[va] = va + s.len
    for k, va in symbols.items():
        if va and va not in claimed:
            claimed[va] = va + 1
    claimed_l = sorted(claimed.items())
    bounds = sorted(set(img.calls) | {va for va in symbols.values() if va})
    loose = {k for k, va in symbols.items() if va and k not in found}
    ltcg = img.is_ltcg()
    for k, va in sorted(find_by_constants(img, sf, symbols, bounds, claimed_l, report).items()):
        c = shape_at(img, bounds, va)
        if not ltcg and moved(sf.symbols[k], c):
            report.append("%s not taken at 0x%X: %s, the reference %s" % (
                k, va, convention(c), convention(sf.symbols[k])))
            continue
        symbols[k] = va
        method[k] = "constants"
        loose.add(k)
    for k in sorted(loose):
        s = sf.symbols[k]
        c = shape_at(img, bounds, symbols[k])
        if moved(s, c):
            res.drift.append("%s at 0x%X %s; reference %s" % (k, symbols[k], convention(c), convention(s)))
            res.conventions.setdefault(symbols[k], {"name": k})["measured"] = {
                "regs": [REGS[i] for i in range(8) if c.regs >> i & 1], "pops": list(c.ret),
                "ref_regs": [REGS[i] for i in range(8) if s.regs >> i & 1], "ref_pops": list(s.ret)}
    # data addresses
    for k, d in sorted(sf.data.items()):
        va = 0
        sig = sf.symbols.get(d.in_) or sf.anchors.get(d.in_)
        if sig is not None and d.in_ in found:
            va = img.operand(found[d.in_], sig.len, d.insn, d.imm) or 0
            # deref: data behind a table; the operand is where the walk
            # starts, not the answer (it used to be returned as is, so
            # XPP_GamepadType named the table, not the record behind it).
            for off in d.deref:
                if not va:
                    break
                va = img.u32_at(va + off) or 0
        if not va and d.xtlid:
            for i, e in img.exports():
                if i == d.xtlid:
                    va = e
        if not va and d.in_ in loose:
            report.append("%s not read from %s, which the bytes did not find" % (k, d.in_))
        res.data.setdefault(k, va)
        if va and not res.data[k]:
            res.data[k] = va
    for k, va in found.items():
        if k in sf.anchors and k not in symbols:
            symbols[k] = va
    return symbols, method, sigs


def match_image(img: Image, build: Optional[int] = None, xdk_dir: str = T.XDK_DIR) -> Result:
    """Run every table of the image's build. The image must be swept."""
    if build is None:
        build = pick_build(img, xdk_dir)
    if build is None:
        raise ValueError("no signature table for these library builds (%s); available: %s" % (
            " ".join("%s:%d" % (l.name, l.build) for l in img.libraries),
            " ".join(map(str, T.available_builds(xdk_dir)))))
    srcs = T.tables_for(build, xdk_dir)
    res = Result(build, [s.file for s in srcs])
    if not img.code:
        img.sweep()
    taken: Dict[str, Tuple[int, Match]] = {}
    contested = set()
    for n_src, src in enumerate(srcs):
        sf = T.load_sigs(os.path.join(xdk_dir, src.file))
        symbols, method, sigs = scan_table(img, sf, res)
        for k, va in sorted(symbols.items()):
            if not va or k in contested:
                continue
            m = method.get(k, "bytes")
            s = sigs.get(k) or sf.symbols.get(k) or T.Sig()
            conf = {"bytes": CONF_BYTES, "bytes_nth": CONF_BYTES_NTH,
                    "xtlid": CONF_XTLID, "constants": CONF_CONSTANTS}[m]
            if m.startswith("bytes") and (n_src or not src.verified or k in src.unverified):
                conf = min(conf, CONF_UNVERIFIED)
            kind = "anchor" if k in sf.anchors and k not in sf.symbols else "function"
            sec = s.sec or (img.code_at(va).name if img.code_at(va) else "")
            lib = lib_of(img, sec)
            if sec == ".text" and crt.is_crt(k, xdk_dir):
                # the C runtime, linked into .text beside XAPI (xdk/crt_names.toml)
                lib = crt.crt_lib([l.name for l in img.libraries])
            mt = Match(va, k, lib, build, m, conf, kind, s.len, src.file)
            if k in taken:
                prev_va, prev = taken[k]
                if prev_va != va:
                    res.ambiguous.append("tables disagree on %s: 0x%X (%s) vs 0x%X (%s); named by neither"
                                         % (k, prev_va, prev.source, va, src.file))
                    contested.add(k)
                    del taken[k]
                continue
            taken[k] = (va, mt)
    # two names at one address after merging the tables: report, keep neither
    by_va: Dict[int, List[Match]] = {}
    for k, (va, mt) in taken.items():
        by_va.setdefault(va, []).append(mt)
    for va, ms in sorted(by_va.items()):
        fns = [m for m in ms if m.kind == "function"]
        pick = fns or ms
        if len(pick) > 1:
            best = max(pick, key=lambda m: m.confidence)
            if sum(1 for m in pick if m.confidence == best.confidence) > 1:
                res.ambiguous.append("0x%X named %s by different tables; named by neither"
                                     % (va, " ".join(sorted(m.name for m in pick))))
                continue
            res.ambiguous.append("0x%X named %s; kept %s (higher confidence)"
                                 % (va, " ".join(sorted(m.name for m in pick)), best.name))
            pick = [best]
        res.matches[va] = pick[0]
    names_found = {m.name for m in res.matches.values()}
    all_names = set()
    for src in srcs:
        sf = T.load_sigs(os.path.join(xdk_dir, src.file))
        all_names |= sf.names
    res.missing = sorted(all_names - names_found)
    return res


def match_for_detector(data: bytes, build: Optional[int] = None,
                       xdk_dir: str = T.XDK_DIR, oovpa: bool = True) -> Result:
    """Match an XBE held in memory, for tools.disasm's --xdk-sigs pass: the
    hk21x tables, then the OOVPA matcher (tools/xdk/oovpa_match.py) merged in
    when its database is present. Where the two disagree neither names the
    address; the disagreement is in the result's report."""
    img = Image.from_bytes(data)
    img.sweep()
    try:
        hk = match_image(img, build, xdk_dir)
    except ValueError as e:
        hk = Result(build or 0, [])
        hk.report.append(str(e))
    if not oovpa:
        return hk
    from tools.xdk import oovpa_match, oovpa_read
    if not os.path.isdir(oovpa_read.DB_DIR):
        return hk
    merged, _report = oovpa_match.merge(hk, oovpa_match.match_oovpa(img), img)
    return merged


# -- agreement with names from elsewhere -------------------------------------

def plain(name: str) -> str:
    """Compare names loosely: no decoration, no class prefix, no case."""
    n = name.strip()
    if n.startswith("?"):
        n = n[1:].split("@@")[0]
        parts = n.split("@")
        n = "_".join(reversed([p for p in parts if p]))
    n = n.lstrip("_@")
    if "@" in n:
        n = n.split("@")[0]
    n = n.replace("::", "_")
    return n.lower()


def agreement(res: Result, known: Dict[int, str]) -> dict:
    same, differ, only_known = [], [], 0
    for va, m in res.matches.items():
        k = known.get(va)
        if k is None:
            continue
        a, b = plain(m.name), plain(k)
        if a == b or a.endswith(b) or b.endswith(a):
            same.append(va)
        else:
            differ.append("0x%X ours %s, known %s (%s)" % (va, m.name, k, m.method))
    for va, k in known.items():
        if va not in res.matches:
            only_known += 1
    return {"agree": len(same), "disagree": differ, "known_not_matched": only_known}


def load_known(path: str) -> Dict[int, str]:
    with open(path) as f:
        d = json.load(f)
    r = {}
    if isinstance(d, dict):
        for k, v in d.items():
            if isinstance(v, dict):
                v = v.get("name", "")
            r[int(k, 16) if isinstance(k, str) else int(k)] = v
    elif isinstance(d, list):
        for e in d:
            r[int(e["start"] if "start" in e else e["address"], 16)] = e["name"]
    return r


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.xdk.match", description=__doc__.split("\n")[1])
    ap.add_argument("xbe")
    ap.add_argument("--build", type=int, default=None,
                    help="use this build's tables instead of the image's own")
    ap.add_argument("--xdk", default=T.XDK_DIR, help="table directory (default: xdk/)")
    ap.add_argument("--json", default=None, help="write the result here")
    ap.add_argument("--known", default=None,
                    help="JSON {va: name} of names from elsewhere to compare with")
    ap.add_argument("-q", "--quiet", action="store_true")
    a = ap.parse_args(argv)
    img = Image.from_xbe(a.xbe)
    img.sweep()
    res = match_image(img, a.build, a.xdk)
    out = res.to_dict()
    if a.known:
        out["agreement"] = agreement(res, load_known(a.known))
    nfun = sum(1 for m in res.matches.values() if m.kind == "function")
    print("%s: build %d, tables %s" % (os.path.basename(a.xbe), res.build, ", ".join(res.tables)))
    print("  named %d functions; by method %s; %d data; %d ambiguous; %d drift; %d missing"
          % (nfun, res.by_method(), sum(1 for v in res.data.values() if v),
             len(res.ambiguous), len(res.drift), len(res.missing)))
    if not a.quiet:
        for line in res.ambiguous + res.report + res.drift:
            print("  " + line)
    if a.known:
        ag = out["agreement"]
        print("  known names: %d agree, %d disagree, %d not matched"
              % (ag["agree"], len(ag["disagree"]), ag["known_not_matched"]))
        for line in ag["disagree"]:
            print("    " + line)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(out, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
