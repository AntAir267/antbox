"""tools/xbe_port.py on two synthetic XBEs: the second has a 0x1000-byte
block of new code inserted after the third function (everything after it,
code and the data section, moves) and one function taken out.

  - functions before the block keep their address, those after move by the
    block less what was taken out; the one taken out is not found
  - data referenced by the code moves with the data section, and so does
    an address in a structure past the operand that names it
  - a function among identical copies is reported ambiguous, never guessed;
    the copies at the run's ends, told apart by their neighbours, port
  - --toml and --json rewrite a config's addresses in place
"""
import json
import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

pytest.importorskip("capstone")

from tools import xbe_port  # noqa: E402
from tools.xbe_parser.xbe_parser import ENTRY_RETAIL_XOR, THUNK_RETAIL_XOR  # noqa: E402

BASE = 0x10000
TEXT_VA = BASE + 0x1000
N_FUNCS = 19


def align(v, a):
    return (v + a - 1) // a * a


def func_body(i, data_va, call_rel):
    """12 instructions, told apart by i's constants. Functions 7 to 18 are
    one body twelve times over, naming the same data: a run long enough
    that a copy in its middle has the same neighbours as the next for
    every window the porter tries."""
    k = min(i, 7)
    d = data_va + 0x10 * k
    return b"".join([
        b"\x55",                                     # push ebp
        b"\x8b\xec",                                 # mov ebp, esp
        b"\xa1" + struct.pack("<I", d),              # mov eax, [d]
        b"\x05" + struct.pack("<I", 0x100 + 7 * k),  # add eax, k-constant
        b"\xa3" + struct.pack("<I", d + 4),          # mov [d + 4], eax
        b"\xb9" + struct.pack("<I", 0x2000 + 13 * k),  # mov ecx, k-constant
        b"\x41",                                     # inc ecx
        b"\x68" + struct.pack("<I", d + 8),          # push offset d + 8
        b"\xe8" + struct.pack("<i", call_rel),       # call next
        b"\x83\xc4\x04",                             # add esp, 4
        b"\x5d",                                     # pop ebp
        b"\xc3",                                     # ret
    ])


FUNC_LEN = len(func_body(0, 0, 0))
CALL_AT = FUNC_LEN - 1 - 1 - 3 - 5   # the call's offset in a body


def inserted_block():
    """New code, 0x1000 bytes: a function of mov eax, imm."""
    b = b"\x55\x8b\xec"
    j = 0
    while len(b) < 0x1000 - 16:
        b += b"\xb8" + struct.pack("<I", 0x5000 + j)
        j += 1
    b += b"\x5d\xc3"
    return b + b"\xcc" * (0x1000 - len(b))


def build(insert, drop):
    """(xbe bytes, {function: va}, data va)."""
    order = [i for i in range(N_FUNCS) if i != drop]
    starts, off = {}, 0
    for i in order:
        starts[i] = off
        off += FUNC_LEN + 3                          # int3 padding
        if insert and i == 2:
            off += 0x1000
    text_len = off
    data_va = align(TEXT_VA + text_len, 0x1000)
    text = bytearray(b"\xcc" * text_len)
    for n, i in enumerate(order):
        nxt = order[(n + 1) % len(order)]
        rel = (TEXT_VA + starts[nxt]) - (TEXT_VA + starts[i] + CALL_AT + 5)
        text[starts[i]:starts[i] + FUNC_LEN] = func_body(i, data_va, rel)
        if insert and i == 2:
            at = starts[i] + FUNC_LEN + 3
            text[at:at + 0x1000] = inserted_block()
    data = bytes(range(256)) * 1 + b"\x00" * 0x100   # ends in zeros: the thunk table
    thunk_va = data_va + len(data) - 4

    raw_text = 0x1000
    raw_data = raw_text + align(text_len, 0x1000)
    image_size = data_va + len(data) - BASE
    img = bytearray(raw_data + len(data))
    struct.pack_into("<4s", img, 0, b"XBEH")
    struct.pack_into("<IIIII", img, 0x104, BASE, 0x1000, image_size, 0x178, 0)
    struct.pack_into("<III", img, 0x118, BASE + 0x400, 2, BASE + 0x200)
    struct.pack_into("<I", img, 0x128, TEXT_VA ^ ENTRY_RETAIL_XOR)
    struct.pack_into("<I", img, 0x158, thunk_va ^ THUNK_RETAIL_XOR)
    names = {".text": 0x300, ".data": 0x310}
    for k, (name, va, size, raw, flags) in enumerate((
            (".text", TEXT_VA, text_len, raw_text, 0x4 | 0x2),
            (".data", data_va, len(data), raw_data, 0x1 | 0x2))):
        struct.pack_into("<9I", img, 0x200 + 56 * k, flags, va, size, raw, size,
                         BASE + names[name], 0, 0, 0)
        img[names[name]:names[name] + len(name)] = name.encode()
    img[raw_text:raw_text + text_len] = text
    img[raw_data:raw_data + len(data)] = data
    return bytes(img), {i: TEXT_VA + s for i, s in starts.items()}, data_va


@pytest.fixture(scope="module")
def pair(tmp_path_factory):
    d = tmp_path_factory.mktemp("xbe")
    a, fa, da = build(insert=False, drop=None)
    b, fb, db = build(insert=True, drop=5)
    (d / "a.xbe").write_bytes(a)
    (d / "b.xbe").write_bytes(b)
    porter = xbe_port.Porter(xbe_port.Image(d / "a.xbe"), xbe_port.Image(d / "b.xbe"))
    return d, porter, fa, fb, da, db


def test_layout_moved(pair):
    _, _, fa, fb, da, db = pair
    assert fb[0] == fa[0] and fb[2] == fa[2]
    assert fb[3] != fa[3]
    assert db == da + 0x1000


def test_code_ports(pair):
    _, porter, fa, fb, _, _ = pair
    for i in (0, 1, 2, 3, 4, 6):
        to, how = porter.port(fa[i])
        assert to == fb[i], (i, how)
    # Inside a function too: its fourth instruction (add eax, k).
    to, _ = porter.port(fa[4] + 1 + 2 + 5)
    assert to == fb[4] + 1 + 2 + 5


def test_dropped_function_not_found(pair):
    _, porter, fa, _, _, _ = pair
    to, how = porter.port(fa[5])
    assert to is None and how == "no match"


def test_identical_functions_ambiguous(pair):
    _, porter, fa, fb, _, _ = pair
    to, how = porter.port(fa[12])
    assert to is None and "places match" in how
    for i in (7, 18):
        to, how = porter.port(fa[i])
        assert to == fb[i], (i, how)


def test_data_ports(pair):
    _, porter, _, _, da, db = pair
    for i in (0, 3, 6):
        for k in (0, 4, 8):
            to, how = porter.port(da + 0x10 * i + k)
            assert to == db + 0x10 * i + k, (i, k, how)
    # Named only by the copies; the two that port carry it.
    to, how = porter.port(da + 0x10 * 7)
    assert to == db + 0x10 * 7, how
    # Not named by any instruction, but 0xC past one that is (a field).
    to, how = porter.port(da + 0x10 * 1 + 0xC)
    assert to == db + 0x10 * 1 + 0xC, how
    # Named by nothing, near or far: not guessed.
    to, how = porter.port(da + 0x1C0)
    assert to is None and how == "no instruction names it", how


def test_toml(pair):
    _, porter, fa, fb, da, db = pair
    text = ("# a game's addresses, 0x%08X in a comment stays\n"
            "[functions]\n"
            "main = 0x%08X\n"
            "late = 0x%08x   # lower case kept\n"
            "gone = 0x%08X\n"
            "[data]\n"
            "table = 0x%08X\n"
            "count = 0x10\n"
            "pair = [0x%08X, 0x%08X]\n"
            'name = "0x%08X is in a string"\n'
            % (fa[3], fa[0], fa[4], fa[5], da + 0x30, fa[3], da, fa[6]))
    out, misses = xbe_port.port_toml(porter, text)
    lines = out.splitlines()
    assert lines[0] == "# a game's addresses, 0x%08X in a comment stays" % fa[3]
    assert lines[2] == "main = 0x%08X" % fb[0]
    assert lines[3] == "late = 0x%08x   # lower case kept" % fb[4]
    assert lines[4].startswith("gone = 0x%08X  # NOT PORTED: 0x%08X: no match" % (fa[5], fa[5]))
    assert lines[6] == "table = 0x%08X" % (db + 0x30)
    assert lines[7] == "count = 0x10"
    assert lines[8] == "pair = [0x%08X, 0x%08X]" % (fb[3], db)
    assert len(misses) == 1


def test_json_and_cli(pair, capsys):
    d, _, fa, fb, da, db = pair
    src = [{"start": "0x%08X" % fa[6], "note": "sub_%08X stays" % fa[6]},
           {"va": "0x%08X" % (da + 0x34)}, {"start": "0x%08X" % fa[5]}]
    (d / "in.json").write_text(json.dumps(src, indent=1))
    rc = xbe_port.main([str(d / "a.xbe"), str(d / "b.xbe"),
                        "--json", str(d / "in.json"), str(d / "out.json"),
                        "0x%08X" % fa[3]])
    assert rc == 0
    got = json.loads((d / "out.json").read_text())
    assert got[0] == {"start": "0x%08X" % fb[6], "note": "sub_%08X stays" % fa[6]}
    assert got[1] == {"va": "0x%08X" % (db + 0x34)}
    assert got[2] == {"start": "0x%08X" % fa[5]}
    out = capsys.readouterr()
    assert "1 values not ported" in out.out
    assert "%#010x %10s" % (fa[3], "%#010x" % fb[3]) in out.out
