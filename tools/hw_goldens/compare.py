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


def compare(golden_path, frame_path, tol=2, max_bad=100, diff_path=None, region=None):
    """(ok, summary line). region (x0, y0, x1, y1), end exclusive: compare only there, the rest
    counted as masked (a scene whose golden holds one half that is checked and one that is not)."""
    g = load_rgb(golden_path)
    f = load_rgb(frame_path)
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
    return nbad <= max_bad, line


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
