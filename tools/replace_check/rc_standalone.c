/*
 * rc_standalone.c - the runtime state a replacement check needs when it does
 * not link the runtime (the toolkit's own checks: lifted stand-ins, a
 * handler's source file, rc.c). A game's check links its runtime instead and
 * leaves this file out.
 */
/* The runtime's declarations (the MMX file is declared for generated code
 * only); no register macros: this is hand-written C. */
#define RECOMP_GENERATED_CODE
#define RECOMP_REG_LOCALS
#include "recomp_types.h"

RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
RECOMP_TLS uint32_t g_eflags = 0x2u;
RECOMP_TLS int g_df;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS int g_fp_cmp;
RECOMP_TLS uint16_t g_fp_cc;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS uint32_t g_fs_base;
RECOMP_TLS uint32_t g_eh_target;
ptrdiff_t g_xbox_mem_offset;

ptrdiff_t xbox_GetMemoryOffset(void) { return g_xbox_mem_offset; }

void recomp_regs_mismatch(const char *reg, const char *func, int line, uint32_t local,
                          uint32_t global)
{
    (void)reg; (void)func; (void)line; (void)local; (void)global;
}

void recomp_ebp_changed(const char *func, int line, uint32_t ebp_in, uint32_t seh_in)
{
    (void)func; (void)line; (void)ebp_in; (void)seh_in;
}
