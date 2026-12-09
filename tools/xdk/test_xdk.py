"""
Self-checks for tools/xdk: the masked sweep, sign -> match round trips on
small synthetic XBEs, the .XTLID veto, count/nth, the constants fallback, the
table writer against hk21x's own text, and the detector's --xdk-sigs pass.

Run: python3 -m pytest -q tools/xdk/test_xdk.py   (needs capstone)
"""

import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.xdk import tables as T  # noqa: E402
from tools.xdk import testxbe  # noqa: E402
from tools.xdk.image import Image, K_MASKED, K_MUL, MASK64  # noqa: E402
from tools.xdk.match import match_image  # noqa: E402
from tools.xdk import sign as S  # noqa: E402

D3D_A = 0x00020000   # signing title's D3D section
D3D_B = 0x00040000   # target title's D3D section


def rel(at, insn_len, target):
    return struct.pack("<i", target - (at + insn_len))


def pad16(b):
    return b + b"\xCC" * ((16 - len(b) % 16) % 16)


def callee(data_addr):
    # push ebp; mov ebp, esp; mov eax, [data]; pop ebp; ret
    return b"\x55\x8B\xEC\xA1" + struct.pack("<I", data_addr) + b"\x5D\xC3"


def caller(at, target, data_addr):
    # push ebp; mov ebp, esp; call target; push data; mov eax, 0x1234; pop ebp; ret 4
    b = b"\x55\x8B\xEC\xE8" + rel(at + 3, 5, target)
    b += b"\x68" + struct.pack("<I", data_addr) + b"\xB8\x34\x12\x00\x00\x5D\xC2\x04\x00"
    return b


def constants(nop=False):
    # mov eax, 0x1234; mov ecx, 0x5678; mov edx, 0x9ABC; cmp eax, 0x777; ret
    # nop: the same constants, other bytes (a nop in the middle, so no
    # sweep start inside it hashes like the original either)
    mid = b"\x90" if nop else b""
    return (b"\xB8\x34\x12\x00\x00" + mid + b"\xB9\x78\x56\x00\x00\xBA\xBC\x9A\x00\x00"
            b"\x3D\x77\x07\x00\x00\xC3")


def dup():
    # identical lookalikes: xor eax, eax; inc eax; ret
    return b"\x33\xC0\x40\x40\x40\xC3"


def layout(base, order, data_addr):
    """Place the functions in order; returns (bytes, {name: va})."""
    at = {}
    va = base
    sizes = {"callee": len(pad16(callee(0))), "caller": len(pad16(caller(0, 0, 0))),
             "consts": len(pad16(constants())), "dup": len(pad16(dup())),
             "consts_nop": len(pad16(constants(True))), "junk": 16}
    for n in order:
        at.setdefault(n, []).append(va)
        va += sizes[n]
    code = b""
    for n in order:
        here = base + len(code)
        if n == "callee":
            code += pad16(callee(data_addr))
        elif n == "caller":
            code += pad16(caller(here, at["callee"][0], data_addr))
        elif n == "consts":
            code += pad16(constants())
        elif n == "consts_nop":
            code += pad16(constants(True))
        elif n == "dup":
            code += pad16(dup())
        else:
            code += b"\x90" * 15 + b"\xC3"
    return code, at


def make_image(code, d3d_va, data_va, xtl=None, libs=(("D3D8", 5849, 0),)):
    secs = [(".text", 0x00011000, pad16(b"\xC3")), ("D3D", d3d_va, code),
            (".rdata", data_va, b"\0" * 32)]
    if xtl is not None:
        secs.append((".XTLID", data_va + 0x1000, testxbe.xtlid(xtl)))
    return Image.from_bytes(testxbe.build(secs, list(libs)))


def signed_table(tmp, build=5849):
    code, at = layout(D3D_A, ["junk", "callee", "caller", "consts", "dup", "dup"], 0x23000)
    img = make_image(code, D3D_A, 0x23000, xtl=[(0x55, at["caller"][0])])
    names = {"Callee": at["callee"][0], "Caller": at["caller"][0],
             "Consts": at["consts"][0], "Dup": at["dup"][1]}
    t = S.Title(img, names, {}, {})
    sf, _ = S.sign([t])
    d = os.path.join(tmp, str(build))
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "signatures.toml"), "w") as f:
        f.write(T.sig_file_text(sf))
    return sf


def test_sweep_masks_addresses_and_rel32():
    code = caller(D3D_B, D3D_B + 0x20, 0x23000) + b"\xCC" * 11 + callee(0x23000)
    img = make_image(code, D3D_B, 0x23000)
    img.sweep()
    c = img.code_at(D3D_B)
    m = list(c.m[:len(caller(0, 0, 0))])
    assert m[4:8] == [K_MASKED] * 4, "call rel32 is masked"
    assert m[9:13] == [K_MASKED] * 4, "push of an image address is masked"
    assert m[14:18] == [0x34, 0x12, 0, 0], "a plain immediate stays"
    assert D3D_B + 0x20 in img.calls


def test_hash_is_the_rolling_hash():
    img = make_image(pad16(callee(0x23000)), D3D_B, 0x23000)
    img.sweep()
    c = img.code_at(D3D_B)
    h = 0
    for i in range(10):
        h = (h * K_MUL + c.m[i] + 1) & MASK64
    assert img.hash(D3D_B, 10) == h


def test_sign_then_match_moved_code():
    with tempfile.TemporaryDirectory() as tmp:
        signed_table(tmp)
        code, at = layout(D3D_B, ["caller", "junk", "junk", "callee", "dup", "dup", "consts"],
                          0x43000)
        img = make_image(code, D3D_B, 0x43000)
        img.sweep()
        res = match_image(img, 5849, tmp)
        got = {m.name: va for va, m in res.matches.items()}
        assert got["Callee"] == at["callee"][0]
        assert got["Caller"] == at["caller"][0]
        assert got["Consts"] == at["consts"][0]
        assert res.matches[at["caller"][0]].method == "bytes"


def test_count_nth_picks_by_link_order():
    with tempfile.TemporaryDirectory() as tmp:
        sf = signed_table(tmp)
        assert (sf.symbols["Dup"].count, sf.symbols["Dup"].nth) == (2, 1)
        code, at = layout(D3D_B, ["dup", "dup", "callee"], 0x43000)
        img = make_image(code, D3D_B, 0x43000)
        img.sweep()
        res = match_image(img, 5849, tmp)
        assert res.matches[at["dup"][1]].name == "Dup"
        assert res.matches[at["dup"][1]].method == "bytes_nth"


def test_xtlid_veto_and_fallback():
    with tempfile.TemporaryDirectory() as tmp:
        sf = signed_table(tmp)
        assert sf.symbols["Caller"].xtlid == 0x55
        code, at = layout(D3D_B, ["callee", "caller", "junk"], 0x43000)
        # .XTLID lists the byte match under another id: not Caller's body
        img = make_image(code, D3D_B, 0x43000, xtl=[(0x66, at["caller"][0])])
        img.sweep()
        res = match_image(img, 5849, tmp)
        assert all(m.name != "Caller" for m in res.matches.values())
        assert any("another export id" in r for r in res.report)
        # and where .XTLID gives Caller's own id, it is found there
        img = make_image(code, D3D_B, 0x43000, xtl=[(0x66, at["caller"][0]),
                                                    (0x55, at["junk"][0])])
        img.sweep()
        res = match_image(img, 5849, tmp)
        assert res.matches[at["junk"][0]].name == "Caller"
        assert res.matches[at["junk"][0]].method == "xtlid"


def test_constants_fallback():
    with tempfile.TemporaryDirectory() as tmp:
        sf = signed_table(tmp)
        assert sf.symbols["Consts"].k == [0x777, 0x1234, 0x5678, 0x9ABC]
        code, at = layout(D3D_B, ["callee", "consts_nop", "junk"], 0x43000)
        img = make_image(code, D3D_B, 0x43000)
        img.sweep()
        res = match_image(img, 5849, tmp)
        m = res.matches.get(at["consts_nop"][0])
        assert m is not None and m.name == "Consts" and m.method == "constants"
        assert m.confidence < 0.8


def test_two_names_one_address_names_neither():
    with tempfile.TemporaryDirectory() as tmp:
        signed_table(tmp)
        # an extra table placing Callee elsewhere: disagreement, no name
        sf = T.SigFile()
        base = T.load_sigs(os.path.join(tmp, "5849", "signatures.toml"))
        sf.names.add("Callee")
        sf.symbols["Callee"] = base.symbols["Consts"]
        with open(os.path.join(tmp, "5849", "signatures.extra.toml"), "w") as f:
            f.write(T.sig_file_text(sf))
        with open(os.path.join(tmp, "SOURCES.toml"), "w") as f:
            f.write('[[table]]\nbuild = 5849\nfile = "5849/signatures.toml"\nverified = true\n'
                    '[[table]]\nbuild = 5849\nfile = "5849/signatures.extra.toml"\nverified = true\n')
        code, at = layout(D3D_B, ["callee", "caller", "consts"], 0x43000)
        img = make_image(code, D3D_B, 0x43000)
        img.sweep()
        res = match_image(img, 5849, tmp)
        assert all(m.name != "Callee" for m in res.matches.values())
        assert any("tables disagree on Callee" in a for a in res.ambiguous)


def test_unverified_names_match_lower():
    with tempfile.TemporaryDirectory() as tmp:
        signed_table(tmp)
        with open(os.path.join(tmp, "SOURCES.toml"), "w") as f:
            f.write('[[table]]\nbuild = 5849\nfile = "5849/signatures.toml"\nverified = true\n')
        code, at = layout(D3D_B, ["callee", "caller", "consts"], 0x43000)
        img = make_image(code, D3D_B, 0x43000)
        img.sweep()
        full = match_image(img, 5849, tmp)
        conf = {m.name: m.confidence for m in full.matches.values()}
        assert conf["Callee"] >= 0.92 and conf["Caller"] >= 0.92
        with open(os.path.join(tmp, "SOURCES.toml"), "w") as f:
            f.write('[[table]]\nbuild = 5849\nfile = "5849/signatures.toml"\nverified = true\n'
                    'signed = "game"\nchecked = "lib"\nunverified = ["Callee"]\n')
        src = T.load_sources(tmp)[0]
        assert src.signed == "game" and src.checked == "lib" and src.unverified == {"Callee"}
        res = match_image(img, 5849, tmp)
        conf = {m.name: m.confidence for m in res.matches.values()}
        assert conf["Callee"] < 0.92 <= conf["Caller"]


def test_sources_fields_default():
    src = [s for s in T.load_sources() if s.file == "5849/signatures.toml"][0]
    assert src.signed in ("game", "lib")
    for s in T.load_sources():
        assert s.signed in ("game", "lib") and s.checked in ("", "lib")
        # an unverified name is one the table signs
        if s.unverified:
            names = T.load_sigs(os.path.join(T.XDK_DIR, s.file)).names
            assert s.unverified <= names, s.unverified - names


def test_writer_matches_hk21x_text():
    path = os.path.join(T.XDK_DIR, "5849", "signatures.toml")
    with open(path) as f:
        text = f.read()
    # every line written as hk21x wrote it (hk21x's file is not in strict
    # name order after hand merges, so lines are compared as a set)
    out = T.sig_file_text(T.load_sigs(path))
    assert sorted(out.splitlines()) == sorted(text.splitlines())


def test_library_build_picks_the_table():
    from tools.xdk.match import pick_build
    img = make_image(pad16(b"\xC3"), D3D_B, 0x43000,
                     libs=(("XAPILIB", 4134, 0), ("D3D8", 4134, 0)))
    assert img.libraries[1].name == "D3D8" and img.libraries[1].build == 4134
    assert pick_build(img) == 4134


# -- the detector pass ----------------------------------------------------------

def _detector(code, matches, text_va=0x00011000):
    from tools.disasm.engine import DisasmEngine
    from tools.disasm.functions import FunctionDetector
    from tools.disasm.labels import LabelManager
    from tools.disasm.loader import BinaryImage, SectionInfo
    from tools.disasm.xrefs import build_xrefs
    from tools.xdk.match import Result
    raw = bytes(0x1000) + code
    text = SectionInfo(".text", text_va, len(code), 0x1000, len(code), False, True, "")
    image = BinaryImage("t.xbe", raw, 0x10000, 0x1000 + len(code), text_va, 0, sections=[text])
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    det = FunctionDetector(engine, image, build_xrefs(engine, image), LabelManager())
    det.xdk_sigs = True
    res = Result(5849, [])
    res.matches = {m.va: m for m in matches}
    det.xdk_matches = res
    det.detect_all([text])
    return det


def _m(va, name, method="bytes", length=0, conf=0.97):
    from tools.xdk.match import Match
    return Match(va, name, "D3D8", 5849, method, conf, "function", length, "t")


def test_detector_takes_byte_matches_as_named_starts():
    t = 0x00011000
    # f1: xor eax,eax; ret | f2 (reached by nothing): mov eax,1; ret
    code = b"\x33\xC0\xC3" + b"\xB8\x01\x00\x00\x00\xC3" + b"\xCC" * 7
    det = _detector(code, [_m(t + 3, "D3D_Thing")])
    f = det.functions[t + 3]
    assert f.detection_method == "xdk_sig" and f.name == "D3D_Thing"
    assert det.labels.get_name(t + 3) == "D3D_Thing"


def test_detector_refuses_a_match_inside_an_instruction():
    t = 0x00011000
    code = b"\xB8\x01\x00\x00\x00\xC3" + b"\xCC" * 10
    det = _detector(code, [_m(t + 1, "Inside")])
    assert t + 1 not in det.functions
    assert det.xdk_rejected and "inside a decoded instruction" in det.xdk_rejected[0]


def test_detector_constants_and_oovpa_only_name():
    t = 0x00011000
    code = b"\x55\x8B\xEC\x5D\xC3" + b"\xCC" * 11 + b"\x90\x90\xC3" + b"\xCC" * 13
    det = _detector(code, [_m(t, "Known", "constants", conf=0.6),
                           _m(t + 16, "NotAStart", "oovpa", conf=0.8)])
    assert det.functions[t].name == "Known"
    assert det.functions[t].detection_method != "xdk_sig"
    # an OOVPA name never makes a start of its own
    f = det.functions.get(t + 16)
    assert f is None or f.detection_method != "xdk_sig"


def test_detector_extends_to_the_signature_end():
    t = 0x00011000
    # xor eax,eax; ret; then a tail only a switch reached: mov eax,1; ret
    code = b"\x33\xC0\xC3\xB8\x01\x00\x00\x00\xC3" + b"\xCC" * 7
    det = _detector(code, [_m(t, "WithTail", length=9)])
    assert det.functions[t].end == t + 9
    assert t in det.xdk_end_extended


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"ok {name}")


def test_data_deref_reads_the_record_behind_the_table():
    """[data] deref (tables 4721, 4928, 5455, 4242, 5558: XPP_GamepadType,
    XPP_MemoryUnitType) was ignored on load, so the operand -- the table --
    was returned instead of the record behind it, and the writer dropped
    the key."""
    with tempfile.TemporaryDirectory() as tmp:
        signed_table(tmp)
        path = os.path.join(tmp, "5849", "signatures.toml")
        with open(path, "a") as f:
            # Caller's insn 3 is `push data`; [data+0] = data+0x10, [data+0x24] = record
            f.write('Rec = {in = "Caller", insn = 3, op = "imm", deref = [0x0, 0x14]}\n')
            f.write('Tab = {in = "Caller", insn = 3, op = "imm"}\n')
        sf = T.load_sigs(path)
        assert sf.data["Rec"].deref == [0, 0x14]
        assert "deref = [0x0, 0x14]" in T.write_data(sf.data["Rec"])
        code, at = layout(D3D_B, ["callee", "caller", "junk"], 0x43000)
        rdata = struct.pack("<I", 0x43010) + b"\0" * 0x20 + struct.pack("<I", 0x43020) + b"\0" * 0xC
        img = Image.from_bytes(testxbe.build(
            [(".text", 0x00011000, pad16(b"\xC3")), ("D3D", D3D_B, code), (".rdata", 0x43000, rdata)],
            [("D3D8", 5849, 0)]))
        img.sweep()
        res = match_image(img, 5849, tmp)
        assert res.data["Tab"] == 0x43000
        assert res.data["Rec"] == 0x43020
