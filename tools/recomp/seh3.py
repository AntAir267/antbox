"""
MSVC x86 structured exception handling (__try/__except/__finally): where an
__except block resumes.

The frame shape and the scope-table reading follow MisterAlex95/Xrecomp
tools/recomp/seh_frames.py (MIT), adapted to AntBox's anchors (cxx_eh.py).
The semantics of _except_handler3 are as documented by nxdk's
lib/xboxrt/vcruntime/excpt.cpp (MIT) and Microsoft's SEH documentation.

A function with __try links an EH3 registration into fs:[0], either through
the CRT helper

    push <locals size>              ; 6A/68
    push offset <scope table>       ; 68 <scope>
    call __SEH_prolog

which returns with ebp set for the caller and the record at ebp-10h, or
inline

    push -1 / push <scope table> / push offset _except_handler3
    mov eax, fs:[0] / push eax / mov fs:[0], esp

where the record is at esp (also ebp-10h). The record is

    -18h saved esp   -14h EXCEPTION_POINTERS*   -10h next   -0Ch handler
    -08h scope table   -04h try level            (all relative to ebp)

and the scope table an array of {enclosing level, filter, handler}. A
filter of 0 marks a __finally (the handler is a funclet that returns); with
a filter, the handler is the __except block, which _except_handler3 enters
after both unwinds by setting ebp to the frame's and jumping (a `call`, never
returned from) into the middle of the function. The block's first
instruction reloads esp from [ebp-18h].

A recompiled function cannot be entered in the middle, and the native frames
between the raise and the frame are still on the host stack. So, as for C++
catches, the lifter arms a native anchor where such a function links its
record (recomp_seh_anchor: the record and the function's resume targets),
gives each __except block a label (or, when the analysis made the block a
function of its own, resumes by tail call), and turns _except_handler3's
jump into the block into recomp_eh_continue, a longjmp back to the anchor.

The scope table has no length: it is one more than the highest try level the
function stores at [ebp-4] (Xrecomp's reading; a store it cannot evaluate
counts for nothing, and with none at all the table is read until an entry
stops looking like one).
"""

import struct

from . import config

# The first 24 bytes of MSVC 7.x's _except_handler3: push ebp / mov ebp, esp /
# sub esp, 8 / push ebx / push esi / push edi / push ebp / cld /
# mov ebx, [ebp+0Ch] / mov eax, [ebp+8] / test dword ptr [eax+4], 6.
# Every XDK title we have carries exactly one copy [verified: 10 XBEs, the
# 2026-12-10 SEH survey in ANTBOX.md].
EXCEPT_HANDLER3 = bytes.fromhex("558bec83ec0853565755fc8b5d0c8b4508f7400406000000")
# Where every EH3 record sits relative to the frame pointer of its function.
EH3_RECORD = -0x10

_MINUS_ONE = 0xFFFFFFFF
_MAX_SCOPE = 64
_UNKNOWN = object()
_REG32 = {"eax": "eax", "ax": "eax", "al": "eax", "ah": "eax",
          "ebx": "ebx", "bx": "ebx", "bl": "ebx", "bh": "ebx",
          "ecx": "ecx", "cx": "ecx", "cl": "ecx", "ch": "ecx",
          "edx": "edx", "dx": "edx", "dl": "edx", "dh": "edx",
          "esi": "esi", "si": "esi", "edi": "edi", "di": "edi",
          "ebp": "ebp", "bp": "ebp", "esp": "esp", "sp": "esp"}


def except_handler3s(xbe_data):
    """VAs of every copy of _except_handler3 in code sections."""
    found = set()
    for name, va, size, raw in config.SECTIONS:
        if not config.is_code_address(va):
            continue
        seg = xbe_data[raw:raw + size]
        p = seg.find(EXCEPT_HANDLER3)
        while p >= 0:
            found.add(va + p)
            p = seg.find(EXCEPT_HANDLER3, p + 1)
    return frozenset(found)


def _u32(xbe_data, va):
    off = config.va_to_file_offset(va)
    if off is None or off + 4 > len(xbe_data):
        return None
    return struct.unpack_from("<I", xbe_data, off)[0]


def _imm(op):
    return None if op is None or op.type != "imm" else op.imm & 0xFFFFFFFF


def _is_fs0(op):
    return (op.type == "mem" and op.mem_seg == "fs" and not op.mem_base
            and not op.mem_index and (op.mem_disp or 0) == 0)


def _is_ebp_minus4(op):
    return (op.type == "mem" and op.mem_base == "ebp" and not op.mem_index
            and op.mem_disp == -4 and not op.mem_seg)


def _try_level_stores(instructions):
    """The try levels a function stores at [ebp-4], in order; _UNKNOWN for a
    store a straight-line read cannot evaluate. MSVC enters a level with
    `mov [ebp-4], imm`, `and [ebp-4], 0` (level 0) or `mov [ebp-4], reg` with
    a register it zeroed or loaded just before (Xrecomp, MIT)."""
    regs, out = {}, []
    for insn in instructions:
        m, ops = insn.mnemonic, insn.operands
        if len(ops) == 2 and _is_ebp_minus4(ops[0]):
            src = ops[1]
            if m == "mov":
                if src.type == "imm":
                    out.append(src.imm & 0xFFFFFFFF)
                elif src.type == "reg":
                    out.append(regs.get(_REG32.get(src.reg), _UNKNOWN))
                else:
                    out.append(_UNKNOWN)
            elif m == "and" and src.type == "imm" and src.imm & 0xFFFFFFFF == 0:
                out.append(0)
            elif m == "or" and src.type == "imm" and src.imm & 0xFFFFFFFF == _MINUS_ONE:
                out.append(_MINUS_ONE)
            elif m in ("inc", "dec", "add", "sub", "xor", "and", "or"):
                out.append(_UNKNOWN)
            continue
        if len(ops) == 1 and m in ("inc", "dec") and _is_ebp_minus4(ops[0]):
            out.append(_UNKNOWN)
            continue
        if m == "call":
            for r in ("eax", "ecx", "edx"):
                regs.pop(r, None)
            continue
        if not ops or ops[0].type != "reg":
            continue
        dst = ops[0].reg
        full = _REG32.get(dst)
        if full is None:
            continue
        if (m in ("xor", "sub") and len(ops) == 2 and ops[1].type == "reg"
                and ops[1].reg == dst and dst == full):
            regs[full] = 0
        elif m == "mov" and len(ops) == 2 and ops[1].type == "imm" and dst == full:
            regs[full] = ops[1].imm & 0xFFFFFFFF
        elif m not in ("push", "cmp", "test") and not m.startswith("j"):
            regs.pop(full, None)
    return out


def scope_table(xbe_data, table, instructions):
    """[(enclosing, filter, handler)] of the scope table at `table`, as many
    entries as the function's try-level stores say (see the module text)."""
    stores = _try_level_stores(instructions)
    levels = [v for v in stores
              if v is not _UNKNOWN and v != _MINUS_ONE and v < _MAX_SCOPE]
    count = (max(levels) + 1) if levels else _MAX_SCOPE
    entries = []
    for i in range(count):
        base = table + 12 * i
        enclosing, filt, handler = (_u32(xbe_data, base), _u32(xbe_data, base + 4),
                                    _u32(xbe_data, base + 8))
        if None in (enclosing, filt, handler):
            break
        if enclosing != _MINUS_ONE and enclosing >= i:
            break
        if not config.is_code_address(handler) or (filt and not config.is_code_address(filt)):
            break
        entries.append((enclosing, filt, handler))
    return entries


def registrations(instructions, seh_prologs=(), handlers=()):
    """[(site, table, record)] for each EH3 registration in `instructions`:
    the instruction the record is live after, the scope table, and where the
    record is in C terms once that instruction has run ("ebp - 0x10u" after
    __SEH_prolog's read-back, "esp" after an inline `mov fs:[0], esp`).

    A `call` to one of `seh_prologs` whose last pushed immediate is the scope
    table; or an inline `mov fs:[0], esp` after `push -1 / push table /
    push handler` with handler one of `handlers` (_except_handler3)."""
    prologs, handlers = frozenset(seh_prologs or ()), frozenset(handlers or ())
    found, pushes = [], []
    for insn in instructions:
        m, ops = insn.mnemonic, insn.operands
        if m == "push" and len(ops) == 1:
            pushes.append(_imm(ops[0]))
            pushes = pushes[-8:]
            continue
        if m == "call" and getattr(insn, "call_target", None) in prologs:
            if pushes and pushes[-1] is not None:
                found.append((insn.address, pushes[-1], "ebp - 0x10u"))
            pushes = []
            continue
        if (m == "mov" and len(ops) == 2 and _is_fs0(ops[0])
                and ops[1].type == "reg" and ops[1].reg == "esp"):
            # push -1, push table, push handler, (mov eax, fs:[0]), push eax
            imms = pushes[:-1]
            if (len(imms) >= 3 and imms[-3] == _MINUS_ONE and imms[-2] is not None
                    and imms[-1] in handlers):
                found.append((insn.address, imms[-2], "esp"))
            pushes = []
            continue
        if m == "call" or m.startswith("j") or m == "ret":
            pushes = []
    return found


def function_sites(xbe_data, instructions, start, end, entries=(),
                   seh_prologs=(), handlers=()):
    """Map each EH3 registration in [start, end) that has an __except to
    (record, resume targets): the __except blocks inside [start, end), and
    those that are function entries in `entries` (a block the analysis made a
    function of its own is resumed by a tail call, as cxx_eh does)."""
    sites = {}
    for site, table, record in registrations(instructions, seh_prologs, handlers):
        conts = set()
        for _, filt, handler in scope_table(xbe_data, table, instructions):
            if filt and (start <= handler < end or handler in entries):
                conts.add(handler)
        if conts:
            sites[site] = (record, frozenset(conts))
    return sites


def _is_scope_handler_load(op):
    """[edi + ecx*4 + 8]: the handler field of the current scope entry, the
    way _except_handler3 indexes it (ecx = level * 3)."""
    return (op.type == "mem" and op.mem_base == "edi" and op.mem_index == "ecx"
            and op.mem_scale == 4 and op.mem_disp == 8 and not op.mem_seg)


def resume_sites(instructions, func_start, handlers):
    """In _except_handler3 (a function starting at one of `handlers`), the
    indirect call that enters the __except block: `call [edi+ecx*4+8]`, or
    `call eax` with eax last loaded from there (MSVC 7.1 clears the other
    registers in between). Returns {call address: target operand}."""
    if func_start not in handlers:
        return {}
    sites, eax_is_handler = {}, False
    for insn in instructions:
        m, ops = insn.mnemonic, insn.operands
        if m == "call" and len(ops) == 1:
            if _is_scope_handler_load(ops[0]):
                sites[insn.address] = ops[0]
            elif ops[0].type == "reg" and ops[0].reg == "eax" and eax_is_handler:
                sites[insn.address] = ops[0]
            if ops[0].type != "imm":
                eax_is_handler = False
            # A direct call (_NLG_Notify) is handed eax and leaves it.
            continue
        if ops and ops[0].type == "reg" and _REG32.get(ops[0].reg) == "eax" \
                and m not in ("push", "cmp", "test"):
            eax_is_handler = (m == "mov" and len(ops) == 2
                              and _is_scope_handler_load(ops[1]))
    return sites
