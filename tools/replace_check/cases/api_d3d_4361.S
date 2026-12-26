# Stand-in originals for the API fast path's D3D handlers (src/kernel/xbox_api_d3d.c), for the
# replacement check (tools/replace_check, test_api_d3d.py). Not XDK code: no XDK bytes may be kept in
# the toolkit, so each function here is written from the handler's own notes (the behaviour its
# comment cites from TD2002's lifted bodies), as plain 32-bit x86 the lifter translates. The test
# assembles it (GNU as --32), lifts it with tools/recomp, and runs each lifted stand-in and its
# handler from the same inputs. What this proves: the handler does what its notes say the function
# does, call for call, store for store, method for method, with the frame popped as `ret N` pops
# it, through the real lifter. What it cannot prove: that the notes match the XDK's code. That is
# the in-game check's job (RECOMP_DEBUG=api_fast_check=1) and the replay's (ANTBOX.md).
#
# Operand labels: <fn>_absN / <fn>_relN sit right after an instruction whose last four bytes are the
# operand the handler's code signature masks and reads (an address, or a call's rel32), in the order
# the handler's verify_* expects them. The test builds the signatures (XBOX_API_TEST_SIGS) from them.
#
# Guest layout (the test's): D3D_pDevice 0x00030000, D3D's dirty flags 0x00030010, the texture-
# factor state 0x00030020, the render-state shadow 0x00031000 (+0x1D4 its dword), the device at
# [D3D_pDevice]: [+0] the push pointer, [+4] its threshold, [+8] the flags.

    .intel_syntax noprefix
    .text

# D3DDevice_SetVertexShaderConstant(Register, pData, ConstantCount), stdcall ret 12. The handler
# takes D3D_pDevice as data (no code signature).
svc:
    push ebx
    push esi
    push edi
    push ebp
    mov ebp, dword ptr ds:0x00030000        # dev
    mov ebx, dword ptr [esp+20]             # Register
    add ebx, 0x60                           # slot
    mov edx, dword ptr [esp+28]
    shl edx, 2                              # n = ConstantCount * 4 dwords
    test byte ptr [ebp+8], 0x10
    jnz 1f
    mov esi, dword ptr [esp+24]             # the shadow at dev + 0xB98 + slot * 16
    mov edi, ebx
    shl edi, 4
    lea edi, [ebp+edi+0xB98]
    mov ecx, edx
    rep movsd
1:
    mov edi, dword ptr [ebp]                # the methods at the push pointer
    mov dword ptr [edi], 0x00041EA4         # CONSTANT_LOAD = slot
    mov dword ptr [edi+4], ebx
    add edi, 8
    mov esi, dword ptr [esp+24]
    test edx, edx
    jnz 2f
    mov dword ptr [edi], 0x00000B80         # an empty run
    add edi, 4
    jmp 4f
2:
    mov ecx, edx                            # SET_TRANSFORM_CONSTANT runs of at most 32
    cmp ecx, 32
    jbe 3f
    mov ecx, 32
3:
    sub edx, ecx
    mov eax, ecx
    shl eax, 18
    or eax, 0x0B80
    mov dword ptr [edi], eax
    add edi, 4
    rep movsd
    test edx, edx
    jnz 2b
4:
    mov dword ptr [ebp], edi
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret 12
svc_end:

# The push buffer's make-room path (not taken by any handler: each declines first). Stand-in: the
# ring restarts at its base. stdcall ret 4 (dev).
make_space:
    mov eax, dword ptr [esp+4]
    mov dword ptr [eax], 0x00200000
    ret 4
make_space_end:

# D3DDevice_LoadVertexShader(Handle, Address), stdcall ret 8.
lvs:
    push ebx
    push esi
    push edi
    mov ebx, dword ptr ds:0x00030000        # dev
lvs_abs0:
    mov esi, dword ptr [esp+16]
    dec esi                                 # vs = Handle - 1
    mov edi, dword ptr [esp+20]             # Address
    test byte ptr [ebx+8], 0x10
    jnz 1f
    push edi
    push esi
    call lvs_shadow
lvs_rel0:
1:
    mov ecx, dword ptr [esi+0xC]            # n
    push ecx
    lea eax, [ecx+2]
    push eax
    call lvs_reserve                        # eax = where the n + 2 words go
lvs_rel1:
    pop ecx
    mov dword ptr [eax], 0x00041E9C         # PROGRAM_LOAD = Address
    mov dword ptr [eax+4], edi
    lea edi, [eax+8]
    lea esi, [esi+0x114]                    # then the program's words
    rep movsd
    mov dword ptr [ebx], edi
    pop edi
    pop esi
    pop ebx
    ret 8
lvs_end:

# Its shadow copy (vs, Address), stdcall ret 8: walk the program's words at vs + 0x114 to a zero
# header; a count of 1 points the constant shadow at dev + 0xB98 + word * 16; SET_TRANSFORM_PROGRAM
# (low 16 bits 0x0B00) goes to the program shadow dev + 0x1798 + Address * 16 onwards; any other
# header's words to the constant shadow (which starts as Address itself).
lvs_shadow:
    push ebx
    push esi
    push edi
    push ebp
    mov ebx, dword ptr ds:0x00030000        # dev
lvs_shadow_abs0:
    mov esi, dword ptr [esp+20]             # vs
    mov edx, dword ptr [esp+24]             # Address
    mov ebp, edx                            # the constant pointer
    mov edi, edx
    shl edi, 4
    lea edi, [ebx+edi+0x1798]               # the program pointer
    lea esi, [esi+0x114]
    mov eax, dword ptr [esi]
2:
    mov ecx, eax
    shr ecx, 18                             # count
    add esi, 4
    cmp ecx, 1
    jne 3f
    mov edx, dword ptr [esi]
    shl edx, 4
    lea ebp, [ebx+edx+0xB98]
    lea esi, [esi+ecx*4]
    jmp 6f
3:
    and eax, 0xFFFF
    cmp eax, 0x0B00
    jne 4f
    rep movsd
    jmp 6f
4:
    xchg edi, ebp
    rep movsd
    xchg edi, ebp
6:
    mov eax, dword ptr [esi]
    test eax, eax
    jnz 2b
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret 8
lvs_shadow_end:

# Its reservation (count), stdcall ret 4: eax = the push pointer; room unless push + 4 * count
# reaches the threshold + 0x200.
lvs_reserve:
    mov edx, dword ptr ds:0x00030000        # dev
lvs_reserve_abs0:
    mov eax, dword ptr [edx]
    mov ecx, dword ptr [esp+4]
    lea ecx, [eax+ecx*4]
    push ebx
    mov ebx, dword ptr [edx+4]
    add ebx, 0x200
    cmp ecx, ebx
    pop ebx
    jb 1f
    push edx
    push edx
    call make_space
lvs_reserve_rel0:
    pop edx
    mov eax, dword ptr [edx]
1:
    ret 4
lvs_reserve_end:

# One run of methods: the header, then cnt dwords from the shader's definition (esi) at off.
.macro RUN hdr, off, cnt
    mov dword ptr [edi], \hdr
    add edi, 4
    push esi
    lea esi, [esi+\off]
    mov ecx, \cnt
    rep movsd
    pop esi
.endm

# D3DDevice_SetPixelShader(Handle), stdcall ret 4. With no shader or none before: the combiner's
# defaults (a stand-in's: the handle, the texture factor into +0x37C, dirty |= 0x4000).
ps:
    push ebx
    push esi
    push edi
    push ebp
    mov ebx, dword ptr ds:0x00030000        # dev
ps_abs0:
    mov ebp, dword ptr [esp+20]             # Handle
    test ebp, ebp
    jz ps_defaults
    cmp dword ptr [ebx+0x370], 0
    je ps_defaults
    mov eax, dword ptr [ebx]
    cmp eax, dword ptr [ebx+4]
    jb 1f
    push ebx
    call make_space
ps_rel0:
1:
    mov dword ptr [ebx+0x370], ebp
    mov esi, dword ptr [ebp+8]              # def
    mov eax, dword ptr [esi+0x24]
    or eax, dword ptr [esi+0x20]
    mov dword ptr [ebx+0x374], eax
    mov eax, dword ptr [esi+0xEC]
    and eax, 0x100
    mov dword ptr [ebx+0x378], eax
    mov eax, dword ptr [esi+0xD8]
    mov dword ptr [ebx+0x37C], eax
    mov eax, dword ptr ds:0x00030010        # dirty
ps_abs1:
    or eax, 0x4000
    mov dword ptr ds:0x00030010, eax
ps_abs2:
    mov edi, dword ptr [ebx]
    RUN 0x00200260, 0x00, 8
    RUN 0x00800A60, 0x28, 32
    RUN 0x000417F8, 0xA8, 1
    RUN 0x00081E20, 0xAC, 2
    RUN 0x00241E40, 0xB4, 9
    RUN 0x00081E74, 0xDC, 2
    cmp dword ptr [ebx+0x374], 0
    je 2f
    RUN 0x00080288, 0x20, 2
2:
    mov dword ptr [ebx], edi
    test byte ptr [ebx+8], 0x10
    jnz ps_out
    jmp ps_shadow
ps_defaults:
    mov dword ptr [ebx+0x370], ebp
    mov eax, dword ptr ds:0x00030010        # dirty
ps_abs3:
    or eax, 0x4000
    mov ecx, dword ptr ds:0x00030020        # the texture factor
ps_abs4:
    mov dword ptr [ebx+0x37C], ecx
    mov dword ptr ds:0x00030010, eax
ps_abs5:
    jmp ps_out
ps_shadow:
    mov eax, dword ptr [esi+0xD8]
    mov edi, 0x00031000                     # the render-state shadow
ps_abs6:
    mov ecx, 0x39
    rep movsd
    mov dword ptr ds:0x000311D4, eax
ps_abs7:
ps_out:
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret 4
ps_end:

# The texture's free path (a reference count reaching zero; every handler declines it). Stand-in:
# a mark in the texture. stdcall ret 4 (texture).
tex_free:
    mov eax, dword ptr [esp+4]
    mov dword ptr [eax], 0xDEAD0000
    ret 4
tex_free_end:

# D3DDevice_SetTexture(Stage, pTexture), stdcall ret 8.
tex:
    push ebx
    push esi
    push edi
    push ebp
    mov ebx, dword ptr ds:0x00030000        # dev
tex_abs0:
    mov edx, dword ptr [esp+20]             # Stage
    mov esi, dword ptr [esp+24]             # pTexture
    lea ebp, [ebx+edx*4+0xA78]              # the stage's slot
    mov edi, dword ptr [ebp]                # old
    test edi, edi
    jz 1f
    mov eax, dword ptr [edi]
    sub eax, 0x80000
    test eax, 0x78FFFF
    jnz 2f
    push edx
    push edi
    call tex_free
tex_rel0:
    pop edx
2:
    mov eax, dword ptr [ebx+0x30]
    mov dword ptr [edi+8], eax
    sub dword ptr [edi], 0x80000
1:
    mov dword ptr [ebp], esi
    mov eax, dword ptr [ebx]
    cmp eax, dword ptr [ebx+4]
    jb 3f
    push edx
    push ebx
    call make_space
tex_rel1:
    pop edx
3:
    mov ecx, dword ptr [ebx]                # the push pointer
    test esi, esi
    jnz 4f
    mov eax, edx                            # no texture: CONTROL0 = 0
    shl eax, 6
    add eax, 0x41B0C
    mov dword ptr [ecx], eax
    mov dword ptr [ecx+4], 0
    add ecx, 8
    mov dword ptr [ebx+edx*4+0xC], 0xFFFFFFFF
    mov eax, dword ptr ds:0x00030010
tex_abs1:
    or eax, 0x4800
    mov dword ptr ds:0x00030010, eax
tex_abs2:
    jmp 9f
4:
    add dword ptr [esi], 0x80000
    lea eax, [edx+0x206C]                   # OFFSET, FORMAT
    shl eax, 6
    mov dword ptr [ecx], eax
    mov eax, dword ptr [esi+4]
    mov dword ptr [ecx+4], eax
    mov eax, dword ptr [esi+0xC]
    mov dword ptr [ecx+8], eax
    add ecx, 12
    mov eax, dword ptr [esi+0x10]           # a size: a linear texture
    test eax, eax
    jz 5f
    push edx
    mov eax, edx                            # CONTROL1 = the pitch
    shl eax, 6
    add eax, 0x41B10
    mov dword ptr [ecx], eax
    mov eax, dword ptr [esi+0x10]
    shr eax, 24
    inc eax
    shl eax, 22
    mov dword ptr [ecx+4], eax
    mov eax, edx                            # IMAGE_RECT = width << 16 | height
    shl eax, 6
    add eax, 0x41B1C
    mov dword ptr [ecx+8], eax
    mov eax, dword ptr [esi+0x10]
    mov edx, eax
    and eax, 0xFFF
    inc eax
    shl eax, 16
    shr edx, 12
    and edx, 0xFFF
    inc edx
    or eax, edx
    mov dword ptr [ecx+12], eax
    add ecx, 16
    pop edx
5:
    mov eax, dword ptr [esi+0xC]
    and eax, 0xF4
    cmp eax, dword ptr [ebx+edx*4+0xC]
    je 9f
    mov dword ptr [ebx+edx*4+0xC], eax
    mov eax, dword ptr ds:0x00030010
tex_abs3:
    or eax, 0x4000
    mov dword ptr ds:0x00030010, eax
tex_abs4:
    test edi, edi
    jnz 9f
    mov eax, edx                            # no old texture: CONTROL0 from the device
    shl eax, 6
    add eax, 0x41B0C
    mov dword ptr [ecx], eax
    mov eax, dword ptr [ebx+edx*4+0x360]
    mov dword ptr [ecx+4], eax
    add ecx, 8
    mov eax, dword ptr ds:0x00030010
tex_abs5:
    or eax, 0x800
    mov dword ptr ds:0x00030010, eax
tex_abs6:
9:
    mov dword ptr [ebx], ecx
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret 8
tex_end:
