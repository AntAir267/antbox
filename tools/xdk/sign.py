"""
Write an hk21x-format signature table for one XDK build from a title whose
library functions are named.

Usage:
    python -m tools.xdk.sign game.xbe names.json --out xdk/4134/signatures.toml
           [--data data.json] [--skip a,b] [--min-confidence high]

names.json is either tools.xdk.match's --json output (its "functions" and
"data"; only entries at --min-confidence or better are signed) or a plain
{"0xVA": "name"} map of names checked by hand. A table signed from a match is
only as good as that match: check the names first (agreement with a MAP, the
other matcher, the game's own notes), then sign, then match another title of
the build with the new table.

Sign mode follows hk21x/XboxXBERecomp tools/symbols/main.cpp (commit db977b4,
MIT, (c) 2026 TGP482; see xdk/NOTICE): SweepSig, MakeSig, RankSigs,
SignSymbols, DataCandidates, FindRef, AddAnchor, SignData.

Names found by the OOVPA matcher come from Cxbx-Reloaded's XbSymbolDatabase,
whose data is ODbL-1.0. A table signed from any such name says so in its
header and in xdk/SOURCES.toml (licence = "ODbL-1.0-derived"); never label it
MIT.
"""

import argparse
import bisect
import json
import os
import sys
from typing import Dict, List, Optional, Set, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk.image import Image  # noqa: E402
from tools.xdk import tables as T  # noqa: E402
from tools.xdk.match import find, calls_match  # noqa: E402

K_CALL_DEPTH = 2  # callee levels a signature records
_RANK = {"low": 0, "medium": 1, "high": 2}


class Title:
    def __init__(self, img: Image, symbols: Dict[str, int], functions: Dict[int, str],
                 data: Dict[str, int], xtlid: Optional[Dict[str, int]] = None, label: str = ""):
        self.img = img
        self.symbols = symbols
        self.functions = functions
        self.data = data
        self.xtlid = xtlid or {}
        self.label = label
        if not img.code:
            img.sweep()
        known = [va for va in symbols.values() if va] + list(functions)
        known += img.calls
        self.known = sorted(set(known))
        self.warnings: List[str] = []


def extent_before(img: Image, va: int, starts: List[int]) -> int:
    c = img.code_at(va)
    i = bisect.bisect_right(starts, va)
    bound = starts[i] if i < len(starts) else 0xFFFFFFFF
    return img.extent(va, min(bound, c.va + len(c)))


def sweep_sig(img: Image, known: List[int], va: int, depth: int) -> T.Sig:
    s = T.Sig()
    c = img.code_at(va)
    if c is None or not img.is_instruction_start(va):
        return s
    s.len = extent_before(img, va, known)
    s.hash = img.hash(va, s.len) or 0
    s.leaf = depth == K_CALL_DEPTH
    if not s.leaf:
        for t in img.external_targets(va, s.len):
            s.calls.append(sweep_sig(img, known, t, depth + 1))
    return s


def make_sig(t: Title, va: int) -> T.Sig:
    if not t.img.is_instruction_start(va):
        t.warnings.append("0x%X is not on the linear sweep" % va)
    s = sweep_sig(t.img, t.known, va, 0)
    if s.len:
        s.sec = t.img.code_at(va).name
    return s


def rank_sigs(t: Title, sigs: Dict[str, T.Sig], at: Dict[str, int]) -> None:
    """Identical functions keep their place in link order."""
    names = [n for n in sorted(sigs) if n in at and sigs[n].len]
    v = [sigs[n] for n in names]
    hits = find(t.img, v, refine=False)
    for i, n in enumerate(names):
        s = sigs[n]
        h = hits[i]
        s.deep = len(h) > 1
        if s.deep:
            h = [va for va in h if calls_match(t.img, va, s, True)]
        if at[n] not in h:
            t.warnings.append("%s does not match itself" % n)
            sigs[n] = T.Sig()
            continue
        s.count = len(h)
        s.nth = h.index(at[n])


def sign_symbols(t: Title, skip: Set[str], sf: T.SigFile, origin: Dict[str, str]) -> Dict[str, int]:
    fresh = {}
    for n, i in t.xtlid.items():
        if n in skip:
            continue
        sf.names.add(n)
        sf.symbols.setdefault(n, T.Sig()).xtlid = i
    exports = t.img.exports()
    for n, va in sorted(t.symbols.items()):
        if n in skip:
            continue
        sf.names.add(n)
        cur = sf.symbols.setdefault(n, T.Sig())
        for i, e in exports:
            if i and va and e == va and not cur.xtlid:
                cur.xtlid = i
        if not va or cur.len:
            continue
        s = make_sig(t, va)
        s.xtlid = cur.xtlid
        if s.len:
            t.img.trace(va, s.len, s)
        sf.symbols[n] = s
        fresh[n] = va
        origin[n] = t.label
    return fresh


def _plain(n: str) -> str:
    i = n.find("::")
    return n[i + 2:] if i >= 0 else n


def find_ref(img: Image, n: str, va: int, length: int, dva: int) -> Optional[T.DataRef]:
    for i, insn in img.walk(va, length):
        if insn.disp and insn.disp[1] == 4 and insn.disp[2] == dva:
            return T.DataRef(n, i, False)
        for _off, v, rel in insn.imm32:
            if not rel and v == dva:
                return T.DataRef(n, i, True)
    return None


def sign_data(t: Title, skip: Set[str], fresh: Dict[str, int], sf: T.SigFile) -> None:
    anchor_at: Dict[str, int] = {}
    for dn, dva in sorted(t.data.items()):
        cur = sf.data.get(dn)
        if dn in skip or not dva or (cur and (cur.in_ or cur.xtlid)):
            continue
        order: List[Tuple[str, int]] = [(n, va) for n, va in sorted(fresh.items())
                                        if sf.symbols[n].count == 1]
        order += [(_plain(n), va) for va, n in sorted(t.functions.items())]
        for va in t.img.calls:
            c = t.img.code_at(va)
            if c and c.name != ".text":
                order.append((dn + "_ref", va))
        ref = None
        for n, va in order:
            is_sym = fresh.get(n) == va
            if not is_sym and n in sf.names:
                continue
            length = sf.symbols[n].len if is_sym else make_sig(t, va).len
            ref = find_ref(t.img, n, va, length, dva)
            if ref is None:
                continue
            if not is_sym and n in sf.anchors:
                ref = None
                continue
            if not is_sym:
                sf.anchors[n] = make_sig(t, va)
                anchor_at[n] = va
                rank_sigs(t, sf.anchors, anchor_at)
                if sf.anchors[n].count != 1:
                    del sf.anchors[n]
                    ref = None
                    continue
            break
        d = ref or T.DataRef()
        for i, e in t.img.exports():
            if e == dva:
                d.xtlid = i
        if not d.in_ and not d.xtlid:
            t.warnings.append("no function uses %s" % dn)
        sf.data[dn] = d


def sign(titles: List[Title], skip: Set[str] = frozenset()) -> Tuple[T.SigFile, Dict[str, str]]:
    """Signatures of every named function of the titles; the first title that
    has a name wins."""
    sf = T.SigFile()
    origin: Dict[str, str] = {}
    for t in titles:
        fresh = sign_symbols(t, set(skip), sf, origin)
        rank_sigs(t, sf.symbols, fresh)
        sign_data(t, set(skip), fresh, sf)
    return sf, origin


def load_names(path: str, min_conf: str = "high") -> Tuple[Dict[str, int], Dict[str, int], bool]:
    """symbols, data and whether any name came from the OOVPA (ODbL) matcher."""
    with open(path) as f:
        d = json.load(f)
    symbols: Dict[str, int] = {}
    data: Dict[str, int] = {}
    odbl = False
    if isinstance(d, dict) and "functions" in d:
        for va, m in d["functions"].items():
            if _RANK.get(m.get("confidence", "low"), 0) < _RANK[min_conf]:
                continue
            if m.get("kind", "function") != "function":
                continue
            symbols[m["name"]] = int(va, 16)
            odbl |= str(m.get("method", "")).startswith("oovpa") or "ODbL" in m.get("licence", "")
        for k, va in d.get("data", {}).items():
            data[k] = int(va, 16)
        odbl |= "ODbL" in str(d.get("licence", ""))
    else:
        for va, n in d.items():
            symbols[n] = int(va, 16)
    return symbols, data, odbl


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.xdk.sign", description=__doc__.split("\n")[1])
    ap.add_argument("xbe")
    ap.add_argument("names", help="tools.xdk.match --json output or {va: name}")
    ap.add_argument("--out", required=True)
    ap.add_argument("--data", default=None, help="JSON {name: va} of data addresses")
    ap.add_argument("--skip", default="", help="comma-separated names not to sign")
    ap.add_argument("--min-confidence", default="high", choices=sorted(_RANK))
    a = ap.parse_args(argv)
    img = Image.from_xbe(a.xbe)
    img.sweep()
    symbols, data, odbl = load_names(a.names, a.min_confidence)
    if a.data:
        with open(a.data) as f:
            data.update({k: int(v, 16) for k, v in json.load(f).items()})
    t = Title(img, symbols, {}, data, label=os.path.basename(a.xbe))
    sf, _origin = sign([t], set(filter(None, a.skip.split(","))))
    builds = sorted({l.build for l in img.libraries})
    pre = "# AntBox: signed by tools/xdk/sign.py from %s (title %08X, library builds %s).\n" % (
        os.path.basename(a.xbe), img.title_id, " ".join(map(str, builds)))
    if odbl:
        pre += ("# Licence: ODbL-1.0-derived. Some names were found by the OOVPA matcher from Cxbx-Reloaded's\n"
                "# XbSymbolDatabase (ODbL-1.0, third_party/XbSymbolDatabase); not MIT.\n")
    with open(a.out, "w") as f:
        f.write(T.sig_file_text(sf, pre))
    n_signed = sum(1 for n in sf.names if sf.symbols.get(n, T.Sig()).len)
    print("%s: %d of %d functions signed, %d anchors, %d data%s" % (
        a.out, n_signed, len(sf.names), len(sf.anchors), len(sf.data),
        " (ODbL-derived)" if odbl else ""))
    for w in t.warnings:
        print("  " + w)
    return 0


if __name__ == "__main__":
    sys.exit(main())
