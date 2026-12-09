"""tools/nvr_replay/methodlog.py on a tiny synthetic NVRCAP01 capture.

Two kicks over three push-buffer pages: SET_OBJECT on subchannel 1 (its
class from RAMHT in the captured NV2A space), increasing and non-increasing
methods, a jump, a header of no parameters, a call and its return, a
software method whose dispatcher patched the next header into a
FLIP_STALL (the PAGE before the SWM record), and a method whose second
parameter is in the next kick. The log is compared line for line.
"""
import io
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import methodlog  # noqa: E402

C = 0x80000000
NV2A = 0xFD000000


def hdr(subch, method, count, noninc=False):
    return (0x40000000 if noninc else 0) | (count << 18) | (subch << 13) | method


def page(words_at):
    """A 4 KB page from {offset in page: word}."""
    b = bytearray(4096)
    for off, w in words_at.items():
        struct.pack_into("<I", b, off, w)
    return bytes(b)


def rec(t, *fields, body=b""):
    return struct.pack("<I", t) + b"".join(fields) + body


def u32(*v):
    return struct.pack("<%dI" % len(v), *v)


def capture(swm=True):
    pa = page({0x000: hdr(1, 0x0, 1), 0x004: 0xBEEF0001,
               0x008: hdr(0, 0x200, 2), 0x00C: 0x11, 0x010: 0x22,
               0x014: hdr(0, 0x1818, 3, noninc=True), 0x018: 0xA, 0x01C: 0xB, 0x020: 0xC,
               0x024: 0x2000 | 1})                       # jump to 0x2000
    pb = {0x000: hdr(0, 0x1700, 0),                       # no parameters
          0x004: 0x3000 | 2,                              # call 0x3000
          0x008: hdr(0, 0x100, 1), 0x00C: 5,              # software method 5
          0x010: hdr(0, 0x1234, 1), 0x014: 0x77,          # (patched below)
          0x018: hdr(0, 0x300, 2), 0x01C: 0x33, 0x020: 0x44}
    pb_patched = dict(pb)
    pb_patched[0x010] = hdr(0, 0x130, 1)                  # FLIP_STALL
    pb_patched[0x014] = 0
    pc = page({0x000: hdr(1, 0x300, 1), 0x004: 0x55, 0x008: 0x00020000})
    nv_regs = page({0x210: 0x10 << 4})                    # RAMHT at PRAMIN 0x10000, 4 KB
    ramht = page({0x000: 0xBEEF0001, 0x004: 0x80000000 | (0x2000 >> 4)})
    inst = page({0x000: 0x62})                            # the object: surfaces 2D
    out = b"NVRCAP01"
    out += rec(1, u32(1, C), struct.pack("<Q", 0x400000))
    out += rec(1, u32(2, NV2A), struct.pack("<Q", 0x1000000))
    out += rec(1, u32(0, 0), struct.pack("<Q", 0x4000000))   # RAM: skipped
    out += rec(9, u32(13), body=b"RENDER_SCALE=")             # ENV, 13 bytes
    out += rec(2, u32(2, 0x2000), body=nv_regs)
    out += rec(2, u32(2, 0x710000), body=ramht)
    out += rec(2, u32(2, 0x702000), body=inst)
    out += rec(2, u32(0, 0x1000), body=page({0: 0xFFFFFFFF}))  # RAM page: ignored
    out += rec(2, u32(1, 0x1000), body=pa)
    out += rec(2, u32(1, 0x2000), body=page(pb))
    out += rec(2, u32(1, 0x3000), body=pc)
    out += rec(7, u32(0x10000, 0x10000, 0x20000, 0))         # STATE2
    out += rec(3, u32(C + 0x1000, C + 0x2020))
    if swm:
        out += rec(2, u32(1, 0x2000), body=page(pb_patched))
        out += rec(8, u32(5))
    out += rec(6, body=bytes(768))                            # GAMMA
    out += rec(3, u32(C + 0x2020, C + 0x2024))
    out += rec(4)
    return out


EXPECT = """\
nv2a_pgraph_method 1: 0x62 -> 0x0 0xBEEF0001
nv2a_pgraph_method 0: 0x97 -> 0x200 0x11
nv2a_pgraph_method 0: 0x97 -> 0x204 0x22
nv2a_pgraph_method 0: 0x97 -> 0x1818 0xA
nv2a_pgraph_method 0: 0x97 -> 0x1818 0xB
nv2a_pgraph_method 0: 0x97 -> 0x1818 0xC
nv2a_pgraph_method 0: 0x97 -> 0x1700 <NO_DATA>
nv2a_pgraph_method 1: 0x62 -> 0x300 0x55
nv2a_pgraph_method 0: 0x97 -> 0x100 0x5
Flip (stall) 1

nv2a_pgraph_method 0: 0x97 -> 0x130 0x0
nv2a_pgraph_method 0: 0x97 -> 0x300 0x33
nv2a_pgraph_method 0: 0x97 -> 0x304 0x44
"""


def run(data, **kw):
    out = io.StringIO()
    cap = methodlog.Capture(io.BytesIO(data), out, **kw)
    cap.run()
    return out.getvalue(), cap


def test_log_matches():
    got, cap = run(capture())
    assert got == EXPECT
    assert cap.kicks == 2 and cap.swm_missing == 0


def test_kick_markers_and_range():
    got, _ = run(capture(), show_kicks=True)
    assert got.splitlines()[0] == "# kick 0: 0x80001000 -> 0x80002020"
    assert "# kick 1: 0x80002020 -> 0x80002024" in got
    got, _ = run(capture(), lo=1, hi=1)
    assert got == "nv2a_pgraph_method 0: 0x97 -> 0x304 0x44\n"


def test_without_the_dispatchers_record():
    """No SWM record: the unpatched header is walked, and it is counted."""
    got, cap = run(capture(swm=False))
    assert "0x97 -> 0x1234 0x77" in got and "Flip (stall)" not in got
    assert cap.swm_missing == 1


def test_main_writes_a_file(tmp_path):
    p = tmp_path / "c.nvrcap"
    p.write_bytes(capture())
    o = tmp_path / "log.txt"
    assert methodlog.main([str(p), "--out", str(o)]) == 0
    lines = o.read_text().splitlines(keepends=True)
    assert lines[0].startswith("pgraph method log from methodlog.py")
    assert "".join(lines[2:]) == EXPECT
    (tmp_path / "bad").write_bytes(b"NOTACAPT")
    assert methodlog.main([str(tmp_path / "bad")]) == 1
