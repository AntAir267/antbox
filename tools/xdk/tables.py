"""
Reading and writing XDK signature tables in hk21x's format.

The format and its writer follow hk21x/XboxXBERecomp tools/symbols/main.cpp
(commit db977b4, MIT, (c) 2026 TGP482; see xdk/NOTICE): ReadSig, ReadCalls,
WriteSig, WriteCalls, SigFileText. Keeping the text identical means a table
AntBox signs reads back in hk21x's tool and the other way round.

xdk/SOURCES.toml says where each table came from and whether it was checked
on a title of that build; the matcher lowers its confidence for the rest.
"""

import os
from dataclasses import dataclass, field
from typing import Dict, List, Optional

try:
    import tomllib
except ImportError:  # Python < 3.11
    tomllib = None

from .image import REGS

XDK_DIR = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "xdk"))


@dataclass
class Sig:
    len: int = 0
    hash: int = 0
    calls: List["Sig"] = field(default_factory=list)
    leaf: bool = True      # callees not recorded
    deep: bool = False     # lookalikes exist: check the callees' callees
    sec: str = ""
    count: int = 1
    nth: int = 0
    xtlid: int = 0
    k: List[int] = field(default_factory=list)
    ret: List[int] = field(default_factory=list)
    regs: int = 0
    shape: bool = False


@dataclass
class DataRef:
    in_: str = ""
    insn: int = 0
    imm: bool = False
    xtlid: int = 0
    # Offsets of the dwords read in turn from the operand's address, for
    # data behind a table (XPP_GamepadType = [0x0, 0x4]: the table's first
    # entry, then the record's second dword). Empty: the operand itself.
    deref: List[int] = field(default_factory=list)


@dataclass
class SigFile:
    symbols: Dict[str, Sig] = field(default_factory=dict)
    anchors: Dict[str, Sig] = field(default_factory=dict)
    data: Dict[str, DataRef] = field(default_factory=dict)
    names: set = field(default_factory=set)


def _load_toml(path: str) -> dict:
    if tomllib is None:
        raise RuntimeError("tools.xdk needs Python 3.11+ (tomllib)")
    with open(path, "rb") as f:
        return tomllib.load(f)


def _read_calls(a, s: Sig) -> None:
    for e in a:
        if not isinstance(e, list) or len(e) < 2:
            continue
        k = Sig(len=int(e[0]), hash=int(str(e[1]), 0))
        if len(e) > 2 and isinstance(e[2], list):
            k.leaf = False
            _read_calls(e[2], k)
        s.calls.append(k)


def read_sig(t: dict) -> Sig:
    s = Sig()
    s.len = int(t.get("len", 0))
    s.hash = int(str(t.get("hash", "0")), 0)
    s.count = int(t.get("count", 1))
    s.nth = int(t.get("nth", 0))
    s.leaf = False
    s.deep = bool(t.get("deep", False))
    s.sec = t.get("sec", "")
    s.xtlid = int(t.get("xtlid", 0))
    if isinstance(t.get("calls"), list):
        _read_calls(t["calls"], s)
    s.k = [int(v) for v in t.get("k", [])]
    r = t.get("ret")
    if isinstance(r, list):
        s.ret = [int(v) for v in r]
    elif r is not None:
        s.ret = [int(r)]
    if isinstance(t.get("regs"), list):
        s.shape = True
        for e in t["regs"]:
            if e in REGS:
                s.regs |= 1 << REGS.index(e)
    return s


def load_sigs(path: str) -> SigFile:
    t = _load_toml(path)
    f = SigFile()
    for key, out in (("symbols", f.symbols), ("anchors", f.anchors)):
        for k, v in t.get(key, {}).items():
            out[k] = read_sig(v) if isinstance(v, dict) else Sig()
            if key == "symbols":
                f.names.add(k)
    for k, v in t.get("data", {}).items():
        d = DataRef()
        if isinstance(v, dict):
            d.in_ = v.get("in", "")
            d.insn = int(v.get("insn", 0))
            d.imm = v.get("op", "") == "imm"
            d.xtlid = int(v.get("xtlid", 0))
            d.deref = [int(str(o), 0) for o in v.get("deref", [])]
        f.data[k] = d
    return f


def hx(v: int) -> str:
    return "0x%X" % v


def write_calls(s: Sig) -> str:
    r = "["
    for i, c in enumerate(s.calls):
        r += (", [" if i else "[") + hx(c.len) + ', "' + hx(c.hash) + '"'
        if not c.leaf:
            r += ", " + write_calls(c)
        r += "]"
    return r + "]"


def write_sig(s: Sig) -> str:
    if not s.len:
        return "{xtlid = " + hx(s.xtlid) + "}" if s.xtlid else "{}"
    r = '{sec = "' + s.sec + '", len = ' + hx(s.len) + ', hash = "' + hx(s.hash) + '"'
    if s.xtlid:
        r += ", xtlid = " + hx(s.xtlid)
    if s.count > 1:
        r += ", count = %d, nth = %d" % (s.count, s.nth)
    if s.deep:
        r += ", deep = true"
    if s.calls:
        r += ", calls = " + write_calls(s)

    def lst(key, v, is_hex):
        nonlocal r
        if not v:
            return
        br = is_hex or len(v) > 1
        r += ", " + key + " = " + ("[" if br else "")
        r += ", ".join(hx(x) if is_hex else str(x) for x in v)
        r += "]" if br else ""

    lst("k", s.k, True)
    lst("ret", s.ret, False)
    if s.shape:
        r += ", regs = [" + ", ".join('"%s"' % REGS[i] for i in range(8) if s.regs >> i & 1) + "]"
    return r + "}"


def write_data(d: DataRef) -> str:
    e = ""
    if d.in_:
        e = 'in = "%s", insn = %d, op = "%s"' % (d.in_, d.insn, "imm" if d.imm else "disp")
        if d.deref:
            e += ", deref = [" + ", ".join(hx(o) for o in d.deref) + "]"
    if d.xtlid:
        e += (", " if e else "") + "xtlid = " + hx(d.xtlid)
    return "{" + e + "}"


HEADER = (
    "# XDK library signatures read by xbe_symbols, written by xbe_symbols in sign mode. No library bytes stored.\n"
    "# [symbols] name = {sec, len, hash, calls, deep, count, nth}: hash of len bytes from the function start in\n"
    "# section sec, image addresses and rel32 targets masked; calls = [len, hash, calls] of each rel32 call or\n"
    "# jump target outside it, in order, two levels deep; deep = lookalikes exist, so the callees' callees must\n"
    "# match too; count and nth pick one of identical functions by link order; xtlid = its .XTLID export id,\n"
    "# used when the bytes match nothing. {} = no signature, stays 0.\n"
    "# k = its constants, sorted: immediates and displacements of instructions that do not use the stack, when\n"
    "# not an image address, a branch target or below 0x40; an address inside .text counts in a library section,\n"
    "# which holds no such pointer. ret = stack bytes its rets pop, regs = registers it reads before it writes\n"
    "# them. A function the bytes do not find is matched by k; ret and regs then show a changed convention.\n"
    "# [anchors] functions only used to find data. [data] in = function, insn = instruction index, op = operand,\n"
    "# xtlid = the id .XTLID lists the address under, used when in finds nothing.\n")


def sig_file_text(sf: SigFile, preamble: str = "") -> str:
    """The table as hk21x writes it; preamble lines (each starting with '#')
    go after the format header, for provenance."""
    s = HEADER + preamble
    s += "\n[symbols]\n"
    for n in sorted(sf.names):
        s += n + " = " + write_sig(sf.symbols.get(n, Sig())) + "\n"
    s += "\n[anchors]\n"
    for n in sorted(sf.anchors):
        s += n + " = " + write_sig(sf.anchors[n]) + "\n"
    s += "\n[data]\n"
    for n in sorted(sf.data):
        s += n + " = " + write_data(sf.data[n]) + "\n"
    return s


# -- where the tables came from ----------------------------------------------

@dataclass
class TableSource:
    build: int
    file: str          # relative to the xdk directory
    source: str
    commit: str
    verified: bool
    note: str = ""
    licence: str = "MIT"
    signed: str = "game"     # where the signatures were taken: a title ("game") or the libraries ("lib")
    checked: str = ""        # "lib": every entry was also matched against the build's libraries
    unverified: frozenset = frozenset()  # names that check found wrong or not unique: matched lower


def load_sources(xdk_dir: str = XDK_DIR) -> List[TableSource]:
    path = os.path.join(xdk_dir, "SOURCES.toml")
    if not os.path.exists(path):
        return []
    t = _load_toml(path)
    r = []
    for e in t.get("table", []):
        r.append(TableSource(int(e["build"]), e["file"], e.get("source", ""),
                             e.get("commit", ""), bool(e.get("verified", False)),
                             e.get("note", ""), e.get("licence", "MIT"),
                             e.get("signed", "game"), e.get("checked", ""),
                             frozenset(e.get("unverified", []))))
    return r


def tables_for(build: int, xdk_dir: str = XDK_DIR) -> List[TableSource]:
    """Signature tables of one build, primary first. A build directory with
    a signatures.toml that SOURCES.toml does not list still loads, unverified."""
    listed = [s for s in load_sources(xdk_dir) if s.build == build
              and s.file.endswith(".toml") and "signatures" in os.path.basename(s.file)]
    if not listed:
        p = os.path.join(str(build), "signatures.toml")
        if os.path.exists(os.path.join(xdk_dir, p)):
            listed = [TableSource(build, p, "unlisted", "", False)]
    return listed


def available_builds(xdk_dir: str = XDK_DIR) -> List[int]:
    r = []
    if not os.path.isdir(xdk_dir):
        return r
    for e in os.listdir(xdk_dir):
        if e.isdigit() and os.path.exists(os.path.join(xdk_dir, e, "signatures.toml")):
            r.append(int(e))
    return sorted(r)
