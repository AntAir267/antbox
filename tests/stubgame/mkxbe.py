#!/usr/bin/env python3
"""Build the stub game's XBE: assemble stub.asm with nasm, put an XBE header in front.

    python3 tests/stubgame/mkxbe.py OUT.xbe [--nasm NASM]

stub.asm assembles (nasm -f bin) into its sections at fixed file offsets, file offset = VA - base
- 0x1000, so the image after the header page is the bytes nasm wrote. This writes the header page
(0x10000..0x10FFF): the image header, a certificate, the section headers and their names, with the
entry point and the kernel thunk table address encoded with the retail keys, as tools/xbe_parser
and the runtime (xbox_MemoryLayoutInit) read them. No signature, no TLS, no library versions: an
XBE no console would load, but everything AntBox reads is there. Field offsets: tools/xbe_parser.

Our own (MIT). The output is reproducible: the same nasm version and source give the same bytes.
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

BASE = 0x00010000
HDR = 0x1000
ENTRY_RETAIL_XOR = 0xA8FC57AB
THUNK_RETAIL_XOR = 0x5B6D40B6
# section flags (tools/xbe_parser): writable 1, preload 2, executable 4
FLAGS = {'.text': 0x6, '.rdata': 0x2, '.data': 0x3}
HERE = os.path.dirname(os.path.abspath(__file__))


def read_map(path):
    """Sections {name: (vstart, file start, length)} and symbols {name: va} from nasm's map."""
    text = open(path).read()
    sections, symbols = {}, {}
    m = re.search(r'-- Sections \(summary\) -+\n\n.*?\n(.*?)\n\n', text, re.S)
    for line in m.group(1).splitlines():
        f = line.split()
        if len(f) == 6:
            sections[f[5]] = (int(f[0], 16), int(f[1], 16), int(f[3], 16))
    for block in re.findall(r'-- Symbols -+\n(.*?)(?:\n\n\n|\Z)', text, re.S):
        for line in block.splitlines():
            f = line.split()
            if len(f) == 3 and re.fullmatch(r'[0-9A-Fa-f]+', f[1]):
                symbols[f[2]] = int(f[1], 16)
    return sections, symbols


def build(out, nasm='nasm'):
    with tempfile.TemporaryDirectory() as tmp:
        binf, mapf = os.path.join(tmp, 'stub.bin'), os.path.join(tmp, 'stub.map')
        # the map, asked for with a directive so its path is known
        subprocess.run([nasm, '-f', 'bin', '-o', binf, '--before', '[map all %s]' % mapf,
                        os.path.join(HERE, 'stub.asm')], check=True, cwd=tmp)
        image = open(binf, 'rb').read()
        sections, symbols = read_map(mapf)

    order = ['.text', '.rdata', '.data']
    assert sorted(sections) == sorted(order), sections
    for name in order:
        va, start, length = sections[name]
        assert va == BASE + start, (name, hex(va), hex(start))
    end = max(start + length for _, start, length in sections.values())
    image = image[:end - HDR]
    image += b'\0' * ((-len(image)) % 0x1000)
    size = HDR + len(image)

    hdr = bytearray(HDR)
    cert, secs, names = 0x200, 0x400, 0x600
    hdr[0:4] = b'XBEH'
    struct.pack_into('<I', hdr, 0x104, BASE)                          # base address
    struct.pack_into('<I', hdr, 0x108, HDR)                           # size of headers
    struct.pack_into('<I', hdr, 0x10C, size)                          # size of image
    struct.pack_into('<I', hdr, 0x110, 0x178)                         # size of the image header
    struct.pack_into('<I', hdr, 0x118, BASE + cert)                   # certificate
    struct.pack_into('<I', hdr, 0x11C, len(order))                    # number of sections
    struct.pack_into('<I', hdr, 0x120, BASE + secs)                   # section headers
    struct.pack_into('<I', hdr, 0x128, symbols['entry'] ^ ENTRY_RETAIL_XOR)
    struct.pack_into('<I', hdr, 0x130, 0x10000)                       # stack commit
    struct.pack_into('<I', hdr, 0x13C, BASE)                          # PE base
    struct.pack_into('<I', hdr, 0x140, size)                          # PE image size
    struct.pack_into('<I', hdr, 0x158, symbols['kthunk'] ^ THUNK_RETAIL_XOR)

    # certificate: size, time, title id, title name (UTF-16), media and region flags
    struct.pack_into('<I', hdr, cert + 0x000, 0x1D0)
    struct.pack_into('<I', hdr, cert + 0x008, 0x41420001)            # 'AB' 0001
    title = 'AntBox stub game'.encode('utf-16-le')
    hdr[cert + 0x00C:cert + 0x00C + len(title)] = title
    struct.pack_into('<I', hdr, cert + 0x09C, 0x00000002)            # media: DVD X2
    struct.pack_into('<I', hdr, cert + 0x0A0, 0x00000007)            # region: all

    at = names
    for i, name in enumerate(order):
        va, start, length = sections[name]
        s = secs + i * 0x38
        struct.pack_into('<IIIIII', hdr, s, FLAGS[name], va, length, start, length, BASE + at)
        hdr[at:at + len(name) + 1] = name.encode() + b'\0'
        at += len(name) + 1 + (-(len(name) + 1) % 4)
    data = bytes(hdr) + image
    with open(out, 'wb') as f:
        f.write(data)
    return data, sections, symbols


def main(argv):
    args = argv[1:]
    nasm = 'nasm'
    if '--nasm' in args:
        i = args.index('--nasm')
        nasm = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    data, sections, symbols = build(args[0], nasm)
    print('%s: %d bytes, entry 0x%08X, thunks 0x%08X, %s' % (
        args[0], len(data), symbols['entry'], symbols['kthunk'],
        ', '.join('%s 0x%X+0x%X' % (n, s[0], s[2]) for n, s in sorted(sections.items()))))


if __name__ == '__main__':
    main(sys.argv)
