"""tools/xdk/api_fast.py and tools/recomp --api-fast: which functions get a
native handler hook, and the hook the translator emits."""
import os

from tools.recomp import config
from tools.recomp.translator import FunctionTranslator
from tools.xdk import api_fast as A

TABLE = [{"name": "D3DDevice_SetVertexShaderConstant", "builds": [4361],
          "handler": "xbox_api_SetVertexShaderConstant_4361", "data": ["D3D_pDevice"]},
         {"name": "D3DDevice_SetTexture", "builds": [5849], "handler": "h_tex", "data": []}]


def test_plan_takes_only_checked_found_functions():
    fns = {0x000E8A40: ("D3DDevice_SetVertexShaderConstant", 0.85),
           0x000EADC0: ("D3DDevice_SetTexture", 0.97)}
    hooks, notes = A.plan(4361, fns, {"D3D_pDevice": 0x000F9500}, TABLE)
    assert list(hooks) == [0x000E8A40]
    h = hooks[0x000E8A40]
    assert h.args == [0x000F9500]
    assert h.c_line() == ("    if (g_recomp_api_fast && xbox_api_SetVertexShaderConstant_4361"
                          "(0x000F9500u)) return; /* api-fast: D3DDevice_SetVertexShaderConstant */")
    assert "int xbox_api_SetVertexShaderConstant_4361(uint32_t);" in h.c_decl()
    assert any("SetTexture: not checked on XDK 4361" in n for n in notes)


def test_plan_refuses_weak_ambiguous_or_missing_data():
    weak = {0x1000: ("D3DDevice_SetVertexShaderConstant", 0.6)}
    assert A.plan(4361, weak, {"D3D_pDevice": 1}, TABLE[:1])[0] == {}
    twice = {0x1000: ("D3DDevice_SetVertexShaderConstant", 0.9),
             0x2000: ("D3DDevice_SetVertexShaderConstant", 0.9)}
    assert A.plan(4361, twice, {"D3D_pDevice": 1}, TABLE[:1])[0] == {}
    one = {0x1000: ("D3DDevice_SetVertexShaderConstant", 0.9)}
    hooks, notes = A.plan(4361, one, {}, TABLE[:1])
    assert hooks == {} and "data not found: D3D_pDevice" in notes[0]


def test_plan_passes_self():
    t = [{"name": "D3DDevice_SetTexture", "builds": [4361], "handler": "xbox_api_t", "data": ["self"]}]
    hooks, notes = A.plan(4361, {0x000EADC0: ("D3DDevice_SetTexture", 0.85)}, {}, t)
    assert hooks[0x000EADC0].args == [0x000EADC0] and notes == []
    assert "xbox_api_t(0x000EADC0u)" in hooks[0x000EADC0].c_line()


def test_plan_refuses_a_moved_convention():
    one = {0x1000: ("D3DDevice_SetVertexShaderConstant", 0.9)}
    cv = {0x1000: {"name": "D3DDevice_SetVertexShaderConstant",
                   "oovpa": "D3DDevice_SetVertexShaderConstant_8__LTCG_eax1"}}
    hooks, notes = A.plan(4361, one, {"D3D_pDevice": 1}, TABLE[:1], cv)
    assert hooks == {} and "LTCG convention" in notes[0]
    assert list(A.plan(4361, one, {"D3D_pDevice": 1}, TABLE[:1], {})[0]) == [0x1000]


def test_shipped_table_reads():
    t = A.load_table()
    assert any(e["name"] == "D3DDevice_SetVertexShaderConstant" and 4361 in e["builds"] for e in t)
    for e in t:
        assert e["handler"].startswith("xbox_api_")


def test_translator_emits_the_hook_first():
    base = 0x00010000
    image = b"\xC2\x0C\x00"                      # ret 12
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="api-fast-test")
    db = {base: {"start": "0x%08X" % base, "end": base + 3, "_addr": base, "size": 3}}
    t = FunctionTranslator(image, db)
    plain = t.translate_function(base, db[base])
    assert "g_recomp_api_fast" not in plain
    t.api_fast = {base: A.Hook(base, "D3DDevice_X", "xbox_api_X", [0x1234])}
    hooked = t.translate_function(base, db[base])
    lines = hooked.splitlines()
    i = next(k for k, l in enumerate(lines) if "if (g_recomp_api_fast && xbox_api_X(0x00001234u)) return;" in l)
    j = next(k for k, l in enumerate(lines) if l.startswith("void sub_"))
    assert lines[j - 1].startswith("extern volatile int g_recomp_api_fast; int xbox_api_X(uint32_t);")
    assert j < i
    # before any instruction of the body
    assert all("loc_" not in l for l in lines[j:i])
