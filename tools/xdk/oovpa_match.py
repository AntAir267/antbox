"""
Name XDK library functions with XbSymbolDatabase's OOVPA signatures: the
second matcher, next to tools/xdk/match.py's hk21x tables.

Usage:
    python -m tools.xdk.oovpa_match game.xbe [--json out.json]
    python -m tools.xdk.oovpa_match game.xbe --compare [--json out.json]

An OOVPA is a sparse signature: a few (offset, byte) pairs and xref entries,
dwords at an offset that must hold (directly or pc-relative) the address of
another symbol already found, or that name one still to be derived from the
match. This is AntBox's own matcher, written from the behaviour of the
library's scanner (Cxbx-Reloaded/XbSymbolDatabase src/lib, commit 20eced5,
MIT): libXbSymbolDatabase.c XbSDB_GenerateLibraryFilter,
XbSDB_GenerateSectionFilter, XbSDBContext_ScanAllLibraryFilter,
XbSDBContext_ScanLibrary; internal_functions.h XbSDBi_LocateSymbol,
XbSDBi_CompareOOVPAToAddress, XbSDBi_OOVPATable_scan. In short:

  - libraries from the XBE's library list (D3D8 + D3D8LTCG folded into one,
    5558-5659 D3D8 with QFE > 1 scanned as 5788, a DSOUND section without
    the library still scanned), each paired with the sections its database
    may match in (preload sections only, raw bytes);
  - kernel thunk slots seed the kernel xrefs; a fixed list of xrefs is
    "derive": the first match of a signature naming one sets it;
  - revision fallback: every revision with version <= the library's build is
    tried in order and the last (highest) that matches wins;
  - xref passes: a library is scanned again while the last pass registered
    something new (later passes skip signatures without xrefs), and
    libraries wait for the ones they depend on (D3DX8 on D3D8, XACTENG on
    DSOUND);
  - a symbol is registered once: the first address found keeps its slot.

Of the scanner's hand-written manual passes (manual_*.h) only DSound's is
reproduced (Scanner.manual_dsound: CDirectSoundStream's constructor, its
vtables, and the seven stream methods named from the vtable). D3D's (device
offsets) and XAPI's are not, so signatures that need an xref only those find
(D3D_g_pDevice and its kin) stay unmatched here.

The data is ODbL-1.0 (third_party/XbSymbolDatabase/NOTICE.md): every name
this finds is ODbL-1.0-derived and is marked so in its output.
"""

import argparse
import json
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk import oovpa_read as R  # noqa: E402
from tools.xdk.image import Image  # noqa: E402
from tools.xdk.match import Match, Result, lib_of  # noqa: E402

LICENCE = R.LICENCE
CONF_OOVPA = 0.8

# (database, libraries it serves, sections it may match in), in the
# scanner's SymbolDBList order. DSound_OOVPA_manual, XACTENLT and XGRAPHCL
# are left out as the scanner's automatic pass leaves them out.
_DB_LIST = [
    ("D3D8_OOVPA", {"D3D8", "D3D8LTCG"}, (".text", "D3D", "FLASHROM")),
    ("D3D8LTCG_OOVPA", {"D3D8LTCG"}, (".text", "D3D")),
    ("DSound_OOVPA", {"DSOUND"}, ("DSOUND", ".rdata", "FLASHROM")),
    ("XACTENG_OOVPA", {"XACTENG"}, ("XACTENG", "FLASHROM")),
    ("XAPILIB_OOVPA", {"XAPILIB"}, (".text", "XPP", "FLASHROM")),
    ("XGRAPHC_OOVPA", {"XGRAPHC"}, (".text", "XGRPH", "FLASHROM")),
    ("XONLINE_OOVPA", {"XONLINE", "XONLINEN", "XONLINES", "XONLINLS"},
     (".text", "XONLINE", "XNET", "FLASHROM")),
    ("XNET_OOVPA", {"XNET", "XNETS", "XNETN", "XONLINE", "XONLINEN", "XONLINES", "XONLINLS"},
     (".text", "XNET", "FLASHROM")),
]
_KNOWN_LIBS = {"D3D8", "D3D8LTCG", "D3DX8", "DSOUND", "JVS", "XACTENG", "XAPILIB",
               "XGRAPHC", "XNET", "XNETN", "XNETS", "XONLINE", "XONLINEN", "XONLINES",
               "XONLINLS"}
_DEPENDS = {"D3DX8": {"D3D8", "D3D8LTCG"}, "XACTENG": {"DSOUND"}}
# sections the scanner reads (SectionList)
_SECTIONS = {".text", "FLASHROM", ".rdata", "D3D", "D3DX", "DSOUND", "XACTENG", ".XID",
             "XPP", ".XPP&Dat", "XGRPH", "XONLINE", "XNET"}
# xrefs derived from the first match that names them (XbSDB_CreateContext)
_DERIVE = (
    "XREF_D3DTSS_TEXCOORDINDEX", "XREF_D3D_g_Stream", "XREF_D3D_g_Stream_i_pVertexBuffer",
    "XREF_D3DDevice__m_PixelShader_OFFSET", "XREF_D3DDevice__m_Textures_OFFSET",
    "XREF_D3DDevice__m_Palettes_OFFSET", "XREF_D3DDevice__m_RenderTarget_OFFSET",
    "XREF_D3DDevice__m_DepthStencil_OFFSET", "XREF_D3DDevice__m_VerticalBlankEvent_OFFSET",
    "XREF_D3DDevice__m_VertexShader_OFFSET", "XREF_JVS_g_pPINSA", "XREF_JVS_g_pPINSB",
    "XREF_g_XapiCurrentTopLevelFilter", "XREF_g_DeviceType_Gamepad",
    "XREF_g_DeviceType_Keyboard", "XREF_g_DeviceType_IRDongle",
    "XREF_g_DeviceTypeInfoTableBegin", "XREF_g_DeviceTypeInfoTableEnd",
    "XREF_g_XapiAltLett_MU", "XREF_g_XapiMountedMUs", "XREF_XapiCurrentFiber_OFFSET",
    "XREF_XapiLastErrorCode_OFFSET", "XREF_XapiThreadFiberData_OFFSET", "XREF__tls_array",
    "XREF__tls_index", "XREF_XapiThreadNotifyRoutineList", "XREF_XGetSectionSize",
)
DERIVE = "derive"
PRELOAD = 2
# CDirectSoundStream's vtable, slot by slot, as manual_dsound.h names it
_DSS_STREAM_VTABLE = (
    "CDirectSoundStream_AddRef", "CDirectSoundStream_Release", "CDirectSoundStream_GetInfo",
    "CDirectSoundStream_GetStatus", "CDirectSoundStream_Process",
    "CDirectSoundStream_Discontinuity", "CDirectSoundStream_Flush",
)


@dataclass
class Lib:
    name: str
    build: int


@dataclass
class Buf:
    name: str
    va: int
    data: bytes


class Scanner:
    def __init__(self, img: Image, tables: Optional[Dict[str, R.Table]] = None,
                 db_dir: str = R.DB_DIR):
        self.img = img
        self.db_dir = db_dir
        self.tables = tables if tables is not None else R.load(db_dir)
        self.xref: Dict[str, object] = {k: DERIVE for k in _DERIVE}
        self.found: Dict[str, Tuple[int, R.Symbol, int, str]] = {}  # xref -> (va, symbol, version, lib)
        self.notes: List[str] = []
        self._pat: Dict[int, object] = {}
        self.libs = self._libraries()
        self.bufs = self._sections()
        self._kernel()

    # -- inputs ------------------------------------------------------------

    def _libraries(self) -> List[Lib]:
        out: List[Lib] = []
        top = 0
        d3d = None
        for l in self.img.libraries:
            top = max(top, l.build)
            if l.name not in _KNOWN_LIBS:
                continue
            build = l.build
            if l.name in ("D3D8", "D3D8LTCG"):
                if 5558 <= build <= 5659 and l.qfe > 1:
                    # D3D8 updated by 5558's integrated hotfixes: the scanner
                    # reads it as 5788
                    build = 5788
                if d3d is not None:
                    if l.name == "D3D8LTCG":
                        d3d.name = "D3D8LTCG"
                    d3d.build = max(d3d.build, build)
                    continue
                d3d = Lib(l.name, build)
                out.append(d3d)
                continue
            out.append(Lib(l.name, build))
        if not any(l.name == "DSOUND" for l in out) and any(s.name == "DSOUND" for s in self.img.sections):
            out.append(Lib("DSOUND", top))
        return out

    def _sections(self) -> List[Buf]:
        out = []
        kt = self.img.kernel_thunk
        for s in self.img.sections:
            if not s.flags & PRELOAD:
                continue
            if s.name[:8] in _SECTIONS or s.va <= kt < s.va + s.rsize:
                out.append(Buf(s.name[:8], s.va, self.img.data[s.raw:s.raw + s.rsize]))
        return out

    def _kernel(self) -> None:
        kt = self.img.kernel_thunk
        names = {v: k for k, v in R.kernel_xrefs(self.db_dir).items()}
        for b in self.bufs:
            if not (b.va <= kt < b.va + len(b.data)):
                continue
            o = kt - b.va
            while o + 4 <= len(b.data):
                v = struct.unpack_from("<I", b.data, o)[0]
                if not v:
                    break
                n = names.get(v & 0x7FFFFFFF)
                if n:
                    self.xref[n] = b.va + o
                o += 4
            break

    # -- matching ------------------------------------------------------------

    def _pattern(self, o: R.Oovpa):
        """A regex over the known bytes, anchored at the first one; overlapping."""
        p = self._pat.get(id(o))
        if p is None:
            pairs = sorted(o.pairs)
            if not pairs:
                p = (None, 0)
            else:
                first = pairs[0][0]
                rx = b""
                pos = first
                for off, v in pairs:
                    if off < pos:
                        continue  # duplicate offset; the first wins
                    if off > pos:
                        rx += b".{%d}" % (off - pos)
                    rx += re.escape(bytes([v]))
                    pos = off + 1
                p = (re.compile(b"(?=" + rx + b")", re.S), first)
            self._pat[id(o)] = p
        return p

    def _xref_ok(self, b: Buf, cur: int, o: R.Oovpa) -> bool:
        for off, x in o.xrefs:
            want = self.xref.get(x)
            if want is DERIVE:
                continue
            at = cur + off
            if at + 4 > len(b.data):
                return False
            v = struct.unpack_from("<I", b.data, at)[0]
            if v != want and (v + b.va + at + 4) & 0xFFFFFFFF != want:
                return False
        return True

    def locate(self, o: R.Oovpa, b: Buf, first_pass: bool) -> Optional[int]:
        """XbSDBi_LocateSymbol: the address of the match, deriving xrefs."""
        if o.dummy or (not first_pass and not o.xrefs):
            return None
        derive = []
        for off, x in o.xrefs:
            v = self.xref.get(x)
            if v is None:
                return None  # undetermined: no use scanning
            if v is DERIVE:
                derive.append((off, x))
        rx, first = self._pattern(o)
        if rx is None:
            return None
        upper = len(b.data) - (max(off for off, _v in o.pairs) if o.pairs else 0)
        counter = 0
        for m in rx.finditer(b.data):
            cur = m.start() - first
            if cur < 0:
                continue
            if cur >= upper:
                break
            if not self._xref_ok(b, cur, o):
                continue
            counter += 1
            # the first match derives every xref still to derive
            for off, x in derive:
                if off + cur + 4 <= len(b.data) and (o.detect == 0 or o.detect == counter):
                    self.xref[x] = struct.unpack_from("<I", b.data, cur + off)[0]
            derive = []
            if o.detect == 0 or o.detect == counter:
                return b.va + cur
        return None

    def _registered(self) -> int:
        return sum(1 for v in self.xref.values() if v is not DERIVE and v is not None)

    def scan_library(self, lib: Lib, first_pass: bool) -> int:
        before = self._registered()
        for db, libs, secs in _DB_LIST:
            if lib.name not in libs or db not in self.tables:
                continue
            for b in self.bufs:
                if b.name not in secs:
                    continue
                for sym in self.tables[db].symbols:
                    if not sym.scan & R.SCAN_AUTO:
                        continue
                    last = None
                    for ver, o in sym.revisions:
                        if o is None or lib.build < ver:
                            continue
                        va = self.locate(o, b, first_pass)
                        if va is not None:
                            last = (va, ver)
                    if last is not None and not isinstance(self.xref.get(sym.xref), int):
                        self.xref[sym.xref] = last[0]
                        self.found[sym.xref] = (last[0], sym, last[1], lib.name)
        return self._registered() - before

    # -- DSound's manual pass (manual_dsound.h) ---------------------------------

    def manual_dsound(self) -> int:
        """manual_scan_section_dsound: CDirectSoundStream's constructor (the
        manual table's one signature), the two vtables it stores (+0x14 the
        voice's, +0x1B the stream's), and the stream's first seven methods
        named from its vtable. The automatic table has no signature for
        those seven, so without this pass no build's AddRef, Release,
        GetInfo, GetStatus, Process, Discontinuity or Flush is ever named.
        The scanner walks the image's sections in order (DSOUND, .rdata,
        FLASHROM, .text only), twice. One addition: a vtable slot that is not
        in a section of the image is not named. Returns the names added."""
        lib = next((l for l in self.libs if l.name == "DSOUND"), None)
        table = self.tables.get("DSound_OOVPA_manual")
        if lib is None or table is None:
            return 0
        by = {s.name: s for s in table.symbols}
        before = len(self.found)
        secs = [b for b in self.bufs if b.name in ("DSOUND", ".rdata", "FLASHROM", ".text")]
        for _loop in range(2):
            if any(self._manual_dsound_section(lib, by, b) for b in secs):
                break
        return len(self.found) - before

    def _register(self, sym: R.Symbol, va: int, ver: int, lib: str) -> None:
        if not isinstance(self.xref.get(sym.xref), int):
            self.xref[sym.xref] = va
            self.found[sym.xref] = (va, sym, ver, lib)

    def _manual_dsound_section(self, lib: Lib, by: Dict[str, R.Symbol], b: Buf) -> bool:
        ctor = by.get("CDirectSoundStream_Constructor")
        if ctor is None:
            return False
        if not isinstance(self.xref.get(ctor.xref), int):
            last = None
            for ver, o in ctor.revisions:
                if o is None or lib.build < ver:
                    continue
                va = self.locate(o, b, True)
                if va is not None:
                    last = (va, ver)
            if last is None:
                return False
            self._register(ctor, last[0], last[1], lib.name)
            for x, off in (("XREF_DSS_VOICE_VTABLE", 0x14), ("XREF_DSS_STREAM_VTABLE", 0x1B)):
                v = self.img.u32_at(last[0] + off)
                if v is not None:
                    self.xref[x] = v
        vt = self.xref.get("XREF_DSS_STREAM_VTABLE")
        if not isinstance(vt, int) or not isinstance(self.xref.get("XREF_DSS_VOICE_VTABLE"), int):
            self.notes.append("DSound manual pass: CDirectSoundStream's vtables not read")
            return False
        first = by.get(_DSS_STREAM_VTABLE[0])
        if first is not None and isinstance(self.xref.get(first.xref), int):
            return True
        if not (b.va <= vt and vt + 4 * len(_DSS_STREAM_VTABLE) <= b.va + len(b.data)):
            return False
        for i, name in enumerate(_DSS_STREAM_VTABLE):
            sym = by.get(name)
            target = struct.unpack_from("<I", b.data, vt - b.va + 4 * i)[0]
            if sym is None or self.img.section_at(target) is None:
                continue
            ver = 3911
            if name == "CDirectSoundStream_GetStatus":
                # two revisions with one body in the database: the scanner
                # tells them apart by the library's build
                ver = 3911 if lib.build < 4134 else 4134
                sym = R.Symbol(sym.xref, sym.name, sym.full + ("__r1" if ver == 3911 else "__r2"),
                               sym.kind, sym.scan, sym.revisions)
            self._register(sym, target, ver, lib.name)
        return True

    def scan(self) -> None:
        """XbSDBContext_ScanManual (DSound's part), then
        XbSDBContext_ScanAllLibraryFilter."""
        self.manual_dsound()
        done = set()
        first = {l.name: True for l in self.libs}
        names = {l.name for l in self.libs}
        while len(done) < len(self.libs):
            progressed = False
            for lib in self.libs:
                while lib.name not in done:
                    dep = _DEPENDS.get(lib.name, set()) & names
                    if dep - done:
                        break
                    n = self.scan_library(lib, first[lib.name])
                    first[lib.name] = False
                    progressed = True
                    if n == 0:
                        done.add(lib.name)
            if not progressed:
                break


def match_oovpa(img: Image, tables: Optional[Dict[str, R.Table]] = None,
                db_dir: str = R.DB_DIR) -> Result:
    sc = Scanner(img, tables, db_dir)
    sc.scan()
    build = max((l.build for l in sc.libs), default=0)
    res = Result(build, ["third_party/XbSymbolDatabase (%s)" % LICENCE])
    by_va: Dict[int, List[Match]] = {}
    for xref, (va, sym, ver, lib) in sorted(sc.found.items()):
        if sym.kind == "variable":
            res.data[sym.name] = va
            continue
        if sym.kind != "function":
            continue
        sec = img.section_at(va)
        m = Match(va, sym.name, lib, ver, "oovpa", CONF_OOVPA, "function", 0,
                  "XbSymbolDatabase:" + sym.full)
        if "__LTCG" in sym.full:
            # the name says the convention (tools/xdk/ltcg.py)
            res.conventions.setdefault(va, {"name": sym.name})["oovpa"] = sym.full
        by_va.setdefault(va, []).append(m)
    for va, ms in sorted(by_va.items()):
        if len(ms) > 1:
            res.ambiguous.append("0x%X matched by %s; named by none" % (
                va, " ".join(sorted(m.name for m in ms))))
            continue
        res.matches[va] = ms[0]
    res.report.append("libraries scanned: " + " ".join("%s:%d" % (l.name, l.build) for l in sc.libs))
    return res


# -- the two matchers side by side -----------------------------------------------

def plain(n: str) -> str:
    """Compare names without case, leading underscores, and the database's
    stack-size and LTCG suffixes (CDirectSoundStream_SetMixBinVolumes_8);
    hk21x's Direct3D_ is the database's D3D_ (Direct3D_EnumAdapterModes)."""
    n = re.sub(r"__LTCG.*$", "", n)
    n = re.sub(r"_\d+$", "", n)
    n = n.lstrip("_").lower()
    if n.startswith("direct3d_") and not n.startswith("direct3d_createdevice"):
        n = "d3d_" + n[len("direct3d_"):]
    return n


def _thunk_to(img: Optional[Image], va: int, target: int) -> bool:
    """va is a linker or wrapper thunk to target: within its first four
    instructions, before any other branch or return, a jmp rel32 to target
    (XNet's bind is `mov ecx, [xnet]; jmp CXnSock::bind`)."""
    if img is None:
        return False
    sec = img.section_at(va)
    if sec is None:
        return False
    p = va
    for _ in range(4):
        insn = img.decode_raw(img.data, sec.raw + p - sec.va, p)
        if insn is None:
            return False
        if insn.kind == "jmp":
            return insn.rel32 and insn.target == target
        if insn.kind in ("ret", "cond", "call", "stop"):
            return False
        p += insn.length
    return False


def compare(hk: Result, oo: Result, img: Optional[Image] = None) -> dict:
    """Where hk21x's tables and the OOVPAs agree and disagree.

    agree: same address, same name. name_differs: one address, two names.
    address_differs: one name, two addresses. Names only one side has are
    counted; they are not evidence either way."""
    hk_f = {va: m for va, m in hk.matches.items() if m.kind == "function"}
    oo_f = dict(oo.matches)
    hk_by = {plain(m.name): va for va, m in hk_f.items()}
    oo_by = {plain(m.name): va for va, m in oo_f.items()}
    agree, name_diff, addr_diff, thunks = [], [], [], []
    for va, m in sorted(hk_f.items()):
        o = oo_f.get(va)
        if o is None:
            continue
        if plain(o.name) == plain(m.name):
            agree.append(va)
        else:
            name_diff.append("0x%X hk21x %s (%s), OOVPA %s (%s)" % (
                va, m.name, m.method, o.name, o.source.split(":", 1)[-1]))
    for n, va in sorted(hk_by.items()):
        ova = oo_by.get(n)
        if ova is not None and ova != va:
            if _thunk_to(img, va, ova) or _thunk_to(img, ova, va):
                thunks.append("%s: 0x%X jumps to 0x%X" % (hk_f[va].name, va, ova))
                continue
            addr_diff.append("%s: hk21x 0x%X (%s), OOVPA 0x%X" % (
                hk_f[va].name, va, hk_f[va].method, ova))
    shared_names = set(hk_by) & set(oo_by)
    return {
        "agree": len(agree),
        "agree_thunk": thunks,
        "name_differs": name_diff,
        "address_differs": addr_diff,
        "hk21x_only": len(set(hk_by) - set(oo_by)),
        "oovpa_only": len(set(oo_by) - set(hk_by)),
        "shared_names": len(shared_names),
        "agree_by_method": _by_method(hk_f, agree),
    }


def _by_method(hk_f, agree) -> Dict[str, int]:
    r: Dict[str, int] = {}
    for va in agree:
        r[hk_f[va].method] = r.get(hk_f[va].method, 0) + 1
    return r


def merge(hk: Result, oo: Result, img: Optional[Image] = None) -> Tuple[Result, List[str]]:
    """hk21x's names, plus OOVPA names the tables did not find. A
    disagreement (one address two names, one name two addresses) names
    neither and goes to the report."""
    out = Result(hk.build, hk.tables + oo.tables)
    out.data = dict(hk.data)
    out.ambiguous = list(hk.ambiguous)
    report: List[str] = []
    hk_f = dict(hk.matches)
    oo_f = dict(oo.matches)
    hk_by = {plain(m.name): va for va, m in hk_f.items() if m.kind == "function"}
    oo_by = {plain(m.name): va for va, m in oo_f.items()}
    drop_va = set()
    for va, m in hk_f.items():
        o = oo_f.get(va)
        if o is not None and m.kind == "function" and plain(o.name) != plain(m.name):
            report.append("0x%X: hk21x says %s, OOVPA says %s; named by neither" % (va, m.name, o.name))
            drop_va.add(va)
    for n, va in hk_by.items():
        ova = oo_by.get(n)
        if ova is not None and ova != va:
            if _thunk_to(img, va, ova) or _thunk_to(img, ova, va):
                continue  # a linker thunk and its body: the tables name the thunk
            report.append("%s: hk21x at 0x%X, OOVPA at 0x%X; named by neither" % (hk_f[va].name, va, ova))
            drop_va.add(va)
            drop_va.add(ova)
    for va, m in hk_f.items():
        if va not in drop_va:
            out.matches[va] = m
    for va, o in oo_f.items():
        if va in drop_va or va in out.matches:
            continue
        if plain(o.name) in hk_by:
            continue
        out.matches[va] = o
    out.report = hk.report + report
    out.missing = hk.missing
    out.drift = list(hk.drift)
    # a convention is a fact about the address, whichever name survives
    for src in (hk.conventions, oo.conventions):
        for va, c in src.items():
            d = out.conventions.setdefault(va, {})
            for k, v in c.items():
                d.setdefault(k, v)
    return out, report


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.xdk.oovpa_match", description=__doc__.split("\n")[1])
    ap.add_argument("xbe")
    ap.add_argument("--json", default=None)
    ap.add_argument("--compare", action="store_true",
                    help="also run the hk21x tables and report agreement")
    ap.add_argument("--build", type=int, default=None, help="hk21x table build for --compare")
    a = ap.parse_args(argv)
    img = Image.from_xbe(a.xbe)
    oo = match_oovpa(img)
    out = oo.to_dict()
    out["licence"] = LICENCE + "-derived (XbSymbolDatabase)"
    print("%s: OOVPA named %d functions, %d data, %d ambiguous (names are %s-derived)" % (
        os.path.basename(a.xbe), len(oo.matches), len(oo.data), len(oo.ambiguous), LICENCE))
    for line in oo.report + oo.ambiguous:
        print("  " + line)
    if a.compare:
        from tools.xdk.match import match_image
        img.sweep()
        hk = match_image(img, a.build)
        c = compare(hk, oo, img)
        out["compare"] = c
        print("  vs hk21x %d: %d agree %s, %d thunk/body pairs, %d name differs, "
              "%d address differs, %d hk21x only, %d OOVPA only" % (
                  hk.build, c["agree"], c["agree_by_method"], len(c["agree_thunk"]),
                  len(c["name_differs"]),
                  len(c["address_differs"]), c["hk21x_only"], c["oovpa_only"]))
        for line in c["name_differs"] + c["address_differs"]:
            print("    " + line)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(out, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
