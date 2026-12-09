"""
An XBE as the XDK signature matcher sees it: a masked linear sweep of its code
sections and rolling hashes over the masked bytes.

Reimplemented in Python from hk21x/XboxXBERecomp tools/symbols/main.cpp
(commit db977b4, MIT, (c) 2026 TGP482; see xdk/NOTICE), struct Image. The
tables in xdk/<build>/signatures.toml were written by that program, so every
rule that decides a hash -- which bytes are masked, where the sweep restarts,
the hash itself -- follows it exactly; a difference here and no signature
matches. hk21x decodes with Zydis, this uses capstone (the toolkit's decoder
everywhere else); the two agree on what compilers emit, and matching hk21x's
own tables on real titles of their builds is the check that they agree
enough (2026-12-01: 141 byte matches in Double-S.T.E.A.L 2 with the 5849
table signed from Splinter Cell Double Agent).
"""

import bisect
import struct
from array import array
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

import capstone
from capstone import x86

MASK64 = (1 << 64) - 1
K_MUL = 0x100000001B3  # FNV 64-bit prime, the rolling hash base
K_MASKED = 0x100       # above every byte value: an address or rel32 sits here
K_MAX_INSN = 15
K_ALIGN = 16           # function alignment the linker pads to

# fingerprint constants below K_SMALL or from K_NEGATIVE up are frame and
# counter noise (main.cpp kSmall, kNegative)
K_SMALL = 0x40
K_NEGATIVE = 0xFFFFFF00

REGS = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
_REG_BIT = {r: 1 << i for i, r in enumerate(REGS) if r != "esp"}
for _i, (_d, _w, _b) in enumerate((("eax", "ax", "al"), ("ecx", "cx", "cl"),
                                    ("edx", "dx", "dl"), ("ebx", "bx", "bl"))):
    _REG_BIT[_w] = _REG_BIT[_b] = _REG_BIT[_d]
    _REG_BIT[_b[0] + "h"] = _REG_BIT[_d]
for _d, _w in (("ebp", "bp"), ("esi", "si"), ("edi", "di")):
    _REG_BIT[_w] = _REG_BIT[_d]
CALL_CLOBBERS = 0x7  # eax ecx edx

# operand values taken as image addresses; one range for every title so the
# masks agree between the signing title and the scanned one (main.cpp IsAddr)
def is_addr(v: int) -> bool:
    return 0x10000 <= v < 0x4000000


XBE_EXECUTABLE = 4
# sections never swept even when marked executable (main.cpp GuessCode)
_DATA_NAMES = {".rdata", ".data", ".data1", ".XTLID", "DOLBY", "XON_RD", "dsstdfx"}


@dataclass
class Section:
    name: str
    va: int
    vsize: int
    raw: int
    rsize: int
    flags: int = XBE_EXECUTABLE


@dataclass
class Library:
    name: str
    build: int
    qfe: int = 0


@dataclass
class Insn:
    """What the matcher needs of one decoded instruction."""
    va: int
    length: int
    mnemonic: str
    kind: str              # call, ret, cond, jmp, stop (int3/hlt), other
    rel: bool              # first immediate is pc-relative
    rel32: bool
    target: Optional[int]  # pc-relative target
    disp: Optional[Tuple[int, int, int]]   # (offset, size, value u32)
    imm32: List[Tuple[int, int, bool]]     # (offset, value u32, relative)
    imms: List[int]        # every immediate operand value, u32
    rd: int = 0
    wt: int = 0
    stack: bool = False
    reads_nothing: bool = False


def guess_code(sections: List[Section]) -> List[str]:
    """Names of the sections to sweep: executable, not known data."""
    r = []
    for s in sections:
        n = s.name
        if (not (s.flags & XBE_EXECUTABLE) or n in _DATA_NAMES or n.startswith("$$")
                or (len(n) > 4 and n.endswith("DATA"))):
            continue
        if n not in r:
            r.append(n)
    return r


class Code:
    """One swept section."""

    def __init__(self, name: str, va: int, b: bytes):
        self.name = name
        self.va = va
        self.b = b
        n = len(b)
        self.m = array("H", iter(b))          # byte, or K_MASKED
        self.start = bytearray(n)       # 1 where the sweep decoded a start
        self.h: Optional[array] = None  # prefix hashes, h[i] covers m[0:i]

    def __len__(self):
        return len(self.b)


class Image:
    """An XBE's sections, libraries and .XTLID, with the masked sweep."""

    def __init__(self, data: bytes, sections: List[Section],
                 libraries: List[Library] = (), title_id: int = 0, entry: int = 0,
                 kernel_thunk: int = 0):
        self.data = data
        self.sections = list(sections)
        self.libraries = list(libraries)
        self.title_id = title_id
        self.entry = entry
        self.kernel_thunk = kernel_thunk
        self.code: List[Code] = []
        self.calls: List[int] = []
        self.labels = set()
        self._cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self._cs.detail = True
        self._decoded: Dict[int, Optional[Insn]] = {}
        self._code_starts: List[int] = []
        self._exports = None

    # -- loading ----------------------------------------------------------

    @classmethod
    def from_xbe(cls, path: str) -> "Image":
        """Read an XBE with AntBox's own parser (tools/xbe_parser)."""
        from tools.xbe_parser.xbe_parser import XBEParser
        x = XBEParser(path).parse()
        secs = [Section(s.name, s.virtual_addr, s.virtual_size, s.raw_addr,
                        s.raw_size, s.flags) for s in x.sections]
        libs = [Library(l.name, l.build, l.flags & 0x1FFF) for l in x.libraries]
        return cls(x.raw_data, secs, libs, x.certificate.title_id,
                   x.header.entry_point, x.header.kernel_thunk_addr)

    @classmethod
    def from_bytes(cls, data: bytes) -> "Image":
        """The same from the file's bytes (the disassembler holds them)."""
        from tools.xbe_parser.xbe_parser import XBEParser
        p = XBEParser.__new__(XBEParser)
        p.filepath = ""
        p.data = data
        x = p.parse()
        secs = [Section(s.name, s.virtual_addr, s.virtual_size, s.raw_addr,
                        s.raw_size, s.flags) for s in x.sections]
        libs = [Library(l.name, l.build, l.flags & 0x1FFF) for l in x.libraries]
        return cls(x.raw_data, secs, libs, x.certificate.title_id,
                   x.header.entry_point, x.header.kernel_thunk_addr)

    def u32(self, off: int) -> int:
        return struct.unpack_from("<I", self.data, off)[0]

    def u32_at(self, va: int) -> Optional[int]:
        """The dword at an image address, None where the file has no bytes."""
        s = self.section_at(va)
        if s is None or va + 4 > s.va + min(s.rsize, s.vsize):
            return None
        return self.u32(s.raw + va - s.va)

    def section_at(self, va: int) -> Optional[Section]:
        for s in self.sections:
            if s.va <= va < s.va + s.vsize:
                return s
        return None

    def is_ltcg(self) -> bool:
        return any(l.name.endswith("LTCG") and len(l.name) > 4 for l in self.libraries)

    # -- decoding ---------------------------------------------------------

    def code_at(self, va: int) -> Optional[Code]:
        i = bisect.bisect_right(self._code_starts, va) - 1
        if i >= 0:
            c = self.code[i]
            if va < c.va + len(c):
                return c
        return None

    def _make(self, ci) -> Insn:
        grp = ci.groups
        mn = ci.mnemonic
        rel = capstone.CS_GRP_BRANCH_RELATIVE in grp
        if capstone.CS_GRP_CALL in grp:
            kind = "call"
        elif capstone.CS_GRP_RET in grp or capstone.CS_GRP_IRET in grp:
            kind = "ret"
        elif mn in ("jmp", "ljmp"):
            kind = "jmp"
        elif rel:
            kind = "cond"  # jcc, jecxz, loop: Zydis's COND_BR
        elif mn in ("int3", "hlt"):
            kind = "stop"
        else:
            kind = "other"
        raw = ci.bytes
        target = None
        rel32 = False
        imm32 = []
        if mn in ("ljmp", "lcall") and raw[0] in (0x9A, 0xEA) and len(raw) == 7:
            # far pointer: Zydis's first immediate is the 32-bit offset at 1
            imm32.append((1, struct.unpack_from("<I", raw, 1)[0], False))
        elif ci.imm_size == 4 and ci.imm_offset and ci.imm_offset + 4 <= len(raw):
            v = struct.unpack_from("<I", raw, ci.imm_offset)[0]
            if rel:
                rel32 = True
            imm32.append((ci.imm_offset, v, rel))
        if rel:
            for op in ci.operands:
                if op.type == x86.X86_OP_IMM:
                    target = op.imm & 0xFFFFFFFF
        disp = None
        if ci.disp_size:
            disp = (ci.disp_offset, ci.disp_size, ci.disp & 0xFFFFFFFF)
        imms = [op.imm & 0xFFFFFFFF for op in ci.operands if op.type == x86.X86_OP_IMM]
        insn = Insn(ci.address, ci.size, mn, kind, rel, rel32, target, disp, imm32, imms)
        return insn

    def _regs(self, ci, insn: Insn) -> None:
        """Registers read and written, and whether it touches the stack
        (main.cpp OperandRegisters, ReadsNothing)."""
        ops = ci.operands
        stack = bool(ops) and ops[0].type == x86.X86_OP_REG and ci.reg_name(ops[0].reg) == "esp"
        for op in ops:
            if op.type == x86.X86_OP_MEM and op.mem.base and ci.reg_name(op.mem.base) == "esp":
                stack = True
        # pushes, pops, calls and returns address the stack through hidden operands
        if insn.mnemonic.split()[-1] in ("push", "pop", "call", "ret", "pushal", "popal",
                                         "pushfd", "popfd", "enter", "leave", "retf"):
            stack = True
        try:
            r, w = ci.regs_access()
        except capstone.CsError:
            r, w = [], []
        rd = 0
        for x in r:
            rd |= _REG_BIT.get(ci.reg_name(x), 0)
        wt = 0
        for x in w:
            wt |= _REG_BIT.get(ci.reg_name(x), 0)
        vis = [op for op in ops]
        same = (len(vis) == 2 and vis[0].type == x86.X86_OP_REG and vis[1].type == x86.X86_OP_REG
                and vis[0].reg == vis[1].reg)
        clear = insn.mnemonic in ("xor", "sub", "sbb")
        push_reg = insn.mnemonic == "push" and len(vis) == 1 and vis[0].type == x86.X86_OP_REG
        insn.rd, insn.wt, insn.stack = rd, wt, stack
        insn.reads_nothing = (same and clear) or push_reg

    def decode_raw(self, b, off: int, va: int, full: bool = False) -> Optional[Insn]:
        """Decode one instruction at b[off] as address va."""
        chunk = bytes(b[off:off + K_MAX_INSN])
        for ci in self._cs.disasm(chunk, va, 1):
            insn = self._make(ci)
            if full:
                self._regs(ci, insn)
            return insn
        return None

    def decode(self, va: int, full: bool = False) -> Optional[Insn]:
        key = va if not full else -va - 1
        if key in self._decoded:
            return self._decoded[key]
        c = self.code_at(va)
        insn = self.decode_raw(c.b, va - c.va, va, full) if c else None
        self._decoded[key] = insn
        return insn

    # -- the sweep (main.cpp Image::Sweep) ----------------------------------

    def _sweep_one(self, c: Code, o: int, insn: Optional[Insn]) -> int:
        c.start[o] = 1
        # zero fill between library data and code would swallow the next
        # function's first bytes
        if insn is None or not c.b[o]:
            c.m[o] = c.b[o]
            return 1
        n = insn.length
        for i in range(n):
            c.m[o + i] = c.b[o + i]
            if i:
                c.start[o + i] = 0
        if insn.disp and insn.disp[1] == 4 and is_addr(insn.disp[2]):
            d = insn.disp[0]
            for i in range(4):
                c.m[o + d + i] = K_MASKED
        for off, v, rel in insn.imm32:
            if rel or is_addr(v):
                for i in range(4):
                    c.m[o + off + i] = K_MASKED
        if insn.kind == "call" and insn.rel32:
            self.calls.append(insn.target)
        elif insn.rel and (insn.kind == "cond" or not insn.rel32):
            self.labels.add(insn.target)
        return n

    def _sweep_section(self, c: Code) -> None:
        b = c.b
        n = len(b)
        o = 0
        cs = self._cs
        while o < n:
            if not b[o]:
                self._sweep_one(c, o, None)
                o += 1
                continue
            # decode a window at a time; capstone stops at an undecodable
            # byte, and a zero first byte must be stepped over alone, so the
            # loop restarts there
            base = o
            for ci in cs.disasm(b[o:o + 0x4000], c.va + o):
                if not b[o]:
                    break
                o += self._sweep_one(c, o, self._make(ci))
            if o == base:
                self._sweep_one(c, o, None)
                o += 1

    def _follow_calls(self) -> None:
        for va in list(self.calls):
            c = self.code_at(va)
            if c is None or c.start[va - c.va]:
                continue
            o = va - c.va
            # stops once decoding falls back in step with a start the sweep has
            while True:
                insn = self.decode_raw(c.b, o, c.va + o) if c.b[o] else None
                o += self._sweep_one(c, o, insn)
                if not (o < len(c) and not c.start[o]):
                    break

    @staticmethod
    def _hash_masks(c: Code) -> None:
        h = array("Q", bytes(8 * (len(c) + 1)))
        acc = 0
        m = c.m
        for i in range(len(c)):
            acc = (acc * K_MUL + m[i] + 1) & MASK64  # + 1 so zero bytes count
            h[i + 1] = acc
        c.h = h

    def sweep(self, names: Optional[List[str]] = None) -> None:
        if names is None:
            names = guess_code(self.sections)
        for s in self.sections:
            if s.name not in names:
                continue
            n = min(s.vsize, s.rsize)
            self.code.append(Code(s.name, s.va, self.data[s.raw:s.raw + n]))
        self.code.sort(key=lambda c: c.va)
        self._code_starts = [c.va for c in self.code]
        for c in self.code:
            self._sweep_section(c)
        self._follow_calls()
        self.calls = sorted(set(self.calls))
        for c in self.code:
            self._hash_masks(c)

    # -- hashing ----------------------------------------------------------

    def is_instruction_start(self, va: int) -> bool:
        c = self.code_at(va)
        return bool(c and c.start[va - c.va])

    def hash(self, va: int, n: int) -> Optional[int]:
        c = self.code_at(va)
        if c is None or not n or va - c.va + n > len(c):
            return None
        a = va - c.va
        return (c.h[a + n] - c.h[a] * pow(K_MUL, n, 1 << 64)) & MASK64

    def find_hashes(self, c: Code, n: int, want) -> List[Tuple[int, int]]:
        """(offset, hash) of every sweep start in c whose n masked bytes hash
        into want."""
        h = c.h
        p = pow(K_MUL, n, 1 << 64)
        last = len(c) - n
        r = []
        for o in self._starts_of(c):
            if o > last:
                break
            v = (h[o + n] - h[o] * p) & MASK64
            if v in want:
                r.append((o, v))
        return r

    def _starts_of(self, c: Code) -> List[int]:
        s = getattr(c, "_starts", None)
        if s is None:
            st = c.start
            s = [o for o in range(len(c)) if st[o]]
            c._starts = s
        return s

    # -- walking a function -------------------------------------------------

    def extent(self, va: int, bound: int) -> int:
        """Reachable code from va, branches followed while below bound."""
        work = [va]
        seen = set()
        end = va
        while work:
            p = work.pop()
            while va <= p < bound and p not in seen:
                seen.add(p)
                insn = self.decode(p)
                if insn is None:
                    break
                q = p + insn.length
                end = max(end, q)
                if insn.kind in ("ret", "stop"):
                    break
                if insn.kind in ("jmp", "cond") and insn.rel:
                    work.append(insn.target)
                if insn.kind == "jmp":
                    break
                p = q
        return end - va

    def walk(self, va: int, n: int, full: bool = False):
        p = va
        i = 0
        while p < va + n:
            insn = self.decode(p, full)
            if insn is None:
                return
            yield i, insn
            i += 1
            p += insn.length

    def external_targets(self, va: int, n: int) -> List[int]:
        r = []
        for _i, insn in self.walk(va, n):
            if insn.rel32:
                t = insn.target
                if t < va or t >= va + n:
                    r.append(t)
        return r

    def trace(self, va: int, n: int, sig) -> None:
        """Constants, ret sizes and entry registers of the code reachable in
        [va, va + n) (main.cpp Image::Trace)."""
        sig.shape = True
        seen: Dict[int, int] = {}
        work = [(va, 0)]
        while work:
            p, wr = work.pop()
            while va <= p < va + n:
                prev = seen.get(p)
                first = prev is None
                # every register written on all earlier paths here is written
                # on this one too: nothing new
                if not first and not (prev & ~wr):
                    break
                if not first:
                    wr &= prev
                seen[p] = wr
                insn = self.decode(p, full=True)
                if insn is None:
                    break
                rd = 0 if insn.reads_nothing else insn.rd
                sig.regs |= rd & ~wr & 0xFF
                wr |= insn.wt
                if insn.kind == "call":
                    wr |= CALL_CLOBBERS
                if first and not insn.stack and not insn.rel:
                    self._add_constants(insn, sig)
                if insn.kind == "ret":
                    v = insn.imms[0] if insn.imms else 0
                    if v not in sig.ret:
                        sig.ret.append(v)
                if insn.kind in ("ret", "stop"):
                    break
                if insn.kind == "cond" and insn.rel:
                    work.append((insn.target, wr))
                if insn.kind == "jmp":
                    if not insn.rel:
                        break
                    p = insn.target
                else:
                    p += insn.length
        sig.k.sort()
        sig.ret.sort()

    def _add_constants(self, insn: Insn, sig) -> None:
        c = self.code_at(insn.va)
        if insn.disp:
            self._add_constant(c, insn.disp[2], sig)
        for v in insn.imms:
            self._add_constant(c, v, sig)

    def _add_constant(self, c: Code, v: int, sig) -> None:
        # a library section does not point into .text, so an address there is
        # a constant such as a GPU command
        at = self.section_at(v) if is_addr(v) else None
        text_in_library = c.name != ".text" and at is not None and at.name == ".text"
        if K_SMALL <= v < K_NEGATIVE and (not is_addr(v) or text_in_library):
            sig.k.append(v)

    # -- likely function starts (main.cpp Starts, StartsAfterEnd) ----------

    def starts_after_end(self, va: int) -> bool:
        c = self.code_at(va)
        if c is None:
            return False
        o = va - c.va
        if not o:
            return True
        if not c.start[o] or va in self.labels:
            return False
        p = o - 1
        while p and not c.start[p]:
            p -= 1
        insn = self.decode(c.va + p)
        if insn is None or p + insn.length != o:
            return False
        return insn.kind in ("ret", "jmp") or insn.mnemonic in ("int3", "nop")

    def starts(self) -> List[int]:
        r = set(va for va in self.calls if self.is_instruction_start(va))
        lo = min((c.va for c in self.code), default=0)
        hi = max((c.va + len(c) for c in self.code), default=0)
        for s in self.sections:
            n = min(s.vsize, s.rsize)
            raw = self.data[s.raw:s.raw + n]
            for phase in range(4):
                cnt = (len(raw) - phase) // 4
                if cnt <= 0:
                    continue
                vals = set(struct.unpack_from("<%dI" % cnt, raw, phase))
                for v in vals:
                    if lo <= v < hi and self.starts_after_end(v):
                        r.add(v)
        for c in self.code:
            va = (c.va + K_ALIGN - 1) & ~(K_ALIGN - 1)
            while va - c.va < len(c):
                if self.starts_after_end(va):
                    r.add(va)
                va += K_ALIGN
        return sorted(r)

    # -- .XTLID ---------------------------------------------------------------

    def exports(self) -> List[Tuple[int, int]]:
        """.XTLID: (export id, address) pairs."""
        if self._exports is None:
            r = []
            for s in self.sections:
                if s.name != ".XTLID":
                    continue
                n = min(s.vsize, s.rsize)
                for o in range(0, n - 7, 8):
                    r.append((self.u32(s.raw + o), self.u32(s.raw + o + 4)))
            self._exports = r
        return self._exports

    def operand(self, va: int, n: int, insn_index: int, imm: bool) -> Optional[int]:
        """The 32-bit immediate or displacement of instruction insn_index of
        the function at va (main.cpp Image::Operand)."""
        r = None
        for i, insn in self.walk(va, n):
            if i != insn_index:
                continue
            if imm:
                for _off, v, rel in insn.imm32:
                    if not rel:
                        r = v
            elif insn.disp and insn.disp[1] == 4:
                r = insn.disp[2]
        return r
