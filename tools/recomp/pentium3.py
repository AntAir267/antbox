"""The Xbox CPU's reading of 66-prefixed MMX opcodes (sweep 2026-12-13 L133).

The Xbox has a Pentium III-class CPU: MMX and SSE, no SSE2. On a CPU with
SSE2, `66 0F FC /r` is `paddb xmm, xmm/m128`; on the Pentium III the SSE2
reading does not exist and the opcode is MMX `paddb mm, mm/m64` with an
operand-size prefix that does nothing. Capstone (and Unicorn, the difftest
reference) model a CPU with SSE2, so every tool that decodes guest code
asks this module first and decodes the bytes without the 66 instead.

Evidence. Intel's IA-32 SDM vol. 1 (253665-021, September 2006), sec.
9.6.9, Table 9-3, p. 9-15: the operand-size prefix on MMX instructions is
"Reserved and may result in unpredictable behavior" [verified: read].
Intel's 1996 MMX Programmer's Reference Manual (243007-002) is said to call
it ignored [unchecked: the copy at bitsavers refused the fetch]. xbemu (b63fe953, GPL; idea only, not
its code) found such encodings in a shipped title (Dr. Muto), which rules
out a fault on the console in practice. That the prefix is ignored on the
Xbox CPU is [guess: inference, no console test]; a console result showing
#UD for some form overrides the table below.

Only opcodes the Pentium III has an MMX (or SSE-integer) form of are
mapped. The SSE2-only ones (paddq D4, pmuludq F4, psubq FB, punpck[lh]qdq
6C/6D, movq D6, psrldq/pslldq 73 /3 /7) have no Pentium III meaning and
keep the decoder's; so does any 66 together with F2/F3 (another mandatory
prefix, another instruction) or with LOCK (#UD on MMX, the same table).
66 0F 77 (emms) is one Capstone and Unicorn reject outright: the lifter's
decode streams and the reference's rewrite take it as emms.
"""

LEGACY_PREFIXES = frozenset((0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65,
                              0x66, 0x67, 0xF0, 0xF2, 0xF3))

# Second opcode byte (after 0F) of each MMX / SSE-integer instruction the
# Pentium III has: SDM vol. 2 opcode map, the entries without a 66 column
# that are MMX on mm registers.
PENTIUM3_MMX_OPCODES = frozenset(
    list(range(0x60, 0x6C))                  # punpckl*, pack*, pcmpgt*, punpckh*
    + [0x6E, 0x6F,                           # movd mm, r/m32; movq mm, mm/m64
       0x70, 0x71, 0x72, 0x73,               # pshufw; shift-by-immediate groups
       0x74, 0x75, 0x76,                     # pcmpeq*
       0x77,                                 # emms (no ModRM; Capstone rejects 66 0F 77)
       0x7E, 0x7F,                           # movd r/m32, mm; movq mm/m64, mm
       0xC4, 0xC5,                           # pinsrw, pextrw
       0xD1, 0xD2, 0xD3, 0xD5, 0xD7]         # psrl*, pmullw, pmovmskb
    + list(range(0xD8, 0xE6))                # psubus*, pminub, pand, paddus*,
                                             # pmaxub, pandn, pavgb, psra*,
                                             # pavgw, pmulhuw, pmulhw
    + [0xE7]                                 # movntq
    + list(range(0xE8, 0xF0))                # psubs*, pminsw, por, padds*,
                                             # pmaxsw, pxor
    + [0xF1, 0xF2, 0xF3, 0xF5, 0xF6, 0xF7,   # psll*, pmaddwd, psadbw, maskmovq
       0xF8, 0xF9, 0xFA, 0xFC, 0xFD, 0xFE])  # psub*, padd*

# The shift groups: which /digit is an MMX instruction (73 /3 and /7 are
# SSE2's psrldq/pslldq, xmm only).
_GROUP_DIGITS = {0x71: (2, 4, 6), 0x72: (2, 4, 6), 0x73: (2, 6)}
# ModRM forms the opcode has at all: the immediate shifts, pextrw, pmovmskb
# and maskmovq take registers only; movntq stores to memory only.
_REGISTER_ONLY = frozenset((0x71, 0x72, 0x73, 0xC5, 0xD7, 0xF7))
_MEMORY_ONLY = frozenset((0xE7,))


def _opsize_prefix_end(raw):
    """Where the prefixes of a 66-prefixed Pentium III MMX encoding end (the
    0F's index), or None for any other encoding."""
    i = 0
    seen = False
    while i < len(raw) and raw[i] in LEGACY_PREFIXES:
        if raw[i] in (0xF0, 0xF2, 0xF3):
            return None
        seen |= raw[i] == 0x66
        i += 1
    if not seen or i + 1 >= len(raw) or raw[i] != 0x0F:
        return None
    op = raw[i + 1]
    if op not in PENTIUM3_MMX_OPCODES:
        return None
    if op != 0x77:                      # every other one has a ModRM
        if i + 2 >= len(raw):
            return None
        modrm = raw[i + 2]
        digits = _GROUP_DIGITS.get(op)
        if digits is not None and (modrm >> 3) & 7 not in digits:
            return None
        reg_form = modrm >> 6 == 3
        if op in _REGISTER_ONLY and not reg_form or op in _MEMORY_ONLY and reg_form:
            return None
    return i


def mmx_without_opsize(raw):
    """One instruction's bytes without their 66 prefixes, if the Pentium III
    reads them as an MMX instruction that ignores the prefix; else None.

    The other prefixes stay, in their order; the result is one byte shorter
    for each 66 removed, and decodes as the MMX instruction. `raw` may run
    on past the instruction (only its prefixes, opcode and ModRM are read).
    """
    raw = bytes(raw)
    i = _opsize_prefix_end(raw)
    if i is None:
        return None
    return bytes(b for b in raw[:i] if b != 0x66) + raw[i:]


def opsize_as_nops(raw):
    """The prefix bytes of such an encoding rewritten for a CPU with SSE2:
    a NOP (90) for each 66, then the other prefixes in their order. Same
    length as the prefixes, so a reference CPU can run the MMX instruction
    at the guest's addresses. None for any other encoding."""
    raw = bytes(raw)
    i = _opsize_prefix_end(raw)
    if i is None:
        return None
    kept = bytes(b for b in raw[:i] if b != 0x66)
    return b"\x90" * (i - len(kept)) + kept
