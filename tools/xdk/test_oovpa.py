"""
Self-checks for the OOVPA reader and matcher on a synthetic database and a
synthetic XBE: macro forms, #if branches and aliases, xref passes (a
signature that needs another's address waits a pass), derived xrefs,
revision fallback, DetectSelect, and the merge with the hk21x tables
(disagreements name neither; a linker thunk and its body agree).

Run: python3 -m pytest -q tools/xdk/test_oovpa.py   (needs capstone)
"""

import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk import oovpa_read as R  # noqa: E402
from tools.xdk import oovpa_match as OM  # noqa: E402
from tools.xdk import testxbe  # noqa: E402
from tools.xdk.image import Image  # noqa: E402
from tools.xdk.match import Match, Result  # noqa: E402

INL = """
// SPDX-License-Identifier: ODbL-1.0
OOVPA_SIG_HEADER_XREF(Bar,
                      4134,
                      XRefTwo)
OOVPA_SIG_MATCH(
    XREF_ENTRY(0x04, XREF_Foo),      // call Foo
    XREF_ENTRY(0x09, XREF_D3D_g_Stream),
    OV_MATCH(0x00, 0x55, 0x8B, 0xEC),
    OV_MATCH(0x03, 0xE8),
    { 0x08, 0xA1 },
);
OOVPA_SIG_HEADER_XREF(Bar,
                      5849,
                      XRefOne)
OOVPA_SIG_MATCH(
    XREF_ENTRY(0x04, XREF_Foo),
    OV_MATCH(0x00, 0x55, 0x8B, 0xEC, 0xE8),
);
#if 0
OOVPA_SIG_HEADER_NO_XREF(Foo, 3911)
OOVPA_SIG_MATCH(OV_MATCH(0x00, 0xCC));
#endif
/* the real one */
OOVPA_SIG_HEADER_NO_XREF(Foo,
                         3911)
OOVPA_SIG_MATCH(
    OV_MATCH(0x00, 0x33, 0xC0, 0x40, 0xC3),
);
#define Foo_4134 Foo_3911
OOVPA_NO_XREF(Second, 3911, 2)
    {
        { 0x00, 0x90 },
        { 0x01, 0xC3 },
    } OOVPA_END;
OOVPA_SIG_HEADER_NO_XREF_DETECT(Picky, 3911, DetectSecond)
OOVPA_SIG_MATCH(
    OV_MATCH(0x00, 0x90, 0xC3),
);
OOVPA_SIG_HEADER_NO_XREF(D3DDevice_Thing_8__LTCG_eax1, 1024)
OOVPA_SIG_MATCH(OV_MATCH(0x00, 0xF4));
"""

TABLE = """
// SPDX-License-Identifier: ODbL-1.0
#include "OOVPA_databases.h"
#include "D3D8/3911.inl"
#define REGISTER_OOVPAS_D3D(Symbol, ...)  REGISTER_OOVPAS_PREFIX(D3D, Symbol, __VA_ARGS__)
static OOVPATable D3D8_OOVPA_Table[] = {
    REGISTER_OOVPAS(SYM_FUN(Bar, CALL(std), STACK(/*default*/), PARAMS(PARAM1(void))),
                    SYM_SIG(4134, 5849)),
    REGISTER_OOVPAS(SYM_FUN(Foo, CALL(std), STACK(), PARAMS(PARAM1(void))),
                    SYM_SIG(3911, 4134)),
    REGISTER_OOVPAS_D3D(SYM_FUN(Second, CALL(std), STACK(), PARAMS(PARAM1(void))),
                        SYM_SIG(3911)),
    REGISTER_OOVPAS(SYM_FUN(Picky, CALL(std), STACK(), PARAMS(PARAM1(void))),
                    SYM_SIG(3911)),
    REGISTER_OOVPAS(SYM_FUN_LTCG(D3DDevice_Thing, CALL(unk), STACK(8), PARAMS(PARAM(eax, x), PARAM(psh, y))),
                    SYM_SIG(1024)),
    REGISTER_OOVPAS_M(SYM_VAR(D3D_g_pDevice), SYM_SIG(0)),
};
OOVPATableList D3D8_OOVPA = { XBSDB_ARRAY_SIZE(D3D8_OOVPA_Table), D3D8_OOVPA_Table };
"""

XREF_H = """
typedef enum _XRefDatabase {
    XREF_KT_FUNC_AvGetSavedDataAddress = 1,
    XREF_KT_FUNC_AvSendTVEncoderOption,
    XREF_KT_FUNC_AvSetDisplayMode,
    XREF_KT_COUNT,
} XRefDatabase;
"""


def make_db(tmp):
    src = os.path.join(tmp, "src", "OOVPADatabase")
    os.makedirs(os.path.join(src, "D3D8"))
    os.makedirs(os.path.join(tmp, "include", "xref"))
    with open(os.path.join(src, "D3D8", "3911.inl"), "w") as f:
        f.write(INL)
    with open(os.path.join(src, "D3D8_OOVPA.c"), "w") as f:
        f.write(TABLE)
    with open(os.path.join(tmp, "include", "xref", "list_xref.h"), "w") as f:
        f.write(XREF_H)
    return tmp


D3D = 0x00030000
STREAM = 0x00035000


def code():
    """Bar first (it needs Foo's address, so a second pass finds it), then
    Foo, then two copies of nop; ret (Picky wants the second)."""
    bar = b"\x55\x8B\xEC\xE8" + struct.pack("<i", 0x20 - 8) + b"\xA1" + struct.pack("<I", STREAM)
    bar += b"\x5D\xC3"
    b = bar.ljust(0x20, b"\xCC")
    b += b"\x33\xC0\x40\xC3".ljust(0x10, b"\xCC")   # Foo at +0x20
    b += b"\x90\xC3".ljust(0x10, b"\xCC")           # +0x30
    b += b"\x90\xC3".ljust(0x10, b"\xCC")           # +0x40
    return b


def image(build=4134, lib="D3D8"):
    secs = [(".text", 0x00011000, b"\xC3" + b"\xCC" * 15), ("D3D", D3D, code()),
            (".rdata", 0x00034000, testxbe.thunks([3, 1]))]
    return Image.from_bytes(testxbe.build(secs, [(lib, build, 0)], kernel=(".rdata", [3, 1])))


def test_reader_forms():
    with tempfile.TemporaryDirectory() as tmp:
        t = R.load(make_db(tmp))["D3D8_OOVPA"]
        by = {s.name: s for s in t.symbols}
        foo = by["Foo"]
        assert [v for v, _o in foo.revisions] == [3911, 4134]
        assert foo.revisions[1][1] is foo.revisions[0][1], "#define alias"
        assert foo.revisions[0][1].pairs == [(0, 0x33), (1, 0xC0), (2, 0x40), (3, 0xC3)], "#if 0 skipped"
        bar = by["Bar"].revisions[0][1]
        assert bar.xrefs == [(4, "XREF_Foo"), (9, "XREF_D3D_g_Stream")]
        assert (8, 0xA1) in bar.pairs
        assert by["Second"].xref == "XREF_D3D_Second"
        assert by["Second"].revisions[0][1].pairs == [(0, 0x90), (1, 0xC3)]
        assert by["Picky"].revisions[0][1].detect == 2
        assert by["D3DDevice_Thing"].full == "D3DDevice_Thing_8__LTCG_eax1"
        assert by["D3DDevice_Thing"].revisions[0][1] is not None
        assert by["D3D_g_pDevice"].scan == R.SCAN_MANUAL


def test_kernel_xrefs():
    with tempfile.TemporaryDirectory() as tmp:
        kx = R.kernel_xrefs(make_db(tmp))
        assert kx["XREF_KT_FUNC_AvSetDisplayMode"] == 3


def test_scan_passes_derive_fallback_and_detect():
    with tempfile.TemporaryDirectory() as tmp:
        db = make_db(tmp)
        sc = OM.Scanner(image(4134), db_dir=db)
        assert sc.xref["XREF_KT_FUNC_AvSetDisplayMode"] == 0x00034000
        sc.scan()
        f = {x: (va, ver) for x, (va, _s, ver, _l) in sc.found.items()}
        assert f["XREF_Foo"] == (D3D + 0x20, 4134)
        # Bar's 4134 revision needs Foo: found on the pass after Foo
        assert f["XREF_Bar"] == (D3D, 4134)
        assert sc.xref["XREF_D3D_g_Stream"] == STREAM, "derived from Bar"
        assert f["XREF_D3D_Second"][0] == D3D + 0x30
        assert f["XREF_Picky"][0] == D3D + 0x40, "DetectSecond"
        assert "XREF_D3DDevice_Thing" not in f, "0xF4 is not in the code"


def test_highest_revision_at_or_below_the_build_wins():
    with tempfile.TemporaryDirectory() as tmp:
        db = make_db(tmp)
        sc = OM.Scanner(image(5849), db_dir=db)
        sc.scan()
        assert sc.found["XREF_Bar"][2] == 5849
        sc = OM.Scanner(image(3911), db_dir=db)
        sc.scan()
        assert "XREF_Bar" not in sc.found, "every Bar revision is above 3911"


def test_match_oovpa_result_is_odbl():
    with tempfile.TemporaryDirectory() as tmp:
        res = OM.match_oovpa(image(4134), db_dir=make_db(tmp))
        names = {m.name for m in res.matches.values()}
        assert {"Foo", "Bar", "Second", "Picky"} <= names
        assert all(m.method == "oovpa" for m in res.matches.values())
        assert "ODbL" in res.tables[0]


def _res(pairs):
    r = Result(4134, ["t"])
    for va, name in pairs:
        r.matches[va] = Match(va, name, "D3D8", 4134, "bytes", 0.97, "function", 0, "t")
    return r


def test_merge_disagreements_name_neither_and_thunks_agree():
    img = image(4134)
    img.sweep()
    hk = _res([(D3D, "Bar"), (D3D + 0x30, "Hk"), (D3D + 0x40, "Moved")])
    oo = _res([(D3D, "Bar"), (D3D + 0x30, "Other"), (D3D + 0x20, "Moved"), (D3D + 0x50, "OnlyOovpa")])
    for m in oo.matches.values():
        m.method = "oovpa"
    merged, report = OM.merge(hk, oo, img)
    names = {m.name: va for va, m in merged.matches.items()}
    assert names["Bar"] == D3D
    assert "Hk" not in names and "Other" not in names
    assert "Moved" not in names
    assert names["OnlyOovpa"] == D3D + 0x50
    assert len(report) == 2
    c = OM.compare(hk, oo, img)
    assert c["agree"] == 1 and len(c["name_differs"]) == 1 and len(c["address_differs"]) == 1


def test_a_thunk_and_its_body_agree():
    # jmp rel32 at +0 to +0x10
    body = b"\xE9" + struct.pack("<i", 0x10 - 5) + b"\xCC" * 11 + b"\x33\xC0\xC3"
    secs = [(".text", 0x00011000, b"\xC3"), ("D3D", D3D, body)]
    img = Image.from_bytes(testxbe.build(secs, [("D3D8", 4134, 0)]))
    img.sweep()
    hk = _res([(D3D, "XAudioCreatePcmFormat")])
    oo = _res([(D3D + 0x10, "XAudioCreatePcmFormat")])
    merged, report = OM.merge(hk, oo, img)
    assert report == []
    assert merged.matches[D3D].name == "XAudioCreatePcmFormat"
    assert len(OM.compare(hk, oo, img)["agree_thunk"]) == 1


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")
