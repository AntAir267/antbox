"""nvrcap.py: the push-buffer words and the capture's records, as nv2a_pb_scan.c and
tools/nvr_replay/replay.c read them."""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nvrcap  # noqa: E402


def test_headers():
    pb = nvrcap.PushBuffer()
    pb.m(0x0200, 1, 2)
    pb.ni(0x1818, [7, 8, 9])
    pb.m(0x0130, 0, subch=3)
    assert pb.words == [2 << 18 | 0x0200, 1, 2,
                        0x40000000 | 3 << 18 | 0x1818, 7, 8, 9,
                        1 << 18 | 3 << 13 | 0x0130, 0]


def test_long_runs_split():
    pb = nvrcap.PushBuffer()
    pb.ni(0x1818, list(range(3000)))
    assert pb.words[0] == 0x40000000 | 2047 << 18 | 0x1818
    assert pb.words[2048] == 0x40000000 | (3000 - 2047) << 18 | 0x1818
    pb = nvrcap.PushBuffer()
    pb.m(0x0B80, *range(2050))
    assert pb.words[2048] == 3 << 18 | ((0x0B80 + 4 * 2047) & 0x1FFC)


def test_capture_records(tmp_path):
    pb = nvrcap.parse_methods(['0x0200 0x02800000  # clip', 'kick', 'ni 0x1818 1 2', ''])
    path = tmp_path / 'c.nvrcap'
    nvrcap.write_capture(str(path), pb, [(0x00200000, b'\x01\x02')])
    raw = path.read_bytes()
    assert raw[:8] == b'NVRCAP01'
    at, recs = 8, []
    while at < len(raw):
        t, = struct.unpack_from('<I', raw, at)
        at += 4
        if t == nvrcap.NVRCAP_SPACE:
            recs.append((t,) + struct.unpack_from('<IIQ', raw, at)); at += 16
        elif t == nvrcap.NVRCAP_STATE:
            recs.append((t,) + struct.unpack_from('<III', raw, at)); at += 12
        elif t == nvrcap.NVRCAP_PAGE:
            space, off = struct.unpack_from('<II', raw, at)
            recs.append((t, space, off, raw[at + 8:at + 8 + 4096])); at += 8 + 4096
        elif t == nvrcap.NVRCAP_KICK:
            recs.append((t,) + struct.unpack_from('<II', raw, at)); at += 8
        else:
            recs.append((t,))
    assert recs[0] == (nvrcap.NVRCAP_SPACE, 1, 0x80000000, 0x04000000)
    assert recs[1] == (nvrcap.NVRCAP_STATE, 0x04000000, 0, 0)
    pages = {r[2]: r[3] for r in recs if r[0] == nvrcap.NVRCAP_PAGE}
    assert pages[0x00200000][:2] == b'\x01\x02'
    assert struct.unpack_from('<5I', pages[nvrcap.PB_OFFSET]) == \
        (1 << 18 | 0x0200, 0x02800000, 0x40000000 | 2 << 18 | 0x1818, 1, 2)
    kicks = [r[1:] for r in recs if r[0] == nvrcap.NVRCAP_KICK]
    base = 0x80000000 | nvrcap.PB_OFFSET
    assert kicks == [(base, base + 8), (base + 8, base + 20)]
    assert recs[-1] == (nvrcap.NVRCAP_END,)
