"""tools/look/compare_shots.py: a window shot and a dump of the same 16-bit frame pass when the
dump decodes X1R5G5B5 as X1R5G5B5 and fail when it reads it as R5G6B5 (Double-S.T.E.A.L 2's dump
bug before AntBox 7dcfbb3e); the BMP reader takes 24- and 32-bit, bottom-up and top-down."""
import os
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare_shots as cs  # noqa: E402

W, H = 160, 120


def scene_1555():
    """A frame as the title wrote it: X1R5G5B5 words, colour bars over a grey ramp, a sky."""
    bars = [(31, 4, 4), (4, 28, 6), (6, 8, 30), (28, 26, 6), (20, 20, 20), (30, 14, 2),
            (10, 22, 26), (26, 6, 24)]
    px = []
    for y in range(H):
        for x in range(W):
            if y < H // 3:
                r, g, b = 8 + x * 8 // W, 14 + y * 6 // (H // 3), 26
            elif y < 2 * H // 3:
                r, g, b = bars[x * len(bars) // W]
            else:
                v = x * 31 // W
                r, g, b = v, v, (v + 3) % 32
            px.append(0x8000 | r << 10 | g << 5 | b)
    return px


def ex5(v):
    return v << 3 | v >> 2


def ex6(v):
    return v << 2 | v >> 4


def decode_1555(px):
    rows = []
    for y in range(H):
        r = bytearray()
        for v in px[y * W:(y + 1) * W]:
            r += bytes((ex5(v >> 10 & 31), ex5(v >> 5 & 31), ex5(v & 31)))
        rows.append(bytes(r))
    return rows


def decode_565(px):
    """The bug: the same words read as R5G6B5."""
    rows = []
    for y in range(H):
        r = bytearray()
        for v in px[y * W:(y + 1) * W]:
            r += bytes((ex5(v >> 11 & 31), ex6(v >> 5 & 63), ex5(v & 31)))
        rows.append(bytes(r))
    return rows


def window_of(rows, scale=2, bar=40):
    """What the window shows: the frame scaled up, with black bars left and right."""
    out = []
    for y in range(H * scale):
        src = rows[y // scale]
        r = bytearray(b'\0' * 3 * bar)
        for x in range(W * scale):
            r += src[(x // scale) * 3:(x // scale) * 3 + 3]
        r += b'\0' * 3 * bar
        out.append(bytes(r))
    return W * scale + 2 * bar, H * scale, out


def make_run(d, dump_rows, flips=(300, 600)):
    px = scene_1555()
    ww, wh, wrows = window_of(decode_1555(px))
    for f in flips:
        cs.write_bmp(os.path.join(d, f'wwin_flip{f:05d}.bmp'), ww, wh, wrows)
        cs.write_bmp(os.path.join(d, f'fflip_{f:05d}.bmp'), W, H, dump_rows(px))


def test_right_decode_passes(tmp_path, capsys):
    make_run(str(tmp_path), decode_1555)
    assert cs.main([str(tmp_path)]) == 0
    out = capsys.readouterr().out
    assert '2 pairs' in out and 'PASS' in out


def test_565_misread_fails(tmp_path, capsys):
    make_run(str(tmp_path), decode_565)
    assert cs.main([str(tmp_path), '--json', str(tmp_path / 'r.json')]) == 1
    out = capsys.readouterr().out
    assert 'FAIL' in out
    r = cs.compare(str(tmp_path / 'wwin_flip00300.bmp'), str(tmp_path / 'fflip_00300.bmp'))
    # Red's top bit is the X bit (set here), its own bits move down one: red jumps.
    assert abs(r['channel_delta'][0]) > 20 and r['mad'] > 24


def test_565_misread_fails_on_cast_alone(tmp_path):
    """Even with the mean and channel limits off, the colour cast catches it."""
    make_run(str(tmp_path), decode_565)
    assert cs.main([str(tmp_path), '--max-mad', '999', '--max-channel', '999']) == 1


def test_no_pairs_is_exit_2(tmp_path):
    px = scene_1555()
    cs.write_bmp(str(tmp_path / 'fflip_00300.bmp'), W, H, decode_1555(px))
    assert cs.main([str(tmp_path)]) == 2


def test_host_dumps_and_prefixes(tmp_path):
    make_run(str(tmp_path), decode_1555, flips=(300,))
    # fb_dump_host's <prefix>host_flip_ files are not dumps of the frame.
    cs.write_bmp(str(tmp_path / 'fhost_flip_00300.bmp'), 4, 4, [b'\xff' * 12] * 4)
    pairs, _, dumps = cs.find_pairs(str(tmp_path))
    assert list(pairs) == [300] and pairs[300][1].endswith('fflip_00300.bmp')
    assert list(dumps) == [300]
    assert cs.find_pairs(str(tmp_path), 'x', None)[0] == {}


def test_trim_black():
    ww, wh, wrows = window_of(decode_1555(scene_1555()))
    assert cs.trim_black(ww, wh, wrows) == (40, 0, 40 + 2 * W, 2 * H)


def write_bmp32(path, w, h, rows, top_down, bitfields):
    """A 32-bit BMP: BI_RGB (X8R8G8B8) or BI_BITFIELDS with R in the low byte."""
    stride = w * 4
    hsz = 40
    extra = struct.pack('<III', 0xFF, 0xFF00, 0xFF0000) if bitfields else b''
    off = 14 + hsz + len(extra)
    body = bytearray()
    order = range(h) if top_down else range(h - 1, -1, -1)
    for y in order:
        r = rows[y]
        for x in range(w):
            R, G, B = r[x * 3], r[x * 3 + 1], r[x * 3 + 2]
            body += bytes((R, G, B, 0xFF)) if bitfields else bytes((B, G, R, 0xFF))
    with open(path, 'wb') as f:
        f.write(b'BM' + struct.pack('<IHHI', off + len(body), 0, 0, off))
        f.write(struct.pack('<IiiHHIIiiII', hsz, w, -h if top_down else h, 1, 32,
                            3 if bitfields else 0, len(body), 0, 0, 0, 0))
        f.write(extra + bytes(body))


def test_read_formats(tmp_path):
    rows = [b''.join(bytes((10 * x + y, 20 * y, 7 + x)) for x in range(5)) for y in range(3)]
    p24 = str(tmp_path / 'a.bmp')
    cs.write_bmp(p24, 5, 3, rows)          # 5 * 3 bytes a row: padded
    assert cs.read_bmp(p24) == (5, 3, rows)
    for td in (False, True):
        for bf in (False, True):
            p = str(tmp_path / f'b{td}{bf}.bmp')
            write_bmp32(p, 5, 3, rows, td, bf)
            assert cs.read_bmp(p) == (5, 3, rows), (td, bf)


def test_cli(tmp_path):
    make_run(str(tmp_path), decode_565, flips=(5,))
    here = os.path.dirname(os.path.abspath(__file__))
    p = subprocess.run([sys.executable, os.path.join(here, 'compare_shots.py'), str(tmp_path)],
                       capture_output=True, text=True)
    assert p.returncode == 1 and 'flip 5:' in p.stdout
