"""A failed indirect call must not clean a cdecl call's arguments twice.

RECOMP_ICALL_SAFE(_AT) rewinds esp to _icall_esp when the lookup fails. The
capture sat above the argument pushes, which is right for stdcall (the callee
would have dropped them) and wrong for cdecl, where the caller's own
`add esp, N` follows: the arguments were dropped twice and esp ended N bytes
high (phobos665 ce2f1243, vyanhursky d88cbeaf; MIT. Burnout 2's
sub_000E8C30: two failed calls, esp 32 high, esi popped from the wrong slot).
The v0.17 review marked d88cbeaf TAKE; this is the form AntBox takes: the
translator reads the convention from the guest instruction after the call and
the capture moves below the arguments.
"""
from . import config
from .translator import FunctionTranslator, _fixup_icall_esp_save

BASE = 0x10000


def _translate(hexcode):
    image = bytes.fromhex(hexcode)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="icall-cc-test")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image), "_addr": BASE,
                 "size": len(image)}}
    return FunctionTranslator(image, db).translate_function(BASE, db[BASE]).splitlines()


def _positions(lines):
    save = next(i for i, l in enumerate(lines) if "_icall_esp = esp" in l)
    first_arg = next(i for i, l in enumerate(lines) if "PUSH32(esp, eax)" in l)
    call = next(i for i, l in enumerate(lines) if "RECOMP_ICALL_SAFE_AT(" in l)
    return save, first_arg, call


def test_cdecl_site_captures_below_its_arguments():
    # push eax; push ecx; call [esi+4]; add esp, 8; ret
    lines = _translate("50" "51" "ff5604" "83c408" "c3")
    save, first_arg, call = _positions(lines)
    assert first_arg < save < call, "\n".join(lines)
    assert "/* caller cleans */" in lines[call]


def test_stdcall_site_still_captures_above_its_arguments():
    # push eax; push ecx; call [esi+4]; ret
    lines = _translate("50" "51" "ff5604" "c3")
    save, first_arg, call = _positions(lines)
    assert save < first_arg < call, "\n".join(lines)
    assert "/* caller cleans */" not in lines[call]


def test_frame_allocation_after_the_call_is_not_a_cleanup():
    # push eax; push ecx; call [esi+4]; sub esp, 8; add esp, 8; ret
    lines = _translate("50" "51" "ff5604" "83ec08" "83c408" "c3")
    save, first_arg, call = _positions(lines)
    assert save < first_arg, "\n".join(lines)


def test_fixup_places_the_capture_by_the_mark():
    lines = [
        "    PUSH32(esp, eax);",
        "    PUSH32(esp, ecx);",
        "    { uint32_t _icall_target = edx; PUSH32(esp, 0x00010010u); "
        "RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, 0x0001000Bu); }"
        " /* indirect call */ /* caller cleans */",
        "    esp = esp + 8;",
    ]
    out = _fixup_icall_esp_save(lines)
    save = next(i for i, l in enumerate(out) if "_icall_esp = esp" in l)
    assert out[save + 1] == lines[2], "\n".join(out)
