"""
Read XbSymbolDatabase's OOVPA signatures as text.

The database (third_party/XbSymbolDatabase, Cxbx-Reloaded commit 20eced5) is
C: signatures are macros in .inl files (OOVPA_SIG_HEADER_*, OOVPA_SIG_MATCH,
OV_MATCH, XREF_ENTRY, and the older OOVPA_XREF/OOVPA_NO_XREF with {off, val}
pairs), registered per library in *_OOVPA.c (REGISTER_OOVPAS*, SYM_FUN,
SYM_FUN_LTCG, SYM_SIG). This reads them without compiling or running
anything: comments are stripped, a small preprocessor handles the #if 0/1,
#ifdef/#ifndef (nothing is defined) and #define aliases the files use, and
the macros are parsed with balanced parentheses.

The data is ODbL-1.0 (third_party/XbSymbolDatabase/NOTICE.md). What this
returns, and every name found with it, stays ODbL-1.0-derived.
"""

import os
import re
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

DB_DIR = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..",
                                       "third_party", "XbSymbolDatabase"))
LICENCE = "ODbL-1.0"

SCAN_AUTO = 2
SCAN_MANUAL = 1


@dataclass
class Oovpa:
    """One revision of a signature: xref entries then (offset, byte) pairs."""
    name: str       # struct name without the version
    version: int
    detect: int = 0
    xrefs: List[Tuple[int, str]] = field(default_factory=list)  # (offset, XREF_ name)
    pairs: List[Tuple[int, int]] = field(default_factory=list)  # (offset, byte)
    dummy: bool = False

    def span(self) -> int:
        """Bytes the signature reads from its start."""
        m = 0
        for o, _v in self.pairs:
            m = max(m, o + 1)
        for o, _x in self.xrefs:
            m = max(m, o + 4)
        return m


@dataclass
class Symbol:
    """A registered symbol: its xref slot and revisions by version."""
    xref: str          # XREF_ name of the symbol's own slot
    name: str          # plain name (without prefix, stack or LTCG suffix)
    full: str          # the name the C library reports (with suffixes)
    kind: str          # function, variable, internal
    scan: int          # SCAN_AUTO | SCAN_MANUAL
    revisions: List[Tuple[int, Optional[Oovpa]]] = field(default_factory=list)


@dataclass
class Table:
    name: str          # e.g. D3D8_OOVPA
    symbols: List[Symbol] = field(default_factory=list)


# -- text handling ---------------------------------------------------------------

def strip_comments(s: str) -> str:
    """// and /* */ comments out, newlines kept; a /* inside a // comment or
    a string does not open a block."""
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "/" and s.startswith("//", i):
            j = s.find("\n", i)
            i = n if j < 0 else j
        elif c == "/" and s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * s.count("\n", i, j))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and s[j] != c and s[j] != "\n":
                j += 2 if s[j] == "\\" else 1
            out.append(s[i:j + 1])
            i = j + 1
        else:
            j = i
            while j < n and s[j] not in "/\"'":
                j += 1
            if j == i:
                j += 1
            out.append(s[i:j])
            i = j
    return "".join(out)


def preprocess(path: str, defines: Dict[str, str], seen=None) -> str:
    """Comments out, #if branches chosen, #include "x.inl" inlined, simple
    #define NAME VALUE collected into defines (used as struct aliases)."""
    seen = seen if seen is not None else set()
    with open(path, encoding="utf-8", errors="replace") as f:
        text = strip_comments(f.read())
    # join continued lines
    text = re.sub(r"\\\n", " ", text)
    out = []
    stack: List[Tuple[bool, bool]] = []  # (active, taken)
    active = True
    for line in text.split("\n"):
        t = line.strip()
        if t.startswith("#"):
            d = t[1:].strip()
            word = d.split()[0] if d.split() else ""
            rest = d[len(word):].strip()
            if word in ("if", "ifdef", "ifndef"):
                if word == "if":
                    cond = rest not in ("0",) and not rest.startswith("0 ")
                    try:
                        cond = bool(int(rest.split()[0], 0))
                    except (ValueError, IndexError):
                        cond = False
                elif word == "ifdef":
                    cond = rest.split()[0] in defines
                else:
                    cond = rest.split()[0] not in defines
                stack.append((active, cond))
                active = active and cond
            elif word == "else":
                parent, taken = stack[-1]
                stack[-1] = (parent, True)
                active = parent and not taken
            elif word == "elif":
                parent, taken = stack[-1]
                active = False  # the files use none we need
                stack[-1] = (parent, True)
            elif word == "endif":
                active = stack.pop()[0]
            elif active and word == "define":
                parts = rest.split(None, 1)
                if parts and "(" not in parts[0]:
                    defines[parts[0]] = parts[1].strip() if len(parts) > 1 else ""
                elif parts:
                    defines[parts[0].split("(")[0]] = rest
            elif active and word == "include":
                m = re.match(r'"([^"]+)"', rest)
                if m and m.group(1).endswith(".inl"):
                    p = os.path.join(os.path.dirname(path), m.group(1))
                    if p not in seen and os.path.exists(p):
                        seen.add(p)
                        out.append(preprocess(p, defines, seen))
            continue
        if active:
            out.append(line)
    return "\n".join(out)


def _balanced(s: str, i: int, open_ch: str = "(", close_ch: str = ")") -> int:
    """Index just past the bracket closing the one at s[i]."""
    depth = 0
    while i < len(s):
        c = s[i]
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ValueError("unbalanced")


def split_args(s: str) -> List[str]:
    """Top-level comma split."""
    out, depth, cur = [], 0, []
    for c in s:
        if c in "({":
            depth += 1
        elif c in ")}":
            depth -= 1
        if c == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
    if "".join(cur).strip():
        out.append("".join(cur).strip())
    return out


def _int(s: str, consts: Dict[str, str]) -> int:
    s = s.strip()
    # character literals: 'J'
    s = re.sub(r"'(\\?.)'", lambda m: str(ord(m.group(1)[-1])), s)
    s = re.sub(r"\b([A-Za-z_]\w*)\b", lambda m: consts.get(m.group(1), m.group(1)), s)
    if not re.fullmatch(r"[0-9a-fA-FxX+\-*() ]+", s):
        raise ValueError("not a number: %r" % s)
    # only integers, + - * and parentheses: evaluate without eval()
    return _arith(s.replace(" ", ""))


def _arith(s: str) -> int:
    pos = 0

    def num():
        nonlocal pos
        if s[pos] == "(":
            pos += 1
            v = expr()
            pos += 1
            return v
        if s[pos] == "-":
            pos += 1
            return -num()
        m = re.match(r"0[xX][0-9a-fA-F]+|\d+", s[pos:])
        pos += len(m.group(0))
        return int(m.group(0), 0)

    def term():
        nonlocal pos
        v = num()
        while pos < len(s) and s[pos] == "*":
            pos += 1
            v *= num()
        return v

    def expr():
        nonlocal pos
        v = term()
        while pos < len(s) and s[pos] in "+-":
            op = s[pos]
            pos += 1
            v = v + term() if op == "+" else v - term()
        return v

    return expr()


_XREF_COUNT = {"XRefZero": 0, "XRefOne": 1, "XRefTwo": 2, "XRefThree": 3, "XRefFour": 4}
_DETECT = {"DetectDefault": 0, "DetectFirst": 1, "DetectSecond": 2, "DetectThird": 3,
           "DetectFourth": 4}


def _entries(body: str, consts) -> Tuple[List[Tuple[int, str]], List[Tuple[int, int]]]:
    xrefs, pairs = [], []
    i = 0
    while i < len(body):
        m = re.compile(r"XREF_ENTRY\s*\(|OV_MATCH\s*\(|\{").search(body, i)
        if not m:
            break
        if m.group(0) == "{":
            end = _balanced(body, m.start(), "{", "}")
            a = split_args(body[m.start() + 1:end - 1])
            if len(a) == 2:
                pairs.append((_int(a[0], consts), _int(a[1], consts) & 0xFF))
            i = end
            continue
        end = _balanced(body, m.end() - 1)
        a = split_args(body[m.end():end - 1])
        if m.group(0).startswith("XREF_ENTRY"):
            xrefs.append((_int(a[0], consts), a[1].strip()))
        else:
            off = _int(a[0], consts)
            for k, v in enumerate(a[1:]):
                pairs.append((off + k, _int(v, consts) & 0xFF))
        i = end
    return xrefs, pairs


_HEADER = re.compile(r"\b(OOVPA_SIG_HEADER_(?:NO_XREF_DETECT|XREF_DETECT|XREF_EXTEND|NO_XREF|XREF)"
                     r"|OOVPA_(?:NO_XREF_DETECT|XREF_DETECT|XREF_EXTEND|NO_XREF|XREF))\s*\(")


def parse_signatures(text: str, consts: Dict[str, str],
                     skipped: Optional[List[str]] = None) -> Dict[str, Oovpa]:
    """struct name (Name_Version) -> Oovpa."""
    out: Dict[str, Oovpa] = {}
    i = 0
    while True:
        m = _HEADER.search(text, i)
        if not m:
            break
        macro = m.group(1)
        end = _balanced(text, m.end() - 1)
        a = split_args(text[m.end():end - 1])
        name, version = a[0], _int(a[1], consts)
        o = Oovpa(name, version)
        sig_style = macro.startswith("OOVPA_SIG_HEADER")
        rest = a[2:] if sig_style else a[3:]  # old style carries Count first
        if "NO_XREF" not in macro and rest:
            rest = rest[1:]  # XRefCount: implied by the XREF_ENTRY list
        if "DETECT" in macro or "EXTEND" in macro:
            if rest:
                o.detect = _DETECT.get(rest[-1].strip(), 0)
        j = end
        if sig_style:
            n = re.compile(r"OOVPA_SIG_MATCH(_DUMMY)?\s*\(").search(text, j)
            bend = _balanced(text, n.end() - 1)
            body = None if n.group(1) else text[n.end():bend - 1]
        else:
            b = text.index("{", j)
            bend = _balanced(text, b, "{", "}")
            body = text[b + 1:bend - 1]
        i = bend
        if body is None:
            o.dummy = True
        else:
            try:
                o.xrefs, o.pairs = _entries(body, consts)
            except ValueError as e:
                # a value the reader cannot evaluate: leave the revision out
                if skipped is not None:
                    skipped.append("%s_%d: %s" % (name, version, e))
                continue
        out["%s_%d" % (name, version)] = o
    return out


# -- registration --------------------------------------------------------------

def _param_tokens(params: str) -> str:
    """PARAMS(PARAM(eax, x), PARAM(psh, y), ...) -> the LTCG name suffix."""
    m = re.match(r"PARAMS\s*\((.*)\)\s*$", params.strip(), re.S)
    if not m:
        return ""
    r = ""
    for idx, p in enumerate(split_args(m.group(1)), 1):
        pm = re.match(r"PARAM1?\s*\(\s*(\w+)", p)
        if not pm:
            continue
        reg = pm.group(1)
        if reg in ("psh", "psh2", "void"):
            continue
        r += "_%s%d" % (reg.lstrip("_"), idx)
    return r


def _stack(s: str) -> str:
    m = re.match(r"STACK\s*\((.*)\)\s*$", s.strip(), re.S)
    v = m.group(1).strip() if m else ""
    return "_" + v if v else ""


def _symbol_info(info: str) -> Tuple[str, str, str]:
    """(plain name, full name, kind) of SYM_FUN/SYM_FUN_ALT/SYM_FUN_LTCG/SYM_INT/SYM_VAR."""
    info = info.strip()
    if info.startswith("(") and info.endswith(")"):
        info = info[1:-1].strip()
    m = re.match(r"(SYM_\w+)\s*\(", info)
    macro = m.group(1)
    end = _balanced(info, m.end() - 1)
    a = split_args(info[m.end():end - 1])
    name = a[0]
    if macro == "SYM_INT":
        return name, name, "internal"
    if macro == "SYM_VAR":
        return name, name, "variable"
    if macro == "SYM_FUN":
        return name, name + _stack(a[2]), "function"
    if macro == "SYM_FUN_ALT":
        suffix = re.sub(r"^SUFFIX\s*\((.*)\)$", r"\1", a[1].strip())
        return name, name + _stack(a[3]) + suffix, "function"
    if macro == "SYM_FUN_LTCG":
        return name, name + _stack(a[2]) + "__LTCG" + _param_tokens(a[3]), "function"
    raise ValueError(macro)


_REG = re.compile(r"\b(REGISTER_OOVPAS\w*)\s*\(")


def parse_tables(text: str, defines: Dict[str, str], sigs: Dict[str, Oovpa]) -> Dict[str, Table]:
    # wrapper macros: REGISTER_OOVPAS_D3D(Symbol, ...) -> REGISTER_OOVPAS_PREFIX(D3D, ...)
    wrappers: Dict[str, Tuple[str, str]] = {}
    for k, v in defines.items():
        m = re.match(r"REGISTER_OOVPAS_\w+\s*\(.*?\)\s*(REGISTER_OOVPAS(?:_M|_C)?_PREFIX)\s*\(\s*(\w+)", v)
        if k.startswith("REGISTER_OOVPAS") and m:
            wrappers[k] = (m.group(1).replace("_PREFIX", ""), m.group(2))
    tables: Dict[str, Table] = {}
    for tm in re.finditer(r"static\s+OOVPATable\s+(\w+)_Table\s*\[\s*\]\s*=\s*\{", text):
        tname = tm.group(1)
        tend = _balanced(text, tm.end() - 1, "{", "}")
        body = text[tm.end():tend - 1]
        table = Table(tname)
        for rm in _REG.finditer(body):
            macro = rm.group(1)
            end = _balanced(body, rm.end() - 1)
            a = split_args(body[rm.end():end - 1])
            prefix = ""
            if macro in wrappers:
                macro, prefix = wrappers[macro]
            elif macro.endswith("_PREFIX"):
                prefix = a[0]
                a = a[1:]
                macro = macro[:-len("_PREFIX")]
            scan = {"REGISTER_OOVPAS": SCAN_AUTO, "REGISTER_OOVPAS_M": SCAN_MANUAL,
                    "REGISTER_OOVPAS_C": SCAN_AUTO | SCAN_MANUAL}.get(macro, SCAN_AUTO)
            name, full, kind = _symbol_info(a[0])
            xref = "XREF_" + (prefix + "_" if prefix else "") + name
            sym = Symbol(xref, name, full, kind, scan)
            for sa in a[1:]:
                sm = re.match(r"SYM_SIG\s*\((.*)\)\s*$", sa.strip(), re.S)
                vs = split_args(sm.group(1)) if sm else [sa]
                for v in vs:
                    ver = _int(v, {})
                    key = "%s_%d" % (full, ver)
                    seen = set()
                    while key not in sigs and key in defines and key not in seen:
                        seen.add(key)
                        key = defines[key].strip()
                    sym.revisions.append((ver, sigs.get(key)))
            table.symbols.append(sym)
        tables[tname] = table
    return tables


def kernel_xrefs(db_dir: str = DB_DIR) -> Dict[str, int]:
    """XREF_KT_* name -> kernel ordinal (the enum starts at 1, in order)."""
    p = os.path.join(db_dir, "include", "xref", "list_xref.h")
    r: Dict[str, int] = {}
    with open(p, encoding="utf-8", errors="replace") as f:
        text = strip_comments(f.read())
    n = 0
    for m in re.finditer(r"\b(XREF_KT_\w+)\s*(=\s*(\w+))?\s*,", text):
        n = int(m.group(3), 0) if m.group(3) else n + 1
        r[m.group(1)] = n
    return r


def load(db_dir: str = DB_DIR, skipped: Optional[List[str]] = None) -> Dict[str, Table]:
    """Every table of the database, by name (D3D8_OOVPA, DSound_OOVPA, ...).
    Revisions the reader cannot evaluate are listed in skipped."""
    src = os.path.join(db_dir, "src", "OOVPADatabase")
    # a few OV_MATCH bytes name a kernel xref: in C that is the enum value,
    # which for the kernel block is the export ordinal
    consts = {k: str(v) for k, v in kernel_xrefs(db_dir).items()}
    tables: Dict[str, Table] = {}
    for fn in sorted(os.listdir(src)):
        if not fn.endswith("_OOVPA.c"):
            continue
        defines: Dict[str, str] = {}
        text = preprocess(os.path.join(src, fn), defines)
        sigs = parse_signatures(text, consts, skipped)
        tables.update(parse_tables(text, defines, sigs))
    return tables
