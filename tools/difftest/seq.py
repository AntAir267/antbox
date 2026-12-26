"""Instruction sequences: the forms of forms.py/forms_fp.py strung together
and lifted as one function, against Unicorn.

The single-form run checks each instruction from a random state. Sequences
check what lives between instructions in the lift: lazy flags carried past
other instructions, partial flag writers (inc/dec, bt, rotates) over an
older setter, sub-register writes read whole, the x87 stack and SSE/MMX
registers kept in locals, peephole fusions (cmp+jcc, fnstsw+test+jcc).

  python -m tools.difftest seq [--mode random|pairs|triples|pairs-x87|pairs-sse|pairs-mmx]
         [--count N] [--shard K/N] [-n STATES] [--opt -O2] [--cc gcc] [--procs P]
         [--out DIR]
  python -m tools.difftest seq-report DIR...      # merge, group by root cause
  python -m tools.difftest seq-replay REPRO.json  # one minimal repro, again

What is compared. A sequence's masks are not the union of its steps' (an
undefined flag a later step overwrites is defined at the end; one a later
step reads makes that step's result undefined too). So the comparison is
done in two passes:
  1. fast: everything (AF and the x87 exception flags aside, which AntBox
     never models) against Unicorn; most cases agree and stop here.
  2. explain, for a case that differs: the reference runs again step by step;
     each step's own mask (forms.py, from the state it actually ran in) says
     what that step leaves undefined (flags, register bits, bytes, x87 C
     bits), which "known" class it belongs to (known.py) and which design
     tolerance applies (x87 PC/RC, transcendentals, RCP/RSQRT). Each of those
     is perturbed in Unicorn right after the step (flags flipped one by one
     and together, register bits flipped, x87 values moved by the tolerance)
     and the rest of the sequence re-run: whatever output changes is
     explained by it (masked as undefined, counted as known, or held to the
     spread the tolerance gives). What no perturbation reaches is a
     divergence. A step whose mask skips the case (a documented design or
     reference limit) skips the whole case, counted by reason.

Every divergence is shrunk: steps are dropped while it persists (same
fields), then the state is simplified field by field (registers to 0, memory
windows to zeros, ...), giving a minimal repro, written as JSON.

Generated sequences only: no game code goes near this (it runs on the cloud
workers). See tools/README.md section 10.
"""
import argparse
import hashlib
import json
import math
import os
import random
import re
import struct
import sys
import tempfile
import time
from collections import Counter, defaultdict
from pathlib import Path

from . import forms as F
from . import known as K
from . import lifted as L
from .compare import compare, Divergence, COMPARED_FLAGS
from .forms import Form, Mask, CC_READS
from .machine import (CODE, OUT, WINDOWS, DATA, DATA_SIZE, STACK, STACK_SIZE,
                      REGS, State, CF, PF, AF, ZF, SF, OF, ARITH, ulps,
                      f80_to_f64, f64_to_f80, f64_bits, bits_f64)
from .runner import observer_code, describe_state
from .values import random_state

C0, C1, C2, C3 = 0x0100, 0x0200, 0x0400, 0x4000
CCS = C0 | C1 | C2 | C3
FSW_EXC = 0x80FF

INT_GROUPS = {"alu", "alu-mem", "incdec", "unary", "test", "mul", "div", "conv",
              "shift", "dshift", "bit", "mov", "ext", "lea", "xchg", "lock",
              "cond", "flagop", "stack", "string"}
DOMAIN = {**{g: "int" for g in INT_GROUPS}, "x87": "x87", "sse": "sse",
          "sse2": "sse", "mmx": "mmx", "mmx-sse": "mmx"}
REGFAM = {}
for _i, _n in enumerate(REGS):
    REGFAM[_n] = _i
    REGFAM[_n[1:]] = _i
for _i, _n in enumerate(("al", "cl", "dl", "bl")):
    REGFAM[_n] = _i
for _i, _n in enumerate(("ah", "ch", "dh", "bh")):
    REGFAM[_n] = _i
ESP = 4

# The mixes random sequences are drawn from: (name, weight, {domain: weight}).
MIXES = (
    ("int", 45, {"int": 1}),
    ("int+sse", 12, {"int": 2, "sse": 1}),
    ("sse", 6, {"sse": 3, "int": 1}),
    ("x87", 20, {"x87": 3, "int": 1}),
    ("x87+sse", 5, {"x87": 2, "sse": 1, "int": 1}),
    ("mmx", 12, {"mmx": 3, "int": 1}),
)


# ---- per-form facts ---------------------------------------------------------

class Info:
    __slots__ = ("i", "form", "domain", "writes", "reads_flags", "writes_flags",
                 "hard", "soft", "x87_prep", "c1_ref", "need", "push", "delta",
                 "usable", "why", "xmm_writes", "jover")


def _capstone():
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    from capstone import x86_const as X
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    test = 0
    mod = 0
    for n in dir(X):
        if n.startswith("X86_EFLAGS_TEST_"):
            test |= getattr(X, n)
        elif n.startswith(("X86_EFLAGS_MODIFY_", "X86_EFLAGS_RESET_", "X86_EFLAGS_SET_",
                           "X86_EFLAGS_UNDEFINED_")) and not n.endswith(("_TF", "_IF", "_NT", "_RF",
                                                                         "_AC", "_VM", "_VIF", "_VIP", "_ID", "_IOPL")):
            mod |= getattr(X, n)
    return md, test, mod


def _jcc_forms(add_to):
    """Seq-only steps: a jcc at the start of a step over a store to the data
    window / over an inc (its effect visible in memory or a register)."""
    out = []
    for i, c in enumerate(F.CC):
        out.append(Form(f"j{c} over mov byte [data+f{i:x}0]", bytes([0x70 + i, 0x07]) + b"\xC6\x05"
                        + struct.pack("<I", DATA + 0xF00 + 0x10 * i) + b"\x01", "cond"))
        out.append(Form(f"j{c} over inc esi", bytes([0x70 + i, 0x01, 0x46]), "cond"))
    return out


_META = None


def _p3_insns(md, code):
    from tools.recomp.disasm import disasm_p3
    from .cover import pentium3_view
    return [pentium3_view(i) or i for i in disasm_p3(md, code, 0x1000)]


def meta():
    """Forms usable in sequences and what each needs (cached per process)."""
    global _META
    if _META is not None:
        return _META
    forms = list(F.build()) + _jcc_forms(None)
    md, test_bits, mod_bits = _capstone()
    infos = []
    rng = random.Random(12345)
    probe_ref = {}
    for i, f in enumerate(forms):
        inf = Info()
        inf.i, inf.form = i, f
        inf.domain = DOMAIN.get(f.group)
        inf.usable, inf.why = inf.domain is not None, "" if inf.domain else "group"
        inf.writes, inf.reads_flags, inf.writes_flags = set(), False, False
        inf.xmm_writes = set()
        inf.jover = " over " in f.name
        inf.hard, inf.soft = set(), set()
        inf.x87_prep = inf.c1_ref = False
        inf.need, inf.push, inf.delta = (f.x87 or (0, 0)) + (0,)
        # as the Pentium III reads them: a "(66)" MMX form writes mm, not xmm
        for ins in _p3_insns(md, f.code):
            _r, w = ins.regs_access()
            for r in w:
                rn = md.reg_name(r)
                fam = REGFAM.get(rn)
                if fam is not None:
                    inf.writes.add(fam)
                elif rn.startswith("xmm"):
                    inf.xmm_writes.add(int(rn[3:]))
            if inf.domain != "x87":
                inf.reads_flags |= bool(ins.eflags & test_bits)
                inf.writes_flags |= bool(ins.eflags & mod_bits)
        if inf.domain == "x87":
            n = f.name
            inf.writes_flags = n.startswith(("fcomi", "fucomi")) or "; test" in n \
                or "; sahf" in n or "; cmp" in n
            inf.reads_flags = n.startswith("fcmov")
        if f.name.startswith("lahf") or f.name.startswith("pushfd"):
            inf.reads_flags = True
        if f.prep:
            for _t in range(8):
                s = random_state(rng, need_x87=bool(f.x87),
                                 x87_depth=max(inf.need, 2) if f.x87 else None)
                s.fsw |= C1
                s0 = s.copy()
                f.prep(s, rng)
                for r in range(8):
                    if s.regs[r] != s0.regs[r] or _t == 0 and False:
                        v = s.regs[r]
                        inwin = DATA <= v < DATA + DATA_SIZE or STACK <= v < STACK + STACK_SIZE
                        if r != ESP and (inwin or f.group == "string"):
                            inf.hard.add(r)
                        else:
                            inf.soft.add(r)
                if s.fp != s0.fp or s.fcw != s0.fcw or (s.fsw ^ s0.fsw) & ~C1 & 0xFFFF:
                    inf.x87_prep = True
                if (s.fsw ^ s0.fsw) & 0x3800:
                    inf.usable, inf.why = False, "prep sets the x87 TOP"
                if (s0.fsw & C1) and not (s.fsw & C1):
                    inf.c1_ref = True
            inf.soft -= inf.hard
        if f.name in ("fninit",) or f.group == "x87-fault" or "(empty)" in f.name:
            inf.usable, inf.why = False, "resets or faults the x87 stack"
        infos.append(inf)
    # x87 stack effect: one Unicorn run per form
    from .ref import Reference
    for inf in infos:
        f = inf.form
        if not inf.usable or inf.domain != "x87":
            continue
        d = min(max(inf.need, 3), 7 - inf.push)
        s = random_state(rng, need_x87=True, x87_depth=d)
        if f.prep:
            f.prep(s, rng)
        d = s.depth()
        ref = Reference(CODE, f.code + b"\xc3", WINDOWS)
        r = ref.run(CODE, CODE + len(f.code), s)
        if r.status:
            inf.usable, inf.why = False, "faults in the probe"
            continue
        inf.delta = r.state.depth() - d
    _META = (forms, infos)
    return _META


# ---- sequences --------------------------------------------------------------

class Seq:
    __slots__ = ("steps", "variant", "depth")

    def __init__(self, steps, variant, depth=None):
        self.steps, self.variant, self.depth = tuple(steps), tuple(variant), depth

    def key(self):
        return (self.steps, self.variant)


def _depth_range(infos, steps):
    lo, hi, cum = 0, 7, 0
    for k in steps:
        inf = infos[k]
        if inf.domain != "x87":
            continue
        lo = max(lo, inf.need - cum)
        hi = min(hi, 7 - inf.push - cum)
        cum += inf.delta
    return (lo, hi) if lo <= hi else None


def ok_to_append(infos, steps, k):
    inf = infos[k]
    if not inf.usable:
        return False
    if inf.jover and not steps:
        # a jcc over a flag writer as the first step joins the caller's
        # flags with the writer's: the entry-join fallback, a documented
        # gap (seq-report shows it when it is reached another way)
        return False
    written = set()
    x87_seen = False
    for j in steps:
        written |= infos[j].writes
        x87_seen |= infos[j].domain == "x87"
    if inf.hard & written:
        return False
    if inf.x87_prep and x87_seen:
        return False
    if inf.domain == "mmx" and any(infos[j].domain == "x87" for j in steps):
        return False
    if inf.domain == "x87" and any(infos[j].domain == "mmx" for j in steps):
        return False
    return _depth_range(infos, list(steps) + [k]) is not None


def pools(infos):
    by = defaultdict(list)
    readers = defaultdict(list)
    for inf in infos:
        if not inf.usable:
            continue
        by[inf.domain].append(inf.i)
        if inf.reads_flags:
            readers[inf.domain].append(inf.i)
    return by, readers


def pick_variant(rng, infos, steps):
    has_x87 = any(infos[k].domain == "x87" for k in steps)
    last_writes = any(infos[k].writes_flags for k in steps)
    r = rng.random()
    if not last_writes:
        v = ("plain",) if r < 0.5 else ("flags",)
    elif r < 0.35:
        v = ("flags",)
    elif r < 0.6:
        v = ("cond",)
    elif r < 0.8:
        v = ("jcc",)
    else:
        v = ("fuse", rng.randrange(16))
    if has_x87 and v[0] != "fuse":
        v = v + ("fpsw",)
    return v


def gen_random(rng, infos, by, readers, length=None):
    name, _w, doms = _weighted(rng, [(m, m[1]) for m in MIXES])
    length = length or rng.choice((2, 2, 3, 3, 3, 4, 4, 5, 6))
    steps = []
    tries = 0
    while len(steps) < length and tries < 200:
        tries += 1
        dom = _weighted(rng, list(doms.items()))
        if steps and infos[steps[-1]].writes_flags and rng.random() < 0.45:
            pool = readers.get(dom) or readers["int"]
        else:
            pool = by[dom]
        k = rng.choice(pool)
        if ok_to_append(infos, steps, k):
            steps.append(k)
    if len(steps) < 2:
        return None
    return Seq(steps, pick_variant(rng, infos, steps))


def _weighted(rng, pairs):
    total = sum(w for _, w in pairs)
    x = rng.random() * total
    for v, w in pairs:
        x -= w
        if x < 0:
            return v
    return pairs[-1][0]


ENUM_READERS = re.compile(
    r"\(entry flags\)$|^j[a-z]+ over |^(adc|sbb) (ecx,edx|cl,dh|cx,dx|eax,eax|esi,imm8 0x0|"
    r"byte \[ebx\+10\],cl)$|^r(cl|cr) (edx|bl|si),(1|cl)$|^(pushfd|lahf|cmc|sahf)$|^salc|^fcmov")


def enum_lists(infos):
    by, _readers = pools(infos)
    writers = [inf.i for inf in infos if inf.usable and inf.writes_flags and inf.domain != "mmx"]
    readers = [inf.i for inf in infos if inf.usable and inf.reads_flags
               and ENUM_READERS.search(inf.form.name)]
    neutral = [inf.i for inf in infos if inf.usable and not inf.writes_flags
               and not inf.reads_flags and inf.domain in ("int", "sse", "x87", "mmx")]
    return writers, readers, neutral, by


# mode "neutral": does each instruction that leaves EFLAGS alone keep the
# lazy flags of the setter before it? setter ; N ; reader, every N.
NEUTRAL_SETTERS = ("sub ecx,edx", "cmp cl,dh", "add edx,0x80000000", "test eax,eax")
NEUTRAL_READERS = ("pushfd", "adc ecx,edx", "setl dl(entry flags)", "cmovbe ecx,edx(entry flags)")


def enum_total(infos, mode):
    writers, readers, neutral, by = enum_lists(infos)
    if mode == "neutral":
        return len(neutral) * len(NEUTRAL_READERS)
    if mode in ("pairs", "triples"):
        return len(writers) * len(readers)
    dom = mode.split("-")[1]
    return len(by[dom]) ** 2


def gen_enum(infos, mode, index, rng):
    """The index-th sequence of an enumerated mode (None if it cannot be
    built: a pin or x87 depth conflict)."""
    writers, readers, neutral, by = enum_lists(infos)
    if mode == "neutral":
        names = {inf.form.name: inf.i for inf in infos}
        n = neutral[index // len(NEUTRAL_READERS)]
        w = names[NEUTRAL_SETTERS[index % len(NEUTRAL_SETTERS)]]
        r = names[NEUTRAL_READERS[index % len(NEUTRAL_READERS)]]
        steps = [w]
        for k in (n, r):
            if not ok_to_append(infos, steps, k):
                return None
            steps.append(k)
        return Seq(steps, ("flags",) if infos[n].domain != "x87" else ("flags", "fpsw"))
    if mode in ("pairs", "triples"):
        w, r = writers[index // len(readers)], readers[index % len(readers)]
        steps = [w]
        if mode == "triples":
            for _ in range(8):
                n = rng.choice(neutral)
                if ok_to_append(infos, steps, n):
                    steps.append(n)
                    break
        if not ok_to_append(infos, steps, r):
            return None
        steps.append(r)
    else:
        pool = by[mode.split("-")[1]]
        a, b = pool[index // len(pool)], pool[index % len(pool)]
        if not ok_to_append(infos, [a], b) or not ok_to_append(infos, [], a):
            return None
        steps = [a, b]
    return Seq(steps, pick_variant(rng, infos, steps))


def make_state(rng, infos, seq):
    steps = seq.steps
    has_x87 = any(infos[k].domain == "x87" for k in steps)
    rngd = _depth_range(infos, steps)
    depth = rng.randrange(rngd[0], rngd[1] + 1) if has_x87 else None
    s = random_state(rng, x87_depth=depth, need_x87=has_x87)
    if has_x87:
        s.fsw &= ~C1
    # preps in reverse order: the first step to use a register sees its
    # prep's value; then the hard pins (pointers, rep counts) again
    for k in reversed(steps):
        f = infos[k].form
        if f.prep:
            f.prep(s, rng)
    for k in reversed(steps):
        if infos[k].hard and infos[k].form.prep:
            infos[k].form.prep(s, rng)
    return s


def make_states(rng, infos, seqs, states):
    """make_state for every sequence, `states` each. Two forms' preps can
    disagree (one moves esp, a later popf prep reads its image below the
    stack window; a push prep grows the stack buffer past its window): such a
    state is drawn again, and after 8 tries the case is dropped."""
    cases = []
    for sq in seqs:
        for _ in range(states):
            for _try in range(8):
                try:
                    s = make_state(rng, infos, sq)
                except (struct.error, IndexError, ValueError):
                    continue
                if all(len(s.mem[a]) == sz for a, sz in WINDOWS):
                    cases.append((sq, s))
                    break
    return cases


# ---- building and running ---------------------------------------------------

class Snip:
    __slots__ = ("seq", "start", "bounds", "end", "code", "name", "lift_error", "unimpl", "c")


def _snip_code(infos, seq):
    code = b""
    bounds = []
    for k in seq.steps:
        code += infos[k].form.code
        bounds.append(len(code))
    if seq.variant[0] == "fuse":
        tail = observer_code("fuse", seq.variant[1])
    else:
        tail = b"".join(observer_code(v) for v in seq.variant)
    return code, bounds, code + tail


def seq_name(infos, steps):
    return " ; ".join(infos[k].form.name for k in steps)


class Build:
    """A set of distinct sequences lifted, compiled, ready to run."""

    def __init__(self, infos, seqs, workdir, opt, jobs, join_flags=False):
        self.infos = infos
        image = bytearray()
        self.snips = []
        self.index = {}
        for seq in seqs:
            if seq.key() in self.index:
                continue
            body, bounds, code = _snip_code(infos, seq)
            sn = Snip()
            sn.seq = seq
            sn.start = CODE + len(image)
            sn.bounds = [sn.start + b for b in bounds]
            sn.end = sn.start + len(code)
            sn.code = code
            sn.lift_error = ""
            sn.unimpl = ()
            sn.c = ""
            pad = -(len(code) + 1) % 16
            image += code + b"\xc3" + b"\xcc" * pad
            self.index[seq.key()] = len(self.snips)
            self.snips.append(sn)
        self.image = bytes(image)
        funcs = [(sn.start, sn.end + 1) for sn in self.snips]
        tr = L.Translation(self.image, CODE, funcs, join_flags=join_flags)
        bodies = []
        for sn in self.snips:
            info = {"start": hex(sn.start), "end": sn.end + 1, "_addr": sn.start,
                    "size": sn.end + 1 - sn.start}
            try:
                code, unimpl = tr.lift(sn.start, info)
            except Exception as ex:
                sn.lift_error = f"lift: {type(ex).__name__}: {ex}"
                continue
            if not code:
                sn.lift_error = "lift: translate_function returned nothing"
                continue
            sn.unimpl = tuple(unimpl)
            sn.c = code
            sn.name = f"sub_{sn.start:08X}"
            bodies.append((sn.name, code))
        self.workdir = Path(workdir)
        parts = max(1, min(jobs * 2, len(bodies) // 150 + 1))
        self.exe, names, rejected = L.build_robust(self.workdir, bodies, parts=parts,
                                                   opt=opt, jobs=jobs)
        self.fn = {n: i for i, n in enumerate(names)}
        for sn in self.snips:
            if not sn.lift_error and sn.name in rejected:
                sn.lift_error = f"compile: {rejected[sn.name]}"
        from .ref import Reference
        self.ref = Reference(CODE, self.image, WINDOWS)

    def snip(self, seq):
        return self.snips[self.index[seq.key()]]


class Result:
    __slots__ = ("kind", "divs", "explained", "skip", "fields", "fault")

    def __init__(self, kind, divs=(), explained=None, skip=""):
        self.kind, self.divs, self.skip = kind, list(divs), skip
        self.explained = explained or Counter()
        self.fields = frozenset(re.sub(r"\[.*", "", d.field) for d in self.divs)


def run_cases(build, cases):
    """cases: [(seq, state)] -> [Result]."""
    infos = build.infos
    jobs, idx = [], []
    states = []
    for ci, (seq, s) in enumerate(cases):
        sn = build.snip(seq)
        if sn.lift_error:
            continue
        states.append(s)
        jobs.append((build.fn[sn.name], len(states) - 1))
        idx.append(ci)
    got = L.run(build.exe, build.workdir, WINDOWS, states, jobs) if jobs else []
    out = [None] * len(cases)
    for ci, (seq, s) in enumerate(cases):
        sn = build.snip(seq)
        if sn.lift_error:
            out[ci] = Result("lift", [Divergence("lift", "", sn.lift_error)])
    for ci, g in zip(idx, got):
        seq, s = cases[ci]
        out[ci] = judge(build, build.snip(seq), s, g)
    return out


def _pseudo(infos, seq):
    mmx = any(infos[k].domain == "mmx" for k in seq.steps)
    return Form("seq", b"", "seq", mmx=mmx)


def _as_got(r):
    class G:
        pass
    g = G()
    g.status, g.unimpl, g.changes, g.pages = r.status, 0, r.changes, r.pages
    st = r.state.copy()
    st.regs[ESP] = (st.regs[ESP] + 4) & 0xFFFFFFFF
    g.state = st
    return g


def base_mask(infos, seq):
    m = Mask(flags=AF, fsw_mask=FSW_EXC)
    if any(infos[k].domain == "mmx" for k in seq.steps):
        m.fp_skip = True
    return m


def judge(build, sn, s_in, got):
    infos = build.infos
    seq = sn.seq
    pf = _pseudo(infos, seq)
    mmx = pf.mmx
    ref, fault_k = build.ref.run_steps(sn.start, sn.bounds, sn.end, s_in, mmx=mmx)
    divs = compare(pf, seq.variant, s_in, ref, got, base_mask(infos, seq), sn.unimpl)
    if not divs:
        return Result("ok")
    return explain(build, sn, s_in, ref, got, divs)


_X87_K = 1 - math.sqrt(2) / 2
_DBL_MIN = 2.2250738585072014e-308


def _x87_state(inf, s, ftag):
    """Why an x87 step's machine state is outside what the lift models or
    QEMU 5 gets right (None when inside)."""
    if inf.domain != "x87":
        return None
    live = []
    for i in range(8):
        p = (s.top + i) & 7
        empty = ((ftag >> (2 * p)) & 3) == 3 if ftag is not None else i >= s.depth()
        live.append(not empty)
    if any(not live[i] for i in range(inf.need)):
        return "design: x87 stack underflow not modelled"
    if s.mxcsr & 0x8040 and any(
            live[i] and 0 < abs(s.fp[(s.top + i) & 7]) < 2.0 ** -125 for i in range(8)):
        # x87 arithmetic ignores MXCSR; QEMU 5 flushes these to 0 under
        # MXCSR.FZ/DAZ (fst m64 of 5e-324 stores 0, fprem1 by it gives NaN)
        return "reference: QEMU 5 applies MXCSR FZ/DAZ to the x87"
    return None


_CF_FIELDS = {f"{p}{c}{x}" for p in ("set", "j", "cmov") for c in ("b", "ae", "a", "be")
              for x in ("", "(fused)") if not (x and p != "j")}


def _bt_reread(infos, seq):
    """A plain bt whose operand registers a later step writes."""
    for i, k in enumerate(seq.steps):
        name = infos[k].form.name
        if not name.startswith("bt "):
            continue
        ops = set(re.findall(r"\b(e?[abcd]x|[abcd][lh]|e?[sd]i|e?[sb]p)\b", name))
        fams = {o[-2:] if len(o) == 3 else o for o in ops}
        fams = {{"al": "ax", "ah": "ax", "bl": "bx", "bh": "bx", "cl": "cx", "ch": "cx",
                 "dl": "dx", "dh": "dx"}.get(f, f) for f in fams}
        for j in seq.steps[i + 1:]:
            w = {REGS[r][-2:] for r in infos[j].writes}
            if fams & w or ("[" in name and infos[j].form.name.split()[0] in _MEM_WRITERS):
                return True
    return False


_MEM_WRITERS = {"mov", "movq", "movd", "movups", "movaps", "fstp", "fst", "fistp", "fist",
                "setb", "setae", "sete", "setne", "seta", "setbe", "sets", "setns",
                "setl", "setge", "setle", "setg", "seto", "setno", "setp", "setnp",
                "xchg", "add", "sub", "and", "or", "xor", "adc", "sbb", "inc", "dec",
                "not", "neg", "lock", "stmxcsr", "movss", "movsd", "movaps", "movups",
                "movlps", "movhps", "movntps", "movntq", "movdqa", "movdqu", "fnstsw",
                "fnstcw", "fstcw", "fstsw", "fisttp", "fbstp", "cmpxchg", "xadd", "bts",
                "btr", "btc", "rol", "ror", "rcl", "rcr", "shl", "shr", "sar", "shld", "shrd"}


def _peek(s, addr, n):
    """n bytes at addr from a state's windows, little-endian; None outside."""
    for base, data in s.mem.items():
        if base <= addr and addr + n <= base + len(data):
            return int.from_bytes(bytes(data[addr - base:addr - base + n]), "little")
    return None


def _x87_domain(name, s):
    """Why step `name` from state `s` is outside what the single forms test
    (None when inside). Only the operand checks the single forms make."""
    m = name.split()[0]
    if m == "ldmxcsr":
        v = _peek(s, s.regs[3] + 0x10, 4)          # [ebx+10]
        if v is not None and v >> 16:
            return "undefined: ldmxcsr of reserved bits (#GP)"
        if v is not None and (v & 0x1F80) != 0x1F80:
            return "design: SSE exceptions unmasked"
    if m == "fldcw":
        v = _peek(s, s.regs[3] + 0x10, 2)
        if v is not None and (v & 0x3F) != 0x3F:
            return "design: x87 exceptions unmasked"
    if name.startswith("fld m80"):
        mant, se = _peek(s, s.regs[3] + 0x10, 8), _peek(s, s.regs[3] + 0x18, 2)
        if mant is not None and se is not None:
            e, j = se & 0x7FFF, mant >> 63
            if (e and not j) or (not e and j):
                return "undefined: m80 in an unsupported encoding (unnormal/pseudo)"
    if m not in ("fsin", "fcos", "fsincos", "fptan", "fxtract", "fyl2x",
                 "fyl2xp1", "f2xm1", "fscale"):
        return None
    if s.depth() < 1:
        return None
    x = s.fp[s.top & 7]
    y = s.fp[(s.top + 1) & 7] if s.depth() >= 2 else 1.0
    fin = math.isfinite(x)
    if m in ("fsin", "fcos", "fsincos", "fptan") and not fin:
        return "reference: QEMU 5 trig of inf/NaN (C2, no result)"
    if m in ("fsin", "fcos", "fsincos", "fptan") and abs(x) >= 2.0 ** 63 * (1 - 2.0 ** -53):
        # SDM: |x| < 2^63; QEMU 5 takes 2^63 itself as in range, and a
        # fild of 2^63 - 1 is 2^63 in the lift's doubles
        return "reference: QEMU 5 trig range at 2^63"
    if m == "fscale" and not (math.isfinite(y) and abs(y) < 2.0 ** 15 and fin):
        return "reference: QEMU 5 FSCALE of inf/NaN or a scale past the exponent range"
    if m == "fxtract" and (not fin or x == 0):
        return "reference: QEMU 5 FXTRACT of 0/inf/NaN"
    if m == "fyl2x" and not (fin and x >= 2.2250738585072014e-308 and math.isfinite(y)):
        return "undefined: FYL2X outside x > 0 (QEMU 5: no pop)"
    if m == "fyl2xp1" and not (fin and abs(x) < _X87_K and math.isfinite(y)):
        return "undefined: FYL2XP1 outside |x| < 1 - sqrt(2)/2"
    if m == "fyl2xp1" and 0 < abs(x) < 2.0 ** -20:
        return "reference: QEMU 5 FYL2XP1 loses tiny x"
    if m == "f2xm1" and not (fin and abs(x) <= 1):
        return "undefined: F2XM1 outside [-1, 1]"
    if m == "f2xm1" and 0 < abs(x) < 2.0 ** -20:
        return "reference: QEMU 5 F2XM1 loses tiny x"
    if m == "f2xm1" and x == 0 and math.copysign(1, x) < 0:
        return "reference: QEMU 5 F2XM1 of -0 is +0 (SDM: -0)"
    if m == "fscale" and (s.fcw >> 8) & 3 != 3:
        return "reference: QEMU 5 FSCALE rounded to PC"
    return None


def _approx_denormals(name, s):
    """rcpps/rcpss/rsqrtps/rsqrtss lanes whose source is a float denormal:
    the SDM (and the lift) take it as a signed 0, so the result is a signed
    inf; QEMU 5 divides by it. ("lanes", dst, {lane: bits}) or None."""
    mm = re.match(r"(rcp|rsqrt)(ps|ss) xmm(\d),(xmm(\d)|m(32|128))", name)
    if not mm:
        return None
    dst, n = int(mm.group(3)), 4 if mm.group(2) == "ps" else 1
    if mm.group(5) is not None:
        src = bytes(s.xmm[int(mm.group(5))])
    else:
        v = _peek(s, s.regs[3] + 0x10, 4 * n)
        if v is None:
            return None
        src = v.to_bytes(16, "little")
    out = {}
    for ln in range(n):
        u = struct.unpack_from("<I", src, 4 * ln)[0]
        if (u >> 23) & 0xFF == 0 and u & 0x7FFFFF:
            out[ln] = (u & 0x80000000) | 0x7F800000
    return ("lanes", dst, out) if out else None


def _round_st(uc, X, nan=False):
    """Every live x87 register rounded to a double, as the lift's stack
    holds them (design: PC=64 double-backed). nan: also the NaNs as the SDM
    has them where QEMU 5 differs -- quiet (QEMU's fld m32/m64 keeps an SNaN
    signalling) and the invalid-operation indefinite negative (QEMU's
    default NaN is positive)."""
    tag = uc.reg_read(X.UC_X86_REG_FPTAG)
    for p in range(8):
        if (tag >> (2 * p)) & 3 == 3:
            continue
        m80, se = uc.reg_read(X.UC_X86_REG_FP0 + p)
        if nan and (se & 0x7FFF) == 0x7FFF and m80 & ((1 << 63) - 1):
            m80 |= 1 << 62
            if m80 == 0xC000000000000000:
                se |= 0x8000
        uc.reg_write(X.UC_X86_REG_FP0 + p, f64_to_f80(f80_to_f64(m80, se)))
    uc.reg_write(X.UC_X86_REG_FPTAG, tag)


def _has_nan_lane(x):
    return any(math.isnan(v) for v in struct.unpack("<4f", x)) or \
        any(math.isnan(v) for v in struct.unpack("<2d", x))


def _set_flags(uc, xor):
    from unicorn import x86_const as X
    uc.reg_write(X.UC_X86_REG_EFLAGS, uc.reg_read(X.UC_X86_REG_EFLAGS) ^ xor)


def _bits(v):
    return [1 << b for b in range(32) if v >> b & 1]


def explain(build, sn, s_in, ref, got, divs):
    """Second pass (module notes): which differing fields the steps' own
    masks, known classes and tolerances reach."""
    from unicorn import x86_const as X
    infos = build.infos
    seq = sn.seq
    pf = _pseudo(infos, seq)
    mmx = pf.mmx
    R = build.ref
    snaps = []

    def grab(k, ref_):
        snaps.append(ref_.snapshot())
    r0, fault_k = R.run_steps(sn.start, sn.bounds, sn.end, s_in, mmx=mmx, at_bound=grab)
    # states before each step, and each step's own result
    before = [(s_in, [f64_to_f80(x) for x in s_in.fp], None)]
    for st, f80, ftag in snaps:
        before.append((st, f80, ftag))
    from .ref import RefResult
    # The stack holds doubles (design): an x87 value past double's exponent
    # range (5e-324 squared, 1e300 * 1e300) is 0 or inf in the lift where the
    # x87's 15-bit exponent keeps it; funcs.py names the same class.
    for st, f80, ftag in snaps:
        for reg in range(8):
            if (ftag >> (2 * reg)) & 3 == 3:
                continue
            m80, se = f80[reg]
            e = se & 0x7FFF
            if m80 and e != 0x7FFF and (e > 16383 + 1023 or e < 16383 - 1074):
                return Result("skip", skip="design: x87 intermediate beyond double's range")
    # The single forms keep each transcendental's operand in its SDM domain
    # (forms_fp: "Operands are kept in each instruction's SDM domain"); in a
    # sequence the operand is whatever the step before left. Outside it the
    # result is undefined, or QEMU 5 differs from the SDM (trig and FXTRACT of
    # inf/NaN: QEMU sets C2 and leaves the stack; the lift pushes the NaN as
    # the SDM's masked #IA does), so such a case is named and skipped.
    for k, kk in enumerate(seq.steps):
        why = _x87_domain(infos[kk].form.name, before[k][0]) or \
            _x87_state(infos[kk], before[k][0], before[k][2])
        if why:
            return Result("skip", skip=why)
    plans = []        # (step, label, action)
    tol = Mask()
    approx = {}
    for k in range(len(snaps)):
        inf = infos[seq.steps[k]]
        s_k = before[k][0]
        st1, f80_1, ftag1 = snaps[k]
        rk = RefResult(0, st1, f80_1, ftag1)
        rk.changes = {}
        for a, data in s_k.mem.items():
            now = st1.mem[a]
            if now != data:
                for j in range(len(data)):
                    if now[j] != data[j]:
                        rk.changes[a + j] = now[j]
        try:
            m = inf.form.all_masks(s_k, rk)
        except Exception as ex:          # a mask that cannot read this state
            return Result("skip", skip=f"mask error {inf.form.name}: {type(ex).__name__}")
        if m.skip:
            return Result("skip", skip=m.skip)
        if inf.domain == "x87":
            d = s_k.depth()
            if d < inf.need or d + inf.push > 7:
                return Result("skip", skip="seq: x87 depth outside a step's range")
        u = (m.flags | AF) & ARITH
        for b in _bits(u):
            plans.append((k, "undef", ("flags", b)))
        if len(_bits(u)) > 1:
            plans.append((k, "undef", ("flags", u)))
        for r, bits in m.regs.items():
            plans.append((k, "undef", ("reg", r, bits)))
            # one bit too: flipping all of a byte keeps its parity
            for one in {bits & -bits, 1 << (bits.bit_length() - 1)}:
                if one != bits:
                    plans.append((k, "undef", ("reg", r, one)))
            # and the undefined bits cleared (a flip never makes them 0)
            plans.append((k, "undef", ("regclr", r, bits)))
        for a in m.mem:
            plans.append((k, "undef", ("mem", a)))
        if inf.domain == "x87":
            for b in _bits(m.fsw_mask & CCS):
                plans.append((k, "undef", ("fsw", b)))
            plans.append((k, "undef", ("fsw", FSW_EXC & m.fsw_mask)))
            if inf.c1_ref:
                plans.append((k, "reference: FCOM keeps C1", ("fsw", C1)))
            if m.fp_tol or m.fp_abs:
                changed = [p for p in range(8) if f80_1[p] != before[k][1][p]]
                prec = 24 if (s_k.fcw & 0x300) == 0 else 53
                for sign in (1, -1):
                    plans.append((k, "tol", ("fp", changed, m.fp_tol, m.fp_abs, prec, sign)))
                tol.merge(Mask(fp_tol=m.fp_tol, fp_abs=m.fp_abs))
        # Which NaN an SSE operation returns when both operands are NaN:
        # the SDM says the first source; QEMU 5 takes the larger significand
        # (its x87 rule). The single forms compare any NaN as equal; a later
        # step can expose the payload (movss of a double's low half), so
        # each NaN lane the step wrote is also tried as the default NaN.
        if inf.domain in ("sse", "mmx"):
            for xi in range(8):
                if st1.xmm[xi] != s_k.xmm[xi] and _has_nan_lane(st1.xmm[xi]):
                    for w in (4, 8):
                        for flip in (False, True):
                            plans.append((k, "reference: SSE NaN operand choice",
                                          ("nan", xi, w, flip)))
        dn = _approx_denormals(inf.form.name, s_k)
        if dn:
            plans.append((k, "reference: QEMU 5 RCP/RSQRT of a denormal (SDM: as 0)", dn))
        for xi, (kind, lanes, _src) in m.xmm.items():
            approx[xi] = (k, (kind, lanes, _src))
            for sign in (1, -1):
                plans.append((k, "tol", ("xmm", xi, lanes, sign)))
        for name, rx, flags, pred, _why in K.KNOWN:
            if re.search(rx, inf.form.name) and (pred is None or pred(s_k)):
                for b in _bits(flags & ARITH):
                    plans.append((k, "known:" + name, ("flags", b)))
                plans.append((k, "known:" + name, ("flags", flags & ARITH)))
    # pushfd that cannot rebuild its setter's flags: the lifter says so
    known_fields = Counter()
    rest = []
    for d in divs:
        if d.field == "pushfd-unrebuilt":
            known_fields["known:pushfd-unrebuilt"] += 1
        else:
            rest.append(d)
    divs = rest
    if not divs:
        return Result("explained", explained=known_fields)

    def perturb(k_, ref_, target, seen=None):
        _perturb(k_, ref_, target)
        if seen is not None and k_ >= target[0]:
            seen[k_] = ref_.uc.reg_read(X.UC_X86_REG_EFLAGS)

    def _perturb(k_, ref_, target):
        a = target[1]
        if a[0] == "dblall":
            _round_st(ref_.uc, X, nan=a[1])
            return
        if k_ != target[0]:
            return
        uc = ref_.uc
        if a[0] == "flags":
            _set_flags(uc, a[1])
        elif a[0] == "reg":
            rid = getattr(X, "UC_X86_REG_" + REGS[a[1]].upper())
            uc.reg_write(rid, uc.reg_read(rid) ^ a[2])
        elif a[0] == "regclr":
            rid = getattr(X, "UC_X86_REG_" + REGS[a[1]].upper())
            uc.reg_write(rid, uc.reg_read(rid) & ~a[2] & 0xFFFFFFFF)
        elif a[0] == "mem":
            try:
                v = uc.mem_read(a[1], 1)[0]
                uc.mem_write(a[1], bytes([v ^ 0xFF]))
            except Exception:
                pass
        elif a[0] == "fsw":
            uc.reg_write(X.UC_X86_REG_FPSW, uc.reg_read(X.UC_X86_REG_FPSW) ^ a[1])
        elif a[0] == "fp":
            _, regs_, t, ab, prec, sign = a
            for p in regs_:
                m80, se = uc.reg_read(X.UC_X86_REG_FP0 + p)
                v = f80_to_f64(m80, se)
                if not math.isfinite(v):
                    continue
                if t > 0:
                    dv = t * math.ulp(v) * 2.0 ** (53 - prec)
                elif t < 0:
                    dv = abs(v) * 2.0 ** t
                else:
                    dv = 0.0
                dv = max(dv, ab)
                if v == 0 and dv == 0:
                    continue
                nv = v + sign * dv
                uc.reg_write(X.UC_X86_REG_FP0 + p, f64_to_f80(nv))
        elif a[0] == "lanes":
            _, xi, lanes_ = a
            rid = X.UC_X86_REG_XMM0 + xi
            b = bytearray(uc.reg_read(rid).to_bytes(16, "little"))
            for ln, bits in lanes_.items():
                struct.pack_into("<I", b, 4 * ln, bits)
            uc.reg_write(rid, int.from_bytes(b, "little"))
        elif a[0] == "nan":
            _, xi, w, flip = a
            rid = X.UC_X86_REG_XMM0 + xi
            b = bytearray(uc.reg_read(rid).to_bytes(16, "little"))
            fmt, nan = ("<I", 0x7FC00000) if w == 4 else ("<Q", 0x7FF8000000000000)
            top = 1 << (8 * w - 1)
            for j in range(0, 16, w):
                v = struct.unpack_from(fmt, b, j)[0]
                vf = struct.unpack_from("<f" if w == 4 else "<d", b, j)[0]
                if math.isnan(vf):
                    struct.pack_into(fmt, b, j, nan | ((v & top) ^ (top if flip else 0)))
            uc.reg_write(rid, int.from_bytes(b, "little"))
        elif a[0] == "xmm":
            _, xi, lanes, sign = a
            rid = X.UC_X86_REG_XMM0 + xi
            b = bytearray(uc.reg_read(rid).to_bytes(16, "little"))
            n = 1 if lanes == "ss" else 4
            for j in range(n):
                v = struct.unpack_from("<f", b, 4 * j)[0]
                if math.isfinite(v):
                    try:
                        struct.pack_into("<f", b, 4 * j, v * (1 + sign * 1.5 * 2 ** -12))
                    except OverflowError:
                        pass
            uc.reg_write(rid, int.from_bytes(b, "little"))

    changed = defaultdict(set)        # label -> fields
    flagbits = defaultdict(int)       # label -> eflags bits
    spread = defaultdict(float)       # st.physN -> max |delta| under "tol"
    base_fl = [st.eflags for st, _f, _t in snaps]
    for k, label, action in plans:
        tgt = (k, action)
        seen = {}
        rp, _fk = R.run_steps(sn.start, sn.bounds, sn.end, s_in, mmx=mmx,
                              at_bound=lambda k_, ref_, tgt=tgt, seen=seen: perturb(k_, ref_, tgt, seen))
        dd = compare(pf, seq.variant, s_in, r0, _as_got(rp), Mask(), ())
        if action[0] == "flags" and label != "tol":
            # Flags a step leaves undefined (or a known class leaves to the
            # fallback) that survive to a reader: the reader's condition is
            # not the hardware's to compare, even where the other flags it
            # combines with happen to decide it (jbe with CF=1).
            lab = label if label != "undef" else "undef-reader"
            fl = action[1]
            reach = (rp.state.eflags ^ r0.state.eflags) & fl & ARITH if not rp.status else 0
            if reach:
                flagbits[lab] |= reach
                for cc, c in enumerate(F.CC):
                    if CC_READS[cc] & reach:
                        changed[lab].update((f"set{c}", f"j{c}", f"cmov{c}", f"j{c}(fused)"))
                if CC_READS[15] & reach:
                    changed[lab].add("eax")
                changed[lab].add("unimpl")
            for j in range(k + 1, len(seq.steps)):
                if j - 1 in seen and j - 1 < len(base_fl) and infos[seq.steps[j]].reads_flags \
                        and (seen[j - 1] ^ base_fl[j - 1]) & fl & ARITH:
                    changed[lab].update(REGS[r] for r in infos[seq.steps[j]].writes)
                    changed[lab].update(("mem*", "unimpl", "pages"))
                    if infos[seq.steps[j]].domain == "x87":
                        changed[lab].update(f"st.phys{p}" for p in range(8))
                    # and what the steps after the reader compute (from its
                    # result, at worst): their writes and their flags
                    for j2 in range(j + 1, len(seq.steps)):
                        i2 = infos[seq.steps[j2]]
                        changed[lab].update(REGS[r] for r in i2.writes)
                        if i2.writes_flags:
                            flagbits[lab] |= ARITH
                            changed[lab].add("eflags")
                            for c in F.CC:
                                changed[lab].update((f"set{c}", f"j{c}", f"cmov{c}",
                                                     f"j{c}(fused)"))
                            changed[lab].add("eax")
        for d in dd:
            f = d.field
            if f == "eflags":
                flagbits[label] |= d.expected ^ d.got
            if label == "tol" and f.startswith("st.phys") and isinstance(d.expected, float) \
                    and math.isfinite(d.expected) and math.isfinite(d.got):
                spread[f] = max(spread[f], abs(d.expected - d.got))
                continue
            changed[label].add(f)
        for a in set(r0.changes) | set(rp.changes):
            if r0.changes.get(a) != rp.changes.get(a):
                changed[label].add(f"mem[{a:#010x}]")
    # re-compare with the tolerances, then explain what is left
    fm = base_mask(infos, seq)
    fm.fp_tol, fm.fp_abs = tol.fp_tol, tol.fp_abs
    # RCP/RSQRT: held to the SDM bound when that step is the register's last
    # writer (compare.approx_ok, as for the single forms)
    for xi, (k, spec) in approx.items():
        if not any(xi in infos[j].xmm_writes for j in seq.steps[k + 1:]):
            fm.xmm[xi] = spec
    divs = compare(pf, seq.variant, s_in, r0, got, fm, sn.unimpl)
    explained = known_fields
    # The lift's x87 stack holds doubles (design, "PC=64 double-backed" for
    # the single forms): a value with more than 53 significant bits (fldpi,
    # fild of a large int64, an extended product) reaches a later store or
    # op rounded. Re-run with every live register rounded to a double after
    # each step; a field that then agrees with the lift is that design.
    dbl_ok, nan_ok = set(), set()
    if divs and any(infos[k].domain == "x87" for k in seq.steps):
        for nan, into in ((False, dbl_ok), (True, nan_ok)):
            rd, _fk = R.run_steps(sn.start, sn.bounds, sn.end, s_in, mmx=mmx,
                                  at_bound=lambda k_, ref_, nan=nan: _perturb(
                                      k_, ref_, (0, ("dblall", nan))))
            if not rd.status:
                still = {d.field for d in compare(pf, seq.variant, s_in, rd, got, fm, sn.unimpl)}
                into |= {d.field for d in divs} - still - dbl_ok
    # A plain bt answers CF by reading its operands again at the reader
    # (known class bt-reread): a later step that writes one of them moves
    # the answer, or the address it reads (the "pages" field).
    bt_moved = _bt_reread(infos, seq)
    # ... and the cmov observers' own `mov eax` moves a bit-string bt's
    # address (the "pages" field of `bt [ebx+10],eax`)
    bt_eax = any(re.match(r"bt .*eax", infos[k].form.name) for k in seq.steps)
    left = []
    order = sorted(changed.keys() | flagbits.keys(),
                   key=lambda l: (not l.startswith("undef"), not l.startswith("known"), l))
    for d in divs:
        f = d.field
        if f == "pushfd-unrebuilt":
            explained["known:pushfd-unrebuilt"] += 1
            continue
        hit = None
        if f in dbl_ok:
            explained["design: PC=64 double-backed"] += 1
            continue
        if f in nan_ok:
            explained["reference: QEMU 5 x87 NaN (SNaN kept, default NaN sign)"] += 1
            continue
        if (bt_moved and (f in _CF_FIELDS or f in ("pages", "eflags"))) or \
                (bt_eax and f == "pages"):
            explained["known:bt-reread"] += 1
            continue
        if f == "pages" and any(p >= 0xFFFFF000 for p in set(d.expected) ^ set(d.got)):
            return Result("skip", skip="sandbox: pages past 4 GiB")
        if f == "pages" and any(CODE <= p < CODE + 0x10000 for p in set(d.expected) ^ set(d.got)):
            # a pointer into the sequence's own code: Unicorn has the bytes
            # there, the lift's sandbox does not (funcs: image pages not loaded)
            return Result("skip", skip="sandbox: the code page is not in the lift's memory")
        if f == "eflags":
            bits = (d.expected ^ d.got) & ARITH
            cover = 0
            for lab in order:
                if flagbits[lab] & bits:
                    cover |= flagbits[lab]
                    hit = hit or lab
            if bits & ~cover:
                hit = None
        elif f.startswith("st.phys") and f in spread and isinstance(d.expected, float) \
                and math.isfinite(d.expected) and math.isfinite(d.got) \
                and abs(d.expected - d.got) <= 2 * spread[f]:
            hit = "tol"
        else:
            for lab in order:
                if f in changed[lab] or (f.startswith("mem") and "mem*" in changed[lab]):
                    hit = lab
                    break
        if hit:
            explained[hit] += 1
        else:
            left.append(d)
    if os.environ.get("DIFFTEST_SEQ_DEBUG"):
        print("explain:", seq_name(infos, seq.steps), "plans", [(k, l, a[:2]) for k, l, a in plans],
              "changed", {k: sorted(v) for k, v in changed.items()},
              "flagbits", dict(flagbits), "left", left, file=sys.stderr)
    if not left:
        return Result("explained", explained=explained)
    res = Result("diverge", left, explained)
    return res


# ---- shrinking ----------------------------------------------------------------

def _state_mutations(infos, seq, s):
    has_x87 = any(infos[k].domain == "x87" for k in seq.steps)
    muts = []
    for r in range(8):
        if r == ESP:
            continue
        if s.regs[r]:
            muts.append((f"{REGS[r]}=0", lambda t, r=r: t.regs.__setitem__(r, 0)))
    muts.append(("eflags=202", lambda t: setattr(t, "eflags", 0x202)))
    if s.mxcsr != 0x1F80:
        muts.append(("mxcsr=1f80", lambda t: setattr(t, "mxcsr", 0x1F80)))
    if has_x87:
        if s.fcw != 0x27F:
            muts.append(("fcw=27f", lambda t: setattr(t, "fcw", 0x27F)))
        muts.append(("fsw cc=0", lambda t: setattr(t, "fsw", t.fsw & 0x3800)))
        for p in range(8):
            muts.append((f"fp{p}=0", lambda t, p=p: t.fp.__setitem__(p, 0.0)))
            muts.append((f"fp{p}=1", lambda t, p=p: t.fp.__setitem__(p, 1.0)))
    for i in range(8):
        if any(s.xmm[i]):
            muts.append((f"xmm{i}=0", lambda t, i=i: t.xmm.__setitem__(i, bytes(16))))
        if s.mm[i]:
            muts.append((f"mm{i}=0", lambda t, i=i: t.mm.__setitem__(i, 0)))
    for a, size in ((DATA, DATA_SIZE), (STACK, STACK_SIZE)):
        muts.append((f"mem {a:#x}=0", lambda t, a=a, size=size: t.mem.__setitem__(
            a, bytearray(size))))
    for r in range(8):
        if r != ESP:
            muts.append((f"{REGS[r]}=1", lambda t, r=r: t.regs.__setitem__(r, 1)))
    return muts


def _same_bug(orig, res):
    if res is None or res.kind != orig.kind:
        return False
    if orig.kind == "lift":
        return True
    return bool(orig.fields & res.fields) and "fault" not in res.fields - orig.fields


class Cache:
    """Builds reused across shrink rounds (same sequences, new states)."""

    def __init__(self, infos, workdir, opt, jobs):
        self.infos, self.workdir, self.opt, self.jobs = infos, Path(workdir), opt, jobs
        self.code = {}
        self.builds = {}
        self.n = 0

    def get(self, seqs):
        key = frozenset(s.key() for s in seqs)
        b = self.builds.get(key)
        if b is None:
            self.n += 1
            b = Build(self.infos, list(seqs), self.workdir / f"b{self.n}", self.opt, self.jobs)
            self.builds = {key: b}
            for sn in b.snips:
                self.code[sn.seq.key()] = sn.c
        return b


def shrink(cache, items, log=lambda *a: None, max_state_rounds=60):
    """items: [(seq, state, Result)] -> [(seq, state, Result)] minimal."""
    infos = cache.infos
    cur = list(items)
    # 1. drop steps, simplify the observer
    for _round in range(8):
        cands = []
        for ci, (seq, s, res) in enumerate(cur):
            opts = []
            if len(seq.steps) > 1:
                for j in range(len(seq.steps)):
                    st = seq.steps[:j] + seq.steps[j + 1:]
                    if _depth_range(infos, st) is None or infos[st[0]].jover:
                        continue
                    opts.append(Seq(st, _fix_variant(infos, st, seq.variant)))
            for v in (("plain",), ("flags",)):
                vv = _fix_variant(infos, seq.steps, v)
                if vv != seq.variant and _variant_rank(vv) < _variant_rank(seq.variant):
                    opts.append(Seq(seq.steps, vv))
            for o in opts:
                cands.append((ci, o))
        if not cands:
            break
        b = cache.get([o for _, o in cands])
        results = run_cases(b, [(o, cur[ci][1]) for ci, o in cands])
        progressed = set()
        for (ci, o), r in zip(cands, results):
            if ci in progressed:
                continue
            if _same_bug(cur[ci][2], r):
                cur[ci] = (o, cur[ci][1], r)
                progressed.add(ci)
        if not progressed:
            break
    # 2. simplify the state, one change at a time
    live = [(ci, _state_mutations(infos, seq, s)) for ci, (seq, s, res) in enumerate(cur)
            if res.kind != "lift"]
    pos = {ci: 0 for ci, _ in live}
    for _round in range(max_state_rounds):
        cands = []
        for ci, muts in live:
            while pos[ci] < len(muts):
                name, fn = muts[pos[ci]]
                pos[ci] += 1
                t = cur[ci][1].copy()
                fn(t)
                cands.append((ci, t))
                break
        if not cands:
            break
        b = cache.get([cur[ci][0] for ci, _ in cands])
        results = run_cases(b, [(cur[ci][0], t) for ci, t in cands])
        for (ci, t), r in zip(cands, results):
            if _same_bug(cur[ci][2], r):
                cur[ci] = (cur[ci][0], t, r)
    return cur


def _variant_rank(v):
    return {"plain": 0, "flags": 1, "jcc": 2, "cond": 3, "fuse": 4}[v[0]]


def _fix_variant(infos, steps, v):
    has_x87 = any(infos[k].domain == "x87" for k in steps)
    base = tuple(x for x in v if x != "fpsw")
    if has_x87 and base[0] != "fuse":
        base = base + ("fpsw",)
    return base


# ---- records ------------------------------------------------------------------

def state_json(s):
    d = {"regs": [f"{v:08x}" for v in s.regs], "eflags": f"{s.eflags:08x}",
         "mxcsr": f"{s.mxcsr:08x}", "fcw": f"{s.fcw:04x}", "fsw": f"{s.fsw:04x}",
         "fp": [f64_bits(x) for x in s.fp], "xmm": [x.hex() for x in s.xmm],
         "mm": [f"{v:016x}" for v in s.mm], "mem": {}}
    for a, data in s.mem.items():
        if a == OUT:
            continue
        if any(data):
            d["mem"][f"{a:08x}"] = bytes(data).hex()
    return d


def state_from_json(d):
    from .values import random_state
    s = random_state(random.Random(0))
    s.regs = [int(v, 16) for v in d["regs"]]
    s.eflags, s.mxcsr = int(d["eflags"], 16), int(d["mxcsr"], 16)
    s.fcw, s.fsw = int(d["fcw"], 16), int(d["fsw"], 16)
    s.fp = [bits_f64(q) for q in d["fp"]]
    s.xmm = [bytes.fromhex(x) for x in d["xmm"]]
    s.mm = [int(v, 16) for v in d["mm"]]
    s.mem[DATA] = bytearray(DATA_SIZE)
    s.mem[STACK] = bytearray(STACK_SIZE)
    for a, h in d["mem"].items():
        s.mem[int(a, 16)] = bytearray(bytes.fromhex(h))
    return s


def _disasm(code):
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    return [f"{i.mnemonic} {i.op_str}".strip() for i in md.disasm(code, CODE)]


def _lifted_c(cache, seq):
    c = (cache.code.get(seq.key()) if cache else "") or ""
    i = c.find("loc_")
    return c[i if i > 0 else 0:][:6000]


def repro_json(infos, seq, s, res, cfg, cache=None):
    body, bounds, code = _snip_code(infos, seq)
    c = _lifted_c(cache, seq)
    return {"lifted_c": c, "fallback": "_flags /*" in c,"steps": [infos[k].form.name for k in seq.steps],
            "variant": list(seq.variant), "code": body.hex(), "asm": _disasm(body),
            "kind": res.kind, "fields": sorted(res.fields),
            "divs": [repr(d) for d in res.divs[:12]], "explained": dict(res.explained),
            "state": state_json(s), "state_text": describe_state(s), "config": cfg}


def seq_from_names(infos, names, variant):
    by = {inf.form.name: inf.i for inf in infos}
    return Seq([by[n] for n in names], variant)


# ---- a unit of work -------------------------------------------------------------

def unit_seqs(infos, unit, rng):
    mode = unit["mode"]
    by, readers = pools(infos)
    seqs = []
    if mode == "random":
        while len(seqs) < unit["count"]:
            s = gen_random(rng, infos, by, readers)
            if s:
                seqs.append(s)
        return seqs, 0
    dropped = 0
    for i in range(unit["lo"], unit["hi"]):
        s = gen_enum(infos, mode, i, rng)
        if s is None:
            dropped += 1
        else:
            seqs.append(s)
    return seqs, dropped


def run_unit(unit, opt, states, workdir, jobs=1, shrink_max=24, log=print):
    forms, infos = meta()
    rng = random.Random(unit["seed"])
    t0 = time.time()
    seqs, dropped = unit_seqs(infos, unit, rng)
    cases = make_states(rng, infos, seqs, states)
    cache = Cache(infos, workdir, opt, jobs)
    b = cache.get(seqs)
    t_build = time.time() - t0
    results = run_cases(b, cases)
    t_run = time.time() - t0 - t_build
    # The documented gap: a join whose edges set the flags differently and
    # that has several readers keeps only the first on per-edge flags unless
    # tools.recomp --join-flags (off in every game). A case the --join-flags
    # lift gets right is that, counted as known.
    div = [i for i, r in enumerate(results) if r.kind == "diverge"]
    if div:
        jb = Build(infos, list({cases[i][0].key(): cases[i][0] for i in div}.values()),
                   Path(workdir) / "joinflags", opt, jobs, join_flags=True)
        for i, jr in zip(div, run_cases(jb, [cases[i] for i in div])):
            if jr.kind in ("ok", "explained"):
                results[i] = Result("explained", explained=Counter({"known:join-flags-off": 1}))
    # Still left at a join (a jcc over a flag writer before the readers) with
    # the lift's own fallback there (_flags, or pushfd from g_eflags): the
    # documented gap of flags at joins, counted apart ("join") so it does not
    # bury the rest. Candidates, not masked: seq-report lists them.
    for i, r in enumerate(results):
        sq = cases[i][0]
        if r.kind == "diverge" and any(infos[k].jover for k in sq.steps):
            c = b.snip(sq).c or ""
            if "_flags /*" in c or "recomp_pushfd(0u, 0u)" in c:
                r.kind = "join"
    counts = Counter()
    explained = Counter()
    skips = Counter()
    bad = []
    seen_sig = Counter()
    joins = []
    for (sq, s), r in zip(cases, results):
        counts[r.kind] += 1
        explained.update(r.explained)
        if r.kind == "skip":
            skips[r.skip] += 1
        if r.kind in ("diverge", "lift"):
            sig = (r.kind, seq_name(infos, sq.steps), r.fields)
            seen_sig[sig] += 1
            if seen_sig[sig] <= 2 and len(bad) < shrink_max:
                bad.append((sq, s, r))
        elif r.kind == "join" and len(joins) < 3:
            joins.append((sq, s, r))
    lift_seqs = {sq.key() for sq in seqs if b.snip(sq).lift_error}
    small = shrink(cache, bad) if bad else []
    cfg = {"opt": opt, "cc": os.path.basename(L.find_cc() or "?")}
    out = {"unit": unit, "config": cfg, "sequences": len(seqs), "dropped": dropped,
           "states": states, "cases": len(cases), "counts": dict(counts),
           "explained": dict(explained), "skips": dict(skips),
           "lift_failed_seqs": len(lift_seqs),
           "time": {"build": t_build, "run": t_run, "total": time.time() - t0},
           "repros": [repro_json(infos, sq, s, r, cfg, cache) for sq, s, r in small],
           "joins": [repro_json(infos, sq, s, r, cfg, cache) for sq, s, r in joins],
           "originals": [{"steps": [infos[k].form.name for k in sq.steps],
                          "variant": list(sq.variant), "fields": sorted(r.fields),
                          "divs": [repr(d) for d in r.divs[:6]]} for sq, s, r in bad]}
    return out


def plan_units(mode, shard, nshards, count, batch, seed):
    """The units of one shard."""
    units = []
    if mode == "random":
        nunits = max(1, count // batch)
        for u in range(nunits):
            g = shard * 100000 + u
            units.append({"mode": "random", "count": batch, "seed": seed * 10_000_000 + g,
                          "id": f"random-s{seed}-{g}"})
        return units
    forms, infos = meta()
    total = enum_total(infos, mode)
    per = -(-total // nshards)
    lo, hi = shard * per, min(total, (shard + 1) * per)
    for a in range(lo, hi, batch):
        units.append({"mode": mode, "lo": a, "hi": min(hi, a + batch),
                      "seed": seed * 10_000_000 + a, "id": f"{mode}-s{seed}-{a}"})
    return units


def _worker(args):
    unit, opt, states, outdir, shrink_max = args
    path = Path(outdir) / f"{unit['id']}.json"
    if path.exists():
        return str(path), "cached"
    with tempfile.TemporaryDirectory(prefix="dtseq-") as wd:
        try:
            res = run_unit(unit, opt, states, wd, jobs=1, shrink_max=shrink_max)
        except Exception as ex:
            import traceback
            res = {"unit": unit, "error": f"{type(ex).__name__}: {ex}",
                   "trace": traceback.format_exc()[-3000:]}
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(res))
    tmp.rename(path)
    return str(path), res.get("error") or res.get("counts")


def main(argv):
    ap = argparse.ArgumentParser(prog="python -m tools.difftest seq")
    ap.add_argument("--mode", default="random",
                    choices=("random", "pairs", "triples", "neutral", "pairs-x87", "pairs-sse", "pairs-mmx"))
    ap.add_argument("--count", type=int, default=2000, help="random sequences per shard")
    ap.add_argument("--batch", type=int, default=500, help="sequences per build")
    ap.add_argument("--shard", default=os.environ.get("CI_SHARD", "0/1"))
    ap.add_argument("-n", "--states", type=int, default=8)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--opt", default="-O2")
    ap.add_argument("--cc", help="compiler (DIFFTEST_CC)")
    ap.add_argument("--procs", type=int, default=int(os.environ.get("CI_JOBS", os.cpu_count() or 1)))
    ap.add_argument("--out", default="build/difftest-seq")
    ap.add_argument("--shrink-max", type=int, default=24)
    ap.add_argument("--deadline", type=float, default=0, help="stop starting units after N s")
    a = ap.parse_args(argv)
    if a.cc:
        os.environ["DIFFTEST_CC"] = a.cc
    k, n = (int(x) for x in a.shard.split("/"))
    cc = os.path.basename(L.find_cc() or "cc")
    out = Path(a.out) / f"{cc}{a.opt}"
    out.mkdir(parents=True, exist_ok=True)
    meta()       # before forking: every worker shares it
    units = plan_units(a.mode, k, n, a.count, a.batch, a.seed)
    print(f"seq {a.mode}: shard {k}/{n}, {len(units)} units, {cc} {a.opt}, "
          f"{a.states} states, {a.procs} procs -> {out}", flush=True)
    t0 = time.time()
    import multiprocessing as mp
    with mp.get_context("fork").Pool(a.procs) as pool:
        it = pool.imap_unordered(_worker, [(u, a.opt, a.states, str(out), a.shrink_max)
                                           for u in units])
        for done, (path, what) in enumerate(it, 1):
            print(f"  [{done}/{len(units)}] {Path(path).name}: {what} "
                  f"({time.time() - t0:.0f}s)", flush=True)
            if a.deadline and time.time() - t0 > a.deadline:
                print("deadline: stopping", flush=True)
                pool.terminate()
                break
    return 0


# ---- report and replay ------------------------------------------------------------

def report(argv):
    ap = argparse.ArgumentParser(prog="python -m tools.difftest seq-report")
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--json", help="write the grouped repros here")
    a = ap.parse_args(argv)
    per_cfg = defaultdict(Counter)
    expl = Counter()
    skips = Counter()
    groups = defaultdict(list)
    errors = []
    units = 0
    for d in a.dirs:
        for p in sorted(Path(d).rglob("*.json")):
            try:
                u = json.loads(p.read_text())
            except Exception:
                continue
            if "unit" not in u:
                continue
            units += 1
            if u.get("error"):
                errors.append((p.name, u["error"]))
                continue
            cfg = f"{u['config']['cc']} {u['config']['opt']}"
            c = per_cfg[cfg]
            c["units"] += 1
            c["sequences"] += u["sequences"]
            c["cases"] += u["cases"]
            c["dropped"] += u["dropped"]
            c["time"] += u["time"]["total"]
            for k, v in u["counts"].items():
                c[k] += v
            expl.update(u["explained"])
            skips.update(u["skips"])
            for r in u["repros"] + u.get("joins", []):
                key = (tuple(r["steps"]), tuple(r["fields"]), r["kind"])
                groups[key].append(r)
    print(f"{units} units")
    for cfg, c in sorted(per_cfg.items()):
        print(f"{cfg}: " + ", ".join(f"{k} {int(v)}" for k, v in sorted(c.items())))
    print("explained: " + ", ".join(f"{k} {v}" for k, v in expl.most_common()))
    print("skipped: " + ", ".join(f"{k} {v}" for k, v in skips.most_common()))
    for name, e in errors[:20]:
        print(f"ERROR {name}: {e}")
    jg = {k: v for k, v in groups.items() if k[2] == "join"}
    groups = {k: v for k, v in groups.items() if k[2] != "join"}
    print(f"{len(jg)} join-fallback sequences (flags read at a join the lift leaves "
          f"to _flags / pushfd g_eflags; first 8):")
    for key, rs in sorted(jg.items(), key=lambda kv: (-len(kv[1]), kv[0]))[:8]:
        print(f"  [join] {' ; '.join(key[0])} fields {list(key[1])} x{len(rs)}")
    print(f"{len(groups)} minimal repros (distinct steps+fields):")
    for key, rs in sorted(groups.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        r = rs[0]
        cfgs = sorted({f"{x['config']['cc']} {x['config']['opt']}" for x in rs})
        print(f"- [{r['kind']}] {' ; '.join(r['steps'])}  ({'; '.join(r['asm'])})  "
              f"fields {list(r['fields'])} x{len(rs)} in {cfgs}")
        for d in r["divs"][:4]:
            print(f"      {d}")
        print(f"      state: {r['state_text'][:300]}")
    if a.json:
        Path(a.json).write_text(json.dumps([{"n": len(rs), "configs": sorted(
            {f"{x['config']['cc']} {x['config']['opt']}" for x in rs}), **rs[0]}
            for rs in groups.values()], indent=1))
    return 0


def replay(argv):
    ap = argparse.ArgumentParser(prog="python -m tools.difftest seq-replay")
    ap.add_argument("repro", help="a repro JSON (or a list of them)")
    ap.add_argument("--opt", default=None)
    ap.add_argument("--cc", default=None)
    ap.add_argument("--show-c", action="store_true")
    ap.add_argument("--workdir")
    a = ap.parse_args(argv)
    if a.cc:
        os.environ["DIFFTEST_CC"] = a.cc
    data = json.loads(Path(a.repro).read_text())
    if isinstance(data, dict):
        data = [data]
    if isinstance(data, list) and data and "repros" in data[0]:
        data = [g["repros"][0] for g in data]       # seq-report --json groups
    data = [r for r in data if r.get("kind", "diverge") in ("diverge", "lift")]
    forms, infos = meta()
    if len(data) > 1 and not a.show_c:
        return _replay_many(a, infos, data)
    bad = 0
    for r in data:
        opt = a.opt or r["config"]["opt"]
        seq = seq_from_names(infos, r["steps"], tuple(r["variant"]))
        s = state_from_json(r["state"])
        with tempfile.TemporaryDirectory(prefix="dtreplay-") as wd:
            b = Build(infos, [seq], a.workdir or wd, opt, 1)
            res = run_cases(b, [(seq, s)])[0]
            if a.show_c:
                import glob
                for f in sorted(glob.glob(str(Path(a.workdir or wd) / "dt_funcs_0.c"))):
                    print(Path(f).read_text()[-6000:])
        print(f"{' ; '.join(r['steps'])} [{opt}]: {res.kind} {dict(res.explained)}")
        for d in res.divs:
            print(f"   {d}")
        bad += res.kind in ("diverge", "lift")
    return 1 if bad else 0


def _replay_many(a, infos, data):
    """Every repro again under today's lifter and masks, one build per
    compiler config: what is still divergent, and what is now explained,
    skipped or agrees."""
    by = defaultdict(list)
    for r in data:
        cc = a.cc or r["config"]["cc"]
        by[(cc, a.opt or r["config"]["opt"])].append(r)
    total, bad = Counter(), 0
    for (cc, opt), rs in sorted(by.items()):
        os.environ["DIFFTEST_CC"] = cc
        seqs, cases = [], []
        for r in rs:
            sq = seq_from_names(infos, r["steps"], tuple(r["variant"]))
            seqs.append(sq)
            cases.append((sq, state_from_json(r["state"])))
        with tempfile.TemporaryDirectory(prefix="dtreplay-") as wd:
            b = Build(infos, seqs, a.workdir or wd, opt, os.cpu_count() or 4)
            results = run_cases(b, cases)
        for r, res in zip(rs, results):
            total[res.kind] += 1
            if res.kind in ("diverge", "lift"):
                bad += 1
                print(f"[{res.kind}] {' ; '.join(r['steps'])} [{cc} {opt}] "
                      f"{[d.field for d in res.divs]}")
                for d in res.divs[:3]:
                    print(f"     {d}")
                print(f"     {describe_state(cases[rs.index(r)][1])[:240]}")
            elif res.kind == "skip":
                total["skip: " + res.skip] += 1
            else:
                for k_, v in res.explained.items():
                    total["explained: " + k_] += v
    print("replay:", dict(total.most_common()))
    return 1 if bad else 0


def check_named(named, states=6, seed=3, opt="-O1", workdir=None):
    """named: [(step names, variant)]. Returns descriptions of the cases that
    diverge or fail to lift (the CI test and the regressions use it)."""
    forms, infos = meta()
    rng = random.Random(seed)
    seqs = [seq_from_names(infos, names, tuple(v)) for names, v in named]
    cases = make_states(rng, infos, seqs, states)
    with tempfile.TemporaryDirectory(prefix="dtseq-") as wd:
        b = Build(infos, seqs, workdir or wd, opt, 4)
        results = run_cases(b, cases)
    bad = []
    for (sq, s), r in zip(cases, results):
        if r.kind in ("diverge", "lift"):
            bad.append(f"{seq_name(infos, sq.steps)} {sq.variant}: {r.kind} "
                       f"{[repr(d) for d in r.divs[:4]]} from {describe_state(s)}")
    return bad, Counter(r.kind for r in results)
