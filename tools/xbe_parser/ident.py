"""
What an XBE was built with, from the XBE alone: the XDK build of each library
it links, and the engines and middleware whose markers it carries.

Used by the XBE report (python -m tools.xbe_parser game.xbe, its "XDK and
middleware" part and the "xdk" / "middleware" keys of --json).

XDK
    The XBE's library table: one entry per statically linked XDK library
    (XAPILIB, D3D8, DSOUND, XNET, ...), each with its build and flags (QFE
    number in bits 0-12, approved in 13-14, debug in 15). The title's XDK
    is the XAPI library's build: the header points at its entry; else the
    entry named XAPILIB; else the most common build. A title can mix builds
    (a QFE'd D3D8, an older XNET): `mixed` says so and every library keeps
    its own build.

Engines and middleware
    The markers in middleware.json: strings or a regex found in the XBE's
    bytes, or a section name prefix. An entry matches when `min` of its
    markers are found. Each entry carries a status, verified or unverified:
    an unverified one was never checked on a title that uses it, so its match
    is a lead to check by hand, and the report says so.

RenderWare
    When the title links RenderWare, its exact version (rwLIBRARYCURRENTVERSION)
    and whether the RW libraries are debug or release: tools/rw/version.py,
    the "renderware" key of --json. The RW catalogue (rw/, tools/rw) names the
    functions; this report only says which version to look for.

Disc files (--game-dir)
    Some engines are seen on the disc, not in the XBE: Unreal Engine 2
    packages (.u, .utx, .ukx, .usx, .uax, maps) start with the magic
    0x9E2A83C1 [unverified on an Xbox title: no Unreal Xbox title was at hand;
    the magic is the PC engine's]. Given a game folder, the files' first
    eight bytes are read and package files counted with their file version.

Adapted from Xrecomp's tools/xbe_ident (MisterAlex95/Xrecomp 2127f534, MIT,
(c) 2026 sp00nz and the XRecomp Android contributors): xdk_of's rules and the
marker idea are theirs; the section markers, regex markers, statuses and the
disc scan are added here. Nothing from the XBE is stored: the result holds
names, numbers and the markers (our own strings) that matched.
"""

import collections
import json
import os
import re
import struct
from typing import Dict, List, Optional

MIDDLEWARE_JSON = os.path.join(os.path.dirname(os.path.abspath(__file__)), "middleware.json")

# XBE_LIBRARYVERSION flags
QFE_MASK = 0x1FFF
APPROVED_SHIFT = 13
APPROVED_MASK = 0x3
DEBUG_FLAG = 0x8000

# Unreal package magic, little-endian on disc
UNREAL_MAGIC = 0x9E2A83C1


def load_table(path: str = MIDDLEWARE_JSON) -> List[dict]:
    with open(path, encoding="utf-8") as f:
        table = json.load(f)["middleware"]
    for e in table:
        if e.get("status") not in ("verified", "unverified"):
            raise ValueError("middleware.json: %s: status must be verified or unverified" % e.get("name"))
        if not e.get("markers") or not 1 <= e.get("min", 1) <= len(e["markers"]):
            raise ValueError("middleware.json: %s: min must be 1..len(markers)" % e.get("name"))
        for m in e["markers"]:
            if len(m) != 1 or next(iter(m)) not in ("string", "regex", "section"):
                raise ValueError("middleware.json: %s: a marker is one of string, regex, section"
                                 % e.get("name"))
    return table


def _lib_at(xbe, va: int):
    """The library table entry at a header VA (the kernel / XAPI pointers), or None."""
    h = xbe.header
    if not va or not h.library_versions_addr:
        return None
    i, r = divmod(va - h.library_versions_addr, 16)
    if r or not 0 <= i < len(xbe.libraries):
        return None
    return xbe.libraries[i]


def library_entry(lib) -> dict:
    return {
        "name": lib.name,
        "version": "%d.%d.%d" % (lib.major, lib.minor, lib.build),
        "build": lib.build,
        "qfe": lib.flags & QFE_MASK,
        "approved": (lib.flags >> APPROVED_SHIFT) & APPROVED_MASK,
        "debug": bool(lib.flags & DEBUG_FLAG),
    }


def xdk_of(xbe) -> dict:
    """{"build", "source", "mixed", "qfe", "debug", "libraries": [entry...],
    "builds": {build: [names]}}; build 0 when the table is empty."""
    libs = xbe.libraries
    out = {"build": 0, "source": "none", "mixed": False, "qfe": 0, "debug": False,
           "libraries": [library_entry(l) for l in libs], "builds": {}}
    if not libs:
        return out
    xapi, source = _lib_at(xbe, xbe.header.xapi_library_version_addr), "header"
    if xapi is None:
        xapi = next((l for l in libs if l.name.upper() == "XAPILIB"), None)
        source = "XAPILIB"
    if xapi is None:
        build = collections.Counter(l.build for l in libs).most_common(1)[0][0]
        xapi = next(l for l in libs if l.build == build)
        source = "most common"
    builds: Dict[int, List[str]] = {}
    for l in libs:
        builds.setdefault(l.build, []).append(l.name)
    out.update(build=xapi.build, source=source, mixed=len(builds) > 1,
               qfe=xapi.flags & QFE_MASK, debug=bool(xapi.flags & DEBUG_FLAG),
               builds={b: builds[b] for b in sorted(builds)})
    return out


def _marker_hits(m: dict, data: bytes, section_names: List[str]) -> Optional[dict]:
    """What one marker found, or None."""
    if "string" in m:
        s = m["string"]
        return {"string": s} if data.find(s.encode("ascii")) >= 0 else None
    if "section" in m:
        p = m["section"]
        names = sorted({n for n in section_names if n.startswith(p)})
        return {"section": p, "found": names} if names else None
    rx = re.compile(m["regex"].encode("ascii"))
    found = rx.findall(data)
    if not found:
        return None
    hit = {"regex": m["regex"], "count": len(found)}
    if rx.groups:
        hit["versions"] = sorted({f.decode("ascii", "replace") if isinstance(f, bytes)
                                  else f[0].decode("ascii", "replace") for f in found})
    return hit


def middleware_in(data: bytes, section_names: List[str], table: Optional[List[dict]] = None) -> List[dict]:
    """[{"name", "kind", "status", "evidence", "markers": [hit...]}] for every
    entry of the table with at least `min` markers found."""
    out = []
    for e in table if table is not None else load_table():
        hits = [h for h in (_marker_hits(m, data, section_names) for m in e["markers"]) if h]
        if len(hits) >= e.get("min", 1):
            out.append({"name": e["name"], "kind": e["kind"], "status": e["status"],
                        "evidence": e.get("evidence", ""), "markers": hits})
    return out


def scan_game_dir(root: str, max_files: int = 20000) -> dict:
    """Disc-file markers under a game folder: Unreal packages (first four
    bytes 0x9E2A83C1, then the file version and licensee as u16). Reads the
    first eight bytes of at most max_files files."""
    pkgs = 0
    versions = collections.Counter()
    examples: List[str] = []
    seen = 0
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for fn in sorted(filenames):
            if seen >= max_files:
                break
            seen += 1
            p = os.path.join(dirpath, fn)
            try:
                with open(p, "rb") as f:
                    head = f.read(8)
            except OSError:
                continue
            if len(head) < 8 or struct.unpack_from("<I", head)[0] != UNREAL_MAGIC:
                continue
            ver, lic = struct.unpack_from("<HH", head, 4)
            pkgs += 1
            versions["%d/%d" % (ver, lic)] += 1
            if len(examples) < 5:
                examples.append(os.path.relpath(p, root))
    found = []
    if pkgs:
        found.append({"name": "Unreal Engine (packages)", "kind": "engine", "status": "unverified",
                      "evidence": "package magic 0x9E2A83C1 at the start of disc files; "
                                  "file version/licensee: " + ", ".join(
                                      "%s x%d" % kv for kv in sorted(versions.items())),
                      "files": pkgs, "examples": examples})
    return {"root": root, "files_read": seen, "truncated": seen >= max_files, "found": found}


def identify(xbe, game_dir: Optional[str] = None, table: Optional[List[dict]] = None) -> dict:
    """The report's XDK and middleware parts for a parsed XBE (XBEParser.parse())."""
    names = [s.name for s in xbe.sections]
    out = {"xdk": xdk_of(xbe), "middleware": middleware_in(xbe.raw_data, names, table)}
    # RenderWare's exact version and library kind (tools/rw/version.py; the catalogue is rw/)
    from tools.rw.version import detect_xbe
    out["renderware"] = detect_xbe(xbe)
    if game_dir:
        out["game_dir"] = scan_game_dir(game_dir)
    return out


def _marker_text(h: dict) -> str:
    if "string" in h:
        return '"%s"' % h["string"]
    if "section" in h:
        return "sections " + " ".join(h["found"])
    t = "/%s/ x%d" % (h["regex"], h["count"])
    if h.get("versions"):
        t += " (" + ", ".join(h["versions"]) + ")"
    return t


def format_report(r: dict) -> List[str]:
    """Lines for the printed report."""
    x = r["xdk"]
    lines = []
    if x["build"]:
        lines.append("  XDK %d (from %s)%s%s%s" % (
            x["build"], x["source"], ", QFE %d" % x["qfe"] if x["qfe"] else "",
            ", debug libraries" if x["debug"] else "",
            ", mixed builds" if x["mixed"] else ""))
    else:
        lines.append("  XDK unknown (no library table)")
    for l in x["libraries"]:
        extra = []
        if l["qfe"]:
            extra.append("QFE %d" % l["qfe"])
        if l["debug"]:
            extra.append("debug")
        lines.append("    %-9s %5d  %s" % (l["name"], l["build"], ", ".join(extra)))
    if not r["middleware"]:
        lines.append("  Middleware: none of the known markers")
    for m in r["middleware"]:
        lines.append("  %s %s [%s]: %s" % (m["kind"], m["name"], m["status"],
                                           "; ".join(_marker_text(h) for h in m["markers"])))
        if m["status"] == "unverified":
            lines.append("    unverified: these markers were never checked on a title that uses it")
    rw = r.get("renderware")
    if rw:
        lines.append("  RenderWare %s, %s libraries [%s]%s" % (
            rw["version"] or "version unknown", "debug" if rw["debug"] else "release", rw["status"],
            "" if rw["id_agrees"] is not False else "; the $Id tags disagree"))
        lines.append("    name its functions from the catalogue: python -m tools.rw scan XBE "
                     "--json rw.json --tsv rw_names.tsv (tools/rw)")
    g = r.get("game_dir")
    if g:
        lines.append("  Game folder %s: %d files read%s" % (
            g["root"], g["files_read"], " (stopped at the limit)" if g["truncated"] else ""))
        for m in g["found"]:
            lines.append("  %s %s [%s]: %d files, %s" % (m["kind"], m["name"], m["status"],
                                                        m["files"], m["evidence"]))
        if not g["found"]:
            lines.append("    no disc-file markers")
    return lines
