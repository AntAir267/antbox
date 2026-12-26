#!/usr/bin/env python3
"""Check a stub game run (tests/stubgame/run.sh): its result file, its log and its frames.

    check.py --asm stub.asm --expected expected_result.txt --result RESULT --log LOG
             [--frames N] [--frame BMP ...] [--frame-sha expected_frames.txt]

Exit 0 when every check passes, 1 otherwise; one line per check.

1. The result file the stub wrote with NtWriteFile must equal expected_result.txt byte for byte.
   Every value in it is exact (integer results, float bit patterns, status codes, 0/1 verdicts);
   tools/ci/test_stub_expected.py recomputes them in Python, so the file is not merely what one
   run printed.
2. The log must hold the lines LOG_REQUIRED and none of LOG_FORBIDDEN.
3. Frames. The reference is computed here, not stored: the stub's two triangles (read from
   stub.asm: tri_verts, the clear colour, the per-frame x offset) rasterised with linear colour
   interpolation (w = 1, so that is what the GPU does too). Every second pixel in each direction
   is compared, except pixels within EDGE_PX of a triangle edge (edge rules, coverage rounding).
   A compared pixel passes when every channel is within CHANNEL_TOL of the reference; a frame
   passes when at most BAD_FRACTION of its compared pixels fail. --frames N wants exactly N
   frames (the CPU backend dumps each flip); each frame is compared with the reference for its
   index. Without --frames (a backend that dumps when it can), each frame given must match one of
   the stub's frames and at least one must be given.
4. --frame-sha FILE: frame i's pixels must also hash to line i of FILE (the cpu backend draws the
   same bits on every host; '#' lines are comments).
"""
import argparse
import hashlib
import re
import struct
import sys

EDGE_PX = 1.5
CHANNEL_TOL = 8
BAD_FRACTION = 0.001
FRAMES = 2

LOG_REQUIRED = [
    r'PsCreateSystemThreadEx #1: routine=0x[0-9A-F]{8} ctx1=0x00001234 ctx2=0x00005678',
    r'stubgame: main thread started',
    r'PsCreateSystemThreadEx: spawned worker 0x[0-9A-F]{8}',
    r'stubgame: done',
    r'HalReturnToFirmware: routine=0 - title is exiting',
]
LOG_FORBIDDEN = [
    r'\[CRASH\]',
    r'Failed to resolve VA',
    r'unbridged function thunk',
    r'not found in dispatch',
    r'could not write the result file',
    r'RECOMP_UNIMPL',
]


def read_asm(path):
    """(triangles [(x, y, argb)] * 6, clear argb, x offset per frame) from stub.asm."""
    text = open(path).read()
    block = text.split('tri_verts:', 1)[1]
    verts = []
    for line in block.splitlines()[1:]:
        m = re.match(r'\s*dd\s+([-\d.]+),\s*([-\d.]+),\s*(0x[0-9A-Fa-f]+)', line)
        if not m:
            break
        verts.append((float(m.group(1)), float(m.group(2)), int(m.group(3), 16)))
    clear = int(re.search(r'PBM 0x1D90, (0x[0-9A-Fa-f]+)', text).group(1), 16)
    step = float(re.search(r'c_f48:\s+dd\s+([-\d.]+)', text).group(1))
    assert len(verts) == 6, verts
    return verts, clear, step


def read_bmp(path):
    """(w, h, rows) of a 24-bit BMP as the runtime writes it; rows top first, BGR."""
    data = open(path, 'rb').read()
    if data[:2] != b'BM':
        raise ValueError('%s: not a BMP' % path)
    off, = struct.unpack_from('<I', data, 10)
    w, h = struct.unpack_from('<ii', data, 18)
    bpp, = struct.unpack_from('<H', data, 28)
    if bpp != 24:
        raise ValueError('%s: %d bits per pixel, want 24' % (path, bpp))
    stride = (w * 3 + 3) & ~3
    rows = []
    for y in range(abs(h)):
        src = y if h < 0 else abs(h) - 1 - y
        r = data[off + src * stride:off + src * stride + w * 3]
        rows.append(r)                      # B, G, R per pixel
    return w, abs(h), rows


def reference(verts, clear, dx):
    """A function (px, py) -> (r, g, b) or None (too close to an edge) for one frame."""
    tris = []
    for t in range(0, len(verts), 3):
        tris.append([(x + dx, y, c) for x, y, c in verts[t:t + 3]])

    def chan(c):
        return ((c >> 16) & 255, (c >> 8) & 255, c & 255)

    def at(px, py):
        out = chan(clear)
        for (x0, y0, c0), (x1, y1, c1), (x2, y2, c2) in tris:
            area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
            w0 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / area
            w1 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / area
            w2 = 1.0 - w0 - w1
            # distance to each edge, in pixels: barycentric weight x (2 area / edge length)
            for w, (ax, ay), (bx, by) in ((w0, (x1, y1), (x2, y2)), (w1, (x2, y2), (x0, y0)),
                                          (w2, (x0, y0), (x1, y1))):
                if abs(w) * abs(area) / (((bx - ax) ** 2 + (by - ay) ** 2) ** 0.5) < EDGE_PX:
                    return None
            if w0 >= 0 and w1 >= 0 and w2 >= 0:
                a, b, c = chan(c0), chan(c1), chan(c2)
                out = tuple(w0 * a[i] + w1 * b[i] + w2 * c[i] for i in range(3))
        return out
    return at


def compare(path, ref):
    """(bad, compared, sha256 of the pixels)."""
    w, h, rows = read_bmp(path)
    bad = n = 0
    for y in range(0, h, 2):
        row = rows[y]
        for x in range(0, w, 2):
            want = ref(x + 0.5, y + 0.5)
            if want is None:
                continue
            n += 1
            b, g, r = row[3 * x], row[3 * x + 1], row[3 * x + 2]
            if max(abs(r - want[0]), abs(g - want[1]), abs(b - want[2])) > CHANNEL_TOL:
                bad += 1
    return bad, n, hashlib.sha256(b''.join(rows)).hexdigest()[:16]


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--asm', required=True)
    ap.add_argument('--expected', required=True)
    ap.add_argument('--result', required=True)
    ap.add_argument('--log', required=True)
    ap.add_argument('--frames', type=int)
    ap.add_argument('--frame', action='append', default=[])
    ap.add_argument('--frame-sha')
    a = ap.parse_args(argv[1:])
    ok = True

    def verdict(good, what):
        nonlocal ok
        ok &= bool(good)
        print('%s %s' % ('PASS' if good else 'FAIL', what))

    try:
        got = open(a.result, 'rb').read()
    except OSError as e:
        got = b''
        print('  (%s)' % e)
    want = open(a.expected, 'rb').read()
    verdict(got == want, 'result file matches %s' % a.expected)
    if got != want:
        g, w = got.decode(errors='replace').splitlines(), want.decode().splitlines()
        for i in range(max(len(g), len(w))):
            gl, wl = (g[i] if i < len(g) else '<none>'), (w[i] if i < len(w) else '<none>')
            if gl != wl:
                print('  line %d: got %r, want %r' % (i + 1, gl, wl))

    log = open(a.log, errors='replace').read()
    for pat in LOG_REQUIRED:
        verdict(re.search(pat, log), 'log has /%s/' % pat)
    for pat in LOG_FORBIDDEN:
        verdict(not re.search(pat, log), 'log has no /%s/' % pat)

    verts, clear, step = read_asm(a.asm)
    refs = [reference(verts, clear, step * i) for i in range(FRAMES)]
    if a.frames is not None:
        verdict(len(a.frame) == a.frames, '%d frames dumped (want %d)' % (len(a.frame), a.frames))
    else:
        verdict(a.frame, '%d frames dumped (want at least 1)' % len(a.frame))
    shas = None
    if a.frame_sha:
        shas = [x.strip() for x in open(a.frame_sha) if x.strip() and not x.startswith('#')]
    for i, path in enumerate(a.frame):
        cands = [i] if a.frames is not None and i < FRAMES else range(FRAMES)
        best = None
        for k in cands:
            bad, n, sha = compare(path, refs[k])
            if best is None or bad < best[1]:
                best = (k, bad, n, sha)
        k, bad, n, sha = best
        verdict(n and bad <= BAD_FRACTION * n,
                '%s against frame %d: %d of %d pixels off by more than %d (pixels sha256 %s)'
                % (path, k, bad, n, CHANNEL_TOL, sha))
        if shas is not None:
            want_sha = shas[i] if i < len(shas) else '<none>'
            verdict(sha == want_sha, '%s pixels sha256 %s (want %s)' % (path, sha, want_sha))
    print('stubgame: %s' % ('PASS' if ok else 'FAIL'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
