# The harness's own gate (test_harness.py): one small original, lifted, that a set of deliberately
# wrong replacements must each fail against. add3(a, b, out), stdcall ret 12: eax = a + b, [out] = eax.
    .intel_syntax noprefix
    .text
add3:
    mov eax, dword ptr [esp+4]
    add eax, dword ptr [esp+8]
    mov ecx, dword ptr [esp+12]
    mov dword ptr [ecx], eax
    ret 12
add3_end:
