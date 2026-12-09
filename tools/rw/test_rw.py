"""
Self-checks for tools/rw: the version check, debug-name placement, and the
catalogue's sign -> confirm -> scan round trip and confidence policy, on small
synthetic XBEs (tools/xdk/testxbe.py).

What the version check found on real titles (python -m tools.rw version, run
2026-12-09; the titles are not in the repo):
    3.2.0.0 release  push x36, cmp [ebp+d8] x35   (no $Id tags)
    3.4.0.5 release  push x2, cmp eax x21, cmp r32 x1; 0x31000 compared only; $Id RW34
    3.5.0.0 debug    push x43, cmp [ebp+d8] x36; 0x31000 pushed once; 1,206 debug names
    3.6.0.3 release  push x2, cmp eax x2, cmp r32 x1; 0x34000 compared only; $Id RW36
    3.7.0.2 release  push x2, cmp eax x2, cmp r32 x1; 0x35000 compared only (no $Id tags)
Six non-RW titles (XDK 4134-5849) gave no RW at all.
"""

import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.rw import catalogue as C  # noqa: E402
from tools.rw import debugnames as D  # noqa: E402
from tools.rw import version as V  # noqa: E402
from tools.xdk import sign as S  # noqa: E402
from tools.xdk import tables as T  # noqa: E402
from tools.xdk import testxbe  # noqa: E402
from tools.xdk.image import Image  # noqa: E402
from tools.xdk.test_xdk import layout, pad16  # noqa: E402

TEXT_A = 0x00011000
TEXT_B = 0x00031000
RDATA = 0x00060000


def imm(v):
    return struct.pack("<I", v)


# -- version -------------------------------------------------------------------

def test_version_text_and_value():
    assert V.version_text(0x37002) == "3.7.0.2"
    assert V.version_value("3.4.0.5") == 0x34005
    assert V.version_value(V.version_text(0x36003)) == 0x36003


def test_version_is_the_pushed_one_not_the_compared_base():
    code = (b"\x68" + imm(0x37002)) * 2 + b"\x3D" + imm(0x37002) + b"\x81\xF9" + imm(0x37002)
    code += (b"\x3D" + imm(0x35000)) * 2 + b"\x81\xFA" + imm(0x35000)
    r = V.detect(code, [code])
    assert r["version"] == "3.7.0.2" and r["status"] == "verified"
    assert r["forms"] == {"push": 2, "cmp eax": 1, "cmp r32": 1}
    assert set(r["candidates"]) == {"0x35000", "0x37002"}
    assert r["debug"] is False


def test_version_needs_two_forms_and_agrees_with_id_tags():
    one_form = (b"\x68" + imm(0x36003)) * 5
    assert V.detect(one_form, [one_form]) is None
    code = (b"\x68" + imm(0x36003)) * 2 + b"\x3D" + imm(0x36003)
    tag = b"@@(#)$Id: //RenderWare/RW36Active/rwsdk/src/babinary.c#1 $\0"
    r = V.detect(code + tag, [code])
    assert r["id_agrees"] is True and r["status"] == "verified"
    bad = tag.replace(b"RW36", b"RW37")
    assert V.detect(code + bad, [code])["status"] == "ambiguous"
    r = V.detect(tag, [b""])
    assert r["version"] is None and r["status"] == "tag only"


def test_two_pushed_versions_are_ambiguous():
    code = b"".join((b"\x68" + imm(v)) * 2 + b"\x3D" + imm(v) for v in (0x35000, 0x37002))
    assert V.detect(code, [code])["status"] == "ambiguous"


def test_debug_library_by_name_count():
    names = b"".join(b"\0RwThing%04dCreate\0" % i for i in range(V.MIN_DEBUG_NAMES + 1))
    code = (b"\x68" + imm(0x35000)) * 2 + b"\x81\x7D\xF8" + imm(0x35000)
    r = V.detect(code + names, [code])
    assert r["debug"] is True and r["forms"]["cmp [ebp+d8]"] == 1


# -- debug names ---------------------------------------------------------------

def _debug_image():
    strings = b"\0RwFrameCreate\0_rwStreamOpen\0RpOnce\0RwShared\0"
    va = {n: RDATA + strings.index(b"\0" + n + b"\0") + 1
          for n in (b"RwFrameCreate", b"_rwStreamOpen", b"RpOnce", b"RwShared")}

    def fn(*pushes, body=b"\x90" * 4):
        b = b"\x55\x8B\xEC" + body
        for p in pushes:
            b += b"\x68" + imm(va[p]) + b"\x83\xC4\x04"
        return pad16(b + b"\x5D\xC3")

    funcs = [fn(b"RwFrameCreate", b"RwFrameCreate"),
             fn(b"_rwStreamOpen", b"RwShared", b"_rwStreamOpen", b"RwShared"),
             fn(b"RpOnce"),
             fn(b"RwShared", b"RwShared")]
    code = b"".join(funcs)
    starts = [TEXT_A + sum(len(f) for f in funcs[:i]) for i in range(len(funcs))]
    img = Image.from_bytes(testxbe.build([(".text", TEXT_A, code), (".rdata", RDATA, strings)]))
    return img, starts


def test_debug_names_follow_the_rules():
    img, starts = _debug_image()
    placed, why = D.place(img)
    # RwFrameCreate: two pushes in one function; _rwStreamOpen likewise (the
    # function also pushes RwShared, which is pushed from two functions too)
    assert placed == {starts[0]: "RwFrameCreate", starts[1]: "_rwStreamOpen"}
    assert why["pushed fewer than 2 times"] == 1          # RpOnce
    assert why["pushed from several functions"] == 1      # RwShared


def test_debug_names_entry_distance():
    img, starts = _debug_image()
    placed, why = D.place(img, max_entry=2)
    assert placed == {}


# -- catalogue -----------------------------------------------------------------

def _rw_image(base, order):
    code, at = layout(base, order, RDATA)
    v = 0x36003
    ver = pad16((b"\x68" + imm(v)) * 2 + b"\x3D" + imm(v) + b"\xC3")
    img = Image.from_bytes(testxbe.build([(".text", base, code + ver), (".rdata", RDATA, b"\0" * 32)]))
    return img, at


def _catalogue(tmp, tables, confirmed=None):
    """tables: [(dir, version, library)], each signed from the same title."""
    img, at = _rw_image(TEXT_A, ["junk", "callee", "caller", "consts"])
    img.sweep()
    names = {"RwCallee": at["callee"][0], "RwCaller": at["caller"][0], "_rwConsts": at["consts"][0]}
    sf, _ = S.sign([S.Title(img, names, {}, {})])
    cat = "# test\n"
    for d, ver, lib in tables:
        os.makedirs(os.path.join(tmp, d), exist_ok=True)
        with open(os.path.join(tmp, d, "signatures.toml"), "w") as f:
            f.write(T.sig_file_text(sf))
        cat += '[[table]]\nfile = "%s/signatures.toml"\nversion = "%s"\nlibrary = "%s"\n' % (d, ver, lib)
        if confirmed and d in confirmed:
            with open(os.path.join(tmp, d, "confirmed.toml"), "w") as f:
                f.write(C.confirmed_text(confirmed[d], ["test"]))
    with open(os.path.join(tmp, C.CATALOGUE), "w") as f:
        f.write(cat)


def test_score_policy():
    same = C.Table("a", "3.6.0.3", "release", confirmed={"RwX": ["3.7.0.2"]})
    assert C.score(same, "RwX", "bytes", "3.6.0.3", "release") == C.CONF_CONFIRMED
    assert C.score(same, "RwY", "bytes", "3.6.0.3", "release") == C.CONF_SAME
    assert C.score(same, "RwY", "bytes", "3.6.0.3", "debug") == C.CONF_OTHER
    assert C.score(same, "RwX", "bytes", "3.4.0.5", "release") == C.CONF_STABLE
    assert C.score(same, "RwX", "bytes", "3.7.0.2", "release") == C.CONF_CONFIRMED
    assert C.score(same, "RwY", "bytes_nth", "3.6.0.3", "release") == C.CONF_SAME - C.NTH_PENALTY
    assert C.score(same, "RwX", "constants", "3.6.0.3", "release") == C.CONF_CONSTANTS
    from tools.xdk.match import conf_label
    assert conf_label(C.CONF_CONFIRMED) == "high" and conf_label(C.CONF_SAME) == "medium"
    assert conf_label(C.CONF_OTHER) == "low"


def test_scan_moved_code_with_confidence_by_version():
    with tempfile.TemporaryDirectory() as tmp:
        _catalogue(tmp, [("3.6.0.3", "3.6.0.3", "release")],
                   confirmed={"3.6.0.3": {"RwCaller": ["3.6.0.3"]}})
        img, at = _rw_image(TEXT_B, ["caller", "junk", "callee", "consts"])
        out = C.scan(img, rw_dir=tmp)
        assert out["renderware"]["version"] == "3.6.0.3"
        f = {v["name"]: (int(k, 16), v["confidence"]) for k, v in out["functions"].items()}
        assert f["RwCaller"] == (at["caller"][0], "high")
        assert f["RwCallee"] == (at["callee"][0], "medium")
        assert all(v["lib"] == "RenderWare" and v["build"] == "3.6.0.3" for v in out["functions"].values())


def test_other_version_table_is_low_and_debug_kind_counts():
    with tempfile.TemporaryDirectory() as tmp:
        _catalogue(tmp, [("3.5.0.0-debug", "3.5.0.0", "debug")])
        img, at = _rw_image(TEXT_B, ["callee", "caller"])
        out = C.scan(img, rw_dir=tmp)
        assert {v["confidence"] for v in out["functions"].values()} == {"low"}


def test_tables_that_disagree_name_neither():
    with tempfile.TemporaryDirectory() as tmp:
        _catalogue(tmp, [("a", "3.6.0.3", "release"), ("b", "3.7.0.2", "release")])
        img, at = _rw_image(TEXT_B, ["callee", "caller"])
        out = C.scan(img, rw_dir=tmp)
        # both tables find the same places: kept once, from the title's own version
        srcs = {v["source"] for v in out["functions"].values()}
        assert srcs == {"a/signatures.toml"} and out["by_table"]["b/signatures.toml"] == 0


def test_found_once_and_confirmed_text_round_trip():
    with tempfile.TemporaryDirectory() as tmp:
        _catalogue(tmp, [("a", "3.6.0.3", "release")])
        img, at = _rw_image(TEXT_B, ["callee", "caller", "consts"])
        img.sweep()
        found = C.found_once(img, "a/signatures.toml", tmp)
        assert found == {"RwCallee": at["callee"][0], "RwCaller": at["caller"][0],
                         "_rwConsts": at["consts"][0]}
        with open(os.path.join(tmp, "a", "confirmed.toml"), "w") as f:
            f.write(C.confirmed_text({k: ["3.6.0.3"] for k in found}, ["x"]))
        _v, tables = C.load(tmp)
        assert tables[0].confirmed["RwCaller"] == ["3.6.0.3"]


def test_debug_title_names_itself_in_scan():
    img, starts = _debug_image()
    with tempfile.TemporaryDirectory() as tmp:      # no tables at all
        rw = {"version": "3.5.0.0", "debug": True}
        out = C.scan(img, rw, rw_dir=tmp)
        f = {int(k, 16): (v["name"], v["confidence"], v["method"]) for k, v in out["functions"].items()}
        assert f == {starts[0]: ("RwFrameCreate", "high", "debug_name"),
                     starts[1]: ("_rwStreamOpen", "high", "debug_name")}
        assert C.scan(img, dict(rw, debug=False), rw_dir=tmp)["functions"] == {}


def test_repo_catalogue_loads():
    versions, tables = C.load()
    assert {v.version for v in versions} >= {"3.2.0.0", "3.4.0.5", "3.5.0.0", "3.6.0.3", "3.7.0.2"}
    for v in versions:
        assert V.version_value(v.version) == v.value
    for t in tables:
        assert os.path.exists(os.path.join(C.RW_DIR, t.file))
        T.load_sigs(os.path.join(C.RW_DIR, t.file))
