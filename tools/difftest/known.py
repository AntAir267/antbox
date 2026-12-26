"""Divergences that are understood and left open, by class.

Each entry names a real difference from the hardware that the lifter does not
fix (yet), why, and how often compiled game code can reach it (the census
column: tools.difftest census over the seven AntBox games' XBEs, 2026-12-10;
flag readers whose last writer is the instruction class). A run reports these
as "known", separately from new divergences, so a regression in a known class
still shows as a count change and anything else fails the run.
"""
import re

from .forms import CC, CC_READS
from .machine import CF, PF, ZF, SF, OF, DF

ALL = CF | PF | ZF | SF | OF


def _cl_zero(s):
    return (s.regs[1] & 31) == 0


# (name, form-name regex, flags it concerns, state predicate or None, reason)
KNOWN = [
    ("shift-count-0", r"^(shl|shr|sar|shld|shrd|sal) .*cl$", ALL, _cl_zero,
     "a shift by cl whose masked count is 0 at run time leaves the flags as "
     "they were; the lazy flags take them from the shift (census: no flag "
     "reader after a shift by cl except CF, which is right)"),
    ("rotate-passthrough", r"^(rol|ror|rcl|rcr) ", SF | ZF | PF, None,
     "rotates write only CF/OF; a reader of SF/ZF/PF after one gets the "
     "_flags fallback instead of the flags from before (census: 0)"),
    ("rotate-count-0", r"^(rol|ror|rcl|rcr) .*,0$", ALL, None,
     "a rotate by a masked count of 0 leaves CF/OF; the lift keeps CF but "
     "not the rest (census: 0)"),
    ("rotate-count-0", r"^(rol|ror|rcl|rcr) .*cl$", ALL, _cl_zero,
     "a rotate by a masked count of 0 leaves CF/OF; the lift keeps CF but "
     "not the rest (census: 0)"),
    ("bt-passthrough", r"^(lock )?bt[src]? ", ZF, None,
     "bt/bts/btr/btc leave ZF alone; a ZF reader after one gets the _flags "
     "fallback (census: 0)"),
    ("bt-reread", r"^bt .*eax", CF, None,
     "plain bt answers CF by reading the bit again at the reader (by design, "
     "test_lifter_bt_cf.py), so a write to its operands in between -- here "
     "the cmov observer's mov eax -- changes the answer (census: bt is "
     "followed directly by its jcc)"),
    ("cf-op-passthrough", r"^(clc|stc|cmc)$", ZF | SF | OF | PF, None,
     "clc/stc/cmc change only CF; other flags read after them are the "
     "_flags fallback (census: adc/sbb after them only, which read CF)"),
    ("sahf-of", r"sahf$", OF, None,
     "sahf leaves OF; a reader of OF (jo, jl...) after it gets the fallback "
     "(census: 0 in real code)"),
    ("cmpxchg8b-passthrough", r"cmpxchg8b", CF | PF | SF | OF, None,
     "cmpxchg8b writes only ZF; the other flags read after it are the "
     "fallback (census: 0)"),
    ("string-compare-signed", r"^(repn?e )?(cmps|scas)[bwd]$", SF | OF | PF, None,
     "cmps/scas keep ZF and CF of the last compare only; SF/OF/PF (signed "
     "conditions) are not rebuilt (census: ZF and CF readers only)"),
]


def _flags_of(field, d, variant):
    """The EFLAGS bits a divergent field is about (None: not a flag field)."""
    if field in ("eflags", "pushfd-unrebuilt"):
        return (d.expected ^ d.got) & ALL
    m = re.match(r"^(set|j|cmov)([a-z]+)", field)
    if m and m.group(2) in CC:
        return CC_READS[CC.index(m.group(2))]
    if field == "eax" and "cond" in variant:
        return CC_READS[15]          # the cmov chain's last cmovg
    return None


def classify(form, variant, s_in, divs):
    """Split divs into (known: {name: n}, rest)."""
    known, rest = {}, []
    for d in divs:
        if d.field == "pushfd-unrebuilt":
            known["pushfd-unrebuilt"] = known.get("pushfd-unrebuilt", 0) + 1
            continue
        bits = _flags_of(d.field, d, variant)
        if d.field == "pages" and re.search(r"^bt .*bitstring", form.name) and "cond" in variant:
            bits = CF          # the re-read went through the observer's eax
        hit = None
        if bits:
            for name, rx, flags, pred, _why in KNOWN:
                if re.search(rx, form.name) and bits & flags and (pred is None or pred(s_in)):
                    hit = name
                    break
        if hit:
            known[hit] = known.get(hit, 0) + 1
        else:
            rest.append(d)
    return known, rest


REASONS = {name: why for name, _rx, _f, _p, why in KNOWN}
REASONS["pushfd-unrebuilt"] = (
    "pushfd after a setter whose flags the lifter cannot rebuild (mul, imul, "
    "bt*, bsf/bsr, shld/shrd, rotates, string compares...): the lifter "
    "already marks it RECOMP_UNIMPL; pushfd appears in games only in cpuid "
    "detection")
