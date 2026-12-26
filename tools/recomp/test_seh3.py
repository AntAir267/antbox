"""__try/__except frames (seh3.py): registrations, scope tables, the resume
site in _except_handler3, and what the lifter emits for them.

The byte shapes are MSVC 7.x's, as the 2026-12-10 survey found them in every
XDK title we have (ANTBOX.md, "Guest SEH"); the end-to-end run is
test_seh_compiled.py.
"""
import struct

from tools.recomp import config, seh3
from tools.recomp.disasm import Disassembler
from tools.recomp.lifter import Lifter

BASE = 0x00010000


def _install(image):
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="seh3-test")


def _insns(image, start, end):
    return Disassembler().disassemble_function(image[start - BASE:], start, end)


def _image(size=0x400):
    return bytearray(b"\xCC" * size)


def _put(image, va, data):
    image[va - BASE:va - BASE + len(data)] = data
    return va + len(data)


PROLOG = BASE + 0x300           # stands in for __SEH_prolog
SCOPE = BASE + 0x200
FILT, BLK, FIN = BASE + 0x40, BASE + 0x50, BASE + 0x60


def _prolog_function(image, levels_stored=(0, 1)):
    """push 10h / push SCOPE / call PROLOG / mov [ebp-4], n ... / ret, with a
    two-entry scope table: level 0 __except (FILT, BLK), level 1 __finally."""
    va = _put(image, BASE, b"\x6A\x10" + b"\x68" + struct.pack("<I", SCOPE))
    va = _put(image, va, b"\xE8" + struct.pack("<i", PROLOG - (va + 5)))
    for n in levels_stored:
        va = _put(image, va, b"\xC7\x45\xFC" + struct.pack("<I", n))
    _put(image, va, b"\xC3")
    _put(image, FILT, b"\x33\xC0\x40\xC3")                      # xor eax,eax; inc eax; ret
    _put(image, BLK, b"\x8B\x65\xE8\xC3")                       # mov esp,[ebp-18h]; ret
    _put(image, FIN, b"\xC3")
    _put(image, SCOPE, struct.pack("<6I", 0xFFFFFFFF, FILT, BLK, 0, 0, FIN))
    # A third entry that looks real but belongs to the next function.
    _put(image, SCOPE + 24, struct.pack("<3I", 0xFFFFFFFF, FILT + 1, BLK + 1))
    _put(image, PROLOG, b"\xC3")


def test_prolog_registration_reads_the_scope_table_its_levels_reach():
    image = _image()
    _prolog_function(image)
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + 0x40)
    regs = seh3.registrations(insns, seh_prologs={PROLOG})
    assert regs == [(BASE + 7, SCOPE, "ebp - 0x10u")]
    # Two levels stored (0 and 1): two entries, not the next function's third.
    assert seh3.scope_table(bytes(image), SCOPE, insns) == [
        (0xFFFFFFFF, FILT, BLK), (0, 0, FIN)]
    sites = seh3.function_sites(bytes(image), insns, BASE, BASE + 0x80,
                                seh_prologs={PROLOG})
    # Only the __except block resumes; a __finally funclet returns.
    assert sites == {BASE + 7: ("ebp - 0x10u", frozenset({BLK}))}


def test_level_zero_entered_with_and_is_a_store():
    image = _image()
    _prolog_function(image, levels_stored=())
    # and dword ptr [ebp-4], 0 instead of mov
    _put(image, BASE + 12, b"\x83\x65\xFC\x00\xC3")
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + 0x40)
    assert seh3.scope_table(bytes(image), SCOPE, insns) == [(0xFFFFFFFF, FILT, BLK)]


def test_finally_only_frame_is_not_an_anchor():
    image = _image()
    _prolog_function(image, levels_stored=(0,))
    _put(image, SCOPE, struct.pack("<3I", 0xFFFFFFFF, 0, FIN))
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + 0x40)
    assert seh3.function_sites(bytes(image), insns, BASE, BASE + 0x80,
                               seh_prologs={PROLOG}) == {}


def test_block_outside_the_function_resumes_only_as_a_function_entry():
    image = _image()
    _prolog_function(image)
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + 0x40)
    # The function ends before the block, which is not an entry: no site.
    assert seh3.function_sites(bytes(image), insns, BASE, BASE + 0x40,
                               seh_prologs={PROLOG}) == {}
    assert seh3.function_sites(bytes(image), insns, BASE, BASE + 0x40,
                               entries={BLK}, seh_prologs={PROLOG}) == {
        BASE + 7: ("ebp - 0x10u", frozenset({BLK}))}


EH3_VA = BASE + 0x100


def test_inline_registration_needs_except_handler3():
    image = _image()
    code = (b"\x55\x8B\xEC\x6A\xFF" + b"\x68" + struct.pack("<I", SCOPE)
            + b"\x68" + struct.pack("<I", EH3_VA)
            + b"\x64\xA1\x00\x00\x00\x00\x50"                  # mov eax, fs:[0]; push eax
            + b"\x64\x89\x25\x00\x00\x00\x00"                  # mov fs:[0], esp
            + b"\xC7\x45\xFC\x00\x00\x00\x00\xC3")             # mov [ebp-4], 0; ret
    _put(image, BASE, code)
    _put(image, FILT, b"\x33\xC0\x40\xC3")
    _put(image, BLK, b"\xC3")
    _put(image, SCOPE, struct.pack("<3I", 0xFFFFFFFF, FILT, BLK))
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + len(code))
    link = BASE + 3 + 2 + 5 + 5 + 6 + 1
    assert seh3.registrations(insns, handlers={EH3_VA}) == [(link, SCOPE, "esp")]
    # A C++ frame's handler (or anything else) is not an EH3 frame.
    assert seh3.registrations(insns, handlers={EH3_VA + 1}) == []


def _eh3_tail(form):
    """The end of _except_handler3: load the scope entry's handler and enter
    it, as MSVC 7.0 (call [edi+ecx*4+8]) or 7.1 (mov eax, [edi+ecx*4+8],
    clear the registers, call eax) builds it; the filter call first."""
    filt = b"\xFF\x54\x8F\x04"                                 # call [edi+ecx*4+4]
    if form == "7.0":
        return filt + b"\x8B\x04\x8F" + b"\xFF\x54\x8F\x08"   # mov eax,[edi+ecx*4]; call [..+8]
    return (b"\x8B\x44\x8F\x04" + b"\xFF\xD0"                  # mov eax,[..+4]; call eax (filter)
            + b"\x8B\x44\x8F\x08" + b"\xE8\x00\x00\x00\x00"   # mov eax,[..+8]; call (NLG)
            + b"\x8B\x04\x8F" + b"\x8B\x44\x8F\x08"            # mov eax,[edi+ecx*4]; mov eax,[..+8]
            + b"\x33\xDB\x33\xC9\x33\xD2\x33\xF6\x33\xFF"     # xor ebx..edi
            + b"\xFF\xD0")                                     # call eax: the block


def test_resume_site_in_both_handler_forms():
    for form, expect_reg in (("7.0", None), ("7.1", "eax")):
        image = _image()
        body = seh3.EXCEPT_HANDLER3 + _eh3_tail(form) + b"\xC3"
        _put(image, EH3_VA, body)
        _install(bytes(image))
        insns = _insns(bytes(image), EH3_VA, EH3_VA + len(body))
        sites = seh3.resume_sites(insns, EH3_VA, {EH3_VA})
        assert len(sites) == 1, (form, sites)
        (addr, op), = sites.items()
        call = next(i for i in insns if i.address == addr)
        assert call.mnemonic == "call"
        if expect_reg:
            assert op.type == "reg" and op.reg == "eax"
        else:
            assert op.type == "mem" and op.mem_disp == 8
        # Not _except_handler3: nothing.
        assert seh3.resume_sites(insns, EH3_VA, {EH3_VA + 1}) == {}
        assert seh3.except_handler3s(bytes(image)) == {EH3_VA}


def test_lifter_emits_the_seh_anchor_and_the_resume():
    lifter = Lifter(func_db={}, label_db={})
    lifter.func_start, lifter.func_end = BASE, BASE + 0x80
    lifter.SEH_PROLOGS = frozenset({PROLOG})
    lifter.SEH_HELPERS = frozenset({PROLOG})
    image = _image()
    _prolog_function(image)
    _install(bytes(image))
    insns = _insns(bytes(image), BASE, BASE + 0x40)
    call = next(i for i in insns if i.mnemonic == "call")
    lifter.eh_anchor_sites = {call.address: {BLK}}
    lifter.eh_anchor_records = {call.address: "ebp - 0x10u"}
    lifter.seh_anchor_sites = {call.address}
    text = "\n".join(lifter.lift_instruction(call))
    assert "ebp = g_seh_ebp;" in text
    assert text.index("ebp = g_seh_ebp;") < text.index("recomp_seh_anchor")
    assert f"static const uint32_t _seh_t[] = {{ 0x{BLK:08X}u, 0 }};" in text
    assert "setjmp(*recomp_seh_anchor(ebp - 0x10u, _seh_t))" in text
    assert f"if (g_eh_target == 0x{BLK:08X}u) goto loc_{BLK:08X};" in text

    image = _image()
    body = seh3.EXCEPT_HANDLER3 + _eh3_tail("7.0") + b"\xC3"
    _put(image, EH3_VA, body)
    _install(bytes(image))
    insns = _insns(bytes(image), EH3_VA, EH3_VA + len(body))
    lifter.seh_resume_sites = seh3.resume_sites(insns, EH3_VA, {EH3_VA})
    site = next(iter(lifter.seh_resume_sites))
    insn = next(i for i in insns if i.address == site)
    text = "\n".join(lifter.lift_instruction(insn))
    assert "recomp_eh_continue(MEM32(edi + ecx * 4 + 8), ebp - 0x10u)" in text.replace("  ", " ")
    assert "indirect call" in text      # the plain call stays as the fallback
