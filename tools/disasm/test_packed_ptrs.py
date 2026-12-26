"""tools/disasm/packed_ptrs.py on a synthetic XBE (L225, D2): packed code
pointer tables are found and ranked by evidence, decoys rank below zero, and
nothing is ever seeded."""
import json
import struct
from pathlib import Path

import pytest

from tools.disasm import packed_ptrs
from tools.xbe_parser.xbe_parser import XBEParser
from tools.xdk import testxbe

TEXT = testxbe.BASE + testxbe.HDR          # 0x11000
RDATA = TEXT + 0x1000

F0 = TEXT + 0x00                           # known; names the table (push imm32)
K1, K2 = TEXT + 0x20, TEXT + 0x30          # known frameless handlers
H1, H2 = TEXT + 0x40, TEXT + 0x50          # frameless x87 handlers, no function yet
BODY = TEXT + 0x70                         # known function, 0x70..0xF0
BAD = TEXT + 0xF0                          # bytes that are no instruction
U1, U2, U3 = TEXT + 0x100, TEXT + 0x110, TEXT + 0x120   # after padding, nothing confirms them
TABLE = RDATA + 0x01                       # {u16 id; u32 fn} x 4, packed: fn off a dword boundary


def text():
    t = bytearray(b"\xCC" * 0x140)
    t[0x00:0x0D] = (b"\x55\x8B\xEC\x68" + struct.pack("<I", TABLE)
                    + b"\x83\xC4\x04\x5D\xC3")             # push ebp; ...; push TABLE; add esp,4; pop ebp; ret
    t[0x20:0x23] = b"\xD9\xE1\xC3"                         # fabs; ret
    t[0x30:0x33] = b"\xD9\xFA\xC3"                         # fsqrt; ret
    t[0x40:0x43] = b"\xD9\xE8\xC3"                         # fld1; ret
    t[0x50:0x53] = b"\xD9\xEE\xC3"                         # fldz; ret
    t[0x70:0xF0] = b"\x55\x8B\xEC" + b"\x8B\xC0" * 61 + b"\x5D" + b"\xC3"
    t[0xF0:0xF8] = b"\xFF" * 8
    for u in (0x100, 0x110, 0x120):
        t[u:u + 3] = b"\xD9\xE0\xC3"                       # fchs; ret
    return bytes(t)


def rdata():
    r = bytearray(0x80)
    for k, fn in enumerate((K1, H1, K2, H2)):
        struct.pack_into("<HI", r, 0x01 + 6 * k, k + 1, fn)
    for k, fn in enumerate((BODY + 0x05, BODY + 0x13, BODY + 0x21)):   # mid-body decoys
        struct.pack_into("<I", r, 0x31 + 5 * k, fn)
    for k in range(3):                                                  # not code
        struct.pack_into("<I", r, 0x51 + 7 * k, BAD + k)
    for k, fn in enumerate((U1, U2, U3)):                               # nothing confirmed
        struct.pack_into("<I", r, 0x69 + 5 * k, fn)
    return bytes(r)


@pytest.fixture
def game(tmp_path):
    p = tmp_path / "t.xbe"
    p.write_bytes(testxbe.build([(".text", TEXT, text()), (".rdata", RDATA, rdata())]))
    funcs = [{"start": "0x%08X" % F0, "end": "0x%08X" % (F0 + 0x0D)},
             {"start": "0x%08X" % K1, "end": "0x%08X" % (K1 + 3)},
             {"start": "0x%08X" % K2, "end": "0x%08X" % (K2 + 3)},
             {"start": "0x%08X" % BODY, "end": "0x%08X" % (BODY + 0x80)}]
    fj = tmp_path / "functions.json"
    fj.write_text(json.dumps(funcs))
    return str(p), str(fj), funcs


def test_finds_the_packed_table_and_ranks_decoys_below(game):
    p, _, funcs = game
    r = packed_ptrs.scan(XBEParser(p).parse(), funcs)
    by = {t["va"]: t for t in r["tables"]}
    real = by[TABLE + 2]
    assert real["stride"] == 6 and real["records"] == 4
    assert real["targets"] == [K1, H1, K2, H2]
    assert real["classes"] == ["start", "boundary", "start", "boundary"]
    assert real["code_refs"] == [F0 + 4]
    assert real["confirmed"] == 0.5
    assert r["tables"][0] is real and real["score"] > 0
    decoy, bad = by[RDATA + 0x31], by[RDATA + 0x51]
    assert decoy["classes"] == ["inside"] * 3 and decoy["score"] < 0
    assert set(bad["classes"]) == {"no-decode"} and bad["score"] < 0
    # ranked above zero, but nothing confirms it: no candidates from it
    lone = by[RDATA + 0x69]
    assert lone["classes"] == ["boundary"] * 3 and lone["score"] > 0
    assert lone["confirmed"] == 0
    assert [c["start"] for c in r["candidates"]] == [H1, H2]


def test_runtime_feedback_ranks_first(game):
    p, _, funcs = game
    r = packed_ptrs.scan(XBEParser(p).parse(), funcs, observed={H2: 2, BAD: 2})
    real = r["tables"][0]
    assert real["targets"] == [K1, H1, K2, H2]
    assert real["classes"][3] == "observed-unresolved"
    plain = packed_ptrs.scan(XBEParser(p).parse(), funcs)["tables"][0]
    assert real["score"] > plain["score"]
    # an observed address that is not code is still not code
    bad = {t["va"]: t for t in r["tables"]}[RDATA + 0x51]
    assert bad["classes"][0] == "no-decode"


def test_a_column_across_shorter_runs_is_kept():
    # words every 4 bytes in three groups, 20 apart: the stride-20 column
    # [1, 21, 41] is its own run though each word is in a stride-4 run
    hits = {o: 0x11000 for o in (1, 5, 9, 21, 25, 29, 41, 45, 49)}
    runs = packed_ptrs._runs(hits, 0x12000)
    got = {(r["stride"], tuple(w - 0x12000 for w in r["words"])) for r in runs}
    assert (4, (1, 5, 9)) in got and (20, (1, 21, 41)) in got
    # a stride-8 run inside one stride-4 run is not
    runs = packed_ptrs._runs({o: 0x11000 for o in range(1, 1 + 4 * 6, 4)}, 0x12000)
    assert [(r["stride"], r["records"]) for r in runs] == [(4, 6)]


def test_report_only(game, tmp_path, capsys):
    """The scanner never makes a function start: no seed output, and the
    disassembler does not run it."""
    p, fj, funcs = game
    before = json.loads(Path(fj).read_text())
    out = tmp_path / "r.json"
    assert packed_ptrs.main([p, fj, "--json", str(out)]) == 0
    assert "nothing is seeded" in capsys.readouterr().out
    rep = json.loads(out.read_text())
    assert [c["start"] for c in rep["candidates"]] == ["0x%08X" % v for v in (H1, H2)]
    assert json.loads(Path(fj).read_text()) == before
    with pytest.raises(SystemExit):
        packed_ptrs.main([p, fj, "--out", str(tmp_path / "seeds.json")])
    src = Path(packed_ptrs.__file__).with_name("functions.py").read_text()
    assert "packed_ptrs" not in src


def test_candidate_gate_is_exact():
    # 50 of 101 confirmed is under half (a rounded 0.50 would pass it)
    assert not packed_ptrs.eligible(10, ["start"] * 50 + ["boundary"] * 51)
    assert packed_ptrs.eligible(10, ["start"] * 51 + ["boundary"] * 50)
    # a mostly confirmed, positive run with one target that is not code
    assert not packed_ptrs.eligible(10, ["start"] * 5 + ["boundary", "no-decode"])
    assert not packed_ptrs.eligible(0, ["start"] * 3)
