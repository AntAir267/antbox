#!/usr/bin/env python3
"""A frame against a hardware golden: per-channel tolerance and a count of bad pixels.

    compare.py GOLDEN.png FRAME.bmp [--tol N] [--max-bad N] [--diff OUT.png]

Colour only: the golden's alpha is the framebuffer's (the README of the golden repository: the
Xbox shows no alpha), so it is not compared. Text the test program printed over its picture is
masked out: every pure white golden pixel and its 8 neighbours (the scenes here draw no white).
A pixel is bad when a channel differs by more than tol (default 2: the goldens are exact frames
of exact scenes); the frame passes with at most max_bad bad pixels (default 100: perceptualdiff's
own default pixel threshold, which the golden repository's compare.sh runs with no options).
"""
import sys

import numpy as np
from PIL import Image


def load_rgb(path):
    return np.asarray(Image.open(path).convert('RGB'), dtype=np.int16)


def text_mask(golden):
    white = np.all(golden == 255, axis=2)
    m = white.copy()
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            m |= np.roll(np.roll(white, dy, axis=0), dx, axis=1)
    return m


def check_probes(frame, probes):
    """(ok, line): each probe (x, y, (r, g, b), tol) is a pixel the frame must hold to within tol
    per channel -- the colours a test's description states for the hardware, for a scene whose
    golden frame is not on disk yet."""
    bad = []
    for x, y, rgb, t in probes:
        if not (0 <= y < frame.shape[0] and 0 <= x < frame.shape[1]):
            bad.append('(%d,%d) outside the %dx%d frame' % (x, y, frame.shape[1], frame.shape[0]))
            continue
        px = [int(v) for v in frame[y, x]]
        if any(abs(px[k] - rgb[k]) > t for k in range(3)):
            bad.append('(%d,%d) %s want %s' % (x, y, tuple(px), tuple(rgb)))
    line = 'probes %d/%d' % (len(probes) - len(bad), len(probes))
    if bad:
        line += ' bad: ' + '; '.join(bad[:6]) + ('; ...' if len(bad) > 6 else '')
    return not bad, line


def compare_zeta(golden_path, frame_path, tol, rel, max_bad, region=None):
    """A Z24S8 surface: the golden is its dwords as an RGBA image (the tests' *_ZB.png: A depth bits
    23:16, R 15:8, G 7:0, B stencil), the frame shows them as R, G and, in B, A (filter_scenes.py
    show_zeta). A pixel is bad when the depth is more than tol units and more than rel of the
    golden's depth off, or is the clear depth in one of the two only."""
    g = np.asarray(Image.open(golden_path).convert('RGBA'), dtype=np.int64)
    f = np.asarray(Image.open(frame_path).convert('RGB'), dtype=np.int64)
    if g.shape[:2] != f.shape[:2]:
        return False, 'size %dx%d, golden %dx%d' % (f.shape[1], f.shape[0], g.shape[1], g.shape[0])
    gz = g[..., 3] << 16 | g[..., 0] << 8 | g[..., 1]
    fz = f[..., 2] << 16 | f[..., 0] << 8 | f[..., 1]
    if region is not None:
        x0, y0, x1, y1 = region
        gz, fz = gz[y0:y1, x0:x1], fz[y0:y1, x0:x1]
    d = np.abs(gz - fz)
    bad = (d > tol) & (d > rel * gz) | ((gz == 0xFFFFFF) != (fz == 0xFFFFFF))
    drawn = gz != 0xFFFFFF
    nbad = int(bad.sum())
    line = 'depth: bad %d of %d drawn px at %d units / %.2f%%, max %d' % (
        nbad, int(drawn.sum()), tol, 100.0 * rel, max_bad)
    if nbad:
        ys, xs = np.nonzero(bad)
        y, x = ys[len(ys) // 2], xs[len(xs) // 2]
        line += '; e.g. (%d,%d) %d want %d' % (x, y, fz[y, x], gz[y, x])
    return nbad <= max_bad, line


def compare_contrast(golden_path, frame_path, region, tol, band=8):
    """How much of a pattern's contrast is left: the standard deviation of green over each band of
    rows of region, averaged over the bands, within tol of the golden's (which texels an anisotropic
    filter reads is each GPU's own; how far it averages is what the title asked for)."""
    x0, y0, x1, y1 = region
    v = []
    for p in (golden_path, frame_path):
        c = load_rgb(p)[y0:y1, x0:x1, 1].astype(np.float64)
        v.append(np.mean([c[i:i + band].std() for i in range(0, y1 - y0 - band + 1, band)]))
    return abs(v[0] - v[1]) <= tol, 'contrast %.1f, golden %.1f, tolerance %.1f' % (v[1], v[0], tol)


def compare(golden_path, frame_path, tol=2, max_bad=100, diff_path=None, region=None, probes=None,
            zeta_rel=None, contrast=None):
    """(ok, summary line). region (x0, y0, x1, y1), end exclusive: compare only there, the rest
    counted as masked (a scene whose golden holds one half that is checked and one that is not).
    probes (check_probes): checked as well; with no golden file, alone.
    zeta_rel: a depth surface instead (compare_zeta); contrast: only the contrast left in region
    (compare_contrast), within that."""
    import os
    if zeta_rel is not None:
        return compare_zeta(golden_path, frame_path, tol, zeta_rel, max_bad, region)
    if contrast is not None:
        return compare_contrast(golden_path, frame_path, region, contrast)
    f = load_rgb(frame_path)
    if probes and not os.path.exists(golden_path):
        pok, pline = check_probes(f, probes)
        return pok, pline + ' (no golden on disk)'
    g = load_rgb(golden_path)
    if g.shape != f.shape:
        return False, 'size %dx%d, golden %dx%d' % (f.shape[1], f.shape[0], g.shape[1], g.shape[0])
    mask = text_mask(g)
    if region is not None:
        x0, y0, x1, y1 = region
        out = np.ones(mask.shape, dtype=bool)
        out[y0:y1, x0:x1] = False
        mask = mask | out
    d = np.abs(g - f)
    bad = np.any(d > tol, axis=2) & ~mask
    nbad = int(bad.sum())
    keep = ~mask
    mae = d[keep].mean(axis=0) if keep.any() else np.zeros(3)
    line = 'bad %d px (%.3f%%) at tol %d, max %d; mae r/g/b %.2f/%.2f/%.2f; %d px masked' % (
        nbad, 100.0 * nbad / bad.size, tol, max_bad, mae[0], mae[1], mae[2], int(mask.sum()))
    if nbad:
        ys, xs = np.nonzero(bad)
        line += '; bad box x%d..%d y%d..%d' % (xs.min(), xs.max(), ys.min(), ys.max())
    if diff_path is not None:
        # Golden | frame | bad pixels in red over a dimmed golden.
        over = (g // 3).astype(np.uint8)
        over[bad] = (255, 0, 0)
        over[mask] = (0, 0, 64)
        Image.fromarray(np.concatenate([g.astype(np.uint8), f.astype(np.uint8), over], axis=1)) \
            .save(diff_path)
    pok = True
    if probes:
        pok, pline = check_probes(f, probes)
        line += '; ' + pline
    return nbad <= max_bad and pok, line


def main(argv):
    args = argv[1:]
    opts = {'tol': 2, 'max_bad': 100, 'diff_path': None}
    pos = []
    while args:
        a = args.pop(0)
        if a == '--tol':
            opts['tol'] = int(args.pop(0))
        elif a == '--max-bad':
            opts['max_bad'] = int(args.pop(0))
        elif a == '--diff':
            opts['diff_path'] = args.pop(0)
        else:
            pos.append(a)
    if len(pos) != 2:
        sys.exit(__doc__)
    ok, line = compare(pos[0], pos[1], **opts)
    print(('PASS ' if ok else 'FAIL ') + line)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
