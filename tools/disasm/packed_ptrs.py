"""
Packed (unaligned) code-pointer tables in the XBE's data, as a report: never
seeds (sweep 2026-12-13 L225, D2 of the 2026-12-21 decisions).

    python -m tools.disasm.packed_ptrs game.xbe functions.json
        [--icall icall_targets.json] [--json report.json] [--top N]

The table passes (tools/disasm functions.py, code_ptrs.py) read data words at
dword-aligned offsets. A table of fixed-size records whose code pointer sits
at a byte offset off a dword boundary (packed structs; the MSVC CRT's x87
dispatch packs its handler pointers after variable-length names) is not read.
Scanning every byte offset finds those, and far more decoys: on DS2 a raw scan
found 10,740 runs whose words point into code, 35,179 of their targets in the
middle of a function. A false start inside a real function splits it, so this
pass only reports. A game accepts the entries it has checked into its own
seed configuration (tools/disasm --seed-functions); a target a run reaches is
added by the runtime's indirect-call feedback (tools/recomp/icall_feedback.py)
whatever this report says.

A run: 3 or more records of one size (4 to 32 bytes) in a data section whose
same field holds a word pointing into a code section, at least one of them
off a dword boundary (all-aligned runs are the aligned passes' business).
Each run is ranked by its evidence:
  - targets the runtime saw called (--icall, the feedback database): the
    strongest; an "unresolved" one is a call that already failed;
  - targets that are known function starts (a real table names functions);
  - code that names the table (a displacement or immediate inside it);
  - targets in no function that decode, 16-byte aligned after padding or
    a return: where the linker puts a function (alignment alone is not
    enough: round numbers such as 0x00130000 are common data);
  - against: targets inside a known function body, or bytes that do not
    decode.
`candidates` are the targets in no known function, at a boundary or seen at
run time, from runs with a positive score, no undecodable target and at least
half their targets confirmed: the entries for a game to review, not seeds.

The shape of a run (3+ records of 4 to 32 bytes, one word at least off a
dword boundary) is MisterAlex95/Xrecomp 47f489bd's packed-table pass (MIT);
its acceptance as function starts is not taken here (D2: report only).
"""

import argparse
import bisect
import json
import os
import struct
import sys
from typing import Dict, List, Optional

if __package__ in (None, ""):
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.code_ptrs import _Code, _functions, _inside, is_code, is_data  # noqa: E402
from tools.xbe_parser.xbe_parser import XBEParser  # noqa: E402

MIN_RECORDS = 3
MIN_STRIDE, MAX_STRIDE = 4, 32

# Evidence weights (per target unless noted). Report order only: nothing is
# accepted on a score.
W_OBSERVED = 4          # the runtime called it
W_START = 2             # a known function start
W_BOUNDARY = 1          # in no function, decodes, 16-aligned after padding
W_INSIDE = -3           # inside a known function body
W_NO_DECODE = -4        # not code
W_CODE_REF = 3          # per run: code names an address in the table
# A candidate comes from a run with a positive score, no target that fails
# to decode, and at least this share of its targets confirmed (known starts
# or runtime calls): a real table's other entries are functions too.
CANDIDATE_CONFIRMED = 0.5


def _words(raw: bytes, lo: int, hi: int) -> Dict[int, int]:
    """{byte offset: dword} for every offset whose dword is in [lo, hi)."""
    out = {}
    for phase in range(4):
        n = (len(raw) - phase) // 4
        if n <= 0:
            continue
        for k, (v,) in enumerate(struct.iter_unpack("<I", raw[phase:phase + 4 * n])):
            if lo <= v < hi:
                out[phase + 4 * k] = v
    return out


def _runs(hits: Dict[int, int], base_va: int) -> List[dict]:
    """Maximal fixed-stride runs of hits, smallest stride first; a run whose
    words all lie in one run already kept is dropped (stride 2S inside a
    stride-S run), but not one gathered from several (a stride-16 column
    across stride-4 runs)."""
    runs = []
    kept = []                               # word offsets of each kept run
    of = {}                                 # word offset -> indexes into kept
    offs = sorted(hits)
    for stride in range(MIN_STRIDE, MAX_STRIDE + 1):
        for o in offs:
            if o - stride in hits:
                continue                    # not the first record of its run
            n = 1
            while o + n * stride in hits:
                n += 1
            if n < MIN_RECORDS:
                continue
            entries = [o + k * stride for k in range(n)]
            if all((base_va + e) & 3 == 0 for e in entries):
                continue                    # all aligned: the aligned passes read it
            words = set(entries)
            if any(words <= kept[k] for k in of.get(o, ())):
                continue
            for e in entries:
                of.setdefault(e, []).append(len(kept))
            kept.append(words)
            runs.append({"va": base_va + o, "stride": stride, "records": n,
                         "words": [base_va + e for e in entries],
                         "targets": [hits[e] for e in entries]})
    return runs


def _code_refs(xbe, runs: List[dict]) -> None:
    """Each run's `code_refs` (at most 8): code addresses whose bytes hold a
    dword naming the table, from where its first record can start (the
    pointer field is at most stride - 4 bytes in) to its last word's end. A
    raw match of the code bytes, not a decoded displacement or immediate, so
    weaker evidence than its name suggests: one bonus per run, not per ref."""
    for r in runs:
        r["code_refs"] = []
    if not runs:
        return
    # a record cannot start before its section
    spans = sorted((max(r["va"] - (r["stride"] - 4), r["section_va"]), r["words"][-1] + 4, i)
                   for i, r in enumerate(runs))
    starts = [a for a, _, _ in spans]
    reach = []                              # the furthest end of spans[0..k]
    for _a, e, _i in spans:
        reach.append(max(e, reach[-1]) if reach else e)
    lo, hi = spans[0][0], reach[-1]
    for s in xbe.sections:
        if not is_code(s):
            continue
        raw = xbe.raw_data[s.raw_addr:s.raw_addr + min(s.raw_size, s.virtual_size or s.raw_size)]
        for off, v in sorted(_words(raw, lo, hi).items()):
            # every span starting at or before v that reaches past it
            k = bisect.bisect_right(starts, v) - 1
            while k >= 0 and reach[k] > v:
                a, e, i = spans[k]
                if v < e and len(runs[i]["code_refs"]) < 8:
                    runs[i]["code_refs"].append(s.virtual_addr + off)
                k -= 1


def _classify(code: _Code, known: set, spans, observed: Dict[int, int], va: int) -> str:
    if not code.decodes(va):
        return "no-decode"                  # whatever else is claimed for it
    if va in observed:
        return "observed-unresolved" if observed[va] & 2 else "observed"
    if va in known:
        return "start"
    if _inside(spans, va):
        return "inside"
    if code.after_pad(va):
        return "boundary"
    return "gap"


_CONFIRMED = ("start", "observed", "observed-unresolved")


def eligible(score: int, classes: List[str]) -> bool:
    """May a run's targets be candidates: a positive score, no target that
    is not code, and at least CANDIDATE_CONFIRMED of them confirmed (exact,
    not rounded)."""
    n_conf = sum(1 for c in classes if c in _CONFIRMED)
    return (score > 0 and "no-decode" not in classes
            and n_conf >= CANDIDATE_CONFIRMED * len(classes))
_WEIGHT = {"observed": W_OBSERVED, "observed-unresolved": W_OBSERVED,
           "start": W_START, "boundary": W_BOUNDARY, "gap": 0,
           "inside": W_INSIDE, "no-decode": W_NO_DECODE}


def scan(xbe, functions, observed: Optional[Dict[int, int]] = None) -> Dict:
    """{"tables": [...ranked], "candidates": [...], "stats": {...}} for a parsed
    XBE (XBEParser.parse()), the disassembler's functions.json list and the
    runtime feedback database ({va: flags}, icall_feedback.load_db)."""
    code = _Code(xbe)
    known, spans = _functions(functions)
    observed = dict(observed or {})
    lo = min((a for a, _, _ in code.spans), default=0)
    hi = max((b for _, b, _ in code.spans), default=0)
    runs = []
    for s in xbe.sections:
        if not is_data(s):
            continue
        raw = xbe.raw_data[s.raw_addr:s.raw_addr + min(s.raw_size, s.virtual_size or s.raw_size)]
        hits = {o: v for o, v in _words(raw, lo, hi).items() if code.offset(v) is not None}
        for r in _runs(hits, s.virtual_addr):
            r["section"] = s.name
            r["section_va"] = s.virtual_addr
            runs.append(r)
    _code_refs(xbe, runs)
    cls_of = {}
    for r in runs:
        classes = []
        for t in r["targets"]:
            if t not in cls_of:
                cls_of[t] = _classify(code, known, spans, observed, t)
            classes.append(cls_of[t])
        r["classes"] = classes
        score = sum(_WEIGHT[c] for c in classes)
        if r["code_refs"]:
            score += W_CODE_REF
        r["score"] = score
        # the share of its targets confirmed (known starts, runtime calls)
        n_conf = sum(1 for c in classes if c in _CONFIRMED)
        r["confirmed"] = round(n_conf / len(classes), 2)        # shown, not gated on
        r["_eligible"] = eligible(score, classes)
    runs.sort(key=lambda r: (-r["score"], r["va"]))
    cands = {}
    for r in runs:
        if not r.pop("_eligible"):
            continue
        for t, c in zip(r["targets"], r["classes"]):
            if c in ("boundary", "observed", "observed-unresolved") and t not in known \
                    and not _inside(spans, t) and t not in cands:
                cands[t] = {"start": t, "class": c, "table": r["va"], "score": r["score"],
                            "confirmed": r["confirmed"]}
    # by position, whatever the class says (an observed target can be inside)
    inside = sum(1 for t in cls_of if t not in known and _inside(spans, t))
    return {
        "tables": runs,
        "candidates": sorted(cands.values(), key=lambda c: (-c["score"], c["start"])),
        "stats": {"runs": len(runs), "positive": sum(1 for r in runs if r["score"] > 0),
                  "targets": len(cls_of), "inside": inside,
                  "candidates": len(cands)},
    }


def _hex(r: dict) -> dict:
    out = dict(r)
    out.pop("section_va", None)
    for k in ("va", "start", "table"):
        if k in out:
            out[k] = "0x%08X" % out[k]
    for k in ("words", "targets", "code_refs"):
        if k in out:
            out[k] = ["0x%08X" % v for v in out[k]]
    return out


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="tools.disasm.packed_ptrs",
                                 description=__doc__.strip().splitlines()[0])
    ap.add_argument("xbe")
    ap.add_argument("functions", help="the disassembler's functions.json")
    ap.add_argument("--icall", help="the runtime feedback database (icall_targets.json)")
    ap.add_argument("--json", help="write the whole report here")
    ap.add_argument("--top", type=int, default=20, help="tables to print (default 20)")
    a = ap.parse_args(argv)
    with open(a.functions, encoding="utf-8") as f:
        functions = json.load(f)
    if isinstance(functions, dict):
        functions = list(functions.values())
    observed = {}
    if a.icall:
        from tools.recomp.icall_feedback import load_db
        observed = load_db(a.icall)
    r = scan(XBEParser(a.xbe).parse(), functions, observed)
    st = r["stats"]
    print("%d packed runs (%d ranked above 0), %d distinct targets (%d inside a function), "
          "%d candidates to review (report only: nothing is seeded)" % (
              st["runs"], st["positive"], st["targets"], st["inside"], st["candidates"]))
    for t in r["tables"][:a.top]:
        print("  score %3d  0x%08X  %s  stride %2d x %d  confirmed %.2f  refs %d  %s" % (
            t["score"], t["va"], t["section"], t["stride"], t["records"], t["confirmed"],
            len(t["code_refs"]), " ".join(sorted(set(t["classes"])))))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"tables": [_hex(t) for t in r["tables"]],
                       "candidates": [_hex(c) for c in r["candidates"]],
                       "stats": st}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
