"""tools/disasm/code_ptrs.py on a synthetic XBE: which data words become
seeds for missed indirect-call targets."""
import json
import struct

from tools.disasm import code_ptrs
from tools.doctor import build_report
from tools.xbe_parser.xbe_parser import XBEParser
from tools.xdk import testxbe

TEXT = testxbe.BASE + testxbe.HDR          # 0x11000
RDATA = TEXT + 0x1000

A = TEXT + 0x00          # known function
B = TEXT + 0x10          # after cc padding, never named in code: a seed
C = TEXT + 0x20          # known function running to 0x40
C_IN = TEXT + 0x30       # after a ret inside C: reported, never seeded
T = TEXT + 0x40          # aligned, no padding before it, next to a known pointer: a seed
U = TEXT + 0x48          # unaligned, no padding: no
BAD = TEXT + 0x60        # after padding, but does not decode
LONE = TEXT + 0x70       # aligned, no padding, no known neighbour: no


def text():
    t = bytearray(b"\xCC" * 0x80)
    t[0x00:0x05] = b"\x55\x8B\xEC\x5D\xC3"                 # push ebp; mov ebp,esp; pop ebp; ret
    t[0x10:0x17] = b"\x55\x8B\xEC\x33\xC0\x5D\xC3"         # ... xor eax,eax ...
    t[0x20:0x30] = b"\x55\x8B\xEC" + b"\x90" * 11 + b"\x5D\xC3"
    t[0x2F] = 0xC3
    t[0x30:0x35] = b"\x33\xC0\x40\x40\xC3"
    t[0x35:0x40] = b"\x8B\xC0" * 5 + b"\x5D"               # ends in pop ebp: not padding
    t[0x40:0x45] = b"\x33\xC0\x40\x40\xC3"
    t[0x45:0x48] = b"\x8B\xC0\x5D"
    t[0x48:0x4D] = b"\x33\xC0\x40\x40\xC3"
    t[0x4D:0x50] = b"\x8B\xC0\x5D"
    t[0x60:0x64] = b"\xFF\xFF\xFF\xFF"                     # not an instruction
    t[0x6F] = 0x5D
    t[0x70:0x75] = b"\x33\xC0\x40\x40\xC3"
    return bytes(t)


def rdata():
    words = [A, T, B, C_IN, U, 0x12345678, BAD, 0, 0, 0, LONE, 0, 0, 0]
    return b"".join(struct.pack("<I", w) for w in words)


def make(tmp_path):
    p = tmp_path / "t.xbe"
    # .rdata flagged executable, as Xbox linkers do
    p.write_bytes(testxbe.build([(".text", TEXT, text()), (".rdata", RDATA, rdata())]))
    funcs = [{"start": "0x%08X" % A, "end": "0x%08X" % (A + 0x10)},
             {"start": "0x%08X" % C, "end": "0x%08X" % (C + 0x20)}]
    fj = tmp_path / "functions.json"
    fj.write_text(json.dumps(funcs))
    return str(p), str(fj), funcs


def test_rules(tmp_path):
    p, _, funcs = make(tmp_path)
    r = code_ptrs.scan(XBEParser(p).parse(), funcs)
    assert r["seeds"] == [B, T]
    assert r["inside"] == [C_IN]
    assert r["stats"]["point_into_code"] == 6          # T B C_IN U BAD LONE


def test_known_targets_are_not_seeds(tmp_path):
    p, _, funcs = make(tmp_path)
    funcs.append({"start": "0x%08X" % B, "end": "0x%08X" % (B + 7)})
    r = code_ptrs.scan(XBEParser(p).parse(), funcs)
    assert B not in r["seeds"] and T in r["seeds"]


def test_cli_writes_seed_functions_form(tmp_path, capsys):
    p, fj, _ = make(tmp_path)
    out, rep = tmp_path / "seeds.json", tmp_path / "r.json"
    assert code_ptrs.main([p, fj, "--out", str(out), "--json", str(rep)]) == 0
    assert json.loads(out.read_text()) == [{"start": "0x%08X" % B}, {"start": "0x%08X" % T}]
    assert json.loads(rep.read_text())["inside"] == ["0x%08X" % C_IN]
    assert "2 seeds, 1 after padding inside a function" in capsys.readouterr().out


def test_doctor_reports_it(tmp_path):
    p, fj, _ = make(tmp_path)
    r = build_report(functions=fj, code_ptrs_xbe=p)
    assert r["code_pointers"]["seeds"] == 2
    assert any("code_ptrs" in item["reason"] for item in r["priorities"])
    assert "code_pointers" not in build_report(functions=fj)
