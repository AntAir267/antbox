#!/usr/bin/env python3
"""tools/look/compare_shots.py DIR: what the window showed against the frame dump, flip by flip.

A run with RECOMP_WINDOW_SHOT=<flips> and RECOMP_FB_DUMP_AT=<the same flips> leaves two pictures of
each listed flip: <prefix>win_flipNNNNN.bmp (fb_present_sdl.c / fb_present_vulkan.c: the
presenter's own pixels, at the window's size) and <prefix>flip_NNNNN.bmp (nv2a_pb_exec.c: the
frame read from guest memory and decoded by the runtime's own pixel code, at the frame's size).
Counting the dumps says nothing about whether that decode is right: Double-S.T.E.A.L 2's dumps read
X1R5G5B5 as R5G6B5 (fixed in AntBox 7dcfbb3e) and every check still "had its dumps". This pairs
the two by flip, scales both to one small grid (box averages, so a 2x window against a 1x dump
and a pixel of offset don't count), and says per pair:

  mad          mean absolute difference over R, G, B (0-255)
  dR dG dB     the dump's channel mean minus the window's
  cast         how far the share of strongly green or strongly magenta cells moved
               (|green_dump - green_win| + |magenta_dump - magenta_win|, 0-1)

and exits 1 if any pair is over a threshold (--max-mad, --max-channel, --max-cast), 2 if there is
nothing to compare (fewer than --min-pairs pairs), 0 otherwise. Black letterbox bars around the
window shot are trimmed first (--no-trim keeps them).

Stdlib only. Reads uncompressed 24- and 32-bit BMPs (BI_RGB or BI_BITFIELDS, any header size,
bottom-up or top-down): what SDL_SaveBMP and the runtime's write_bmp_at write.

  tools/look/compare_shots.py work/runs/look
  tools/look/compare_shots.py DIR --win-prefix w --dump-prefix f --json out.json
"""
import argparse
import json
import os
import re
import struct
import sys

WIN_RE = re.compile(r'^(?P<p>.*)win_flip(?P<n>\d+)\.bmp$')
DUMP_RE = re.compile(r'^(?P<p>.*)flip_(?P<n>\d+)\.bmp$')


class BmpError(ValueError):
    pass


def read_bmp(path):
    """(width, height, rows): rows top-down, each a bytes of R, G, B triples."""
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 26 or data[:2] != b'BM':
        raise BmpError(f'{path}: not a BMP')
    off = struct.unpack_from('<I', data, 10)[0]
    hsz = struct.unpack_from('<I', data, 14)[0]
    if hsz == 12:
        w, h, _planes, bpp = struct.unpack_from('<HHHH', data, 18)
        comp = 0
    elif hsz >= 40:
        w, h, _planes, bpp, comp = struct.unpack_from('<iiHHI', data, 18)
    else:
        raise BmpError(f'{path}: header size {hsz}')
    if bpp not in (24, 32):
        raise BmpError(f'{path}: {bpp}-bit (24 and 32 only)')
    top_down = h < 0
    h = abs(h)
    if w <= 0 or h == 0:
        raise BmpError(f'{path}: {w}x{h}')
    # Channel masks: BI_RGB 32-bit is X8R8G8B8; BI_BITFIELDS (3) / BI_ALPHABITFIELDS (6) say.
    masks = (0x00FF0000, 0x0000FF00, 0x000000FF)
    if comp in (3, 6):
        if bpp != 32:
            raise BmpError(f'{path}: bitfields at {bpp} bits')
        # After a 40-byte header, or inside a V2+ one: at 54 either way.
        masks = struct.unpack_from('<III', data, 54)
    elif comp != 0:
        raise BmpError(f'{path}: compression {comp}')
    bypp = bpp // 8
    stride = (w * bypp + 3) & ~3
    if off + stride * h > len(data):
        raise BmpError(f'{path}: truncated')
    if bpp == 32:
        idx = []
        for m in masks:
            if m not in (0xFF, 0xFF00, 0xFF0000, 0xFF000000):
                raise BmpError(f'{path}: channel mask {m:#x}')
            idx.append((m.bit_length() - 1) // 8)
    rows = []
    for y in range(h):
        sy = y if top_down else h - 1 - y
        raw = data[off + sy * stride: off + sy * stride + w * bypp]
        out = bytearray(w * 3)
        if bpp == 24:
            out[0::3] = raw[2::3]
            out[1::3] = raw[1::3]
            out[2::3] = raw[0::3]
        else:
            out[0::3] = raw[idx[0]::4]
            out[1::3] = raw[idx[1]::4]
            out[2::3] = raw[idx[2]::4]
        rows.append(bytes(out))
    return w, h, rows


def write_bmp(path, w, h, rows):
    """A 24-bit bottom-up BMP from top-down R, G, B rows (the tests' pictures)."""
    stride = (w * 3 + 3) & ~3
    pad = b'\0' * (stride - w * 3)
    with open(path, 'wb') as f:
        f.write(b'BM' + struct.pack('<IHHI', 54 + stride * h, 0, 0, 54))
        f.write(struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, stride * h, 2835, 2835, 0, 0))
        for y in range(h - 1, -1, -1):
            r = rows[y]
            o = bytearray(w * 3)
            o[0::3] = r[2::3]
            o[1::3] = r[1::3]
            o[2::3] = r[0::3]
            f.write(bytes(o) + pad)


def trim_black(w, h, rows, level=8):
    """The picture inside black bars (the window's letterbox): (x0, y0, x1, y1)."""
    def row_dark(y):
        return max(rows[y]) <= level

    def col_dark(x):
        return all(max(rows[y][x * 3:x * 3 + 3]) <= level for y in range(y0, y1))

    y0, y1 = 0, h
    while y0 < y1 - 1 and row_dark(y0):
        y0 += 1
    while y1 > y0 + 1 and row_dark(y1 - 1):
        y1 -= 1
    x0, x1 = 0, w
    while x0 < x1 - 1 and col_dark(x0):
        x0 += 1
    while x1 > x0 + 1 and col_dark(x1 - 1):
        x1 -= 1
    # An all-dark picture, or bars that would leave a sliver: keep the whole frame.
    if (x1 - x0) * 4 < w or (y1 - y0) * 4 < h:
        return 0, 0, w, h
    return x0, y0, x1, y1


def grid(w, h, rows, gw, gh, box=None):
    """Box averages of the picture (or of box = (x0, y0, x1, y1)) on a gw x gh grid: a list
    of (r, g, b) floats, row by row."""
    x0, y0, x1, y1 = box or (0, 0, w, h)
    bw, bh = x1 - x0, y1 - y0
    xs = [x0 + (bw * i) // gw for i in range(gw + 1)]
    ys = [y0 + (bh * j) // gh for j in range(gh + 1)]
    out = []
    for j in range(gh):
        acc = [[0, 0, 0] for _ in range(gw)]
        ya, yb = ys[j], max(ys[j + 1], ys[j] + 1)
        for y in range(ya, yb):
            r = rows[y]
            for i in range(gw):
                a, b = xs[i] * 3, max(xs[i + 1], xs[i] + 1) * 3
                c = acc[i]
                c[0] += sum(r[a:b:3])
                c[1] += sum(r[a + 1:b:3])
                c[2] += sum(r[a + 2:b:3])
        for i in range(gw):
            n = (yb - ya) * (max(xs[i + 1], xs[i] + 1) - xs[i])
            c = acc[i]
            out.append((c[0] / n, c[1] / n, c[2] / n))
    return out


def casts(cells, margin):
    """Shares of strongly green (G over both R and B by margin) and strongly magenta (R and B
    both over G by margin) cells."""
    g = m = 0
    for r, gg, b in cells:
        if gg - r > margin and gg - b > margin:
            g += 1
        elif r - gg > margin and b - gg > margin:
            m += 1
    n = len(cells) or 1
    return g / n, m / n


def compare(win_path, dump_path, gw=0, gh=0, trim=True, margin=40.0):
    ww, wh, wrows = read_bmp(win_path)
    dw, dh, drows = read_bmp(dump_path)
    box = trim_black(ww, wh, wrows) if trim else None
    if not gw or not gh:
        # The dump's aspect, about 160 cells wide, never finer than the smaller picture.
        gw = min(160, dw, ww)
        gh = max(1, min(dh, wh, round(gw * dh / dw)))
    a = grid(ww, wh, wrows, gw, gh, box)
    b = grid(dw, dh, drows, gw, gh)
    n = len(a)
    mad = sum(abs(p[0] - q[0]) + abs(p[1] - q[1]) + abs(p[2] - q[2]) for p, q in zip(a, b)) / (3 * n)
    wmean = [sum(p[c] for p in a) / n for c in range(3)]
    dmean = [sum(q[c] for q in b) / n for c in range(3)]
    wg, wm = casts(a, margin)
    dg, dm = casts(b, margin)
    return {
        'window': os.path.basename(win_path), 'dump': os.path.basename(dump_path),
        'window_size': [ww, wh], 'dump_size': [dw, dh],
        'window_box': list(box) if box else [0, 0, ww, wh], 'grid': [gw, gh],
        'mad': round(mad, 2),
        'window_mean': [round(x, 1) for x in wmean], 'dump_mean': [round(x, 1) for x in dmean],
        'channel_delta': [round(d - w, 1) for d, w in zip(dmean, wmean)],
        'green_share': [round(wg, 3), round(dg, 3)], 'magenta_share': [round(wm, 3), round(dm, 3)],
        'cast': round(abs(dg - wg) + abs(dm - wm), 3),
    }


def find_pairs(d, win_prefix=None, dump_prefix=None):
    """{flip: (window shot, dump)} for every flip that has both."""
    wins, dumps = {}, {}
    for name in sorted(os.listdir(d)):
        m = WIN_RE.match(name)
        if m:
            if win_prefix is None or m.group('p') == win_prefix:
                wins.setdefault(int(m.group('n')), os.path.join(d, name))
            continue
        m = DUMP_RE.match(name)
        if m and not m.group('p').endswith('host_'):
            if dump_prefix is None or m.group('p') == dump_prefix:
                dumps.setdefault(int(m.group('n')), os.path.join(d, name))
    return {k: (wins[k], dumps[k]) for k in sorted(wins) if k in dumps}, wins, dumps


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('dir')
    ap.add_argument('--win-prefix', help='only window shots <prefix>win_flipNNNNN.bmp')
    ap.add_argument('--dump-prefix', help='only dumps <prefix>flip_NNNNN.bmp')
    ap.add_argument('--max-mad', type=float, default=24.0, help='mean abs difference (24)')
    ap.add_argument('--max-channel', type=float, default=20.0,
                    help='|dump - window| of any channel mean (20)')
    ap.add_argument('--max-cast', type=float, default=0.05,
                    help='green/magenta share moved (0.05)')
    ap.add_argument('--min-pairs', type=int, default=1, help='fewer pairs is exit 2 (1)')
    ap.add_argument('--grid', help='WxH cells (default: the dump\'s aspect, 160 wide)')
    ap.add_argument('--no-trim', action='store_true', help='keep black bars round the window shot')
    ap.add_argument('--json', help='write every pair\'s numbers here')
    a = ap.parse_args(argv)
    gw = gh = 0
    if a.grid:
        gw, gh = (int(x) for x in a.grid.lower().split('x'))
    pairs, wins, dumps = find_pairs(a.dir, a.win_prefix, a.dump_prefix)
    print(f'look: {len(wins)} window shots, {len(dumps)} dumps, {len(pairs)} pairs in {a.dir}')
    results, bad = [], 0
    for flip, (wp, dp) in pairs.items():
        try:
            r = compare(wp, dp, gw, gh, not a.no_trim)
        except (OSError, BmpError) as e:
            print(f'  flip {flip}: FAIL {e}')
            bad += 1
            continue
        r['flip'] = flip
        why = []
        if r['mad'] > a.max_mad:
            why.append(f'mad {r["mad"]} > {a.max_mad}')
        worst = max(abs(x) for x in r['channel_delta'])
        if worst > a.max_channel:
            why.append(f'channel {worst} > {a.max_channel}')
        if r['cast'] > a.max_cast:
            why.append(f'cast {r["cast"]} > {a.max_cast}')
        r['fail'] = why
        bad += bool(why)
        results.append(r)
        dr, dg, db = r['channel_delta']
        print(f'  flip {flip}: mad {r["mad"]:.1f}  dR {dr:+.1f} dG {dg:+.1f} dB {db:+.1f}  '
              f'cast {r["cast"]:.3f} (green {r["green_share"][0]:.3f}->{r["green_share"][1]:.3f},'
              f' magenta {r["magenta_share"][0]:.3f}->{r["magenta_share"][1]:.3f})'
              f'{"  FAIL " + "; ".join(why) if why else ""}')
    if a.json:
        with open(a.json, 'w') as f:
            json.dump(results, f, indent=1)
    if len(pairs) < a.min_pairs:
        print(f'look: FAIL: {len(pairs)} pairs, {a.min_pairs} wanted')
        return 2
    print(f'look: {"FAIL" if bad else "PASS"}: {bad} of {len(pairs)} pairs over a threshold')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
