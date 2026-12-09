"""tools/memscan_diff.py on synthetic dumps (the runtime's dump format)."""
import json
import struct

import pytest

from tools import memscan_diff as M

BASE = 0x10000


def dump(path, words=None, size=0x400, floats=None):
    data = bytearray(size)
    for va, v in (words or {}).items():
        struct.pack_into("<I", data, va - BASE, v)
    for va, v in (floats or {}).items():
        struct.pack_into("<f", data, va - BASE, v)
    path.write_bytes(M.MAGIC + struct.pack("<II", BASE, size) + bytes(data))
    return str(path)


def test_lives(tmp_path):
    a = dump(tmp_path / "a", {0x10100: 3, 0x10200: 3, 0x10300: 3})
    b = dump(tmp_path / "b", {0x10100: 2, 0x10200: 3, 0x10300: 7})
    c = dump(tmp_path / "c", {0x10100: 1, 0x10200: 3, 0x10300: 6})
    addrs, values = M.scan([M.read_dump(p) for p in (a, b, c)], "u32", "3", ["eq=2", "decby=1"])
    assert addrs == [0x10100] and values == [[3, 2, 1]]
    # with no step, a later dump is compared with "changed"
    addrs, _ = M.scan([M.read_dump(p) for p in (a, b, c)], "u32", "3", [])
    assert addrs == [0x10100, 0x10300]


def test_unknown_start_and_unaligned_value(tmp_path):
    a = dump(tmp_path / "a", {0x10100: 5})
    b = dump(tmp_path / "b", {0x10100: 9, 0x10204: 1})
    addrs, _ = M.scan([M.read_dump(p) for p in (a, b)], "u32", None, ["inc"])
    assert addrs == [0x10100, 0x10204]
    # a value straddling two slots is not a slot
    c = tmp_path / "c"
    data = bytearray(0x40)
    data[2:6] = struct.pack("<I", 77)
    c.write_bytes(M.MAGIC + struct.pack("<II", BASE, 0x40) + bytes(data))
    assert M.scan([M.read_dump(str(c))], "u32", "77", [])[0] == []
    assert M.scan([M.read_dump(str(c))], "u16", "77", [])[0] == [BASE + 2]


def test_floats(tmp_path):
    a = dump(tmp_path / "a", floats={0x10010: 100.0, 0x10020: 100.00001, 0x10030: 50.0})
    b = dump(tmp_path / "b", floats={0x10010: 87.5, 0x10020: 100.00001, 0x10030: 50.0})
    addrs, values = M.scan([M.read_dump(p) for p in (a, b)], "f32", "100", ["lt=90"])
    assert addrs == [0x10010] and values[0] == [100.0, 87.5]


def test_bad_input(tmp_path):
    p = tmp_path / "x"
    p.write_bytes(b"nope")
    with pytest.raises(ValueError):
        M.read_dump(str(p))
    a = dump(tmp_path / "a")
    b = dump(tmp_path / "b", size=0x800)
    with pytest.raises(ValueError):
        M.scan([M.read_dump(a), M.read_dump(b)], "u32", None, [])
    with pytest.raises(ValueError):
        M.parse_step("u32", "eq")
    with pytest.raises(ValueError):
        M.parse_step("u32", "sideways")


def test_cli(tmp_path, capsys):
    a = dump(tmp_path / "a", {0x10100: 3})
    b = dump(tmp_path / "b", {0x10100: 2})
    out = tmp_path / "o.json"
    assert M.main(["--type", "u32", a, b, "--start", "3", "--step", "eq=2", "--json", str(out)]) == 0
    assert "1 candidates" in capsys.readouterr().out
    assert json.loads(out.read_text())["candidates"] == {"0x00010100": [3.0, 2.0]}
    with pytest.raises(SystemExit):
        M.main([a, "--step", "inc"])
