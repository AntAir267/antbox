"""
x86 → C instruction lifter.

Translates individual x86 instructions (and common multi-instruction
patterns like cmp+jcc) into C statements using the recomp_types.h macros.

Register model:
  - eax, ebx, ecx, edx, esi, edi, ebp: uint32_t locals
  - esp: uint32_t local (stack pointer)
  - FPU: shared double g_fp_stack[8] with g_fp_top index

Memory model:
  - MEM8/MEM16/MEM32 macros for memory access at flat addresses
  - Xbox data sections mapped at original VAs
"""

import os
import re
import struct

from .disasm import Instruction, Operand, LOOP_JUMPS
from .config import is_code_address, is_data_address, va_to_file_offset
from .cxx_eh import EH_PROLOG_RECORD

# Function export names of the Windows libraries the host exe links
# (kernel32/user32/gdi32/advapi32/winmm/ws2_32/ole32/dbghelp/...). A guest
# function that shares one of these names collides with the import at link
# time (LNK2005) -- every Xbox-era game re-exports shims named like Win32
# APIs (CreateThread, GetLastError, QueryPerformanceCounter, SetEvent, ...).
# Generated from the x64 import libs of the Windows SDK with:
#   Get-ChildItem "$env:WINSDK/Lib/*/um/x64" -Filter *.lib | ForEach-Object {
#     & dumpbin /exports $_ }  # then keep the indent-only identifier lines
_WIN32_EXPORTS = set()
_DATA_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data")
_WIN32_EXPORTS_FILE = os.path.join(_DATA_DIR, "win32_api_names.txt")
if os.path.exists(_WIN32_EXPORTS_FILE):
    with open(_WIN32_EXPORTS_FILE, encoding="ascii") as _f:
        _WIN32_EXPORTS.update(line.strip() for line in _f if line.strip())


# C identifiers a recompiled function name must not be: the generated TUs
# include the C standard headers (math.h/string.h through recomp_types.h,
# stdlib.h in the dispatch TU), and a recompiled image carries its own copies
# of the CRT helpers -- Black has a function literally named `onexit`.
# Emitting `void onexit(void);` next to UCRT's `onexit_t __cdecl onexit(
# onexit_t)` is a redefinition with different type modifiers and cl fails with
# C2373. The host Win32 export names are folded in too: the host exe links
# kernel32.lib et al., and Xbox games re-export shims named exactly like the
# APIs they wrap, so the same clash happens there for the linker. Mangle with
# the address, the same suffixed-<addr> scheme func_id already uses for
# duplicate names.
#
# This is the last guard before a name becomes a C token, and the only one
# every name source passes through -- Ghidra, IDA, a hand-written symbols
# file. tools/ghidra_naming/merge_names.py filters a similar set earlier, but
# it only sees the Ghidra path, so this list must not be the smaller of the
# two. Over-mangling costs an address suffix on a name; under-mangling costs
# a build.
_FUNC_RESERVED_IDENT = frozenset({
    # C and C++ keywords
    "asm", "auto", "break", "case", "char", "const", "continue",
    "default", "do", "double", "else", "enum", "extern", "float",
    "for", "goto", "if", "inline", "int", "long", "register",
    "restrict", "return", "short", "signed", "sizeof", "static",
    "struct", "switch", "typedef", "union", "unsigned", "void",
    "volatile", "while",
    # <string.h>
    "memchr", "memcmp", "memcpy", "memmove", "memset", "strcat",
    "strchr", "strcmp", "strcoll", "strcpy", "strcspn", "strerror",
    "strlen", "strncat", "strncmp", "strncpy", "strpbrk", "strrchr",
    "strspn", "strstr", "strtok", "strxfrm", "strdup", "strnlen",
    # <math.h> C89
    "acos", "asin", "atan", "atan2", "ceil", "cos", "cosh", "exp",
    "fabs", "floor", "fmod", "frexp", "ldexp", "log", "log10", "modf",
    "pow", "sin", "sinh", "sqrt", "tan", "tanh",
    # <math.h> C99 classification and comparison. These are function-like
    # *macros*, which makes them the worst members of this set: a function
    # named `isnan` does not collide, it expands. `void isnan(void);` becomes
    # `void (fpclassify(void) == FP_NAN);` and the compiler reports a bad
    # parameter declarator inside corecrt_math.h, naming neither the guest
    # function nor the clash. Reported from a FIFA Street 2 port.
    "fpclassify", "isfinite", "isgreater", "isgreaterequal", "isinf",
    "isless", "islessequal", "islessgreater", "isnan", "isnormal",
    "isunordered", "signbit",
    # <math.h> C99 functions
    "acosh", "asinh", "atanh", "cbrt", "copysign", "erf", "erfc", "exp2",
    "expm1", "fdim", "fma", "fmax", "fmin", "hypot", "ilogb", "lgamma",
    "llrint", "llround", "log1p", "log2", "logb", "lrint", "lround",
    "nan", "nearbyint", "nextafter", "nexttoward", "remainder", "remquo",
    "rint", "round", "scalbln", "scalbn", "tgamma", "trunc",
    # <stdlib.h>
    "abort", "abs", "atexit", "atof", "atoi", "atol", "bsearch",
    "calloc", "div", "exit", "free", "getenv", "labs", "ldiv", "malloc",
    "mblen", "mbstowcs", "mbtowc", "onexit", "qsort", "rand", "realloc",
    "srand", "strtod", "strtol", "strtoul", "system", "wctomb",
    "wcstombs",
    # <stdlib.h> C99
    "atoll", "llabs", "lldiv", "strtof", "strtold", "strtoll", "strtoull",
    # <setjmp.h>
    "longjmp", "setjmp",
    # POSIX libc: avoid shadowing the host isatty() function.
    "isatty",
    # Host Win32 API export names (data/win32_api_names.txt) so a guest
    # function named like a linked import does not collide at link time.
}) | _WIN32_EXPORTS


def _func_ident(addr, name):
    """C identifier for the recompiled function at addr.

    Every place a func_db name becomes a C token -- the function definition,
    its forward declaration, call sites and the dispatch table -- must agree,
    or the link fails. Reserved names get the same ``_<addr>`` suffix func_id
    already gives duplicate names.
    """
    base = name if name else f"sub_{addr:08X}"
    if base in _FUNC_RESERVED_IDENT:
        return f"{base}_{addr:08X}"
    return base


# ── Operand formatting ──────────────────────────────────────

def _fmt_reg(name, size=4):
    """Format a register name as a C expression."""
    if not name:
        return "0"

    # Segment registers → constants
    if name in ("fs", "gs", "cs", "ds", "es", "ss"):
        return f"0 /* seg:{name} */"

    # Map sub-registers to expressions on 32-bit locals
    SUB_REGS = {
        "al": "LO8(eax)", "ah": "HI8(eax)", "ax": "LO16(eax)",
        "bl": "LO8(ebx)", "bh": "HI8(ebx)", "bx": "LO16(ebx)",
        "cl": "LO8(ecx)", "ch": "HI8(ecx)", "cx": "LO16(ecx)",
        "dl": "LO8(edx)", "dh": "HI8(edx)", "dx": "LO16(edx)",
        "si": "LO16(esi)", "di": "LO16(edi)",
        "bp": "LO16(ebp)", "sp": "LO16(esp)",
    }
    if name in SUB_REGS:
        return SUB_REGS[name]
    return name


def _fmt_set_reg(name, value_expr):
    """Format assignment to a register, handling sub-register writes."""
    # Segment registers → no-op
    if name in ("fs", "gs", "cs", "ds", "es", "ss"):
        return f"/* mov {name}, {value_expr} - segment register */;"

    SET_MAP = {
        "al": f"SET_LO8(eax, {value_expr})",
        "ah": f"SET_HI8(eax, {value_expr})",
        "ax": f"SET_LO16(eax, {value_expr})",
        "bl": f"SET_LO8(ebx, {value_expr})",
        "bh": f"SET_HI8(ebx, {value_expr})",
        "bx": f"SET_LO16(ebx, {value_expr})",
        "cl": f"SET_LO8(ecx, {value_expr})",
        "ch": f"SET_HI8(ecx, {value_expr})",
        "cx": f"SET_LO16(ecx, {value_expr})",
        "dl": f"SET_LO8(edx, {value_expr})",
        "dh": f"SET_HI8(edx, {value_expr})",
        "dx": f"SET_LO16(edx, {value_expr})",
        "si": f"SET_LO16(esi, {value_expr})",
        "di": f"SET_LO16(edi, {value_expr})",
        "bp": f"SET_LO16(ebp, {value_expr})",
        "sp": f"SET_LO16(esp, {value_expr})",
    }
    if name in SET_MAP:
        return SET_MAP[name] + ";"
    return f"{name} = {value_expr};"


def _fmt_imm(val):
    """Format an immediate value as a C hex literal."""
    if val == 0:
        return "0"
    if val <= 9:
        return str(val)
    if val > 0x7FFFFFFF:
        return f"0x{val:08X}u"
    return f"0x{val:X}"


def _mem_accessor(size):
    """Return the MEM macro name for a given operand size."""
    return {1: "MEM8", 2: "MEM16", 4: "MEM32"}.get(size, "MEM32")


def _smem_accessor(size):
    """Return the signed MEM macro for a given operand size."""
    return {
        1: "SMEM8", 2: "SMEM16", 4: "SMEM32", 8: "SMEM64",
    }.get(size, "SMEM32")


def _fmt_fpu_operand(op):
    """Format an x87 memory or stack-register operand for reading."""
    if op.type == "mem":
        accessor = "MEMD" if op.mem_size == 8 else "MEMF"
        return f"{accessor}({_fmt_mem(op)})"
    if op.type == "reg":
        name = op.reg or ""
        if name == "st":
            return "fp_st(0)"
        if name.startswith("st(") and name.endswith(")"):
            return f"fp_st({name[3:-1]})"
    return None


def _fmt_mem(op):
    """Format a memory operand as a C expression (the address computation).

    An fs-relative operand is offset by XBOX_FS_BASE. The prefix used to be
    dropped, which put the TIB at guest address 0 -- the same address a null
    pointer dereferences. Two things went wrong there and both were silent: a
    null check written as `cmp byte [ecx], 0` read the TIB's first byte (0xFF,
    the end-of-chain marker) and decided the pointer was fine, and a store
    through a null pointer overwrote the exception-chain head instead of
    faulting. With the TIB moved off page zero, that page can be left
    unmapped and both become immediate, locatable faults.
    """
    parts = []
    if getattr(op, "mem_seg", None) == "fs":
        parts.append("XBOX_FS_BASE")
    if op.mem_base:
        parts.append(_fmt_reg(op.mem_base))
    if op.mem_index:
        idx = _fmt_reg(op.mem_index)
        if op.mem_scale and op.mem_scale > 1:
            parts.append(f"{idx} * {op.mem_scale}")
        else:
            parts.append(idx)
    if op.mem_disp:
        if op.mem_disp < 0:
            # Negative displacement - but we stored unsigned, check sign
            if op.mem_disp > 0x80000000:
                # Actually negative (two's complement)
                signed_disp = op.mem_disp - 0x100000000
                if parts:
                    parts.append(f"- {_fmt_imm(-signed_disp)}")
                else:
                    parts.append(_fmt_imm(op.mem_disp))
            else:
                parts.append(_fmt_imm(op.mem_disp))
        else:
            parts.append(_fmt_imm(op.mem_disp))
    if not parts:
        return "0"
    return " + ".join(parts)


def _fmt_mem_read(op):
    """Format reading from a memory operand."""
    accessor = _mem_accessor(op.mem_size)
    addr = _fmt_mem(op)
    return f"{accessor}({addr})"


def _fmt_mem_write(op, value_expr):
    """Format writing to a memory operand."""
    accessor = _mem_accessor(op.mem_size)
    addr = _fmt_mem(op)
    return f"{accessor}({addr}) = {value_expr};"


_REG_WIDTH = {
    "al": 1, "ah": 1, "bl": 1, "bh": 1, "cl": 1, "ch": 1, "dl": 1, "dh": 1,
    "ax": 2, "bx": 2, "cx": 2, "dx": 2, "si": 2, "di": 2, "bp": 2, "sp": 2,
}


def _operand_width(op):
    """Byte width of an operand, or None when it carries no width of its own.

    Memory operands know their size; registers imply it by name; immediates do
    not have one and take it from the other operand. Getting this wrong makes a
    narrow compare test a widened value - "cmp word ptr [x], -1" against
    0xFFFFFFFF never matches, because a 16-bit -1 is 0xFFFF.
    """
    if op.type == "mem":
        return getattr(op, "mem_size", None) or 4
    if op.type == "reg":
        return _REG_WIDTH.get(str(op.reg).lower(), 4)
    if op.type == "expr":
        return op.mem_size or None
    return None


def _narrow_source(ops):
    """An arithmetic source at the destination's width.

    The disassembler sign-extends a narrow immediate to 32 bits, so
    "adc ax, -1" arrives as 0xFFFFFFFF and its carry lands in the wrong bit."""
    src = _fmt_operand_read(ops[1])
    width = _operand_width(ops[0]) or 4
    if ops[1].type == "imm" and width < 4:
        return f"(({src}) & 0x{(1 << width * 8) - 1:X}u)"
    return src


def _fmt_operand_read(op):
    """Format reading any operand type."""
    if op.type == "reg":
        return _fmt_reg(op.reg)
    elif op.type == "imm":
        return _fmt_imm(op.imm)
    elif op.type == "mem":
        return _fmt_mem_read(op)
    elif op.type == "expr":
        return op.expr
    return "/* unknown operand */"


_WORD_REGS = frozenset(("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"))


def _is_word_operand(op):
    """A 16-bit push/pop operand: a word register or a word memory slot."""
    if op.type == "reg":
        return op.reg in _WORD_REGS
    return op.type == "mem" and op.mem_size == 2


_SEGMENT_REGS = frozenset(("cs", "ds", "es", "fs", "gs", "ss"))


_LEGACY_PREFIXES = frozenset((0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65,
                              0x66, 0x67, 0xF0, 0xF2, 0xF3))


def _has_opsize_prefix(insn):
    """True if a 66 operand-size prefix is among the leading prefix bytes.

    Prefixes come in any order (`2e 66 6a 05` is a 16-bit push), so the
    whole run is scanned; it stops at the opcode, so an immediate or
    displacement byte of 0x66 does not count.
    """
    for b in bytes.fromhex(getattr(insn, "bytes_hex", "") or ""):
        if b == 0x66:
            return True
        if b not in _LEGACY_PREFIXES:
            return False
    return False


def _is_word_segment(insn, op):
    """A segment register push/pop with an operand-size prefix: 2 bytes.

    Without the prefix it moves esp by 4 in 32-bit code (see _lift_push).
    """
    return (op.type == "reg" and op.reg in _SEGMENT_REGS
            and _has_opsize_prefix(insn))


def _fmt_operand_write(op, value_expr):
    """Format writing to any operand type. Returns a C statement."""
    if op.type == "reg":
        return _fmt_set_reg(op.reg, value_expr)
    elif op.type == "mem":
        return _fmt_mem_write(op, value_expr)
    return f"/* cannot write to {op.type} */;"


# ── Condition code mapping ───────────────────────────────────

# Maps jcc mnemonic → (cmp_macro, test_macro, description)
# cmp_macro takes (lhs, rhs), test_macro takes (lhs, rhs)
COND_MAP = {
    "je":   ("CMP_EQ",  "TEST_Z",  "equal / zero"),
    "jz":   ("CMP_EQ",  "TEST_Z",  "zero"),
    "jne":  ("CMP_NE",  "TEST_NZ", "not equal / not zero"),
    "jnz":  ("CMP_NE",  "TEST_NZ", "not zero"),
    "jb":   ("CMP_B",   None,      "below (unsigned <)"),
    "jnae": ("CMP_B",   None,      "below"),
    "jae":  ("CMP_AE",  None,      "above or equal (unsigned >=)"),
    "jnb":  ("CMP_AE",  None,      "above or equal"),
    "jbe":  ("CMP_BE",  None,      "below or equal (unsigned <=)"),
    "jna":  ("CMP_BE",  None,      "below or equal"),
    "ja":   ("CMP_A",   None,      "above (unsigned >)"),
    "jl":   ("CMP_L",   "TEST_S",  "less (signed <)"),
    "jge":  ("CMP_GE",  None,      "greater or equal (signed >=)"),
    "jle":  ("CMP_LE",  None,      "less or equal (signed <=)"),
    "jg":   ("CMP_G",   None,      "greater (signed >)"),
    "js":   (None,       "TEST_S",  "sign (negative)"),
    "jns":  (None,       None,      "not sign (positive)"),
    "jo":   (None,       None,      "overflow"),
    "jno":  (None,       None,      "not overflow"),
    "jp":   (None,       None,      "parity"),
    "jnp":  (None,       None,      "not parity"),
    "jecxz": (None,      None,      "ecx is zero"),
    "jcxz":  (None,      None,      "cx is zero"),
}

# The EFLAGS bits a condition code reads. The translator's --join-flags uses
# them to know which bits each edge into a join has to write to g_eflags.
# Table from apexJCL/xboxrecomp 6a09f50 (MIT), lifter.py _CC_BITS.
FLAG_CF, FLAG_PF, FLAG_ZF, FLAG_SF, FLAG_OF = 0x1, 0x4, 0x40, 0x80, 0x800
FLAG_ALL = FLAG_CF | FLAG_PF | FLAG_ZF | FLAG_SF | FLAG_OF
_CC_BITS = {
    "b": FLAG_CF, "nae": FLAG_CF, "c": FLAG_CF,
    "ae": FLAG_CF, "nb": FLAG_CF, "nc": FLAG_CF,
    "e": FLAG_ZF, "z": FLAG_ZF, "ne": FLAG_ZF, "nz": FLAG_ZF,
    "be": FLAG_CF | FLAG_ZF, "na": FLAG_CF | FLAG_ZF,
    "a": FLAG_CF | FLAG_ZF, "nbe": FLAG_CF | FLAG_ZF,
    "s": FLAG_SF, "ns": FLAG_SF, "o": FLAG_OF, "no": FLAG_OF,
    "p": FLAG_PF, "pe": FLAG_PF, "np": FLAG_PF, "po": FLAG_PF,
    "u": FLAG_PF, "nu": FLAG_PF,
    "l": FLAG_SF | FLAG_OF, "nge": FLAG_SF | FLAG_OF,
    "ge": FLAG_SF | FLAG_OF, "nl": FLAG_SF | FLAG_OF,
    "le": FLAG_ZF | FLAG_SF | FLAG_OF, "ng": FLAG_ZF | FLAG_SF | FLAG_OF,
    "g": FLAG_ZF | FLAG_SF | FLAG_OF, "nle": FLAG_ZF | FLAG_SF | FLAG_OF,
}


# Every SETcc and CMOVcc the lifter turns into a condition. seto/setno and
# cmovo/cmovno were missing: they fell through to RECOMP_UNIMPL (a silent
# no-op) although _make_condition has had a jo/jno rule for every setter
# (found by tools/difftest against Unicorn, 2026-12-10).
_CC_NAMES = ("o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns",
             "p", "np", "pe", "po", "l", "ge", "le", "g")
SETCC_MNEMONICS = frozenset("set" + c for c in _CC_NAMES)
CMOVCC_MNEMONICS = frozenset("cmov" + c for c in _CC_NAMES)


def cond_bits(mnemonic):
    """The EFLAGS bits a jcc, setcc, cmovcc or fcmovcc reads; 0 for others."""
    for prefix in ("fcmov", "cmov", "set", "j"):
        if mnemonic.startswith(prefix):
            return _CC_BITS.get(mnemonic[len(prefix):], 0)
    return 0


# Instructions that set arithmetic flags (primary set, fully handled)
FLAG_SETTERS = frozenset({
    "cmp", "test", "sub", "add", "and", "or", "xor",
    "inc", "dec", "neg", "shl", "shr", "sar", "imul", "mul", "adc", "sbb",
    "comiss", "comisd", "ucomiss", "ucomisd",  # SSE float compare
})

# Arithmetic whose carry-out the lifter computes into _cf next to the write.
#
# A jb/jae reading CF after one of these is exact, which matters because the
# generic fallback is a _flags variable nothing ever assigns -- the condition
# came out always-false. MSVC's bit-oriented decoders are built entirely from
# this shape: "add reg, reg" to shift the top bit into CF, then jae on it.
# Setters that WRITE their destination and whose ZF/SF a later jcc reads. The
# destination can be overwritten between the two, so each of these publishes
# its result into _fa/_fas next to the write and the condition reads that --
# the rule inc/dec has followed since "Result at the flag-setting
# instruction, before later MOVs". See Lifter._result_snapshot.
_RESULT_SNAPSHOT_SETTERS = frozenset({
    "and", "or", "xor", "adc", "sbb", "neg",
    "shl", "sal", "shr", "sar", "shld", "shrd",
    "add", "sub",
    # xadd is an add whose flags come from the sum; the lift publishes that
    # sum, since the memory word it was added into can move again at once.
    "xadd",
})
# ...and the two whose conditions also need the SOURCE, to recover the
# original destination from the result. Theirs goes into _fb, captured before
# the write because `sub eax, eax` would otherwise snapshot an operand it has
# already destroyed.
_RESULT_SRC_SETTERS = frozenset({"add", "sub", "xadd"})

CF_TRACKED = frozenset({
    "add", "sub", "adc", "sbb", "shl", "shr", "sar", "xadd", "shld", "shrd",
})

# bts/btr/btc WRITE the bit they report, so a read at the consumer gives the
# value after the write. Their CF only exists if it was captured before the
# write, which is what _cf is for. (The locked forms are lifted as atomics on
# this set.)
BT_MODIFY = frozenset({"bts", "btr", "btc"})
# All four report CF through _cf: a consumer re-reading even plain bt's bit
# sees whatever was written to the base or the offset in between.
BT_FAMILY = BT_MODIFY | {"bt"}

def _is_locked(insn):
    """The LOCK prefix (disasm.Instruction.locked; the tests' stand-in
    instructions may not carry the field)."""
    return bool(getattr(insn, "locked", False))


def _insn_text(insn):
    """The instruction as spelled, for a comment."""
    text = getattr(insn, "text", None)
    if text is None:
        text = f"{'lock ' if _is_locked(insn) else ''}{insn.mnemonic} {getattr(insn, 'op_str', '')}"
    return text.strip()


# Read-modify-writes the LOCK prefix makes atomic (Lifter._lift_locked_rmw).
_LOCKED_RMW = frozenset({"add", "sub", "and", "or", "xor", "inc", "dec",
                         "neg", "not", "adc", "sbb", "bts", "btr", "btc"})

# Arithmetic that writes its destination and leaves ZF as (destination == 0).
# A join can unify two different setters from this set when they share a
# destination register, because a je or jne then means the same thing on both
# edges. cmp and test are deliberately absent: they write no destination.
ZF_FROM_DEST = frozenset({
    "sub", "add", "and", "or", "xor", "inc", "dec", "neg",
    "adc", "sbb", "shl", "shr", "sar",
})

# Additional instructions that modify EFLAGS (tracked but handled as generic)
_EFLAGS_SETTERS = frozenset({
    "shld", "shrd", "rol", "ror", "rcl", "rcr",  # Shifts/rotates set CF
    "bsf", "bsr",       # Bit scan sets ZF
    "bt", "bts", "btr", "btc",  # Bit test sets CF
    "cmpxchg",           # Compare-and-exchange sets the flags of (eax - dest)
    "cmpxchg8b",         # ... and the 64-bit one sets ZF only
    "xadd",              # Exchange-and-add sets flags
})

# Instructions with undefined/unpredictable flags (clear tracking)
_FLAGS_UNDEFINED = frozenset({
    "div", "idiv",  # Flags partially undefined
    # "lock xadd" is no longer a mnemonic of its own: the LOCK prefix is a
    # flag on the Instruction (disasm.Instruction.locked), so the locked and
    # unlocked spellings take the same flag path -- xadd, in _EFLAGS_SETTERS.
    # popfd is in neither set. It REPLACES every flag with whatever was
    # pushed, so the last comparison is gone, but the new flags are known at
    # run time: popfd is its own setter and a jcc after it reads g_eflags.
    # It used to sit in _EFLAGS_PRESERVE, next to pushfd, which does
    # read-and-preserve and does belong there.
})

# SSE compare predicates, by the CMPPS/CMPSS immediate. The named forms
# (cmpltss, cmpnleps, ...) are the same instruction with the immediate
# spelled out, so both lift through one table.
_SSE_CMP_PRED = {"eq": 0, "lt": 1, "le": 2, "unord": 3,
                 "neq": 4, "nlt": 5, "nle": 6, "ord": 7}
_SSE_CMP_NAMED = {f"cmp{p}{w}": (n, w) for p, n in _SSE_CMP_PRED.items()
                  for w in ("ps", "ss", "pd", "sd")}
_BARE_STRING_COMPARES = ("cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd")


# Instructions that do NOT modify EFLAGS (preserve flag tracking)
_EFLAGS_PRESERVE = frozenset({
    # General-purpose data movement / stack
    "mov", "lea", "push", "pop", "nop", "leave", "enter", "ret",
    "movzx", "movsx", "xchg", "bswap",
    "cdq", "cwde", "cbw", "cwd",
    "lahf",
    "not",  # NOT does not modify flags
    "call",
    "int3", "int", "wait", "pause",
    "cld", "std", "cli", "sti",
    # LOOP counts ECX down and branches on it; LOOPE/LOOPNE additionally
    # read ZF. None of the three write EFLAGS, so a comparison before the
    # loop still answers the jcc after it.
    "loop", "loope", "loopne",
    # pushfd READS the flags and leaves them alone, so it belongs here.
    # popfd does NOT: it replaces every flag and is its own setter (see the
    # note in _FLAGS_UNDEFINED and the popfd arm of _make_condition).
    "pushfd", "pushf", "pushal", "pushad", "popal", "popad", "pushaw", "popaw",
    # cpuid writes eax..edx and no flags.
    "cpuid",
    "sgdt", "ljmp", "sfence", "wbinvd",
    "stmxcsr", "ldmxcsr",
    # SSE scalar float
    "movss", "movsd",
    "addss", "subss", "mulss", "divss",
    "minss", "maxss", "sqrtss", "rsqrtss", "rcpss",
    "addsd", "subsd", "mulsd", "divsd",
    "minsd", "maxsd", "sqrtsd",
    "cvtsi2ss", "cvtss2si", "cvttss2si",
    "cvtsi2sd", "cvtsd2si", "cvttsd2si",
    "cvtss2sd", "cvtsd2ss",
    "cvtps2pd", "cvtpd2ps", "cvtdq2ps", "cvtps2dq", "cvttps2dq",
    "cvtdq2pd", "cvtpd2dq", "cvttpd2dq",
    "cvtpi2pd", "cvtpd2pi", "cvttpd2pi",
    "cmpss", "cmpsd",
    "cmpltss", "cmpeqss", "cmpleps", "cmpneqss",
    # SSE packed float
    "movaps", "movups", "movlps", "movhps", "movlhps", "movhlps",
    "addps", "subps", "mulps", "divps",
    "minps", "maxps", "sqrtps", "rsqrtps", "rcpps",
    "shufps", "unpcklps", "unpckhps",
    "andps", "orps", "xorps", "andnps",
    "cmpps", "cmpneqps",
    "movmskps",
    # SSE2 packed double
    "movapd", "movupd",
    "addpd", "subpd", "mulpd", "divpd",
    "movlpd", "movhpd", "movmskpd",
    "andpd", "andnpd", "orpd",
    "shufpd", "unpcklpd", "unpckhpd",
    "cmppd",
    "cmpeqpd", "cmpltpd", "cmplepd", "cmpunordpd",
    "cmpneqpd", "cmpnltpd", "cmpnlepd", "cmpordpd",
    "cmpeqsd", "cmpltsd", "cmplesd", "cmpunordsd",
    "cmpneqsd", "cmpnltsd", "cmpnlesd", "cmpordsd",
    "minpd", "maxpd", "sqrtpd",
    # SSE/MMX integer
    "movd", "movq", "movntq", "maskmovq",
    "movdqa", "movdqu", "movnti",
    "movdq2q", "movq2dq", "maskmovdqu",
    "cvtps2pi", "cvttps2pi", "pinsrw", "pextrw",
    "emms",
    "paddb", "paddw", "paddd", "paddq",
    "psubb", "psubw", "psubd", "psubq",
    "paddsb", "paddsw", "paddusb", "psubsb", "psubsw", "psubusb",
    "pavgb", "pavgw", "pminsw", "pmaxsw", "psadbw",
    "pminub", "pmaxub",
    "pmullw", "pmulhw", "pmulhuw", "pmuludq", "pmaddwd",
    "pand", "pandn", "por", "pxor",
    "pcmpeqb", "pcmpeqw", "pcmpeqd",
    "pcmpgtb", "pcmpgtw", "pcmpgtd",
    "psllw", "pslld", "psllq",
    "psrlw", "psrld", "psrlq",
    "psraw", "psrad",
    "psrldq", "pslldq",
    "pshufw", "pshufd", "pshufhw", "pshuflw",
    "punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
    "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq",
    "packsswb", "packssdw", "packuswb",
    "pmovmskb",
    "paddusw", "psubusw",
    # String operations (without rep prefix)
    "stosb", "stosw", "stosd",
    "movsb", "movsw", "movsd",
    "lodsb", "lodsw", "lodsd",
    # Prefetch hints
    "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2",
    "clflush",
    # Lifted above but missing here, so the setter before them was dropped
    # and a reader after them got the _flags fallback (or pushfd g_eflags):
    # `test eax, eax; xlatb; jz` never branched. None writes EFLAGS (SDM).
    # Found by tools/difftest seq --mode neutral (2026-12-11).
    "xlat", "xlatb", "movntps", "movntpd", "movntdq", "xorpd", "cvtpi2ps",
    "lfence", "mfence", "in", "out", "rdtsc",
})


def _has_xmm_operand(ops):
    """True for the SSE reading of a mnemonic the string operations share.

    Only "movsd" is ambiguous in the dispatcher today -- "cmpsd" is the other
    mnemonic x86 overloads this way, but it has no SSE lifter here yet. The
    test is written over the operands rather than the mnemonic so it stays
    correct if one is added.
    """
    return any(op is not None and getattr(op, "type", None) == "reg"
               and (getattr(op, "reg", None) or "").startswith("xmm")
               for op in (ops or ()))


def _make_condition(jcc, flag_setter, flag_ops):
    """
    Generate a C condition expression for a jcc based on what set the flags.
    Returns (cond_expr, description) or None.
    """
    jcc = {"jpe": "jp", "jpo": "jnp"}.get(jcc, jcc)
    cond_info = COND_MAP.get(jcc)
    if not cond_info:
        return None
    cmp_macro, test_macro, desc = cond_info

    # Compares of different widths met at a join (translator
    # _merge_flag_states). Each edge masked and sign-extended its own
    # operands into _fa/_fb/_fas/_fbs, so ZF, CF, the unsigned and signed
    # orders and PF read the same from either edge. SF and OF are the top bit
    # of the difference at the edge's width, which the consumer cannot know.
    if flag_setter == "cmp_mixed":
        if jcc in ("js", "jns", "jo", "jno"):
            return None
        flag_setter = "cmp"

    # A shift by a register count: _shz says the count was zero, and then
    # every flag is still the previous setter's, whose snapshot the guarded
    # shift did not overwrite. With no answer for the previous setter the
    # shift's own answer stands, as before the guard (sweep L243).
    if flag_setter == "__shift_cl":
        shift, shift_ops, prev, prev_ops = flag_ops
        mine = _make_condition(jcc, shift, shift_ops)
        if not mine:
            return None
        before = _make_condition(jcc, prev, prev_ops) if prev else None
        if not before:
            return mine
        return f"(_shz ? ({before[0]}) : ({mine[0]}))", mine[1]

    # ── rol/ror: CF (in _cf) and OF (in _fro) only ──
    # ZF, SF and PF are still the setter's before the rotate, which rides
    # along in the state: `test eax, eax; rol ecx, 1; jz` answers from the
    # test (it fell to the never-assigned _flags before). A condition of
    # that setter which re-reads the rotated operand is refused: the rotate
    # changed it. After MisterAlex95/Xrecomp 2db4a566 (MIT; NOTICE).
    if flag_setter == "__rot":
        rot, rot_ops, prev, prev_ops = flag_ops
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        if jcc == "jo":
            return "(_fro != 0)", desc
        if jcc == "jno":
            return "(_fro == 0)", desc
        if not prev:
            return None
        rotated = _fmt_operand_read(rot_ops[0]) if rot_ops else None

        def keep(cc):
            got = _make_condition(cc, prev, prev_ops)
            if not got or (rotated and rotated in got[0]):
                return None
            return got[0]

        if jcc in ("je", "jz", "jne", "jnz", "js", "jns", "jp", "jnp"):
            got = keep(jcc)
            return (got, desc) if got else None
        zf = keep("je")
        if jcc in ("jbe", "jna", "ja", "jnbe"):
            if not zf:
                return None
            if jcc in ("jbe", "jna"):
                return f"(_cf || ({zf}))", desc
            return f"(!_cf && !({zf}))", desc
        sf = keep("js")
        if not sf:
            return None
        less = f"(({sf}) != (_fro != 0))"
        if jcc in ("jl", "jnge"):
            return less, desc
        if jcc in ("jge", "jnl"):
            return f"!{less}", desc
        if not zf:
            return None
        if jcc in ("jle", "jng"):
            return f"(({zf}) || {less})", desc
        if jcc in ("jg", "jnle"):
            return f"(!({zf}) && !{less})", desc
        return None

    # A join whose predecessors disagree on which instruction set the flags,
    # but agree that the zero flag came from the same destination register.
    #
    # "sub eax, ecx" on one edge and "dec eax" on the other are different
    # setters, so the state cannot be inherited as itself -- yet both leave
    # ZF as (eax == 0), which is all a je or jne needs. The translator
    # recognises that case and passes this marker.
    #
    # Only ZF is answerable from it. dec does not write CF, so a jb after the
    # same join would be reading a flag one predecessor never set; returning
    # None there leaves the existing fallback in place.
    #
    # It reads the result snapshot, not the register. Every setter in
    # ZF_FROM_DEST publishes its result into _fa, masked to the destination's
    # width, where it computes it -- and an instruction that leaves EFLAGS
    # alone can still rewrite the register between the join and the jcc.
    # MSVC's signed `x % 2` is exactly that: `and edx, 80000001h`, a
    # dec/or/inc fix-up on the negative edge (hence the join), then `cdq` for
    # the division by 2 that follows, then the jne. Re-reading edx after the
    # cdq asked about the sign of eax instead of the remainder, so the branch
    # never went the odd way. MechAssault 2's ray-vs-box test picks the face
    # normal that way (0x00255AFD): every +axis face came back as -axis and
    # the mechs could not stand on a building. From LegendaryXP's
    # MechAssault2-recomp (MIT).
    if flag_setter == "__zf_from_dest" and flag_ops:
        if jcc in ("je", "jz"):
            return "(_fa == 0)", desc
        if jcc in ("jne", "jnz"):
            return "(_fa != 0)", desc
        return None

    # A cmp/test that is not fused with its jcc snapshots its operands into
    # _fa/_fb (zero-extended) and _fas/_fbs (sign-extended) at the point the
    # comparison happens. Use those rather than re-reading registers that may
    # since have changed.
    SIGNED = {"CMP_L", "CMP_LE", "CMP_G", "CMP_GE", "TEST_S"}
    if (flag_setter in ("cmp", "test", "bsf", "bsr", "cmpxchg")
            and len(flag_ops) >= 2):
        signed = (cmp_macro in SIGNED) or (test_macro in SIGNED)
        lhs, rhs = ("_fas", "_fbs") if signed else ("_fa", "_fb")
    elif flag_setter in _RESULT_SNAPSHOT_SETTERS and flag_ops:
        # Same reason as the cmp/test snapshot above, for the family that
        # WRITES its destination rather than only reading it.
        lhs = "_fa"
        if flag_setter in _RESULT_SRC_SETTERS and len(flag_ops) >= 2:
            rhs = "_fb"
        elif len(flag_ops) >= 2:
            rhs = _fmt_operand_read(flag_ops[1])
        else:
            rhs = None
    elif len(flag_ops) >= 2:
        lhs = _fmt_operand_read(flag_ops[0])
        rhs = _fmt_operand_read(flag_ops[1])
    elif len(flag_ops) == 1:
        lhs = _fmt_operand_read(flag_ops[0])
        rhs = None
    else:
        lhs = None
        rhs = None
    # _fa is zero-extended, so (int32_t)_fa is never negative for an 8- or
    # 16-bit result. Sign tests read _fas, the same snapshot sign-extended.
    slhs = "_fas" if lhs == "_fa" else f"(int32_t){lhs}"

    # ── stc/clc/cmc: CF is _cf; the other flags are not tracked ──
    if flag_setter == "__cf_only":
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        return None

    # ── popfd: the flags are whatever image it loaded into g_eflags ──
    if flag_setter == "popfd":
        cf, pf, zf = "(g_eflags & 0x001u)", "(g_eflags & 0x004u)", "(g_eflags & 0x040u)"
        sf, of = "(g_eflags & 0x080u)", "(g_eflags & 0x800u)"
        lt = "(((g_eflags >> 7) ^ (g_eflags >> 11)) & 1u)"   # SF != OF
        popfd_map = {
            "je": zf, "jz": zf, "jne": f"!{zf}", "jnz": f"!{zf}",
            "jb": cf, "jnae": cf, "jc": cf,
            "jae": f"!{cf}", "jnb": f"!{cf}", "jnc": f"!{cf}",
            "jbe": f"({cf} || {zf})", "jna": f"({cf} || {zf})",
            "ja": f"!({cf} || {zf})", "jnbe": f"!({cf} || {zf})",
            "js": sf, "jns": f"!{sf}", "jo": of, "jno": f"!{of}",
            "jp": pf, "jpe": pf, "jnp": f"!{pf}", "jpo": f"!{pf}",
            "jl": lt, "jnge": lt, "jge": f"!{lt}", "jnl": f"!{lt}",
            "jle": f"({zf} || {lt})", "jng": f"({zf} || {lt})",
            "jg": f"!({zf} || {lt})", "jnle": f"!({zf} || {lt})",
        }
        expr = popfd_map.get(jcc)
        return (f"{expr} /* popfd */", desc) if expr else None

    # ── sahf: the flags are the AH image it loaded, snapshotted in _fa ──
    # Reading g_fp_cmp here instead (the fcomi map below) answered from the
    # last compare, so a status word from anything else never reached the
    # branch: after an unordered compare, the CRT fmod's `fprem; fnstsw ax;
    # sahf; jp loop` spun forever. For a compare-sourced status the answer is
    # the same, since RECOMP_FCMP_CC encodes C3/C2/C0 as the hardware does.
    if flag_setter == "sahf":
        cf, pf, zf, sf = "(_fa & 0x01u)", "(_fa & 0x04u)", "(_fa & 0x40u)", "(_fa & 0x80u)"
        sahf_map = {
            "je": zf, "jz": zf, "jne": f"!{zf}", "jnz": f"!{zf}",
            "jb": cf, "jnae": cf, "jc": cf,
            "jae": f"!{cf}", "jnb": f"!{cf}", "jnc": f"!{cf}",
            "jbe": "(_fa & 0x41u)", "jna": "(_fa & 0x41u)",
            "ja": "!(_fa & 0x41u)", "jnbe": "!(_fa & 0x41u)",
            "js": sf, "jns": f"!{sf}",
            "jp": pf, "jpe": pf, "jnp": f"!{pf}", "jpo": f"!{pf}",
        }
        expr = sahf_map.get(jcc)
        return (f"{expr} /* sahf */", desc) if expr else None

    # ── FPU compare-to-EFLAGS: no standard operands ──
    if flag_setter in ("fcompi", "fcomip", "fucomi", "fucompi",
                        "fucomip", "fcomi"):
        # g_fp_cmp is -1 less, 0 equal, 1 greater, 2 unordered. An
        # unordered compare sets ZF, PF and CF all three, so it reads as
        # below AND equal AND parity. Comparing g_fp_cmp against 0 made 2 look
        # "greater": ja/jae went the wrong way on every NaN, and jp/jnp were
        # constants.
        fpu_cmp_map = {
            "ja": "(g_fp_cmp == 1)", "jnbe": "(g_fp_cmp == 1)",
            "jae": "(g_fp_cmp == 0 || g_fp_cmp == 1)",
            "jnb": "(g_fp_cmp == 0 || g_fp_cmp == 1)",
            "jnc": "(g_fp_cmp == 0 || g_fp_cmp == 1)",
            "jb": "(g_fp_cmp < 0 || g_fp_cmp == 2)",
            "jnae": "(g_fp_cmp < 0 || g_fp_cmp == 2)",
            "jc": "(g_fp_cmp < 0 || g_fp_cmp == 2)",
            "jbe": "(g_fp_cmp != 1)", "jna": "(g_fp_cmp != 1)",
            "je": "(g_fp_cmp == 0 || g_fp_cmp == 2)",
            "jz": "(g_fp_cmp == 0 || g_fp_cmp == 2)",
            "jne": "(g_fp_cmp == -1 || g_fp_cmp == 1)",
            "jnz": "(g_fp_cmp == -1 || g_fp_cmp == 1)",
            "jp": "(g_fp_cmp == 2)", "jpe": "(g_fp_cmp == 2)",
            "jnp": "(g_fp_cmp != 2)", "jpo": "(g_fp_cmp != 2)",
        }
        expr = fpu_cmp_map.get(jcc)
        if expr:
            return f"{expr} /* {flag_setter} */", desc
        return None

    # If no operands available for other flag-setters, can't generate condition
    if lhs is None:
        return None

    # ── comiss/ucomiss: float comparison, sets CF/ZF/PF ──
    if flag_setter in ("comiss", "comisd", "ucomiss", "ucomisd"):
        def _sse_op(op):
            if op.type == "reg" and op.reg and op.reg.startswith("xmm"):
                return f"{op.reg}.f[0]"
            elif op.type == "reg":
                return op.reg
            elif op.type == "mem":
                if op.mem_size == 8:
                    return f"MEMD({_fmt_mem(op)})"
                return f"MEMF({_fmt_mem(op)})"
            return _fmt_operand_read(op)
        # Read the snapshot the compare left rather than the operands, which
        # may since have been overwritten. _sse_op stays in use for the
        # description only.
        (void_a, void_b) = (
            _sse_op(flag_ops[0]) if len(flag_ops) >= 1 else "0.0f",
            _sse_op(flag_ops[1]) if len(flag_ops) >= 2 else "0.0f",
        )
        desc = f"{desc} ({void_a} vs {void_b})" if desc else desc
        a, b = "_fca", "_fcb"
        # comiss uses unsigned condition codes (CF, ZF), and an unordered
        # compare -- either side NaN -- sets ZF, PF and CF all three. The C
        # relational operators are all false on NaN, which is right for
        # ja/jae and wrong for everything that reads a set flag.
        u = f"({a} != {a} || {b} != {b})"
        if jcc in ("ja", "jnbe"):
            return f"({a} > {b})", desc
        if jcc in ("jae", "jnb", "jnc"):
            return f"({a} >= {b})", desc
        if jcc in ("jb", "jnae", "jc"):
            return f"({a} < {b} || {u})", desc
        if jcc in ("jbe", "jna"):
            return f"({a} <= {b} || {u})", desc
        if jcc in ("je", "jz"):
            return f"({a} == {b} || {u})", desc
        if jcc in ("jne", "jnz"):
            return f"({a} != {b} && !{u})", desc
        if jcc in ("jp", "jpe"):
            return u, desc
        if jcc in ("jnp", "jpo"):
            return f"!{u}", desc
        # "The OF, SF and AF flags in the EFLAGS register are set to 0" (SDM
        # COMISS/UCOMISS): the signed conditions are ZF tests or constants.
        # They read the `_flags` fallback before (difftest).
        signed = {"js": "0", "jns": "1", "jo": "0", "jno": "1",
                  "jl": "0", "jnge": "0", "jge": "1", "jnl": "1",
                  "jle": f"({a} == {b} || {u})", "jng": f"({a} == {b} || {u})",
                  "jg": f"({a} != {b} && !{u})", "jnle": f"({a} != {b} && !{u})"}
        if jcc in signed:
            return signed[jcc], desc
        return None

    # SF is the sign bit of the result at the OPERAND's width, not at 32 bits.
    # `test dl, dl; jns` asks about bit 7; evaluating the zero-extended byte as
    # an int32 makes 0x80..0xFF look positive and the branch always goes the
    # same way. Same defect the signed compares had before the width-aware
    # CMP_L/CMP_G landed -- js/jns were simply missed at the time.
    _sf_width = _operand_width(flag_ops[0]) if flag_ops else None
    if _sf_width is None and len(flag_ops) > 1:
        _sf_width = _operand_width(flag_ops[1])
    _sf_cast = {1: "(int8_t)", 2: "(int16_t)"}.get(_sf_width, "(int32_t)")
    # SF AFTER A COMPARE IS THE SIGN BIT OF THE WRAPPED DIFFERENCE, AND THE
    # SUBTRACTION MUST BE DONE UNSIGNED TO GET IT.
    #
    # `cmp` snapshots its operands sign-extended into _fas/_fbs, so the obvious
    # spelling is `(int32_t)(_fas - _fbs) < 0`. Signed overflow is undefined
    # behaviour, and this subtraction overflows for exactly the inputs the
    # question is about: cmp 0x80000000, 1 leaves 0x7FFFFFFF on the hardware,
    # so SF is 0, while the C expression is INT_MIN - 1. From -O1 the compiler
    # is entitled to fold `a - b < 0` to `a < b`, which answers 1. It does:
    # gcc and clang both give 0 at -O0 and 1 at -O1 and above, so the emitted
    # program's meaning changes with the optimisation level.
    #
    # Unsigned subtraction is defined to wrap, so doing it in the unsigned type
    # of the operand's own width and taking the top bit is exactly the
    # hardware's SF, at every width, with no undefined case.
    _sf_utype = {1: "uint8_t", 2: "uint16_t"}.get(_sf_width, "uint32_t")
    _sf_top = {1: 7, 2: 15}.get(_sf_width, 31)

    def _sf_of_difference(a, b):
        return (f"(({_sf_utype})(({_sf_utype})({a}) - ({_sf_utype})({b}))"
                f" >> {_sf_top})")

    # OF of a - b: the operands differ in sign and the result's sign differs
    # from a's. Unsigned at the operand's width, for the same reason as SF.
    def _of_of_difference(a, b):
        t = _sf_utype
        return (f"(({t})((({t})({a}) ^ ({t})({b}))"
                f" & (({t})({a}) ^ ({t})(({t})({a}) - ({t})({b}))))"
                f" >> {_sf_top})")

    # ── OF and PF of cmp, sub, add and the logic ops ──
    #
    # The per-mnemonic rules below never defined jo/jno, nor jp/jnp after
    # sub, add and the logic ops, so those fell to the untracked `_flags`
    # fallback (always false), and a pushfd pushed OF and PF as whatever
    # g_eflags held: `cmp al, bl; pushfd` with al = -128, bl = 1 (wraps to
    # 127, OF set) saved OF clear. OF is set when the operands' signs make
    # the result's sign impossible: for a - b they differ and the result's
    # sign is not a's; for a + b they agree and the result's is not a's.
    # sub and add kept only the result and the source, so a is recovered
    # from them (a = r + b, a = r - b). Like SF, it is the top bit at the
    # operand's width, in the unsigned type, so nothing overflows in C. The
    # logic ops clear OF. PF is the parity of the result's low byte.
    #
    # adc and sbb keep their OF in _fb (it needs the operands and the
    # carry-in, gone once the result is written), neg overflows only on the
    # most negative value, and the shifts by one define it from the result:
    # shr from the operand's old top bit, shl from the result's sign XOR the
    # carry out, sar never. Counts above one leave OF undefined.
    #
    # This is the one OF derivation: publish_flags reads it through jo, as
    # every other consumer does. Setters it does not cover return None, and
    # a pushfd after them says so.
    def _top_bit(expr):
        return f"(({_sf_utype})({expr}) >> {_sf_top})"

    def _overflow_flag():
        t = _sf_utype
        if flag_setter == "cmp":
            a, b, r, same_sign = lhs, rhs, f"({lhs}) - ({rhs})", False
        elif flag_setter == "sub" and rhs == "_fb":
            a, b, r, same_sign = "(_fa + _fb)", "_fb", "_fa", False
        elif flag_setter in ("add", "xadd") and rhs == "_fb":
            # xadd sets the flags of the add (difftest: its OF, and so
            # jl/jge/jle/jg, read SF alone)
            a, b, r, same_sign = "(_fa - _fb)", "_fb", "_fa", True
        elif flag_setter in ("and", "or", "xor", "test"):
            return "0"
        elif flag_setter in ("rol", "ror"):
            return "_fro"
        elif flag_setter in ("rcl", "rcr"):
            return "_fb"
        elif lhs != "_fa":
            return None
        elif flag_setter == "neg":
            return f"(_fa == 0x{1 << _sf_top:X}u)"
        elif flag_setter in ("adc", "sbb", "shld", "shrd"):
            return "_fb"
        elif flag_setter == "shr":
            return _top_bit("_fa << 1")
        elif flag_setter in ("shl", "sal"):
            return f"({_top_bit('_fa')} ^ (uint32_t)(_cf != 0))"
        elif flag_setter == "sar":
            return "0"
        else:
            return None
        signs = f"(({t})({a}) ^ ({t})({b}))"
        if same_sign:
            signs = f"(({t})~{signs})"
        return f"((({t})({signs} & (({t})({a}) ^ ({t})({r})))) >> {_sf_top})"

    if jcc in ("jo", "jno"):
        of = _overflow_flag()
        if of is not None:
            return (f"({of} != 0)" if jcc == "jo" else f"({of} == 0)"), desc
    if (flag_setter in ("sub", "add", "and", "or", "xor") and lhs == "_fa"
            and jcc in ("jp", "jpe", "jnp", "jpo")):
        return ("RECOMP_PARITY8(_fa)" if jcc in ("jp", "jpe")
                else "(!RECOMP_PARITY8(_fa))"), desc

    # ── bsf/bsr: ZF is the only flag they define ──
    #
    # ZF is set when the SOURCE was zero, not from any subtraction, and the
    # lifter snapshots that source into _fa with _fb = 0. Everything else --
    # CF, SF, OF, PF -- is architecturally undefined here, so refuse rather
    # than invent a condition for it.
    if flag_setter in ("bsf", "bsr"):
        if jcc in ("je", "jz", "sete", "setz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz", "setne", "setnz"):
            return f"({lhs} != 0)", desc
        return None

    # ── cmp: flags from (a - b), operands unchanged ──
    # cmpxchg sets every flag from (eax - dest), the compare it performed,
    # and the lift snapshots that pair into _fa/_fb in that order. It used to
    # snapshot them the other way round and answer je/jne only; an ordered
    # branch after it (jb, jl...) got no condition at all, and would have
    # compared the operands swapped if it had.
    if flag_setter in ("cmp", "cmpxchg"):
        if cmp_macro:
            return f"{cmp_macro}({lhs}, {rhs})", desc
        if jcc == "js":
            return f"({_sf_of_difference(lhs, rhs)} != 0)", desc
        if jcc == "jns":
            return f"({_sf_of_difference(lhs, rhs)} == 0)", desc
        if jcc == "jp":
            return f"RECOMP_PARITY8(({lhs}) - ({rhs}))", desc
        if jcc == "jnp":
            return f"(!RECOMP_PARITY8(({lhs}) - ({rhs})))", desc
        # Every test is a cmp against zero now (normalise_zero_test), so this
        # arm also answers `test; jo`, which reads 0 here as it must.
        if jcc == "jo":
            return f"({_of_of_difference(lhs, rhs)} != 0)", desc
        if jcc == "jno":
            return f"({_of_of_difference(lhs, rhs)} == 0)", desc
        return None

    # ── test: flags from (a & b), operands unchanged ──
    if flag_setter == "test":
        if test_macro:
            return f"{test_macro}({lhs}, {rhs})", desc
        if cmp_macro:
            return f"{cmp_macro}({lhs} & {rhs}, 0)", desc
        if jcc == "js":
            return f"({_sf_cast}(({lhs}) & ({rhs})) < 0)", desc
        if jcc == "jns":
            return f"({_sf_cast}(({lhs}) & ({rhs})) >= 0)", desc
        if jcc == "jo":
            return "0", desc  # OF=0 after test
        if jcc == "jno":
            return "1", desc
        if jcc == "jp":
            # PF from (a & b) low byte. This is the x87 float branch idiom
            # `fnstsw ax; test ah, mask; jp/jnp` (fnstsw put the compare bits
            # into ah). jp jumps on even parity (PF=1).
            return f"RECOMP_PARITY8(({lhs}) & ({rhs}))", desc
        if jcc == "jnp":
            return f"(!RECOMP_PARITY8(({lhs}) & ({rhs})))", desc
        return None

    # ── mul/imul: _fa holds CF = OF, "the product did not fit" ──
    if flag_setter in ("imul", "mul"):
        if jcc in ("jo", "jb", "jnae", "jc"):
            return "(_fa != 0)", desc
        if jcc in ("jno", "jae", "jnb", "jnc"):
            return "(_fa == 0)", desc
        # jbe (CF or ZF) and ja (neither) with ZF undefined after mul/imul
        # (SDM MUL/IMUL: "SF, ZF, AF, and PF flags are undefined"): CF = 1
        # decides both, and with CF = 0 they hang on ZF alone, so any answer
        # is right there. They read the `_flags` fallback before; difftest's
        # sequences found `imul ecx,ebx,3; cmovbe` not moving on an overflow.
        if jcc in ("jbe", "jna"):
            return "(_fa != 0)", desc
        if jcc in ("ja", "jnbe"):
            return "(_fa == 0)", desc
        return None

    # ── PF, OF and the signed conditions of the result snapshot setters ──
    #
    # _fa is the result at the operand's width and _fas its sign extension,
    # so PF is the parity of _fa and SF is _fas < 0, and OF comes from
    # _overflow_flag. jl/jge/jle/jg are then SF != OF, which the per-mnemonic
    # rules below wrote as SF alone -- wrong whenever the result overflowed,
    # and for 8/16-bit sub, whose rebuilt operand was compared at 32 bits.
    if flag_setter in _RESULT_SNAPSHOT_SETTERS and lhs == "_fa":
        if jcc in ("jp", "jpe"):
            return "RECOMP_PARITY8(_fa)", desc
        if jcc in ("jnp", "jpo"):
            return "!RECOMP_PARITY8(_fa)", desc
        of = _overflow_flag()
        if of is not None:
            less = f"((_fas < 0) != ({of} != 0))"
            signed = {"jo": f"({of} != 0)", "jno": f"({of} == 0)",
                      "jl": less, "jnge": less,
                      "jge": f"!{less}", "jnl": f"!{less}",
                      "jle": f"(_fa == 0 || {less})", "jng": f"(_fa == 0 || {less})",
                      "jg": f"(_fa != 0 && !{less})", "jnle": f"(_fa != 0 && !{less})"}
            if jcc in signed:
                return signed[jcc], desc

    # ── carry conditions, from the _cf the arithmetic already produced ──
    #
    # Ahead of the per-mnemonic rules below, which reconstruct CF from the
    # operands after the write: that reconstruction is wrong whenever the
    # destination is also the source, because both sides then read the result.
    # "add edx, edx" -- the way MSVC shifts a bit into the carry -- turned into
    # "edx < edx", always false. _cf is computed before the write, so it holds
    # for every operand shape, and the translator declares it exactly when a
    # branch like this one is going to read it.
    if flag_setter in CF_TRACKED:
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        # ZF as well: after these the destination holds the result.
        if jcc in ("jbe", "jna"):
            return f"(_cf || {lhs} == 0)", desc
        if jcc in ("ja", "jnbe"):
            return f"(!_cf && {lhs} != 0)", desc

    # ── sub: a = a - b, flags from (a_orig - b) ──
    if flag_setter == "sub":
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        # Ordered: reconstruct original a = result + b
        if cmp_macro and rhs:
            return f"{cmp_macro}((uint32_t){lhs} + (uint32_t){rhs}, (uint32_t){rhs})", desc
        if jcc in ("jb", "jnae"):
            return f"((uint32_t){lhs} + (uint32_t){rhs} < (uint32_t){rhs})", desc
        if jcc in ("jae", "jnb"):
            return f"((uint32_t){lhs} + (uint32_t){rhs} >= (uint32_t){rhs})", desc
        if jcc in ("jl", "jnge"):
            return f"({slhs} < 0)", desc
        if jcc in ("jge", "jnl"):
            return f"({slhs} >= 0)", desc
        if jcc in ("jle", "jng"):
            return f"({slhs} <= 0)", desc
        if jcc in ("jg", "jnle"):
            return f"({slhs} > 0)", desc
        return None

    # ── add: a = a + b, flags from result ──
    # xadd too: its flags are the sum's, published into _fa by the lift (the
    # memory word is the destination, and re-reading it after an atomic add
    # asks another thread's question).
    if flag_setter in ("add", "xadd"):
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        if jcc in ("jb", "jnae", "jc"):
            return f"({lhs} < (uint32_t){rhs})", desc
        if jcc in ("jae", "jnb", "jnc"):
            return f"({lhs} >= (uint32_t){rhs})", desc
        if jcc in ("jl", "jnge"):
            return f"({slhs} < 0)", desc
        if jcc in ("jge", "jnl"):
            return f"({slhs} >= 0)", desc
        if jcc in ("jle", "jng"):
            return f"({slhs} <= 0)", desc
        if jcc in ("jg", "jnle"):
            return f"({slhs} > 0)", desc
        return None

    # ── adc/sbb: result-based (like add/sub but with carry) ──
    if flag_setter in ("adc", "sbb"):
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        return None

    # ── and/or/xor: result-based, CF=0, OF=0 ──
    if flag_setter in ("and", "or", "xor"):
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc in ("js", "jl"):
            return f"({slhs} < 0)", desc
        if jcc in ("jns", "jge"):
            return f"({slhs} >= 0)", desc
        if jcc == "jle":
            return f"({slhs} <= 0)", desc
        if jcc == "jg":
            return f"({slhs} > 0)", desc
        if jcc in ("jb", "jnae"):
            return "0", desc  # CF=0 after and/or/xor
        if jcc in ("jae", "jnb"):
            return "1", desc
        # jbe and ja are not carry-only: jbe is CF|ZF, ja is !CF && !ZF. CF is
        # 0 here, but ZF is whatever the result was, so these reduce to ZF and
        # !ZF -- not to constants. Folding them to 0 and 1 meant
        # "and eax, eax; jbe" never branched and "; ja" always did. The
        # CF_TRACKED path above already spells the same two conditions out in
        # full, as does the CMP_BE/CMP_A that `test` goes through.
        if jcc in ("jbe", "jna"):
            return f"({lhs} == 0)", desc
        if jcc in ("ja", "jnbe"):
            return f"({lhs} != 0)", desc
        return None

    # ── dec/inc: result-based, CF unchanged ──
    if flag_setter in ("dec", "inc"):
        lhs = "_fa"  # Result at the flag-setting instruction, before later MOVs.
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        if jcc in ("ja", "jnbe"):
            return f"(!_cf && {lhs} != 0)", desc
        if jcc in ("jbe", "jna"):
            return f"(_cf || {lhs} == 0)", desc
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return "(_fas < 0)", desc
        if jcc == "jns":
            return "(_fas >= 0)", desc
        if jcc in ("jl", "jle", "jg", "jge"):
            less = "((_fas < 0) != (_fb != 0))"
            return {"jl": less, "jle": f"({less} || _fa == 0)",
                    "jg": f"(!{less} && _fa != 0)", "jge": f"!{less}"}[jcc], desc
        if jcc in ("jo", "jno"):
            return ("(_fb != 0)" if jcc == "jo" else "(_fb == 0)"), desc
        if jcc in ("jp", "jpe", "jnp", "jpo"):
            return ("RECOMP_PARITY8(_fa)" if jcc in ("jp", "jpe") else "!RECOMP_PARITY8(_fa)"), desc
        return None

    # ── neg: flags from (0 - a_orig), result is -a ──
    if flag_setter == "neg":
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        # CF is "nonzero" and ZF "zero", so exactly one of them is set.
        if jcc in ("jbe", "jna"):
            return "1", desc
        if jcc in ("ja", "jnbe"):
            return "0", desc
        if jcc in ("jb", "jnae", "jc"):
            # CF=1 unless original was 0
            return f"({lhs} != 0)", desc
        if jcc in ("jae", "jnb", "jnc"):
            return f"({lhs} == 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        if jcc in ("jg", "jnle"):
            return f"({slhs} > 0)", desc
        if jcc in ("jge", "jnl"):
            return f"({slhs} >= 0)", desc
        if jcc in ("jl", "jnge"):
            return f"({slhs} < 0)", desc
        if jcc in ("jle", "jng"):
            return f"({slhs} <= 0)", desc
        return None

    # ── shift: result-based ──
    if flag_setter in ("shl", "shr", "sar"):
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        return None

    # ── shld/shrd: double-precision shift, result-based ──
    if flag_setter in ("shld", "shrd"):
        if jcc in ("je", "jz"):
            return f"({lhs} == 0)", desc
        if jcc in ("jne", "jnz"):
            return f"({lhs} != 0)", desc
        if jcc == "js":
            return f"({slhs} < 0)", desc
        if jcc == "jns":
            return f"({slhs} >= 0)", desc
        return None

    # ── rol/ror/rcl/rcr: rotation, only CF/OF affected ──
    if flag_setter in ("rol", "ror", "rcl", "rcr"):
        # rcl/rcr leave their carry-out in _cf (RC_ROT writes it back), and
        # _function_needs_cf declares _cf for any function containing them.
        # rol/ror write it too when the function declares _cf for a carry
        # reader after one (upstream #348).
        if flag_setter in ("rcl", "rcr", "rol", "ror"):
            if jcc in ("jb", "jnae", "jc"):
                return "_cf", desc
            if jcc in ("jae", "jnb", "jnc"):
                return "!_cf", desc
        # ZF/SF not modified by rotations - can't resolve most conditions
        return None

    # ── bsf/bsr: bit scan, ZF set if source is zero ──
    # ── bt/bts/btr/btc: bit test, sets CF ──
    if flag_setter in BT_FAMILY:
        # CF IS THE SNAPSHOT TAKEN AT THE INSTRUCTION, NEVER A SECOND READ.
        #
        # bts/btr/btc report the bit and then modify it, so a consumer that
        # read the bit again saw the value they wrote: always 1 after bts,
        # always 0 after btr, inverted after btc (the test-and-set idiom
        # answering "already taken" every time). Even plain bt's re-read is
        # wrong once anything writes the base or the offset in between:
        # `bt eax, 3; mov eax, ebx; jc` tested ebx's bit, and the setter is
        # inherited across blocks. The lift captures the bit into _cf (the bt
        # arm of _lift_misc) and _function_needs_cf declares _cf for any
        # bt-family function with a carry reader (after MisterAlex95/Xrecomp
        # adcda7d7, MIT; NOTICE).
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        return None

    # ── cmpxchg8b: ZF only, from the 64-bit compare the lift did ──
    # The lift leaves _fa = (old == edx:eax) and _fb = 1.
    if flag_setter == "cmpxchg8b":
        if jcc in ("je", "jz"):
            return "(_fa == _fb)", desc
        if jcc in ("jne", "jnz"):
            return "(_fa != _fb)", desc
        return None

    # ── repe cmpsb / repne scasb: string comparison ──
    #
    # ZF lives in _flags. CF lives in _cf, which _rep_compare writes whenever
    # the function declares it -- and _function_needs_cf declares it for
    # exactly these carry conditions after a rep compare.
    if "cmps" in flag_setter or "scas" in flag_setter:
        if jcc in ("je", "jz"):
            return "(_flags != 0)", desc
        if jcc in ("jne", "jnz"):
            return "(_flags == 0)", desc
        if jcc in ("jb", "jnae", "jc"):
            return "_cf", desc
        if jcc in ("jae", "jnb", "jnc"):
            return "!_cf", desc
        if jcc in ("jbe", "jna"):
            return "(_cf || _flags != 0)", desc
        if jcc in ("ja", "jnbe"):
            return "(!_cf && _flags == 0)", desc
        return None

    return None


def _make_setcc_value(setcc_mnemonic, flag_setter, flag_ops):
    """Generate the condition expression for a SETcc instruction."""
    cc = setcc_mnemonic[3:]
    jcc = "j" + cc
    result = _make_condition(jcc, flag_setter, flag_ops)
    if result:
        return result[0]
    return None


def _make_cmovcc_cond(cmov_mnemonic, flag_setter, flag_ops):
    """Generate the condition expression for a CMOVcc instruction."""
    cc = cmov_mnemonic[4:]
    jcc = "j" + cc
    result = _make_condition(jcc, flag_setter, flag_ops)
    if result:
        return result[0]
    return None


# ── Pattern matching for flag-setter + jcc ────────────────────

def _emit_cond_goto(cond_expr, jcc, desc, target, lifter):
    """Emit a conditional goto or call for a jump target."""
    if target is None:
        return f"if ({cond_expr}) {{ /* {jcc}: {desc} - indirect */ }}"
    if lifter and lifter._is_external_target(target):
        # Conditional tail call: same frame bridge as the unconditional tail
        # jmp in _lift_jmp, applied only on the taken path.
        if target in lifter.manual_functions:
            return (f"if ({cond_expr}) {{ g_seh_ebp = ebp; "
                    f"RECOMP_ITAIL(0x{target:08X}u); return; }}"
                    f" /* {jcc}: {desc}, manual tail */")
        name = lifter._call_target_name(target)
        return (f"if ({cond_expr}) {{ {lifter._tail_pub() if lifter else 'g_seh_ebp = ebp; '}{name}(); return; }}"
                f" /* {jcc}: {desc} */")
    return f"if ({cond_expr}) goto loc_{target:08X}; /* {jcc}: {desc} */"


def try_match_cmp_jcc(insns, idx, lifter=None):
    """
    Try to match a cmp/test + jcc pattern starting at insns[idx].
    Returns (c_statement, num_consumed) or None.
    """
    if idx + 1 >= len(insns):
        return None

    first = insns[idx]
    second = insns[idx + 1]

    if first.mnemonic not in ("cmp", "test") or not second.is_cond_jump:
        return None

    if len(first.operands) < 2:
        return None

    # Same normalised form the snapshot and the recorded state use.
    result = _make_condition(second.mnemonic,
                             *normalise_zero_test(first.mnemonic, first.operands))
    if not result:
        return None

    cond_expr, desc = result
    target = second.jump_target
    stmt = _emit_cond_goto(cond_expr, second.mnemonic, desc, target, lifter)
    return (stmt, 2)


# ── Single instruction lifting ───────────────────────────────

# MSVC's __SEH_prolog establishes the caller's frame pointer, so the lifter has
# to know which function it is. The address is per-title, and hardcoding it
# meant every other game silently got no frame set up after the call: ebp kept
# whatever stale value it had, and the first ebp-relative local access read
# through it. In Halo that surfaced as a read of 0xFFFFFFFC (ebp=0, [ebp-4]).
#
# Both helpers are compiler boilerplate with distinctive bodies, so detect them
# rather than asking every project to look them up by hand.
#
#   __SEH_prolog   mov eax, fs:[0]        64 A1 00 00 00 00
#                  lea ebp, [esp+N]       8D 6C 24 N
#   __SEH_epilog   mov fs:[0], ecx        64 89 0D 00 00 00 00
#                  leave; push ecx; ret   C9 51 C3
#
# The frame offset N in that final lea is not fixed: it counts the slots the
# variant pushed before it. The four-push form most titles link against lands
# on 0x10; the three-push form (push -1; push scopetable; push old fs:[0])
# lands on 0x0C. Requiring 0x10 made the 0x0C form undetectable, and a title
# built against it got prolog=None -- which is indistinguishable here from a
# CRT that has no __SEH_prolog at all, so nothing reported it. Every SEH
# function then kept its caller's stale ebp: the first ebp-relative store
# landed in the caller's frame, and `mov esp, ebp` in the epilogue cut the
# stack back to the caller's. In DDS9 that corrupted esi across the very first
# static initialiser, and _initterm walked the rest of its table out of the
# guest stack, calling whatever return addresses it found there.
_SEH_PROLOG_MARKERS = (b"\x64\xa1\x00\x00\x00\x00",)
_SEH_PROLOG_LEA_ALTS = (b"\x8d\x6c\x24\x10", b"\x8d\x6c\x24\x0c")
_SEH_EPILOG_MARKERS = (b"\x64\x89\x0d\x00\x00\x00\x00", b"\xc9\x51\xc3")

# Both are tiny; a large match is something else that happens to touch fs:[0].
_SEH_PROLOG_MAX_SIZE = 128
_SEH_EPILOG_MAX_SIZE = 64


# A guard bigger than this is not a switch bound worth trusting; the reader
# falls back to its own cap.
_SWITCH_GUARD_MAX = 4096


def switch_guard_counts(instructions):
    """Entry count proven by the bounds check in front of each indexed jmp.

    MSVC guards a dense switch with

        cmp  reg, imm
        ja   default            ; unsigned: reg is 0..imm below here
        jmp  [reg*4 + table]

    so the table has exactly imm+1 entries (imm with jae). Without this the
    readers took entries until one stopped looking like an arm, up to 256,
    and a table followed by more in-function addresses (the next switch's
    table, a pointer array) gained arms that are not part of it. Only the
    straight-line shape counts: the compare, the branch and the jmp back to
    back, on the jmp's own index register, so nothing between can change it.
    Returns {jmp address: entry count}; a jmp without that guard is absent
    and keeps the old cap.
    """
    counts = {}
    for i in range(2, len(instructions)):
        jmp = instructions[i]
        if (jmp.mnemonic != "jmp" or jmp.jump_target is not None
                or not jmp.operands or jmp.operands[0].type != "mem"):
            continue
        op = jmp.operands[0]
        if (not op.mem_index or op.mem_base or op.mem_scale != 4
                or op.mem_seg):
            continue
        jcc, cmp = instructions[i - 1], instructions[i - 2]
        if (jcc.end_address != jmp.address
                or cmp.end_address != jcc.address
                or jcc.mnemonic not in ("ja", "jae", "jnbe", "jnb")
                or cmp.mnemonic != "cmp" or len(cmp.operands) != 2
                or cmp.operands[0].type != "reg"
                or cmp.operands[0].reg != op.mem_index
                or cmp.operands[1].type != "imm"):
            continue
        bound = cmp.operands[1].imm & 0xFFFFFFFF
        count = bound + 1 if jcc.mnemonic in ("ja", "jnbe") else bound
        if 0 < count <= _SWITCH_GUARD_MAX:
            counts[jmp.address] = count
    return counts


def _as_addr_set(value):
    """None / one address / an iterable of them -> a set of addresses."""
    if value is None:
        return set()
    if isinstance(value, int):
        return {value}
    return {a for a in value if a is not None}


def detect_seh_helpers(func_db, xbe_data, verbose=False):
    """Locate __SEH_prolog / __SEH_epilog in the target binary.

    Returns (prologs, epilog_addr). `prologs` is a tuple, empty if none were
    found, which is normal for a title whose CRT does not use them.

    A tuple and not a single address, because a title can link more than one
    __SEH_prolog. Shin Megami Tensei: Nine carries two: 0x0023B2C8 in the
    four-push form, and 0x00237DA4 in the three-push form. Returning only the
    first match meant every function calling the other one silently lost its
    frame read-back -- and which one won depended on nothing more meaningful
    than which had the lower address.
    """
    from .config import va_to_file_offset

    prologs = []
    epilog = None

    def _size_of(info):
        # "end" is a hex string in functions.json but BatchTranslator rewrites
        # it to an int in place, so accept either.
        try:
            size = int(info.get("size") or 0)
        except (TypeError, ValueError):
            size = 0
        if size:
            return size
        end = info.get("end")
        if isinstance(end, str):
            try:
                end = int(end, 16)
            except ValueError:
                return 0
        return (end - addr) if isinstance(end, int) else 0

    for addr in sorted(func_db):
        info = func_db[addr]
        size = _size_of(info)
        if size <= 0 or size > _SEH_PROLOG_MAX_SIZE:
            continue

        offset = va_to_file_offset(addr)
        if offset is None or xbe_data is None or offset + size > len(xbe_data):
            continue
        body = xbe_data[offset:offset + size]

        if (size <= _SEH_PROLOG_MAX_SIZE
                and all(m in body for m in _SEH_PROLOG_MARKERS)
                and any(m in body for m in _SEH_PROLOG_LEA_ALTS)):
            prologs.append(addr)
        elif (epilog is None and size <= _SEH_EPILOG_MAX_SIZE
                and all(m in body for m in _SEH_EPILOG_MARKERS)):
            epilog = addr

    # No early exit once one of each is in hand: the whole point is to find
    # every prolog, and a second one can sit anywhere in the address space.

    if verbose:
        import sys
        fmt = lambda a: f"0x{a:08X}" if a else "not found"
        names = ", ".join(fmt(a) for a in prologs) if prologs else "not found"
        print(f"  SEH helpers: __SEH_prolog {names}, "
              f"__SEH_epilog {fmt(epilog)}", file=sys.stderr)

    return tuple(prologs), epilog


# MSVC's setjmp/longjmp pair, found by the "VC20" cookie the CRT stamps into
# every jmp_buf. setjmp stores it, longjmp compares against it, so the two are
# told apart by the opcode carrying the constant rather than by the constant
# itself -- which appears in both.
#
#   setjmp    mov dword ptr [edx+20h], 56433230h    C7 42 20 30 32 43 56
#   longjmp   cmp eax, 56433230h                    3D 30 32 43 56
#
# Both markers are unique across a whole title's image, so a hit is the
# function and no size bound is needed.
_SETJMP_MARKER  = bytes.fromhex("c7422030324356")
_LONGJMP_MARKER = bytes.fromhex("3d30324356")


def detect_setjmp_helpers(func_db, xbe_data, verbose=False):
    """Locate the CRT's setjmp and longjmp in the target binary.

    Returns (setjmp_addr, longjmp_addr); either may be None. A title whose CRT
    has neither is normal -- nothing in it uses non-local jumps.
    """
    from .config import va_to_file_offset

    if not xbe_data:
        return None, None

    found = {}
    for marker, key in ((_SETJMP_MARKER, "setjmp"),
                        (_LONGJMP_MARKER, "longjmp")):
        for addr in sorted(func_db):
            info = func_db[addr]
            end = info.get("end")
            if isinstance(end, str):
                try:
                    end = int(end, 16)
                except ValueError:
                    continue
            size = (end - addr) if isinstance(end, int) else 0
            if size <= 0 or size > 512:
                continue
            offset = va_to_file_offset(addr)
            if offset is None or offset + size > len(xbe_data):
                continue
            if marker in xbe_data[offset:offset + size]:
                found[key] = addr
                break

    if verbose:
        import sys
        fmt = lambda a: f"0x{a:08X}" if a else "not found"
        print(f"  CRT non-local jumps: setjmp {fmt(found.get('setjmp'))}, "
              f"longjmp {fmt(found.get('longjmp'))}", file=sys.stderr)

    return found.get("setjmp"), found.get("longjmp")


def ret_cleanup(instructions):
    """N of the function's `ret N` when every near ret in it agrees, else
    None: 0 for a plain ret; None with no ret, rets that pop different
    amounts, or a far return (Lifter._itail)."""
    seen = set()
    for insn in instructions:
        if not insn.is_ret:
            continue
        if insn.mnemonic == "retf":
            return None
        ops = insn.operands
        seen.add(ops[0].imm & 0xFFFF if ops and ops[0].type == "imm" else 0)
    return seen.pop() if len(seen) == 1 else None


def normalise_zero_test(mnemonic, ops):
    """`test X, X` is `cmp X, 0`, and saying so keeps a branch alive.

    The two leave every flag identical: both compute X, so ZF, SF and PF come
    out the same, and both clear CF and OF. What differs is only how the
    snapshot reconstructs them -- a cmp answers `je` with `_fa == _fb`, a test
    with `(_fa & _fb) == 0` -- and that difference is enough to stop two
    predecessors merging at a join. `_merge_flag_states` requires one
    operation across all of them, so a block reached by `cmp [x], 0` on one
    edge and `test eax, eax` on the other inherits no state at all, and its
    jcc compiles as the `_flags` fallback, which nothing ever assigns: the
    branch is never taken.

    Normalising here is what makes that merge legal rather than forcing one
    through. After it the two predecessors really are the same operation on
    the same width, which is what the merge was asking for.

    The same holds for every `test a, b`, not only the same-register form:
    it is `cmp (a & b), 0`. Both leave ZF, SF and PF from the AND and clear
    CF and OF, so every condition reads the same answer from either. BLiNX
    2's stage 1 talk zone joins `cmp eax, 0` with `test esi, 0x100` in front
    of one je; refused, the je never fired and a wait-for-A state advanced
    every frame, freezing the player once every four. The AND is carried as
    an `expr` operand at the test's width, so the snapshot holds it in _fa
    with _fb = 0 and the comment still names the test.
    """
    if mnemonic != "test" or len(ops) != 2:
        return mnemonic, ops
    if (ops[0].type == "reg" and ops[1].type == "reg"
            and ops[0].reg and ops[0].reg == ops[1].reg):
        return "cmp", [ops[0], Operand(type="imm", imm=0,
                                       mem_size=ops[0].mem_size)]
    width = _operand_width(ops[0]) or _operand_width(ops[1]) or 4
    a, b = _fmt_operand_read(ops[0]), _fmt_operand_read(ops[1])
    return "cmp", [Operand(type="expr", expr=f"({a}) & ({b})",
                           expr_src=f"test {a}, {b}", mem_size=width),
                   Operand(type="imm", imm=0, mem_size=width)]


class Lifter:
    """Translates x86 instructions to C statements."""

    def __init__(self, func_db=None, label_db=None, abi_db=None, xbe_data=None,
                 seh_prolog=None, seh_epilog=None,
                 setjmp_fn=None, longjmp_fn=None, manual_functions=None,
                 wrapped_functions=None):
        """
        func_db: dict of func_addr → func_info (for naming call targets)
        label_db: dict of addr → name (for kernel imports, etc.)
        abi_db: dict of addr → ABI info (for calling conventions)
        xbe_data: raw XBE file bytes (for reading jump tables)
        seh_prolog/seh_epilog: override the detected __SEH_prolog/__SEH_epilog
        manual_functions: addresses replaced through recomp_lookup_manual
        wrapped_functions: addresses the project wraps: it defines sub_X and
            calls the generated body, emitted as sub_X_gen. Calls name sub_X.
        """
        self.func_db = func_db or {}
        self.label_db = label_db or {}
        self.abi_db = abi_db or {}
        self.xbe_data = xbe_data
        self.manual_functions = set(manual_functions or ())
        # --fp-locals (translator.py FP_LOCALS_DECL): the x87 state lives in
        # the function's locals, so a helper that reads or writes the globals
        # (fnsave, fxsave, fninit...) gets them written back before and
        # reloaded after (_fp_state_helper).
        self.fp_locals = False
        self.wrapped_functions = set(wrapped_functions or ())
        self._fp_top = 0  # FPU stack top index
        self.func_start = 0  # Set per-function by translator
        self.func_end = 0
        self.needs_cf = False  # Set per-function by translator (has adc/sbb)
        self.publishes_ebp = False  # Set per-function: has a real frame
        # Set per function by the translator (ret_cleanup): what an indirect
        # tail jmp whose target cannot run pops besides the return address.
        self.ret_cleanup = None
        self.trace_exit_name = None  # Set per-function when traced
        self.force_return_value = None   # Set per-function by --force-return
        # Every direct call target we emit a name for, as {addr: name}. The
        # batch translator diffs this against the functions it actually defined
        # so it can stub out the remainder (see translate_batch_split).
        self.referenced_calls = {}
        # Mnemonics that fell through to the TODO comment, as
        # {mnemonic: [addr, ...]}. An unimplemented instruction becomes a
        # comment, which is a silent no-op in the generated C: Wreckless spent
        # a whole bring-up dying inside RtlAllocateHeap because `bsf eax, ecx`
        # was a comment, so the heap's free-list bitmap scan returned its own
        # input and the allocator handed out the address of an empty list head.
        # The translator reports this at the end of a run, so the next one
        # costs a line of output instead of an afternoon.
        self.unimplemented = {}
        # --patches: a patches.PatchReport, or None (nothing is patched).
        self.patches = None
        # --mem-order: a mem_order.MemOrderReport, or None (every store is
        # the plain volatile one).
        self.mem_order = None

        # Detect if either is missing, so overriding one does not silently
        # leave the other unset -- that is the bug this whole path fixes.
        if (seh_prolog is None or seh_epilog is None) and self.func_db:
            found_prologs, found_epilog = detect_seh_helpers(self.func_db, xbe_data)
            seh_prolog = seh_prolog if seh_prolog is not None else found_prologs
            seh_epilog = seh_epilog if seh_epilog is not None else found_epilog
        # seh_prolog arrives as None, one address (the --seh-prolog override)
        # or a tuple of them (detection). Normalise, and keep the scalar
        # attribute pointing at the first so existing callers and the
        # command-line override keep working.
        self.SEH_PROLOGS = frozenset(_as_addr_set(seh_prolog))
        self.SEH_PROLOG = min(self.SEH_PROLOGS) if self.SEH_PROLOGS else None
        self.SEH_EPILOG = seh_epilog
        # Every address whose call means "the frame pointer changed underneath
        # this function": all the prologs, plus the epilog.
        self.SEH_HELPERS = self.SEH_PROLOGS | (
            {seh_epilog} if seh_epilog is not None else set())
        self.SETJMP_FN = setjmp_fn
        self.LONGJMP_FN = longjmp_fn
        self.jump_table_targets = {}
        # jmp address -> table entry count proven by its bounds check, set
        # per function by the translator (switch_guard_counts).
        self.switch_guards = {}
        # call-site VA -> targets the title was measured reaching from it
        # (tools/recomp/output/icall_sites.json). A site whose whole recorded
        # set is small and translated is guarded with direct calls; the
        # generic dispatch stays as the fallback, so an unseen target is
        # slow, never wrong. See _lift_call.
        self.icall_site_targets = {}
        # Calls whose next guest instruction is `add esp, imm`: the caller
        # cleans the arguments (cdecl), so a failed lookup must not clean
        # them too. Set per function by the translator; the call line is
        # marked and _fixup_icall_esp_save captures esp below the arguments.
        self.caller_cleanup_sites = set()
        # C++ exception handling (cxx_eh.py): the `mov fs:[0], esp` (or the
        # __EH_prolog call) of each try-block registration in the current
        # function -> its catch continuations, and the `jmp eax` sites of the
        # CRT's _JumpToContinuation. Set per function by the translator.
        self.eh_anchor_sites = {}
        self.eh_continue_sites = set()
        # __try/__except (seh3.py): where an anchor's record is, when it is
        # not the C++ default (site -> C expression); which anchors are EH3
        # ones (recomp_seh_anchor, with their resume targets); and
        # _except_handler3's jump into an __except block (site -> target
        # operand). Set per function by the translator.
        self.eh_anchor_records = {}
        self.seh_anchor_sites = set()
        self.seh_resume_sites = {}
        # Addresses loaded as immediates into a register inside the current
        # function, used to resolve `jmp <reg>`. See _lift_jmp.
        self.imm_code_refs = set()
        # Set per function by the translator (upstream fdebc22b): the call,
        # ret and jump addresses where the flags must be in g_eflags, and the
        # calls whose returned flags are read (_flag_boundaries).
        self.flag_publish_sites = frozenset()
        self.flag_live_returns = frozenset()

    def _call_target_name(self, addr):
        """Get the name for a call target address.

        func_db wins over label_db. The function definition is emitted from
        func_db, so consulting labels first meant a renamed function was
        *defined* as cseries__sub_0008DB80 but *called* as sub_0008DB80 -- the
        disassembler's generic auto-label -- and the link failed on every
        function any naming pass had touched. Labels still cover call targets
        that are not known function starts.
        """
        if addr in self.wrapped_functions:
            # The body is renamed sub_X_gen; every call, direct or guarded,
            # must reach the project's wrapper, or the wrap only ever sees
            # calls through a function pointer.
            name = f"sub_{addr:08X}"
        elif addr in self.func_db:
            name = self.func_db[addr].get("name", f"sub_{addr:08X}")
        elif addr in self.label_db:
            name = self.label_db[addr]
        else:
            name = f"sub_{addr:08X}"
        name = _func_ident(addr, name)
        self.referenced_calls[addr] = name
        return name

    def lift_instruction(self, insn):
        """
        Translate a single x86 instruction to one or more C statements.
        Returns a list of C statement strings.
        """
        m = insn.mnemonic
        ops = insn.operands
        nops = len(ops)

        # A --mem-order release store that is not a mov to memory is an
        # error, not a silent miss (_lift_mov applies the listed ones).
        if (self.mem_order is not None
                and not (m == "mov" and ops and ops[0].type == "mem")):
            self.mem_order.release_store(insn, ops)

        # ── C++ exception handling (cxx_eh.py) ──
        # A try-block registration is live from here: arm the native anchor
        # a catch continuation longjmps back to, and branch to the
        # continuation. The landing has the `if (_sjv) { ` shape of the
        # setjmp landing, so --reg-locals reloads the registers there.
        if (self.eh_anchor_sites and m in ("mov", "call")
                and insn.address in self.eh_anchor_sites):
            if m == "mov":
                lines, record = self._lift_mov(insn, ops), "esp"
            else:   # __EH_prolog linked the record and set ebp above it
                lines = self._lift_call(insn, ops)
                record = f"ebp - 0x{-EH_PROLOG_RECORD:X}u"
            record = self.eh_anchor_records.get(insn.address, record)
            conts = sorted(self.eh_anchor_sites[insn.address])
            if insn.address in self.seh_anchor_sites:
                # __try/__except (seh3.py): the anchor knows its __except
                # blocks, so a resume never lands on a stale one.
                targets = ", ".join(f"0x{c:08X}u" for c in conts)
                lines.append(f"{{ static const uint32_t _seh_t[] = {{ {targets}, 0 }};"
                             f" int _sjv = setjmp(*recomp_seh_anchor({record}, _seh_t));"
                             " if (_sjv) { ebp = g_ebp; /* __except block */")
            else:
                lines.append(f"{{ int _sjv = setjmp(*recomp_eh_anchor({record}));"
                             " if (_sjv) { ebp = g_ebp; /* C++ catch continuation */")
            for cont in conts:
                if self.func_start <= cont < self.func_end:
                    lines.append(f"    if (g_eh_target == 0x{cont:08X}u)"
                                 f" goto loc_{cont:08X};")
                else:            # a separate piece: resume as a tail jump
                    lines.append(f"    if (g_eh_target == 0x{cont:08X}u) {{"
                                 f" g_ebp = ebp; g_seh_ebp = ebp;"
                                 f" {self._call_target_name(cont)}(); return; }}")
            lines.append("    recomp_eh_lost(g_eh_target); return; } }")
            return lines
        # _JumpToContinuation's `jmp eax`, after esp and ebp were reloaded for
        # the frame in ebx: longjmp there. Falls through to the plain indirect
        # jump only when that frame armed no anchor.
        if (self.eh_continue_sites and m == "jmp"
                and insn.address in self.eh_continue_sites):
            return (["g_ebp = ebp; recomp_eh_continue(eax, ebx);"
                     " /* C++ catch continuation */"]
                    + self._lift_jmp(insn, ops))
        # _except_handler3 entering an __except block (seh3.py): ebp is the
        # frame's, the record at ebp-10h. Longjmp to that frame's anchor;
        # falls through to the plain call only when the frame armed none.
        if (self.seh_resume_sites and m == "call"
                and insn.address in self.seh_resume_sites):
            target = _fmt_operand_read(self.seh_resume_sites[insn.address])
            return ([f"g_ebp = ebp; recomp_eh_continue({target}, ebp - 0x10u);"
                     " /* __except block */"]
                    + self._lift_call(insn, ops))

        # ── NOP ──
        if m == "nop" or (m == "lea" and nops == 2 and
                          ops[0].type == "reg" and ops[1].type == "mem" and
                          ops[1].mem_base == ops[0].reg and
                          not ops[1].mem_index and ops[1].mem_disp == 0):
            return [f"/* nop */"]

        # ── Data movement ──
        if m == "mov":
            return self._lift_mov(insn, ops)
        if m == "movzx":
            return self._lift_movzx(insn, ops)
        if m == "movsx":
            return self._lift_movsx(insn, ops)
        if m == "lea":
            return self._lift_lea(insn, ops)
        if m == "xchg":
            return self._lift_xchg(insn, ops)

        # ── Stack ──
        if m == "push":
            return self._lift_push(insn, ops)
        if m == "pop":
            return self._lift_pop(insn, ops)

        # ── Locked read-modify-write on memory: atomic ──
        if _is_locked(insn) and ops and ops[0].type == "mem":
            if m in _LOCKED_RMW:
                return self._lift_locked_rmw(insn, ops, m)

        # ── Arithmetic ──
        if m in ("add", "sub", "and", "or", "xor"):
            return self._lift_alu_binop(insn, ops, m)
        if m in ("inc", "dec"):
            return self._lift_inc_dec(insn, ops, m)
        if m == "neg":
            return self._lift_neg(insn, ops)
        if m == "not":
            return self._lift_not(insn, ops)
        if m == "imul":
            return self._lift_imul(insn, ops)
        if m in ("mul", "div", "idiv"):
            return self._lift_muldiv(insn, ops, m)
        if m == "sbb":
            return self._lift_sbb(insn, ops)
        if m == "adc":
            return self._lift_adc(insn, ops)
        if m in ("shl", "sal"):
            return self._lift_shift(insn, ops, "<<")
        if m == "shr":
            return self._lift_shift(insn, ops, ">>")
        if m == "sar":
            return self._lift_sar(insn, ops)
        if m in ("rol", "ror"):
            return self._lift_rotate(insn, ops, m)
        if m in ("rcl", "rcr"):
            return self._lift_rotate_carry(insn, ops, m)

        # ── Comparison / test (standalone, not part of cmp+jcc pattern) ──
        if m == "cmp":
            return self._lift_cmp(insn, ops)
        if m == "test":
            return self._lift_test(insn, ops)

        # ── Control flow ──
        if m == "call":
            return self._lift_call(insn, ops)
        if m in ("ret", "retn", "retf"):
            return self._lift_ret(insn, ops)
        if m == "jmp":
            return self._lift_jmp(insn, ops)
        if insn.is_cond_jump:
            return self._lift_jcc(insn)

        # ── String operations ──
        if m.startswith("rep ") or m.startswith("repe ") or m.startswith("repne "):
            return self._lift_rep_string(insn, m)
        # "movsd" is TWO instructions. The string MOVSD copies a dword from
        # [esi] to es:[edi]; the SSE2 MOVSD moves a scalar double in or out of
        # an xmm register. They share a mnemonic and nothing else, and this
        # branch runs ahead of the SSE one below, so an SSE movsd was lifted
        # as a string copy -- walking esi and edi and touching neither operand
        # the instruction actually names. Told apart by the only thing that
        # differs.
        if m in ("movsb", "movsd", "movsw", "stosb", "stosd", "stosw",
                 "lodsb", "lodsd", "lodsw") and not _has_xmm_operand(ops):
            return self._lift_string_op(insn, m)
        # A single cmps/scas is the rep form run once, with ecx left alone.
        # These were RECOMP_UNIMPL: no compare, no advance, stale flags --
        # and MSVC unrolls short memcmps into exactly `cmpsd; jne` chains.
        if m in _BARE_STRING_COMPARES and not _has_xmm_operand(ops):
            return (["{ uint32_t _rc = ecx; ecx = 1;"]
                    + self._lift_rep_string(insn, "repe " + m)
                    + ["ecx = _rc; }"])
        if m == "wait":
            return ["/* wait - FPU sync */"]
        if m == "pause":
            return ["(void)0; /* pause: spin-wait hint */"]

        # ── pushad/popad (upstream 1ba591e8, vyanhursky; MIT) ──
        # pushad stores the pre-push esp in the fifth slot; popad skips that
        # slot rather than loading esp from it. Neither changes flags. Both
        # were RECOMP_UNIMPL: a silent no-op, so a popad left esp 32 bytes
        # low and every register as the body had left it.
        if m in ("pushal", "pushad"):
            return ["{ uint32_t _pa_esp = esp; PUSH32(esp, eax); PUSH32(esp, ecx);"
                    " PUSH32(esp, edx); PUSH32(esp, ebx); PUSH32(esp, _pa_esp);"
                    " PUSH32(esp, ebp); PUSH32(esp, esi); PUSH32(esp, edi); } /* pushal */"]
        if m in ("popal", "popad"):
            return ["POP32(esp, edi); POP32(esp, esi); POP32(esp, ebp); esp += 4;"
                    " POP32(esp, ebx); POP32(esp, edx); POP32(esp, ecx); POP32(esp, eax);"
                    " /* popal */"]
        if m == "pushaw":
            return ["{ uint32_t _pa_esp = esp; esp -= 2; MEM16(esp) = LO16(eax);"
                    " esp -= 2; MEM16(esp) = LO16(ecx); esp -= 2; MEM16(esp) = LO16(edx);"
                    " esp -= 2; MEM16(esp) = LO16(ebx); esp -= 2; MEM16(esp) = LO16(_pa_esp);"
                    " esp -= 2; MEM16(esp) = LO16(ebp); esp -= 2; MEM16(esp) = LO16(esi);"
                    " esp -= 2; MEM16(esp) = LO16(edi); } /* pushaw */"]
        if m == "popaw":
            return ["SET_LO16(edi, MEM16(esp)); esp += 2; SET_LO16(esi, MEM16(esp)); esp += 2;"
                    " SET_LO16(ebp, MEM16(esp)); esp += 2; esp += 2;"
                    " SET_LO16(ebx, MEM16(esp)); esp += 2; SET_LO16(edx, MEM16(esp)); esp += 2;"
                    " SET_LO16(ecx, MEM16(esp)); esp += 2; SET_LO16(eax, MEM16(esp)); esp += 2;"
                    " /* popaw */"]

        # ── Misc ──
        if m in ("aam", "aad"):
            # Intel SDM AAM/AAD with base imm8 (10 for the plain encodings):
            # AAM: AH = AL / base, AL = AL % base; AAD: AL = (AL + AH * base)
            # & 0xFF, AH = 0. SF, ZF and PF follow AL; OF, AF and CF are
            # undefined and written as 0 (QEMU's choice too). Neither reads an
            # incoming flag, so unlike DAA/DAS/AAA/AAS (which read AF, which
            # the flag tracking does not model) they lift exactly. The flags
            # go straight into g_eflags and the instruction counts as a
            # popfd-style setter (see lift_basic_block).
            base = ops[0].imm & 0xFF if ops and ops[0].type == "imm" else 10
            if m == "aam" and base == 0:
                return self._unimplemented(insn, m, " (base 0 raises #DE)")
            if m == "aam":
                calc = (f"_al = eax & 0xFFu; eax = (eax & 0xFFFF0000u)"
                        f" | ((_al / {base}u) << 8) | (_al % {base}u);")
            else:
                calc = (f"_al = ((eax & 0xFFu) + ((eax >> 8) & 0xFFu) * {base}u)"
                        f" & 0xFFu; eax = (eax & 0xFFFF0000u) | _al;")
            out = [f"{{ uint32_t _al; {calc} _al = eax & 0xFFu;"
                   " g_eflags = (g_eflags & ~0x8D5u) | (_al ? 0u : 0x40u)"
                   " | (_al & 0x80u) | (RECOMP_PARITY8(_al) ? 0x4u : 0u); }"
                   f" /* {m} {insn.op_str} */"]
            if self.needs_cf:
                out.append(f"_cf = 0; /* {m}: CF undefined, 0 */")
            return out
        if m == "cdq":
            return ["edx = ((int32_t)eax < 0) ? 0xFFFFFFFF : 0; /* cdq */"]
        if m == "cwd":
            # dx:ax = ax sign-extended; edx's top half is untouched. It had no
            # lift, so it was RECOMP_UNIMPL: a silent no-op (upstream #348).
            return ["SET_LO16(edx, (LO16(eax) & 0x8000u) ? 0xFFFFu : 0u); /* cwd */"]
        if m == "cwde":
            return ["eax = SX16(eax); /* cwde */"]
        if m == "cbw":
            return ["SET_LO16(eax, SX8(eax)); /* cbw */"]
        if m == "bswap" and nops >= 1 and ops[0].type == "reg":
            r = _fmt_reg(ops[0].reg)
            return [f"{r} = BSWAP32({r}); /* bswap */"]
        # ── Bit test and modify ──
        # 386 instructions, so real Xbox code has them. The CRT's float-to-int
        # helper uses `btr` to clear a rounding-control bit of the x87 control
        # word, which is exactly the _control87 shape. Unhandled, they lifted to
        # a comment and the bit was silently left alone.
        if m in ("bt", "btr", "bts", "btc") and nops >= 2:
            dst, bit = ops[0], ops[1]

            # A memory bit base with a *register* offset is a bit string, not a
            # dword: the operand addresses the byte holding bit 0, and the
            # offset then runs over the whole string, so the hardware reads the
            # dword at base + (offset/32)*4 and takes bit offset%32. Masking the
            # offset to 31 instead -- which is right only for a register bit
            # base, where the offset really is taken modulo the operand size --
            # folds the entire string onto its first dword.
            #
            # MSVC builds strpbrk, strspn and strcspn out of exactly this: eight
            # zero dwords pushed as a 256-bit character map, "bts [esp], eax"
            # per character of the set, "bt [esp], eax" per character of the
            # string. Folded onto one dword the map aliases mod 32, so '?'
            # (0x3F) sets the same bit '_' (0x5F) tests. Half-Life 2 stats every
            # file for wildcards before opening it, and its archives are
            # zip0_xbox.xzp and zip0_xbox_english.xzp -- every path with an
            # underscore came back "contains a wildcard" and the engine loaded
            # no content at all.
            #
            # An immediate offset is genuinely limited to 0..31 within the
            # addressed dword, so it keeps the simple form.
            if dst.type == "mem" and bit.type != "imm":
                base = _fmt_mem(dst)
                off = _fmt_operand_read(bit)
                # The offset is signed at its own width: a 16-bit one reaches
                # 4 KiB below the base as well as above.
                cast = ("(int32_t)(int16_t)" if _operand_width(bit) == 2
                        else "(int32_t)")
                word = f"MEM32(({base}) + (({cast}({off}) >> 5) * 4))"
                index = f"(({off}) & 31)"
                out = []
                if self.needs_cf:
                    out.append(f"_cf = (int)(({word} >> {index}) & 1u);"
                               f" /* {m}: CF = bit */")
                update = {"btr": f"{word} & ~(1u << {index})",
                          "bts": f"{word} | (1u << {index})",
                          "btc": f"{word} ^ (1u << {index})"}.get(m)
                if update:
                    out.append(f"{word} = ({update}); /* {m} */")
                elif not out:
                    out.append(f"/* bt {insn.op_str}: no CF consumer */")
                return out

            # The offset is taken modulo the operand size: 16 for the 66h
            # forms, and an immediate's high bits are ignored (SDM BT). Masked
            # to 31 always, `bts si, di` set bit 16+ of esi and `bts ebx, 33`
            # shifted by 33 (difftest).
            mask = (_operand_width(dst) or 4) * 8 - 1
            index = (f"({_fmt_imm(bit.imm & mask)})" if bit.type == "imm"
                     else f"({_fmt_operand_read(bit)} & {mask})")
            value = _fmt_operand_read(dst)
            out = []
            if self.needs_cf:
                out.append(f"_cf = (int)(({value} >> {index}) & 1u);"
                           f" /* {m}: CF = bit */")
            update = {"btr": f"{value} & ~(1u << {index})",
                      "bts": f"{value} | (1u << {index})",
                      "btc": f"{value} ^ (1u << {index})"}.get(m)
            if update:
                out.append(_fmt_operand_write(dst, f"({update})")
                           + f" /* {m} */")
            elif not out:
                out.append(f"/* bt {insn.op_str}: no CF consumer */")
            return out

        # INT 2D is the Xbox kernel debug trap: eax picks the service, ecx
        # carries its argument, and service 1 prints the ANSI_STRING ecx points
        # at. It is always followed by an int3 that the kernel skips over.
        #
        # Emitting nothing for that int3 is not laziness about breakpoints: a
        # __debugbreak() there terminates the process with STATUS_BREAKPOINT,
        # which is exit code 3 and no message at all. Wreckless hit it the
        # first time it tried to print a debug line, after a full boot.
        if m == "int" and ops and ops[0].type == "imm" and ops[0].imm == 0x2D:
            return ["recomp_debug_service(eax, ecx); /* int 0x2d */"]
        if m == "int3":
            return ["/* int3: debug-trap slide byte, stepped over */"]
        if m in ("leave",):
            return ["esp = ebp;", "POP32(esp, ebp); /* leave */"]
        if m == "enter":
            # Intel SDM, ENTER (32-bit operand and stack size): push ebp,
            # remember the new frame, copy level-1 outer frame pointers
            # from the old ebp chain, push the new frame itself if level > 0,
            # then point ebp at the frame and reserve the locals. The level
            # is taken mod 32. Both operands are immediates, so only the
            # steps this level needs are emitted.
            if _has_opsize_prefix(insn):
                # 16-bit ENTER pushes words and sets bp; never seen in Xbox
                # code, so it is reported rather than lifted as the 32-bit form.
                return self._unimplemented(insn, m, " (16-bit enter)")
            alloc = ops[0].imm & 0xFFFF if ops and ops[0].type == "imm" else 0
            level = ops[1].imm & 31 if len(ops) > 1 and ops[1].type == "imm" else 0
            body = "PUSH32(esp, ebp); _frame = esp;"
            if level > 1:
                body += (f" for (uint32_t _i = 1; _i < {level}u; _i++)"
                         " { ebp -= 4; PUSH32(esp, MEM32(ebp)); }")
            if level > 0:
                body += " PUSH32(esp, _frame);"
            body += " ebp = _frame;"
            if alloc:
                body += f" esp -= {alloc}u;"
            return [f"{{ uint32_t _frame; {body} }} /* enter {insn.op_str} */"]
        if m in ("cld", "std"):
            return [f"g_df = {0 if m == 'cld' else 1}; /* {m} */"]
        if m == "lahf":
            return ["/* lahf - load AH from flags (used in FPU compare idiom) */"]
        if m == "sahf":
            # Snapshot AH where sahf runs: the jcc after it reads CF/PF/ZF/SF
            # from _fa (see _make_condition), so it sees the status word fnstsw
            # stored -- C2 from fxam, a trig op or fprem as well as a compare.
            out = ["_fa = (eax >> 8) & 0xFFu; /* sahf */"]
            if self.needs_cf:
                out.append("_cf = (int)(_fa & 1u);")
            return out
        if m == "shld":
            return self._lift_shld(insn, ops)
        if m == "shrd":
            return self._lift_shrd(insn, ops)
        if m == "bt":
            if len(ops) >= 2:
                return [f"/* bt {_fmt_operand_read(ops[0])}, {_fmt_operand_read(ops[1])} - bit test */"]
            return [f"/* bt {insn.op_str} */"]
        if m == "emms":
            # A statement rather than a comment: emms genuinely has no
            # effect here (mm/x87 aliasing is not modelled), and a
            # comment-only lift is how the conformance suite reports a
            # silently dropped instruction.
            return ["(void)0; /* emms - empty MMX state */"]
        if m in ("xlat", "xlatb"):
            # AL indexes the byte table at EBX. With an address-size override,
            # the effective offset is calculated and wrapped at 16 bits.
            raw_bytes = bytes.fromhex(insn.bytes_hex)
            if 0x67 in raw_bytes[:-1]:
                address = "(uint16_t)(LO16(ebx) + LO8(eax))"
            else:
                address = "ebx + LO8(eax)"
            return [f"SET_LO8(eax, MEM8({address})); /* xlatb */"]
        if m in SETCC_MNEMONICS:
            return self._lift_setcc(insn, ops, m)
        if m in CMOVCC_MNEMONICS:
            return self._lift_cmovcc(insn, ops, m)

        # ── SSE (scalar float) ──
        # Non-temporal SSE stores differ from the ordinary ones only in
        # cache behaviour, which nothing here models -- but they are
        # stores, and dropping them loses the data. Wreckless writes 50
        # of them in its texture upload path.
        if m in ("movntps", "movntpd", "movntdq"):
            m = "movaps"

        # ── MMX ──
        # Dispatched on the operands rather than the mnemonic, because the
        # integer SIMD names are shared with SSE: `paddw mm0, mm1` and
        # `paddw xmm0, xmm1` differ only in register file.
        # cvtpi2ps is named here as well: its source may be m64 rather than
        # an mm register, and dispatching purely on the operands then sent
        # that form past the MMX lifter to a TODO comment -- the same silent
        # drop, one addressing mode along.
        if any(op.type == "reg" and op.reg and op.reg.startswith("mm")
               and not op.reg.startswith("xmm") for op in ops) or m in (
                   "emms", "femms", "cvtpi2ps", "cvtpi2pd"):
            return self._lift_mmx(insn, m, ops)

        if m in ("movss", "movsd", "movaps", "movups", "movlps", "movhps",
                 "movlhps", "movhlps", "movapd", "movupd",
                 "movlpd", "movhpd",
                 "addpd", "subpd", "mulpd", "divpd",
                 "minpd", "maxpd", "sqrtpd",
                 "addss", "subss", "mulss", "divss", "sqrtss",
                 "addsd", "subsd", "mulsd", "divsd", "sqrtsd",
                 "minss", "maxss", "minsd", "maxsd",
                 "comiss", "comisd", "ucomiss", "ucomisd",
                 "cvtsi2ss", "cvtss2si", "cvttss2si",
                 "cvtsi2sd", "cvtsd2si", "cvttsd2si",
                 "cvtss2sd", "cvtsd2ss",
                 "cvtps2pd", "cvtpd2ps", "cvtdq2ps",
                 "cvtps2dq", "cvttps2dq", "cvtdq2pd",
                 "cvtpd2dq", "cvttpd2dq",
                 "xorps", "xorpd", "andps", "orps", "andnps",
                 "andpd", "andnpd", "orpd",
                 "movd", "movq",
                 "movdqa", "movdqu", "movnti",
                 "movdq2q", "movq2dq", "maskmovdqu",
                 "pinsrw", "pextrw", "pmovmskb",
                 "shufps", "unpcklps", "unpckhps",
                 "shufpd", "unpcklpd", "unpckhpd",
                 "addps", "subps", "mulps", "divps",
                 "minps", "maxps", "rsqrtss", "rcpss",
                 "sqrtps", "rsqrtps", "rcpps",
                 "cmpneqps", "cmpeqps", "cmpltps", "cmpleps",
                 "cmpps", "cmpss", "cmppd",
                 "movmskps", "movmskpd",
                 "pand", "pandn", "por", "pxor", "pcmpgtd",
                 "packsswb", "packssdw", "packuswb",
                 "punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
                 "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq",
                 "pshufd", "pshuflw", "pshufhw",
                 "psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq",
                 "psraw", "psrad", "psrldq", "pslldq",
                 ) or (m == "cmpsd" and _has_xmm_operand(ops)) \
                or m in self._XMM_INT_BINARY or m in _SSE_CMP_NAMED:
            return self._lift_sse(insn, m, ops)

        # ── SSE control and status ──
        # Guest state like the x87 control word: a title reads MXCSR back
        # to check the rounding mode (JSRF refuses to run a routine unless
        # RC is nearest), so the store must not be dropped.
        if m in ("stmxcsr", "ldmxcsr"):
            if not ops or ops[0].type != "mem":
                return self._unimplemented(insn, m)
            if m == "stmxcsr":
                return [f"MEM32({_fmt_mem(ops[0])}) = g_mxcsr; /* stmxcsr {insn.op_str} */"]
            return [f"recomp_ldmxcsr(MEM32({_fmt_mem(ops[0])})); /* ldmxcsr {insn.op_str} */"]

        # ── FPU ──
        if m.startswith("f"):
            return self._lift_fpu(insn, m, ops)

        # ── Explicit carry-flag manipulation ──
        # MSVC emits these around the multi-word arithmetic helpers, and around
        # the "return a bool in CF" idiom. They were unhandled, so the flag the
        # following adc/sbb reads kept whatever the last arithmetic left in it.
        # Only worth emitting when something downstream consumes CF -- that is
        # also the only time the enclosing function declares _cf.
        # Cache hints and store fences: nothing to model on a single-threaded
        # interpreter over coherent host memory. Named so they stop showing up
        # in the unimplemented report as if they were missing work.
        if m.startswith("prefetch") or m in ("sfence", "lfence", "mfence",
                                              "clflush"):
            return [f"(void)0; /* {m}: cache/ordering hint, nothing to model */"]

        # The API-level host reads the same coherent memory as the guest CPU;
        # no emulated CPU cache can hold dirty bytes away from those readers.
        if m == "wbinvd":
            return ["(void)0; /* wbinvd: coherent host memory, no separate guest cache */"]

        if m in ("stc", "clc", "cmc"):
            if not self.needs_cf:
                return [f"/* {m}: no adc/sbb in this function consumes CF */"]
            expr = {"stc": "1", "clc": "0", "cmc": "!_cf"}[m]
            return [f"_cf = {expr}; /* {m} */"]

        # ── Time stamp counter ──
        #
        # The guest reads wall-clock time through it. Xbox's
        # QueryPerformanceCounter is literally `rdtsc`, and its
        # QueryPerformanceFrequency returns the CPU clock as a constant --
        # Half-Life 2's is 0x2BB5C755 (733,333,333 Hz) at 0x0059C6C7. So a
        # frame timer computes seconds as counter / 733333333, and an rdtsc
        # that does nothing leaves the counter fixed: every "now - last" is
        # zero, and a loop waiting for time to pass never finishes. HL2 spins
        # 300 million times in sub_0040F4E0 doing exactly that.
        #
        # The runtime scales the host's counter to the console's clock rate
        # rather than returning the host TSC, so the guest's own division by
        # its hardcoded frequency yields real seconds.
        if m == "rdtsc":
            return [
                "{ uint64_t _tsc = xbox_ReadTimeStampCounter();",
                "  eax = (uint32_t)_tsc; edx = (uint32_t)(_tsc >> 32); }"
                "  /* rdtsc */",
            ]

        # ── CPU identification ──
        #
        # The runtime answers as the Xbox CPU, a Coppermine-class Pentium III
        # (see xbox_Cpuid). Lifted as a no-op, eax..edx kept whatever they
        # held, so a feature test read a register the guest had just loaded
        # with something else -- an EFLAGS.ID + CPUID feature probe decided
        # on stale registers.
        if m == "cpuid":
            return ["{ uint32_t _id[4]; xbox_Cpuid(eax, ecx, _id);"
                    " eax = _id[0]; ebx = _id[1]; ecx = _id[2];"
                    " edx = _id[3]; } /* cpuid */"]

        # ── EFLAGS to and from the stack ──
        #
        # Both were no-ops, which unbalanced the stack: every pushfd/popfd
        # pair left esp 4 bytes off, and the CPUID-support idiom
        # (pushfd; pop; xor 0x200000; push; popfd; pushfd; pop) popped the
        # caller's saved registers instead, so an EFLAGS.ID + CPUID feature
        # probe returned with the caller's callee-saved registers swapped.
        #
        # The arithmetic flags are lazy here -- a jcc rebuilds them from the
        # instruction that set them -- so there is no EFLAGS word to push.
        # g_eflags holds the last image popfd loaded (the system bits: IF,
        # IOPL, AC and the ID bit the CPUID probe toggles); recomp_pushfd
        # overlays the flags lift_basic_block can rebuild and DF. This arm is
        # the case where nothing is tracked, so everything comes from
        # g_eflags. popfd loads it and becomes the flag setter for the jcc
        # after it (see _make_condition).
        if m == "pushfd":
            return ["PUSH32(esp, recomp_pushfd(0u, 0u)); /* pushfd */"]
        if m == "pushf":
            # 66 9C: the low word of EFLAGS, esp moves by 2 (SDM PUSHF).
            return ["esp -= 2; MEM16(esp) = (uint16_t)recomp_pushfd(0u, 0u); /* pushf */"]
        if m in ("popfd", "popf"):
            if m == "popfd":
                load = "POP32(esp, _efl);"
            else:
                # 66 9D: replaces only FLAGS, bits 0-15; the upper half
                # (AC, ID, ...) keeps the last image's (SDM POPF).
                load = ("_efl = (g_eflags & 0xFFFF0000u) | MEM16(esp);"
                        " esp += 2;")
            out = [f"{{ uint32_t _efl; {load} recomp_popfd(_efl); }}"
                   f" /* {m} */"]
            if self.needs_cf:
                out.append("_cf = (int)(g_eflags & 1u); /* popfd: CF */")
            return out

        # ── Port I/O ──
        #
        # `in`/`out` reach the MCPX's I/O space: the ACPI block at 0x8000,
        # SMBus at 0xC000. Lifted as no-ops, an `in` left the accumulator
        # holding whatever it held before, which is a value, just not the
        # port's. D3D's vblank ISR reads the TV encoder's field pin from
        # 0x80C0 bit 5 into [device+0x1DF8]; the stale register always read
        # as "odd field", and the XMV player, which starts its clock only on
        # an even field, never started (Burnout 3's EA intro). The runtime
        # answers the ports it models and logs the rest.
        if m in ("in", "out") and len(ops) == 2:
            data, port = (ops[0], ops[1]) if m == "in" else (ops[1], ops[0])
            width = _operand_width(data) or 1
            if data.type != "reg" or port.type not in ("reg", "imm"):
                return self._unimplemented(insn, m)
            port_c = (f"0x{port.imm & 0xFF:02X}u" if port.type == "imm"
                      else "(edx & 0xFFFFu)")
            if m == "in":
                return [_fmt_set_reg(data.reg,
                                     f"xbox_PortIn({port_c}, {width})")
                        + f" /* {m} {insn.op_str} */"]
            return [f"xbox_PortOut({port_c}, (uint32_t)"
                    f"({_fmt_operand_read(data)}), {width}); /* {m} "
                    f"{insn.op_str} */"]

        # ── Bit scan ──
        # Index of the lowest (bsf) or highest (bsr) set bit. When the source
        # is zero the destination is left untouched and ZF is set; that is the
        # whole contract, and callers branch on ZF to tell the cases apart.
        #
        # The CRT heap leans on this: RtlAllocateHeap picks a size bucket by
        # bsf-ing its free-list-in-use bitmap, so a bsf that does nothing hands
        # back the address of an empty list head and the heap eats itself.
        #
        # ZF is published through the same _fa/_fb snapshot a `cmp src, 0`
        # would leave, which is what _make_condition reads for a following jcc.
        # The other flags are architecturally undefined here, so a jcc that
        # reads them was already meaningless.
        if m in ("bsf", "bsr"):
            if len(ops) < 2:
                return self._unimplemented(insn, m)
            dst = _fmt_operand_read(ops[0])
            src = _fmt_operand_read(ops[1])
            # RECOMP_BSF32/BSR32 (recomp_types.h) take the nonzero source
            # the test below guarantees; a 16-bit source is zero-extended.
            scan = "RECOMP_BSR32" if m == "bsr" else "RECOMP_BSF32"
            return [
                f"{{ uint32_t _bs_v = (uint32_t)({src});",
                f"  _fa = _bs_v; _fb = 0; _fas = (int32_t)_fa; _fbs = 0;"
                f" /* {m}: ZF = src == 0 */",
                "  if (_bs_v) {",
                "    " + _fmt_operand_write(ops[0], f"{scan}(_bs_v)"),
                f"  }} else {{ (void)({dst}); }} }}",
            ]

        # ── Atomic read-modify-write ──
        #
        # "lock xadd" and "lock cmpxchg" are what InterlockedIncrement and
        # InterlockedCompareExchange compile to, so they carry a title's
        # reference counts and its lock-free lists. Both used to fall through
        # to the TODO below: a refcount that never moved and a compare-and-swap
        # that never swapped. Harmless while every guest thread ran
        # synchronously, and not once the runtime began spawning real ones.
        #
        # Emitted through RECOMP_ATOMIC_*, which are genuinely atomic. A
        # read-modify-write that races is the exact bug these instructions are
        # there to prevent, so lowering them to a plain sequence would swap one
        # silent race for another.
        # The LOCK prefix is a flag on the instruction (Instruction.locked),
        # so the locked and unlocked spellings both arrive here as "xadd" /
        # "cmpxchg". Both lift atomically: an unlocked xadd on memory is
        # single-CPU-safe on the console and costs nothing extra to make
        # safe here.
        if m in ("xadd", "cmpxchg") and len(ops) >= 2:
            return self._lift_xadd_cmpxchg(insn, ops, m)
        if m == "cmpxchg8b" and ops and ops[0].type == "mem":
            return self._lift_cmpxchg8b(insn, ops)

        # ── Unhandled ──
        #
        # Recorded, not merely commented -- see self.unimplemented.
        return self._unimplemented(insn, m)

    # ── Atomic read-modify-write ──

    _ACC = {1: ("(eax & 0xFFu)", "al"), 2: ("(eax & 0xFFFFu)", "ax"),
            4: ("eax", "eax")}

    def _lift_xadd_cmpxchg(self, insn, ops, m):
        """xadd and cmpxchg, 8/16/32-bit, memory or register destination.

        Flags: xadd sets them from the sum, like add, and the lift publishes
        the sum into _fa (and the source into _fb, the carry into _cf) at the
        instruction. The old form answered a jz after `xadd [p], r` by
        READING [p] AGAIN -- a `lock xadd [refcount], -1; jz free` would have
        freed on whatever another thread had since made of the count, not on
        this thread's result. cmpxchg sets them from (eax - dest), and the
        snapshot is in that order so the cmp conditions apply unchanged.
        """
        width = _operand_width(ops[0]) or 4
        if width not in self._SNAP_MASK:
            return self._unimplemented(insn, m, " (width)")
        mask, sx = self._SNAP_MASK[width], self._SNAP_SX[width]
        bits = width * 8
        src = _fmt_operand_read(ops[1])
        dst_mem = ops[0].type == "mem"
        out = []
        if m == "xadd":
            dst = _fmt_operand_read(ops[0])
            out.append(f"{{ uint32_t _src = (uint32_t)({src}) & {mask};")
            if dst_mem:
                out.append(f"  uint32_t _old = RECOMP_ATOMIC_ADD{bits}("
                           f"XBOX_PTR({_fmt_mem(ops[0])}), _src);")
            else:
                out.append(f"  uint32_t _old = (uint32_t)({dst}) & {mask};")
            if self.needs_cf:
                out.append(f"  _cf = (int)((((uint64_t)_old + (uint64_t)_src)"
                           f" >> {bits}) & 1);")
            out.append(f"  _fb = _src; _fbs = (int32_t){sx}(_fb);"
                       f" _fa = (_old + _src) & {mask};"
                       f" _fas = (int32_t){sx}(_fa); /* {m} result */")
            # Hardware order: SRC = DEST, then DEST = sum -- so xadd eax, eax
            # leaves the sum.
            out.append("  " + _fmt_operand_write(ops[1], "_old"))
            if not dst_mem:
                out.append("  " + _fmt_operand_write(ops[0], "_fa"))
            out[-1] += f" }}  /* {_insn_text(insn)} */"
            return out
        # cmpxchg: compare the accumulator with dest; on a match store src,
        # else load dest into the accumulator. The flags are those of
        # (accumulator - dest), snapshotted before the accumulator can change.
        acc_read, acc_reg = self._ACC[width]
        out.append(f"{{ uint32_t _cmp = {acc_read};")
        if dst_mem:
            out.append(f"  uint32_t _old = RECOMP_ATOMIC_CAS{bits}("
                       f"XBOX_PTR({_fmt_mem(ops[0])}), _cmp,"
                       f" (uint32_t)({src}) & {mask});")
        else:
            dst = _fmt_operand_read(ops[0])
            out.append(f"  uint32_t _old = (uint32_t)({dst}) & {mask};")
            out.append("  if (_old == _cmp) "
                       + _fmt_operand_write(ops[0], f"(uint32_t)({src}) & {mask}"))
        out.append(f"  _fa = _cmp; _fb = _old;"
                   f" _fas = (int32_t){sx}(_fa); _fbs = (int32_t){sx}(_fb);")
        # CF too, as cmp writes it: an adc/sbb/rcl/rcr after the cmpxchg read
        # the carry of whatever set _cf before (tools/difftest seq,
        # `btr ebx, 0; cmpxchg eax, edx; rcr edx, 16`, 2026-12-11).
        if self.needs_cf:
            out.append("  _cf = (int)(_fa < _fb);")
        out.append("  if (_old != _cmp) " + _fmt_set_reg(acc_reg, "_old")
                   + f" }}  /* {_insn_text(insn)} */")
        return out

    def _lift_cmpxchg8b(self, insn, ops):
        """cmpxchg8b m64: compare edx:eax with the qword; on a match store
        ecx:ebx, else load the qword into edx:eax. ZF only, left as
        _fa = (matched), _fb = 1 for the cmpxchg8b arm of _make_condition.

        The guest address is whatever the title computed; x86 allows an
        unaligned cmpxchg8b, arm64's 64-bit CAS does not (see the note on
        RECOMP_ATOMIC_* in recomp_types.h)."""
        addr = _fmt_mem(ops[0])
        return [
            "{ uint64_t _cmp = ((uint64_t)edx << 32) | (uint64_t)eax;",
            "  uint64_t _new = ((uint64_t)ecx << 32) | (uint64_t)ebx;",
            f"  uint64_t _old = RECOMP_ATOMIC_CAS64(XBOX_PTR({addr}), _cmp, _new);",
            "  _fa = (_old == _cmp); _fb = 1u; _fas = (int32_t)_fa; _fbs = 1;",
            "  if (_old != _cmp) { eax = (uint32_t)_old;"
            f" edx = (uint32_t)(_old >> 32); }} }}  /* {_insn_text(insn)} */",
        ]

    def _lift_locked_rmw(self, insn, ops, m, force_cf=False):
        """LOCK add/sub/and/or/xor/inc/dec/neg/not/bts/btr/btc on memory.

        Each is one host atomic read-modify-write (RECOMP_ATOMIC_*), and the
        flags are computed from the value the atomic returned and the source,
        published the same way the plain lifts publish theirs (_fa/_fb, _cf),
        so the conditions in _make_condition apply unchanged. Until now every
        one of these was RECOMP_UNIMPL: logged once, then skipped, so a
        `lock inc [refcount]` left the count where it was.

        Burnout 3 has no live site of this family (the audit of 2026-11-03
        counted them; the `lock add byte ptr [edx], al` hits in the XDK
        sections are zero bytes read as code). The lift is here so the next
        title or patch that has one gets an atomic add, not a silent no-op.
        """
        width = _operand_width(ops[0]) or 4
        if width not in self._SNAP_MASK:
            return self._unimplemented(insn, m, " (width)")
        mask, sx = self._SNAP_MASK[width], self._SNAP_SX[width]
        bits = width * 8
        tail = f" }}  /* {_insn_text(insn)} */"
        want_cf = self.needs_cf or force_cf

        if m in ("bts", "btr", "btc"):
            bit = ops[1]
            if bit.type != "imm":
                # Bit string: the dword at base + (offset/32)*4, bit offset%32
                # (the reasoning is with the unlocked lift in _lift_misc).
                off = _fmt_operand_read(bit)
                cast = ("(int32_t)(int16_t)" if _operand_width(bit) == 2
                        else "(int32_t)")
                word = (f"({_fmt_mem(ops[0])}) + (({cast}({off}) >> 5) * 4)")
                index = f"(({off}) & 31)"
                bits = 32
            else:
                word = _fmt_mem(ops[0])
                index = f"({_fmt_imm(bit.imm)} & {bits - 1})"
            op = {"bts": f"RECOMP_ATOMIC_OR{bits}(XBOX_PTR({word}), 1u << {index})",
                  "btr": f"RECOMP_ATOMIC_AND{bits}(XBOX_PTR({word}), ~(1u << {index}))",
                  "btc": f"RECOMP_ATOMIC_XOR{bits}(XBOX_PTR({word}), 1u << {index})"}[m]
            out = [f"{{ uint32_t _old = {op};"]
            if want_cf:
                out.append(f"  _cf = (int)((_old >> {index}) & 1u); /* {m}: CF = bit before */")
            else:
                out.append("  (void)_old;")
            out[-1] += tail
            return out

        addr = f"XBOX_PTR({_fmt_mem(ops[0])})"
        if m == "not":
            return [f"{{ (void)RECOMP_ATOMIC_XOR{bits}({addr}, {mask});{tail}"]
        if m == "neg":
            out = [f"{{ uint32_t _old = MEM{bits}({_fmt_mem(ops[0])});",
                   "  for (;;) {",
                   f"    uint32_t _seen = RECOMP_ATOMIC_CAS{bits}({addr}, _old, (0u - _old) & {mask});",
                   "    if (_seen == _old) break;",
                   "    _old = _seen; }"]
            if want_cf:
                out.append("  _cf = (int)(_old != 0);")
            out.append(f"  _fa = (0u - _old) & {mask}; _fas = (int32_t){sx}(_fa);"
                       f" /* neg result */{tail}")
            return out
        if m in ("adc", "sbb"):
            src = f"(uint32_t)({_narrow_source(ops)}) & {mask}"
            sign = "+" if m == "adc" else "-"
            out = [f"{{ uint32_t _src = {src};",
                   "  uint32_t _carry = (uint32_t)_cf;",
                   f"  uint32_t _old = MEM{bits}({_fmt_mem(ops[0])});",
                   "  uint64_t _t;",
                   "  for (;;) {",
                   "    uint32_t _seen;",
                   f"    _t = (uint64_t)_old {sign} (uint64_t)_src {sign} (uint64_t)_carry;",
                   f"    _seen = RECOMP_ATOMIC_CAS{bits}({addr}, _old, (uint32_t)_t & {mask});",
                   "    if (_seen == _old) break;",
                   "    _old = _seen; }"]
            if want_cf:
                out.append(f"  _cf = (int)((_t >> {bits}) & 1);")
            if m == "adc":
                out.append("  _fb = (((_old ^ (uint32_t)_t) & (_src ^ (uint32_t)_t))"
                           f" >> {bits - 1}) & 1u; /* adc overflow */")
            else:
                out.append("  _fb = (((_old ^ _src) & (_old ^ (uint32_t)_t))"
                           f" >> {bits - 1}) & 1u; /* sbb overflow */")
            out.append(f"  _fa = (uint32_t)_t & {mask}; _fas = (int32_t){sx}(_fa);"
                       f" /* {m} result */")
            out[-1] += tail
            return out
        if m in ("inc", "dec"):
            src = "1u"
        else:
            src = f"(uint32_t)({_fmt_operand_read(ops[1])}) & {mask}"
        out = [f"{{ uint32_t _src = {src};"]
        if m in ("add", "inc", "xadd"):
            out.append(f"  uint32_t _old = RECOMP_ATOMIC_ADD{bits}({addr}, _src);")
            result = f"(_old + _src) & {mask}"
            if m == "add" and want_cf:
                out.append(f"  _cf = (int)((((uint64_t)_old + (uint64_t)_src) >> {bits}) & 1);")
        elif m in ("sub", "dec"):
            out.append(f"  uint32_t _old = RECOMP_ATOMIC_ADD{bits}({addr}, (0u - _src) & {mask});")
            result = f"(_old - _src) & {mask}"
            if m == "sub" and want_cf:
                out.append("  _cf = (int)(_old < _src);")
        else:
            macro = {"and": "AND", "or": "OR", "xor": "XOR"}[m]
            c_op = {"and": "&", "or": "|", "xor": "^"}[m]
            out.append(f"  uint32_t _old = RECOMP_ATOMIC_{macro}{bits}({addr}, _src);")
            result = f"(_old {c_op} _src) & {mask}"
            if want_cf:
                out.append("  _cf = 0; /* logical op clears CF */")
        if m in ("add", "sub"):
            out.append(f"  _fb = _src; _fbs = (int32_t){sx}(_fb);"
                       f" /* {m} source, before the write */")
        out.append(f"  _fa = {result}; _fas = (int32_t){sx}(_fa);")
        if m in ("inc", "dec"):
            overflow_result = (1 << (bits - 1)) - (m == "dec")
            out[-1] += (f" _fb = (_fa == 0x{overflow_result:X}u);"
                        f" /* {m} result/SF/OF; CF unchanged */")
        else:
            out[-1] += f" /* {m} result */"
        out[-1] += tail
        return out

    # ── MOV family ──

    def _lift_mov(self, insn, ops):
        if nops := len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" (mov: bad operands)")
        src = _fmt_operand_read(ops[1])
        out = [_fmt_operand_write(ops[0], src)]
        # A listed lock-release store (--mem-order): a store-release, so the
        # owner's writes before it are visible to whoever sees it, on arm64
        # as on x86 (mem_order.py).
        if self.mem_order is not None and ops[0].type == "mem":
            width = self.mem_order.release_store(insn, ops)
            if width:
                out = [f"RECOMP_STORE_REL{width * 8}({_fmt_mem(ops[0])}, {src});"
                       " /* release: a lock's flag */"]
        # `mov ebp, esp` establishes this function's frame. Publish it, because
        # ebp is a per-function local and a callee with no prologue of its own
        # reads its caller's frame through ebp -- MSVC emits those routinely for
        # shared tails (Halo's CRT float formatting is one). Without the
        # publish, such a callee starts from an uninitialised ebp and its
        # [ebp-N] stores land wherever that garbage points.
        if (ops[0].type == "reg" and ops[0].reg == "ebp" and
                ops[1].type == "reg" and ops[1].reg == "esp"):
            out.append("g_ebp = ebp; /* publish frame for frameless callees */")
            # g_seh_ebp too. A callee with no prologue inherits through
            # g_seh_ebp, not g_ebp, but only tail jumps and the SEH helpers
            # ever wrote it -- so one reached by an ordinary call read whatever
            # frame the last tail jump had left behind. Wreckless hit this in
            # setjmp: it saved that stale ebp into the jmp_buf, and the longjmp
            # that should have resumed the catch restored a frame two calls
            # dead, so the exception unwound past every handler and off the top
            # of the stack.
            out.append("g_seh_ebp = ebp;")
        return out

    def _lift_movzx(self, insn, ops):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" (movzx: bad operands)")
        src = _fmt_operand_read(ops[1])
        if ops[1].type == "mem":
            if ops[1].mem_size == 1:
                src = f"ZX8({src})"
            elif ops[1].mem_size == 2:
                src = f"ZX16({src})"
        elif ops[1].type == "reg":
            r = ops[1].reg
            if r in ("al", "bl", "cl", "dl", "ah", "bh", "ch", "dh"):
                src = f"ZX8({src})"
            elif r in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"):
                src = f"ZX16({src})"
        return [_fmt_operand_write(ops[0], src)]

    def _lift_movsx(self, insn, ops):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" (movsx: bad operands)")
        src = _fmt_operand_read(ops[1])
        if ops[1].type == "mem":
            accessor = _smem_accessor(ops[1].mem_size)
            addr = _fmt_mem(ops[1])
            src = f"(uint32_t)(int32_t){accessor}({addr})"
        elif ops[1].type == "reg":
            r = ops[1].reg
            if r in ("al", "bl", "cl", "dl", "ah", "bh", "ch", "dh"):
                src = f"SX8({src})"
            # bp and sp too: without them `movsx eax, bp` read LO16(ebp)
            # zero-extended (seen in a title's right-stick Y path).
            elif r in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"):
                src = f"SX16({src})"
        return [_fmt_operand_write(ops[0], src)]

    def _lift_lea(self, insn, ops):
        if len(ops) < 2 or ops[1].type != "mem":
            return self._unimplemented(insn, insn.mnemonic, f" (lea: unexpected operands)")
        addr_expr = _fmt_mem(ops[1])
        return [_fmt_operand_write(ops[0], addr_expr)]

    def _lift_xchg(self, insn, ops):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" (xchg: bad operands)")
        # With memory, x86 xchg is locked: titles build their locks on it
        # (Burnout 3's network lock: xchg [flag], 1). Two reads and writes
        # let two threads both see the flag free, or one put back a 1 that
        # nobody holds, and every taker after it spins.
        mem = [o for o in ops[:2] if o.type == "mem"]
        reg = [o for o in ops[:2] if o.type == "reg"]
        if len(mem) == 1 and len(reg) == 1:
            w = _operand_width(mem[0])
            if w in (1, 2, 4):
                return [
                    f"{{ uint32_t _tmp = RECOMP_ATOMIC_XCHG{w * 8}((void *)XBOX_PTR({_fmt_mem(mem[0])}), {_fmt_operand_read(reg[0])});",
                    _fmt_operand_write(reg[0], "_tmp") + " }",
                ]
        a = _fmt_operand_read(ops[0])
        b = _fmt_operand_read(ops[1])
        return [
            f"{{ uint32_t _tmp = {a};",
            _fmt_operand_write(ops[0], b),
            _fmt_operand_write(ops[1], "_tmp") + " }",
        ]

    # ── Stack ──

    def _lift_push(self, insn, ops):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, " (push: no operand)")
        val = _fmt_operand_read(ops[0])
        if (_is_word_operand(ops[0]) or _is_word_segment(insn, ops[0])
                or (ops[0].type == "imm"
                    and (getattr(ops[0], "size", 0) == 2
                         or _has_opsize_prefix(insn)))):
            # A 66-prefixed push moves esp by 2, not 4.
            return [f"esp -= 2; MEM16(esp) = (uint16_t)({val});"]
        # A segment register push in 32-bit code takes a full dword (Intel
        # SDM, PUSH: the stack pointer moves by the operand size, 4, whatever
        # the source's width), so `push es` ... `pop es` pairs and the frame
        # offsets between them stay balanced. The selector itself is 0 here:
        # the guest's flat segments are not modelled (_fmt_reg).
        return [f"PUSH32(esp, {val});"]

    def _lift_pop(self, insn, ops):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, " (pop: no operand)")
        if _is_word_segment(insn, ops[0]):
            return [f"esp += 2; /* pop {ops[0].reg} - 16-bit segment register */"]
        if _is_word_operand(ops[0]):
            # `pop cx` used to emit POP32(esp, cx), which names no C variable.
            # esp moves first: x86 computes a pop's memory destination after
            # the increment.
            return [f"{{ uint16_t _tmp = MEM16(esp); esp += 2; "
                    f"{_fmt_operand_write(ops[0], '_tmp')} }}"]
        if ops[0].type == "reg":
            r = ops[0].reg
            # Segment register pop → discard from stack
            if r in ("fs", "gs", "cs", "ds", "es", "ss"):
                return [f"{{ uint32_t _tmp; POP32(esp, _tmp); }} /* pop {r} - segment register */"]
            # Sample esp at each pop in a traced function. An epilogue that ends
            # `mov esp, ebp` restores esp unconditionally, so any drift inside
            # the function is erased before a return-time trace can see it --
            # yet the pops run *before* that restore, so drift is exactly what
            # breaks them. This is the only point the drift is observable.
            if self.trace_exit_name:
                return [f'RECOMP_TRACE_ESP("{self.trace_exit_name}", "pop {r}");',
                        f"POP32(esp, {r});"]
            return [f"POP32(esp, {r});"]
        else:
            return [f"{{ uint32_t _tmp; POP32(esp, _tmp); {_fmt_operand_write(ops[0], '_tmp')} }}"]

    # ── ALU binary operations ──

    def _result_snapshot(self, ops, m, src_too=False, value=None):
        """Publish a result-setter's flags where they are computed.

        The consuming jcc can be several instructions -- or several basic
        blocks -- after the write, and anything between them may have
        replaced the destination: a mov, a pop, a lea, a reloaded loop
        pointer. Reading it back at the branch then asks about the wrong
        value, silently.

        inc/dec already publish _fa for exactly this, and _make_condition
        says why: "Result at the flag-setting instruction, before later
        MOVs." This is that, for the rest of the family.

        src_too captures the SOURCE into _fb instead, for add and sub, whose
        carry and ordered conditions recover the original destination from
        result and source. The caller emits it BEFORE the write.

        value, when given, is the C expression to publish in place of a read
        of the operand: the local a memory read-modify-write loaded its
        operand or computed its result into (_rmw_block).
        """
        size = _operand_width(ops[0])
        if size not in self._SNAP_MASK:
            size = 4
        mask, sx = self._SNAP_MASK[size], self._SNAP_SX[size]
        if src_too:
            src = value or _fmt_operand_read(ops[1])
            return (f"_fb = (uint32_t)({src}) & {mask};"
                    f" _fbs = (int32_t){sx}(_fb);"
                    f" /* {m} source, before the write */")
        dst = value or _fmt_operand_read(ops[0])
        return (f"_fa = (uint32_t)({dst}) & {mask};"
                f" _fas = (int32_t){sx}(_fa); /* {m} result */")

    @staticmethod
    def _rmw_block(decls, body):
        """A memory read-modify-write, in a block that holds its locals.

        A guest memory operand is a volatile access (MEMn), so every textual
        read of it is a load of its own. The RMW lifts read a memory
        destination for the carry, again for the new value and a third time,
        after the store, for the flag snapshot; a memory source for _fb, the
        carry and the value. x86 reads the operand once. Each extra load is a
        chance for another guest thread, or a trapped device register, to
        give a different value from the one the instruction worked on, and
        then the flags describe a result that was never written. Loaded once
        into a local, as the xadd lowering already does, the carry, the
        stored value and the snapshot all come from it (apexJCL/xboxrecomp
        035f8a6e, MIT). Not atomic: the load and the store stay separate, as
        they always were here.
        """
        return [f"{{ {decls}"] + [f"  {line}" for line in body[:-1]] + [f"  {body[-1]} }}"]

    def _lift_alu_binop(self, insn, ops, m):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: bad operands)")
        c_op = {"add": "+", "sub": "-", "and": "&", "or": "|", "xor": "^"}[m]
        dst = _fmt_operand_read(ops[0])
        src = _narrow_source(ops)
        # XOR reg, reg → zero
        if m == "xor" and ops[0].type == "reg" and ops[1].type == "reg" and ops[0].reg == ops[1].reg:
            out = ["_cf = 0; /* xor clears CF */"] if self.needs_cf else []
            out.append(_fmt_operand_write(ops[0], "0") + " /* xor self */")
            out.append(self._result_snapshot(ops, m))
            return out
        # A memory operand, destination or source, is read once into a local
        # (_rmw_block says why); register-only forms keep the plain lines.
        decls = []
        src_value = result = None
        if ops[0].type == "mem":
            decls.append(f"_rd = {dst}")
            dst = "_rd"
        if ops[1].type == "mem":
            decls.append(f"_rs = {src}")
            src = src_value = "_rs"
        expr = f"{dst} {c_op} {src}"
        if ops[0].type == "mem":
            decls.append(f"_rr = {expr}")
            expr = result = "_rr"
        out = []
        if m in _RESULT_SRC_SETTERS:
            out.append(self._result_snapshot(ops, m, src_too=True, value=src_value))
        if self.needs_cf:
            # CF must be computed from the pre-write operands.
            if m == "add":
                w = _operand_width(ops[0]) or 4
                out.append(f"_cf = (int)((((uint64_t)({dst}) + (uint64_t)({src})) >> {w * 8}) & 1);")
            elif m == "sub":
                out.append(f"_cf = (int)((uint32_t)({dst}) < (uint32_t)({src}));")
            else:
                out.append("_cf = 0; /* logical op clears CF */")
        out.append(_fmt_operand_write(ops[0], expr))
        out.append(self._result_snapshot(ops, m, value=result))
        if decls:
            return self._rmw_block("uint32_t " + ", ".join(decls) + ";", out)
        return out

    def _lift_inc_dec(self, insn, ops, m):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: no operand)")
        val = _fmt_operand_read(ops[0])
        delta = "1"
        op_char = "+" if m == "inc" else "-"
        # For sub-registers (al, cl, etc.), use the SET macro instead of ++
        decls = None
        if ops[0].type == "reg" and ops[0].reg in (
                "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"):
            out = [f"{val}{'++' if m == 'inc' else '--'};"]
        elif ops[0].type == "mem":
            # Read once; the snapshot takes the computed value (_rmw_block).
            decls = f"uint32_t _rr = {val} {op_char} {delta};"
            out = [_fmt_operand_write(ops[0], "_rr")]
            val = "_rr"
        else:
            out = [_fmt_operand_write(ops[0], f"{val} {op_char} {delta}")]
        size = _operand_width(ops[0]) or 4
        mask, sx = self._SNAP_MASK[size], self._SNAP_SX[size]
        overflow_result = (1 << (size * 8 - 1)) - (m == "dec")
        out += [f"_fa = (uint32_t)({val}) & {mask};",
                f"_fas = (int32_t){sx}(_fa); _fb = (_fa == 0x{overflow_result:X}u); /* {m} result/SF/OF; CF unchanged */"]
        return self._rmw_block(decls, out) if decls else out

    def _lift_neg(self, insn, ops, preserve_carry=False):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, " (neg: no operand)")
        if _is_locked(insn) and ops[0].type == "mem":
            return self._lift_locked_rmw(insn, ops, "neg",
                                         force_cf=preserve_carry)
        val = _fmt_operand_read(ops[0])
        expr = f"(uint32_t)(-(int32_t){val})"
        decls = result = None
        if ops[0].type == "mem":
            # Read once; the snapshot takes the computed value (_rmw_block).
            decls = f"uint32_t _rd = {val}, _rr = (uint32_t)(0u - _rd);"
            val, expr, result = "_rd", "_rr", "_rr"
        out = []
        if preserve_carry or self.needs_cf:
            # neg sets CF iff the operand was non-zero (neg/sbb sign-extract).
            out.append(f"_cf = (int)(({val}) != 0);")
        out.append(_fmt_operand_write(ops[0], expr))
        out.append(self._result_snapshot(ops, "neg", value=result))
        return self._rmw_block(decls, out) if decls else out

    def _lift_not(self, insn, ops):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, " (not: no operand)")
        val = _fmt_operand_read(ops[0])
        return [_fmt_operand_write(ops[0], f"~{val}")]

    def _lift_sbb(self, insn, ops):
        """SBB: subtract with borrow. Common idiom: sbb reg, reg → -CF (0 or -1)."""
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, " (sbb: bad operands)")
        dst = _fmt_operand_read(ops[0])
        src = _narrow_source(ops)
        # sbb reg, reg is a common idiom: result is 0 or 0xFFFFFFFF depending on CF
        if ops[0].type == "reg" and ops[1].type == "reg" and ops[0].reg == ops[1].reg:
            return [_fmt_operand_write(ops[0], "_cf ? 0xFFFFFFFF : 0")
                    + " /* sbb self (CF extend) */ _fb = 0;",
                    self._result_snapshot(ops, "sbb")]
        w = (_operand_width(ops[0]) or 4) * 8
        load, dst, src, result = self._carry_rmw_load(ops, dst, src)
        # OF goes to _fb, as inc/dec keep theirs: it needs the operands and
        # the carry-in, which are gone once the result is written.
        body = ("{ %suint64_t _t = (uint64_t)(%s) - (uint64_t)(%s) - (uint64_t)_cf;"
                " _cf = (int)((_t >> %d) & 1);"
                " _fb = (((uint32_t)(%s) ^ (uint32_t)(%s)) & ((uint32_t)(%s) ^ (uint32_t)_t)) >> %d & 1u;"
                " %s"
                % (load, dst, src, w, dst, src, dst, w - 1,
                   _fmt_operand_write(ops[0], "(uint32_t)_t")))
        return self._carry_rmw_close(ops, "sbb", body, result)

    def _lift_adc(self, insn, ops):
        """ADC: add with carry."""
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, " (adc: bad operands)")
        dst = _fmt_operand_read(ops[0])
        src = _narrow_source(ops)
        w = (_operand_width(ops[0]) or 4) * 8
        load, dst, src, result = self._carry_rmw_load(ops, dst, src)
        body = ("{ %suint64_t _t = (uint64_t)(%s) + (uint64_t)(%s) + (uint64_t)_cf;"
                " _cf = (int)((_t >> %d) & 1);"
                " _fb = (((uint32_t)(%s) ^ (uint32_t)_t) & ((uint32_t)(%s) ^ (uint32_t)_t)) >> %d & 1u;"
                " %s"
                % (load, dst, src, w, dst, src, w - 1,
                   _fmt_operand_write(ops[0], "(uint32_t)_t")))
        return self._carry_rmw_close(ops, "adc", body, result)

    @staticmethod
    def _carry_rmw_load(ops, dst, src):
        """adc/sbb with a memory operand: loaded once (_rmw_block).

        Returns the declaration that opens the block, the expressions the
        body reads the destination and the source through, and the value to
        snapshot (None for a register destination, whose snapshot keeps its
        plain form after the block). The result is masked to the operand's
        width by the snapshot."""
        if ops[0].type == "mem":
            return f"uint32_t _rd = {dst}; ", "_rd", src, "(uint32_t)_t"
        if ops[1].type == "mem":
            return f"uint32_t _rs = {src}; ", dst, "_rs", None
        return "", dst, src, None

    def _carry_rmw_close(self, ops, m, body, result):
        snap = self._result_snapshot(ops, m, value=result)
        if result is None:
            return [f"{body} }}  /* {m} */", snap]
        # The snapshot reads _t, so it goes inside the block.
        return [f"{body} {snap} }}  /* {m} */"]

    def _lift_double_shift(self, insn, ops, m):
        """SHLD/SHRD, with x86's count rules rather than C's.

        The count is masked to five bits by the hardware, and a masked count
        of zero leaves the destination and the flags alone. Neither was
        honoured here, and the second is the one that produced a wrong value
        rather than merely undefined behaviour: the old expression built
        `src >> (32 - cnt)`, so a count of zero shifted by the operand's full
        width. C leaves that undefined, and where the host takes the shift
        amount modulo the width it shifts by nothing and returns `src` whole,
        so the write came out `dst | src` for an instruction that should not
        have written at all.

        _lift_shift already states the rule for shl/shr/sar -- "C leaves a
        shift of 32 or more UNDEFINED, and the compiler is entitled to assume
        it never happens" -- and masks there. The double-precision pair never
        got it.

        Masked to 1..31 the complement is 31..1, so nothing below can shift by
        the width again. The 16-bit form additionally refuses counts above 15,
        which Intel leaves undefined for that width; the point is to keep the
        C defined rather than to invent an answer x86 does not give.
        """
        if len(ops) < 3:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: bad operands)")
        dst = _fmt_operand_read(ops[0])
        src = _fmt_operand_read(ops[1])
        cnt = _fmt_operand_read(ops[2])
        w = (_operand_width(ops[0]) or 4) * 8
        expr = (f"(_o << _c) | ({src} >> ({w} - _c))" if m == "shld"
                else f"(_o >> _c) | ({src} << ({w} - _c))")
        # A masked count of zero leaves the destination AND the flags alone,
        # so the result snapshot lives inside the guard with the write.
        # A count equal to a 16-bit operand's width is defined (the source
        # moves in whole); only a larger one is not. CF is the last bit
        # shifted out of the destination, OF (defined for a count of 1) the
        # change of its sign bit, kept in _fb. All three were missing: a jb
        # after shld/shrd read `_flags` (difftest against Unicorn).
        limit = "_c < 32u" if w == 32 else f"_c <= {w}u"
        carry = ""
        if self.needs_cf:
            bit = f"({w}u - _c)" if m == "shld" else "(_c - 1u)"
            carry = f" _cf = (int)((_o >> {bit}) & 1u);"
        # The result is computed once into _rr: the snapshot takes it rather
        # than reading a memory destination back after the store (_rmw_block).
        return ["{ uint32_t _c = (uint32_t)(%s) & 31u; if (_c && %s) {"
                " uint32_t _o = (uint32_t)(%s), _rr = %s;%s %s %s"
                " _fb = ((_o ^ _fa) >> %u) & 1u; } }  /* %s */"
                % (cnt, limit, dst, expr, carry, _fmt_operand_write(ops[0], "_rr"),
                   self._result_snapshot(ops, m, value="_rr"), w - 1, m)]

    def _lift_shld(self, insn, ops):
        return self._lift_double_shift(insn, ops, "shld")

    def _lift_shrd(self, insn, ops):
        return self._lift_double_shift(insn, ops, "shrd")

    def _lift_imul(self, insn, ops):
        nops = len(ops)
        if nops == 1:
            return self._lift_product(ops, signed=True)
        elif nops in (2, 3):
            # dst = dst * src, or dst = src * imm
            a, b = _fmt_operand_read(ops[nops - 2]), _fmt_operand_read(ops[nops - 1])
            sx = self._SNAP_SX.get(_operand_width(ops[0]) or 4, "(int32_t)")
            # CF = OF = "the product did not fit", in _fa -- and in _cf too
            # when the function reads the carry (an adc/sbb after the
            # imul read a stale _cf; difftest).
            carry = ["_cf = (int)_fa;"] if self.needs_cf else []
            return ([f"_fa = ((int64_t){sx}({a}) * (int64_t){sx}({b})"
                     f" != (int64_t){sx}((uint32_t)({a}) * (uint32_t)({b})));"]
                    + carry
                    + [_fmt_operand_write(ops[0], f"(uint32_t)((int32_t){a} * (int32_t){b})")])
        return self._unimplemented(insn, insn.mnemonic, " (imul: unexpected form)")

    def _lift_product(self, ops, signed):
        width = (_operand_width(ops[0]) or 4) * 8
        src = _fmt_operand_read(ops[0])
        narrow = f"{'int' if signed else 'uint'}{width}_t"
        wide = "int64_t" if signed else "uint64_t"
        overflow = (f"_r != ({wide})({narrow})_r" if signed
                    else f"(_r >> {width}) != 0")
        if width == 8:
            write = "SET_LO16(eax, _r);"
        elif width == 16:
            write = "SET_LO16(eax, _r); SET_LO16(edx, (uint64_t)_r >> 16);"
        else:
            write = "eax = (uint32_t)_r; edx = (uint32_t)((uint64_t)_r >> 32);"
        carry = " _cf = (int)_fa;" if self.needs_cf else ""
        return [f"{{ {wide} _r = ({wide})({narrow})eax * ({wide})({narrow})({src});",
                f"  _fa = ({overflow});{carry} {write} }}"]

    def _lift_muldiv(self, insn, ops, m):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: no operand)")
        src = _fmt_operand_read(ops[0])
        w = _operand_width(ops[0]) or 4
        if w == 1:
            # 8-bit forms work on AX: mul/imul AX = AL * r/m8; div/idiv
            # AL = AX / r/m8, AH = AX % r/m8. EDX untouched.
            if m == "mul":
                # CF = OF = (AH != 0): _lift_product publishes it in _fa,
                # where a jo/jb after the mul looks (difftest: it read a
                # stale _fa when this wrote only AX).
                return self._lift_product(ops, signed=False)
            if m == "div":
                return [f"{{ uint16_t _d = LO16(eax); uint8_t _s = (uint8_t)({src});",
                        f"  SET_LO8(eax, (uint8_t)(_d / _s)); SET_HI8(eax, (uint8_t)(_d % _s)); }}"]
            if m == "idiv":
                return [f"{{ int16_t _d = (int16_t)LO16(eax); int8_t _s = (int8_t)({src});",
                        f"  SET_LO8(eax, (uint8_t)(int8_t)(_d / _s)); SET_HI8(eax, (uint8_t)(int8_t)(_d % _s)); }}"]
        if w == 2:
            # 16-bit forms work on DX:AX.
            if m == "mul":
                return self._lift_product(ops, signed=False)   # CF = OF = (DX != 0)
            if m == "div":
                return [f"{{ uint32_t _d = ((uint32_t)LO16(edx) << 16) | LO16(eax); uint16_t _s = (uint16_t)({src});",
                        f"  SET_LO16(eax, (uint16_t)(_d / _s)); SET_LO16(edx, (uint16_t)(_d % _s)); }}"]
            if m == "idiv":
                return [f"{{ int32_t _d = (int32_t)(((uint32_t)LO16(edx) << 16) | LO16(eax)); int16_t _s = (int16_t)({src});",
                        f"  SET_LO16(eax, (uint16_t)(int16_t)(_d / _s)); SET_LO16(edx, (uint16_t)(int16_t)(_d % _s)); }}"]
        if m == "mul":
            return self._lift_product(ops, signed=False)
        # The divisor is read once, before eax is written: reading it again
        # for the remainder gave `div eax` the wrong remainder and made
        # `div [eax+8]` read through the new quotient (upstream b4271776f).
        elif m == "div":
            return [
                f"{{ uint64_t _dividend = ((uint64_t)edx << 32) | eax;"
                f" uint32_t _dv = (uint32_t)({src});",
                "  eax = (uint32_t)(_dividend / _dv);",
                "  edx = (uint32_t)(_dividend % _dv); }"
            ]
        elif m == "idiv":
            return [
                f"{{ int64_t _dividend = ((int64_t)(int32_t)edx << 32) | eax;"
                f" int32_t _dv = (int32_t)({src});",
                "  eax = (uint32_t)((int32_t)(_dividend / _dv));",
                "  edx = (uint32_t)((int32_t)(_dividend % _dv)); }"
            ]
        return self._unimplemented(insn, insn.mnemonic, f" ({m}: unhandled)")

    @staticmethod
    def _zero_count(ops):
        """A shift or rotate by an immediate whose masked count is 0: the
        operand and every flag are left alone (SDM SAL/SAR/SHL/SHR, ROL/ROR).
        Lifted as a result setter it published a result the flags of the
        instruction before were then read from (difftest)."""
        return (len(ops) >= 2 and ops[1].type == "imm"
                and (ops[1].imm & 31) == 0)

    def _lift_shift(self, insn, ops, c_op):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" (shift: bad operands)")
        if self._zero_count(ops):
            return [f"(void)0; /* {insn.mnemonic} by 0: no effect */"]
        dst = _fmt_operand_read(ops[0])
        cnt = f"(({_fmt_operand_read(ops[1])}) & 31u)"
        expr = f"(uint32_t)({dst}) {c_op} {cnt}"
        decls = result = None
        if ops[0].type == "mem":
            # Read once; the snapshot takes the computed value (_rmw_block).
            decls = f"uint32_t _rd = {dst}, _rr = (uint32_t)(_rd) {c_op} {cnt};"
            dst, expr, result = "_rd", "_rr", "_rr"
        out, snap = self._shift_count_guard(
            ops, cnt, self._result_snapshot(ops, "shift", value=result))
        if self.needs_cf:
            w = (_operand_width(ops[0]) or 4) * 8
            # Counts beyond a narrow operand have undefined CF, but the C
            # must stay defined. A masked zero preserves the incoming carry.
            bit = f"(({cnt}) - 1) & 31u" if c_op == ">>" else f"({w} - ({cnt})) & 31u"
            out.append(f"if ({cnt}) _cf = (int)(((uint32_t)({dst}) >> ({bit})) & 1u);")
        out.append(_fmt_operand_write(ops[0], expr))
        out.append(snap)
        return self._rmw_block(decls, out) if decls else out

    @staticmethod
    def _shift_count_guard(ops, cnt, snapshot):
        """([statements before the shift], the result snapshot to emit).

        x86 leaves every flag alone when a shift's masked count is 0. A count
        in a register is recorded in _shz before the write (`shl cl, cl`), the
        snapshot runs only when it was not zero, and the consumer answers
        from the setter before the shift then (the "__shift_cl" state in
        _make_condition). After MisterAlex95/Xrecomp 6500aa7c (MIT; NOTICE).
        """
        if ops[1].type == "imm":
            return [], snapshot
        return ([f"_shz = !{cnt}; /* a zero count keeps every flag */"],
                f"if (!_shz) {{ {snapshot} }}")

    def _lift_sar(self, insn, ops):
        """Arithmetic shift right, at the operand's own width.

        Two things have to be right that a bare "(int32_t)dst >> cnt" gets
        wrong.

        The cast must match the operand. Every narrow read arrives
        zero-extended - LO8/HI8/LO16 mask, and MEM8/MEM16 are unsigned - so
        casting an 8- or 16-bit operand to int32_t produces a positive number
        and the ">>" is a logical shift wearing an arithmetic cast. "sar al, 1"
        with al = 0x80 gave 0x40 where x86 gives 0xC0: a negative value halved
        into a positive one, which is how a fixed-point divide or a signed
        average goes quietly wrong without ever faulting. int8_t/int16_t
        promote to int before the shift, so a count at or above the operand
        width still sign-fills and stays well defined.

        The count must be masked to 5 bits, as x86 does for 8-, 16- and 32-bit
        operands. Unmasked, "sar eax, 33" asks C for a shift of 33 on a 32-bit
        type, which is undefined - the host may fold it to 33 & 31 and look
        correct, which is exactly why it cannot be left to chance.

        CF reads the sign-extended value too, not the raw operand. For a
        count below the operand width either spelling gives the same bit, but
        x86 keeps sign-filling past that width: "sar al, 31" on al = 0x80
        leaves CF = 1. Reading bit 30 of the zero-extended 0x80 gives 0, and
        reading it of the sign-extended 0xFFFFFF80 gives 1. It takes the count
        mask for the same reason the value does.
        """
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, " (sar: bad operands)")
        if self._zero_count(ops):
            return ["(void)0; /* sar by 0: no effect */"]
        dst = _fmt_operand_read(ops[0])
        cnt = f"(({_fmt_operand_read(ops[1])}) & 31u)"
        width = (_operand_width(ops[0]) or 4) * 8
        load = decls = result = None
        if ops[0].type == "mem":
            # Read once; the snapshot takes the computed value (_rmw_block).
            load, dst = dst, "_rd"
        signed = f"(int32_t)(int{width}_t)({dst})"
        expr = f"(uint32_t)(({signed}) >> {cnt})"
        if load:
            decls = f"uint32_t _rd = {load}, _rr = {expr};"
            expr = result = "_rr"
        out, snap = self._shift_count_guard(
            ops, cnt, self._result_snapshot(ops, "sar", value=result))
        if self.needs_cf:
            out.append(f"if ({cnt}) _cf = (int)(((uint32_t)({signed}) >> ((({cnt}) - 1) & 31u)) & 1);")
        out.append(_fmt_operand_write(ops[0], expr))
        out.append(snap)
        return self._rmw_block(decls, out) if decls else out

    def _lift_rotate_carry(self, insn, ops, m):
        """rcl/rcr: the carry flag is one of the bits being rotated.

        These were falling through to the TODO comment, which is a silent
        no-op. Where they appear is the compiler's own 64-bit divide:

            shr ecx, 1
            rcr ebx, 1        <- carries ecx's bit 0 into ebx's bit 31
            shr edx, 1
            rcr eax, 1
            or  ecx, ecx
            jnz ...

        That loop normalises a 128-bit pair down to something a 32-bit
        divide can take. With the rcr dropped the low halves never move, so
        the divisor and the dividend both go into the divide wrong -- and
        nothing says so.
        """
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: bad operands)")
        width = (_operand_width(ops[0]) or 4) * 8
        dst = _fmt_operand_read(ops[0])
        cnt = _fmt_operand_read(ops[1])
        left = 1 if m == "rcl" else 0
        write = _fmt_operand_write(ops[0], "_rcv")
        # OF for a count of 1 into _fb (see _lift_rotate): top bit XOR the
        # new CF after rcl, top bit XOR the bit below it after rcr.
        of = (f"(((_rcv >> {width - 1}) ^ (uint32_t)_cf) & 1u)" if left
              else f"(((_rcv >> {width - 1}) ^ (_rcv >> {width - 2})) & 1u)")
        return [
            f"{{ uint32_t _rcv = RC_ROT((uint32_t)({dst}), (unsigned)({cnt}),"
            f" &_cf, {width}, {left});",
            f"  {write} if (((unsigned)({cnt}) & 31u) != 0) _fb = {of}; }} /* {m} */",
        ]

    def _lift_rotate(self, insn, ops, m):
        """A rotate is at the OPERAND's width, not always at 32 bits.

        Every narrow read here arrives zero-extended, so ROL32/ROR32 on a byte
        rotated it inside a 32-bit word: the bits that should wrap around at
        bit 7 landed in bits 31..8 and were then discarded by the store. `ror
        al, 2` on 0x01 produced 0x00 where x86 gives 0x40 -- the operand's top
        bits silently deleted rather than rotated round.

        The count is masked to 5 bits by the hardware and only then reduced
        modulo the width, so `rol al, 16` is the identity and `rol ax, 31` is a
        rotate by 15. Both of those came back as 0 before.

        Same defect class as the `sar` width bug: a narrow operand evaluated at
        32 bits. That one was fixed; the rotates beside it were missed.
        """
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: bad operands)")
        dst = _fmt_operand_read(ops[0])
        cnt = _fmt_operand_read(ops[1])
        bits = (_operand_width(ops[0]) or 4) * 8
        suffix = {8: "8", 16: "16"}.get(bits, "32")
        func = ("ROL" if m == "rol" else "ROR") + suffix
        # CF is the bit that wrapped round: bit 0 of the result after rol,
        # the top bit after ror; a masked count of zero leaves it alone. It
        # was never written, so `rol; jc` fell back and `rol; adc` added the
        # carry of whatever came before (upstream #348, e91222552). Result
        # and count are taken once, before the write, so `rol cl, cl` and a
        # memory operand are each read one time.
        # OF, defined for a count of 1, goes to _fro: the top bit of the
        # result XOR CF after rol, XOR the bit below it after ror. A jo after
        # a rotate read `_flags` (difftest). Dead unless a jo/jno reads it.
        # Not _fb: the compare before the rotate still owns ZF/SF/PF, and
        # its snapshot is _fa/_fb (the "__rot" state, sweep L239).
        take = ("(_rv & 1u)" if m == "rol" else f"((_rv >> {bits - 1}) & 1u)")
        if m == "rol":
            of = f"(((_rv >> {bits - 1}) ^ _rv) & 1u)"
        else:
            of = f"(((_rv >> {bits - 1}) ^ (_rv >> {bits - 2})) & 1u)"
        carry = f" if (_rn) _cf = (int){take};" if self.needs_cf else ""
        return [f"{{ uint32_t _rn = (uint32_t)({cnt}) & 31u;"
                f" uint32_t _rv = (uint32_t){func}({dst}, _rn);",
                "  " + _fmt_operand_write(ops[0], "_rv"),
                f" {carry} if (_rn) _fro = {of}; }} /* {m} */"]

    # ── Compare / Test (standalone) ──

    # Sign-extending cast and mask per operand width, shared by the flag
    # snapshot below and by the arithmetic shift above.
    _SNAP_MASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}
    _SNAP_SX = {1: "(int8_t)", 2: "(int16_t)", 4: "(int32_t)"}

    def _snapshot_flags(self, insn, ops, kind):
        """Capture a cmp/test's operands where the comparison happens.

        The flags are consumed later by a jcc, which used to re-read the
        operands at that point. Two things go wrong with that. Anything
        between the two can change them - "cmp [esi+ecx*2], -1 / lea esi,
        [esi+ecx*2] / jne" re-read through the already-advanced esi and
        tested the wrong slot. And the comparison lost its width, so a
        16-bit "cmp word ptr [..], -1" became a compare against
        0xFFFFFFFF, which a 16-bit -1 (0xFFFF) never equals - the branch
        then went the same way every time.

        Snapshotting fixes both: operands are read once, at the right
        width, in both a zero- and a sign-extended form so the jcc can
        pick whichever its condition needs.
        """
        size = _operand_width(ops[0])
        if size is None:
            size = _operand_width(ops[1])          # e.g. cmp imm, reg
        if size not in self._SNAP_MASK:
            size = 4
        mask = self._SNAP_MASK[size]
        sx = self._SNAP_SX[size]
        lhs = _fmt_operand_read(ops[0])
        rhs = _fmt_operand_read(ops[1])
        what = (ops[0].expr_src if ops[0].type == "expr"
                else f"{kind} {lhs}, {rhs}")
        out = [
            f"_fa = (uint32_t)({lhs}) & {mask}; _fb = (uint32_t)({rhs}) & {mask};",
            f"_fas = (int32_t){sx}(_fa); _fbs = (int32_t){sx}(_fb);"
            f" /* {what} ({size*8}-bit) */",
        ]
        # A cmp sets the carry flag too, and sbb/adc/setc/rcl read it directly
        # rather than through _fa/_fb. Leaving CF alone here let those pick up
        # whatever an earlier instruction had left in it.
        #
        # MSVC's branchless tolower, in the _stricmp every Source string
        # compare goes through, is exactly that shape:
        #
        #     sub al, 0x41      ; CF = al < 'A'
        #     cmp al, 0x1A      ; CF = "is a letter"  <- the one sbb wants
        #     sbb cl, cl
        #     and cl, 0x20
        #     add al, cl        ; fold to lowercase
        #
        # With CF still coming from the sub, no uppercase letter was ever
        # folded and _stricmp quietly became strcmp.
        #
        # _fa and _fb are already masked to the operand width, so their
        # unsigned comparison is CF at that width.
        if self.needs_cf:
            zero_rhs = (ops[1].type == "imm" and not ops[1].imm)
            if kind == "cmp" and not zero_rhs:
                out.append("_cf = (int)(_fa < _fb);")
            else:
                # An unsigned value is never below zero, so a compare against
                # it cannot borrow -- which is also why `test X, X` normalises
                # onto this form without disturbing CF.
                out.append("_cf = 0; /* nothing borrows from zero */")
        return out

    def _lift_cmp(self, insn, ops):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, " (cmp: bad operands)")
        return self._snapshot_flags(insn, ops, "cmp")

    def _lift_test(self, insn, ops):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, " (test: bad operands)")
        kind, ops = normalise_zero_test("test", ops)
        return self._snapshot_flags(insn, ops, kind)

    # ── Control flow ──

    def _build_call_args(self, target_addr):
        """Build argument list for a function call based on ABI data."""
        abi_info = self.abi_db.get(target_addr, {})
        cc = abi_info.get("calling_convention", "cdecl")
        num_params = abi_info.get("estimated_params", 0)

        args = []
        if cc in ("thiscall", "thiscall_cdecl"):
            args.append("(void*)(uintptr_t)ecx")
        for i in range(num_params):
            args.append(f"0 /* a{i+1} */")
        return ", ".join(args)

    # SEH prolog/epilog addresses - these functions modify ebp for their
    # caller.  After calling __SEH_prolog, the caller must read back ebp
    # from g_seh_ebp.  Before returning, __SEH_prolog writes g_seh_ebp.
    #
    # Per-title addresses, detected from the binary by detect_seh_helpers()
    # and assigned to the instance. The class values are only a fallback for
    # callers that construct a Lifter without a function database.
    SEH_PROLOG = None
    SEH_PROLOGS = frozenset()
    SEH_HELPERS = frozenset()
    SEH_EPILOG = None

    # The CRT's setjmp/longjmp, detected by detect_setjmp_helpers().
    SETJMP_FN = None
    LONGJMP_FN = None

    def _lift_call(self, insn, ops):
        # x86 'call' pushes the address of the following instruction, then jumps.
        # Push that real guest address, not a placeholder: the value is visible
        # to the callee, and plenty of x86 code reads it. __SEH_prolog locates
        # its scope table through [esp], _alloca probes walk back to it, and the
        # `mov eax, [esp]` / `pop eax` idiom for "where was I called from" shows
        # up in any CRT. A zero there is silently wrong until something reads it.
        #
        # 'ret' still only does esp += 4 and returns -- it never consumes the
        # value -- so writing the true address costs nothing at the return side.
        ret_va = insn.end_address
        if insn.call_target:
            name = self._call_target_name(insn.call_target)
            lines = []
            # Re-publish this function's frame before every call, not just once
            # at `mov ebp, esp`. g_ebp is "the last frame established anywhere",
            # so a callee that sets up its own frame overwrites it and leaves it
            # stale on return. A frameless helper called afterwards then
            # inherits the wrong frame -- in Halo, sub_001E1BA0 called one
            # function, returned, then called the frameless sub_001DEC07, which
            # inherited a long-dead frame of ~0xA6 and wrote [ebp-0xa2] and
            # [ebp-0xa0] onto Xbox VA 4 and 6: exactly the fs:[4] corruption.
            # EBP is also a general register in frame-pointer-omitted code, so
            # its current local value is published even without a frame.
            if self.publishes_ebp:
                lines.append("g_ebp = ebp; /* frame stays current across calls */")
                lines.append("g_seh_ebp = ebp;")
            # Non-local jumps have to move the native stack, not just the
            # guest one. Every recompiled function is a real C function, so a
            # guest longjmp that only rewrites esp leaves the abandoned frames
            # sitting on the native stack: the resume point runs, returns, and
            # C unwinds straight back into frames the guest has already left,
            # which then keep executing against a stack pointer that moved. In
            # Wreckless that turned a correctly caught image-loader exception
            # into the decoder being re-entered with a garbage context, and
            # then an endless drain loop.
            #
            # So each guest jmp_buf gets a native one taken here, in the frame
            # that calls setjmp -- the only place a native setjmp is valid --
            # and the guest longjmp becomes a native longjmp back to it. The
            # frames unwind for real and execution resumes exactly where the
            # guest buffer says.
            #
            # Both keep the guest call as a fallback: a buffer armed by a
            # setjmp that was reached some other way has no native counterpart,
            # and the old behaviour is still better than ignoring the jump.
            if insn.call_target == self.SETJMP_FN:
                lines.append(
                    "{ int _sjv = setjmp(*recomp_setjmp_slot(MEM32(esp)));"
                    " if (_sjv) { ebp = g_seh_ebp; eax = (uint32_t)_sjv; }"
                    f" else {{ PUSH32(esp, 0x{ret_va:08X}u); {name}(); }} }}"
                    f" /* setjmp 0x{insn.call_target:08X} */")
            elif insn.call_target == self.LONGJMP_FN:
                lines.append(
                    "if (!recomp_guest_longjmp(MEM32(esp), MEM32(esp + 4)))"
                    f" {{ PUSH32(esp, 0x{ret_va:08X}u); {name}(); }}"
                    f" /* longjmp 0x{insn.call_target:08X} */")
            elif insn.call_target in self.manual_functions:
                # A function the project replaces by hand. recomp_lookup_manual
                # is consulted on indirect calls, and without this a direct
                # caller went straight to the generated body and bypassed the
                # replacement silently. Contributed in #15.
                cc_mark = (" /* caller cleans */"
                           if insn.address in self.caller_cleanup_sites else "")
                lines.append(
                    f"PUSH32(esp, 0x{ret_va:08X}u); "
                    f"RECOMP_ICALL_SAFE(0x{insn.call_target:08X}u, "
                    "_icall_esp); "
                    f"/* manual call 0x{insn.call_target:08X} */{cc_mark}")
            else:
                # Routed through RECOMP_ABI_CALL so -DRECOMP_ABI_CHECK covers
                # direct calls too. Without it the check sees only indirect
                # ones, and CRT and static-init paths -- where callee-saved
                # clobbers actually bite -- are almost entirely direct. Expands
                # to a plain call when the flag is off.
                lines.append(
                    f"PUSH32(esp, 0x{ret_va:08X}u); "
                    f"RECOMP_ABI_CALL(0x{insn.call_target:08X}u, {name}); "
                    f"/* call 0x{insn.call_target:08X} */")
            # esp immediately after the callee returns. A per-call delta is the
            # only way to attribute a leak to one callee rather than to the
            # function containing them all.
            if self.trace_exit_name:
                lines.append(
                    f'RECOMP_TRACE_ESP("{self.trace_exit_name}", '
                    f'"after call 0x{insn.call_target:08X}");')
            # The SEH helpers exchange the frame pointer with their caller
            # through g_seh_ebp, because ebp is a C local rather than a global.
            #
            # Publishing before the call is as necessary as reading back after.
            # __SEH_prolog stores the caller's ebp into the new frame, and
            # __SEH_epilog restores esp from it before popping ebx/esi/edi. With
            # only the read-back, g_seh_ebp still held whatever the last *nested*
            # SEH function left there, so the epilog unwound to the wrong frame
            # and restored the callee-saved registers from the wrong stack slots.
            #
            # That corrupts ebx/esi/edi across any SEH function that calls
            # another - which is most of them. In Halo it left esi holding a
            # stack address where the caller had just zeroed it, so an
            # "if (status < 0)" test against esi failed and XapiInitProcess
            # bailed to the dashboard.
            if insn.call_target in self.SEH_HELPERS:
                lines.insert(0, "g_seh_ebp = ebp; /* publish frame to SEH helper */")
                lines.append("ebp = g_seh_ebp; /* read back frame from SEH helper */")
            return lines
        elif len(ops) >= 1:
            target = _fmt_operand_read(ops[0])
            # Mark indirect calls for post-processing by _fixup_icall_esp_save
            #
            # The target is read into a local BEFORE the return-address push.
            # On real x86 the memory operand is computed before the push, so
            # emitting the push first shifts esp by four and every esp-relative
            # target -- `call dword ptr [esp+8]`, the shape MSVC gives a
            # callback invoked through a stack argument -- is read four bytes
            # low and dispatches through the wrong slot.
            site = insn.address
            publish = "g_ebp = ebp; g_seh_ebp = ebp; " if self.publishes_ebp else ""
            head = (publish + f"{{ uint32_t _icall_target = {target}; "
                    f"PUSH32(esp, 0x{ret_va:08X}u); ")
            fallback = (f"RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, "
                        f"0x{site:08X}u); }}")
            cc_mark = (" /* caller cleans */"
                       if site in self.caller_cleanup_sites else "")
            recorded = self.icall_site_targets.get(site)
            guards = [t for t in (recorded or [])
                      if t in self.func_db and t not in self.manual_functions]
            if recorded and 0 < len(recorded) <= 4 and len(guards) == len(recorded):
                arms = " else ".join(
                    f"if (_icall_target == 0x{t:08X}u) {{ RECOMP_ICALL_GUARD_HIT(); "
                    f"RECOMP_ABI_CALL(0x{t:08X}u, {self._call_target_name(t)}); }}"
                    for t in sorted(set(guards)))
                return [head + arms + " else { RECOMP_ICALL_GUARD_MISS(); "
                        + fallback + " }"
                        + f" /* indirect call, guarded {len(set(guards))} */"
                        + cc_mark]
            return [head + fallback + " /* indirect call */" + cc_mark]
        return self._unimplemented(insn, insn.mnemonic, " (call: no target)")

    def _lift_ret(self, insn, ops):
        # x86 'ret' pops return address from stack.
        # 'ret N' also pops N extra bytes (stdcall cleanup).
        # If this function IS __SEH_prolog or __SEH_epilog, bridge ebp
        # so the caller can read back the frame pointer.
        prefix = ""
        if self.publishes_ebp:
            prefix = "g_ebp = ebp; g_seh_ebp = ebp; "
        elif self.func_start in self.SEH_HELPERS:
            prefix = "g_seh_ebp = ebp; "
        # Exit trace, for functions that return with a register the caller
        # relied on holding something else. Entry tracing alone cannot show
        # that: it tells you what went in, never what came back. Emitted at the
        # ret, after the epilogue's pops, so the values are what the caller
        # actually receives.
        if self.trace_exit_name:
            prefix = (f'RECOMP_TRACE_EXIT("{self.trace_exit_name}", '
                      f'0x{self.func_start:08X}); ') + prefix
        # --force-return: hand the caller a constant instead of what the
        # body computed.
        #
        # Set at the ret rather than skipped at the entry, which matters:
        # the epilogue still runs, so esp is adjusted by the function's own
        # ret -- 4 for a cdecl, 4+n for a stdcall -- and nothing has to guess
        # the calling convention. The body's side effects still happen; only
        # the answer changes. Off at run time unless RECOMP_FORCE_RETURN is
        # set, so a build carrying it behaves normally by default.
        if self.force_return_value is not None:
            prefix = (f'if (g_force_return) eax = '
                      f'0x{self.force_return_value:X}U; ') + prefix

        if len(ops) >= 1 and ops[0].type == "imm":
            n = ops[0].imm
            return [f"{prefix}esp += {4 + n}; return; /* ret {n} */"]
        return [f"{prefix}esp += 4; return; /* ret */"]

    def _tail_pub(self):
        """What a tail jump publishes first. A tail jump is a return, so a
        function that uses ebp hands both g_ebp and g_seh_ebp back restored,
        as its ret does: the narrowed publishes (translator.py,
        _narrow_ebp_publishes) rely on a call leaving g_ebp as it found it.
        Only g_seh_ebp, as before, left a frame-owning function's own frame
        in g_ebp (Wreckless sub_000F7E34's `pop ebp; jmp`, found by
        --reg-verify, 2026-11-24)."""
        return ("g_ebp = ebp; g_seh_ebp = ebp; "
                if getattr(self, "publishes_ebp", False) else "g_seh_ebp = ebp; ")

    def _forced_tail(self, tail):
        """Apply --force-return to a tail jump.

        A tail call leaves through the target, not through a ret, so the
        assignment has to land after the call and before the return -- the
        target still runs, and the caller still gets the constant. Shin
        Megami Tensei: Nine's XMV "is the movie finished" query ends in
        exactly this shape, so without it the option would miss the function
        that motivated it.
        """
        if self.force_return_value is None:
            return tail
        return tail.replace(
            "; return;",
            f"; if (g_force_return) eax = 0x{self.force_return_value:X}U;"
            f" return;", 1)

    def _is_external_target(self, addr):
        """Check if a jump target is outside the current function."""
        return not (self.func_start <= addr < self.func_end)

    def _read_jump_table(self, table_va, max_entries=256):
        """Read 32-bit jump table entries from the XBE at a given VA.
        Returns list of target addresses. Stops when an entry is not a
        valid code address or max_entries is reached.

        Zero slots are holes, not the end of the table (upstream #397,
        NoRain211 d19ff3fea): MSVC splits one dispatch over two tables when
        several indices share an arm, and the second table has null slots
        where the first already routed those indices. Stopping at the first
        one dropped the live arms after it (DOA2U's lobby settings,
        0x002B3233). The emitted switch compares the loaded word against its
        arms, so a hole never becomes a target."""
        if not self.xbe_data:
            return []
        offset = va_to_file_offset(table_va)
        if offset is None:
            return []
        targets = []
        for i in range(max_entries):
            o = offset + i * 4
            if o + 4 > len(self.xbe_data):
                break
            val = struct.unpack_from('<I', self.xbe_data, o)[0]
            if val == 0:
                continue
            if not is_code_address(val):
                break
            targets.append(val)
        return targets

    def _analyze_switch_table(self, ops, insn_address=None):
        """Detect if an indirect jmp operand is an intra-function switch table.
        Pattern: jmp [reg*scale + table_base] or jmp [reg + table_base]
        Returns (targets: list[int]) if ALL table entries are within the current
        function, else empty list. insn_address, when given, looks up the
        jmp's bounds check (switch_guards) to size the table exactly."""
        if not ops or ops[0].type != "mem":
            return []
        op = ops[0]
        # Need a table base (displacement) and an index register
        if not op.mem_disp or not (op.mem_index or op.mem_base):
            return []
        table_va = op.mem_disp
        targets = self.jump_table_targets.get(table_va)
        guard = self.switch_guards.get(insn_address)
        if targets is None:
            targets = self._read_jump_table(
                table_va, max_entries=guard or 256)
        # Truncate at the first entry outside the function rather than
        # demanding that every entry be inside it.
        #
        # _read_jump_table stops at the first value that is not a plausible
        # code address, but a switch table is followed by ordinary code, and
        # the next function's bytes routinely read as a valid .text address --
        # so the read overruns the real table and picks up garbage. Requiring
        # ALL entries to be in range then threw the whole switch away because
        # of entries that were never part of it.
        #
        # A switch table's arms all land inside their own function, so the
        # first entry that does not is exactly where the table ends. On
        # Half-Life 2's CRT format parser (sub_005B9EB0) the table at
        # 0x005BA617 has 8 real arms followed by code; the old rule resolved
        # none of them, the indexed jump became an unresolvable indirect call,
        # and sprintf silently produced the wrong string.
        inside = self._leading_arms(targets)
        # Two arms is the smallest thing worth calling a switch; one is more
        # likely a coincidence than a jump table -- unless a null slot ends
        # the table right after it. DOA2U's record lookup (0x00292970)
        # dispatches through a byte index table into [0x002929B2, 0]; lifted
        # as an indirect tail jump, its one live arm was unreachable.
        # The lone arm must be slot 0 itself now that holes are skipped:
        # zeros ahead of one code word are too weak to call a switch, and a
        # neighbour's table after zero padding is cut by _leading_arms.
        if len(inside) >= 2 or (
                len(inside) == 1 and
                self._table_word(table_va) == inside[0] and
                (guard == 1 or self._table_word(table_va + 4) == 0)):
            return inside
        if table_va in self.jump_table_targets:
            # A census entry is authoritative (see _authoritative_jump_tables);
            # never rediscover arms it rejected.
            return []
        if guard:
            # The unsigned bounds check proves the index is 0..count-1, so
            # the arms start at the displacement; none sit beside it.
            return []
        # The displacement is not always where the table starts. MSVC's CRT
        # memcpy/memmove dispatch their lead and trail bytes with
        #
        #     and  eax, 3              ; 1..3, never 0 on this path
        #     jmp  [eax*4 + LeadUpVec - 4]
        #
        #     sub  ecx, 4              ; -4..-1 when fewer than 4 dwords left
        #     jmp  [ecx*4 + TrailUpVec + 16]
        #
        # so slot 0 is the previous instruction's bytes, or the arms all sit
        # below the base. Both escaped as unresolvable indirect tail jumps,
        # and an unaligned memcpy returned without copying. The emitted
        # switch compares the loaded value against its arms rather than
        # indexing, so only the set of arms matters, not where index 0 is.
        skipped = self._leading_arms(self._read_jump_table(table_va + 4))
        if len(skipped) >= 2:
            return skipped
        below = self._leading_arms(self._read_jump_table_backward(table_va - 4))
        if len(below) >= 2:
            # Slot 0 belongs to this table too when it is an arm. memcpy's
            #
            #     neg  ecx                 ; 0..-7
            #     jmp  [ecx*4 + UnwindVec]
            #
            # indexes from the base downward, so ecx == 0 lands on the base
            # entry itself. Dropping it sent every copy with that remainder
            # to an unresolvable tail jump: memcpy returned early, skipping
            # its trailing bytes and its pop esi / pop edi epilogue.
            return below + inside
        return []

    def _table_word(self, va):
        """The 32-bit word at va in the XBE, or None outside the image."""
        offset = va_to_file_offset(va) if self.xbe_data else None
        if offset is None or offset + 4 > len(self.xbe_data):
            return None
        return struct.unpack_from('<I', self.xbe_data, offset)[0]

    def _leading_arms(self, targets):
        """Entries up to the first one outside the current function."""
        inside = []
        for target in targets:
            if not (self.func_start <= target < self.func_end):
                break
            inside.append(target)
        return inside

    def _read_jump_table_backward(self, last_va, max_entries=256):
        """Like _read_jump_table, reading downward from last_va."""
        targets = []
        for i in range(max_entries):
            got = self._read_jump_table(last_va - i * 4, max_entries=1)
            if not got:
                break
            targets.append(got[0])
        return targets

    def _lift_jmp(self, insn, ops):
        if insn.jump_target:
            if self._is_external_target(insn.jump_target):
                # Tail call - no return address push (reuses current frame's)
                # Bridge ebp so the target function can inherit our frame pointer.
                if insn.jump_target in self.manual_functions:
                    tail = (
                        f"g_seh_ebp = ebp; "
                        f"RECOMP_ITAIL(0x{insn.jump_target:08X}u); return; "
                        f"/* manual tail jmp 0x{insn.jump_target:08X} */"
                    )
                    if self.trace_exit_name:
                        return [
                            f'RECOMP_TRACE_ESP("{self.trace_exit_name}", '
                            f'"tail 0x{insn.jump_target:08X}");',
                            tail,
                        ]
                    return [self._forced_tail(tail)]
                name = self._call_target_name(insn.jump_target)
                tail = (f"{self._tail_pub()}{name}(); return; "
                        f"/* tail jmp 0x{insn.jump_target:08X} */")
                if self.trace_exit_name:
                    # Tag the exit so a trace says which one was taken. A
                    # function whose paths all look individually balanced can
                    # still leak, and knowing the path is the difference
                    # between measuring and guessing.
                    return [f'RECOMP_TRACE_ESP("{self.trace_exit_name}", '
                            f'"tail 0x{insn.jump_target:08X}");', tail]
                return [self._forced_tail(tail)]
            return [f"goto loc_{insn.jump_target:08X};"]
        elif len(ops) >= 1:
            # Detect intra-function switch tables (computed gotos)
            switch_targets = self._analyze_switch_table(ops, insn.address)
            if switch_targets:
                target_expr = _fmt_operand_read(ops[0])
                unique_targets = sorted(set(switch_targets))
                lines = [f"{{ uint32_t _jt = {target_expr}; /* switch: {len(switch_targets)} entries, {len(unique_targets)} targets */"]
                for t in unique_targets:
                    lines.append(f"if (_jt == 0x{t:08X}u) goto loc_{t:08X};")
                lines.append(f"{self._tail_pub()}{self._itail('_jt')} return; }}")
                return lines
            # `jmp <reg>` where the register was loaded with an address
            # inside this same function: a hand-written continuation chain,
            # not a call. The XMV YUV-to-RGB converter in Half-Life 2's
            # loader is built this way -- four blocks that each do
            # `mov ebx, <next>; jmp <shared tail>`, and the shared tail ends
            # `jmp ebx`. Treated as an indirect tail call it resolved to
            # nothing, so the shared tail never came back and the function's
            # epilogue never ran: every call leaked 0x2C bytes of guest stack
            # and the converter wrote past its surface until it walked out of
            # the tiled aperture, 144 MB later.
            #
            # The targets are labels in this function, so this is a goto, and
            # the same shape the memory-operand switch above emits.
            if ops[0].type == "reg" and self.imm_code_refs:
                inside = sorted(t for t in self.imm_code_refs
                                if self.func_start <= t < self.func_end)
                if inside:
                    target_expr = _fmt_operand_read(ops[0])
                    lines = [f"{{ uint32_t _jt = {target_expr};"
                             f" /* intra-function indirect jmp:"
                             f" {len(inside)} targets */"]
                    for t in inside:
                        lines.append(f"if (_jt == 0x{t:08X}u) goto loc_{t:08X};")
                    lines.append(self._tail_pub() + self._itail("_jt") + " return; }")
                    return lines
            target = _fmt_operand_read(ops[0])
            return [self._forced_tail(
                f"{self._tail_pub()}{self._itail(target)} return;"
                f" /* indirect tail jmp */")]
        return self._unimplemented(insn, insn.mnemonic, " (jmp: no target)")

    def _itail(self, target):
        """The dispatch of an indirect tail jmp through `target`.

        A target that cannot run (not translated, not code) returns to the
        caller in place of the jumper, so it must pop what the jumper's own
        `ret N` pops: the target runs on the jumper's frame and would have.
        RECOMP_ITAIL pops the return address only, which left a stdcall's
        arguments on the guest stack (a vtable thunk `jmp [eax+0x38]` beside
        its own `ret 0x18` moved its caller's esp 24 bytes at every miss).
        With no ret, or rets that disagree (ret_cleanup None), nothing says
        what the target would have popped and the old cleanup stays. After
        MisterAlex95/Xrecomp 16f5deb2 (MIT; NOTICE).
        """
        n = self.ret_cleanup
        if n:
            return f"RECOMP_ITAIL_RET({target}, {n}u);"
        return f"RECOMP_ITAIL({target});"

    def _lift_jcc(self, insn):
        """Standalone conditional jump (no flag-setter tracked)."""
        target = insn.jump_target
        jcc = insn.mnemonic

        # jecxz/jcxz: jump if ecx/cx is zero (not flag-based)
        if jcc in ("jecxz", "jcxz"):
            cond = "ecx == 0" if jcc == "jecxz" else "LO16(ecx) == 0"
            if target:
                if self._is_external_target(target):
                    name = self._call_target_name(target)
                    return [f"if ({cond}) {{ {self._tail_pub()}{name}(); return; }} /* {jcc} */"]
                return [f"if ({cond}) goto loc_{target:08X}; /* {jcc} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({jcc} - no target)")

        if jcc in LOOP_JUMPS:
            return self._lift_loop(insn)

        cond_info = COND_MAP.get(jcc)
        desc = cond_info[2] if cond_info else jcc

        # Flag tracking resets at a block boundary, because which predecessor
        # arrives is not known here. _cf survives it: it is a real variable
        # holding the carry, so a jb/jae landing on a label still reads the
        # right bit while the generic _flags fallback -- which nothing ever
        # assigns -- is silently always false. The XCompress bit reader jumps
        # into the middle of its refill exactly this way.
        cond = "_flags"
        if self.needs_cf:
            if jcc in ("jb", "jnae", "jc"):
                cond = "_cf"
            elif jcc in ("jae", "jnb", "jnc"):
                cond = "!_cf"

        if target:
            if self._is_external_target(target):
                name = self._call_target_name(target)
                return [f"if ({cond} /* {jcc}: {desc} */) {{ {self._tail_pub()}{name}(); return; }}"]
            return [f"if ({cond} /* {jcc}: {desc} */) goto loc_{target:08X};"]
        return self._unimplemented(insn, insn.mnemonic, f" ({jcc}: {desc} - no target)")

    # ── SETcc / CMOVcc ──

    def _lift_loop(self, insn, zf_expr=None):
        """LOOP/LOOPE/LOOPNE: count ECX down, branch while it is non-zero.

        These reached the generic jcc path, which has no idea ECX is the
        counter. It dropped the decrement entirely and emitted the `_flags`
        fallback -- a variable nothing assigns -- so the back edge compiled
        as never taken and the loop body ran exactly once.

        LOOPE/LOOPNE also test ZF. ``zf_expr`` carries that condition when a
        tracked instruction set the flags; without one, keep the existing
        never-taken fallback rather than inventing a termination condition.
        """
        jcc = insn.mnemonic
        stmts = [f"ecx -= 1; /* {jcc}: count down */"]
        if jcc == "loop":
            cond, desc = "ecx != 0", "ecx is non-zero"
        else:
            cond = f"(ecx != 0) && ({zf_expr or '_flags'})"
            desc = ("ecx is non-zero and zero flag set" if jcc == "loope"
                    else "ecx is non-zero and zero flag clear")
        target = insn.jump_target
        if target is None:
            stmts.append(f"/* {jcc}: {desc} - no target */")
            return stmts
        stmts.append(_emit_cond_goto(cond, jcc, desc, target, self))
        return stmts

    def _lift_setcc(self, insn, ops, m):
        if len(ops) < 1:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: no operand)")
        return [_fmt_operand_write(ops[0], f"_flags /* {m} */")]

    def _lift_cmovcc(self, insn, ops, m):
        if len(ops) < 2:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: bad operands)")
        src = _fmt_operand_read(ops[1])
        return [f"if (_flags /* {m} */) {_fmt_operand_write(ops[0], src)}"]

    # ── String operations ──

    def _lift_rep_movs(self, size, m):
        """Forward non-overlapping copies of plain memory go through memcpy;
        overlap, DF=1 and anything reaching the device windows copy one
        element at a time through MEMn (see _lift_rep_string)."""
        mem = f"MEM{size * 8}"
        return [
            "{ uint64_t _n = (uint64_t)ecx * %du;" % size,
            "if (!g_df && (uint64_t)esi + _n <= 0xFD000000u"
            " && (uint64_t)edi + _n <= 0xFD000000u) {",
            "  uint8_t *_d = (uint8_t*)XBOX_PTR(edi), *_s = (uint8_t*)XBOX_PTR(esi);",
            "  if ((uint64_t)edi + _n <= esi || (uint64_t)esi + _n <= edi)"
            " memcpy(_d, _s, (size_t)_n);",
            f"  else {{ uint32_t _i; for (_i = 0; _i < ecx; _i++)"
            f" {mem}(edi + _i*{size}u) = {mem}(esi + _i*{size}u); }}",
            f"  esi += ecx * {size}u; edi += ecx * {size}u; }}",
            f"else {{ uint32_t _i; int32_t _st = RECOMP_DF_STEP({size});",
            f"  for (_i = 0; _i < ecx; _i++) {mem}(edi + _i*_st) = {mem}(esi + _i*_st);",
            "  esi += ecx * _st; edi += ecx * _st; }",
            f"ecx = 0; }} /* {m} */",
        ]

    def _lift_rep_stos(self, size, m):
        """Forward fills of plain memory go through a host pointer; the rest
        is the element loop (see _lift_rep_string).

        eax, ecx and edi are thread-local globals that the guest stores may
        alias as far as the compiler knows, so a loop over them reloads all
        three on every element. Copied into locals first, the fast arm
        vectorises for any fill value, not just a repeated byte (6139ac60).
        rep stosd/stosw were always the element loop before; rep stosb was a
        memset with no range check.
        """
        bits = size * 8
        value = {1: "LO8(eax)", 2: "LO16(eax)", 4: "eax"}[size]
        if size == 1:
            fill = "  memset((void*)XBOX_PTR(_e), _v, _c);"
        else:
            fill = (f"  {{ uint{bits}_t *_p = (uint{bits}_t*)XBOX_PTR(_e); uint32_t _i;"
                    " for (_i = 0; _i < _c; _i++) _p[_i] = _v; }")
        return [
            f"{{ uint32_t _c = ecx, _e = edi; uint{bits}_t _v = {value};",
            f"if (!g_df && (uint64_t)_e + (uint64_t)_c * {size}u <= 0xFD000000u) {{",
            fill,
            f"  edi = _e + _c * {size}u; }}",
            f"else {{ uint32_t _i; int32_t _st = RECOMP_DF_STEP({size});",
            f"  for (_i = 0; _i < _c; _i++) MEM{bits}(_e + _i*_st) = _v;",
            "  edi = _e + _c * _st; }",
            f"ecx = 0; }} /* {m} */",
        ]

    def _lift_rep_string(self, insn, m):
        # Every one of these steps by RECOMP_DF_STEP(size) rather than a
        # literal, because EFLAGS.DF decides the direction and the block
        # forms (memcpy/memset) are only valid forwards. See g_df in
        # recomp_types.h for what a missing direction flag actually costs.
        # Forward "rep movs" is NOT memcpy. The hardware copies one element at
        # a time, so when the ranges overlap with the destination ahead of the
        # source the copy reads bytes it has already written and the pattern
        # propagates -- which is exactly how every LZ decompressor emits a run:
        # a match of distance 1 and length N repeats one byte N times. memcpy
        # is undefined on overlap, and a vectorised one reads ahead and writes
        # the pre-copy bytes, so runs come out wrong while everything else
        # looks fine.
        #
        # Half-Life 2's disc archives decompressed to exactly the right length
        # with 165,448 wrong bytes in them, spread over 352 of 26,530 blocks:
        # every difference a zero where a repeated byte belonged. The backward
        # (DF=1) path was already an explicit loop and was already correct;
        # only the common direction took the shortcut.
        #
        # memcpy is still used when the ranges provably do not overlap, which
        # is the overwhelming majority of calls.
        #
        # Neither block form may touch the device windows (0xFD000000 up:
        # NV2A, APU, USB, flash). They are serviced by a fault handler that
        # decodes ordinary moves in generated code; a libc memcpy/memset
        # that faults there cannot be decoded, and the process dies (JSRF's
        # DirectSound: rep movsd from the APU's GP window at 0xFE830200). So
        # the fast arm takes only ranges that end at or below 0xFD000000,
        # checked in 64 bits so a wrapping range fails too; everything else
        # goes an element at a time through MEMn, at the instruction's own
        # width, where the handler sees each access (upstream 5e1d2ed6
        # vyanhursky, 13d515db BearddOddity, 484887b8/53647470 danillogical,
        # 6139ac60 apexJCL; MIT).
        if "movsb" in m:
            return self._lift_rep_movs(1, m)
        if "movsd" in m:
            return self._lift_rep_movs(4, m)
        if "movsw" in m:
            return self._lift_rep_movs(2, m)
        if "stosb" in m:
            return self._lift_rep_stos(1, m)
        if "stosd" in m:
            return self._lift_rep_stos(4, m)
        if "stosw" in m:
            return self._lift_rep_stos(2, m)
        if "cmpsb" in m:
            return self._rep_compare(m, "MEM8(esi)", "MEM8(edi)", 1, True)
        if "scasb" in m:
            return self._rep_compare(m, "LO8(eax)", "MEM8(edi)", 1, False)
        # The word and dword forms, same shape as the byte forms above. They
        # used to be a bare comment: nothing compared, esi/edi never advanced,
        # and the flags kept whatever the previous instruction left, so the jcc
        # reading them went wherever that pointed. D3DX compares two 1 KB
        # palettes with `repe cmpsd` before deciding whether a surface copy is
        # legal, and as a no-op that always answered "identical".
        if "cmpsw" in m or "cmpsd" in m:
            wide = "cmpsd" in m
            step, acc = (4, "MEM32") if wide else (2, "MEM16")
            return self._rep_compare(m, f"{acc}(esi)", f"{acc}(edi)", step,
                                     True)
        if "scasw" in m or "scasd" in m:
            wide = "scasd" in m
            step, acc = (4, "MEM32") if wide else (2, "MEM16")
            value = "eax" if wide else "LO16(eax)"
            return self._rep_compare(m, value, f"{acc}(edi)", step, False)
        if "lodsb" in m:
            return ["while (ecx) { SET_LO8(eax, MEM8(esi)); esi += RECOMP_DF_STEP(1); ecx--; } /* rep lodsb */"]
        if "lodsw" in m:
            return ["while (ecx) { SET_LO16(eax, MEM16(esi)); esi += RECOMP_DF_STEP(2); ecx--; } /* rep lodsw */"]
        if "lodsd" in m:
            return ["while (ecx) { eax = MEM32(esi); esi += RECOMP_DF_STEP(4); ecx--; } /* rep lodsd */"]
        # Anything else -- rep ins*/outs* (port block transfers), a rep
        # prefix on something that is not a string op -- has no translation.
        # A bare comment here made it vanish without a trace; the marker at
        # least says, at run time, that it was reached.
        return self._unimplemented(insn, m)

    def _rep_compare(self, m, first, second, step, uses_esi):
        """REPE/REPNE CMPS and SCAS: compare element by element.

        `_flags` holds ZF of the last comparison, which is all je/jne/sete
        ask. CF matters too wherever the function reads it: MSVC's memcmp
        and basic_string::compare finish a mismatch with
        `sbb eax, eax; sbb eax, -1`, which turns CF -- "the first differing
        element of the first operand is below the second's" -- into -1 or
        +1. Nothing wrote _cf here, so the sbb read whatever the last add or
        xor left, and JSRF's string compare (sub_00179AE0, after
        `xor eax, eax`: CF 0) answered +1 for every mismatch, "less" never.
        The comparison is unsigned at the element's width, as the hardware
        does it: cmps compares [esi] with [edi], scas the accumulator with
        [edi].

        A zero count leaves the flags as they were. _cf does that by itself
        (only an iteration writes it); for _flags, lift_basic_block loads
        the incoming ZF before this loop when a tracked setter provides it.
        """
        continue_on_equal = "repne" not in m and "repnz" not in m
        stop_condition = "!_flags" if continue_on_equal else "_flags"
        advance = ("esi += _st; edi += _st; ecx--;" if uses_esi
                   else "edi += _st; ecx--;")
        # Each element is read once into a local of its own width: MEMn is a
        # volatile access, so `_flags = (MEM8(esi) == MEM8(edi))` and a `_cf`
        # beside it read memory twice per iteration, and an element that
        # changed in between (a device buffer, another thread) gave ZF and
        # CF from two different values (after MisterAlex95/Xrecomp 5c936f3b,
        # MIT; NOTICE).
        elem = {1: "uint8_t", 2: "uint16_t"}.get(step, "uint32_t")
        lines = [
            f"{{ int32_t _st = RECOMP_DF_STEP({step});",
            "while (ecx != 0) {",
            f"    {elem} _ea = ({elem})({first}), _eb = ({elem})({second});",
            "    _flags = (_ea == _eb);",
        ]
        if self.needs_cf:
            lines.append("    _cf = (_ea < _eb);")
        lines += [
            f"    {advance}",
            f"    if ({stop_condition}) break;",
            f"}} }} /* {m} */",
        ]
        return lines

    def _lift_string_op(self, insn, m):
        # Unprefixed forms; direction still comes from EFLAGS.DF.
        if m == "movsb":
            return ["MEM8(edi) = MEM8(esi); esi += RECOMP_DF_STEP(1);"
                    " edi += RECOMP_DF_STEP(1); /* movsb */"]
        if m == "movsd":
            return ["MEM32(edi) = MEM32(esi); esi += RECOMP_DF_STEP(4);"
                    " edi += RECOMP_DF_STEP(4); /* movsd */"]
        if m == "stosb":
            return ["MEM8(edi) = LO8(eax); edi += RECOMP_DF_STEP(1); /* stosb */"]
        if m == "stosd":
            return ["MEM32(edi) = eax; edi += RECOMP_DF_STEP(4); /* stosd */"]
        if m == "lodsb":
            return ["SET_LO8(eax, MEM8(esi)); esi += RECOMP_DF_STEP(1); /* lodsb */"]
        if m == "lodsd":
            return ["eax = MEM32(esi); esi += RECOMP_DF_STEP(4); /* lodsd */"]
        if m == "movsw":
            return ["MEM16(edi) = MEM16(esi); esi += RECOMP_DF_STEP(2);"
                    " edi += RECOMP_DF_STEP(2); /* movsw */"]
        if m == "stosw":
            return ["MEM16(edi) = LO16(eax); edi += RECOMP_DF_STEP(2); /* stosw */"]
        if m == "lodsw":
            return ["SET_LO16(eax, MEM16(esi)); esi += RECOMP_DF_STEP(2); /* lodsw */"]
        return self._unimplemented(insn, insn.mnemonic, f" ({m})")

    # ── FPU (x87) ──

    # ── SSE (scalar/packed float) ──


    # ── MMX ──────────────────────────────────────────────────────
    #
    # Pentium III, so MMX is fair game and every XDK codec uses it. These were
    # all TODO comments, which is a silent no-op leaving the destination
    # holding its previous value -- a decoder written this way emits the last
    # frame, or garbage, and never says why.
    #
    # mm0..mm7 alias the x87 stack on hardware; they do not here. A title that
    # mixes the two issues emms between, and emms is a no-op for us, so the
    # aliasing buys nothing and would cost the separate x87 model.
    _MMX_BINARY = {
        "paddb": "MMX_PADDB", "paddw": "MMX_PADDW", "paddd": "MMX_PADDD",
        "paddq": "MMX_PADDQ",
        "psubb": "MMX_PSUBB", "psubw": "MMX_PSUBW", "psubd": "MMX_PSUBD",
        "psubq": "MMX_PSUBQ",
        "paddsb": "MMX_PADDSB", "paddsw": "MMX_PADDSW",
        "psubsb": "MMX_PSUBSB", "psubsw": "MMX_PSUBSW",
        "paddusb": "MMX_PADDUSB", "psubusb": "MMX_PSUBUSB",
        "paddusw": "MMX_PADDUSW", "psubusw": "MMX_PSUBUSW",
        "pmullw": "MMX_PMULLW", "pmulhw": "MMX_PMULHW",
        "pmaddwd": "MMX_PMADDWD",
        "pavgb": "MMX_PAVGB", "pavgw": "MMX_PAVGW",
        "pminsw": "MMX_PMINSW", "pmaxsw": "MMX_PMAXSW",
        # The Pentium III's other SSE-integer ops on mm registers (upstream
        # #350, Jawschamp a35054843, MIT); RECOMP_UNIMPL before.
        "pminub": "MMX_PMINUB", "pmaxub": "MMX_PMAXUB",
        "pmulhuw": "MMX_PMULHUW",
        "pmuludq": "MMX_PMULUDQ",
        "pcmpeqb": "MMX_PCMPEQB", "pcmpeqw": "MMX_PCMPEQW",
        "pcmpeqd": "MMX_PCMPEQD",
        "pcmpgtb": "MMX_PCMPGTB", "pcmpgtw": "MMX_PCMPGTW",
        "pcmpgtd": "MMX_PCMPGTD",
        "punpcklbw": "MMX_PUNPCKLBW", "punpckhbw": "MMX_PUNPCKHBW",
        "punpcklwd": "MMX_PUNPCKLWD", "punpckhwd": "MMX_PUNPCKHWD",
        "punpckldq": "MMX_PUNPCKLDQ", "punpckhdq": "MMX_PUNPCKHDQ",
        "packsswb": "MMX_PACKSSWB", "packuswb": "MMX_PACKUSWB",
        "packssdw": "MMX_PACKSSDW",
        "psadbw": "MMX_PSADBW",
        "pand": "MMX_PAND", "pandn": "MMX_PANDN",
        "por": "MMX_POR", "pxor": "MMX_PXOR",
    }
    _XMM_INT_BINARY = {
        "paddb": "XMM_PADDB", "paddw": "XMM_PADDW",
        "paddd": "XMM_PADDD", "paddq": "XMM_PADDQ",
        "psubb": "XMM_PSUBB", "psubw": "XMM_PSUBW",
        "psubd": "XMM_PSUBD", "psubq": "XMM_PSUBQ",
        "paddsb": "XMM_PADDSB", "paddsw": "XMM_PADDSW",
        "psubsb": "XMM_PSUBSB", "psubsw": "XMM_PSUBSW",
        "paddusb": "XMM_PADDUSB", "psubusb": "XMM_PSUBUSB",
        "paddusw": "XMM_PADDUSW", "psubusw": "XMM_PSUBUSW",
        "pmullw": "XMM_PMULLW", "pmulhw": "XMM_PMULHW",
        "pmulhuw": "XMM_PMULHUW", "pmuludq": "XMM_PMULUDQ",
        "pmaddwd": "XMM_PMADDWD",
        "pavgb": "XMM_PAVGB", "pavgw": "XMM_PAVGW",
        "pminsw": "XMM_PMINSW", "pmaxsw": "XMM_PMAXSW",
        "pminub": "XMM_PMINUB", "pmaxub": "XMM_PMAXUB",
        "psadbw": "XMM_PSADBW",
        "pcmpeqb": "XMM_PCMPEQB", "pcmpeqw": "XMM_PCMPEQW",
        "pcmpeqd": "XMM_PCMPEQD",
        "pcmpgtb": "XMM_PCMPGTB", "pcmpgtw": "XMM_PCMPGTW",
    }
    _MMX_SHIFT = {
        "psllw": "MMX_PSLLW", "psrlw": "MMX_PSRLW", "psraw": "MMX_PSRAW",
        "pslld": "MMX_PSLLD", "psrld": "MMX_PSRLD", "psrad": "MMX_PSRAD",
        "psllq": "MMX_PSLLQ", "psrlq": "MMX_PSRLQ",
    }

    def _lift_mmx(self, insn, m, ops):
        """MMX, when at least one operand is an mm register."""
        def is_mm(op):
            return (op.type == "reg" and op.reg
                    and op.reg.startswith("mm") and not op.reg.startswith("xmm"))

        def src(op):
            if is_mm(op):
                return op.reg
            if op.type == "mem":
                return f"MMX_MEM({_fmt_mem(op)})"
            if op.type == "reg":
                return f"MMX_FROM32({op.reg})"
            return None

        if not ops:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: no operands)")

        # emms/femms: only the x87 tag word, which is not modelled.
        if m in ("emms", "femms"):
            # A real statement, not a comment: this instruction genuinely has
            # no effect in this model, and the conformance suite treats a
            # comment-only lift as a silently dropped instruction -- which is
            # exactly the signal that must stay meaningful for the ones that
            # really are missing.
            return [f"(void)0; /* {m}: mm/x87 aliasing is not modelled */"]

        dst = ops[0]

        if m in self._MMX_BINARY and len(ops) >= 2:
            a, b = src(dst), src(ops[1])
            if a is None or b is None:
                return self._unimplemented(insn, m)
            if is_mm(dst):
                return [f"{dst.reg} = {self._MMX_BINARY[m]}({a}, {b}); /* {m} */"]
            return self._unimplemented(insn, m, " (dst not mm)")

        if m in self._MMX_SHIFT and len(ops) >= 2 and is_mm(dst):
            count = ops[1]
            if count.type == "imm":
                cnt = f"{count.imm & 0xFF}u"
            elif is_mm(count):
                cnt = f"{count.reg}.q"
            elif count.type == "mem":
                cnt = f"MMX_MEM({_fmt_mem(count)}).q"
            else:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = {self._MMX_SHIFT[m]}({dst.reg}, {cnt}); /* {m} */"]

        # cvtpi2ps: the other direction -- two dwords in, two singles out,
        # into the LOW half of an xmm whose upper lanes are preserved. The
        # destination is an xmm and the source an mm register or m64, so
        # neither goes through the mm paths above and it fell through to a
        # TODO comment: in Half-Life 2's loader that silently deleted every
        # integer-to-float step of the XMV YUV-to-RGB converter, which then
        # ran its whole float pipeline on stale registers and painted every
        # frame of the intro solid red.
        if m == "cvtpi2ps" and len(ops) >= 2 and dst.type == "reg" \
                and dst.reg and dst.reg.startswith("xmm"):
            s_op = ops[1]
            if s_op.type == "reg" and s_op.reg and s_op.reg.startswith("mm"):
                a = s_op.reg
            elif s_op.type == "mem":
                a = f"MMX_MEM({_fmt_mem(s_op)})"
            else:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = XMM_FROM_PI({dst.reg}, {a}); /* cvtpi2ps */"]

        if m == "cvtpi2pd" and len(ops) >= 2 and dst.type == "reg" \
                and dst.reg and dst.reg.startswith("xmm"):
            s_op = ops[1]
            if s_op.type == "reg" and s_op.reg and s_op.reg.startswith("mm"):
                a = s_op.reg
            elif s_op.type == "mem":
                a = f"MMX_MEM({_fmt_mem(s_op)})"
            else:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = XMM_CVT_PI2PD({dst.reg}, {a}); /* cvtpi2pd */"]

        # CVTPD2PI/CVTTPD2PI: two doubles in, two dwords out, into mm.
        if m in ("cvtpd2pi", "cvttpd2pi") and len(ops) >= 2 and is_mm(dst):
            trunc = 1 if m == "cvttpd2pi" else 0
            s_op = ops[1]
            if s_op.type == "reg" and s_op.reg and s_op.reg.startswith("xmm"):
                a = s_op.reg
            elif s_op.type == "mem":
                a = f"XMM_MEM({_fmt_mem(s_op)})"
            else:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = MMX_CVT_PD2I({a}, {trunc}); /* {m} */"]

        # cvtps2pi / cvttps2pi: two singles in, two dwords out. The source is
        # an xmm register or a 64-bit memory operand -- never an mm register,
        # so it does not go through src() above.
        if m in ("cvtps2pi", "cvttps2pi") and len(ops) >= 2 and is_mm(dst):
            trunc = "1" if m == "cvttps2pi" else "0"
            s_op = ops[1]
            if s_op.type == "reg" and s_op.reg and s_op.reg.startswith("xmm"):
                lo, hi = f"{s_op.reg}.f[0]", f"{s_op.reg}.f[1]"
            elif s_op.type == "mem":
                addr = _fmt_mem(s_op)
                lo, hi = f"MEMF({addr})", f"MEMF(({addr}) + 4)"
            else:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = MMX_FROM_PS({lo}, {hi}, {trunc}); /* {m} */"]

        if m == "pshufw" and len(ops) >= 3 and is_mm(dst):
            a = src(ops[1])
            if a is None:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = MMX_PSHUFW({a}, {ops[2].imm & 0xFF}u); /* pshufw */"]

        if m == "pinsrw" and len(ops) >= 3 and is_mm(dst):
            v = (f"{ops[1].reg}" if ops[1].type == "reg"
                 else f"MEM16({_fmt_mem(ops[1])})" if ops[1].type == "mem" else None)
            if v is None:
                return self._unimplemented(insn, m)
            return [f"{dst.reg} = MMX_PINSRW({dst.reg}, {v}, "
                    f"{ops[2].imm & 0xFF}u); /* pinsrw */"]

        if m == "pextrw" and len(ops) >= 3 and is_mm(ops[1]):
            return [f"{dst.reg} = MMX_PEXTRW({ops[1].reg}, "
                    f"{ops[2].imm & 0xFF}u); /* pextrw */"]

        if m == "pmovmskb" and len(ops) >= 2 and is_mm(ops[1]):
            return [f"{dst.reg} = MMX_PMOVMSKB({ops[1].reg}); /* pmovmskb */"]

        # movdq2q mm, xmm: low qword of the xmm into the mm register.
        if m == "movdq2q" and len(ops) >= 2 and is_mm(dst) \
                and ops[1].type == "reg" and ops[1].reg \
                and ops[1].reg.startswith("xmm"):
            return [f"{dst.reg}.q = {ops[1].reg}.q[0]; /* movdq2q */"]

        # movq2dq xmm, mm: the mm register into the low qword, upper zeroed.
        if m == "movq2dq" and len(ops) >= 2 and dst.type == "reg" \
                and dst.reg and dst.reg.startswith("xmm") and is_mm(ops[1]):
            return [f"{dst.reg} = XMM_ZERO(); {dst.reg}.q[0] = "
                    f"{ops[1].reg}.q; /* movq2dq */"]

        # movq / movd between mm, memory and GPRs.
        if m in ("movq", "movd") and len(ops) >= 2:
            wide = (m == "movq")
            if is_mm(dst):
                if is_mm(ops[1]):
                    return [f"{dst.reg} = {ops[1].reg}; /* {m} */"]
                if ops[1].type == "mem":
                    return ([f"{dst.reg} = MMX_MEM({_fmt_mem(ops[1])}); /* movq */"]
                            if wide else
                            [f"{dst.reg} = MMX_FROM32(MEM32({_fmt_mem(ops[1])}));"
                             " /* movd */"])
                if ops[1].type == "reg":
                    return [f"{dst.reg} = MMX_FROM32({ops[1].reg}); /* movd */"]
            if is_mm(ops[1]):
                if dst.type == "mem":
                    return ([f"MMX_STORE({_fmt_mem(dst)}, {ops[1].reg}); /* movq */"]
                            if wide else
                            [f"MEM32({_fmt_mem(dst)}) = {ops[1].reg}.ud[0];"
                             " /* movd */"])
                if dst.type == "reg":
                    return [f"{dst.reg} = {ops[1].reg}.ud[0]; /* movd */"]
            return self._unimplemented(insn, m)

        # movntq: a non-temporal store. The hint is irrelevant; the store is not.
        if m == "movntq" and len(ops) >= 2 and dst.type == "mem" and is_mm(ops[1]):
            return [f"MMX_STORE({_fmt_mem(dst)}, {ops[1].reg}); /* movntq */"]

        # maskmovq mmA, mmB: the bytes of mmA selected by mmB's top bits, to
        # [edi]. Wreckless's index-list builder (0x0006B2D0) stores with it;
        # left out, its shadow and outline index lists stayed unwritten.
        if m == "maskmovq" and len(ops) >= 2 and is_mm(dst) and is_mm(ops[1]):
            return [f"MMX_MASKMOVQ(edi, {dst.reg}, {ops[1].reg}); /* maskmovq */"]

        return self._unimplemented(insn, m)

    def _fp_state_helper(self, call):
        """A recomp_types.h helper that reads or writes the x87 globals,
        bracketed by the write-back and reload of the x87 locals under
        --fp-locals (recomp_fp_locals_out/in); as is otherwise."""
        if not self.fp_locals:
            return call
        return ("recomp_fp_locals_out(_fps, _fpt, _fpcmp, _fpcc); " + call
                + " recomp_fp_locals_in(_fps, &_fpt, &_fpcmp, &_fpcc);")

    def _unimplemented(self, insn, m, note=""):
        """The one way out for an instruction this lifter cannot translate.

        Until 19 Sep 2026 that way out was a bare `/* TODO: ... */` comment,
        which the C compiler reads as nothing at all: the instruction vanished
        and the guest carried on with whatever the registers held. Nothing at
        runtime could say the site had even been REACHED, so an untranslated
        instruction surfaced as a subsystem failure somewhere else -- the
        Wreckless heap (`bsf`), the Half-Life 2 intro (`cvtpi2ps`) -- and cost
        an afternoon each time. The translator's end-of-run tally lists these
        sites but cannot say which are live: on JSRF 122 sites sit in the
        image and the mnemonics (`bound`, `arpl`, `daa`, `hlt`...) are what a
        linear sweep reads over data, so most are probably dead. Probably.

        So the site now carries RECOMP_UNIMPL(text, va): the runtime logs the
        guest address and register state the first times it is reached, and
        under RECOMP_UNIMPL_TRAP stops there, at the cause, instead of
        somewhere downstream. The comment stays so `grep TODO:` still finds
        every site. The tally in self.unimplemented is recorded here and
        nowhere else, so every emitted marker is also a counted one.
        """
        if _is_locked(insn):
            m = "lock " + m
        self.unimplemented.setdefault(m, []).append(insn.address)
        text = f"{m} {insn.op_str}".strip()
        return [f'RECOMP_UNIMPL("{text}", 0x{insn.address:08X}u);'
                f" /* TODO: {text}{note} */"]

    def _lift_sse(self, insn, m, ops):
        """Translate SSE instructions to C float operations."""
        nops = len(ops)
        if nops < 1:
            return self._unimplemented(insn, insn.mnemonic, f" ({m}: no operands)")

        def _is_xmm(op):
            return op.type == "reg" and op.reg and op.reg.startswith("xmm")

        def _is_mmx(op):
            return (op.type == "reg" and op.reg and op.reg.startswith("mm")
                    and not op.reg.startswith("xmm"))

        # ── Scalar (lane 0) access ──
        # movss/addss/... genuinely operate on one 32-bit value, so they read
        # and write lane 0 explicitly rather than the whole register.
        # The scalar-double forms (…sd, cvtsi2sd, cvtss2sd's destination,
        # cvtsd2ss's source) use lane .d[0]. They all read and wrote .f[0]:
        # addsd added the low floats of two doubles, movsd xmm,xmm copied 4 of
        # its 8 bytes, sqrtsd went through sqrtf (difftest). SSE2 is not on
        # the Xbox's Pentium III, so only code that never runs there is hit.
        def _sse_read(op, d=None):
            if _is_xmm(op):
                return f"{op.reg}.d[0]" if d else f"{op.reg}.f[0]"
            elif op.type == "reg":
                return op.reg
            elif op.type == "mem":
                use_d = d if d is not None else op.mem_size == 8
                return f"{'MEMD' if use_d else 'MEMF'}({_fmt_mem(op)})"
            elif op.type == "imm":
                return _fmt_imm(op.imm)
            return f"/* sse_read? */"

        def _sse_write(op, val, d=None):
            if _is_xmm(op):
                return f"{op.reg}.{'d' if d else 'f'}[0] = {val};"
            elif op.type == "reg":
                return f"{op.reg} = {val};"
            elif op.type == "mem":
                use_d = d if d is not None else op.mem_size == 8
                return f"{'MEMD' if use_d else 'MEMF'}({_fmt_mem(op)}) = {val};"
            return f"/* sse_write? */;"

        # ── Packed (128-bit) access ──
        # A whole-register read yields a RecompXmm value; a whole-register
        # write is a statement. Memory goes through the guest translation.
        def _packed_read(op):
            if _is_xmm(op):
                return op.reg
            if op.type == "mem":
                return f"XMM_MEM({_fmt_mem(op)})"
            return None

        def _packed_write(op, val):
            if _is_xmm(op):
                return f"{op.reg} = {val};"
            if op.type == "mem":
                return f"XMM_STORE({_fmt_mem(op)}, {val});"
            return None

        def _packed_binary(helper):
            """dst = helper(dst, src) for a two-operand packed op."""
            if nops < 2:
                return None
            a = _packed_read(ops[0])
            b = _packed_read(ops[1])
            if a is None or b is None:
                return None
            written = _packed_write(ops[0], f"{helper}({a}, {b})")
            if written is None:
                return None
            return [written + f" /* {m} */"]

        def _low_qword_read(op):
            if _is_xmm(op):
                return f"MMX_FROM_XMM_LOW({op.reg})"
            if op.type == "mem":
                return f"MMX_MEM({_fmt_mem(op)})"
            return None

        # ── Moves ──
        # movaps/movups move all 16 bytes. Treating them like movss was the
        # defect that left every packed value 4 bytes wide.
        if m in ("movaps", "movups", "movapd", "movupd",
                 "movdqa", "movdqu"):
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    written = _packed_write(ops[0], src)
                    if written is not None:
                        return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m in ("movlpd", "movhpd"):
            if nops >= 2:
                if _is_xmm(ops[0]) and ops[1].type == "mem":
                    helper = "XMM_LOAD_LOW" if m == "movlpd" else "XMM_LOAD_HIGH"
                    return [f"{helper}({ops[0].reg}, {_fmt_mem(ops[1])}); /* {m} */"]
                if ops[0].type == "mem" and _is_xmm(ops[1]):
                    helper = "XMM_STORE_LOW" if m == "movlpd" else "XMM_STORE_HIGH"
                    return [f"{helper}({_fmt_mem(ops[0])}, {ops[1].reg}); /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # movq on xmm moves the low qword. A register destination zeroes the
        # high qword; a load from memory does too.
        if m == "movq" and nops >= 2 and (_is_xmm(ops[0]) or _is_xmm(ops[1])):
            if _is_xmm(ops[0]) and ops[1].type == "mem":
                d = ops[0].reg
                return [f"XMM_LOAD_LOW({d}, {_fmt_mem(ops[1])}); "
                        f"{d}.u[2] = {d}.u[3] = 0; /* movq */"]
            if ops[0].type == "mem" and _is_xmm(ops[1]):
                return [f"XMM_STORE_LOW({_fmt_mem(ops[0])}, {ops[1].reg}); /* movq */"]
            if _is_xmm(ops[0]) and _is_xmm(ops[1]):
                d, s = ops[0].reg, ops[1].reg
                return [f"{d}.u[0] = {s}.u[0]; {d}.u[1] = {s}.u[1]; "
                        f"{d}.u[2] = {d}.u[3] = 0; /* movq */"]
            return self._unimplemented(insn, m)

        # movlps/movhps transfer 8 bytes into or out of one half.
        if m in ("movlps", "movhps"):
            half = "LOW" if m == "movlps" else "HIGH"
            if nops >= 2:
                if _is_xmm(ops[0]) and ops[1].type == "mem":
                    return [f"XMM_LOAD_{half}({ops[0].reg}, "
                            f"{_fmt_mem(ops[1])}); /* {m} */"]
                if ops[0].type == "mem" and _is_xmm(ops[1]):
                    return [f"XMM_STORE_{half}({_fmt_mem(ops[0])}, "
                            f"{ops[1].reg}); /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m in ("movlhps", "movhlps"):
            helper = ("XMM_MOVE_LOW_TO_HIGH" if m == "movlhps"
                      else "XMM_MOVE_HIGH_TO_LOW")
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # movss/movsd are scalar. Loading from memory zeroes the upper lanes;
        # a register-to-register move leaves them untouched.
        if m in ("movss", "movsd"):
            if nops >= 2:
                scalar = ("XMM_SCALAR" if m == "movss"
                          else "XMM_SCALAR_DOUBLE")
                if _is_xmm(ops[0]) and ops[1].type == "mem":
                    return [f"{ops[0].reg} = "
                            f"{scalar}({_sse_read(ops[1])}); /* {m} */"]
                dbl = m == "movsd"
                src = _sse_read(ops[1], dbl)
                return [_sse_write(ops[0], src, dbl) + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # movd moves 32 bits without converting. Into an XMM register it also
        # zeroes the upper lanes. The generated code redefines memcpy as a
        # guest-to-guest copy, so the bits are moved through the union instead
        # of taking the address of a host local.
        if m == "movd":
            if nops >= 2:
                if _is_xmm(ops[0]):
                    if _is_xmm(ops[1]):
                        src = f"{ops[1].reg}.u[0]"
                    elif _is_mmx(ops[1]):
                        src = f"(uint32_t){ops[1].reg}"
                    else:
                        src = _fmt_operand_read(ops[1])
                    return [f"{ops[0].reg} = XMM_SCALAR_BITS({src});"
                            " /* movd to xmm */"]
                if _is_xmm(ops[1]):
                    return [f"{_fmt_operand_write(ops[0], ops[1].reg + '.u[0]')}"
                            " /* movd */"]
                src = _fmt_operand_read(ops[1])
                return [f"{_fmt_operand_write(ops[0], src)} /* movd */"]
            return self._unimplemented(insn, insn.mnemonic, f" (movd {insn.op_str})")

        # ── Arithmetic ──
        sd = m.endswith("sd")

        def _rd(op):
            return _sse_read(op, sd)

        def _wr(op, val):
            return _sse_write(op, val, sd)
        if m in ("addss", "addsd"):
            if nops >= 2:
                return [_wr(ops[0], f"{_rd(ops[0])} + {_rd(ops[1])}") + f" /* {m} */"]
        if m in ("subss", "subsd"):
            if nops >= 2:
                return [_wr(ops[0], f"{_rd(ops[0])} - {_rd(ops[1])}") + f" /* {m} */"]
        if m in ("mulss", "mulsd"):
            if nops >= 2:
                return [_wr(ops[0], f"{_rd(ops[0])} * {_rd(ops[1])}") + f" /* {m} */"]
        if m in ("divss", "divsd"):
            if nops >= 2:
                return [_wr(ops[0], f"{_rd(ops[0])} / {_rd(ops[1])}") + f" /* {m} */"]
        if m in ("sqrtss", "sqrtsd"):
            if nops >= 2:
                fn = "sqrt" if sd else "sqrtf"
                return [_wr(ops[0], f"{fn}({_rd(ops[1])})") + f" /* {m} */"]
        if m in ("minss", "minsd"):
            if nops >= 2:
                a, b = _rd(ops[0]), _rd(ops[1])
                return [_wr(ops[0], f"({a} < {b} ? {a} : {b})") + f" /* {m} */"]
        if m in ("maxss", "maxsd"):
            if nops >= 2:
                a, b = _rd(ops[0]), _rd(ops[1])
                return [_wr(ops[0], f"({a} > {b} ? {a} : {b})") + f" /* {m} */"]

        # ── Packed arithmetic ──
        # These used to emit a bare comment, so a matrix concatenation built
        # from shufps + mulps + addps executed as nothing at all.
        if m in ("addps", "subps", "mulps", "divps"):
            helper = {"addps": "XMM_ADD", "subps": "XMM_SUB",
                      "mulps": "XMM_MUL", "divps": "XMM_DIV"}[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Packed double arithmetic ──
        # SSE2 doubles: two lanes in .d[], lifted like their ...ps forms.
        if m in ("addpd", "subpd", "mulpd", "divpd",
                 "minpd", "maxpd", "sqrtpd"):
            helper = {"addpd": "XMM_ADD_PD", "subpd": "XMM_SUB_PD",
                      "mulpd": "XMM_MUL_PD", "divpd": "XMM_DIV_PD",
                      "minpd": "XMM_MIN_PD", "maxpd": "XMM_MAX_PD",
                      "sqrtpd": "XMM_SQRT_PD"}[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Conversions ──
        if m == "cvtsi2ss":
            if nops >= 2:
                src = _fmt_operand_read(ops[1])
                return [_sse_write(ops[0], f"(float)(int32_t){src}") + " /* cvtsi2ss */"]
        # CVTSS2SI/CVTSD2SI round by MXCSR.RC, the CVTT forms truncate; a
        # C cast truncated both, and is undefined out of range.
        if m in ("cvtss2si", "cvttss2si"):
            if nops >= 2:
                trunc = 1 if m == "cvttss2si" else 0
                return [_fmt_operand_write(
                    ops[0], f"(uint32_t)recomp_cvt_si32((double){_sse_read(ops[1])}, g_mxcsr, {trunc})")
                        + f" /* {m} */"]
        if m == "cvtsi2sd":
            if nops >= 2:
                src = _fmt_operand_read(ops[1])
                return [_sse_write(ops[0], f"(double)(int32_t){src}", True) + " /* cvtsi2sd */"]
        # ── SSE2 packed conversions ──
        # The low-qword forms take an xmm register or m64.
        # They go through RecompMmx so a memory operand is 8 bytes.
        if m == "cvtps2pd":
            if nops >= 2:
                src = _low_qword_read(ops[1])
                if src is not None:
                    written = _packed_write(ops[0], f"XMM_CVTPS2PD_LOW({src})")
                    if written is not None:
                        return [written + " /* cvtps2pd */"]
        if m == "cvtpd2ps":
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    written = _packed_write(ops[0], f"XMM_CVTPD2PS({src})")
                    if written is not None:
                        return [written + " /* cvtpd2ps */"]
        if m == "cvtdq2ps":
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    written = _packed_write(ops[0], f"XMM_CVTDQ2PS({src})")
                    if written is not None:
                        return [written + " /* cvtdq2ps */"]
        if m in ("cvtps2dq", "cvttps2dq"):
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    trunc = 1 if m == "cvttps2dq" else 0
                    written = _packed_write(ops[0], f"XMM_CVTPS2DQ({src}, {trunc})")
                    if written is not None:
                        return [written + f" /* {m} */"]
        if m == "cvtdq2pd":
            if nops >= 2:
                src = _low_qword_read(ops[1])
                if src is not None:
                    written = _packed_write(ops[0], f"XMM_CVTDQ2PD_LOW({src})")
                    if written is not None:
                        return [written + " /* cvtdq2pd */"]
        if m in ("cvtpd2dq", "cvttpd2dq"):
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    trunc = 1 if m == "cvttpd2dq" else 0
                    written = _packed_write(ops[0], f"XMM_CVTPD2DQ({src}, {trunc})")
                    if written is not None:
                        return [written + f" /* {m} */"]

        if m in ("cvtsd2si", "cvttsd2si"):
            if nops >= 2:
                trunc = 1 if m == "cvttsd2si" else 0
                # The source is a double: lane 0 of an xmm register is .d[0].
                src = f"{ops[1].reg}.d[0]" if _is_xmm(ops[1]) else _sse_read(ops[1])
                return [_fmt_operand_write(
                    ops[0], f"(uint32_t)recomp_cvt_si32({src}, g_mxcsr, {trunc})")
                        + f" /* {m} */"]
        if m == "cvtss2sd":
            if nops >= 2:
                return [_sse_write(ops[0], f"(double){_sse_read(ops[1])}", True) + " /* cvtss2sd */"]
        if m == "cvtsd2ss":
            if nops >= 2:
                return [_sse_write(ops[0], f"(float){_sse_read(ops[1], True)}") + " /* cvtsd2ss */"]

        # ── Comparison ──
        if m in ("comiss", "comisd", "ucomiss", "ucomisd"):
            if nops >= 2:
                # Snapshot, not a comment. The consuming jcc can be several
                # instructions away, and what sits between it and here is
                # frequently a write to a register the operand address was
                # built from -- so the operands have to be read now, while
                # they still mean what the compare meant.
                dbl = m.endswith("sd")
                # CF (below or unordered) for adc/sbb/rcl/rcr, as fcomi.
                carry = " _cf = !(_fca >= _fcb);" if self.needs_cf else ""
                return [f"_fca = {_sse_read(ops[0], dbl)}; _fcb = {_sse_read(ops[1], dbl)};"
                        f"{carry} /* {m} */"]

        # ── Bitwise ──
        # Done on the integer lanes: these carry sign-mask and select idioms
        # (fabs, negate, blend) that are meaningless as float arithmetic.
        if m in ("xorps", "xorpd"):
            if (nops >= 2 and _is_xmm(ops[0]) and _is_xmm(ops[1])
                    and ops[0].reg == ops[1].reg):
                return [f"{ops[0].reg} = XMM_ZERO(); /* {m} self = zero */"]
            lifted = _packed_binary("XMM_XOR")
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m in ("andps", "orps", "andnps", "andpd", "orpd", "andnpd"):
            helper = {"andps": "XMM_AND", "orps": "XMM_OR",
                      "andnps": "XMM_ANDN",
                      "andpd": "XMM_AND", "orpd": "XMM_OR",
                      "andnpd": "XMM_ANDN"}[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Packed min/max ──
        if m in ("minps", "maxps"):
            helper = "XMM_MIN" if m == "minps" else "XMM_MAX"
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Reciprocal / rsqrt ──
        # The Pentium III's ~12-bit approximations, not exact maths
        # (recomp_sse_rcp/rsqrt in recomp_types.h, AinslieSimons 42dff518):
        # titles refine them with a Newton step, and replays drift otherwise.
        if m == "rsqrtss":
            if nops >= 2:
                return [_sse_write(ops[0], f"recomp_sse_rsqrt({_sse_read(ops[1])})") + " /* rsqrtss */"]
        if m == "rcpss":
            if nops >= 2:
                return [_sse_write(ops[0], f"recomp_sse_rcp({_sse_read(ops[1])})") + " /* rcpss */"]

        # ── Packed sqrt / reciprocal / rsqrt ──
        # The SSE model here tracks only the low lane as a single float, so
        # these compute the low lane like their scalar ...ss forms rather than
        # all four. That is the same low-lane approximation the packed
        # arithmetic ops (addps/mulps) already use -- but computing the low lane
        # is strictly better than the TODO no-op these used to hit, which left
        # the destination stale and fed garbage into vector normalisation.
        # rsqrtps/sqrtps are the workhorse of 3D vector normalize; some titles
        # use them heavily, which is why this surfaced on those binaries.
        if m == "sqrtps":
            lifted = _packed_binary("XMM_SQRT")
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m == "rsqrtps":
            lifted = _packed_binary("XMM_RSQRT")
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m == "rcpps":
            lifted = _packed_binary("XMM_RCP")
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Comparison ──
        # Every predicate, packed and scalar, named or by immediate. Only
        # four packed forms were lifted; the rest -- cmpltss above all --
        # fell to RECOMP_UNIMPL and left the destination as it was. That
        # is not harmless: RenderWare's frustum build normalises each side
        # plane as `cmpltss mask, len2; rsqrtss; andps mask`, so with the
        # mask stuck at zero every side plane came out (0,0,0,0) and
        # culled the whole world out of Burnout 3's race view.
        if m in _SSE_CMP_NAMED or m in ("cmpps", "cmpss", "cmppd", "cmpsd"):
            if m in _SSE_CMP_NAMED:
                pred, width = _SSE_CMP_NAMED[m]
            else:
                if nops < 3 or ops[2].type != "imm":
                    return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str} - no predicate)")
                pred, width = ops[2].imm & 7, m[-2:]
            if nops < 2 or not _is_xmm(ops[0]):
                return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
            if width == "ps":
                b = _packed_read(ops[1])
                if b is None:
                    return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
                return [_packed_write(ops[0], f"XMM_CMP_PRED({ops[0].reg}, {b}, {pred})")
                        + f" /* {m} */"]
            if width == "pd":
                b = _packed_read(ops[1])
                if b is None:
                    return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
                return [_packed_write(ops[0], f"XMM_CMP_PRED_PD({ops[0].reg}, {b}, {pred})")
                        + f" /* {m} */"]
            if width == "sd":
                return [f"{ops[0].reg}.q[0] = recomp_cmp_pred_double({ops[0].reg}.d[0], "
                        f"{_sse_read(ops[1], d=True)}, {pred}) ? -1LL : 0LL; /* {m} */"]
            return [f"{ops[0].reg}.u[0] = recomp_cmp_pred({ops[0].reg}.f[0], "
                    f"{_sse_read(ops[1])}, {pred}) ? 0xFFFFFFFFu : 0u; /* {m} */"]

        # ── Move mask ──
        # This feeds branches, so a hardcoded 0 silently picked one side.
        if m == "movmskps":
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    return [_fmt_operand_write(ops[0], f"XMM_MOVEMASK({src})")
                            + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "movmskpd":
            if nops >= 2:
                src = _packed_read(ops[1])
                if src is not None:
                    return [_fmt_operand_write(ops[0], f"XMM_MOVEMASK_PD({src})")
                            + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── SSE2 integer moves and extracts ──
        if m == "movnti":
            if nops >= 2 and ops[0].type == "mem" and ops[1].type == "reg":
                return [f"MEM32({_fmt_mem(ops[0])}) = {ops[1].reg}; /* movnti */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "maskmovdqu":
            if nops >= 2 and _is_xmm(ops[0]) and _is_xmm(ops[1]):
                return [f"XMM_MASKMOVDQU(edi, {ops[0].reg}, {ops[1].reg});"
                        " /* maskmovdqu */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "pinsrw":
            if nops >= 3 and _is_xmm(ops[0]) and ops[2].type == "imm":
                v = (f"{ops[1].reg}" if ops[1].type == "reg"
                     else f"MEM16({_fmt_mem(ops[1])})" if ops[1].type == "mem"
                     else None)
                if v is not None:
                    return [f"{ops[0].reg} = XMM_PINSRW({ops[0].reg}, {v}, "
                            f"{ops[2].imm & 0xFF}u); /* pinsrw */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "pextrw":
            if nops >= 3 and _is_xmm(ops[1]) and ops[2].type == "imm":
                val = f"XMM_PEXTRW({ops[1].reg}, {ops[2].imm & 0xFF}u)"
                if ops[0].type == "mem":
                    return [f"MEM16({_fmt_mem(ops[0])}) = (uint16_t){val};"
                            " /* pextrw */"]
                if ops[0].type == "reg":
                    return [f"{ops[0].reg} = {val}; /* pextrw */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "pmovmskb":
            if nops >= 2 and _is_xmm(ops[1]):
                return [_fmt_operand_write(ops[0],
                                           f"XMM_PMOVMSKB({ops[1].reg})")
                        + " /* pmovmskb */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Integer SIMD on xmm ──
        # The bitwise forms are the same bit operation as the float XMM
        # helpers. pcmpgtd has no packed-integer compare helper yet, so it is
        # recorded as unimplemented rather than dropped.
        if m in ("pand", "pandn", "por", "pxor"):
            helper = {"pand": "XMM_AND", "pandn": "XMM_ANDN",
                      "por": "XMM_OR", "pxor": "XMM_XOR"}[m]
            if nops >= 2 and _is_xmm(ops[0]):
                lifted = _packed_binary(helper)
                if lifted is not None:
                    return lifted
            return self._unimplemented(insn, m)
        if m == "pcmpgtd":
            if nops >= 2 and _is_xmm(ops[0]):
                lifted = _packed_binary("XMM_PCMPGTD")
                if lifted is not None:
                    return lifted
            return self._unimplemented(insn, m)

        # ── SSE2 integer arithmetic on xmm ──
        # Every one is lane-local within each 64-bit half, so the XMM helper
        # applies the MMX helper to q[0] and q[1].
        if m in self._XMM_INT_BINARY and nops >= 2 and _is_xmm(ops[0]):
            lifted = _packed_binary(self._XMM_INT_BINARY[m])
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, m, f" ({m} {insn.op_str})")

        # ── SSE2 integer pack / unpack / shuffle / shift ──
        if m in ("packsswb", "packssdw", "packuswb"):
            helper = {"packsswb": "XMM_PACKSSWB",
                      "packssdw": "XMM_PACKSSDW",
                      "packuswb": "XMM_PACKUSWB"}[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, m)
        if m in ("punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
                 "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq"):
            helper = {
                "punpcklbw": "XMM_PUNPCKLBW", "punpcklwd": "XMM_PUNPCKLWD",
                "punpckldq": "XMM_PUNPCKLDQ", "punpcklqdq": "XMM_PUNPCKLQDQ",
                "punpckhbw": "XMM_PUNPCKHBW", "punpckhwd": "XMM_PUNPCKHWD",
                "punpckhdq": "XMM_PUNPCKHDQ", "punpckhqdq": "XMM_PUNPCKHQDQ",
            }[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, m)
        if m in ("pshufd", "pshuflw", "pshufhw"):
            helper = {"pshufd": "XMM_PSHUFD",
                      "pshuflw": "XMM_PSHUFLW",
                      "pshufhw": "XMM_PSHUFHW"}[m]
            if nops >= 3 and ops[2].type == "imm":
                src = _packed_read(ops[1])
                if src is not None:
                    written = _packed_write(
                        ops[0], f"{helper}({src}, {_fmt_imm(ops[2].imm)})")
                    if written is not None:
                        return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m in ("psllw", "pslld", "psllq",
                 "psrlw", "psrld", "psrlq", "psraw", "psrad"):
            helper = {"psllw": "XMM_PSLLW", "pslld": "XMM_PSLLD",
                      "psllq": "XMM_PSLLQ", "psrlw": "XMM_PSRLW",
                      "psrld": "XMM_PSRLD", "psrlq": "XMM_PSRLQ",
                      "psraw": "XMM_PSRAW", "psrad": "XMM_PSRAD"}[m]
            if nops >= 2:
                a = _packed_read(ops[0])
                if a is not None:
                    if ops[1].type == "imm":
                        cnt = _fmt_imm(ops[1].imm)
                    elif _is_xmm(ops[1]):
                        cnt = f"{ops[1].reg}.q[0]"
                    elif ops[1].type == "mem":
                        cnt = f"XMM_MEM({_fmt_mem(ops[1])}).q[0]"
                    else:
                        cnt = None
                    if cnt is not None:
                        written = _packed_write(
                            ops[0], f"{helper}({a}, {cnt})")
                        if written is not None:
                            return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m in ("psrldq", "pslldq"):
            helper = {"psrldq": "XMM_PSRLDQ", "pslldq": "XMM_PSLLDQ"}[m]
            if nops >= 2 and ops[1].type == "imm":
                a = _packed_read(ops[0])
                if a is not None:
                    written = _packed_write(
                        ops[0], f"{helper}({a}, {_fmt_imm(ops[1].imm)})")
                    if written is not None:
                        return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        # ── Shuffle/unpack ──
        # shufps is the broadcast in every matrix concatenation.
        if m == "shufps":
            if nops >= 3 and ops[2].type == "imm":
                a = _packed_read(ops[0])
                b = _packed_read(ops[1])
                if a is not None and b is not None:
                    written = _packed_write(
                        ops[0],
                        f"XMM_SHUFFLE({a}, {b}, {_fmt_imm(ops[2].imm)})")
                    if written is not None:
                        return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m == "shufpd":
            if nops >= 3 and ops[2].type == "imm":
                a = _packed_read(ops[0])
                b = _packed_read(ops[1])
                if a is not None and b is not None:
                    written = _packed_write(
                        ops[0],
                        f"XMM_SHUFFLE_PD({a}, {b}, {_fmt_imm(ops[2].imm)})")
                    if written is not None:
                        return [written + f" /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")
        if m in ("unpcklps", "unpckhps", "unpcklpd", "unpckhpd"):
            helper = {"unpcklps": "XMM_UNPACK_LOW",
                      "unpckhps": "XMM_UNPACK_HIGH",
                      "unpcklpd": "XMM_UNPACK_LOW_PD",
                      "unpckhpd": "XMM_UNPACK_HIGH_PD"}[m]
            lifted = _packed_binary(helper)
            if lifted is not None:
                return lifted
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        return self._unimplemented(insn, m, " (SSE)")

    # ── FPU (x87) ──

    @staticmethod
    def _st_index(reg):
        """FPU register index from a capstone name like 'st(2)' or 'st2'."""
        mm = re.search(r"st\(?(\d+)\)?", reg or "")
        return int(mm.group(1)) if mm else 0

    @staticmethod
    def _st_expr(i):
        """C expression for FPU register st(i) relative to the current top."""
        if i == 0:
            return "fp_top()"
        if i == 1:
            return "fp_st1()"
        return f"g_fp_stack[(g_fp_top + {i}) & 7]"

    def _fcom_rhs(self, ops):
        """The value an fcom-family instruction compares st0 against.

        `fcom`/`fcomp`/`fcompp` with no operand compare st0 with st1. With a
        memory operand they compare st0 with that float/double. With an st(i)
        operand, that register. Returning fp_st1() unconditionally (the old
        behavior) is only right for the no-operand form.
        """
        if not ops:
            return "fp_st1()"
        op = ops[0]
        # `fcomi st(0), st(i)` spelt with both registers: the source is the
        # second. Taking the first compared st0 with itself.
        if (len(ops) >= 2 and getattr(op, "type", None) == "reg"
                and self._st_index(op.reg) == 0):
            op = ops[1]
        if getattr(op, "type", None) == "mem":
            if getattr(op, "mem_size", 4) == 8:
                return f"MEMD({_fmt_mem(op)})"
            return f"MEMF({_fmt_mem(op)})"
        if getattr(op, "type", None) == "reg" and op.reg:
            return self._st_expr(self._st_index(op.reg))
        return "fp_st1()"

    def _lift_fpu(self, insn, m, ops):
        """Basic FPU instruction translation using double locals."""
        # fnop and fwait change nothing modelled here (upstream 27ce783;
        # fnclex, ffree, fincstp and fdecstp are lifted further down).
        if m in ("fnop", "fwait"):
            return [f"/* {m}: x87 exception state is not modelled */"]
        # FPU is complex. We translate common patterns to double operations.
        # Full accuracy would require an x87 stack emulator.

        # State save and restore (recomp_types.h, upstream #353): built from
        # the state the model tracks; the helpers spell out what is derived
        # (the tag word) and what is stored as zero (exception flags,
        # pointers). Capstone splits a waiting form (9B) into `wait` and the
        # no-wait mnemonic; the waiting names are accepted anyway.
        if m in ("fnsave", "fsave", "frstor", "fnstenv", "fstenv", "fldenv") \
                and ops and ops[0].type == "mem":
            # Capstone reports these aggregate operands as a dword (the saves)
            # or 28 bytes (the environments) either way. The 66 prefix, not
            # mem_size, selects the 16-bit layout: a 14-byte environment and a
            # 94-byte save. Only bytes before the opcode count, so a disp8 of
            # 0x66 is not a prefix.
            opcode = b"\xdd" if m in ("fnsave", "fsave", "frstor") else b"\xd9"
            prefixes = bytes.fromhex(insn.bytes_hex or "").split(opcode, 1)[0]
            short_env = int(b"\x66" in prefixes)
            helper = {"fsave": "fnsave", "fstenv": "fnstenv"}.get(m, m)
            return [self._fp_state_helper(
                f"recomp_{helper}({_fmt_mem(ops[0])}, {short_env});") + f" /* {m} {insn.op_str} */"]
        if m in ("fxsave", "fxrstor"):
            if ops and ops[0].type == "mem":
                return [self._fp_state_helper(f"recomp_{m}({_fmt_mem(ops[0])});")
                        + f" /* {m} {insn.op_str} */"]
            return self._unimplemented(insn, m, " (no memory operand)")

        if m == "fld":
            if len(ops) >= 1:
                if ops[0].type == "mem":
                    if ops[0].mem_size == 4:
                        return [f"fp_push(MEMF({_fmt_mem(ops[0])})); /* fld float */"]
                    elif ops[0].mem_size == 8:
                        return [f"fp_push(MEMD({_fmt_mem(ops[0])})); /* fld double */"]
                    elif ops[0].mem_size == 10:
                        # The CRT's trig keeps pi/2 and its NaNs as 80-bit constants;
                        # read as a float, pi/2 was 7.9e-19, which is why MA2's
                        # atan2(y, 0) came back 0 and its vehicles lay on their sides.
                        return [f"fp_push(recomp_f80_load({_fmt_mem(ops[0])})); /* fld tbyte */"]
                    return [f"fp_push(MEMF({_fmt_mem(ops[0])})); /* fld */"]
                if ops[0].type == "reg":
                    # fld st(i) pushes a COPY of st(i). Was a no-op comment,
                    # which silently dropped a stack slot -- sub_00109150 (the
                    # world_to_view builder) duplicates values with fld st(0)
                    # three times. Capture the value first: fp_push mutates
                    # g_fp_top, so passing fp_top() directly would read the
                    # slot after the decrement.
                    src = self._st_expr(self._st_index(ops[0].reg))
                    return [f"{{ double _t = {src}; fp_push(_t); }}"
                            f" /* fld {insn.op_str} */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fld {insn.op_str})")

        if m in ("fst", "fstp"):
            # Only fstp pops. fst stores st0 and leaves the stack alone. The old
            # code emitted fp_pop() for BOTH -- fp_pop() is g_fp_top++, a real
            # pop, not a no-op -- so every `fst [mem]` (store WITHOUT pop) shrank
            # the FP stack by one. valid_real_matrix4x3 does `fst [tmp]` before
            # its fabs/fcompare, so the compare ran on an emptied stack slot and
            # rejected orthonormal camera matrices at render_cameras.c:458.
            do_pop = " fp_pop();" if m == "fstp" else ""
            if len(ops) >= 1 and ops[0].type == "mem":
                pop = " fp_pop();" if m == "fstp" else ""
                if ops[0].mem_size == 4:
                    return [f"MEMF({_fmt_mem(ops[0])}) = (float)fp_top();{do_pop} /* {m} */"]
                elif ops[0].mem_size == 8:
                    return [f"MEMD({_fmt_mem(ops[0])}) = fp_top();{do_pop} /* {m} */"]
                elif ops[0].mem_size == 10:
                    return [f"recomp_f80_store({_fmt_mem(ops[0])}, fp_top());{do_pop} /* {m} tbyte */"]
            # fst/fstp st(i): copy st0 to st(i); fstp then pops. This used to be
            # a bare comment -- a no-op -- which LEAKS the FPU stack. `fstp st(0)`
            # is the common idiom for "pop the value fptan/fsincos just pushed";
            # dropping it left every later float op one slot off. That is why
            # Halo's field-of-view came out 0.
            if len(ops) >= 1 and ops[0].type == "reg" and ops[0].reg:
                mm = re.search(r"st\(?(\d+)\)?", ops[0].reg)
                idx = int(mm.group(1)) if mm else 0
                parts = []
                if idx != 0:   # i==0 is a self-copy; skip, just (maybe) pop
                    dst = "fp_st1()" if idx == 1 else \
                          f"g_fp_stack[(g_fp_top + {idx}) & 7]"
                    parts.append(f"{dst} = fp_top();")
                if m == "fstp":
                    parts.append("fp_pop();")
                body = " ".join(parts) if parts else "(void)0;"
                return [f"{body} /* {m} st({idx}) */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "fild":
            if len(ops) >= 1 and ops[0].type == "mem":
                smem = _smem_accessor(ops[0].mem_size)
                return [f"fp_push((double){smem}({_fmt_mem(ops[0])})); /* fild */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fild {insn.op_str})")

        if m in ("fist", "fistp"):
            if len(ops) >= 1 and ops[0].type == "mem":
                size = ops[0].mem_size
                mem_acc = _smem_accessor(size)
                int_type = {2: "int16_t", 4: "int32_t", 8: "int64_t"}.get(
                    size, "int32_t")
                pop = " fp_pop();" if m == "fistp" else ""
                return [f"{mem_acc}({_fmt_mem(ops[0])}) = "
                        f"({int_type})recomp_fist(fp_top(), g_fp_control_word, {size * 8});{pop} /* {m} */"]
            return self._unimplemented(insn, insn.mnemonic, f" ({m} {insn.op_str})")

        if m == "fbld":
            if len(ops) >= 1 and ops[0].type == "mem":
                return [f"fp_push(recomp_fbld({_fmt_mem(ops[0])})); /* fbld */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fbld {insn.op_str})")

        if m == "fbstp":
            if len(ops) >= 1 and ops[0].type == "mem":
                return [f"recomp_fbstp({_fmt_mem(ops[0])}, fp_top()); fp_pop(); /* fbstp */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fbstp {insn.op_str})")

        if m in ("fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp",
                 "fmul", "fmulp", "fdiv", "fdivp", "fdivr", "fdivrp",
                 "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
            # x87 binary arithmetic, operand-aware. The old handlers hardcoded
            # the no-operand pop form (fp_st1() op= fp_top(); pop) for every
            # variant, so `fmul [mem]`, `fadd st(0),st(0)`, and the reversed
            # fsubr/fdivr were all wrong -- and fsubr/fdivr fell through to a
            # no-op. That corrupted the FPU stack on any float that used a
            # memory or register operand; Halo's field-of-view chain multiplied
            # by a constant with `fmul [k]` and came out 0.
            # The fi* forms are the same operations against a signed integer
            # in memory (fiadd -> fadd, fisubr -> fsubr). They are memory-only
            # and never pop.
            integer_operand = m.startswith("fi")
            base = m[:-1] if m.endswith("p") else m       # strip pop suffix
            if integer_operand:
                base = "f" + base[2:]
            reverse = base.endswith("r")                  # fsubr / fdivr
            core = base[:-1] if reverse else base         # fsub / fdiv / fadd / fmul
            cop = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[core]
            pops = m.endswith("p")

            def _combine(dst, src):
                if cop in ("+", "*") or not reverse:
                    return f"{dst} = RECOMP_FP_PC({dst} {cop} {src});"
                return f"{dst} = RECOMP_FP_PC({src} {cop} {dst});"   # reversed sub/div

            # Memory operand: dst is st0, no pop (memory forms never pop).
            if ops and ops[0].type == "mem":
                if integer_operand:
                    accessor = "SMEM16" if ops[0].mem_size == 2 else "SMEM32"
                    rhs = f"(double){accessor}({_fmt_mem(ops[0])})"
                else:
                    rhs = (f"MEMD({_fmt_mem(ops[0])})" if ops[0].mem_size == 8
                           else f"MEMF({_fmt_mem(ops[0])})")
                return [f"{_combine('fp_top()', rhs)} /* {m} {insn.op_str} */"]

            # Two register operands: fXXX st(i), st(j).
            if len(ops) >= 2 and ops[0].type == "reg" and ops[1].type == "reg":
                di, si = self._st_index(ops[0].reg), self._st_index(ops[1].reg)
                code = _combine(self._st_expr(di), self._st_expr(si))
                if pops:
                    code += " fp_pop();"
                return [f"{code} /* {m} {insn.op_str} */"]

            # One register operand. Capstone reports the pop forms this way too
            # -- `faddp st(1)` comes through as a single operand st(1), NOT as
            # two operands and NOT as the no-operand form. The pop variants put
            # the result in st(i) and pop; only the non-pop variants target st0:
            #   fadd  st(i)  ->  st0  = st0  op st(i)          (no pop)
            #   faddp st(i)  ->  st(i) = st(i) op st0 ; pop
            # Treating faddp st(i) as the no-pop st0 form left the FP stack one
            # slot deep AND wrote the wrong slot, so a normalize's sum of squares
            # double-counted -- a unit vector got length sqrt(2) and Halo's
            # world_to_view basis came out scaled by 1/sqrt(2) (0.707), failing
            # valid_real_matrix4x3.
            if len(ops) >= 1 and ops[0].type == "reg":
                si = self._st_index(ops[0].reg)
                if pops:
                    code = _combine(self._st_expr(si), "fp_top()") + " fp_pop();"
                else:
                    code = _combine("fp_top()", self._st_expr(si))
                return [f"{code} /* {m} {insn.op_str} */"]

            # No operand: the stack pop form, st1 op= st0, pop.
            code = _combine("fp_st1()", "fp_top()") + " fp_pop();"
            return [f"{code} /* {m} */"]
        if m == "fchs":
            return [f"fp_top() = -fp_top(); /* fchs */"]
        if m == "fabs":
            return [f"fp_top() = fabs(fp_top()); /* fabs */"]
        if m == "fsqrt":
            return [f"fp_top() = RECOMP_FP_PC(sqrt(fp_top())); /* fsqrt */"]
        # x87 transcendentals. None of these were implemented, so every one fell
        # through to the unknown-op path and left the FP stack untouched --
        # silently, because an unimplemented FPU op looks exactly like an
        # instruction that only had a side effect on the status word.
        #
        # Halo 2276 alone has 123 fcos, 108 fsin, 31 fpatan, 8 fptan, 5 fyl2x,
        # 3 f2xm1 and 1 fprem. Every camera matrix and rotation in the game goes
        # through them, which is why render_camera_build_frustum asserted on
        # valid_real_matrix4x3: the matrix was built out of tangents that were
        # never computed, so it held whatever had been in those globals before.
        #
        # The trig ops go through runtime helpers (recomp_types.h, "x87 FSIN,
        # FCOS, FSINCOS and FPTAN") rather than libm: the x87 reduces with a
        # 66-bit pi, so for |x| > pi/4 it returns f(x * pi / pi66), which drifts
        # from libm's f(x) as x grows (cos(1e10) differs in the 11th digit), and
        # for |x| >= 2^63 it leaves st0 alone, pushes nothing and sets C2. The
        # helpers write C2 and return whether the op completed, so the FSINCOS
        # and FPTAN pushes are conditional at run time. No RECOMP_FP_PC here,
        # unlike fsqrt above: precision control narrows only add, sub, mul,
        # div and sqrt, and the transcendentals always deliver 64 bits. The
        # 80-bit intermediates are not reproduced -- fp_stack is double -- which
        # is the same approximation every other op here makes.
        # Every libm call goes through recomp_sin and friends (recomp_types.h):
        # musl's, the same bits on every host, when RECOMP_PORTABLE_MATH is
        # defined (the runtime's CMake does, XBOXRECOMP_PORTABLE_MATH), else
        # the host's libm.
        if m == "fsin":
            return ["recomp_x87_fsin(&fp_top(), &g_fp_cc); /* fsin */"]
        if m == "fcos":
            return ["recomp_x87_fcos(&fp_top(), &g_fp_cc); /* fcos */"]
        if m == "fsincos":
            # Replaces st0 with sin, then pushes cos. Order matters: the push
            # must see the sine already stored.
            return ["{ double _c; if (recomp_x87_fsincos(&fp_top(), &_c, &g_fp_cc))"
                    " fp_push(_c); } /* fsincos */"]
        if m == "fptan":
            # st0 = tan(st0), then push 1.0. The constant push is not decoration:
            # callers use it as the denominator of a subsequent fdiv. For an inf
            # or NaN operand the hardware pushes the NaN instead, so the helper
            # hands back what to push.
            return ["{ double _p; if (recomp_x87_fptan(&fp_top(), &_p, &g_fp_cc))"
                    " fp_push(_p); } /* fptan */"]
        if m == "fpatan":
            # st1 = atan2(st1, st0), pop. Argument order is st1 over st0.
            return [f"{{ fp_st1() = recomp_atan2(fp_st1(), fp_top()); fp_pop(); }}"
                    f" /* fpatan */"]
        if m == "fyl2x":
            # st1 = st1 * log2(st0), pop.
            return [f"{{ fp_st1() = fp_st1() * recomp_log2(fp_top()); fp_pop(); }}"
                    f" /* fyl2x */"]
        if m == "fyl2xp1":
            return [f"{{ fp_st1() = fp_st1() * (recomp_log1p(fp_top()) / 0.69314718055994530942); fp_pop(); }}"
                    f" /* fyl2xp1 */"]
        if m == "f2xm1":
            return ["fp_top() = recomp_expm1(fp_top() * 0.69314718055994530942); /* f2xm1 */"]
        if m in ("fprem", "fprem1"):
            # Both leave the remainder in st0 and clear C2 to say "complete".
            # fprem truncates toward zero, fprem1 rounds to nearest (IEEE), which
            # is the difference between fmod and remainder.
            # C2 has to be written, not just described: the CRT's fmod and its
            # trig fallback loop `fprem; fnstsw ax; sahf; jp` until C2 clears,
            # and an out-of-range fsin before it leaves C2 set. The quotient's
            # low bits go to C0/C3/C1 (recomp_x87_fprem): octant reductions
            # read them (Gun Metal, maxscipio's XboxXBERecomp 0039247, MIT).
            ieee = 0 if m == "fprem" else 1
            return [f"recomp_x87_fprem(&fp_top(), fp_st1(), {ieee}, &g_fp_cc); /* {m} */"]
        if m == "fscale":
            # recomp_fscale bounds the exponent and gives the x87's answers
            # for NaN/inf operands (recomp_types.h; MarkPremier 9ddfaef5).
            return ["fp_top() = recomp_fscale(fp_top(), fp_st1()); /* fscale */"]
        if m == "frndint":
            # Rounds under the guest's x87 RC bits, like FIST. rint() used the
            # host's rounding mode, which the guest's fldcw never reaches, so
            # MSVC's floor() and ceil() -- fldcw RC=down/up around a frndint --
            # both rounded to nearest: floor(2.7) returned 3. Code that indexes
            # a table with floor() then reads one entry past it (in one title,
            # a skeletal animation drew a frame of garbage bones per loop).
            return [f"fp_top() = recomp_frndint(fp_top(), g_fp_control_word);"
                    f" /* frndint */"]
        if m == "fldpi":
            return [f"fp_push(3.14159265358979323846); /* fldpi */"]
        if m == "fldl2e":
            return [f"fp_push(1.44269504088896340736); /* fldl2e */"]
        if m == "fldl2t":
            return [f"fp_push(3.32192809488736234787); /* fldl2t */"]
        if m == "fldlg2":
            return [f"fp_push(0.30102999566398119521); /* fldlg2 */"]
        if m == "fldln2":
            return [f"fp_push(0.69314718055994530942); /* fldln2 */"]
        if m == "ftst":
            # ftst sets only C3/C2/C0, not EFLAGS (SDM FTST), so g_fp_cmp
            # (the fcomi family's) stays; see the fcom arm below.
            return ["{ int _fc = RECOMP_FCMP(fp_top(), 0.0); "
                    "g_fp_cc = RECOMP_FCMP_CC(_fc); } /* ftst */"]
        if m == "fxam":
            return ["g_fp_cc = recomp_fxam(fp_top()); /* fxam */"]
        if m == "fxch":
            # fxch st(i) swaps st0 with st(i); the bare form is st(1). Was
            # hardcoded to st1, so fxch st(2)/st(3)/st(4) (86/7/1 sites in Halo)
            # swapped the wrong slot -- corrupting the FP stack in the camera
            # basis builder that feeds world_to_view.
            # Capstone reports fxch with BOTH operands -- (st(0), st(i)) -- and
            # it is the only x87 form that does; fadd/fcom/fld st(i) all come
            # through with the explicit register alone. Reading ops[0] therefore
            # picked up the implicit st(0) and emitted a swap of st0 with
            # itself, so every `fxch st(i)` was a silent no-op.
            i = (self._st_index(ops[-1].reg)
                 if (ops and ops[-1].type == "reg" and ops[-1].reg) else 1)
            dst = self._st_expr(i)
            return [f"{{ double _t = fp_top(); fp_top() = {dst}; {dst} = _t; }}"
                    f" /* fxch {insn.op_str} */"]
        if m in ("fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp"):
            # Compare st0 against the operand, not always st1. `fcomp [mem]`
            # compares st0 with the memory value; only the no-operand form
            # compares st0 with st1. Getting this wrong made every float compare
            # against a constant read a garbage st1 -- Halo's camera FOV and
            # world_to_view checks both fed on it.
            rhs = self._fcom_rhs(ops)
            # Pop count is in the mnemonic and was being ignored: fcom/fucom pop
            # nothing, fcomp/fucomp pop once, fcompp/fucompp pop twice. Emitting
            # zero pops for every form leaked a stack slot on each fcomp -- and
            # float compares are everywhere -- so g_fp_top drifted and later fld
            # st(i)/faddp read the wrong slots. valid_real_matrix4x3 calls the
            # leaking per-vector check three times, then its own dot products ran
            # on a drifted stack: an orthonormal matrix failed non-deterministically
            # at render_cameras.c:458. Compare first (rhs may be fp_st1()), then pop.
            # These status-word compares set only C3/C2/C0 (SDM FCOM/FUCOM:
            # EFLAGS are not touched), so g_fp_cmp -- what an fcomi put in
            # EFLAGS -- is not theirs: `fucomi st(2); fucomp st(1); sete al`
            # answered the sete from the fucomp (difftest sequences). The
            # compare goes through a local once: the macros repeat operands.
            npop = 2 if m.endswith("pp") else (1 if m.endswith("p") else 0)
            pops = " fp_pop();" * npop
            return [f"{{ int _fc = RECOMP_FCMP(fp_top(), {rhs});"
                    " g_fp_cc = RECOMP_FCMP_CC(_fc); }"
                    f"{pops} /* {m} {insn.op_str} */"]
        if m in ("fcompi", "fcomip", "fucomi", "fucompi", "fucomip", "fcomi"):
            # These set EFLAGS directly (CF, ZF, PF) from FPU comparison
            # fcompi/fucompi pop st(0) after comparing; fcomi/fucomi do not
            pops = m.endswith("pi") or m.endswith("ip")
            pop_code = " fp_pop();" if pops else ""
            rhs = self._fcom_rhs(ops)
            # CF for adc/sbb/rcl/rcr after it, which read _cf: below or
            # unordered (the jcc conditions read g_fp_cmp themselves). It was
            # never written, so `fcomip; sbb eax, eax` took the carry of
            # whatever set _cf before (tools/difftest seq, 2026-12-11).
            carry = (" _cf = (g_fp_cmp < 0 || g_fp_cmp == 2);"
                     if self.needs_cf else "")
            return [f"g_fp_cmp = RECOMP_FCMP(fp_top(), {rhs});"
                    f"{pop_code}{carry} /* {m} */"]
        if m == "fnstsw":
            # `fnstsw ax` after an FPU compare is half of the pre-SSE float
            # branch idiom `fcomp; fnstsw ax; test ah, mask; j(p/np/z/nz)`.
            # Put the compare's C3/C2/C0 condition bits into ah so the following
            # test reads a real value instead of stale eax. g_fp_cc holds them
            # from the last FSW compare (RECOMP_FCMP_CC; the fcomi family does
            # not touch them, SDM FCOMI); the FPU sets C3 on equal (ah bit 6 = 0x40) and
            # C0 on less-than (ah bit 0 = 0x01), C2 only on unordered (NaN),
            # which non-NaN game math does not hit.
            # The status word also carries TOP in bits 11-13, which lands in
            # AH bits 3-5. We model TOP (it is g_fp_top), so emit it: leaving it
            # out made `fnstsw ax` disagree with the hardware on every AH read
            # taken while the stack was non-empty. The exception-flag byte (AL)
            # we do not model and it is zero after masked, clean operations.
            # C3/C2/C0 as the hardware sets them: unordered is C3|C2|C0, and
            # `test ah, 0x44; jp` -- the standard isnan idiom -- reads exactly
            # those two bits. Reporting equal for a NaN compare sends every
            # float classification in a title down the wrong branch.
            status = "(uint16_t)(((g_fp_top & 7u) << 11) | g_fp_cc)"
            if insn.op_str.strip() in ("ax", "eax"):
                # `fnstsw ax` writes the whole of AX, not just AH.
                return [f"eax = (eax & 0xFFFF0000u) | (uint32_t){status};"
                        " /* fnstsw ax <- fpu status */"]
            if ops and ops[0].type == "mem":
                return [f"MEM16({_fmt_mem(ops[0])}) = {status};"
                        f" /* fnstsw {insn.op_str} */"]
            if ops and ops[0].type == "reg":
                return [_fmt_set_reg(ops[0].reg, status)
                        + f" /* fnstsw {insn.op_str} */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fnstsw {insn.op_str} - no destination operand)")
        if m == "fnstcw":
            # The CRT reads the control word back to decide whether an
            # exception is masked, so it must be stored, not dropped.
            if ops and ops[0].type == "mem":
                return [f"MEM16({_fmt_mem(ops[0])}) = g_fp_control_word;"
                        f" /* fnstcw {insn.op_str} */"]
            if ops and ops[0].type == "reg":
                return [_fmt_set_reg(ops[0].reg, "g_fp_control_word")
                        + f" /* fnstcw {insn.op_str} */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fnstcw {insn.op_str} - no destination operand)")
        if m == "fldcw":
            if ops and ops[0].type == "mem":
                return [f"g_fp_control_word = MEM16({_fmt_mem(ops[0])});"
                        f" /* fldcw {insn.op_str} */"]
            if ops and ops[0].type == "reg":
                return [f"g_fp_control_word = (uint16_t)"
                        f"{_fmt_operand_read(ops[0])};"
                        f" /* fldcw {insn.op_str} */"]
            return self._unimplemented(insn, insn.mnemonic, f" (fldcw {insn.op_str} - no source operand)")
        if m == "fldz":
            return [f"fp_push(0.0); /* fldz */"]
        if m == "fld1":
            return [f"fp_push(1.0); /* fld1 */"]
        # TOP moves; the tag word is not modelled, so ffree is a no-op and
        # ffreep a plain pop. MSVC's tanf is `fptan; ffree st(0); fincstp;
        # fstp`: FPTAN pushes 1.0 above the tangent, ffree empties that
        # slot and fincstp steps TOP onto the tangent. Left as comments, the
        # fstp stored the 1.0, so a camera's view window was extent * 1
        # instead of extent * tan(fov / 2): in Burnout 3 the Crash Nav
        # globe (a 15-degree half angle) came out 3.7 times too small and
        # the garage too wide. Its race camera did not change with the fix
        # (BO-215).
        # These used to fall to the bare `/* FPU: ... */` comment at the
        # bottom, so they did nothing and said nothing (2026-11-23: DS2's gen
        # had 4 ficomp, MA2's 5 fcmovnbe and an fxtract, all three an
        # fnsave/frstor pair). A dropped ficomp is the dangerous one: no
        # compare and no pop, so every st(i) after it is one slot off.
        if m in ("ficom", "ficomp"):
            if ops and ops[0].type == "mem":
                acc = "SMEM16" if getattr(ops[0], "mem_size", 4) == 2 else "SMEM32"
                rhs = f"(double){acc}({_fmt_mem(ops[0])})"
                pops = " fp_pop();" if m == "ficomp" else ""
                # FICOM sets only C3/C2/C0, not EFLAGS (SDM FICOM), so
                # g_fp_cmp (the fcomi family's) stays, as for fcom.
                return [f"{{ int _fc = RECOMP_FCMP(fp_top(), {rhs});"
                        " g_fp_cc = RECOMP_FCMP_CC(_fc); }"
                        f"{pops} /* {m} {insn.op_str} */"]
            return self._unimplemented(insn, m, " (no memory operand)")
        if m == "fxtract":
            # st0 = x becomes the exponent, and the significand is pushed
            # above it: x = sig * 2^exp with 1 <= |sig| < 2. Zero gives an
            # exponent of -inf (the divide-by-zero case, masked), infinity
            # +inf with the infinity as significand, NaN both NaN.
            return ["{ double _x = fp_top(); int _e = 0;"
                    " if (_x == 0.0) { fp_top() = -INFINITY; fp_push(_x); }"
                    " else if (isinf(_x)) { fp_top() = INFINITY; fp_push(_x); }"
                    " else if (isnan(_x)) { fp_push(_x); }"
                    " else { double _s = frexp(_x, &_e) * 2.0;"
                    " fp_top() = (double)(_e - 1); fp_push(_s); } }"
                    " /* fxtract */"]
        if m in ("fninit", "finit"):
            return [self._fp_state_helper("recomp_fninit();") + f" /* {m} */"]
        if m in ("fnclex", "fclex"):
            # Clears the exception flags, which are not modelled.
            return [f"(void)0; /* {m}: exception flags are not modelled */"]
        if m == "fisttp":
            # SSE3: not on the Xbox's Pentium III, so a site is data the sweep
            # decoded as code [the sites seen so far]; marked, not modelled.
            return self._unimplemented(insn, m, " (SSE3, not on the Xbox's CPU)")
        if m.startswith("fcmov"):
            # Reached only when the block lifter had no flag setter it could
            # read the condition from (lift_basic_block handles the rest).
            return self._unimplemented(insn, m, " (no tracked flags for the condition)")
        if m == "fincstp":
            return ["g_fp_top = (g_fp_top + 1u) & 7u; /* fincstp */"]
        if m == "fdecstp":
            return ["g_fp_top = (g_fp_top + 7u) & 7u; /* fdecstp */"]
        if m == "ffree":
            return [f"/* ffree {insn.op_str}: tags are not modelled */"]
        if m == "ffreep":
            return [f"fp_pop(); /* ffreep {insn.op_str} */"]

        return self._unimplemented(insn, m, " (x87)")


def _is_rep_compare(insn):
    """REPE/REPNE CMPS or SCAS -- the prefixed forms that write `_flags`."""
    if not insn.mnemonic.startswith("rep"):
        return False
    text = f"{insn.mnemonic} {getattr(insn, 'op_str', '') or ''}"
    return any(f in text for f in ("cmpsb", "cmpsw", "cmpsd",
                                   "scasb", "scasw", "scasd"))


_READS_CF = re.compile(r"\b_cf\b")


def publish_flags(state, note="flags across call boundary", want=FLAG_ALL,
                  has_cf=True):
    """Write the tracked setter's CF/PF/ZF/SF/OF into g_eflags (upstream
    fdebc22b).

    Each flag comes from the condition a jcc on it would use (_make_condition),
    so the image and the branches agree, and a flag with no rule keeps the bit
    g_eflags held. The calls, rets and tail jumps whose far side reads the
    flags call it (FunctionTranslator._flag_boundaries), so flags a callee
    returns in reach the caller's jcc, and an entry that reads its caller's
    flags finds them. A state already in g_eflags (after popfd, or after a
    call) has nothing to write. pushfd builds its word with recomp_pushfd.

    An edge into a --join-flags join writes only `want`, the bits the join
    and the blocks after it read. has_cf False drops a bit whose rule reads
    _cf, for a function that does not declare it.
    """
    if not state or state[0] == "popfd":
        return []
    mask = 0
    bits = []
    for condition, bit in (("jb", 1), ("jp", 4), ("je", 0x40),
                           ("js", 0x80), ("jo", 0x800)):
        if not want & bit:
            continue
        value = _make_condition(condition, *state)
        if value and (has_cf or not _READS_CF.search(value[0])):
            mask |= bit
            bits.append(f"(({value[0]}) ? 0x{bit:X}u : 0u)")
    if not bits:
        return []
    return [f"g_eflags = (g_eflags & ~0x{mask:X}u) | "
            + " | ".join(bits) + f"; /* {note} */"]


def lift_basic_block(lifter, bb, flag_state=None):
    """
    Lift a basic block to C statements.
    Tracks flags to generate proper conditions for jcc/setcc/cmovcc.

    Args:
        lifter: Lifter instance
        bb: BasicBlock with instructions
        flag_state: tuple of (flag_setter_mnemonic, flag_operands) from
                    a preceding block, or None

    Returns:
        (stmts, flag_state) where stmts is a list of C statement strings
        and flag_state is a tuple for passing to the next block.
    """
    stmts = []
    insns = bb.instructions
    i = 0

    # Track the last instruction that set flags
    if flag_state:
        last_flag_setter, last_flag_ops = flag_state
    else:
        last_flag_setter = None
        last_flag_ops = []

    # What the block reads of the state it came in with, before anything of
    # its own replaces that state (identity, not equality: a setter that
    # happens to equal the incoming state is still a new state). The
    # translator's --join-flags uses it to know which bits each edge into a
    # join must write (adapted from apexJCL/xboxrecomp 6a09f50, MIT).
    # incoming_reads: bits a condition needs exactly (jcc, setcc, cmovcc,
    # fcmovcc, loope/loopne). incoming_soft: bits written as well as the
    # edges can (pushfd, lahf, a publishing boundary, a rep compare's ZF in),
    # which read a stale value before too. incoming_fallbacks: the readers the
    # incoming state could not answer, which compiled against `_flags`.
    in_setter, in_ops = last_flag_setter, last_flag_ops
    live = True
    lifter.incoming_reads = 0
    lifter.incoming_soft = 0
    lifter.incoming_fallbacks = []

    def read_incoming(bits, mnemonic=None, answered=True, soft=False):
        if not live:
            return
        if soft:
            lifter.incoming_soft |= bits
            return
        lifter.incoming_reads |= bits
        if not answered:
            lifter.incoming_fallbacks.append(mnemonic)

    while i < len(insns):
        curr = insns[i]
        if live and (last_flag_setter is not in_setter
                     or last_flag_ops is not in_ops):
            live = False

        # A call, ret or jump whose far side reads the flags publishes them
        # first (upstream fdebc22b).
        if curr.address in lifter.flag_publish_sites:
            read_incoming(FLAG_ALL, soft=True)
            stmts.extend(publish_flags(
                (last_flag_setter, last_flag_ops) if last_flag_setter else None))

        # Try cmp/test + jcc pattern first (2-instruction match), unless the
        # jcc is a publishing site, which needs the setter's state first.
        match = (None if i + 1 < len(insns)
                 and insns[i + 1].address in lifter.flag_publish_sites
                 else try_match_cmp_jcc(insns, i, lifter=lifter))
        if match:
            stmt, consumed = match
            flag_insn = insns[i]
            # The fused form tests the operands inline, but the flags stay live
            # for any later jcc, and that one reads the snapshot. Emit the
            # snapshot here too or those temps are stale - which silently sends
            # every reusing branch the wrong way.
            # Snapshot and record the same normalised form, or a later jcc
            # reads `cmp X, 0` state out of `test X, X` temps.
            last_flag_setter, last_flag_ops = normalise_zero_test(
                flag_insn.mnemonic, list(flag_insn.operands))
            if flag_insn.mnemonic in ("cmp", "test") and len(flag_insn.operands) >= 2:
                stmts.extend(lifter._snapshot_flags(
                    flag_insn, last_flag_ops, last_flag_setter))
            # --patches: a patch on the compare (cmp_u8 rewrites the
            # snapshot the fused jcc reads; a mark) goes between the two.
            if lifter.patches is not None:
                stmts.extend(lifter.patches.after(
                    flag_insn, needs_cf=lifter.needs_cf))
            stmts.append(stmt)
            i += consumed
            continue

        # Handle jecxz/jcxz specially (not flag-based)
        if curr.mnemonic in ("jecxz", "jcxz"):
            results = lifter._lift_jcc(curr)
            stmts.extend(results)
            i += 1
            continue

        # LOOP counts ECX down rather than reading a flag. LOOPE/LOOPNE also
        # test ZF, which only has an expression while a tracked instruction
        # still owns the flags.
        if curr.mnemonic in LOOP_JUMPS:
            zf_expr = None
            if curr.mnemonic != "loop" and last_flag_setter:
                probe = _make_condition(
                    "je" if curr.mnemonic == "loope" else "jne",
                    last_flag_setter, last_flag_ops)
                if probe:
                    zf_expr = probe[0]
            if curr.mnemonic != "loop":
                read_incoming(FLAG_ZF)
            stmts.extend(lifter._lift_loop(curr, zf_expr))
            i += 1
            continue

        # LAHF copies SF ZF AF PF CF into AH. It used to lift to a comment,
        # leaving AH as whatever EAX held, so every `ucomiss; lahf; test ah,
        # 0x44; jnp` -- MSVC's "is this float zero" -- answered at random.
        # Burnout 3 guards a divide with exactly that; the guard fell
        # through on 0, the 0/0 became the player's position, and the race
        # camera, every matrix and the stunt-distance readout went NaN.
        # The flags come from the tracked setter, through the same
        # conditions the jcc forms use. AF is not modelled and reads 0.
        if curr.mnemonic == "lahf":
            read_incoming(FLAG_CF | FLAG_PF | FLAG_ZF | FLAG_SF, soft=True)
        if curr.mnemonic == "lahf" and last_flag_setter:
            bits = []
            for jcc, bit in (("js", 0x80), ("je", 0x40), ("jp", 0x04),
                             ("jb", 0x01)):
                probe = _make_condition(jcc, last_flag_setter, last_flag_ops)
                if probe:
                    bits.append(f"(({probe[0]}) ? 0x{bit:02X}u : 0u)")
            stmts.append("eax = (eax & 0xFFFF00FFu) | ((uint32_t)("
                         + " | ".join(bits + ["0x02u"])
                         + f") << 8); /* lahf ({last_flag_setter}) */")
            i += 1
            continue

        # PUSHFD with a tracked setter: the flags that setter can answer come
        # from the same conditions lahf and the jcc forms use, the rest of the
        # word from g_eflags (see the pushfd arm of lift_instruction). AF is
        # not modelled and, as for lahf, reads 0. A CF/PF/ZF/SF/OF the setter
        # has no rule for also reads 0, and the site carries a RECOMP_UNIMPL
        # naming those flags, so the gap is visible at run time and in the
        # translator's tally. After stc/clc/cmc only CF is known. After popfd,
        # g_eflags already holds every flag.
        if curr.mnemonic in ("pushfd", "pushf"):
            read_incoming(FLAG_ALL, soft=True)
        if (curr.mnemonic in ("pushfd", "pushf") and last_flag_setter
                and last_flag_setter != "popfd"):
            known, bits, missing = 0x010, [], []
            for jcc, bit, name in (("jb", 0x001, "CF"), ("jp", 0x004, "PF"),
                                   ("je", 0x040, "ZF"), ("js", 0x080, "SF"),
                                   ("jo", 0x800, "OF")):
                known |= bit
                probe = _make_condition(jcc, last_flag_setter, last_flag_ops)
                if probe:
                    bits.append(f"(({probe[0]}) ? 0x{bit:03X}u : 0u)")
                else:
                    missing.append(name)
            shown = (last_flag_ops[0] if last_flag_setter == "__rot"
                     else last_flag_setter)
            if missing:
                text = (f"pushfd: {','.join(missing)} not rebuilt from "
                        f"{shown}, read as 0")
                lifter.unimplemented.setdefault("pushfd (flags)", []).append(
                    curr.address)
                stmts.append(f'RECOMP_UNIMPL("{text}", 0x{curr.address:08X}u);')
            word = (f"recomp_pushfd(0x{known:03X}u, "
                    + (" | ".join(bits) if bits else "0u") + ")")
            if curr.mnemonic == "pushf":     # 66 9C: the low word, 2 bytes
                stmts.append(f"esp -= 2; MEM16(esp) = (uint16_t){word};"
                             f" /* pushf ({shown}) */")
            else:
                stmts.append(f"PUSH32(esp, {word}); /* pushfd ({shown}) */")
            i += 1
            continue

        # Check if this instruction uses flags (jcc, setcc, cmovcc)
        if curr.is_cond_jump:
            read_incoming(cond_bits(curr.mnemonic), curr.mnemonic,
                          bool(last_flag_setter and _make_condition(
                              curr.mnemonic, last_flag_setter, last_flag_ops)))
        if curr.is_cond_jump and last_flag_setter:
            result = _make_condition(
                curr.mnemonic, last_flag_setter, last_flag_ops)
            if result:
                cond_expr, desc = result
                target = curr.jump_target
                stmt = _emit_cond_goto(
                    cond_expr, curr.mnemonic, desc, target, lifter)
                stmts.append(stmt)
                i += 1
                continue

        # setp/setnp read PF, which is how `fnstsw ax; sahf; setp al` turns
        # C2 into a value; every setter's PF already has a jp/jnp rule.
        if (curr.mnemonic in SETCC_MNEMONICS
                and len(curr.operands) >= 1):
            read_incoming(cond_bits(curr.mnemonic), curr.mnemonic,
                          bool(last_flag_setter and _make_setcc_value(
                              curr.mnemonic, last_flag_setter, last_flag_ops)))
        if (curr.mnemonic in SETCC_MNEMONICS
                and last_flag_setter and len(curr.operands) >= 1):
            cond = _make_setcc_value(
                curr.mnemonic, last_flag_setter, last_flag_ops)
            if cond:
                stmts.append(
                    _fmt_operand_write(curr.operands[0],
                                       f"({cond}) ? 1 : 0")
                    + f" /* {curr.mnemonic} */")
                i += 1
                continue

        if (curr.mnemonic in CMOVCC_MNEMONICS
                and len(curr.operands) >= 2):
            read_incoming(cond_bits(curr.mnemonic), curr.mnemonic,
                          bool(last_flag_setter and _make_cmovcc_cond(
                              curr.mnemonic, last_flag_setter, last_flag_ops)))
        if (curr.mnemonic in CMOVCC_MNEMONICS
                and last_flag_setter and len(curr.operands) >= 2):
            cond = _make_cmovcc_cond(
                curr.mnemonic, last_flag_setter, last_flag_ops)
            if cond:
                src = _fmt_operand_read(curr.operands[1])
                stmts.append(
                    f"if ({cond}) "
                    + _fmt_operand_write(curr.operands[0], src)
                    + f" /* {curr.mnemonic} */")
                i += 1
                continue

        # FCMOVcc: st(0) = st(i) when the EFLAGS condition holds -- the same
        # conditions as the integer jcc, read from the same tracked setter
        # (fcomi/fucomi usually). It was a bare comment before 2026-11-23, so
        # the move never happened: MA2 has five fcmovnbe.
        _FCMOV_JCC = {"fcmovb": "jb", "fcmove": "je", "fcmovbe": "jbe",
                      "fcmovu": "jp", "fcmovnb": "jae", "fcmovne": "jne",
                      "fcmovnbe": "ja", "fcmovnu": "jnp"}
        if (curr.mnemonic in _FCMOV_JCC and curr.operands
                and curr.operands[-1].type == "reg"):
            read_incoming(cond_bits(curr.mnemonic), curr.mnemonic,
                          bool(last_flag_setter and _make_condition(
                              _FCMOV_JCC[curr.mnemonic],
                              last_flag_setter, last_flag_ops)))
        if (curr.mnemonic in _FCMOV_JCC and last_flag_setter
                and curr.operands and curr.operands[-1].type == "reg"):
            result = _make_condition(_FCMOV_JCC[curr.mnemonic],
                                     last_flag_setter, last_flag_ops)
            if result:
                src = lifter._st_expr(lifter._st_index(curr.operands[-1].reg))
                stmts.append(f"if ({result[0]}) fp_top() = {src};"
                             f" /* {curr.mnemonic} {curr.op_str} */")
                i += 1
                continue

        # NEG sets CF when its operand is nonzero. Preserve that value when
        # a later SBB/ADC consumes it, skipping over EFLAGS-preserving
        # instructions (e.g. neg eax; push edi; sbb eax, eax).
        if curr.mnemonic == "neg":
            j = i + 1
            while (j < len(insns)
                    # popfd is no longer in _EFLAGS_PRESERVE, so the set
                    # carries this now; it used to need naming here, which is
                    # how the inconsistency was visible in the first place.
                    and insns[j].mnemonic in _EFLAGS_PRESERVE
                    and not insns[j].is_branch
                    and not insns[j].is_call
                    and not insns[j].is_ret):
                j += 1
            preserve = (j < len(insns)
                        and insns[j].mnemonic in ("sbb", "adc"))
            results = lifter._lift_neg(
                curr, curr.operands, preserve_carry=preserve)
        else:
            results = lifter.lift_instruction(insns[i])
            # A REPE/REPNE compare whose count is zero leaves EFLAGS alone,
            # but `_flags` would keep whatever it last held -- 0 on entry --
            # so the je after it read "not equal" where the hardware reads
            # the ZF of the instruction before. MSVC's basic_string::compare
            # is `xor eax, eax; repe cmpsb; je` with the count = the shorter
            # length, so comparing against an empty string took the wrong
            # arm. Load the incoming ZF first, when a tracked setter has one.
            if _is_rep_compare(curr):
                read_incoming(FLAG_ZF, soft=True)
            # A rotate by a register count of zero keeps CF; load it into
            # _cf first when the setter before keeps it elsewhere.
            if (curr.mnemonic in ("rol", "ror") and lifter.needs_cf
                    and len(curr.operands) >= 2
                    and curr.operands[1].type != "imm" and last_flag_setter):
                cf = _make_condition("jb", last_flag_setter, last_flag_ops)
                if cf and cf[0] != "_cf":
                    stmts.append(f"_cf = ({cf[0]}) ? 1 : 0;"
                                 " /* CF in: a zero count keeps it */")
            if _is_rep_compare(curr) and last_flag_setter:
                zf = _make_condition("je", last_flag_setter, last_flag_ops)
                if zf:
                    stmts.append(f"_flags = ({zf[0]}) ? 1 : 0;"
                                 " /* ZF in: a zero count keeps it */")
        stmts.extend(results)
        if lifter.patches is not None:
            stmts.extend(lifter.patches.after(
                curr, needs_cf=lifter.needs_cf))

        # Track flag-setting instructions
        if (curr.mnemonic in _BARE_STRING_COMPARES
                and not _has_xmm_operand(curr.operands)):
            # A single cmps/scas sets the flags like cmp. "cmpsd" is also
            # the SSE2 scalar compare, which is why it sits in
            # _EFLAGS_PRESERVE and has to be caught before that test.
            last_flag_setter = curr.mnemonic
            last_flag_ops = list(curr.operands)
        elif curr.mnemonic in _SSE_CMP_NAMED:
            pass  # SSE compares write a mask, not EFLAGS
        elif (curr.mnemonic in ("shl", "sal", "shr", "sar")
              and Lifter._zero_count(curr.operands)) or (
                curr.mnemonic in ("shld", "shrd")
                and Lifter._zero_count(curr.operands[1:])):
            pass  # a zero count leaves every flag as it was
        elif (curr.mnemonic in ("shl", "sal", "shr", "sar")
              and len(curr.operands) >= 2 and curr.operands[1].type != "imm"):
            # The count may be zero at run time (_shift_count_guard). A
            # previous shift by a register is not kept underneath: its answer
            # reads _shz, which this shift has just overwritten.
            setter, ops = normalise_zero_test(curr.mnemonic,
                                              list(curr.operands))
            prev, prev_ops = last_flag_setter, last_flag_ops
            if prev == "__shift_cl":
                prev, prev_ops = None, []
            last_flag_setter = "__shift_cl"
            last_flag_ops = [setter, ops, prev, prev_ops]
        elif (curr.mnemonic in ("rol", "ror") and len(curr.operands) >= 2
              and curr.operands[1].type == "imm"
              and not curr.operands[1].imm & 31):
            pass  # a zero count leaves every flag as it was
        elif curr.mnemonic in ("rol", "ror"):
            # CF and OF are the rotate's; ZF, SF and PF stay the previous
            # setter's, which the state carries (_make_condition "__rot").
            if last_flag_setter == "__rot":
                prev = (last_flag_ops[2], last_flag_ops[3])
            else:
                prev = (last_flag_setter, last_flag_ops)
            last_flag_setter = "__rot"
            last_flag_ops = [curr.mnemonic, list(curr.operands), *prev]
        elif curr.mnemonic in FLAG_SETTERS:
            last_flag_setter, last_flag_ops = normalise_zero_test(
                curr.mnemonic, list(curr.operands))
        elif curr.mnemonic in ("stc", "clc", "cmc"):
            # CF is now _cf (the lift writes it); nothing else is tracked.
            last_flag_setter = "__cf_only"
            last_flag_ops = []
        elif curr.mnemonic in ("popfd", "popf", "aam", "aad"):
            # Every flag now comes from the image popfd loaded (or the one
            # aam/aad wrote).
            last_flag_setter = "popfd"
            last_flag_ops = []
        elif curr.mnemonic in _FLAGS_UNDEFINED:
            # Flags are undefined after these - clear tracking
            last_flag_setter = None
            last_flag_ops = []
        elif curr.mnemonic in _EFLAGS_SETTERS:
            # Additional flag-setting instructions
            last_flag_setter, last_flag_ops = normalise_zero_test(
                curr.mnemonic, list(curr.operands))
        elif curr.is_call:
            # After a call the flags are the callee's: g_eflags, which it
            # published if anything here reads them (upstream fdebc22b). The
            # setter from before the call is stale.
            last_flag_setter, last_flag_ops = "popfd", []
            if lifter.needs_cf and curr.address in lifter.flag_live_returns:
                stmts.append("_cf = g_eflags & 1u; /* callee carry */")
        elif curr.mnemonic in _EFLAGS_PRESERVE:
            pass  # These don't affect EFLAGS
        elif curr.mnemonic in ("fcompi", "fcomip", "fucomi", "fucompi",
                                "fucomip", "fcomi"):
            # FPU compare-to-EFLAGS: sets CF, ZF, PF directly
            last_flag_setter = curr.mnemonic
            last_flag_ops = list(curr.operands)
        elif curr.mnemonic == "sahf":
            # sahf loads AH into flags - typically after fnstsw ax
            # in the fcomp/fnstsw/sahf pattern for FPU comparisons
            last_flag_setter = "sahf"
            last_flag_ops = list(curr.operands)
        elif curr.mnemonic.startswith("f") or curr.mnemonic.startswith("cmov"):
            pass  # FPU and already-handled CMOVcc
        elif curr.mnemonic.startswith("j"):
            pass  # Jumps don't set flags
        elif curr.mnemonic.startswith("set"):
            pass  # SETcc doesn't set flags
        elif curr.mnemonic.startswith("rep"):
            # rep movsb/movsd = data copy, preserves flags
            # repe cmpsb/repne scasb = comparison, sets flags
            rest = curr.op_str.strip() if hasattr(curr, 'op_str') else ""
            raw_m = curr.mnemonic
            # Every width sets flags, not just the byte forms: a
            # `repe cmpsd` left the xor before it as the tracked setter, so
            # the sbb that follows read the xor's CF instead of the compare's.
            _cmp_forms = ("cmpsb", "cmpsw", "cmpsd",
                          "scasb", "scasw", "scasd")
            if any(f in raw_m for f in _cmp_forms):
                last_flag_setter = raw_m
                last_flag_ops = list(curr.operands)
            elif any(f in rest for f in _cmp_forms):
                last_flag_setter = raw_m
                last_flag_ops = list(curr.operands)
            else:
                pass  # rep movs/stos = data movement, flags preserved
        else:
            # Unknown instruction - conservatively clear flag state
            last_flag_setter = None
            last_flag_ops = []

        i += 1

    out_flag_state = (last_flag_setter, last_flag_ops) if last_flag_setter else None
    return stmts, out_flag_state
