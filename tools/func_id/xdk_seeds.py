"""
XDK library names as seeds for function identification.

The XDK matchers (tools/xdk/match.py: hk21x's per-build tables; and
tools/xdk/oovpa_match.py: XbSymbolDatabase's OOVPAs, merged by
match_for_detector) name library functions by their masked bytes and
callees. A high-confidence name from them is better evidence than anything
func_id's own stages find, so it goes in first: the RenderWare, CRT and stub
stages leave a seeded address alone, and label propagation starts from it
(a function calling seeded D3D functions is game_render, as one calling into
the D3D section is).

Seeds come from one of:
  - the matcher run here on the XBE (--xdk-sigs, the same pass the
    disassembler's --xdk-sigs runs; --xdk-build picks the tables);
  - a saved result: tools.xdk.match --json or tools.xdk.oovpa_match --json
    ({"functions": {"0xVA": {name, lib, method, score}}}), or a plain
    {"0xVA": "name"} map of names checked by hand (taken as method "known").

Only matches at or above the confidence asked for are seeds (default high:
whole-body byte matches and .XTLID, tools/xdk/match.py's 0.92 and up).
Names found through the OOVPAs are ODbL-1.0-derived (third_party/
XbSymbolDatabase/NOTICE.md); func_id's output carries the method, so a
table made from it can say so.
"""

import json
from typing import Dict, Optional

# confidence levels, as tools.xdk.match.conf_label draws them
LEVELS = {"high": 0.92, "medium": 0.8, "low": 0.0}
KNOWN_CONFIDENCE = 0.95      # a hand-checked {va: name} map

# The C runtime's libraries: a name from one is a CRT function.
CRT_LIBS = {"LIBC", "LIBCMT", "LIBCP", "LIBCPMT", "LIBCMTD"}

# Library -> the category of a function that calls into it, for label
# propagation (as config.XDK_SECTION_CATEGORIES does by section).
LIB_CALLER_CATEGORY = {
    "D3D8": "game_render", "D3D8LTCG": "game_render", "D3DX8": "game_render",
    "XGRAPHC": "game_render", "XGRAPHCL": "game_render",
    "DSOUND": "game_audio", "XACTENG": "game_audio", "XACTENLT": "game_audio",
    "WMADEC": "game_audio",
    "XMV": "game_video", "WMVDEC": "game_video",
    "XNET": "game_network", "XNETS": "game_network", "XNETN": "game_network",
    "XONLINE": "game_network", "XONLINES": "game_network", "XONLINLS": "game_network",
}


def _seed(name: str, lib: str, method: str, confidence: float, source: str) -> dict:
    crt = lib.upper() in CRT_LIBS
    rw = lib == "RenderWare"     # tools.rw scan --json (the RW catalogue)
    return {
        "category": "crt" if crt else "rw_named" if rw else "xdk",
        "subcategory": lib,
        "name": name,
        "library": lib,
        "confidence": round(float(confidence), 3),
        "method": ("rw_" if rw else "xdk_") + method,
        "source": source,
    }


def from_result(res, min_confidence: float = LEVELS["high"]) -> Dict[int, dict]:
    """Seeds from a tools.xdk.match.Result (functions only)."""
    out = {}
    for va, m in res.matches.items():
        if m.kind != "function" or m.confidence < min_confidence:
            continue
        out[va] = _seed(m.name, m.lib, m.method, m.confidence, m.source)
    return out


def from_json(data, min_confidence: float = LEVELS["high"]) -> Dict[int, dict]:
    """Seeds from a saved matcher result or a plain {va: name} map."""
    out = {}
    funcs = data.get("functions") if isinstance(data, dict) and "functions" in data else None
    if funcs is None:
        if not isinstance(data, dict):
            raise ValueError("XDK names: want a matcher's --json output or a {\"0xVA\": \"name\"} map")
        for k, v in data.items():
            name = v.get("name") if isinstance(v, dict) else v
            if not name:
                continue
            out[int(k, 16) if isinstance(k, str) else int(k)] = _seed(
                name, (v.get("lib", "") if isinstance(v, dict) else ""), "known", KNOWN_CONFIDENCE, "hand")
        return out
    for k, v in funcs.items():
        if v.get("kind", "function") != "function":
            continue
        score = v.get("score")
        if score is None:
            score = LEVELS.get(v.get("confidence", "low"), 0.0)
        if score < min_confidence:
            continue
        out[int(k, 16)] = _seed(v["name"], v.get("lib", ""), v.get("method", "bytes"), score,
                                v.get("source", ""))
    return out


def load(path: str, min_confidence: float = LEVELS["high"]) -> Dict[int, dict]:
    with open(path, encoding="utf-8") as f:
        return from_json(json.load(f), min_confidence)


def run_rw(xbe_path: str, min_confidence: float = LEVELS["high"]) -> Dict[int, dict]:
    """Run the RenderWare catalogue (tools/rw) on the XBE: seeds from its
    names, category rw_named."""
    from tools.rw import catalogue, version
    from tools.xdk.image import Image
    img = Image.from_xbe(xbe_path)
    rw = version.detect_image(img)
    if not rw:
        return {}
    img.sweep()
    out = catalogue.scan(img, rw)
    return from_json(out, min_confidence)


def run_matcher(xbe_data: bytes, build: Optional[int] = None,
                min_confidence: float = LEVELS["high"]) -> Dict[int, dict]:
    """Run the XDK matchers on the XBE (tools.xdk.match.match_for_detector)."""
    from tools.xdk.match import match_for_detector
    return from_result(match_for_detector(xbe_data, build), min_confidence)


def in_functions(seeds: Dict[int, dict], functions) -> Dict[int, dict]:
    """The seeds that start a function of the list; the others are not
    functions to the disassembler (run it with --xdk-sigs to make them so)."""
    starts = {int(f["start"], 16) for f in functions}
    return {va: s for va, s in seeds.items() if va in starts}


def _plain(n: str) -> str:
    return n.lstrip("_").lower()


def compare_crt(seeds: Dict[int, dict], crt_results: Dict[int, dict]) -> dict:
    """Where the CRT byte patterns found something at a seeded address: the
    same name, or another (the seed is kept either way)."""
    agree, differ = 0, []
    for va, c in sorted(crt_results.items()):
        s = seeds.get(va)
        if s is None:
            continue
        if _plain(s["name"]) == _plain(c["name"]) or _plain(s["name"]).endswith(_plain(c["name"])):
            agree += 1
        else:
            differ.append("0x%08X: XDK %s, CRT pattern %s" % (va, s["name"], c["name"]))
    return {"agree": agree, "differ": differ}
