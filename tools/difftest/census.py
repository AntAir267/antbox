"""How often a game's code reads flags right after a given instruction.

  python -m tools.difftest census XBE FUNCTIONS_JSON [XBE FUNCTIONS_JSON ...]

For every flag reader (jcc, setcc, cmovcc, adc/sbb/rcl/rcr, pushfd, lahf,
fcmovcc) it walks back through the instructions in front of it that leave the
flags it reads alone, to the instruction that last wrote them, and counts
(writer form, reader). The walk is linear within the function and stops at a
label it cannot see past (a jump into the middle is not tracked), so the
numbers are a floor. Used to rank the divergences difftest finds by whether
compiled code ever reaches them.
"""
import json
import sys
from collections import Counter

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as XC

from tools.recomp import config

# capstone's EFLAGS bits (detail.eflags)
_MOD = {
    "CF": XC.X86_EFLAGS_MODIFY_CF | XC.X86_EFLAGS_RESET_CF | XC.X86_EFLAGS_SET_CF | XC.X86_EFLAGS_UNDEFINED_CF,
    "ZF": XC.X86_EFLAGS_MODIFY_ZF | XC.X86_EFLAGS_RESET_ZF | XC.X86_EFLAGS_SET_ZF | XC.X86_EFLAGS_UNDEFINED_ZF,
    "SF": XC.X86_EFLAGS_MODIFY_SF | XC.X86_EFLAGS_RESET_SF | XC.X86_EFLAGS_SET_SF | XC.X86_EFLAGS_UNDEFINED_SF,
    "OF": XC.X86_EFLAGS_MODIFY_OF | XC.X86_EFLAGS_RESET_OF | XC.X86_EFLAGS_SET_OF | XC.X86_EFLAGS_UNDEFINED_OF,
    "PF": XC.X86_EFLAGS_MODIFY_PF | XC.X86_EFLAGS_RESET_PF | XC.X86_EFLAGS_SET_PF | XC.X86_EFLAGS_UNDEFINED_PF,
}
_TEST = {"CF": XC.X86_EFLAGS_TEST_CF, "ZF": XC.X86_EFLAGS_TEST_ZF,
         "SF": XC.X86_EFLAGS_TEST_SF, "OF": XC.X86_EFLAGS_TEST_OF,
         "PF": XC.X86_EFLAGS_TEST_PF}


def _form(insn):
    ops = insn.op_str
    width = ""
    if insn.operands:
        width = str(insn.operands[0].size * 8)
    kind = ",".join("r" if o.type == XC.X86_OP_REG else "m" if o.type == XC.X86_OP_MEM else "i"
                    for o in insn.operands)
    if insn.mnemonic in ("shl", "shr", "sar", "rol", "ror", "rcl", "rcr", "sal") and \
            len(insn.operands) == 2 and insn.operands[1].type == XC.X86_OP_REG:
        kind += "(cl)"
    prefix = ""
    if insn.prefix[0] in (0xF2, 0xF3):
        prefix = "rep "
    return f"{prefix}{insn.mnemonic} {kind}/{width}"


def census(xbe, functions_json, counts, max_back=12):
    config.configure_from_xbe(xbe)
    data = open(xbe, "rb").read()
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    funcs = json.load(open(functions_json))
    for f in funcs:
        start, end = int(f["start"], 16), int(f["end"], 16) if isinstance(f["end"], str) else f["end"]
        off = config.va_to_file_offset(start)
        if off is None or end <= start:
            continue
        insns = list(md.disasm(data[off:off + (end - start)], start))
        for i, ins in enumerate(insns):
            if ins.mnemonic.startswith("f") and not ins.mnemonic.startswith("fcmov"):
                continue
            reads = [k for k, bit in _TEST.items() if ins.eflags & bit]
            if not reads:
                continue
            need = set(reads)
            for j in range(i - 1, max(-1, i - 1 - max_back), -1):
                w = insns[j]
                if w.group(XC.X86_GRP_JUMP) or w.group(XC.X86_GRP_CALL) or w.group(XC.X86_GRP_RET):
                    break
                if w.mnemonic.startswith("f") and not w.mnemonic.startswith(("fcomi", "fucomi")):
                    continue        # x87: capstone's flag field is the FPU's there
                wrote = {k for k, bit in _MOD.items() if w.eflags & bit}
                hit = wrote & need
                if hit:
                    counts[(_form(w), ins.mnemonic, "".join(sorted(hit)))] += 1
                    need -= hit
                if not need:
                    break


def main(argv):
    if len(argv) < 2 or len(argv) % 2:
        print(__doc__)
        return 2
    counts = Counter()
    for k in range(0, len(argv), 2):
        census(argv[k], argv[k + 1], counts)
    for (w, r, fl), n in counts.most_common():
        print(f"{n:7d}  {w:28s} -> {r:8s} {fl}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
