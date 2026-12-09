"""tools/xdk/crt.py: CRT names in the tables, the library they are reported
under, and the per-build coverage report. Synthetic XBEs and tables only."""
import json
import os

from tools.xdk import crt
from tools.xdk import sign as S
from tools.xdk import tables as T
from tools.xdk import testxbe
from tools.xdk.image import Image
from tools.xdk.match import match_image
from tools.xdk.test_xdk import callee, constants, pad16

TEXT_A = 0x00011000
TEXT_B = 0x00031000


def text_image(base, libs):
    code = pad16(b"\x90" * 15 + b"\xC3") + pad16(callee(0x50000)) + pad16(constants())
    img = Image.from_bytes(testxbe.build([(".text", base, code), (".rdata", 0x50000, b"\0" * 32)], list(libs)))
    return img, {"strlen": base + 16, "XapiThing": base + 16 + len(pad16(callee(0)))}


def write_xdk(tmp, builds, names=("strlen", "memset")):
    d = str(tmp)
    with open(os.path.join(d, "crt_names.toml"), "w") as f:
        f.write("names = [%s]\n" % ", ".join('"%s"' % n for n in names))
    src = ""
    for b, verified in builds:
        img, at = text_image(TEXT_A, (("XAPILIB", b, 0),))
        sf, _ = S.sign([S.Title(img, at, {}, {})])
        os.makedirs(os.path.join(d, str(b)), exist_ok=True)
        with open(os.path.join(d, str(b), "signatures.toml"), "w") as f:
            f.write(T.sig_file_text(sf))
        src += '[[table]]\nbuild = %d\nfile = "%d/signatures.toml"\nverified = %s\n\n' % (
            b, b, "true" if verified else "false")
    with open(os.path.join(d, "SOURCES.toml"), "w") as f:
        f.write(src)
    return d


def test_names_and_library():
    names = crt.crt_names()
    assert {"strlen", "memset", "chkstk", "crt_pow", "_CIacos", "SEH_prolog", "ZeroTail"} <= names
    assert not {"socket", "recv", "lstrcpynA", "mainXapiStartup", "XapiInitProcess", "CreateFileA"} & names
    assert crt.crt_lib(["XAPILIB", "LIBCMT", "D3D8"]) == "LIBCMT"
    assert crt.crt_lib(["XAPILIB", "LIBC"]) == "LIBC"
    assert crt.crt_lib(["XAPILIB"]) == "LIBC"


def test_matcher_reports_crt_under_the_c_runtime(tmp_path):
    d = write_xdk(tmp_path, [(5849, True)])
    img, at = text_image(TEXT_B, (("XAPILIB", 5849, 0), ("LIBCMT", 5849, 0)))
    res = match_image(img, None, d)
    by_name = {m.name: m for m in res.matches.values()}
    assert by_name["strlen"].va == at["strlen"] and by_name["strlen"].lib == "LIBCMT"
    assert by_name["XapiThing"].lib == "XAPILIB"


def test_func_id_seeds_them_as_crt(tmp_path):
    from tools.func_id import xdk_seeds
    d = write_xdk(tmp_path, [(5849, True)])
    img, at = text_image(TEXT_B, (("XAPILIB", 5849, 0), ("LIBCMT", 5849, 0)))
    seeds = xdk_seeds.from_result(match_image(img, None, d))
    assert seeds[at["strlen"]]["category"] == "crt" and seeds[at["XapiThing"]]["category"] == "xdk"


def test_coverage_per_build(tmp_path, capsys):
    d = write_xdk(tmp_path, [(4134, False), (5849, True)], names=("strlen", "XapiThing2"))
    # a CRT name only the 4134 table signs
    sf = T.load_sigs(os.path.join(d, "4134", "signatures.toml"))
    sf.symbols["XapiThing2"] = sf.symbols["XapiThing"]
    sf.names.add("XapiThing2")
    with open(os.path.join(d, "4134", "signatures.toml"), "w") as f:
        f.write(T.sig_file_text(sf))
    c = crt.coverage(d)
    assert c["signed_anywhere"] == ["XapiThing2", "strlen"]
    assert c["builds"][4134] == {"signed": ["XapiThing2", "strlen"], "verified_signed": [], "missing": []}
    assert c["builds"][5849] == {"signed": ["strlen"], "verified_signed": ["strlen"], "missing": ["XapiThing2"]}
    out = tmp_path / "c.json"
    assert crt.main(["--xdk", d, "--json", str(out)]) == 0
    text = capsys.readouterr().out
    assert "not checked on its build" in text and json.loads(out.read_text())["names"] == 2


def test_the_shipped_tables_report():
    c = crt.coverage()
    # every build's table signs some CRT (the x87 maths at least)
    assert all(e["signed"] for e in c["builds"].values())
    assert "crt_pow" in c["builds"][5849]["verified_signed"]
