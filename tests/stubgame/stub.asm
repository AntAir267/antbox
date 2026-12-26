; AntBox's stub game: a tiny Xbox program written for the toolkit, so the public repository can
; run the whole chain (XBE -> disassembler -> lifter -> generated C -> runtime) with no game files
; and no Microsoft code. Our own work (MIT, as the rest of AntBox); the idea of a stub game that
; tests a recompiler with no game files is recomp-kit's (https://github.com/veritr1x/recomp-kit, MIT),
; as AntiStatic's tests/stubgame is.
;
; Assembled with nasm (-f bin) into the sections below; tests/stubgame/mkxbe.py puts the XBE
; header in front. It calls only xboxkrnl ordinals (the thunk table at the start of .rdata), as an
; XDK title does under XAPI, and writes what it computed to T:\stub_result.txt (save dir
; TDATA/stub_result.txt), which tests/stubgame/run.sh compares with expected_result.txt.
;
; What it covers:
;   kernel   DbgPrint, PsCreateSystemThreadEx (the main thread, as XAPI starts it, then a real
;            worker thread), NtWaitForSingleObject on the worker, PsTerminateSystemThread,
;            KeQueryPerformanceCounter, KeTickCount (a data export), KeDelayExecutionThread,
;            MmAllocateContiguousMemory, MmGetPhysicalAddress, NtCreateFile (a directory and a
;            file), NtWriteFile, NtClose, HalReturnToFirmware
;   CPU      integer maths (imul, mul, idiv, shifts, rotates, bsr, adc), x87 (fild, fdiv, fsqrt,
;            fmul, fcomip, fistp, fstp m32/m64), SSE (movss, mulss, addss, divss, sqrtss,
;            cvttss2si, mulps), a switch through a jump table, calls through a function pointer
;            table and through a register
;   NV2A     a push buffer written by the guest in contiguous memory and kicked through the
;            channel's DMA PUT; two frames, each a clear and two triangles, then FLIP_STALL
;   SEH      __try/__except/__finally through RtlRaiseException and RtlUnwind (run.sh sets
;            RECOMP_SEH=1): a filter that passes the exception on, a __finally on the unwind,
;            an __except block entered by the lifted _except_handler3 (seh_test)
;
; Calling conventions are the XDK's: kernel functions are stdcall, DbgPrint is cdecl.

bits 32
cpu P4

%define DMA_PUT 0xFD800040
%define DMA_GET 0xFD800044
%define FB_W 640
%define FB_H 480

; ---- push buffer helpers: edi is the write cursor ----------------------------------------------
; PBM method, p1, p2, ...   one incrementing run (method header, then the parameters; immediates
;                           or registers)
%macro PBM 1-*
    mov dword [edi], ((%0 - 1) << 18) | (%1)
    add edi, 4
%rep %0 - 1
%rotate 1
    mov dword [edi], %1
    add edi, 4
%endrep
%endmacro

section .text start=0x1000 vstart=0x11000

; ---- the XBE entry point: start the main thread as XAPI does (it runs inline on AntBox) ---------
entry:
    push main_thread            ; SystemRoutine
    push 0                      ; DebuggerThread
    push 0                      ; CreateSuspended
    push 0x00005678             ; StartContext2
    push 0x00001234             ; StartContext1
    push 0                      ; ThreadId
    push 0                      ; TlsDataSize
    push 0                      ; KernelStackSize
    push 0                      ; ThreadExtensionSize
    push main_handle            ; ThreadHandle
    call [K_PsCreateSystemThreadEx]
    push 0
    call [K_HalReturnToFirmware]
.hang:
    jmp .hang

; ---- the main thread: main_thread(ctx1, ctx2) --------------------------------------------------
main_thread:
    push ebp
    mov ebp, esp
    sub esp, 16
    push ebx
    push esi
    push edi

    push s_hello
    call [K_DbgPrint]
    add esp, 4

    call put_header
    mov eax, [ebp + 8]
    mov ecx, n_ctx1
    call put_kv
    mov eax, [ebp + 12]
    mov ecx, n_ctx2
    call put_kv

    ; clocks, first reading
    call [K_KeQueryPerformanceCounter]
    mov [t0_lo], eax
    mov [t0_hi], edx
    mov eax, [K_KeTickCount]
    mov eax, [eax]
    mov [tick0], eax

    call int_maths
    call x87_maths
    call sse_maths
    call switch_test
    call fnptr_test
    call thread_test
    call gpu_test
    call seh_test

    ; clocks, second reading: they must have moved forward (values vary, so only the verdict
    ; is written)
    call [K_KeQueryPerformanceCounter]
    sub eax, [t0_lo]
    sbb edx, [t0_hi]
    or eax, edx
    setnz al
    movzx eax, al
    mov ecx, n_perf
    call put_kv
    mov eax, [K_KeTickCount]
    mov eax, [eax]
    cmp eax, [tick0]
    setae al
    movzx eax, al
    mov ecx, n_tick
    call put_kv

    mov esi, s_end
    call put_str
    call write_result

    push s_bye
    call [K_DbgPrint]
    add esp, 4

    push 0
    call [K_HalReturnToFirmware]
    pop edi
    pop esi
    pop ebx
    mov esp, ebp
    pop ebp
    ret 8

; ---- integer maths -------------------------------------------------------------------------------
int_maths:
    push ebx
    ; a linear congruential generator with an xorshift, 1000 rounds
    mov eax, 0x12345678
    mov ecx, 1000
.lcg:
    imul eax, eax, 1103515245
    add eax, 12345
    mov edx, eax
    shr edx, 16
    xor eax, edx
    rol eax, 3
    dec ecx
    jnz .lcg
    mov ecx, n_lcg
    call put_kv
    ; 32x32 -> 64 multiply, then a 64-bit add with carry
    mov eax, 0xDEADBEEF
    mov edx, 0x9E3779B9
    mul edx
    add eax, 0xF0000000
    adc edx, 1
    mov ebx, edx
    mov ecx, n_mul_lo
    call put_kv
    mov eax, ebx
    mov ecx, n_mul_hi
    call put_kv
    ; signed division: -1000003 / 7 and its remainder
    mov eax, -1000003
    cdq
    mov ebx, 7
    idiv ebx
    mov ebx, edx
    mov ecx, n_idiv_q
    call put_kv
    mov eax, ebx
    mov ecx, n_idiv_r
    call put_kv
    ; arithmetic shift, bit scan
    mov eax, -0x12345
    sar eax, 5
    mov ecx, n_sar
    call put_kv
    mov eax, 0x00F00000
    bsr eax, eax
    mov ecx, n_bsr
    call put_kv
    pop ebx
    ret

; ---- x87 ---------------------------------------------------------------------------------------
x87_maths:
    finit
    ; sqrt(2) as a float, 1/3 as a double
    fild dword [c_two]
    fsqrt
    fstp dword [f_out]
    mov eax, [f_out]
    mov ecx, n_x87_sqrt2
    call put_kv
    fld1
    fild dword [c_three]
    fdivp st1, st0
    fstp qword [d_out]
    mov eax, [d_out]
    mov ecx, n_x87_third_lo
    call put_kv
    mov eax, [d_out + 4]
    mov ecx, n_x87_third_hi
    call put_kv
    ; pi * 1000, rounded to an integer (round to nearest)
    fldpi
    fimul dword [c_thousand]
    fistp dword [i_out]
    mov eax, [i_out]
    mov ecx, n_x87_pi
    call put_kv
    ; a compare and branch: 2.5 > 2.25 ?
    fld dword [c_f2_25]
    fld dword [c_f2_5]
    fcomip st0, st1
    fstp st0
    seta al
    movzx eax, al
    mov ecx, n_x87_cmp
    call put_kv
    ret

; ---- SSE ---------------------------------------------------------------------------------------
sse_maths:
    movss xmm0, [c_f1_5]
    mulss xmm0, [c_f2_25]           ; 3.375
    addss xmm0, [c_f2_5]            ; 5.875
    movss [f_out], xmm0
    mov eax, [f_out]
    mov ecx, n_sse_madd
    call put_kv
    movss xmm1, [c_f2_25]
    sqrtss xmm1, xmm1               ; 1.5
    divss xmm0, xmm1                ; 5.875 / 1.5
    movss [f_out], xmm0
    mov eax, [f_out]
    mov ecx, n_sse_div
    call put_kv
    cvttss2si eax, xmm0             ; 3
    mov ecx, n_sse_cvt
    call put_kv
    movups xmm2, [c_vec_a]
    movups xmm3, [c_vec_b]
    mulps xmm2, xmm3
    movups [v_out], xmm2
    mov eax, [v_out]
    xor eax, [v_out + 4]
    xor eax, [v_out + 8]
    xor eax, [v_out + 12]
    mov ecx, n_sse_mulps
    call put_kv
    ret

; ---- a switch through a jump table -------------------------------------------------------------
; classify(n) in eax -> eax
classify:
    cmp eax, 5
    ja .default
    jmp [jt_classify + eax * 4]
.c0:
    mov eax, 0x100
    ret
.c1:
    mov eax, 0x211
    ret
.c2:
    mov eax, 0x322
    ret
.c3:
.c4:
    mov eax, 0x433
    ret
.c5:
    mov eax, 0x544
    ret
.default:
    mov eax, 0xBAD
    ret

switch_test:
    push ebx
    push esi
    xor ebx, ebx
    xor esi, esi
.next:
    mov eax, esi
    call classify
    imul ebx, ebx, 31
    add ebx, eax
    inc esi
    cmp esi, 8                      ; 6 and 7 take the default
    jb .next
    mov eax, ebx
    mov ecx, n_switch
    call put_kv
    pop esi
    pop ebx
    ret

; ---- calls through function pointers -----------------------------------------------------------
; cdecl op(a, b)
op_add:
    mov eax, [esp + 4]
    add eax, [esp + 8]
    ret
op_mul:
    mov eax, [esp + 4]
    imul eax, [esp + 8]
    ret
op_sub:
    mov eax, [esp + 4]
    sub eax, [esp + 8]
    ret

fnptr_test:
    push ebx
    push esi
    xor ebx, ebx
    xor esi, esi
.next:
    push 7
    lea eax, [esi + 100]
    push eax
    call [op_table + esi * 4]
    add esp, 8
    imul ebx, ebx, 1000
    add ebx, eax
    inc esi
    cmp esi, 3
    jb .next
    mov eax, [op_table + 4]         ; and once through a register
    push 12
    push 12
    call eax
    add esp, 8
    add ebx, eax
    mov eax, ebx
    mov ecx, n_fnptr
    call put_kv
    pop esi
    pop ebx
    ret

; ---- a second guest thread -----------------------------------------------------------------------
; worker(ctx1 = n, ctx2 = where to write): the sum of 1..n*1000, then PsTerminateSystemThread
worker:
    push ebp
    mov ebp, esp
    mov ecx, [ebp + 8]
    imul ecx, ecx, 1000
    xor eax, eax
.add:
    add eax, ecx
    dec ecx
    jnz .add
    mov edx, [ebp + 12]
    mov [edx], eax
    push 0
    call [K_PsTerminateSystemThread]
    mov esp, ebp
    pop ebp
    ret 8

thread_test:
    push worker                 ; SystemRoutine
    push 0                      ; DebuggerThread
    push 0                      ; CreateSuspended
    push worker_out             ; StartContext2
    push 7                      ; StartContext1
    push 0                      ; ThreadId
    push 0                      ; TlsDataSize
    push 0                      ; KernelStackSize
    push 0                      ; ThreadExtensionSize
    push worker_handle          ; ThreadHandle
    call [K_PsCreateSystemThreadEx]
    mov ecx, n_thread_create
    call put_kv
    push 0                      ; Timeout: none
    push 0                      ; Alertable
    push dword [worker_handle]
    call [K_NtWaitForSingleObject]
    mov ecx, n_thread_wait
    call put_kv
    push dword [worker_handle]
    call [K_NtClose]
    mov eax, [worker_out]
    mov ecx, n_thread_sum
    call put_kv
    ret

; ---- the GPU: two frames through the push buffer ----------------------------------------------
; Contiguous memory for the push buffer and three surfaces (two colour buffers, one zeta), their
; physical addresses from MmGetPhysicalAddress, the method stream written here, PUT moved and
; GET waited for after each frame. Methods as tools/hw_goldens/scenes.py's setup() (fixed-function
; vertices already in screen pixels, an identity composite matrix).
gpu_alloc:                      ; eax = bytes -> eax = VA
    push eax
    call [K_MmAllocateContiguousMemory]
    ret

gpu_phys:                       ; eax = VA -> eax = physical
    push eax
    call [K_MmGetPhysicalAddress]
    ret

; gpu_kick: PUT = physical(edi), then wait (up to ~5 s) until GET reaches it. eax = 1 on success
gpu_kick:
    push ebx
    push esi
    mov eax, edi
    call gpu_phys
    mov ebx, eax
    mov [DMA_PUT], ebx
    mov esi, 5000
.wait:
    mov eax, [DMA_GET]
    cmp eax, ebx
    je .done
    push delay_1ms
    push 0                      ; Alertable
    push 1                      ; WaitMode: UserMode
    call [K_KeDelayExecutionThread]
    dec esi
    jnz .wait
    xor eax, eax
    jmp .out
.done:
    mov eax, 1
.out:
    pop esi
    pop ebx
    ret

gpu_test:
    push ebx
    push esi
    push edi
    mov eax, 0x10000
    call gpu_alloc
    mov [pb_va], eax
    mov eax, FB_W * FB_H * 4
    call gpu_alloc
    mov [fb0_va], eax
    mov eax, FB_W * FB_H * 4
    call gpu_alloc
    mov [fb1_va], eax
    mov eax, FB_W * FB_H * 4
    call gpu_alloc
    mov [zeta_va], eax
    ; every allocation came back, page aligned, in the contiguous window
    mov eax, [pb_va]
    or eax, [fb0_va]
    or eax, [fb1_va]
    or eax, [zeta_va]
    and eax, 0xF0000FFF
    cmp eax, 0x80000000
    sete al
    movzx eax, al
    mov ecx, n_contig
    call put_kv
    ; physical = VA & 0x0FFFFFFF in the contiguous window
    mov eax, [fb0_va]
    call gpu_phys
    mov [fb0_pa], eax
    mov ecx, [fb0_va]
    and ecx, 0x0FFFFFFF
    cmp eax, ecx
    sete al
    movzx eax, al
    mov ecx, n_phys
    call put_kv
    mov eax, [fb1_va]
    call gpu_phys
    mov [fb1_pa], eax
    mov eax, [zeta_va]
    call gpu_phys
    mov [zeta_pa], eax

    ; the channel starts where the push buffer does
    mov edi, [pb_va]
    call gpu_kick
    mov ebx, eax

    xor esi, esi                ; frame number
.frame:
    mov eax, [fb0_pa + esi * 4] ; this frame's colour buffer (fb0_pa, fb1_pa are adjacent)
    mov edx, [zeta_pa]
    call pb_setup
    mov eax, esi
    call pb_triangles
    mov eax, [fb1_pa]
    test esi, esi
    jz .flip
    mov eax, [fb0_pa]
.flip:
    PBM 0x0210, eax             ; SURFACE_COLOR_OFFSET: the next buffer, as the XDK does
    PBM 0x0130, 0               ; FLIP_STALL
    call gpu_kick
    and ebx, eax
    inc esi
    cmp esi, 2
    jb .frame

    mov eax, ebx
    mov ecx, n_gpu_kicks
    call put_kv
    ; words written for both frames
    mov eax, edi
    sub eax, [pb_va]
    shr eax, 2
    mov ecx, n_gpu_words
    call put_kv
    pop edi
    pop esi
    pop ebx
    ret

; pb_setup(eax = colour surface, edx = zeta surface): surface, state, clear
pb_setup:
    push eax
    push edx
    PBM 0x1EA4, 0               ; CONSTANT_LOAD: row 0
    ; composite = identity (16 floats)
    PBM 0x0B80, 0x3F800000, 0, 0, 0, 0, 0x3F800000, 0, 0, 0, 0, 0x3F800000, 0, 0, 0, 0, 0x3F800000
    PBM 0x0200, FB_W << 16      ; SURFACE_CLIP_HORIZONTAL
    PBM 0x0204, FB_H << 16      ; SURFACE_CLIP_VERTICAL
    PBM 0x0208, 0x00000128      ; SURFACE_FORMAT: A8R8G8B8, Z24S8
    PBM 0x020C, (FB_W * 4) << 16 | (FB_W * 4)   ; SURFACE_PITCH: zeta | colour
    pop edx
    pop eax
    PBM 0x0210, eax             ; SURFACE_COLOR_OFFSET
    PBM 0x0214, edx             ; SURFACE_ZETA_OFFSET
    PBM 0x0304, 0               ; BLEND_ENABLE off
    PBM 0x030C, 0               ; DEPTH_TEST_ENABLE off
    PBM 0x032C, 0               ; STENCIL_TEST_ENABLE off
    PBM 0x0308, 0               ; CULL_FACE_ENABLE off
    PBM 0x037C, 0x1D01          ; SHADE_MODE smooth
    PBM 0x1B0C, 0               ; texture stage 0 off
    ; VERTEX_DATA_ARRAY_FORMAT: attribute 0 float4 position, 3 D3DCOLOR, the rest unused
    PBM 0x1760, 0x42, 2, 2, 0x40, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2
    PBM 0x1D90, 0xFF203040      ; COLOR_CLEAR_VALUE
    PBM 0x1D8C, 0xFFFFFF00      ; ZSTENCIL_CLEAR_VALUE
    PBM 0x1D94, 0xF3            ; CLEAR_SURFACE: colour, Z, stencil
    ret

; pb_triangles(eax = frame): two triangles from tri_verts, moved 48 px right per frame (SSE),
; through INLINE_ARRAY (5 words a vertex: x, y, z, w, colour)
pb_triangles:
    push ebx
    push esi
    cvtsi2ss xmm7, eax
    mulss xmm7, [c_f48]         ; the frame's x offset
    PBM 0x17FC, 5               ; BEGIN_END: TRIANGLES
    mov dword [edi], 0x40000000 | (30 << 18) | 0x1818   ; INLINE_ARRAY, 6 vertices x 5 words
    add edi, 4
    mov esi, tri_verts
    mov ebx, 6
.vertex:
    movss xmm0, [esi]
    addss xmm0, xmm7
    movss [edi], xmm0           ; x
    mov eax, [esi + 4]
    mov [edi + 4], eax          ; y
    mov dword [edi + 8], 0      ; z = 0.0
    mov dword [edi + 12], 0x3F800000    ; w = 1.0
    mov eax, [esi + 8]
    mov [edi + 16], eax         ; colour
    add edi, 20
    add esi, 12
    dec ebx
    jnz .vertex
    PBM 0x17FC, 0               ; BEGIN_END: end
    pop esi
    pop ebx
    ret

; ---- structured exception handling: __try/__except/__finally -----------------------------------
; Our own _except_handler3, _local_unwind2, _global_unwind2, __SEH_prolog and __SEH_epilog, in the
; shapes MSVC 7.x gives a title (the handler starts with the 24 bytes tools/recomp/seh3.py keys
; on), behaving as nxdk's lib/xboxrt/vcruntime/excpt.cpp (MIT) documents them. RtlRaiseException
; and RtlUnwind are the kernel's (src/kernel/xbox_seh.c). run.sh runs with RECOMP_SEH=1: the raise
; walks the chain, the inner frame's filter passes it on (CONTINUE_SEARCH), the global unwind runs
; the inner __finally, and the outer frame's __except block runs. The filters, the __finally
; funclet and the blocks are reached only through the scope tables, as in a title.
seh_test:
    push esi
    mov esi, [fs:0]
    mov dword [seh_fin], 0
    call seh_outer
    mov ecx, n_seh_except
    call put_kv
    mov eax, [seh_fin]
    mov ecx, n_seh_finally
    call put_kv
    xor eax, eax
    cmp esi, [fs:0]
    sete al
    mov ecx, n_seh_chain
    call put_kv
    pop esi
    ret

; __try { seh_inner(); } __except (code == 0xE0005EED) { return 9; }  return 1;
seh_outer:
    push 0x10
    push seh_scope_outer
    call seh_prolog
    mov dword [ebp - 4], 0
    call seh_inner
    mov eax, 1
    jmp seh_outer_out
seh_outer_filter:
    mov eax, [ebp - 0x14]       ; GetExceptionInformation()
    mov eax, [eax]              ; ->ExceptionRecord
    mov eax, [eax]              ; ->ExceptionCode
    cmp eax, 0xE0005EED
    sete al
    movzx eax, al
    ret
seh_outer_block:
    mov esp, [ebp - 0x18]
    mov eax, 9
seh_outer_out:
    mov dword [ebp - 4], -1
    call seh_epilog
    ret

; __try { __try { raise(0xE0005EED); } __except (CONTINUE_SEARCH) {} } __finally { seh_fin++; }
seh_inner:
    push 0x10
    push seh_scope_inner
    call seh_prolog
    mov dword [ebp - 4], 0
    mov dword [ebp - 4], 1
    push 0xE0005EED
    call seh_raise
    add esp, 4
    mov dword [ebp - 4], 0
    jmp seh_inner_after
seh_inner_filter:
    xor eax, eax
    ret
seh_inner_block:
    mov esp, [ebp - 0x18]
seh_inner_after:
    mov dword [ebp - 4], -1
    call seh_inner_finally
    mov eax, 3
    call seh_epilog
    ret
seh_inner_finally:
    inc dword [seh_fin]
    ret

; seh_raise(code): RtlRaiseException of a fresh record
seh_raise:
    push ebp
    mov ebp, esp
    sub esp, 0x50
    mov eax, [ebp + 8]
    mov [ebp - 0x50], eax       ; ExceptionCode
    xor eax, eax
    mov [ebp - 0x4C], eax       ; ExceptionFlags
    mov [ebp - 0x48], eax       ; ExceptionRecord
    mov [ebp - 0x44], eax       ; ExceptionAddress
    mov [ebp - 0x40], eax       ; NumberParameters
    lea eax, [ebp - 0x50]
    push eax
    call [K_RtlRaiseException]
    mov esp, ebp
    pop ebp
    ret

; _except_handler3(record, frame, context, dispatcher context), cdecl
seh_eh3:
    db 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x53, 0x56, 0x57, 0x55, 0xFC
    db 0x8B, 0x5D, 0x0C, 0x8B, 0x45, 0x08, 0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00
    jnz .unwinding
    mov [ebp - 8], eax          ; EXCEPTION_POINTERS
    mov eax, [ebp + 0x10]
    mov [ebp - 4], eax
    lea eax, [ebp - 8]
    mov [ebx - 4], eax          ; the frame's [ebp-14h]
    mov esi, [ebx + 0x0C]       ; try level
    mov edi, [ebx + 8]          ; scope table
.top:
    cmp esi, -1
    je .search
    lea ecx, [esi + esi * 2]
    cmp dword [edi + ecx * 4 + 4], 0
    je .next
    push esi
    push ebp
    lea ebp, [ebx + 0x10]
    call [edi + ecx * 4 + 4]    ; the filter, in the frame's ebp
    pop ebp
    pop esi
    mov ebx, [ebp + 0x0C]
    or eax, eax
    jz .next
    js .dismiss
    mov edi, [ebx + 8]
    push ebx
    call seh_global_unwind2
    add esp, 4
    lea ebp, [ebx + 0x10]
    push esi
    push ebx
    call seh_local_unwind2
    add esp, 8
    lea ecx, [esi + esi * 2]
    mov eax, [edi + ecx * 4]
    mov [ebx + 0x0C], eax
    call [edi + ecx * 4 + 8]    ; the __except block: never returns
.next:
    mov edi, [ebx + 8]
    lea ecx, [esi + esi * 2]
    mov esi, [edi + ecx * 4]
    jmp .top
.dismiss:
    xor eax, eax                ; ExceptionContinueExecution
    jmp .ret
.search:
    mov eax, 1                  ; ExceptionContinueSearch
    jmp .ret
.unwinding:
    push ebp
    lea ebp, [ebx + 0x10]
    push -1
    push ebx
    call seh_local_unwind2
    add esp, 8
    pop ebp
    mov eax, 1
.ret:
    pop ebp
    pop edi
    pop esi
    pop ebx
    mov esp, ebp
    pop ebp
    ret

; _local_unwind2(frame, stop level), cdecl: the __finally blocks above stop
seh_local_unwind2:
    push ebx
    push esi
    push edi
    push ebp
    mov ebx, [esp + 0x14]
    lea ebp, [ebx + 0x10]
.top:
    mov esi, [ebx + 0x0C]
    cmp esi, -1
    je .done
    mov edx, [esp + 0x18]
    cmp edx, -1
    je .go
    cmp esi, edx
    jle .done
.go:
    mov edi, [ebx + 8]
    lea ecx, [esi + esi * 2]
    mov eax, [edi + ecx * 4]
    mov [ebx + 0x0C], eax
    cmp dword [edi + ecx * 4 + 4], 0
    jne .top
    push ebx
    call [edi + ecx * 4 + 8]    ; a __finally funclet
    pop ebx
    jmp .top
.done:
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret

; _global_unwind2(frame), cdecl
seh_global_unwind2:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    push ebp
    push 0
    push 0
    push .back
    push dword [ebp + 8]
    call [K_RtlUnwind]
.back:
    pop ebp
    pop edi
    pop esi
    pop ebx
    mov esp, ebp
    pop ebp
    ret

; __SEH_prolog: push <locals>, push <scope table>, call
seh_prolog:
    push seh_eh3
    mov eax, [fs:0]
    push eax
    mov eax, [esp + 0x10]
    mov [esp + 0x10], ebp
    lea ebp, [esp + 0x10]
    sub esp, eax
    push ebx
    push esi
    push edi
    mov eax, [ebp - 8]
    mov [ebp - 0x18], esp
    push eax
    mov eax, [ebp - 4]
    mov dword [ebp - 4], -1
    mov [ebp - 8], eax
    lea eax, [ebp - 0x10]
    mov [fs:0], eax
    ret

seh_epilog:
    mov ecx, [ebp - 0x10]
    mov [fs:0], ecx
    pop ecx
    pop edi
    pop esi
    pop ebx
    leave
    push ecx
    ret

; ---- the result file ---------------------------------------------------------------------------
; put_str(esi = zero-terminated string): append to out_buf
put_str:
    push edi
    mov edi, [out_pos]
.copy:
    lodsb
    test al, al
    jz .end
    mov [edi], al
    inc edi
    jmp .copy
.end:
    mov [out_pos], edi
    pop edi
    ret

; put_hex(eax): eight lower-case hex digits
put_hex:
    push ebx
    push edi
    mov edi, [out_pos]
    mov ecx, 8
.digit:
    rol eax, 4
    mov ebx, eax
    and ebx, 15
    mov dl, [hex_digits + ebx]
    mov [edi], dl
    inc edi
    dec ecx
    jnz .digit
    mov [out_pos], edi
    pop edi
    pop ebx
    ret

; put_kv(eax = value, ecx = name): "name 0xVVVVVVVV\n"
put_kv:
    push esi
    push eax
    mov esi, ecx
    call put_str
    mov esi, s_sep
    call put_str
    pop eax
    call put_hex
    mov esi, s_nl
    call put_str
    pop esi
    ret

put_header:
    push esi
    mov dword [out_pos], out_buf
    mov esi, s_header
    call put_str
    pop esi
    ret

; open(ecx = ANSI_STRING, edx = create disposition, eax = create options) -> eax = status,
; the handle in [file_handle]
nt_open:
    mov [oa_name], ecx
    push eax                    ; CreateOptions
    push edx                    ; CreateDisposition
    push 0                      ; ShareAccess
    push 0x80                   ; FileAttributes: normal
    push 0                      ; AllocationSize
    push io_status              ; IoStatusBlock
    push obj_attr               ; ObjectAttributes
    push 0xC0100000             ; GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE
    push file_handle            ; FileHandle
    call [K_NtCreateFile]
    ret

write_result:
    push ebx
    ; the TDATA directory (FILE_OPEN_IF, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT)
    mov ecx, as_dir
    mov edx, 3
    mov eax, 0x21
    call nt_open
    test eax, eax
    jnz .fail
    push dword [file_handle]
    call [K_NtClose]
    ; the file (FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT)
    mov ecx, as_file
    mov edx, 5
    mov eax, 0x60
    call nt_open
    test eax, eax
    jnz .fail
    mov ebx, [out_pos]
    sub ebx, out_buf
    push 0                      ; ByteOffset
    push ebx                    ; Length
    push out_buf                ; Buffer
    push io_status              ; IoStatusBlock
    push 0                      ; ApcContext
    push 0                      ; ApcRoutine
    push 0                      ; Event
    push dword [file_handle]    ; FileHandle
    call [K_NtWriteFile]
    test eax, eax
    jnz .fail
    push dword [file_handle]
    call [K_NtClose]
    pop ebx
    ret
.fail:
    push s_write_failed
    call [K_DbgPrint]
    add esp, 4
    pop ebx
    ret

; ---- read-only data ----------------------------------------------------------------------------
section .rdata start=0x8000 vstart=0x18000

; The kernel thunk table (0x80000000 | ordinal; zero-terminated). mkxbe.py points the header's
; KernelImageThunkAddress here.
kthunk:
K_DbgPrint:                 dd 0x80000000 | 8
K_HalReturnToFirmware:      dd 0x80000000 | 49
K_KeDelayExecutionThread:   dd 0x80000000 | 99
K_KeQueryPerformanceCounter: dd 0x80000000 | 126
K_KeTickCount:              dd 0x80000000 | 156
K_MmAllocateContiguousMemory: dd 0x80000000 | 165
K_MmGetPhysicalAddress:     dd 0x80000000 | 173
K_NtClose:                  dd 0x80000000 | 187
K_NtCreateFile:             dd 0x80000000 | 190
K_NtWaitForSingleObject:    dd 0x80000000 | 233
K_NtWriteFile:              dd 0x80000000 | 236
K_PsCreateSystemThreadEx:   dd 0x80000000 | 255
K_PsTerminateSystemThread:  dd 0x80000000 | 258
K_RtlRaiseException:        dd 0x80000000 | 302
K_RtlUnwind:                dd 0x80000000 | 312
                            dd 0

jt_classify:    dd classify.c0, classify.c1, classify.c2, classify.c3, classify.c4, classify.c5
op_table:       dd op_add, op_mul, op_sub

; two triangles: x, y (floats), colour; clockwise in screen space
tri_verts:
    dd 80.0,  80.0,  0xFFE03020
    dd 300.0, 120.0, 0xFFE03020
    dd 120.0, 380.0, 0xFF20C040
    dd 320.0, 200.0, 0xFF2040E0
    dd 560.0, 260.0, 0xFF2040E0
    dd 360.0, 420.0, 0xFFE0E0E0

align 4
c_two:          dd 2
c_three:        dd 3
c_thousand:     dd 1000
c_f1_5:         dd 1.5
c_f2_25:        dd 2.25
c_f2_5:         dd 2.5
c_f48:          dd 48.0
c_vec_a:        dd 1.5, -2.0, 0.25, 1024.0
c_vec_b:        dd 3.0, 0.5, -8.0, 0.125
delay_1ms:      dd -10000, -1       ; a relative interval of 1 ms (100 ns units)

hex_digits:     db "0123456789abcdef"
s_hello:        db "stubgame: main thread started", 10, 0
s_bye:          db "stubgame: done", 10, 0
s_write_failed: db "stubgame: could not write the result file", 10, 0
s_header:       db "antbox stub game 1", 10, 0
s_end:          db "end", 10, 0
s_sep:          db " 0x", 0
s_nl:           db 10, 0
n_ctx1:         db "main_ctx1", 0
n_ctx2:         db "main_ctx2", 0
n_lcg:          db "int_lcg", 0
n_mul_lo:       db "int_mul64_lo", 0
n_mul_hi:       db "int_mul64_hi", 0
n_idiv_q:       db "int_idiv_q", 0
n_idiv_r:       db "int_idiv_r", 0
n_sar:          db "int_sar", 0
n_bsr:          db "int_bsr", 0
n_x87_sqrt2:    db "x87_sqrt2_f32", 0
n_x87_third_lo: db "x87_third_f64_lo", 0
n_x87_third_hi: db "x87_third_f64_hi", 0
n_x87_pi:       db "x87_pi_x1000", 0
n_x87_cmp:      db "x87_fcomip_above", 0
n_sse_madd:     db "sse_mul_add", 0
n_sse_div:      db "sse_sqrt_div", 0
n_sse_cvt:      db "sse_cvttss2si", 0
n_sse_mulps:    db "sse_mulps_xor", 0
n_switch:       db "switch_table", 0
n_fnptr:        db "fn_pointers", 0
n_thread_create: db "thread_create_status", 0
n_thread_wait:  db "thread_wait_status", 0
n_thread_sum:   db "thread_worker_sum", 0
n_contig:       db "gpu_contiguous_alloc", 0
n_phys:         db "gpu_physical_address", 0
n_gpu_kicks:    db "gpu_kicks_consumed", 0
n_gpu_words:    db "gpu_pushbuffer_words", 0
n_perf:         db "perf_counter_advanced", 0
n_tick:         db "tick_count_not_backwards", 0
n_seh_except:   db "seh_except_block", 0
n_seh_finally:  db "seh_finally_ran", 0
n_seh_chain:    db "seh_chain_restored", 0

; SEH scope tables: {enclosing level, filter (0: __finally), handler}
align 4
seh_scope_outer: dd -1, seh_outer_filter, seh_outer_block
seh_scope_inner: dd -1, 0, seh_inner_finally
                 dd 0, seh_inner_filter, seh_inner_block

; ANSI_STRINGs: Length, MaximumLength, Buffer
as_dir:         dw p_dir_end - p_dir, p_dir_end - p_dir
                dd p_dir
as_file:        dw p_file_end - p_file, p_file_end - p_file
                dd p_file
p_dir:          db "\Device\Harddisk0\Partition1\TDATA"
p_dir_end:
p_file:         db "\Device\Harddisk0\Partition1\TDATA\stub_result.txt"
p_file_end:

; ---- writable data -------------------------------------------------------------------------------
section .data start=0xA000 vstart=0x1A000

main_handle:    dd 0
worker_handle:  dd 0
worker_out:     dd 0
file_handle:    dd 0
io_status:      dd 0, 0
obj_attr:       dd 0                ; RootDirectory
oa_name:        dd 0                ; ObjectName
                dd 0x40             ; Attributes: OBJ_CASE_INSENSITIVE
t0_lo:          dd 0
t0_hi:          dd 0
tick0:          dd 0
f_out:          dd 0
i_out:          dd 0
align 8
d_out:          dq 0
v_out:          dd 0, 0, 0, 0
pb_va:          dd 0
fb0_va:         dd 0
fb1_va:         dd 0
zeta_va:        dd 0
fb0_pa:         dd 0
fb1_pa:         dd 0
zeta_pa:        dd 0
seh_fin:        dd 0
out_pos:        dd 0
out_buf:        times 2048 db 0
