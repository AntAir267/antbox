"""Lifter instruction coverage: every IA-32 instruction form, classified.

  python -m tools.difftest cover list [--scope run]          # the enumeration
  python -m tools.difftest cover run --shard K/N --out DIR [-n 32] [--opt -O2]
  python -m tools.difftest cover freq --out FREQ.json XBE FUNCTIONS_JSON [...]
  python -m tools.difftest cover report DIR... [--freq FREQ.json ...] [--json OUT]

A *form* is one opcode (map, mandatory prefix, /digit) x operand size x
register class (r8 low, r8 high, r16, r32, mm, xmm, st(0), st(i)) or memory
operand x the prefixes that change it (66, rep/repe/repne, lock, segment
overrides, 67). The encodings are produced by walking the one-byte, 0F and
x87 maps with Capstone as the decoder (an encoding Capstone rejects is not an
instruction), so nothing is listed by hand: `form_key()` names a decoded
instruction the same way whether it comes from the enumeration or from a
game's code, which is how `freq` ranks the forms.

Every form is lifted (tools/recomp, as a regen does) and, where the
reference can run it, compared with Unicorn from random states exactly as
the instruction-level difftest compares its catalogue (runner.py). A form the
catalogue (forms.py/forms_fp.py) already holds runs as the catalogue form,
with its masks; the rest run as generic forms whose masks are the SDM's
undefined flags for the mnemonic (`sdm_mask`) and, for x87/SSE/MMX, the
masks of the catalogue form with the same mnemonic. Each form ends in one
class:

  correct     lifted, compiled, and no divergence the masks do not explain
  rejected    the lifter raised, returned nothing, or its C did not compile
  stubbed     the lift carries RECOMP_UNIMPL (a logged no-op)
  wrong       a divergence no mask or known class (known.py) explains
  not-run     lifted without a stub, but the reference cannot be compared:
              the scope says why (control flow, system, segment bases, 16-bit
              addressing; see SCOPES)

Generated code only: nothing here reads a game file except `freq`, which runs
locally and writes counts.
"""
import argparse
import json
import os
import re
import struct
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CsError
from capstone import x86_const as XC

from tools.recomp.pentium3 import mmx_without_opsize

from .machine import (CF, PF, AF, ZF, SF, OF, ARITH, DATA, STACK, OUT)

# ---- scopes -----------------------------------------------------------------
# Why a lifted form is not compared with the reference (harness notes, not
# lifter tasks).
SCOPES = {
    "run": "compared with Unicorn",
    "flow": "control transfer to another function or an indirect target: "
            "the function structure carries it (call/ret/jmp tests in "
            "tools/recomp); not a snippet",
    "system": "privileged, I/O, or host-dependent (cpuid, rdtsc): the oracle "
              "runs at CPL0 with no devices, the lift calls the runtime",
    "segment": "a segment register or a segment base (fs/gs, far pointers): "
               "the oracle's flat GDT-less segments are not the Xbox's",
    "undoc": "an undocumented alias (FSTP1 D9 D8+i, FFREEP, FENI/FDISI/"
             "FSETPM, SALC, INT1, UD1, SAL's /6) or an SDM-undefined form "
             "(BSWAP r16): no compiler emits it",
    "addr16": "67 (16-bit addressing) reaches only the low 64 KiB, which the "
              "sandbox does not map",
}

FLOW = {"call", "ret", "retf", "iret", "iretd", "ljmp", "lcall", "int", "int3",
        "into", "int1", "syscall", "sysenter", "sysexit", "sysret"}
SYSTEM = {"hlt", "cli", "sti", "in", "out", "insb", "insw", "insd", "outsb",
          "outsw", "outsd", "lgdt", "sgdt", "lidt", "sidt", "lldt", "sldt",
          "ltr", "str", "lmsw", "smsw", "invlpg", "invd", "wbinvd", "wrmsr",
          "rdmsr", "rdpmc", "rdtsc", "cpuid", "clts", "lar", "lsl", "verr",
          "verw", "ud2", "ud0", "ud1", "rsm", "arpl", "bound", "monitor",
          "mwait", "swapgs", "rdtscp", "xgetbv", "xsetbv", "vmcall",
          "vmlaunch", "vmresume", "vmxoff", "icebp",
          "rep insb", "rep insd", "rep insw", "rep outsb", "rep outsd",
          "rep outsw", "prefetchnta", "prefetcht0", "prefetcht1",
          "prefetcht2", "prefetch", "prefetchw", "nop", "fnop"}
SEGMENT = {"lds", "les", "lfs", "lgs", "lss", "ljmp", "lcall"}
SEG_PREFIX = {0x26: "es", 0x2E: "cs", 0x36: "ss", 0x3E: "ds", 0x64: "fs", 0x65: "gs"}

# Capstone groups beyond the Pentium III's MMX/SSE and SSE2 (the oracle runs
# those too, but they are not IA-32 forms any Xbox title or its compilers
# emit; listed in the report as out of the enumeration).
_LATER = set()
for _g in ("SSE3", "SSSE3", "SSE41", "SSE42", "SSE4A", "AVX", "AVX2", "AVX512",
           "3DNOW", "AES", "PCLMUL", "FMA", "FMA4", "XOP", "BMI", "BMI2", "ADX",
           "SHA", "TBM", "F16C", "RTM", "HLE", "VTX", "SVM", "SMAP", "CLWB",
           "MPX", "SGX", "CLFLUSHOPT", "FSGSBASE", "RDRAND", "RDSEED"):
    _v = getattr(XC, "X86_GRP_" + _g, None)
    if _v is not None:
        _LATER.add(_v)

# Later than the Pentium 4's IA-32 + SSE2 where Capstone sets no group: left
# out with the groups above.
_LATER_MN = re.compile(
    r"^(bnd\w*|rdssp\w|incssp\w|rstorssp|saveprevssp|clrssbsy|setssbsy|wrss\w|"
    r"wruss\w|endbr\d+|xsave\w*|xrstor\w*|clwb|clflushopt|cldemote|popcnt|lzcnt|"
    r"tzcnt|rdrand|rdseed|rdpid|ptwrite|tpause|umwait|umonitor|encl[suv]|"
    r"wrpkru|rdpkru|mwaitx|monitorx|wbnoinvd|vm\w+|invept|invvpid|invpcid|"
    r"movbe|crc32|adcx|adox|xbegin|xend|xabort|xtest|sha\w+|aes\w+|pconfig|"
    r"clzero|rdpru|serialize|invlpga|stac|clac|skinit|stgi|clgi|getsec|"
    r"fisttp|prefetchwt1|prefetchw|movdiri|movdir64b|enqcmd\w*|ud0|"
    r"monitor|mwait|lddqu|movddup|movshdup|movsldup|haddp\w|hsubp\w|addsubp\w)$")
# Undocumented x87 aliases (FSTP1 = D9 D8+i; FENI/FDISI/FSETPM, no-ops since
# the 387): their own scope, never emitted by a compiler.
_UNDOC_MN = {"fstpnce", "fdisi8087_nop", "feni8087_nop", "fsetpm", "ffreep",
             "salc", "int1", "ud1"}

_md = Cs(CS_ARCH_X86, CS_MODE_32)
_md.detail = True

# ---- keys -------------------------------------------------------------------

_HIGH8 = {"ah", "ch", "dh", "bh"}
_SEGREGS = {"es", "cs", "ss", "ds", "fs", "gs"}
GROUP_OPCODES = {(0x80,), (0x81,), (0x82,), (0x83,), (0x8F,), (0xC0,), (0xC1,),
                 (0xC6,), (0xC7,), (0xD0,), (0xD1,), (0xD2,), (0xD3,), (0xF6,),
                 (0xF7,), (0xFE,), (0xFF,), (0x0F, 0xBA), (0x0F, 0x00),
                 (0x0F, 0x01), (0x0F, 0x18), (0x0F, 0x71), (0x0F, 0x72),
                 (0x0F, 0x73), (0x0F, 0xAE), (0x0F, 0xC7),
                 (0xD8,), (0xD9,), (0xDA,), (0xDB,), (0xDC,), (0xDD,), (0xDE,),
                 (0xDF,)}


# cmpps/cmpss/cmppd/cmpsd with an immediate predicate: Capstone names the
# predicate (cmpltps); one form whatever the predicate
_CMP_PRED = re.compile(r"^cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ps|ss|pd|sd)$")


def _opcode_bytes(insn):
    """The opcode as encoded (map escapes kept, +r register bits cleared)."""
    raw = bytes(insn.bytes)
    i = 0
    while i < len(raw) and raw[i] in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66,
                                      0x67, 0xF0, 0xF2, 0xF3):
        i += 1
    op = raw[i:i + 1]
    if op == b"\x0f":
        op = raw[i:i + 2]
        if op[1:2] in (b"\x38", b"\x3a"):
            op = raw[i:i + 3]
    o = op[-1]
    if len(op) == 1 and (0x40 <= o <= 0x5F or 0x91 <= o <= 0x97 or 0xB0 <= o <= 0xBF):
        o &= 0xF8
    if len(op) == 2 and 0xC8 <= o <= 0xCF:
        o = 0xC8
    op = op[:-1] + bytes([o])
    return op, raw[i + len(op):]


def _operand_shape(insn, o):
    if o.type == XC.X86_OP_REG:
        n = insn.reg_name(o.reg)
        if n in _SEGREGS:
            return n
        if n.startswith("st"):
            return "st0" if n in ("st", "st(0)") else "sti"
        if n.startswith("mm"):
            return "mm"
        if n.startswith("xmm"):
            return "xmm"
        if n.startswith(("cr", "dr", "tr")):
            return n[:2]
        if o.size == 1:
            return "r8h" if n in _HIGH8 else "r8"
        return f"r{o.size * 8}"
    if o.type == XC.X86_OP_MEM:
        return f"m{o.size * 8}"
    if o.type == XC.X86_OP_IMM:
        return "imm"
    return "?"


def pentium3_view(insn):
    """The instruction the Xbox CPU runs for a 66-prefixed MMX opcode that
    Capstone decodes as SSE2 (tools/recomp/pentium3.py, L133): Capstone's
    decode of the bytes without the 66, or None for every other encoding.
    Its address is the guest's; its size and bytes are one short per 66."""
    plain = mmx_without_opsize(bytes(insn.bytes))
    if plain is None:
        return None
    try:
        for alt in _md.disasm(plain, insn.address, 1):
            if alt.size == len(plain):
                return alt
    except CsError:
        pass
    return None


def form_key(insn):
    """One name for an instruction form: prefixes, opcode (/digit for group
    opcodes), mnemonic, operand shapes. The same for the enumeration and for
    game code. A 66-prefixed MMX opcode is named as the Pentium III reads it
    (`66 0ffc paddb mm,mm`): the bytes' prefixes and opcode, the MMX
    instruction's mnemonic and operands."""
    view = pentium3_view(insn) or insn
    op, rest = _opcode_bytes(insn)
    p = []
    raw = bytes(insn.bytes)
    for b in raw[:len(raw) - len(op) - len(rest)]:
        if b in SEG_PREFIX:
            p.append(SEG_PREFIX[b])
        elif b == 0xF0:
            p.append("lock")
        elif b in (0x66, 0x67, 0xF2, 0xF3):
            p.append(f"{b:02x}")
    ops = op.hex()
    if tuple(op) in GROUP_OPCODES and rest:
        ops += f"/{(rest[0] >> 3) & 7}"
    shape = ",".join(_operand_shape(view, o) for o in view.operands)
    mn = _CMP_PRED.sub(r"cmp\2", view.mnemonic)
    pre = ".".join(sorted(set(p)))
    return f"{pre + ' ' if pre else ''}{ops} {mn} {shape}".strip()


def decode(code):
    try:
        for insn in _md.disasm(code, 0x1000000, 1):
            return insn
    except CsError:
        return None
    return None


def scope_of(insn):
    m = insn.mnemonic
    base = m.split()[-1]
    raw = bytes(insn.bytes)
    groups = set(insn.groups)
    if groups & {XC.X86_GRP_CALL, XC.X86_GRP_RET, XC.X86_GRP_INT, XC.X86_GRP_IRET} \
            or base in FLOW:
        return "flow"
    if (XC.X86_GRP_JUMP in groups or base in _LOOPS) and 0x66 in insn.prefix:
        return "flow"               # rel16: EIP truncated to 16 bits
    if XC.X86_GRP_JUMP in groups or base in _LOOPS:
        # direct jcc/jmp/loop/jecxz run in the snippet (target past a store);
        # indirect and far jumps are function structure
        if insn.operands and insn.operands[0].type == XC.X86_OP_IMM:
            return "run"
        return "flow"
    if base == "bswap" and 0x66 in insn.prefix:
        return "undoc"              # SDM BSWAP: a 16-bit operand is undefined
    if base in _UNDOC_MN or base == "sal":
        # SAL is SHL's /4; Capstone names the undocumented /6 alias "sal"
        return "undoc"
    if base in SYSTEM or XC.X86_GRP_PRIVILEGE in groups:
        return "system"
    if base in SEGMENT:
        return "segment"
    for o in insn.operands:
        if o.type == XC.X86_OP_REG and insn.reg_name(o.reg) in _SEGREGS | {"cr0"}:
            return "segment"
    pfx = raw[:4]
    if any(b in (0x64, 0x65) for b in insn.prefix if b):
        return "segment"
    if 0x67 in insn.prefix:
        return "addr16" if any(o.type == XC.X86_OP_MEM for o in insn.operands) else "run"
    for r in insn.regs_read + insn.regs_write:
        if insn.reg_name(r) in ("fs", "gs"):
            return "segment"
    return "run"


# ---- enumeration --------------------------------------------------------------

IMM_FILL = bytes([0x05, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
# reg field order: edx first, then ah (the r8h class), then the rest; rm
# registers ebx (bl) and edi (bh): never esp/ebp as a plain register
_REG_ORDER = (2, 4, 0, 1, 3, 5, 6, 7)
_RM_REGS = (3, 7)
MEM_MODRM = lambda d: bytes([0x40 | (d << 3) | 3, 0x10])      # [ebx+0x10]
LOCKABLE = {"add", "or", "adc", "sbb", "and", "sub", "xor", "not", "neg", "inc",
            "dec", "xchg", "cmpxchg", "cmpxchg8b", "xadd", "bts", "btr", "btc"}
STRING_REP = {0xA4, 0xA5, 0xAA, 0xAB, 0xAC, 0xAD, 0x6C, 0x6D, 0x6E, 0x6F}
STRING_REPE = {0xA6, 0xA7, 0xAE, 0xAF}
JUMP_SKIP = 7       # a jump's target: past `mov byte [OUT+0x30], 1`
STORE = b"\xc6\x05" + struct.pack("<I", OUT + 0x30) + b"\x01"


def _candidates():
    """Raw byte strings to decode: every map entry with a register and a
    memory ModRM for every /digit, x87 register rows in full."""
    maps = []
    for o in range(256):
        if o in (0x0F, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0,
                 0xF2, 0xF3):
            continue
        maps.append((b"", bytes([o])))
        maps.append((b"\x66", bytes([o])))
        if o in STRING_REP:
            maps += [(b"\xf3", bytes([o])), (b"\xf3\x66", bytes([o]))]
        if o in STRING_REPE:
            maps += [(b"\xf3", bytes([o])), (b"\xf2", bytes([o])),
                     (b"\xf3\x66", bytes([o])), (b"\xf2\x66", bytes([o]))]
        if o == 0x90:
            maps.append((b"\xf3", b"\x90"))         # pause
    for o in range(256):
        if o in (0x38, 0x3A, 0x0F):
            continue
        for p in (b"", b"\x66", b"\xf2", b"\xf3"):
            maps.append((p, bytes([0x0F, o])))
    for pfx, opc in maps:
        x87 = len(opc) == 1 and 0xD8 <= opc[0] <= 0xDF
        regrms = [0xC0 | (d << 3) | r for d in _REG_ORDER for r in
                  (range(8) if x87 else _RM_REGS)]
        if x87:
            # st(1) first, so a form's st(i) member is st(1)
            regrms = sorted(regrms, key=lambda m: (m >> 3, 0 if (m & 7) == 1 else 1, m))
        for m in regrms:
            yield pfx + opc + bytes([m]) + IMM_FILL
        for d in _REG_ORDER:
            yield pfx + opc + MEM_MODRM(d) + IMM_FILL
        yield pfx + opc + IMM_FILL


_STRING_MN = re.compile(r"^(rep |repe |repne )?(movs|stos|lods|cmps|scas)[bwd]$")


class Enc:
    __slots__ = ("key", "code", "name", "mnemonic", "scope", "group", "insn")

    def __init__(self, insn, code, scope):
        self.code = code
        self.key = form_key(insn)
        # the instruction as the Xbox runs it: its operands drive the preps
        # and masks (the code keeps the guest's bytes, 66 and all)
        insn = pentium3_view(insn) or insn
        self.insn = insn
        self.mnemonic = insn.mnemonic
        self.name = f"{insn.mnemonic} {insn.op_str.replace(', ', ',')}".strip()
        if _STRING_MN.match(insn.mnemonic):
            # the catalogue's (and known.py's) names for string ops: no
            # implicit operands (the key says which prefixes)
            self.name = insn.mnemonic
        self.scope = scope
        self.group = _group_of(insn)

    def as_json(self):
        return {"key": self.key, "code": self.code.hex(), "name": self.name,
                "scope": self.scope, "group": self.group}


def _group_of(insn):
    g = set(insn.groups)
    if XC.X86_GRP_SSE2 in g:
        return "sse2"
    if XC.X86_GRP_SSE1 in g:
        return "sse"
    if getattr(XC, "X86_GRP_MMX", -1) in g:
        return "mmx"
    b = _opcode_bytes(insn)[0]
    if len(b) == 1 and 0xD8 <= b[0] <= 0xDF:
        return "x87"
    if any(o.type == XC.X86_OP_REG and insn.reg_name(o.reg).startswith("mm")
           for o in insn.operands):
        return "mmx"
    if any(o.type == XC.X86_OP_REG and insn.reg_name(o.reg).startswith("xmm")
           for o in insn.operands):
        return "sse"
    return "int"


_LOOPS = {"loop", "loope", "loopne", "jecxz", "jcxz"}


def _is_direct_jump(insn):
    return (XC.X86_GRP_JUMP in set(insn.groups) or insn.mnemonic in _LOOPS) and \
        bool(insn.operands) and insn.operands[0].type == XC.X86_OP_IMM


def _fix_jump(insn, code):
    """A direct jump's displacement re-aimed past the snippet's store."""
    n = insn.size
    op, rest = _opcode_bytes(insn)
    disp_len = len(rest)
    pfx_op = code[:n - disp_len]
    if disp_len == 1:
        return pfx_op + bytes([JUMP_SKIP])
    if disp_len == 2:
        return pfx_op + struct.pack("<H", JUMP_SKIP)
    return pfx_op + struct.pack("<I", JUMP_SKIP)


def _prefix_ignored(code):
    """True when a leading 66/F2/F3 changes nothing Capstone shows (66 on a
    byte op, F3 on cmpxchg...): such an encoding is the unprefixed form."""
    i = 0
    while i < len(code) and code[i] in (0x66, 0xF2, 0xF3):
        insn = decode(code)
        bare = decode(code[:i] + code[i + 1:])
        if bare is None:
            i += 1
            continue
        if insn.mnemonic.startswith("bnd "):
            return True             # MPX's F2 on a branch: not IA-32
        jump = XC.X86_GRP_JUMP in set(insn.groups)
        if bare.mnemonic == insn.mnemonic and (
                bare.op_str == insn.op_str or
                (jump and [_operand_shape(bare, o) for o in bare.operands] ==
                 [_operand_shape(insn, o) for o in insn.operands])):
            return True
        i += 1
    return False


def enumerate_forms():
    """[Enc] one per form key, first encoding wins (see _REG_ORDER)."""
    seen = {}
    later = Counter()
    for raw in _candidates():
        insn = decode(raw)
        if insn is None:
            continue
        if set(insn.groups) & _LATER or _LATER_MN.match(insn.mnemonic.split()[-1]):
            later[insn.mnemonic] += 1
            continue
        code = raw[:insn.size]
        if _prefix_ignored(code):
            continue
        if insn.mnemonic == "enter":
            # the frame compilers emit: level 0 (a nesting level copies
            # frame pointers from [ebp], a separate form, below)
            code = code[:-3] + b"\x10\x00\x00"
            insn = decode(code)
        if _is_direct_jump(insn):
            code = _fix_jump(insn, code)
            insn = decode(code)
            if insn is None:
                continue
            code += STORE
        e = Enc(insn, code, scope_of(insn))
        if e.key not in seen:
            seen[e.key] = e
    out = list(seen.values())
    # prefix axes on memory forms: segment overrides (es/cs/ss/ds run; fs/gs
    # are scope "segment"), lock where the SDM allows it, 67
    extra = []
    for e in out:
        if e.scope != "run" or not any(o.type == XC.X86_OP_MEM for o in e.insn.operands):
            continue
        for seg in (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65):
            extra.append(bytes([seg]) + e.code)
        base = e.mnemonic.split()[-1]
        if base in LOCKABLE and not e.mnemonic.startswith("lock") and \
                e.insn.operands[0].type == XC.X86_OP_MEM and \
                not (base == "xchg" and False):
            extra.append(b"\xf0" + e.code)
        extra.append(b"\x67" + e.code)
    for code in extra:
        insn = decode(code)
        if insn is None or insn.size != len(code):
            continue
        e = Enc(insn, code, scope_of(insn))
        if e.key not in seen:
            seen[e.key] = e
            out.append(e)
    return out, later


# ---- masks for the generic forms ---------------------------------------------

def _count(enc, s):
    ops = enc.insn.operands
    if len(ops) >= 2 and ops[-1].type == XC.X86_OP_IMM:
        return ops[-1].imm & 0xFF
    if len(ops) >= 2 and ops[-1].type == XC.X86_OP_REG and \
            enc.insn.reg_name(ops[-1].reg) == "cl":
        return s.regs[1] & 0xFF
    return 1


def _width(enc):
    ops = enc.insn.operands
    return ops[0].size * 8 if ops else 32


_REGIDX = {"eax": 0, "ecx": 1, "edx": 2, "ebx": 3, "esp": 4, "ebp": 5, "esi": 6, "edi": 7}


def _reg_index(name):
    for k, v in _REGIDX.items():
        if name in (k, k[1:], k[1] + "l", k[1] + "h"):
            return v, (0xFF00 if name.endswith("h") and len(name) == 2 and name != "sp"
                       and name != "bp" and name != "si" and name != "di" else None)
    return None, None


def _src_value(enc, s, o):
    if o.type == XC.X86_OP_REG:
        idx, hi = _reg_index(enc.insn.reg_name(o.reg))
        if idx is None:
            return None
        v = s.regs[idx]
        if hi:
            return (v >> 8) & 0xFF
        return v & ((1 << (o.size * 8)) - 1)
    if o.type == XC.X86_OP_MEM:
        a = s.regs[3] + 0x10 - DATA
        return int.from_bytes(bytes(s.mem[DATA][a:a + o.size]), "little")
    return None


def sdm_mask(enc, Mask):
    """Undefined flags and results per the SDM's "Flags Affected" and
    "Operation" sections, for the integer mnemonics."""
    from .forms import shift_mask, MUL_UNDEF, BT_UNDEF
    m = enc.mnemonic.split()[-1]

    def run(s, r):
        mk = Mask()
        if m in ("and", "or", "xor", "test"):
            mk.flags |= AF
        elif m in ("mul", "imul"):
            mk.flags |= MUL_UNDEF
        elif m in ("div", "idiv"):
            mk.flags |= ARITH
        elif m in ("shl", "shr", "sal", "sar", "rol", "ror", "rcl", "rcr"):
            mk.merge(shift_mask(m, _width(enc), _count(enc, s)))
        elif m in ("shld", "shrd"):
            c = _count(enc, s) & 31
            w = _width(enc)
            if c:
                mk.flags |= AF | (0 if c == 1 else OF)
                if c > w:
                    mk.flags |= ARITH
                    o = enc.insn.operands[0]
                    if o.type == XC.X86_OP_REG:
                        idx, _ = _reg_index(enc.insn.reg_name(o.reg))
                        mk.regs[idx] = (1 << w) - 1
                    else:
                        a = s.regs[3] + 0x10
                        mk.mem |= set(range(a, a + w // 8))
        elif m in ("bt", "bts", "btr", "btc"):
            mk.flags |= BT_UNDEF
        elif m in ("bsf", "bsr"):
            mk.flags |= CF | OF | SF | AF | PF
            v = _src_value(enc, s, enc.insn.operands[1])
            if v == 0:
                idx, _ = _reg_index(enc.insn.reg_name(enc.insn.operands[0].reg))
                mk.regs[idx] = (1 << _width(enc)) - 1
        elif m in ("daa", "das"):
            mk.flags |= OF
        elif m in ("aaa", "aas"):
            mk.flags |= OF | SF | ZF | PF
        elif m in ("aam", "aad"):
            mk.flags |= OF | AF | CF
        elif m == "lahf":
            mk.regs[0] = 0x1000          # AH bit 4 is AF (never compared)
        return mk
    return run


# ---- forms ------------------------------------------------------------------

def _catalogue():
    from . import forms as F
    return F.build()


def catalogue_keys():
    """{key: [catalogue Form]} by the first instruction of each form."""
    out = defaultdict(list)
    for f in _catalogue():
        insn = decode(f.code)
        if insn is not None:
            out[form_key(insn)].append(f)
    return out


def _by_mnemonic():
    out = defaultdict(list)
    for f in _catalogue():
        insn = decode(f.code)
        if insn is not None and insn.size == len(f.code):
            out[(pentium3_view(insn) or insn).mnemonic].append((f, insn))
    return out


def _generic_prep(enc, borrowed):
    from .forms import pin, _strprep, _divprep, setreg, COUNTS, chain
    from .forms_fp import _pin_mb, _poke, _mb_addr
    m = enc.mnemonic.split()[-1]
    steps = []
    insn = enc.insn
    has_mem = any(o.type == XC.X86_OP_MEM for o in insn.operands)
    if has_mem:
        steps.append(pin(3, 0x200, 0x800, 16))
    if m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb",
             "lodsw", "lodsd", "cmpsb", "cmpsw", "cmpsd", "scasb", "scasw",
             "scasd", "movs", "stos", "lods", "cmps", "scas") and not \
            any(o.type == XC.X86_OP_REG and insn.reg_name(o.reg).startswith("xmm")
                for o in insn.operands):
        rep = enc.mnemonic.startswith("rep")
        steps.append(_strprep(rep, compare=m.startswith(("cmps", "scas"))))
    if m in ("xlatb",):
        steps.append(pin(3, 0x100, 0xE00))
    if m in ("div", "idiv"):
        o = insn.operands[0]
        w = o.size * 8
        if o.type == XC.X86_OP_REG:
            idx, hi = _reg_index(insn.reg_name(o.reg))
            steps.append(_divprep(w, m == "idiv", idx, divisor_hi=bool(hi)))
        else:
            steps.append(_divprep(w, m == "idiv", None))
    if any(o.type == XC.X86_OP_REG and insn.reg_name(o.reg) == "cl"
           for o in insn.operands[1:]) and m in ("shl", "shr", "sal", "sar", "rol",
                                                   "ror", "rcl", "rcr", "shld", "shrd"):
        steps.append(setreg(1, COUNTS, keep_high=True))
    if m in ("bt", "bts", "btr", "btc") and has_mem and \
            insn.operands[1].type == XC.X86_OP_REG:
        # a register bit offset addresses a bit string: keep it within the
        # data window, negative offsets included (as the catalogue's form)
        idx, _ = _reg_index(insn.reg_name(insn.operands[1].reg))
        w = insn.operands[1].size * 8
        steps.append(lambda s, rng, idx=idx, w=w: s.regs.__setitem__(
            idx, (s.regs[idx] & ~((1 << w) - 1)) |
            (rng.randrange(-0x800, 0x800) & ((1 << w) - 1))))
    if m in ("leave",):
        steps.append(pin(5, 0x400, 0xC00, 4, STACK))
    if m in ("loop", "loope", "loopne", "jecxz"):
        steps.append(lambda s, rng: s.regs.__setitem__(
            1, rng.choice((0, 1, 2, 0xFFFFFFFF, s.regs[1]))))
    if borrowed is not None and borrowed.prep is not None:
        bi = decode(borrowed.code)
        same_mem = bi is not None and any(
            o.type == XC.X86_OP_MEM and o.mem.base == XC.X86_REG_EBX and o.mem.disp == 0x10
            for o in bi.operands) and has_mem
        if same_mem or not has_mem:
            steps.append(borrowed.prep)
    return chain(*steps)


_PFX_TOKEN = re.compile(r"^(?:(?:es|cs|ss|ds|fs|gs|lock|66|67|f2|f3)\.?)+$")


def _unprefixed(key):
    """A key without its segment/lock/67 prefixes (66/F2/F3 stay: they
    select the form)."""
    head, _, rest = key.partition(" ")
    if not _PFX_TOKEN.match(head):
        return key
    keep = [t for t in head.split(".") if t in ("66", "f2", "f3")]
    return (".".join(keep) + " " + rest) if keep else rest


# State images: what the lift's helpers (recomp_types.h, "The protected-mode
# environment", recomp_fxsave) leave out by design. Offsets per the SDM's
# 32-bit protected-mode layouts (FNSTENV/FNSAVE fig. 8-9, FXSAVE table 10-2).
def _image_mask(enc, Mask):
    m = enc.mnemonic.split()[-1]
    if m in ("fnstenv", "fnsave", "fstenv", "fsave"):
        # reserved high words (the lift writes 0xFFFF as Intel parts do;
        # QEMU 5 writes 0), the tag word (derived from TOP: the empty-tags
        # design), the instruction/operand pointers and FOP (not modelled)
        off = [2, 3, 6, 7, 8, 9, 10, 11] + list(range(12, 28))
        note = "design: x87 tags, pointers, FOP; reserved words"
    elif m == "fxsave":
        # abridged tags, FOP, FIP/FCS, FDP/FDS, MXCSR_MASK (0 = default),
        # each register slot's upper six bytes, the reserved tail
        off = [4, 5] + list(range(6, 24)) + list(range(28, 32))
        off += [32 + 16 * i + k for i in range(8) for k in range(10, 16)]
        off += list(range(288, 512))
        note = "design: x87 tags, pointers, FOP, MXCSR_MASK; reserved"
    else:
        return None

    def run(s, r):
        a = s.regs[3] + 0x10
        return Mask(mem={a + k for k in off}, note=note)
    return run


def _approx_mask(enc, borrowed, Mask):
    """RCP/RSQRT with a memory source: the catalogue's bound against the
    bytes at [ebx+0x10] (its own src_of names an xmm register)."""
    lanes = "ss" if enc.mnemonic.endswith("ss") else "ps"

    def run(s, r):
        m = Mask(fsw_mask=0xFFFF, fp_skip=True)
        if s.mxcsr & 0xE000:
            m.skip = "design: MXCSR RC/FZ not applied to SSE arithmetic"
        a = s.regs[3] + 0x10 - DATA
        src = bytes(s.mem[DATA][a:a + 16])
        if lanes == "ss":
            src = src[:4] + bytes(12)
        m.xmm[2] = (borrowed.approx, lanes, src)
        return m
    return run


def _f80_bad(s, addr):
    """An 80-bit image the P3 rejects (#IA): unnormal or pseudo-denormal."""
    a = addr - DATA
    if not 0 <= a <= len(s.mem[DATA]) - 10:
        return False
    mant = int.from_bytes(bytes(s.mem[DATA][a:a + 8]), "little")
    e = int.from_bytes(bytes(s.mem[DATA][a + 8:a + 10]), "little") & 0x7FFF
    j = mant >> 63
    return bool((e and e != 0x7FFF and not j) or (not e and j))


def ref_limits(form, Mask):
    """Where Unicorn (QEMU 5) is not the hardware, or the SDM leaves the
    input undefined, for any form the cover run compares (named, counted)."""
    name = form.name
    base = name.split()[0] if not name.startswith(("lock ", "rep")) else " ".join(name.split()[:2])
    x87 = form.group in ("x87", "cover-x87") or bool(form.x87)

    def run(s, r):
        m = Mask()
        if base == "lock neg":
            # QEMU 5 computes LOCK NEG's SF/ZF/PF/OF from the source, not the
            # result (`lock neg dword [x]` of 5: PF|AF|CF, hardware SF|AF|CF);
            # plain NEG is right there [verified: Unicorn 2.1.4]
            m.flags |= SF | ZF | PF | OF
            m.note = "reference: QEMU 5 LOCK NEG flags from the source"
        if x87 and s.mxcsr & 0x8040 and any(
                0 < abs(s.fp[(s.top + i) & 7]) < 2.0 ** -125 for i in range(8)):
            m.skip = "reference: QEMU 5 applies MXCSR FZ/DAZ to the x87"
        if base == "fbstp" and s.depth():
            # QEMU 5's FBSTP stores the low 18 digits of a saturated int64
            # for NaN, inf and |x| >= 10^18 (SDM: the packed BCD indefinite),
            # and +0 for a negative value that rounds to zero (SDM: -0)
            # [verified: Unicorn 2.1.4, fld/fbstp of 1e19, NaN, 2e18, -0.25]
            import math
            x = s.fp[s.top & 7]
            a0 = s.regs[3] + 0x10
            if not math.isfinite(x) or abs(x) >= 1e18 - 1:
                m.mem |= set(range(a0, a0 + 10))
                m.note = "reference: QEMU 5 FBSTP out of range"
            elif math.copysign(1.0, x) < 0 and abs(x) < 1:
                m.mem.add(a0 + 9)
                m.note = "reference: QEMU 5 FBSTP sign of a zero result"
        a = s.regs[3] + 0x10
        slots = {"fld": [0], "frstor": [28 + 10 * i for i in range(8)],
                 "fxrstor": [32 + 16 * i for i in range(8)]}.get(base, [])
        if base == "fld" and "xword" not in name and "m80" not in name:
            slots = []
        if any(_f80_bad(s, a + k) for k in slots):
            m.skip = "undefined: m80 in an unsupported encoding (unnormal/pseudo)"
        return m
    return run


def with_ref_limits(form):
    """A copy of the form whose mask adds ref_limits (catalogue forms are
    shared: never changed in place)."""
    import dataclasses
    from .forms import Mask
    lim = ref_limits(form, Mask)
    base = form.mask

    def mask(s, r, base=base, lim=lim):
        m = base(s, r) if base else None
        return (m or Mask()).merge(lim(s, r))
    g = dataclasses.replace(form, mask=mask)
    g.cover_key = getattr(form, "cover_key", "")
    return g


def build_generic(encs, Form=None, Mask=None):
    """Forms for the enumerated encodings the catalogue does not hold."""
    from .forms import Form, Mask, ALWAYS_MASKED
    by_mn = _by_mnemonic()
    out = []
    for e in encs:
        cands = by_mn.get(e.mnemonic) or by_mn.get(e.mnemonic.split()[-1]) or []
        same = [f for f, i in cands if _unprefixed(form_key(i)) == _unprefixed(e.key)]
        borrowed = same[0] if same else (cands[0][0] if cands else None)
        if same:
            # a prefixed variant (segment override, lock, 67) of a catalogue
            # form: the catalogue form itself behind the same prefixes, so
            # its registers, preps and masks all still apply
            import dataclasses
            n = 0
            while n < len(e.code) and e.code[n] in (0x26, 0x2E, 0x36, 0x3E, 0xF0):
                n += 1
            # the catalogue's name (known.py matches on it; the key names the
            # segment), "lock " in front for a lock prefix
            name = borrowed.name
            if 0xF0 in e.code[:n] and not name.startswith("lock "):
                name = "lock " + name
            f = dataclasses.replace(borrowed, code=e.code[:n] + borrowed.code, name=name)
            if decode(f.code) is not None and form_key(decode(f.code)) == e.key:
                f.cover_key = e.key
                out.append(f)
                continue
        group = e.group
        fp = group in ("x87", "sse", "sse2", "mmx")
        kw = {}
        if borrowed is not None and fp:
            kw = dict(x87=borrowed.x87, sse=borrowed.sse, mmx=borrowed.mmx,
                      fp_rc=borrowed.fp_rc, sse_rc=borrowed.sse_rc,
                      sse_arith=borrowed.sse_arith, approx=borrowed.approx)
            mask = borrowed.mask
            undef = borrowed.undef
            obs = borrowed.obs
        else:
            mask = sdm_mask(e, Mask)
            undef = 0
            obs = ("flags", "cond", "jcc") if group == "int" else ("flags",)
            if group == "x87":
                kw = dict(x87=(2, 1))
                obs = ("fpsw",)
                mask = _x87_default_mask(Mask)
            elif group in ("sse", "sse2"):
                kw = dict(sse=True)
                mask = _sse_generic_mask(e, Mask)
            elif group == "mmx":
                kw = dict(mmx=True)
                mask = lambda s, r: Mask(fsw_mask=0xFFFF, fp_skip=True)
        has_mm = any(o.type == XC.X86_OP_REG and e.insn.reg_name(o.reg).startswith("mm")
                     for o in e.insn.operands)
        has_xmm = any(o.type == XC.X86_OP_REG and e.insn.reg_name(o.reg).startswith("xmm")
                      for o in e.insn.operands)
        if has_mm:
            kw["mmx"] = True
        if has_xmm:
            kw["sse"] = True
        if borrowed is not None and borrowed.approx and not same and \
                any(o.type == XC.X86_OP_MEM for o in e.insn.operands):
            mask = _approx_mask(e, borrowed, Mask)
        im = _image_mask(e, Mask)
        if im is not None:
            base_mask = mask

            def mask(s, r, base_mask=base_mask, im=im):
                m = base_mask(s, r) if base_mask else Mask()
                return (m or Mask()).merge(im(s, r))
        prep = _generic_prep(e, borrowed)
        f = Form(e.name, e.code, "cover-" + group, undef, mask=mask, prep=prep,
                 obs=obs, **kw)
        f.cover_key = e.key
        out.append(f)
    return out


# SSE arithmetic the catalogue's sse_mask would skip under a non-default
# MXCSR (forms_fp: "design: MXCSR RC/FZ not applied to SSE arithmetic"): the
# lift computes in the host's default mode. Conversions to an integer honour
# RC (recomp_cvt_si32) and stay compared.
_SSE_ARITH = re.compile(r"^(add|sub|mul|div|sqrt|min|max)(pd|ps|sd|ss)$|"
                        r"^cvt(pd2ps|dq2ps|dq2pd|ps2pd|pi2pd|pi2ps|sd2ss|ss2sd|si2ss|si2sd)$")


def _sse_generic_mask(enc, Mask):
    arith = bool(_SSE_ARITH.match(enc.mnemonic))

    def run(s, r):
        m = Mask(fsw_mask=0xFFFF, fp_skip=True)
        if arith and s.mxcsr & 0xE000:
            m.skip = "design: MXCSR RC/FZ not applied to SSE arithmetic"
        elif arith and s.mxcsr & 0x0040:
            m.skip = "design: MXCSR DAZ not applied to SSE arithmetic"
        return m
    return run


def _x87_default_mask(Mask):
    from .forms_fp import FSW_EXC, CCS

    def run(s, r):
        m = Mask(fsw_mask=FSW_EXC | CCS)
        if (s.fcw & 0x300) == 0x300 or (s.fcw & 0x300) == 0 or (s.fcw & 0xC00):
            m.fp_tol = 1
            m.note = "design: x87 PC/RC (generic cover form)"
        return m
    return run


# ---- running ------------------------------------------------------------------

def plan():
    """(encs, keyed catalogue forms, generic forms): what `run` compares."""
    encs, later = enumerate_forms()
    cat = catalogue_keys()
    gen = [e for e in encs if e.key not in cat and e.scope == "run"]
    return encs, cat, gen, later


def lift_only(encs):
    """Lift each encoding alone (snippet + ret): rejected / stubbed / ok,
    without compiling. Used for the scopes the reference cannot run."""
    from . import lifted as L
    from .machine import CODE
    image = bytearray()
    spans = []
    for e in encs:
        code = e.code
        start = CODE + len(image)
        pad = -(len(code) + 1) % 16
        image += code + b"\xc3" + b"\xcc" * pad
        spans.append((start, start + len(code) + 1))
    tr = L.Translation(image, CODE, spans)
    out = []
    for e, (s, end) in zip(encs, spans):
        info = {"start": hex(s), "end": end, "_addr": s, "size": end - s}
        try:
            code, unimpl = tr.lift(s, info)
        except Exception as ex:
            out.append(("rejected", f"{type(ex).__name__}: {ex}", ""))
            continue
        if not code:
            out.append(("rejected", "translate_function returned nothing", ""))
            continue
        if unimpl or "RECOMP_UNIMPL" in code:
            out.append(("stubbed", ",".join(unimpl), code))
            continue
        out.append(("ok", "", code))
    return out


def _shard(items, shard):
    k, n = (int(x) for x in shard.split("/"))
    return [x for i, x in enumerate(items) if i % n == k]


def cmd_run(a):
    from . import runner
    encs, cat, gen, later = plan()
    forms = build_generic(gen)
    seen_cat = set()
    for key, fs in sorted(cat.items()):
        for f in fs:
            if id(f) not in seen_cat:
                seen_cat.add(id(f))
                f.cover_key = key
                forms.append(f)
    forms = [with_ref_limits(f) for f in forms]
    forms.sort(key=lambda f: (f.cover_key, f.name))
    if a.shard:
        forms = _shard(forms, a.shard)
    if a.k:
        import re
        forms = [f for f in forms if re.search(a.k, f.name) or re.search(a.k, f.cover_key)]
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    res = []
    for opt in a.opt:
        t0 = time.time()
        stats, timing = runner.run(forms, states_per_form=a.n, seed=a.seed,
                                   opt=opt, jobs=a.jobs, log=lambda *x: None)
        for st in stats:
            f = st.form
            unimpl = [u for u in st.unimpl if not u.startswith("pushfd")]
            if st.lift_error:
                cls = "rejected"
            elif unimpl:
                cls = "stubbed"
            elif st.divergent:
                cls = "wrong"
            else:
                cls = "correct"
            ex = []
            for v, s_in, divs in st.examples[:2]:
                ex.append({"variant": list(v), "state": runner.describe_state(s_in),
                           "divs": [repr(d) for d in divs[:6]]})
            res.append({"key": f.cover_key, "name": f.name, "code": f.code.hex(),
                        "group": f.group, "opt": opt, "cc": os.path.basename(
                            os.environ.get("DIFFTEST_CC", "") or "clang-20"),
                        "class": cls, "runs": st.runs, "divergent": st.divergent,
                        "faults": st.faults, "lift_error": st.lift_error,
                        "unimpl": st.unimpl, "fields": dict(st.fields),
                        "known": dict(st.known), "notes": dict(st.notes),
                        "examples": ex})
        if a.verbose:
            runner.report(stats, timing, verbose=True)
        print(f"{opt}: {len(forms)} forms {time.time() - t0:.0f}s "
              f"{Counter(r['class'] for r in res if r['opt'] == opt)}", flush=True)
    # forms outside the reference's reach: lift only
    if (not a.shard or a.shard.startswith("0/")) and not a.no_lift_only:
        rest = [e for e in encs if e.scope != "run"]
        for e, (cls, why, _c) in zip(rest, lift_only(rest)):
            res.append({"key": e.key, "name": e.name, "code": e.code.hex(),
                        "group": e.group, "opt": "lift", "class":
                        {"ok": "not-run"}.get(cls, cls), "scope": e.scope,
                        "lift_error": why if cls == "rejected" else "",
                        "unimpl": why.split(",") if cls == "stubbed" else []})
        (out / "later.json").write_text(json.dumps(dict(later), indent=1))
    name = f"cover-{(a.shard or '0/1').replace('/', 'of')}-{os.getpid()}.json"
    (out / name).write_text(json.dumps(res, indent=1))
    print("wrote", out / name)
    return 0


def cmd_list(a):
    encs, cat, gen, later = plan()
    n = Counter(e.scope for e in encs)
    for e in encs:
        if a.scope and e.scope != a.scope:
            continue
        tag = "catalogue" if e.key in cat else "generic"
        print(f"{e.scope}\t{tag}\t{e.group}\t{e.code.hex()}\t{e.key}\t{e.name}")
    print(f"forms {len(encs)}: {dict(n)}; in the catalogue {sum(1 for e in encs if e.key in cat)};"
          f" later ISA groups left out {sum(later.values())} encodings", file=sys.stderr)
    return 0


def cmd_freq(a):
    """Count form keys in game code (local, read-only)."""
    from tools.recomp import config
    pairs = list(zip(a.files[::2], a.files[1::2]))
    result = {}
    for label_xbe, fj in pairs:
        label, _, xbe = label_xbe.partition("=")
        if not xbe:
            label, xbe = Path(label_xbe).parent.name, label_xbe
        config.configure_from_xbe(xbe)
        data = open(xbe, "rb").read()
        funcs = json.load(open(fj))
        if isinstance(funcs, dict):
            funcs = list(funcs.values())
        c = Counter()
        for f in funcs:
            try:
                start = int(f["start"], 16) if isinstance(f["start"], str) else f["start"]
                end = int(f["end"], 16) if isinstance(f["end"], str) else f["end"]
            except (KeyError, TypeError, ValueError):
                continue
            off = config.va_to_file_offset(start)
            if off is None or end <= start:
                continue
            for insn in _md.disasm(data[off:off + (end - start)], start):
                c[form_key(insn)] += 1
        result[label] = dict(c)
        print(f"{label}: {sum(c.values())} instructions, {len(c)} forms", file=sys.stderr)
    Path(a.out).write_text(json.dumps(result))
    return 0


def _load(dirs):
    rows = []
    for d in dirs:
        for p in sorted(Path(d).rglob("cover-*.json")):
            rows += json.loads(p.read_text())
    return rows


RANK = {"rejected": 4, "stubbed": 3, "wrong": 2, "correct": 1, "not-run": 0}


def summarise(rows):
    """{key: summary} with the worst class over its forms and configs."""
    by = {}
    for r in rows:
        k = r["key"]
        s = by.setdefault(k, {"key": k, "class": None, "names": set(), "configs": set(),
                              "group": r["group"], "scope": r.get("scope", "run"),
                              "examples": [], "known": Counter(), "detail": set()})
        s["names"].add(r["name"])
        s["configs"].add(f"{r.get('cc', '')}{r['opt']}")
        if r.get("scope"):
            s["scope"] = r["scope"]
        if s["class"] is None or RANK[r["class"]] > RANK[s["class"]]:
            s["class"] = r["class"]
        if r["class"] in ("wrong", "rejected", "stubbed"):
            if r.get("lift_error"):
                s["detail"].add(r["lift_error"][:160])
            if r.get("unimpl"):
                s["detail"].add("unimpl " + ",".join(r["unimpl"]))
            for ex in r.get("examples", [])[:1]:
                if len(s["examples"]) < 2:
                    s["examples"].append({"name": r["name"], "code": r["code"],
                                          "cfg": f"{r.get('cc', '')}{r['opt']}", **ex})
        s["known"].update(r.get("known", {}))
    return by


def cmd_report(a):
    rows = _load(a.dirs)
    by = summarise(rows)
    freq = {}
    for fp in a.freq or []:
        freq.update(json.loads(Path(fp).read_text()))
    games = sorted(freq)
    tot = Counter()
    for g in games:
        tot.update(freq[g])
    classes = Counter(s["class"] for s in by.values())
    print(f"form keys {len(by)}: {dict(classes)}")
    scopes = Counter((s["scope"], s["class"]) for s in by.values())
    print("by scope:", dict(scopes))
    bad = [s for s in by.values() if s["class"] in ("wrong", "rejected", "stubbed")]
    bad.sort(key=lambda s: (-tot.get(s["key"], 0), s["key"]))
    for s in bad:
        per = " ".join(f"{g}:{freq[g].get(s['key'], 0)}" for g in games if freq[g].get(s["key"]))
        print(f"{s['class']:8s} {tot.get(s['key'], 0):7d} {s['key']:50s} {sorted(s['names'])[0]}"
              f"  [{per}] {'; '.join(sorted(s['detail']))[:200]}")
        for ex in s["examples"][:1]:
            print(f"      {ex['cfg']} {ex['name']} [{ex['code']}] {ex.get('variant')} "
                  f"{ex.get('state', '')[:200]}")
            for d in ex.get("divs", [])[:4]:
                print(f"        {d}")
    # game forms the enumeration does not name
    if games:
        missing = Counter({k: v for k, v in tot.items() if k not in by})
        print(f"game form keys not in the enumeration: {len(missing)} "
              f"({sum(missing.values())} instructions); top:")
        for k, v in missing.most_common(a.top):
            print(f"  {v:7d} {k}")
    if a.json:
        out = []
        for s in by.values():
            out.append({**{k: v for k, v in s.items() if k not in ("names", "configs", "detail", "known")},
                        "names": sorted(s["names"]), "configs": sorted(s["configs"]),
                        "detail": sorted(s["detail"]), "known": dict(s["known"]),
                        "freq": {g: freq[g].get(s["key"], 0) for g in games},
                        "total": tot.get(s["key"], 0)})
        Path(a.json).write_text(json.dumps(out, indent=1))
    return 0


def main(argv):
    ap = argparse.ArgumentParser(prog="python -m tools.difftest cover")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list")
    p.add_argument("--scope")
    p = sub.add_parser("run")
    p.add_argument("--shard")
    p.add_argument("--out", required=True)
    p.add_argument("-n", type=int, default=32)
    p.add_argument("--seed", type=int, default=7)
    p.add_argument("--opt", action="append", default=None)
    p.add_argument("-k")
    p.add_argument("-v", "--verbose", action="store_true")
    p.add_argument("--no-lift-only", action="store_true")
    p.add_argument("-j", "--jobs", type=int, default=int(os.environ.get("CI_JOBS", "4")))
    p = sub.add_parser("freq")
    p.add_argument("--out", required=True)
    p.add_argument("files", nargs="+", help="LABEL=XBE FUNCTIONS_JSON pairs")
    p = sub.add_parser("report")
    p.add_argument("dirs", nargs="+")
    p.add_argument("--freq", action="append")
    p.add_argument("--json")
    p.add_argument("--top", type=int, default=40)
    a = ap.parse_args(argv)
    if a.cmd == "run" and not a.opt:
        a.opt = ["-O2", "-O0"]
    return {"list": cmd_list, "run": cmd_run, "freq": cmd_freq, "report": cmd_report}[a.cmd](a)
