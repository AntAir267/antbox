#!/usr/bin/env python3
"""Synthesise an NVRCAP01 frame capture (src/nvr/nvr_capture.h) from a push-buffer method list and
memory blobs, so a test scene is data that tools/nvr_replay runs through any backend, not a game.

    nvrcap.py OUT.nvrcap METHODS.txt [--blob OFFSET:FILE ...]

METHODS.txt, one command a line ('#' starts a comment; numbers in C notation):
    0x0200 0x02800000 [more]   method 0x0200, its parameters (an incrementing run)
    ni 0x1818 w0 w1 ...        a non-incrementing run (INLINE_ARRAY and the like)
    kick                       end the current kick here (one is added at the end)
The push buffer goes at physical PB_OFFSET; blobs at their physical OFFSET. Everything lives in the
contiguous window (space 1, guest 0x80000000): the capture's high-water mark covers the whole 64 MB,
so the executor resolves every DMA offset there (nv2a_pb_exec.c dma_resolve), as it does for an XDK
title's contiguous allocations.
"""
import struct
import sys

NVRCAP_SPACE, NVRCAP_PAGE, NVRCAP_KICK, NVRCAP_END, NVRCAP_STATE = 1, 2, 3, 4, 5
PAGE = 4096
CONTIG_BASE = 0x80000000
CONTIG_SIZE = 0x04000000
PB_OFFSET = 0x00100000


class PushBuffer:
    """Method headers as the NV2A FIFO reads them: count << 18 | subchannel << 13 | method, with
    0x40000000 for a non-incrementing run (nv2a_pb_scan.c)."""

    def __init__(self):
        self.words = []
        self.kicks = []          # word indices where a kick ends

    def m(self, method, *params, subch=0):
        params = [p & 0xFFFFFFFF for p in params]
        for i in range(0, len(params), 2047):
            run = params[i:i + 2047]
            self.words.append((len(run) << 18) | (subch << 13) | ((method + 4 * i) & 0x1FFC))
            self.words.extend(run)

    def ni(self, method, params, subch=0):
        params = [p & 0xFFFFFFFF for p in params]
        for i in range(0, len(params), 2047):
            run = params[i:i + 2047]
            self.words.append(0x40000000 | (len(run) << 18) | (subch << 13) | (method & 0x1FFC))
            self.words.extend(run)

    def kick(self):
        if not self.kicks or self.kicks[-1] != len(self.words):
            self.kicks.append(len(self.words))


def f2u(f):
    return struct.unpack('<I', struct.pack('<f', f))[0]


def write_capture(path, pb, blobs=(), pb_offset=PB_OFFSET):
    """pb: PushBuffer; blobs: (physical offset, bytes) pairs."""
    mem = {}
    def put(off, data):
        for i, b in enumerate(data):
            mem.setdefault((off + i) // PAGE, bytearray(PAGE))[(off + i) % PAGE] = b
    pb_bytes = struct.pack('<%dI' % len(pb.words), *pb.words)
    if pb_offset + len(pb_bytes) > CONTIG_SIZE:
        raise ValueError('push buffer past the contiguous window')
    for off, data in blobs:
        if off < pb_offset + len(pb_bytes) and pb_offset < off + len(data):
            raise ValueError('blob at 0x%X overlaps the push buffer' % off)
        put(off, data)
    put(pb_offset, pb_bytes)
    kicks = list(pb.kicks)
    if not kicks or kicks[-1] != len(pb.words):
        kicks.append(len(pb.words))
    with open(path, 'wb') as f:
        f.write(b'NVRCAP01')
        f.write(struct.pack('<IIIQ', NVRCAP_SPACE, 1, CONTIG_BASE, CONTIG_SIZE))
        # The high-water mark over the whole window; no image (lo = hi = 0), so no offset is
        # taken for the title's code.
        f.write(struct.pack('<IIII', NVRCAP_STATE, CONTIG_SIZE, 0, 0))
        for page in sorted(mem):
            if any(mem[page]):
                f.write(struct.pack('<III', NVRCAP_PAGE, 1, page * PAGE))
                f.write(bytes(mem[page]))
        at = 0
        for end in kicks:
            f.write(struct.pack('<III', NVRCAP_KICK, CONTIG_BASE | (pb_offset + 4 * at),
                                CONTIG_BASE | (pb_offset + 4 * end)))
            at = end
        f.write(struct.pack('<I', NVRCAP_END))


def parse_methods(lines):
    pb = PushBuffer()
    for n, line in enumerate(lines, 1):
        line = line.split('#', 1)[0].split()
        if not line:
            continue
        try:
            if line[0] == 'kick':
                pb.kick()
            elif line[0] == 'ni':
                pb.ni(int(line[1], 0), [int(w, 0) for w in line[2:]])
            else:
                pb.m(int(line[0], 0), *[int(w, 0) for w in line[1:]])
        except (ValueError, IndexError):
            raise SystemExit('line %d: cannot read %r' % (n, ' '.join(line)))
    return pb


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    blobs = []
    rest = argv[3:]
    while rest:
        if rest[0] != '--blob' or len(rest) < 2 or ':' not in rest[1]:
            sys.exit(__doc__)
        off, name = rest[1].split(':', 1)
        with open(name, 'rb') as f:
            blobs.append((int(off, 0), f.read()))
        rest = rest[2:]
    with open(argv[2]) as f:
        pb = parse_methods(f)
    write_capture(argv[1], pb, blobs)


if __name__ == '__main__':
    main(sys.argv)
