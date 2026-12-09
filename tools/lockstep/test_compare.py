"""tools/lockstep/compare.py: traces written the way lockstep.c writes them.

    python3 -m pytest -q tools/lockstep/test_compare.py

tests/lockstep checks the C writer against this reader end to end.
"""
import importlib.util
import pathlib
import struct

import pytest

_spec = importlib.util.spec_from_file_location(
    "lockstep_compare", pathlib.Path(__file__).with_name("compare.py"))
cmp = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cmp)

RANGES = [(0x00100000, 0x2800, ".data"), (0x00200000, 0x1000, ".bss")]  # 3 + 1 chunks


def run(n, change=None, flags=None):
    """n records of 4 chunks; change = {record: {chunk: hash}} from there on."""
    hashes, out = [1, 2, 3, 4], []
    for k in range(n):
        hashes = [h + (k if i == 0 else 0) for i, h in enumerate([1, 2, 3, 4])]
        for at, ch in (change or {}).items():
            if k >= at:
                for i, h in ch.items():
                    hashes[i] = h
        out.append((k, (flags or {}).get(k, 0), list(hashes)))
    return out


def traces(tmp_path, ra, rb, ranges=RANGES):
    pa, pb = tmp_path / "a.trace", tmp_path / "b.trace"
    cmp.write_trace(pa, ranges, ra)
    cmp.write_trace(pb, ranges, rb)
    return cmp.Trace(pa), cmp.Trace(pb)


def test_reads_back_layout_and_deltas(tmp_path):
    a, _ = traces(tmp_path, run(5), run(5))
    assert a.mode == 1 and a.chunk == 4096
    assert [c[1:] for c in a.chunks] == [(0x100000, 0x101000), (0x101000, 0x102000),
                                        (0x102000, 0x102800), (0x200000, 0x201000)]
    assert len(a.records) == 5
    assert len(a.records[0][2]) == 4          # the first record has every chunk
    assert [i for i, _ in a.records[1][2]] == [0]   # then only what changed


def test_same_runs_match(tmp_path):
    status, lines = cmp.compare(*traces(tmp_path, run(30), run(30)))
    assert status == 0
    assert "the same for 30" in lines[0]


def test_first_difference_names_tick_and_address(tmp_path):
    a, b = traces(tmp_path, run(30), run(30, change={17: {2: 99}, 20: {3: 7}}))
    status, lines = cmp.compare(a, b)
    text = "\n".join(lines)
    assert status == 1
    assert "record 17, tick A 17 / B 17" in text
    assert "1 chunk(s) differ" in text
    assert ".data" in text and "0x00102000-0x00102800" in text   # the short last chunk


def test_ignore_skips_a_range(tmp_path):
    a, b = traces(tmp_path, run(30), run(30, change={17: {2: 99}, 20: {3: 7}}))
    status, lines = cmp.compare(a, b, ignore=[cmp.parse_ignore("0x102000+0x800")])
    assert status == 1 and "record 20" in lines[0] and ".bss" in "\n".join(lines)
    status, _ = cmp.compare(a, b, ignore=[cmp.parse_ignore("0x102000-0x102800"),
                                          cmp.parse_ignore("0x200000+0x1000")])
    assert status == 0


def test_tick_numbering_is_timing(tmp_path):
    rb = [(t + (1 if k >= 9 else 0), f, h) for k, (t, f, h) in enumerate(run(12))]
    status, lines = cmp.compare(*traces(tmp_path, run(12), rb))
    assert status == 1
    assert "tick A 9 / B 10" in lines[0]
    assert "timing" in lines[1]


def test_length_and_prefix(tmp_path):
    a, b = traces(tmp_path, run(10), run(14))
    assert cmp.compare(a, b)[0] == 1
    assert cmp.compare(a, b, prefix=True)[0] == 0


def test_flagged_ticks_are_noted(tmp_path):
    a, b = traces(tmp_path, run(10, flags={3: cmp.FLAG_FREE}), run(10, flags={5: cmp.FLAG_UNSETTLED}))
    status, lines = cmp.compare(a, b)
    text = "\n".join(lines)
    assert status == 0
    assert "A has 1 tick(s) whose clock ran free" in text
    assert "B has 0 tick(s) whose clock ran free and 1 that never settled, the first at tick 5" in text


def test_layout_mismatch_and_bad_files(tmp_path):
    a, _ = traces(tmp_path, run(3), run(3))
    pc = tmp_path / "c.trace"
    cmp.write_trace(pc, RANGES[:1], [(0, 0, [1, 2, 3])])
    with pytest.raises(cmp.TraceError):
        cmp.compare(a, cmp.Trace(pc))
    bad = tmp_path / "bad.trace"
    bad.write_bytes(b"nope")
    assert cmp.main([str(bad), str(pc)]) == 2


def test_cut_short_trace(tmp_path):
    a, _ = traces(tmp_path, run(6), run(6))
    data = pathlib.Path(a.path).read_bytes()
    short = tmp_path / "short.trace"
    short.write_bytes(data[:-5])          # a run killed mid-record
    s = cmp.Trace(short)
    assert s.truncated and len(s.records) == 5
    assert cmp.compare(a, s, prefix=True)[0] == 0
    assert cmp.compare(a, s)[0] == 1


def test_parse_ignore():
    assert cmp.parse_ignore("0x1000-0x2000") == (0x1000, 0x2000)
    assert cmp.parse_ignore("4096+16") == (4096, 4112)
    with pytest.raises(Exception):
        cmp.parse_ignore("0x2000-0x1000")


def test_main_info(tmp_path, capsys):
    a, _ = traces(tmp_path, run(4, flags={2: cmp.FLAG_FREE}), run(4))
    assert cmp.main(["--info", str(a.path)]) == 0
    out = capsys.readouterr().out
    assert "4 record(s)" in out and "1 free" in out and ".bss" in out


def test_header_bytes_match_the_c_writer(tmp_path):
    """The layout lockstep.c writes (lockstep.h): checked byte for byte."""
    p = tmp_path / "h.trace"
    cmp.write_trace(p, [(0x1000, 0x10, "x")], [(7, 2, [0xABCD])])
    d = p.read_bytes()
    assert d[:8] == b"AXLSTEP1"
    assert struct.unpack_from("<4I", d, 8) == (1, 4096, 1, 1)
    assert struct.unpack_from("<2I", d, 24) == (0x1000, 0x10)
    assert d[32:56] == b"x".ljust(24, b"\0")
    assert struct.unpack_from("<3IIQ", d, 56) == (7, 2, 1, 0, 0xABCD)
    assert len(d) == 56 + 24
