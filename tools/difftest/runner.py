"""Instruction-level run: forms -> snippets -> both machines -> report."""
import random
import re
import struct
import tempfile
import time
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from pathlib import Path

from . import forms as F
from . import lifted as L
from . import known
from .compare import compare
from .encode import imm32
from .machine import CODE, OUT, WINDOWS
from .ref import Reference
from .values import random_state



def observer_code(kind, cc=None):
    if kind == "flags":
        return b"\x9c\x8f\x05" + imm32(OUT)                 # pushfd; pop [OUT]
    if kind == "cond":
        b = b"".join(b"\x0f" + bytes([0x90 + k, 0x05]) + imm32(OUT + 0x10 + k)
                     for k in range(16))
        # mov eax, sentinel; cmov<cc> eax, [src]; mov [dst], eax -- each
        # cmov on its own, so one wrong condition cannot spill into the next
        b += b"".join(b"\xb8" + imm32(0x5E5E0000 + k)
                      + b"\x0f" + bytes([0x40 + k, 0x05]) + imm32(OUT + 0x80 + 4 * k)
                      + b"\xa3" + imm32(OUT + 0xC0 + 4 * k) for k in range(16))
        return b
    if kind == "jcc":
        return b"".join(bytes([0x70 + k, 0x07]) + b"\xc6\x05" + imm32(OUT + 0x20 + k) + b"\x01"
                        for k in range(16))
    if kind == "fuse":
        return bytes([0x70 + cc, 0x07]) + b"\xc6\x05" + imm32(OUT + 0x20) + b"\x01"
    if kind == "fpsw":
        return b"\xdd\x3d" + imm32(OUT + 0x40)               # fnstsw [OUT+40]
    if kind == "plain":
        return b""
    raise ValueError(kind)


def variants(form, fuse=True):
    obs = form.obs
    vs = []
    for k in ("flags", "cond", "jcc"):
        if k in obs:
            vs.append((k,))
    if "fuse" in obs and fuse:
        vs += [("fuse", cc) for cc in range(16)]
    if not vs:
        vs.append(("plain",))
    if "fpsw" in obs:
        vs[0] = vs[0] + ("fpsw",)
    return vs


def snippet(form, variant):
    code = form.code
    if variant[0] == "fuse":
        code += observer_code("fuse", variant[1])
    else:
        for k in variant:
            code += observer_code(k)
    return code


@dataclass
class FormStats:
    form: object
    runs: int = 0
    masked_design: int = 0
    faults: int = 0
    divergent: int = 0
    fields: Counter = field(default_factory=Counter)
    examples: list = field(default_factory=list)
    notes: Counter = field(default_factory=Counter)
    known: Counter = field(default_factory=Counter)
    unimpl: list = field(default_factory=list)
    lift_error: str = ""


def select(pattern=None, groups=None, exclude=None):
    forms = F.build()
    out = []
    for f in forms:
        if groups and f.group not in groups:
            continue
        if pattern and not re.search(pattern, f.name):
            continue
        if exclude and re.search(exclude, f.name):
            continue
        out.append(f)
    return out


def make_states(form, n, rng):
    states = []
    for _ in range(n):
        if form.x87:
            need, push = form.x87
            hi = max(need, min(7, 8 - push))
            depth = rng.randrange(min(need, 7), min(hi, 7) + 1)
            s = random_state(rng, x87_depth=depth, need_x87=True)
        else:
            s = random_state(rng)
        if form.prep:
            form.prep(s, rng)
        states.append(s)
    return states


def run(forms, *, states_per_form=16, seed=1, fuse=True, workdir=None, opt="-O2",
        jobs=4, reg_locals=True, join_flags=False, log=print, keep=False,
        fp_locals=None):
    t0 = time.time()
    rng = random.Random(seed)
    # 1. snippets
    image = bytearray()
    snips = []          # (form index, variant, start, end)
    for fi, form in enumerate(forms):
        for v in variants(form, fuse):
            code = snippet(form, v)
            start = CODE + len(image)
            pad = -(len(code) + 1) % 16
            image += code + b"\xc3" + b"\xcc" * pad
            snips.append((fi, v, start, start + len(code)))
    funcs = [(s, e + 1) for _, _, s, e in snips]
    tr = L.Translation(image, CODE, funcs, reg_locals=reg_locals, join_flags=join_flags,
                       fp_locals=fp_locals)
    stats = [FormStats(f) for f in forms]
    bodies = []
    snip_unimpl = {}
    live = []           # snippet indexes that lifted
    for si, (fi, v, s, e) in enumerate(snips):
        info = {"start": hex(s), "end": e + 1, "_addr": s, "size": e + 1 - s}
        try:
            code, unimpl = tr.lift(s, info)
        except Exception as ex:      # a lifter crash is a finding too
            stats[fi].lift_error = f"{type(ex).__name__}: {ex}"
            continue
        if not code:
            stats[fi].lift_error = "translate_function returned nothing"
            continue
        snip_unimpl[si] = unimpl
        if unimpl:
            stats[fi].unimpl = sorted(set(stats[fi].unimpl) | set(unimpl))
        name = f"sub_{s:08X}"
        bodies.append((name, code))
        live.append(si)
    t_lift = time.time() - t0
    # 3. lifted side
    tmp = None
    if workdir is None:
        tmp = tempfile.TemporaryDirectory(prefix="difftest-")
        workdir = tmp.name
    workdir = Path(workdir)
    parts = max(1, min(jobs * 2, len(bodies) // 150 + 1))
    exe, names, rejected = L.build_robust(workdir, bodies, parts=parts, opt=opt,
                                          jobs=jobs, reg_locals=reg_locals)
    index_of = {n: i for i, n in enumerate(names)}
    for name, err in rejected.items():
        si = live[[b[0] for b in bodies].index(name)]
        stats[snips[si][0]].lift_error = f"uncompilable C ({snips[si][1]}): {err}"
    t_build = time.time() - t0 - t_lift
    # 2. states
    form_states = [make_states(f, states_per_form, rng) for f in forms]
    all_states = []
    base_of = []
    for st in form_states:
        base_of.append(len(all_states))
        all_states.extend(st)
    jobs_list = []
    meta = []
    body_names = [b[0] for b in bodies]
    for k_live, si in enumerate(live):
        name = body_names[k_live]
        if name not in index_of:
            continue
        fn_index = index_of[name]
        fi, v, s, e = snips[si]
        n = states_per_form if v[0] != "fuse" else max(2, states_per_form // 4)
        for k in range(n):
            jobs_list.append((fn_index, base_of[fi] + k))
            meta.append((si, base_of[fi] + k))
    got = L.run(exe, workdir, WINDOWS, all_states, jobs_list)
    t_c = time.time() - t0 - t_lift - t_build
    # 4. reference
    ref = Reference(CODE, image, WINDOWS)
    for (si, st), g in zip(meta, got):
        fi, v, s, e = snips[si]
        form = forms[fi]
        s_in = all_states[st]
        r = ref.run(s, e, s_in, mmx=form.mmx or form.group == "mmx-sse")
        fs = stats[fi]
        fs.runs += 1
        mask = form.all_masks(s_in, r)
        if mask.skip:
            fs.masked_design += 1
            fs.notes[mask.skip] += 1
            continue
        if mask.note:
            fs.notes[mask.note] += 1
        if r.status:
            fs.faults += 1
            if not g.status:
                fs.notes["design: #DE not raised by lifted div/idiv"] += 1
        divs = compare(form, v, s_in, r, g, mask, snip_unimpl.get(si, ()))
        kn, divs = known.classify(form, v, s_in, divs)
        fs.known.update(kn)
        if divs:
            fs.divergent += 1
            for d in divs:
                fs.fields[d.field.split("[")[0]] += 1
            if len(fs.examples) < 3:
                fs.examples.append((v, s_in, divs))
    t_ref = time.time() - t0 - t_lift - t_build - t_c
    if tmp and not keep:
        tmp.cleanup()
    timing = {"lift": t_lift, "build": t_build, "lifted_run": t_c, "reference": t_ref,
              "total": time.time() - t0, "snippets": len(snips), "runs": len(jobs_list)}
    return stats, timing


def _table_source(names, reg_locals):
    lines = ["typedef void (*dt_fn)(void);"]
    lines += [f"void {n}(void);" for n in names]
    lines.append("dt_fn const dt_table[] = {" + ", ".join(names) + "};")
    lines.append(f"const unsigned dt_count = {len(names)}u;")
    return "\n".join(lines) + "\n"


def describe_state(s):
    from .machine import REGS
    regs = " ".join(f"{n}={v:08x}" for n, v in zip(REGS, s.regs))
    fl = f"eflags={s.eflags:08x}"
    fpu = ""
    if s.depth():
        fpu = (f" fcw={s.fcw:04x} top={s.top} st=" +
               ",".join(repr(s.fp[(s.top + i) & 7]) for i in range(s.depth())))
    return f"{regs} {fl} mxcsr={s.mxcsr:08x}{fpu}"


def report(stats, timing, log=print, verbose=False):
    total_forms = len(stats)
    bad = [s for s in stats if s.divergent or s.lift_error or
           [u for u in s.unimpl if not u.startswith("pushfd")]]
    runs = sum(s.runs for s in stats)
    design = sum(s.masked_design for s in stats)
    log(f"forms {total_forms}, snippets {timing['snippets']}, runs {runs} "
        f"({design} skipped as design limits), divergent forms {len(bad)}")
    log("time: " + ", ".join(f"{k} {v:.1f}s" for k, v in timing.items()
                             if isinstance(v, float)))
    for s in bad:
        f = s.form
        head = f"DIVERGES {f.group}: {f.name} [{f.code.hex()}]"
        if s.lift_error:
            log(f"{head}: lift error {s.lift_error}")
            continue
        extra = f" unimplemented={s.unimpl}" if s.unimpl else ""
        log(f"{head}: {s.divergent}/{s.runs} runs; fields {dict(s.fields)}{extra}")
        for v, s_in, divs in s.examples[: (3 if verbose else 1)]:
            log(f"    variant {v}: {describe_state(s_in)}")
            for d in divs[:6]:
                log(f"      {d}")
    kn = Counter()
    for s in stats:
        for k, n in s.known.items():
            kn[k] += n
    for k, n in sorted(kn.items()):
        forms_hit = sorted({s.form.name for s in stats if s.known.get(k)})
        log(f"  known [{k}]: {n} fields in {len(forms_hit)} forms ({', '.join(forms_hit[:4])}"
            f"{'...' if len(forms_hit) > 4 else ''})")
    return len(bad)
