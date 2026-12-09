"""The XBE report's XDK and middleware parts (ident.py) on synthetic XBEs:
no game data."""
import json
import struct

from tools.xbe_parser import ident
from tools.xbe_parser.xbe_parser import XBEParser, main
from tools.xdk import testxbe

TEXT_VA = testxbe.BASE + testxbe.HDR


def parse(tmp_path, sections=None, libraries=(("XAPILIB", 5849, 0),), xapi_index=None, name="t.xbe"):
    sections = sections or [(".text", TEXT_VA, b"\xC3" * 16)]
    data = bytearray(testxbe.build(sections, list(libraries)))
    if xapi_index is not None:
        struct.pack_into("<I", data, 0x16C, testxbe.BASE + 0xC00 + 16 * xapi_index)
    p = tmp_path / name
    p.write_bytes(bytes(data))
    return XBEParser(str(p)).parse(), str(p)


def test_xdk_from_the_header_pointer_and_mixed_builds(tmp_path):
    xbe, _ = parse(tmp_path, libraries=(("D3D8", 5933, 0), ("XAPILIB", 5849, 3), ("DSOUND", 5849, 0x8000)),
                   xapi_index=1)
    x = ident.xdk_of(xbe)
    assert (x["build"], x["source"], x["mixed"], x["qfe"]) == (5849, "header", True, 3)
    assert x["builds"] == {5849: ["XAPILIB", "DSOUND"], 5933: ["D3D8"]}
    libs = {l["name"]: l for l in x["libraries"]}
    assert libs["D3D8"]["build"] == 5933 and libs["DSOUND"]["debug"] and not libs["D3D8"]["debug"]
    assert libs["XAPILIB"]["version"] == "1.0.5849"


def test_xdk_by_name_then_most_common(tmp_path):
    xbe, _ = parse(tmp_path, libraries=(("D3D8", 4627, 0), ("XAPILIB", 4361, 0)))
    assert ident.xdk_of(xbe)["build"] == 4361 and ident.xdk_of(xbe)["source"] == "XAPILIB"
    xbe, _ = parse(tmp_path, libraries=(("D3D8", 4627, 0), ("DSOUND", 4627, 0), ("XNET", 4361, 0)),
                   name="u.xbe")
    x = ident.xdk_of(xbe)
    assert (x["build"], x["source"], x["mixed"]) == (4627, "most common", True)


def test_no_library_table(tmp_path):
    xbe, _ = parse(tmp_path, libraries=())
    assert ident.xdk_of(xbe)["build"] == 0
    assert "XDK unknown" in ident.format_report(ident.identify(xbe))[0]


def test_bink_needs_two_markers(tmp_path):
    # a BINK section alone, then with RAD's copyright and the name
    xbe, _ = parse(tmp_path, sections=[(".text", TEXT_VA, b"\xC3" * 16),
                                       ("BINK", TEXT_VA + 0x1000, b"\x90" * 16)])
    assert ident.identify(xbe)["middleware"] == []
    data = b"Copyright (C) 1994-2002 RAD Game Tools, Inc.\0Bink\0"
    xbe, _ = parse(tmp_path, sections=[(".text", TEXT_VA, data), ("BINK", TEXT_VA + 0x1000, b"\x90" * 16),
                                       ("BINKDATA", TEXT_VA + 0x2000, b"\0" * 16)], name="b.xbe")
    m = {e["name"]: e for e in ident.identify(xbe)["middleware"]}
    assert m["Bink"]["status"] == "verified"
    assert {"section": "BINK", "found": ["BINK", "BINKDATA"]} in m["Bink"]["markers"]


def test_rad_copyright_alone_is_not_bink(tmp_path):
    xbe, _ = parse(tmp_path, sections=[(".text", TEXT_VA, b"(C) RAD Game Tools, Inc.\0")])
    assert "Bink" not in [e["name"] for e in ident.identify(xbe)["middleware"]]


def test_renderware_source_id_and_versions(tmp_path):
    data = (b"$Id: //RenderWare/RW36Active/rwsdk/src/babinwor.c#1 $\0"
            b"$Id: //RenderWare/RW37Active/rwsdk/world/baworld.c#3 $\0"
            b"RwEngineOpen\0")       # an Rw prefix alone is not evidence
    xbe, _ = parse(tmp_path, sections=[(".rdata", TEXT_VA, data)])
    (rw,) = ident.identify(xbe)["middleware"]
    assert rw["name"] == "RenderWare" and rw["status"] == "verified"
    assert rw["markers"][0]["versions"] == ["RW36", "RW37"] and rw["markers"][0]["count"] == 2
    xbe, _ = parse(tmp_path, sections=[(".rdata", TEXT_VA, b"RwEngineOpen\0RpWorldCreate\0")], name="n.xbe")
    assert ident.identify(xbe)["middleware"] == []


def test_unverified_entries_are_flagged(tmp_path):
    data = b"hkBase\0hkWorld\0NiNode\0NiAVObject\0ILTClient\0ILTServer\0Miles Sound System\0" \
           b"Engine.GameEngine\0Core.Object\0"
    xbe, _ = parse(tmp_path, sections=[(".rdata", TEXT_VA, data)])
    r = ident.identify(xbe)
    found = {e["name"]: e["status"] for e in r["middleware"]}
    assert found == {"Havok": "unverified", "Gamebryo / NetImmerse": "unverified", "LithTech": "unverified",
                     "Miles Sound System": "unverified", "Unreal Engine 2": "unverified"}
    text = "\n".join(ident.format_report(r))
    assert text.count("[unverified]") == 5 and "never checked" in text


def test_one_marker_is_not_enough_where_min_is_two(tmp_path):
    xbe, _ = parse(tmp_path, sections=[(".rdata", TEXT_VA, b"hkBase\0NiNode\0LithTech\0")])
    assert ident.identify(xbe)["middleware"] == []


def test_game_dir_unreal_packages(tmp_path):
    game = tmp_path / "game"
    (game / "System").mkdir(parents=True)
    (game / "Maps").mkdir()
    (game / "System" / "Engine.u").write_bytes(struct.pack("<IHH", ident.UNREAL_MAGIC, 128, 29) + b"\0" * 8)
    (game / "Maps" / "Level1.unr").write_bytes(struct.pack("<IHH", ident.UNREAL_MAGIC, 128, 29))
    (game / "readme.txt").write_bytes(b"not a package")
    (game / "tiny").write_bytes(b"\xC1\x83")
    g = ident.scan_game_dir(str(game))
    assert g["files_read"] == 4 and not g["truncated"]
    (u,) = g["found"]
    assert u["files"] == 2 and u["status"] == "unverified" and "128/29 x2" in u["evidence"]
    assert ident.scan_game_dir(str(game), max_files=1)["truncated"]
    assert ident.scan_game_dir(str(game / "Maps"))["found"][0]["files"] == 1


def test_cli_report_and_json(tmp_path, capsys):
    data = b"(C) RAD Game Tools, Inc.\0Bink\0"
    _, p = parse(tmp_path, sections=[(".text", TEXT_VA, data), ("BINK", TEXT_VA + 0x1000, b"\x90" * 16)],
                 libraries=(("XAPILIB", 5849, 0), ("D3D8", 5849, 1)))
    game = tmp_path / "g"
    game.mkdir()
    out = tmp_path / "r.json"
    main([p, "--json", str(out), "--game-dir", str(game)])
    text = capsys.readouterr().out
    assert "--- XDK and middleware ---" in text and "XDK 5849 (from XAPILIB)" in text
    assert "middleware Bink [verified]" in text and "QFE 1" in text
    r = json.loads(out.read_text())
    assert r["xdk"]["build"] == 5849 and r["middleware"][0]["name"] == "Bink"
    assert r["game_dir"]["found"] == []


def test_table_is_valid():
    names = {e["name"]: e["status"] for e in ident.load_table()}
    assert names["RenderWare"] == names["Bink"] == "verified"
    for n in ("Havok", "Gamebryo / NetImmerse", "LithTech", "Miles Sound System"):
        assert names[n] == "unverified"


def test_renderware_version_in_the_report(tmp_path):
    v = struct.pack("<I", 0x37002)
    code = (b"\x68" + v) * 2 + b"\x3D" + v + b"\xC3"
    xbe, _ = parse(tmp_path, sections=[(".text", TEXT_VA, code)])
    r = ident.identify(xbe)
    assert r["renderware"]["version"] == "3.7.0.2" and r["renderware"]["status"] == "verified"
    assert any("RenderWare 3.7.0.2, release libraries [verified]" in l for l in ident.format_report(r))
    xbe, _ = parse(tmp_path, name="n.xbe")
    assert ident.identify(xbe)["renderware"] is None
