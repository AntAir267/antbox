#!/usr/bin/env python3
"""Map addresses from one build of a game's XBE to another build of it.

Another region's compile, a patch, a demo: the same code moved. A per-game
config written against one build (seed functions, spin-wait sites, data
watches) can be carried to the other instead of found again by hand.

  code  an address that starts an instruction is matched by the
        instructions from it on, with every immediate or displacement that
        points into the image masked (those move between builds) and every
        direct branch reduced to its kind. A window that matches more than
        one place grows forward, then looks behind, until one is left.
  data  an address that is not code is found through the code that names
        it: each instruction of the from build whose operand is the address
        (or a structure base up to 0xFF below it), when its code ports, votes
        for the operand at the same place in the to build's instruction.
        A clear majority wins; split votes are reported, not guessed.

Only a unique answer is given; anything else is `?` with the reason.

  python3 -m tools.xbe_port FROM.xbe TO.xbe 0x11000 0x2A0F0 ...
  python3 -m tools.xbe_port FROM.xbe TO.xbe --file addresses.txt
  python3 -m tools.xbe_port FROM.xbe TO.xbe --toml in.toml out.toml
  python3 -m tools.xbe_port FROM.xbe TO.xbe --json in.json out.json

--toml ports every 0x literal that is an address in the from image (outside
comments), keeping its width and case; one that cannot be ported is kept
and the line gets `# NOT PORTED: ...`. --json does the same for strings
that are a hex address alone ("0x0012FAB0"), the form AntBox's game
configs use (seed_functions.json, spin_waits.json); the text is otherwise
untouched, and what was not ported is listed on stderr.

Adapted from hk21x/XboxXBERecomp tools/symbols/xbe_port.py at fee0233
(MIT, (c) 2026 TGP482): the matching rules are theirs. Here it reads the
XBE with tools/xbe_parser and decodes with tools/disasm (capstone) instead
of objdump, indexes windows by hash and data references by value (so a
config of hundreds of addresses is not one pass over the image each), and
adds --json.
"""
import argparse
import bisect
import re
import sys
from collections import defaultdict
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402
from tools.xbe_parser.xbe_parser import XBEParser  # noqa: E402

WINDOW = 12          # instructions a code address is matched by, from it on
GROW = (24, 48, 96)  # windows tried when WINDOW matches several places
BACK = (8, 24)       # instructions looked at behind, when growing is not enough
FIELD = 0x100        # a data address may be this far past the operand naming it
VOTERS = 40          # references of a data address consulted, at most

NUM = re.compile(r"0x[0-9a-fA-F]+")
SEC_WRITABLE, SEC_EXECUTABLE = 0x1, 0x4


class Image:
    """An XBE's code, decoded once: (va, text, normalised text, numbers)."""

    def __init__(self, path):
        xbe = XBEParser(str(path)).parse()
        h = xbe.header
        secs = [SectionInfo(name=s.name, virtual_addr=s.virtual_addr,
                            virtual_size=s.virtual_size, raw_addr=s.raw_addr,
                            raw_size=s.raw_size,
                            writable=bool(s.flags & SEC_WRITABLE),
                            executable=bool(s.flags & SEC_EXECUTABLE),
                            flags=hex(s.flags))
                for s in xbe.sections]
        self.img = BinaryImage(filepath=str(path), raw_data=xbe.raw_data,
                               base_address=h.base_address, image_size=h.image_size,
                               entry_point=h.entry_point,
                               kernel_thunk_addr=h.kernel_thunk_addr, sections=secs)
        self.lo = h.base_address
        self.hi = h.base_address + h.image_size
        eng = DisasmEngine(self.img)
        for s in self.img.get_code_sections():
            eng.linear_sweep(s)
        self.insns = []
        for va in sorted(eng.instructions):
            ins = eng.instructions[va]
            text = (ins.mnemonic + " " + ins.op_str).strip()
            nums = [int(x, 16) for x in NUM.findall(ins.op_str)]
            self.insns.append((va, text, sys.intern(self.norm(ins, nums)), nums))
        self.vas = [i[0] for i in self.insns]
        self.norms = [i[2] for i in self.insns]
        self._win = {}
        # Data references by value: operand -> instruction indices.
        self.refs = defaultdict(list)
        for i, (_, _, _, nums) in enumerate(self.insns):
            for x in nums:
                if self.in_image(x):
                    self.refs[x].append(i)

    def in_image(self, v):
        return self.lo <= v < self.hi

    def norm(self, ins, nums):
        if ins.call_target is not None or ins.jump_target is not None:
            return ins.mnemonic + " REL"        # a direct branch: its kind, not where
        return ins.mnemonic + " " + NUM.sub(
            lambda m: "A" if self.in_image(int(m.group(0), 16)) else m.group(0).lower(),
            ins.op_str)

    def section(self, v):
        s = self.img.get_section_at_va(v)
        return s.name if s else "?"

    def index_of(self, va):
        i = bisect.bisect_left(self.vas, va)
        return i if i < len(self.vas) and self.vas[i] == va else None

    def window(self, i, n=WINDOW):
        if n == WINDOW:
            w = self._win.get(i)
            if w is None:
                w = self._win[i] = tuple(self.norms[i:i + n])
            return w
        return tuple(self.norms[i:i + n])


class Porter:
    def __init__(self, src, dst):
        self.src, self.dst = src, dst
        self.index = defaultdict(list)          # hash of a WINDOW -> dst indices
        for i in range(len(dst.insns) - WINDOW + 1):
            self.index[hash(dst.window(i))].append(i)

    def _cands(self, key):
        return [c for c in self.index.get(hash(key), ()) if self.dst.window(c) == key]

    def code_index(self, i):
        """The to build's instruction index for the from build's i, or
        (None, why)."""
        src, dst = self.src, self.dst
        key = src.window(i)
        if len(key) < WINDOW:
            return None, "too near the end of its section"
        cands = self._cands(key)
        if len(cands) == 1:
            return cands[0], "%d instructions" % WINDOW
        if not cands:
            return None, "no match"
        for n in GROW:
            k = src.window(i, n)
            left = [c for c in cands if dst.window(c, n) == k]
            if len(left) == 1:
                return left[0], "%d instructions" % n
            if not left:
                break
            cands = left
        for back in BACK:
            if i < back:
                break
            kb = src.window(i - back, back)
            left = [c for c in cands if c >= back and dst.window(c - back, back) == kb]
            if len(left) == 1:
                return left[0], "%d after, %d before" % (WINDOW, back)
        return None, "%d places match" % len(cands)

    def port_code(self, va):
        i = self.src.index_of(va)
        j, how = self.code_index(i)
        return (self.dst.vas[j] if j is not None else None), how

    def port_data(self, va):
        src, dst = self.src, self.dst
        votes = defaultdict(int)
        used = 0
        sites = set()
        for x in range(max(src.lo, va - FIELD + 1), va + 1):
            sites.update(src.refs.get(x, ()))
        for i in sorted(sites):
            nums = src.insns[i][3]
            norm = src.norms[i]
            # The instruction's code, ported from a little before it (its
            # function's context) or from it.
            for start in (max(0, i - 6), i):
                j0, _ = self.code_index(start)
                if j0 is not None:
                    break
            if j0 is None:
                continue
            j = j0 + (i - start)
            if j >= len(dst.insns) or dst.norms[j] != norm:
                continue
            dnums = dst.insns[j][3]
            if len(dnums) != len(nums):
                continue
            for x, y in zip(nums, dnums):
                if src.in_image(x) and 0 <= va - x < FIELD:
                    votes[y + (va - x)] += 1
            used += 1
            if used >= VOTERS:
                break
        if not votes:
            if not sites:
                return None, "no instruction names it"
            return None, "no instruction that names it matched"
        best = sorted(votes.items(), key=lambda kv: -kv[1])
        if len(best) > 1 and best[1][1] * 2 >= best[0][1]:
            return None, "votes split " + ", ".join("%#x:%d" % kv for kv in best[:3])
        return best[0][0], "%d of %d votes" % (best[0][1], sum(votes.values()))

    def port(self, va):
        if self.src.index_of(va) is not None:
            return self.port_code(va)
        if not self.src.in_image(va):
            return None, "not in the from image"
        return self.port_data(va)


def _fmt_like(orig, value):
    """value in the width and case of the literal orig ("0x0012FAB0"):
    lower case only when orig had lower-case digits, as AntBox writes upper."""
    digits = orig[2:]
    s = "%0*X" % (len(digits), value)
    if any(c.islower() for c in digits):
        s = s.lower()
    return orig[:2] + s


def port_toml(porter, text):
    """(new text, misses)."""
    out, misses = [], []
    for line in text.splitlines(keepends=True):
        body, sep, comment = _split_comment(line)
        notes = []

        def sub(m):
            v = int(m.group(0), 16)
            if not porter.src.in_image(v):
                return m.group(0)
            to, how = porter.port(v)
            if to is None:
                notes.append("%s: %s" % (m.group(0), how))
                misses.append((m.group(0), how))
                return m.group(0)
            return _fmt_like(m.group(0), to)

        body = NUM.sub(sub, body)
        nl = "\n" if line.endswith("\n") else ""
        if notes:
            core = (body + sep + comment).rstrip("\n")
            line = core + "  # NOT PORTED: " + "; ".join(notes) + nl
        else:
            line = body + sep + comment
        out.append(line)
    return "".join(out), misses


def _split_comment(line):
    """(before, '#', after) outside TOML strings; ('line', '', '') if none."""
    q = None
    for k, c in enumerate(line):
        if q:
            if c == "\\" and q == '"':
                continue
            if c == q:
                q = None
        elif c in "\"'":
            q = c
        elif c == "#":
            return line[:k], "#", line[k + 1:]
    return line, "", ""


JSON_HEX = re.compile(r'"(0x[0-9a-fA-F]+)"')


def port_json(porter, text):
    misses = []

    def sub(m):
        lit = m.group(1)
        v = int(lit, 16)
        if not porter.src.in_image(v):
            return m.group(0)
        to, how = porter.port(v)
        if to is None:
            misses.append((lit, how))
            return m.group(0)
        return '"' + _fmt_like(lit, to) + '"'

    return JSON_HEX.sub(sub, text), misses


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Map addresses from one build of an XBE to another (code by masked "
                    "instructions, data by the operands of matched code).")
    ap.add_argument("from_xbe")
    ap.add_argument("to_xbe")
    ap.add_argument("addrs", nargs="*", help="addresses (hex)")
    ap.add_argument("--file", help="a text file; every 0x... or 6-8 digit hex in it")
    ap.add_argument("--toml", nargs=2, metavar=("IN", "OUT"), help="port a TOML config")
    ap.add_argument("--json", nargs=2, metavar=("IN", "OUT"), help="port a JSON config")
    args = ap.parse_args(argv)
    if not (args.addrs or args.file or args.toml or args.json):
        ap.error("give addresses, --file, --toml or --json")

    porter = Porter(Image(args.from_xbe), Image(args.to_xbe))

    for opt, fn in ((args.toml, port_toml), (args.json, port_json)):
        if not opt:
            continue
        text, misses = fn(porter, Path(opt[0]).read_text(encoding="utf-8"))
        Path(opt[1]).write_text(text, encoding="utf-8")
        for lit, how in misses:
            print("%s: not ported: %s" % (lit, how), file=sys.stderr)
        print("%s: %d values not ported" % (opt[1], len(misses)))

    addrs = [int(a, 16) for a in args.addrs]
    if args.file:
        addrs += [int(t, 16) for t in re.findall(r"0x[0-9A-Fa-f]+|\b[0-9A-Fa-f]{6,8}\b",
                                                 Path(args.file).read_text())]
    for va in addrs:
        to, how = porter.port(va)
        print("%#010x %10s  %-8s %s" % (va, "%#010x" % to if to is not None else "?",
                                        porter.src.section(va), how))
    return 0


if __name__ == "__main__":
    sys.exit(main())
