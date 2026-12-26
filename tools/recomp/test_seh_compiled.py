"""Guest __try/__except/__finally, translated, compiled and run end to end.

The guest is our own x86 (assembled here with nasm), in the shapes MSVC 7.x
gives an XDK title: __SEH_prolog/__SEH_epilog frames and an inline one,
scope tables, and an _except_handler3 / _local_unwind2 / _global_unwind2 that
behave as nxdk's lib/xboxrt/vcruntime/excpt.cpp (MIT) documents them, with
_except_handler3's first 24 bytes exactly the ones tools/recomp/seh3.py keys
on. RtlRaiseException and RtlUnwind are the kernel's: src/kernel/xbox_seh.c,
compiled with the translated code, behind the same thunk calls a title makes.

Cases (the guest returns a value; FIN counts __finally blocks that ran):
  t1  raise in __try, filter EXECUTE_HANDLER: the __except block runs (7)
  t2  raise two frames down; the inner frame's filter says CONTINUE_SEARCH,
      the outer one's EXECUTE_HANDLER: the inner __finally runs on the global
      unwind, then the outer __except block (9, FIN +1)
  t3  filter CONTINUE_EXECUTION: the raise returns (0x155)
  t4  __finally on the normal path (4, FIN +10)
  t5  __finally (level 1) inside __except (level 0) in one function: the
      local unwind runs the __finally, then the block (5, FIN +100)
  t6  an inline registration (push -1 / push table / push handler) (6)
  t7  nothing handles it: the raise returns, logged (0x55)
  t8  as t1, with the __except block a function of its own (the analysis
      splits there in real titles): resumed by tail call (8)
and with RECOMP_SEH unset (C++ throws only), t1 is not dispatched (1).
With RECOMP_SEH=2 (Linux x86-64), host faults of the lifted code:
  t9  a read of an inaccessible guest page in __try: the filter sees
      STATUS_ACCESS_VIOLATION, read, the address; the block runs (9)
  t10 the filter commits the page and continues: the load runs again (0x1234)
  t11 nothing wants it: the fault reaches the title's handler, as before

Without the lifter's EH3 anchors (seh3.py off) _except_handler3's jump into
a block has nowhere to land: t1 never comes back 7 (it hangs in the handler's
loop) -- checked too, so this test fails without the lift.
"""
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import pytest

from . import config
from . import seh3
from .translator import FunctionTranslator

_ROOT = Path(__file__).resolve().parents[2]
_RUNTIME = _ROOT / "templates" / "runtime"
_KERNEL = _ROOT / "src" / "kernel"

BASE = 0x10000
SYMTAB = 0x1F000

_ASM = r"""
bits 32
org 0x10000

%define RAISE_SLOT THUNK_RAISE
%define UNWIND_SLOT THUNK_UNWIND

; ---- the CRT side --------------------------------------------------------
EH3:    ; _except_handler3(record, frame, context, dispatcher context), cdecl
    db 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x53, 0x56, 0x57, 0x55, 0xFC
    db 0x8B, 0x5D, 0x0C, 0x8B, 0x45, 0x08, 0xF7, 0x40, 0x04, 0x06, 0x00, 0x00, 0x00
    jnz .unwinding
    mov [ebp-8], eax            ; EXCEPTION_POINTERS.ExceptionRecord
    mov eax, [ebp+10h]
    mov [ebp-4], eax            ; .ContextRecord
    lea eax, [ebp-8]
    mov [ebx-4], eax            ; GetExceptionInformation(): the frame's [ebp-14h]
    mov esi, [ebx+0Ch]          ; try level
    mov edi, [ebx+8]            ; scope table
.top:
    cmp esi, -1
    je .search
    lea ecx, [esi+esi*2]
    cmp dword [edi+ecx*4+4], 0
    je .next                    ; a __finally: nothing to evaluate
    push esi
    push ebp
    lea ebp, [ebx+10h]
    call dword [edi+ecx*4+4]    ; the filter, in the frame's ebp
    pop ebp
    pop esi
    mov ebx, [ebp+0Ch]
    or eax, eax
    jz .next
    js .dismiss
    mov edi, [ebx+8]
    push ebx
    call GLOBAL_UNWIND2
    add esp, 4
    lea ebp, [ebx+10h]
    push esi
    push ebx
    call LOCAL_UNWIND2
    add esp, 8
    lea ecx, [esi+esi*2]
    mov eax, [edi+ecx*4]
    mov [ebx+0Ch], eax          ; the enclosing level
    call dword [edi+ecx*4+8]    ; the __except block: never returns
.next:
    mov edi, [ebx+8]
    lea ecx, [esi+esi*2]
    mov esi, [edi+ecx*4]
    jmp .top
.dismiss:
    mov eax, 0                  ; ExceptionContinueExecution
    jmp .ret
.search:
    mov eax, 1                  ; ExceptionContinueSearch
    jmp .ret
.unwinding:
    push ebp
    lea ebp, [ebx+10h]
    push -1
    push ebx
    call LOCAL_UNWIND2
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
EH3_END:

LOCAL_UNWIND2:  ; (frame, stop level), cdecl: run the __finally blocks above stop
    push ebx
    push esi
    push edi
    push ebp
    mov ebx, [esp+14h]
    lea ebp, [ebx+10h]
.lu_top:
    mov esi, [ebx+0Ch]
    cmp esi, -1
    je .lu_done
    mov edx, [esp+18h]
    cmp edx, -1
    je .lu_go
    cmp esi, edx
    jle .lu_done
.lu_go:
    mov edi, [ebx+8]
    lea ecx, [esi+esi*2]
    mov eax, [edi+ecx*4]
    mov [ebx+0Ch], eax
    cmp dword [edi+ecx*4+4], 0
    jne .lu_top
    push ebx
    call dword [edi+ecx*4+8]    ; a __finally funclet
    pop ebx
    jmp .lu_top
.lu_done:
    pop ebp
    pop edi
    pop esi
    pop ebx
    ret
LOCAL_UNWIND2_END:

GLOBAL_UNWIND2: ; (frame), cdecl: RtlUnwind(frame, ...)
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    push ebp
    push 0
    push 0
    push .gu_ret
    push dword [ebp+8]
    call dword [UNWIND_SLOT]
.gu_ret:
    pop ebp
    pop edi
    pop esi
    pop ebx
    mov esp, ebp
    pop ebp
    ret
GLOBAL_UNWIND2_END:

SEH_PROLOG:     ; push <locals>, push <scope table>, call: the EH3 frame
    push EH3
    mov eax, [fs:0]
    push eax
    mov eax, [esp+10h]
    mov [esp+10h], ebp
    lea ebp, [esp+10h]
    sub esp, eax
    push ebx
    push esi
    push edi
    mov eax, [ebp-8]
    mov [ebp-18h], esp
    push eax
    mov eax, [ebp-4]
    mov dword [ebp-4], -1
    mov [ebp-8], eax
    lea eax, [ebp-10h]
    mov [fs:0], eax
    ret
SEH_PROLOG_END:

SEH_EPILOG:
    mov ecx, [ebp-10h]
    mov [fs:0], ecx
    pop ecx
    pop edi
    pop esi
    pop ebx
    leave
    push ecx
    ret
SEH_EPILOG_END:

RAISER:         ; (code), cdecl: RtlRaiseException of a fresh record; 55h after
    push ebp
    mov ebp, esp
    sub esp, 50h
    mov eax, [ebp+8]
    mov [ebp-50h], eax
    xor eax, eax
    mov [ebp-4Ch], eax
    mov [ebp-48h], eax
    mov [ebp-44h], eax
    mov [ebp-40h], eax
    lea eax, [ebp-50h]
    push eax
    call dword [RAISE_SLOT]
    mov eax, 55h
    mov esp, ebp
    pop ebp
    ret
RAISER_END:

; ---- t1: __except in the same function --------------------------------------
T1:
    push 10h
    push SCOPE_T1
    call SEH_PROLOG
    mov dword [ebp-4], 0
    push 0E0000001h
    call RAISER
    add esp, 4
    mov eax, 1
    jmp T1_OUT
T1_FILT:
    mov eax, [ebp-14h]
    mov eax, [eax]
    mov eax, [eax]
    cmp eax, 0E0000001h
    jne T1_NO
    mov eax, 1
    ret
T1_NO:
    xor eax, eax
    ret
T1_BLK:
    mov esp, [ebp-18h]
    mov eax, 7
T1_OUT:
    mov dword [ebp-4], -1
    call SEH_EPILOG
    ret
T1_END:

; ---- t2: an outer frame catches what an inner one passes on -------------
T2:
    push 10h
    push SCOPE_T2
    call SEH_PROLOG
    mov dword [ebp-4], 0
    call T2I
    mov eax, 1
    jmp T2_OUT
T2_FILT:
    mov eax, 1
    ret
T2_BLK:
    mov esp, [ebp-18h]
    mov eax, 9
T2_OUT:
    mov dword [ebp-4], -1
    call SEH_EPILOG
    ret
T2_END:

T2I:
    push 10h
    push SCOPE_T2I
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov dword [ebp-4], 1
    push 0E0000002h
    call RAISER
    add esp, 4
    mov dword [ebp-4], 0
    jmp T2I_AFTER
T2I_FILT:
    xor eax, eax
    ret
T2I_BLK:
    mov esp, [ebp-18h]
T2I_AFTER:
    mov dword [ebp-4], -1
    call T2I_FIN
    mov eax, 3
    call SEH_EPILOG
    ret
T2I_FIN:
    inc dword [FIN_COUNT]
    ret
T2I_END:

; ---- t3: CONTINUE_EXECUTION ---------------------------------------------
T3:
    push 10h
    push SCOPE_T3
    call SEH_PROLOG
    mov dword [ebp-4], 0
    push 0E0000003h
    call RAISER
    add esp, 4
    add eax, 100h
    mov dword [ebp-4], -1
    jmp T3_OUT
T3_FILT:
    or eax, -1
    ret
T3_BLK:
    mov esp, [ebp-18h]
    mov eax, 2
T3_OUT:
    call SEH_EPILOG
    ret
T3_END:

; ---- t4: __finally on the normal path -----------------------------------
T4:
    push 10h
    push SCOPE_T4
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov eax, 4
    mov [ebp-1Ch], eax
    mov dword [ebp-4], -1
    call T4_FIN
    mov eax, [ebp-1Ch]
    call SEH_EPILOG
    ret
T4_FIN:
    add dword [FIN_COUNT], 10
    ret
T4_END:

; ---- t5: __finally inside __except, one function ------------------------
T5:
    push 10h
    push SCOPE_T5
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov dword [ebp-4], 1
    push 0E0000005h
    call RAISER
    add esp, 4
    mov dword [ebp-4], 0
    call T5_FIN
    mov eax, 1
    jmp T5_OUT
T5_FIN:
    add dword [FIN_COUNT], 100
    ret
T5_FILT:
    mov eax, 1
    ret
T5_BLK:
    mov esp, [ebp-18h]
    mov eax, 5
T5_OUT:
    mov dword [ebp-4], -1
    call SEH_EPILOG
    ret
T5_END:

; ---- t6: an inline registration ----------------------------------------
T6:
    push ebp
    mov ebp, esp
    push -1
    push SCOPE_T6
    push EH3
    mov eax, [fs:0]
    push eax
    mov [fs:0], esp
    sub esp, 8
    push ebx
    push esi
    push edi
    mov [ebp-18h], esp
    mov dword [ebp-4], 0
    push 0E0000006h
    call RAISER
    add esp, 4
    mov eax, 1
    jmp T6_OUT
T6_FILT:
    mov eax, 1
    ret
T6_BLK:
    mov esp, [ebp-18h]
    mov eax, 6
T6_OUT:
    mov dword [ebp-4], -1
    mov ecx, [ebp-10h]
    mov [fs:0], ecx
    pop edi
    pop esi
    pop ebx
    mov esp, ebp
    pop ebp
    ret
T6_END:

; ---- t7: nothing handles it ----------------------------------------------
T7:
    push 10h
    push SCOPE_T7
    call SEH_PROLOG
    mov dword [ebp-4], 0
    push 0E0000007h
    call RAISER
    add esp, 4
    mov dword [ebp-4], -1
    jmp SEH7_OUT
SEH7_FILT:
    xor eax, eax
    ret
SEH7_BLK:
    mov esp, [ebp-18h]
    mov eax, 2
SEH7_OUT:
    call SEH_EPILOG
    ret
SEH7_END:

; ---- t8: the __except block a function of its own -------------------------
T8:
    push 10h
    push SCOPE_T8
    call SEH_PROLOG
    mov dword [ebp-4], 0
    push 0E0000008h
    call RAISER
    add esp, 4
    mov eax, 1
    jmp T8_OUT
T8_FILT:
    mov eax, 1
    ret
T8_BLK:
    mov esp, [ebp-18h]
    mov eax, 8
T8_OUT:
    mov dword [ebp-4], -1
    call SEH_EPILOG
    ret
T8_END:

; ---- t9..t11: host faults in __try (RECOMP_SEH=2) ----------------------------
T9:     ; an access violation the filter recognises: the block runs (9)
    push 10h
    push SCOPE_T9
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov eax, [40000h]           ; the guest page there is inaccessible
    mov eax, 1
    jmp T9_OUT
T9_FILT:
    mov eax, [ebp-14h]
    mov eax, [eax]              ; the record
    cmp dword [eax], 0C0000005h
    jne T9_NO
    cmp dword [eax+14h], 0      ; ExceptionInformation[0]: a read
    jne T9_NO
    cmp dword [eax+18h], 40000h ; [1]: the address
    jne T9_NO
    mov eax, 1
    ret
T9_NO:
    xor eax, eax
    ret
T9_BLK:
    mov esp, [ebp-18h]
    mov eax, 9
T9_OUT:
    mov dword [ebp-4], -1
    call SEH_EPILOG
    ret
T9_END:

T10:    ; the filter commits the page and continues: the load runs again
    push 10h
    push SCOPE_T10
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov eax, [41000h]
    mov dword [ebp-4], -1
    jmp T10_OUT
T10_FILT:
    call dword [THUNK_COMMIT]
    or eax, -1
    ret
T10_BLK:
    mov esp, [ebp-18h]
    mov eax, 2
T10_OUT:
    call SEH_EPILOG
    ret
T10_END:

T11:    ; nobody wants it: the fault goes down the chain as before
    push 10h
    push SCOPE_T11
    call SEH_PROLOG
    mov dword [ebp-4], 0
    mov eax, [42000h]
    mov dword [ebp-4], -1
    jmp T11_OUT
T11_FILT:
    xor eax, eax
    ret
T11_BLK:
    mov esp, [ebp-18h]
    mov eax, 2
T11_OUT:
    call SEH_EPILOG
    ret
T11_END:

; ---- data ------------------------------------------------------------------
align 4
SCOPE_T1:  dd -1, T1_FILT, T1_BLK
SCOPE_T2:  dd -1, T2_FILT, T2_BLK
SCOPE_T2I: dd -1, 0, T2I_FIN
           dd 0, T2I_FILT, T2I_BLK
SCOPE_T3:  dd -1, T3_FILT, T3_BLK
SCOPE_T4:  dd -1, 0, T4_FIN
SCOPE_T5:  dd -1, T5_FILT, T5_BLK
           dd 0, 0, T5_FIN
SCOPE_T6:  dd -1, T6_FILT, T6_BLK
SCOPE_T7:  dd -1, SEH7_FILT, SEH7_BLK
SCOPE_T8:  dd -1, T8_FILT, T8_BLK
SCOPE_T9:  dd -1, T9_FILT, T9_BLK
SCOPE_T10: dd -1, T10_FILT, T10_BLK
SCOPE_T11: dd -1, T11_FILT, T11_BLK
THUNK_COMMIT: dd 0FE000999h
THUNK_RAISE:  dd 0FE000302h
THUNK_UNWIND: dd 0FE000312h
FIN_COUNT:    dd 0

times 0xF000 - ($ - $$) db 0xCC
SYMS:
    dd EH3, EH3_END, LOCAL_UNWIND2, LOCAL_UNWIND2_END
    dd GLOBAL_UNWIND2, GLOBAL_UNWIND2_END, SEH_PROLOG, SEH_PROLOG_END
    dd SEH_EPILOG, SEH_EPILOG_END, RAISER, RAISER_END
    dd T1, T1_END, T1_FILT, T1_BLK
    dd T2, T2_END, T2_FILT, T2_BLK
    dd T2I, T2I_END, T2I_FILT, T2I_BLK, T2I_FIN
    dd T3, T3_END, T3_FILT, T3_BLK
    dd T4, T4_END, T4_FIN
    dd T5, T5_END, T5_FIN, T5_FILT, T5_BLK
    dd T6, T6_END, T6_FILT, T6_BLK
    dd T7, SEH7_END, SEH7_FILT, SEH7_BLK
    dd T8, T8_END, T8_FILT, T8_BLK, T8_OUT
    dd FIN_COUNT
    dd T9, T9_END, T9_FILT, T9_BLK
    dd T10, T10_END, T10_FILT, T10_BLK
    dd T11, T11_END, T11_FILT, T11_BLK
"""

_SYMS = ("EH3 EH3_END LU LU_END GU GU_END PROLOG PROLOG_END EPILOG EPILOG_END "
         "RAISER RAISER_END "
         "T1 T1_END T1_FILT T1_BLK T2 T2_END T2_FILT T2_BLK "
         "T2I T2I_END T2I_FILT T2I_BLK T2I_FIN T3 T3_END T3_FILT T3_BLK "
         "T4 T4_END T4_FIN T5 T5_END T5_FIN T5_FILT T5_BLK "
         "T6 T6_END T6_FILT T6_BLK T7 SEH7_END SEH7_FILT SEH7_BLK "
         "T8 T8_END T8_FILT T8_BLK T8_OUT FIN "
         "T9 T9_END T9_FILT T9_BLK T10 T10_END T10_FILT T10_BLK "
         "T11 T11_END T11_FILT T11_BLK").split()


def _assemble(temp):
    nasm = shutil.which("nasm")
    if not nasm:
        pytest.skip("nasm unavailable")
    src, out = Path(temp) / "seh.asm", Path(temp) / "seh.bin"
    src.write_text(_ASM)
    done = subprocess.run([nasm, "-f", "bin", str(src), "-o", str(out)],
                          capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    image = out.read_bytes()
    off = SYMTAB - BASE
    vals = struct.unpack_from(f"<{len(_SYMS)}I", image, off)
    return image, dict(zip(_SYMS, vals))


def _db(s):
    """The function database a real analysis gives such code: every filter,
    __finally funclet and call target a function; each test function's range
    covering its funclets and blocks (as in the titles), except t8, split at
    its filter with the block a function of its own (and the code after it,
    which the function jumps to, another)."""
    spans = [("EH3", "EH3_END"), ("LU", "LU_END"), ("GU", "GU_END"),
             ("PROLOG", "PROLOG_END"), ("EPILOG", "EPILOG_END"),
             ("RAISER", "RAISER_END"),
             ("T1", "T1_END"), ("T1_FILT", "T1_BLK"),
             ("T2", "T2_END"), ("T2_FILT", "T2_BLK"),
             ("T2I", "T2I_END"), ("T2I_FILT", "T2I_BLK"), ("T2I_FIN", "T2I_END"),
             ("T3", "T3_END"), ("T3_FILT", "T3_BLK"),
             ("T4", "T4_END"), ("T4_FIN", "T4_END"),
             ("T5", "T5_END"), ("T5_FIN", "T5_FILT"), ("T5_FILT", "T5_BLK"),
             ("T6", "T6_END"), ("T6_FILT", "T6_BLK"),
             ("T7", "SEH7_END"), ("SEH7_FILT", "SEH7_BLK"),
             ("T8", "T8_FILT"), ("T8_FILT", "T8_BLK"), ("T8_BLK", "T8_OUT"),
             ("T8_OUT", "T8_END"),
             ("T9", "T9_END"), ("T9_FILT", "T9_BLK"),
             ("T10", "T10_END"), ("T10_FILT", "T10_BLK"),
             ("T11", "T11_END"), ("T11_FILT", "T11_BLK")]
    db = {}
    for a, b in spans:
        start, end = s[a], s[b]
        db[start] = {"start": hex(start), "end": end, "_addr": start, "size": end - start}
    return db


def _anchor_block():
    """recomp_seh_anchor / recomp_eh_anchor / recomp_eh_continue, verbatim."""
    text = (_KERNEL / "xbox_memory_layout.c").read_text()
    start = text.index("#define RECOMP_EH_ANCHORS")
    end = text.index("/* Watchdog: dump the guest call stack")
    return text[start:end]


_HARNESS = r'''
#define RECOMP_GENERATED_CODE
%(reg_locals)s
#include "recomp_types.h"
#include "xbox_seh.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp, g_eflags;
RECOMP_TLS uint32_t g_fs_base = 0x8000;
ptrdiff_t g_xbox_mem_offset;
uint32_t g_xbox_code_lo, g_xbox_code_hi;
RECOMP_TLS uint32_t g_icall_ring[ICALL_TRACE_SIZE];
RECOMP_TLS uint64_t g_icall_ring_count;
RECOMP_TLS int g_df;
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
static uint8_t *guest;
void recomp_unimpl(const char *t, uint32_t va) { (void)t; (void)va; }
static int failed_icalls;
void recomp_icall_fail_log(uint32_t va) { (void)va; failed_icalls++; }
void recomp_icall_not_code_log(uint32_t va) { (void)va; failed_icalls++; }
void recomp_icall_trace_publish(void) {}
%(protos)s
%(anchors)s
%(code)s
static const struct { uint32_t va; recomp_func_t fn; } table[] = { %(table)s };
recomp_func_t recomp_lookup(uint32_t va) {
    size_t i;
    for (i = 0; i < sizeof table / sizeof table[0]; i++)
        if (table[i].va == va) return table[i].fn;
    return 0;
}
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return 0; }
/* The kernel thunks, as kernel_thunk_dispatch and the bridges run them
 * (kernel_bridge.c): the return address the call pushed comes off, then the
 * stdcall arguments. */
static void k_raise(void) {
    uint32_t rec;
    g_esp += 4; rec = MEM32(g_esp);
    if (rec && xbox_SehWantsDispatch(MEM32(rec)))
        xbox_SehRaise(rec, MEM32(g_esp - 4), g_esp + 4);
    g_esp += 4; g_eax = 0;
}
static void k_unwind(void) {
    g_esp += 4;
    xbox_SehUnwind(MEM32(g_esp), MEM32(g_esp + 8), MEM32(g_esp - 4));
    g_esp += 16;
}
/* A filter's way to commit t10's page (the guest has no mprotect). */
static void k_commit(void) {
    mprotect(guest + 0x41000, 0x1000, PROT_READ | PROT_WRITE);
    MEM32(0x41000) = 0x1234u;
    g_esp += 4;
}
/* The title's SIGSEGV handler, as a game's main.c has it: what the SEH
 * path does not take is a crash. */
static void on_fault(int sig, siginfo_t *si, void *uc) {
    if (xbox_SehPosixFault(sig, si, uc))
        return;
    printf("down the chain: %%p\n", si->si_addr);
    fflush(stdout);
    _exit(3);
}
recomp_func_t recomp_lookup_kernel(uint32_t va) {
    if (va == 0xFE000999u) return k_commit;
    if (va == 0xFE000302u) return k_raise;
    if (va == 0xFE000312u) return k_unwind;
    return 0;
}
static void run(const char *name, recomp_func_t fn) {
    uint32_t fin0 = MEM32(%(fin)su);
    g_esp = 0x30000; g_ebp = 0x12345678u; g_seh_ebp = g_ebp;
    g_ebx = 0xB0B0u; g_esi = 0x5151u; g_edi = 0xD1D1u;
    MEM32(g_fs_base) = 0xFFFFFFFFu;
    g_esp -= 4; MEM32(g_esp) = 0xAAAAu;      /* the test's return address */
    fn();
    printf("%%s eax=%%x fin=%%u fs0=%%x esp=%%x ebx=%%x esi=%%x edi=%%x icallfail=%%d\n",
           name, g_eax, MEM32(%(fin)su) - fin0, MEM32(g_fs_base), g_esp,
           g_ebx, g_esi, g_edi, failed_icalls);
    failed_icalls = 0;
}
int main(int argc, char **argv) {
    XboxSehStats st;
    guest = mmap(NULL, 0x50000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(guest + 0x40000, 0x3000, PROT_NONE);   /* t9..t11's pages */
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    memcpy(guest + %(base)su, image, sizeof image);
    if (argc > 1 && !strcmp(argv[1], "faults")) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &sa, NULL);
        xbox_SehConfigure(2, 1);
        run("t9", %(t9)s);
        run("t10", %(t10)s);
        xbox_SehStats(&st, 0);
        printf("stats host_faults=%%u\n", st.host_faults);
        fflush(stdout);
        run("t11", %(t11)s);         /* ends in on_fault */
        return 1;
    }
    if (argc > 1) {                 /* one case: "default" (RECOMP_SEH unset) or "t1" */
        xbox_SehConfigure(strcmp(argv[1], "default") ? 1 : 0, 1);
        run("t1", %(t1)s);
        return 0;
    }
    xbox_SehConfigure(1, 1);
%(runs)s
    xbox_SehStats(&st, 0);
    printf("stats raises=%%u handled=%%u unhandled=%%u unwinds=%%u\n",
           st.raises, st.handled, st.unhandled, st.unwinds);
    return 0;
}
'''

_EXPECT = {"t1": (0x7, 0), "t2": (0x9, 1), "t3": (0x155, 0), "t4": (0x4, 10),
           "t5": (0x5, 100), "t6": (0x6, 0), "t7": (0x55, 0), "t8": (0x8, 0)}


def _build_and_run(reg_locals, temp, with_seh3=True, arg=None, timeout=60,
                   faults=False, expect_rc=0):
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("C compiler unavailable")
    image, s = _assemble(temp)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="seh-compiled")
    db = _db(s)
    translator = FunctionTranslator(image, db, seh_prolog=s["PROLOG"],
                                    seh_epilog=s["EPILOG"])
    translator.reg_locals = reg_locals
    if not with_seh3:
        translator._eh3_handlers = frozenset()
    code = "\n".join(translator.translate_function(a, db[a]) for a in sorted(db))
    names = sorted(set(re.findall(r"\bsub_[0-9A-F]{8}\b", code)))
    protos = "\n".join(f"void {n}(void);" for n in names)
    table = ", ".join(f"{{ 0x{a:08X}u, sub_{a:08X} }}" for a in sorted(db))
    image_c = "static const uint8_t image[] = {" + ",".join(str(b) for b in image) + "};"
    runs = "\n".join(f'    run("{t}", sub_{s[t.upper()]:08X});' for t in sorted(_EXPECT))
    source = _HARNESS % {"protos": protos + "\n" + image_c, "anchors": _anchor_block(),
                         "code": code, "table": table, "fin": f"0x{s['FIN']:08X}",
                         "base": f"0x{BASE:X}", "runs": runs,
                         "t1": f"sub_{s['T1']:08X}",
                         "t9": f"sub_{s['T9']:08X}", "t10": f"sub_{s['T10']:08X}",
                         "t11": f"sub_{s['T11']:08X}",
                         "reg_locals": "#define RECOMP_REG_LOCALS" if reg_locals else ""}
    path = Path(temp) / "t.c"
    path.write_text(source)
    exe = Path(temp) / ("t.exe" if os.name == "nt" else "t")
    built = subprocess.run([cc, "-w", "-O2", "-I", str(_RUNTIME), "-I", str(_KERNEL),
                            "-DXBOX_SEH_STANDALONE"]
                           + ([] if faults else ["-DXBOX_SEH_NO_FAULTS"])
                           + ["-rdynamic", str(path), str(_KERNEL / "xbox_seh.c"),
                              "-o", str(exe), "-lm", "-ldl"],
                           capture_output=True, text=True)
    assert built.returncode == 0, built.stderr[-3000:]
    ran = subprocess.run([str(exe)] + ([arg] if arg else []),
                         capture_output=True, text=True, timeout=timeout)
    assert ran.returncode == expect_rc, ran.stdout + ran.stderr
    results = {}
    for line in ran.stdout.splitlines():
        parts = line.split()
        if parts and parts[0].startswith("t"):
            results[parts[0]] = dict(p.split("=") for p in parts[1:])
    return results, ran.stdout + ran.stderr, code


def _check(results, log):
    for name, (eax, fin) in _EXPECT.items():
        r = results[name]
        assert int(r["eax"], 16) == eax, (name, r, log)
        assert int(r["fin"]) == fin, (name, r, log)
        assert r["fs0"] == "ffffffff", (name, r, log)      # chain back to empty
        assert r["esp"] == "30000", (name, r, log)         # balanced
        # The callee-saved registers come back, through the resume too.
        assert (r["ebx"], r["esi"], r["edi"]) == ("b0b0", "5151", "d1d1"), (name, r, log)
    assert "not handled by the title" in log         # t7 says so


@pytest.mark.parametrize("reg_locals", [False, True])
def test_seh_raise_filter_except_finally_unwind(reg_locals):
    with tempfile.TemporaryDirectory() as temp:
        results, log, code = _build_and_run(reg_locals, temp)
        assert "recomp_seh_anchor" in code and "__except block" in code
        _check(results, log)


def test_seh_default_dispatches_cxx_throws_only():
    with tempfile.TemporaryDirectory() as temp:
        results, log, _ = _build_and_run(True, temp, arg="default")
        assert int(results["t1"]["eax"], 16) == 1, log


def test_seh_without_the_lift_the_block_has_nowhere_to_land():
    """The control: seh3 off, the runtime alone cannot enter the block.
    _except_handler3's jump into it is a failed indirect call (the block is
    no function), and the handler carries on with the registers it cleared:
    t1 comes back wrong or never comes back."""
    with tempfile.TemporaryDirectory() as temp:
        try:
            results, log, code = _build_and_run(True, temp, with_seh3=False,
                                                arg="t1", timeout=10)
        except subprocess.TimeoutExpired:
            return
        assert "recomp_seh_anchor" not in code
        assert int(results["t1"]["eax"], 16) != 7, log


@pytest.mark.skipif(not (sys.platform.startswith("linux") and platform.machine() == "x86_64"),
                    reason="host faults are Linux x86-64 only")
@pytest.mark.parametrize("reg_locals", [False, True])
def test_seh_host_faults(reg_locals):
    """RECOMP_SEH=2: a host fault of lifted code on a guest address is a guest
    access violation. t9: the filter checks the record (code, read, address)
    and the block runs. t10: the filter commits the page and continues: the
    faulting load runs again with the host context put back exactly, and
    reads what was committed. t11: no frame wants it; the fault faults again
    and reaches the title's handler (a crash, as before)."""
    with tempfile.TemporaryDirectory() as temp:
        results, log, _ = _build_and_run(reg_locals, temp, arg="faults",
                                         faults=True, expect_rc=3)
        assert int(results["t9"]["eax"], 16) == 9, log
        assert int(results["t10"]["eax"], 16) == 0x1234, log
        for t in ("t9", "t10"):
            r = results[t]
            assert r["fs0"] == "ffffffff" and r["esp"] == "30000", log
            assert (r["ebx"], r["esi"], r["edi"]) == ("b0b0", "5151", "d1d1"), log
        assert "stats host_faults=2" in log
        assert "down the chain: " in log and "t11 " not in log
