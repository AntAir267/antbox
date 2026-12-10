"""tools/xdk/host_overrides.py and tools/recomp --host-overrides: library
functions replaced by name with host code (xdk/host_overrides.toml), the
operands read from the function's own bytes, and the line the translator
emits. Fixtures are synthetic: no game or library bytes."""
from tools.recomp import config
from tools.recomp.translator import FunctionTranslator
from tools.xdk import host_overrides as H

TABLE = [{"name": "SwitchToFiber", "handler": "xapi_fiber_switch",
          "operands": [[0x00, "8B15"], [0x1F, "8B8A"]]},
         {"name": "DeleteFiber", "handler": "xapi_fiber_delete"},
         {"name": "OnlyOn5849", "handler": "h", "builds": [5849]}]

SWITCH = 0x00030000


def _image(code_at):
    """read(va, n) over {va: bytes}."""
    def read(va, n):
        for base, b in code_at.items():
            if base <= va and va + n <= base + len(b):
                return b[va - base:va - base + n]
        return None
    return read


def _switch_bytes(tls_index=0x0002A1B4, cur_off=0x0000000C):
    body = bytearray(0x40)
    body[0:2] = bytes.fromhex("8B15")
    body[2:6] = tls_index.to_bytes(4, "little")
    body[0x1F:0x21] = bytes.fromhex("8B8A")
    body[0x21:0x25] = cur_off.to_bytes(4, "little")
    return bytes(body)


def test_plan_reads_operands_from_the_function():
    fns = {SWITCH: ("SwitchToFiber", 0.97), 0x00030100: ("DeleteFiber", 0.85)}
    out, notes = H.plan(fns, TABLE, _image({SWITCH: _switch_bytes()}), build=5849)
    assert sorted(out) == [SWITCH, 0x00030100]
    o = out[SWITCH]
    assert o.args == [0x0002A1B4, 0x0000000C]
    assert o.c_line() == ("    if (xapi_fiber_switch(0x0002A1B4u, 0x0000000Cu)) return;"
                          " /* host override: SwitchToFiber */")
    assert o.c_decl() == "int xapi_fiber_switch(uint32_t, uint32_t);"
    assert out[0x00030100].c_decl() == "int xapi_fiber_delete(void);"
    assert any("OnlyOn5849: not found" in n for n in notes)


def test_plan_refuses_other_code_weak_or_ambiguous_names():
    other = bytearray(_switch_bytes())
    other[0x1F] = 0x8B
    other[0x20] = 0x8B                       # mov ecx, [ebx + disp32]: not XAPI's
    out, notes = H.plan({SWITCH: ("SwitchToFiber", 0.97)}, TABLE[:1],
                        _image({SWITCH: bytes(other)}))
    assert out == {} and "+0x1F is 8B8B, not 8B8A" in notes[0]
    out, _ = H.plan({SWITCH: ("SwitchToFiber", 0.6)}, TABLE[:1],
                    _image({SWITCH: _switch_bytes()}))
    assert out == {}
    out, notes = H.plan({SWITCH: ("SwitchToFiber", 0.9), SWITCH + 0x100: ("SwitchToFiber", 0.9)},
                        TABLE[:1], _image({SWITCH: _switch_bytes()}))
    assert out == {} and "found 2 times" in notes[0]
    out, notes = H.plan({SWITCH: ("SwitchToFiber", 0.9)}, TABLE[:1], _image({}))
    assert out == {} and "cannot read" in notes[0]


def test_builds_limit_an_entry():
    fns = {0x1000: ("OnlyOn5849", 0.9)}
    assert list(H.plan(fns, TABLE[2:], _image({}), build=5849)[0]) == [0x1000]
    out, notes = H.plan(fns, TABLE[2:], _image({}), build=4361)
    assert out == {} and "not checked on XDK 4361" in notes[0]


def test_plan_refuses_a_non_standard_convention():
    # an LTCG title's copy takes its argument in a register: the handler, which
    # reads a stdcall frame at g_esp, would read garbage (tools/xdk/ltcg.py)
    fns = {0x1000: ("DeleteFiber", 0.9)}
    ltcg = {0x1000: {"name": "DeleteFiber", "oovpa": "DeleteFiber_0__LTCG_eax1"}}
    out, notes = H.plan(fns, TABLE[1:2], _image({}), conventions=ltcg)
    assert out == {} and "LTCG convention (DeleteFiber_0__LTCG_eax1: eax=arg1, pops 0)" in notes[0]
    moved = {0x1000: {"name": "DeleteFiber", "measured": {"regs": ["esi"], "pops": [0],
                                                           "ref_regs": [], "ref_pops": [4]}}}
    out, notes = H.plan(fns, TABLE[1:2], _image({}), conventions=moved)
    assert out == {} and "reads esi, pops 0; reference reads none, pops 4" in notes[0]
    # an entry written for register arguments says so
    out, _ = H.plan(fns, [dict(TABLE[1], any_convention=True)], _image({}), conventions=ltcg)
    assert list(out) == [0x1000]
    # another address's convention changes nothing
    out, _ = H.plan(fns, TABLE[1:2], _image({}), conventions={0x2000: ltcg[0x1000]})
    assert list(out) == [0x1000]


def test_shipped_table_reads():
    t = {e["name"]: e for e in H.load_table()}
    assert t["SwitchToFiber"]["handler"] == "xapi_fiber_switch"
    assert t["SwitchToFiber"]["operands"] == [[0x00, "8B15"], [0x1F, "8B8A"]]
    assert t["DeleteFiber"]["handler"] == "xapi_fiber_delete"


def _translate(override, reg_locals=False):
    base = 0x00010000
    image = b"\xC2\x04\x00"                  # ret 4
    config._install([config.Section(".text", base, len(image), 0, len(image), True)],
                    entry_point=base, kernel_thunk_addr=base, origin="host-overrides-test")
    db = {base: {"start": "0x%08X" % base, "end": base + 3, "_addr": base, "size": 3}}
    t = FunctionTranslator(image, db)
    t.reg_locals = reg_locals
    if override:
        t.host_overrides = {base: H.Override(base, "SwitchToFiber", "xapi_fiber_switch",
                                             [0x2A1B4, 0xC])}
    return t.translate_function(base, db[base])


def test_translator_emits_the_override_first():
    assert "xapi_fiber_switch" not in _translate(False)
    for reg_locals in (False, True):
        lines = _translate(True, reg_locals).splitlines()
        head = next(k for k, l in enumerate(lines) if l.startswith("void sub_"))
        assert lines[head - 1] == "int xapi_fiber_switch(uint32_t, uint32_t);"
        i = next(k for k, l in enumerate(lines)
                 if "if (xapi_fiber_switch(0x0002A1B4u, 0x0000000Cu))" in l)
        assert head < i
        assert all("loc_" not in l for l in lines[head:i])   # before the body
        # Nothing is written back over what the handler left in the globals.
        assert "g_esp = esp" not in lines[i], lines[i]
