/*
 * nv2a_pb_writers.h - RECOMP_TRACE=pb_writers=<prefix>: which guest function
 * wrote each push-buffer method the executor runs (the API fast-path pilot,
 * ANTBOX.md "API fast-path pilot (TD2002)").
 *
 * A title's D3D reaches AntBox only as push-buffer words. Before any D3D
 * function is handled natively, the question is how many of those words a
 * named D3D function writes, and how many come from code that has D3D
 * inlined into it. This answers it at run time:
 *
 *  - The pages the walker reads a method header from (outside a push-buffer
 *    subroutine: the ring the title fills) are made read-only in every host
 *    view of the contiguous window.
 *  - A write to one faults. The handler names the writer: the recompiled
 *    function (sub_XXXXXXXX, from the executable's symbol table) the host PC
 *    is in, or for a write made by a helper (memcpy) the first such function
 *    on the host stack. It records the writer for the written dword and the
 *    next 15 (a vector store's reach; later writes there correct it), opens
 *    the page and single-steps the store (x86 TF), then closes the page again.
 *  - The walker looks up each method header's writer and counts the header
 *    and its parameter words by method class, per writer.
 *
 * A fault and a trap per store: a bring-up measurement, never for play.
 * Linux x86-64 only; elsewhere it says so once and stays off.
 *
 * The report: <prefix>.<program>.<start ms>.csv (one per run: a title that launches its other
 * program starts a new run in the same process), rewritten every 60 flips and at exit
 * (tools/xdk/pb_writers.py joins it with XDK names).
 */
#ifndef NV2A_PB_WRITERS_H
#define NV2A_PB_WRITERS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -1: not read yet, 0: off, 1: on. */
extern int nv2a_pbw;

/* Report classes of a method (the measurement's columns). */
enum {
    PBW_DRAW,       /* BEGIN_END, indices, DRAW_ARRAYS, inline and immediate vertices */
    PBW_VCONST,     /* SET_TRANSFORM_CONSTANT[_LOAD] */
    PBW_SHADER,     /* vertex program upload/start, register combiners */
    PBW_XFORM,      /* fixed-function matrices, viewport, lights, texgen */
    PBW_RSTATE,     /* other render state (blend, depth, stencil, cull, fog...) */
    PBW_TSTATE,     /* texture stage state: address, filter, control0, border, bump */
    PBW_TEX,        /* texture binding: offset, format, control1, image rect, palette */
    PBW_VBUF,       /* vertex array offsets and formats */
    PBW_SURF,       /* surface setup and clears */
    PBW_SYNC,       /* semaphores, reports, NOP, objects, DMA, flips, other subchannels */
    PBW_NCLASS
};

/* How the header was met. */
enum {
    PBW_FRESH,      /* written since the walker last read it */
    PBW_REREAD,     /* read again with no write seen since (or never tracked) */
    PBW_INCALL,     /* inside a push-buffer subroutine (a static buffer) */
    PBW_NKIND
};

/* Writer ids in the shadow: 0 nobody seen (before tracking, or a write the
 * trap missed), 1 host code with no recompiled function on its stack. */
#define PBW_UNTRACKED 0u
#define PBW_HOST      1u

int nv2a_pbw_class(uint32_t subch, uint32_t method);
const char *nv2a_pbw_class_name(int cls);

/* Reads RECOMP_TRACE=pb_writers and sets nv2a_pbw; installs the traps. */
void nv2a_pbw_init(void);

/* The walker: a method header at contiguous-window address va, its count
 * of parameter words, and whether the walk is inside a subroutine. */
void nv2a_pbw_header(uint32_t va, uint32_t subch, uint32_t method,
                     uint32_t count, int in_call);

/* The executor's flip. */
void nv2a_pbw_flip(uint32_t flip);

/* Writes the report now (also at exit). */
void nv2a_pbw_report(void);

/* ---- for tests (tests/pb_writers) ---- */
/* Instead of the executable's symbol table and the runtime's views: a
 * recompiled function at [host, host+size) for guest va, and the host views
 * of a window of `size` bytes standing in for the contiguous one. */
void nv2a_pbw_test_sym(uintptr_t host, size_t size, uint32_t va);
int  nv2a_pbw_test_start(void *const *views, int nviews, size_t size,
                         const char *prefix);
/* The writer recorded for window offset off (dword aligned): the guest va,
 * or 0 for untracked, 1 for host code. */
uint32_t nv2a_pbw_test_writer(uint32_t off);
/* The count of (writer va or PBW_UNTRACKED/PBW_HOST, class, kind),
 * headers (what 0) or parameter words (what 1). */
uint64_t nv2a_pbw_test_count(uint32_t writer, int cls, int kind, int what);
/* Stores trapped so far. */
uint64_t nv2a_pbw_test_faults(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PB_WRITERS_H */
