#!/usr/bin/env python3
"""A small NV2A vertex-program assembler, for the hardware-golden scenes (scenes.py).

    vsh.py FILE.vsh       prints the microcode, four words an instruction

It reads the assembly the nxdk_pgraph_tests shaders are written in (abaire's nv2a-vsh syntax, as far
as those shaders use it), so a scene can carry a test's shader source as text:

    mov oPos, iPos                 ; comments start with ';' or '//'
    #name vector 96                ; c[96] by name; "matrix4 N" names c[N..N+3], #name[i] a row
    %matmul4x4 r0 iPos #name       ; four DP4s, one per row
    mad r0.x, c[96].x, r1.x, -#name.y
    dp4 oD0.x, r6, c[96] + rsq r1.x, c[96].x     ; a MAC and an ILU op paired ('+'; or '+' opening
                                                 ; the next line)
    mov c[188], r1                 ; a constant write (CXT_WRITE_EN must be set)
    arl a0, iTex0 / mov oD0, c[a0.x + 3]

Two MAC ops with the same operation and sources, one to an output and one to a temp, make one
instruction writing both (as the hardware can). Unused source slots are encoded as v0.xyzw, an unused
output as 0xFF with no mask, a temp nobody writes as R7: what the nv2a-vsh assembler writes, checked
against the pairs in abaire/nv2a_vsh_cpu test/disassembler/test_basic.cpp (unlicence) in
test_vsh.py.

The microcode layout is src/kernel/nv2a_vsh_fields.h's (xemu's table): opcodes MAC NOP MOV MUL ADD
MAD DP3 DPH DP4 DST MIN MAX SLT SGE ARL = 0..13, ILU NOP MOV RCP RCC RSQ EXP LOG LIT = 0..7. MAC
reads A, B and C (ADD is A + C), ILU reads C. Inputs v0..v15; outputs oPos 0, oD0 3, oD1 4, oFog 5,
oPts 6, oB0 7, oB1 8, oT0..oT3 9..12. R12 read is oPos.
"""
import re
import sys

MAC_OPS = {'nop': 0, 'mov': 1, 'mul': 2, 'add': 3, 'mad': 4, 'dp3': 5, 'dph': 6, 'dp4': 7, 'dst': 8,
           'min': 9, 'max': 10, 'slt': 11, 'sge': 12, 'arl': 13}
ILU_OPS = {'imv': 1, 'rcp': 2, 'rcc': 3, 'rsq': 4, 'expp': 5, 'exp': 5, 'logp': 6, 'log': 6, 'lit': 7}
# Which of A, B, C each MAC op reads, in operand order.
MAC_SRCS = {0: '', 1: 'a', 2: 'ab', 3: 'ac', 4: 'abc', 5: 'ab', 6: 'ab', 7: 'ab', 8: 'ab', 9: 'ab',
            10: 'ab', 11: 'ab', 12: 'ab', 13: 'a'}

INPUTS = {'ipos': 0, 'iweight': 1, 'inormal': 2, 'idiffuse': 3, 'ispecular': 4, 'ifog': 5, 'ipts': 6,
          'ibackdiffuse': 7, 'ibackspecular': 8, 'itex0': 9, 'itex1': 10, 'itex2': 11, 'itex3': 12}
OUTPUTS = {'opos': 0, 'od0': 3, 'odiffuse': 3, 'od1': 4, 'ospecular': 4, 'ofog': 5, 'opts': 6,
           'ob0': 7, 'obackdiffuse': 7, 'ob1': 8, 'obackspecular': 8, 'ot0': 9, 'otex0': 9,
           'ot1': 10, 'otex1': 10, 'ot2': 11, 'otex2': 11, 'ot3': 12, 'otex3': 12}
COMP = {'x': 0, 'y': 1, 'z': 2, 'w': 3, 'r': 0, 'g': 1, 'b': 2, 'a': 3}

MUX_R, MUX_V, MUX_C = 1, 2, 3


class VshError(Exception):
    pass


def _mask(s):
    if not s:
        return 0xF
    m = 0
    for ch in s:
        m |= 8 >> COMP[ch]
    return m


def _swizzle(s):
    if not s:
        return 0x1B
    comps = [COMP[ch] for ch in s]
    comps += [comps[-1]] * (4 - len(comps))
    return comps[0] << 6 | comps[1] << 4 | comps[2] << 2 | comps[3]


class Assembler:
    def __init__(self):
        self.names = {}          # name -> (base constant, rows)

    def _const_ref(self, text):
        """'c[96]', 'c[a0.x+3]', '#name', '#name[1]' -> (index, relative)."""
        t = text.replace(' ', '').lower()
        m = re.fullmatch(r'c\[(?:(a0(?:\.x)?)\+?)?(-?\d+)?\]', t)
        if m and (m.group(1) or m.group(2)):
            return int(m.group(2) or 0), bool(m.group(1))
        m = re.fullmatch(r'c(\d+)', t)
        if m:
            return int(m.group(1)), False
        m = re.fullmatch(r'#(\w+)(?:\[(\d+)\])?', t)
        if m:
            if m.group(1) not in self.names:
                raise VshError('unknown name #%s' % m.group(1))
            base, rows = self.names[m.group(1)]
            row = int(m.group(2) or 0)
            if row >= rows:
                raise VshError('#%s has %d rows' % (m.group(1), rows))
            return base + row, False
        return None

    def _split_swz(self, text):
        text = text.strip()
        m = re.fullmatch(r'(.*?)(?:\.([xyzwrgba]{1,4}))?', text, re.I)
        return m.group(1).strip(), (m.group(2) or '').lower()

    def src(self, text):
        text = text.strip()
        neg = text.startswith('-')
        if neg:
            text = text[1:].strip()
        reg, swz = self._split_swz(text)
        low = reg.lower()
        s = {'neg': int(neg), 'swz': _swizzle(swz)}
        m = re.fullmatch(r'r(\d+)', low)
        if m:
            s.update(mux=MUX_R, reg=int(m.group(1)))
            if s['reg'] > 12:
                raise VshError('no temp %s' % reg)
            return s
        m = re.fullmatch(r'v(\d+)', low)
        if m or low in INPUTS:
            s.update(mux=MUX_V, reg=0, v=int(m.group(1)) if m else INPUTS[low])
            return s
        c = self._const_ref(reg)
        if c is not None:
            s.update(mux=MUX_C, reg=0, c=c[0], rel=c[1])
            return s
        raise VshError('cannot read source %r' % text)

    def dst(self, text):
        reg, mask = self._split_swz(text)
        low = reg.lower()
        d = {'mask': _mask(mask)}
        m = re.fullmatch(r'r(\d+)', low)
        if m:
            d.update(kind='r', reg=int(m.group(1)))
            if d['reg'] == 12:
                d.update(kind='o', reg=0)          # R12 is oPos
            elif d['reg'] > 11:
                raise VshError('no temp %s' % reg)
            return d
        if low in OUTPUTS:
            d.update(kind='o', reg=OUTPUTS[low])
            return d
        m = re.fullmatch(r'o(\d+)', low)
        if m:
            d.update(kind='o', reg=int(m.group(1)))
            return d
        if low in ('a0', 'a0.x'):
            d.update(kind='a')
            return d
        c = self._const_ref(reg)
        if c is not None:
            if c[1]:
                raise VshError('relative constant writes are not supported here')
            d.update(kind='c', reg=c[0])
            return d
        raise VshError('cannot read destination %r' % text)

    def op(self, text):
        """One operation: (unit, opcode, [dst], [srcs])."""
        text = text.strip()
        name, _, rest = text.partition(' ')
        name = name.lower()
        args = [a for a in _split_args(rest)]
        if name == 'mov' and args and self.dst(args[0])['kind'] == 'a':
            name = 'arl'
        if name in MAC_OPS:
            unit, code = 'mac', MAC_OPS[name]
        elif name in ILU_OPS:
            unit, code = 'ilu', ILU_OPS[name]
        else:
            raise VshError('unknown op %r' % name)
        if not args:
            raise VshError('%s needs operands' % name)
        return unit, code, self.dst(args[0]), [self.src(a) for a in args[1:]]

    def instruction(self, ops):
        """ops: one or two parsed operations -> four microcode words."""
        mac = [o for o in ops if o[0] == 'mac']
        ilu = [o for o in ops if o[0] == 'ilu']
        if len(mac) == 2 and not ilu and (mac[0][1] != mac[1][1] or mac[0][3] != mac[1][3] or
                                          mac[0][2]['kind'] == mac[1][2]['kind']):
            # Two MAC ops that cannot share the unit: a MOV among them goes to the ILU (ILU MOV),
            # the later one first ("mov r2.x, v0 + mov r2.y, v0" is MAC MOV + ILU MOV).
            for i in (1, 0):
                if mac[i][1] == MAC_OPS['mov']:
                    ilu = [('ilu', ILU_OPS['imv'], mac[i][2], mac[i][3])]
                    mac = [mac[1 - i]]
                    break
        ilu_dsts = [o[2] for o in ilu]
        if len(ilu) == 2:
            # One ILU op writing an output and a temp ('rcp oPos.x, r12.x + rcp r1.x, r12.x').
            a, b = ilu
            if a[1] != b[1] or a[3] != b[3] or {a[2]['kind'], b[2]['kind']} not in ({'r', 'o'}, {'r', 'c'}) \
                    or mac:
                raise VshError('cannot pair these operations')
            ilu = [a]
        if len(ilu) > 1 or len(mac) > 2:
            raise VshError('cannot pair these operations')
        if len(mac) == 2:
            a, b = mac
            if a[1] != b[1] or a[3] != b[3] or {a[2]['kind'], b[2]['kind']} != {'r', 'o'} and \
                    {a[2]['kind'], b[2]['kind']} != {'r', 'c'}:
                raise VshError('two MAC ops in one instruction must match, one to a temp')
            mac_dsts = [a[2], b[2]]
            mac_op = (a[0], a[1], None, a[3])
        elif mac:
            mac_dsts = [mac[0][2]]
            mac_op = mac[0]
        else:
            mac_dsts, mac_op = [], None
        ilu_op = ilu[0] if ilu else None

        sa = sb = sc = None
        const, vin, rel = None, None, False

        def use(s):
            nonlocal const, vin, rel
            if s is None:
                return {'neg': 0, 'swz': 0x1B, 'mux': MUX_V, 'reg': 0}
            if s['mux'] == MUX_C:
                if const is not None and (const, rel) != (s['c'], s['rel']):
                    raise VshError('two different constants in one instruction')
                const, rel = s['c'], s['rel']
            if s['mux'] == MUX_V:
                if vin is not None and vin != s['v']:
                    raise VshError('two different inputs in one instruction')
                vin = s['v']
            return s

        if mac_op is not None:
            want = MAC_SRCS[mac_op[1]]
            if len(mac_op[3]) != len(want):
                raise VshError('MAC op %d takes %d sources' % (mac_op[1], len(want)))
            for slot, s in zip(want, mac_op[3]):
                if slot == 'a':
                    sa = s
                elif slot == 'b':
                    sb = s
                else:
                    sc = s
        if ilu_op is not None:
            if len(ilu_op[3]) != 1:
                raise VshError('ILU ops take one source')
            if sc is not None and sc != ilu_op[3][0]:
                raise VshError('the MAC op already uses C')
            sc = ilu_op[3][0]
        sa, sb, sc = use(sa), use(sb), use(sc)

        mac_mask = ilu_mask = o_mask = 0
        out_r, orb, o_addr, o_mux = 7, 1, 0xFF, 0
        temp_set = False
        for d in mac_dsts:
            if d['kind'] == 'r':
                mac_mask, out_r, temp_set = d['mask'], d['reg'], True
            elif d['kind'] in ('o', 'c'):
                o_mask, o_addr, orb, o_mux = d['mask'], d['reg'], int(d['kind'] == 'o'), 0
            elif d['kind'] == 'a':
                pass                                   # ARL: A0 is the implied destination
        for d in (ilu_dsts if ilu_op is not None else ()):
            if d['kind'] == 'r':
                # Paired with a MAC op the ILU writes R1 whatever the field says (the hardware's
                # quirk nxdk_vsh_tests Paired_ILU pins); the field holds the MAC's temp if any.
                ilu_mask = d['mask']
                if not temp_set:
                    out_r = d['reg']
            elif d['kind'] in ('o', 'c'):
                if o_mask:
                    raise VshError('two outputs in one instruction')
                o_mask, o_addr, orb, o_mux = d['mask'], d['reg'], int(d['kind'] == 'o'), 1
            else:
                raise VshError('ILU cannot write A0')
        mac_code = mac_op[1] if mac_op else 0
        ilu_code = ilu_op[1] if ilu_op else 0
        w1 = (ilu_code << 25 | mac_code << 21 | (const or 0) << 13 | (vin or 0) << 9 |
              sa['neg'] << 8 | sa['swz'])
        w2 = (sa['reg'] << 28 | sa['mux'] << 26 | sb['neg'] << 25 | sb['swz'] << 17 | sb['reg'] << 13 |
              sb['mux'] << 11 | sc['neg'] << 10 | sc['swz'] << 2 | sc['reg'] >> 2)
        w3 = ((sc['reg'] & 3) << 30 | sc['mux'] << 28 | mac_mask << 24 | out_r << 20 |
              ilu_mask << 16 | o_mask << 12 | orb << 11 | o_addr << 3 | o_mux << 2 | int(rel) << 1)
        return [0, w1, w2, w3]

    def assemble(self, source):
        groups = []
        for raw in source.splitlines():
            line = re.split(r';|//', raw, maxsplit=1)[0].strip()
            if not line:
                continue
            if line.startswith('#'):
                parts = line[1:].split()
                if len(parts) == 3 and parts[1] in ('vector', 'matrix4'):
                    self.names[parts[0]] = (int(parts[2]), 4 if parts[1] == 'matrix4' else 1)
                    continue
                raise VshError('cannot read %r' % raw)
            if line.startswith('%'):
                parts = line[1:].split()
                if parts[0] == 'matmul4x4' and len(parts) == 4:
                    dst, src, mat = parts[1:]
                    for i, ch in enumerate('xyzw'):
                        groups.append(['dp4 %s.%s, %s, %s[%d]' % (dst, ch, src, mat, i)])
                    continue
                raise VshError('unknown macro %r' % raw)
            if line.startswith('+'):
                if not groups:
                    raise VshError('pairing with nothing')
                groups[-1].append(line[1:].strip())
                continue
            groups.append([p.strip() for p in _split_plus(line)])
        words = []
        for g in groups:
            words.extend(self.instruction([self.op(t) for t in g]))
        if words:
            words[-1] |= 1                                # FINAL
        return words


def _split_args(rest):
    out, depth, cur = [], 0, ''
    for ch in rest:
        if ch == '[':
            depth += 1
        elif ch == ']':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return [a.strip() for a in out]


def _split_plus(line):
    """'add oPos, r12, v4 + add r0, r12, v4' -> two ops; a '+' inside [] is an offset."""
    out, depth, cur = [], 0, ''
    for ch in line:
        if ch == '[':
            depth += 1
        elif ch == ']':
            depth -= 1
        if ch == '+' and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += ch
    out.append(cur)
    return out


def assemble(source):
    return Assembler().assemble(source)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1]) as f:
        w = assemble(f.read())
    for i in range(0, len(w), 4):
        print('0x%08X, 0x%08X, 0x%08X, 0x%08X,' % tuple(w[i:i + 4]))
