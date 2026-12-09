"""XDK names as func_id seeds (xdk_seeds.py), on a synthetic XBE: no game data."""
import json

import pytest

from tools.func_id import config, xdk_seeds
from tools.func_id.__main__ import main
from tools.xdk import testxbe
from tools.xdk.match import Match, Result

TEXT = testxbe.BASE + testxbe.HDR
D3D_A = TEXT + 0x00          # D3DDevice_SetRenderState (seed, D3D8)
D3D_B = TEXT + 0x10          # D3DDevice_SetTexture (seed, D3D8)
MEMCPY = TEXT + 0x20         # memcpy: a seed from LIBCMT; the CRT pattern agrees
GAME = TEXT + 0x40           # calls D3D_A and D3D_B: a game_render wrapper
LOW = TEXT + 0x60            # a constants-only match: not a seed at high
NOT_FN = TEXT + 0x70         # a seed the function list does not have

MEMCPY_BYTES = bytes([0x55, 0x8B, 0xEC, 0x57, 0x56, 0x8B, 0x75, 0x0C, 0x8B, 0x7D, 0x08, 0x8B, 0x4D, 0x10])


@pytest.fixture
def title(tmp_path, monkeypatch):
    for k in ("SECTIONS", "TEXT_VA_START", "TEXT_VA_SIZE", "TEXT_VA_END", "TEXT_RAW_ADDR",
              "RDATA_VA_START", "RDATA_VA_SIZE", "RDATA_VA_END", "RDATA_RAW_ADDR",
              "DATA_VA_START", "DATA_VA_SIZE", "DATA_VA_END", "DATA_RAW_ADDR",
              "XDK_SECTIONS", "_configured_from"):
        if hasattr(config, k):
            monkeypatch.setattr(config, k, getattr(config, k))
    text = bytearray(b"\xCC" * 0x100)
    text[0x20:0x20 + len(MEMCPY_BYTES)] = MEMCPY_BYTES
    xbe = tmp_path / "t.xbe"
    xbe.write_bytes(testxbe.build([(".text", TEXT, bytes(text)), (".rdata", TEXT + 0x1000, b"\0" * 64)]))

    def fn(va, size, calls=()):
        return {"start": "0x%08X" % va, "end": "0x%08X" % (va + size), "size": size,
                "name": "sub_%08X" % va, "section": ".text", "calls_to": ["0x%08X" % c for c in calls],
                "called_by": []}
    funcs = [fn(D3D_A, 0x10), fn(D3D_B, 0x10), fn(MEMCPY, 0x20), fn(GAME, 0x20, (D3D_A, D3D_B)),
             fn(LOW, 0x10)]
    for name, data in (("functions.json", funcs), ("strings.json", []), ("xrefs.json", [])):
        (tmp_path / name).write_text(json.dumps(data))
    return tmp_path


def matcher_json():
    def f(name, lib, method, score, kind="function"):
        return {"name": name, "lib": lib, "build": 5849, "method": method, "score": score,
                "confidence": "high" if score >= 0.92 else "low", "kind": kind, "len": 16, "source": "t"}
    return {"build": 5849, "functions": {
        "0x%08X" % D3D_A: f("D3DDevice_SetRenderState", "D3D8", "bytes", 0.97),
        "0x%08X" % D3D_B: f("D3DDevice_SetTexture", "D3D8", "xtlid", 0.95),
        "0x%08X" % MEMCPY: f("memcpy", "LIBCMT", "bytes", 0.97),
        "0x%08X" % LOW: f("D3DDevice_Swap", "D3D8", "constants", 0.6),
        "0x%08X" % NOT_FN: f("XapiInitProcess", "XAPILIB", "bytes", 0.97),
        "0x%08X" % (TEXT + 0x80): f("g_pDevice_anchor", "D3D8", "bytes", 0.97, kind="anchor"),
    }}


def run_cli(title, *extra):
    out = title / "out"
    main([str(title / "t.xbe"), "--functions", str(title / "functions.json"),
          "--strings", str(title / "strings.json"), "--xrefs", str(title / "xrefs.json"),
          "-o", str(out)] + list(extra))
    ident = {int(e["start"], 16): e for e in json.loads((out / "identified_functions.json").read_text())}
    return ident, json.loads((out / "summary.json").read_text()), out


def test_from_json_levels_and_kinds():
    s = xdk_seeds.from_json(matcher_json())
    assert set(s) == {D3D_A, D3D_B, MEMCPY, NOT_FN}            # no anchor, no constants match
    assert s[MEMCPY]["category"] == "crt" and s[D3D_A]["category"] == "xdk"
    assert s[D3D_B]["method"] == "xdk_xtlid" and s[D3D_A]["library"] == "D3D8"
    assert LOW in xdk_seeds.from_json(matcher_json(), xdk_seeds.LEVELS["low"])


def test_plain_map_is_hand_checked():
    s = xdk_seeds.from_json({"0x%08X" % D3D_A: "D3DDevice_SetRenderState"})
    assert s[D3D_A]["method"] == "xdk_known" and s[D3D_A]["confidence"] == xdk_seeds.KNOWN_CONFIDENCE
    with pytest.raises(ValueError):
        xdk_seeds.from_json([1, 2])


def test_from_result():
    r = Result(5849, [])
    r.matches[D3D_A] = Match(D3D_A, "D3DDevice_SetRenderState", "D3D8", 5849, "bytes", 0.97)
    r.matches[LOW] = Match(LOW, "D3DDevice_Swap", "D3D8", 5849, "oovpa", 0.8)
    assert set(xdk_seeds.from_result(r)) == {D3D_A}
    assert set(xdk_seeds.from_result(r, xdk_seeds.LEVELS["medium"])) == {D3D_A, LOW}


def test_seeds_go_first_and_label_their_callers(title):
    (title / "xdk.json").write_text(json.dumps(matcher_json()))
    ident, summary, out = run_cli(title, "--xdk-names", str(title / "xdk.json"))
    assert ident[D3D_A]["category"] == "xdk" and ident[D3D_A]["identified_name"] == "D3DDevice_SetRenderState"
    assert ident[D3D_A]["method"] == "xdk_bytes" and ident[D3D_A]["library"] == "D3D8"
    # the seed wins over the CRT pattern stage, which agreed on the name
    assert ident[MEMCPY]["category"] == "crt" and ident[MEMCPY]["method"] == "xdk_bytes"
    assert summary["xdk_seeds"]["crt_patterns_agree"] == 1 and not summary["xdk_seeds"]["crt_patterns_differ"]
    # propagation: a function calling seeded D3D functions is game_render
    assert ident[GAME]["category"] == "game_render" and ident[GAME]["method"] == "xdk_seed_caller"
    assert ident[LOW]["category"] == "unknown"
    assert summary["xdk_seeds"]["names"] == 4 and summary["xdk_seeds"]["seeded"] == 3
    assert summary["classification"]["xdk"] == 2
    rows = json.loads((out / "xdk_functions.json").read_text())
    assert [r["name"] for r in rows] == ["D3DDevice_SetRenderState", "D3DDevice_SetTexture", "memcpy"]


def test_without_seeds_nothing_changes(title):
    ident, summary, out = run_cli(title)
    assert ident[MEMCPY]["method"] == "crt_signature"
    assert ident[GAME]["category"] == "unknown" and "xdk_seeds" not in summary
    assert not (out / "xdk_functions.json").exists()


def test_xdk_sigs_runs_the_matcher(title, monkeypatch):
    seen = {}

    def fake(data, build=None):
        seen["build"] = build
        r = Result(5849, [])
        r.matches[D3D_A] = Match(D3D_A, "D3DDevice_SetRenderState", "D3D8", 5849, "bytes", 0.97)
        r.matches[D3D_B] = Match(D3D_B, "D3DDevice_SetTexture", "D3D8", 5849, "bytes", 0.97)
        return r
    import tools.xdk.match as m
    monkeypatch.setattr(m, "match_for_detector", fake)
    ident, summary, _ = run_cli(title, "--xdk-sigs", "--xdk-build", "5849")
    assert seen["build"] == 5849
    assert ident[GAME]["category"] == "game_render" and summary["xdk_seeds"]["seeded"] == 2


def test_a_seed_naming_another_crt_function_is_reported(title):
    (title / "x.json").write_text(json.dumps({"0x%08X" % MEMCPY: {"name": "memmove", "lib": "LIBCMT"}}))
    ident, summary, _ = run_cli(title, "--xdk-names", str(title / "x.json"))
    assert ident[MEMCPY]["identified_name"] == "memmove"
    assert summary["xdk_seeds"]["crt_patterns_differ"] == ["0x%08X: XDK memmove, CRT pattern memcpy" % MEMCPY]


def test_renderware_names_seed_as_rw_named():
    from tools.func_id import xdk_seeds as X
    seeds = X.from_json({"functions": {
        "0x00012000": {"name": "RwFrameCreate", "lib": "RenderWare", "method": "bytes", "score": 0.92},
        "0x00013000": {"name": "RwCameraCreate", "lib": "RenderWare", "method": "bytes", "score": 0.85}}})
    assert list(seeds) == [0x12000]
    assert seeds[0x12000]["category"] == "rw_named" and seeds[0x12000]["method"] == "rw_bytes"
