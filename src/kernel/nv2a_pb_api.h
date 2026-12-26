/*
 * nv2a_pb_api.h - the API fast path's seam into the executor (ANTBOX.md
 * "API fast-path pilot (TD2002)", Direction layer 2b).
 *
 * An XDK function AntBox runs natively (xbox_api_d3d.c) does not write its
 * push-buffer methods. It queues one record of pre-decoded state here and
 * writes a single marker word where its methods would have gone. The
 * walker, meeting the marker in the stream, applies the oldest record to the
 * executor's state there: in order with every word around it, inlined
 * writes included, on the executor's thread (it stays the single writer).
 * The backends (Vulkan, NVR) see the same state as from the methods.
 *
 * The marker is a header with no parameters for an unused method on
 * subchannel 7 (NV2A_API_MARK): a walker that does not know it (the fast
 * path off, a replay) reads it as nothing. A marker is applied only when the
 * oldest record names the same place in the stream, so a stray word with
 * the marker's value never takes a record.
 *
 * Two kinds of record: SetVertexShaderConstant's own (slot and constants),
 * and the general one, the methods themselves as the words the function
 * would have written (headers and parameters: nv2a_api_queue_push), which
 * the walker runs as it would have run them from the ring.
 *
 * Off unless RECOMP_DEBUG=api_fast=<list> or the game's
 * nv2a_api_fast_set(list) (from its main, like recomp_fixes_set) names the
 * functions; RECOMP_DEBUG wins. Names: vsconst, vshader, pshader, texture
 * (and "all", "none").
 */
#ifndef NV2A_PB_API_H
#define NV2A_PB_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* subchannel 7, method 0x1FFC, no parameters */
#define NV2A_API_MARK 0x0000FFFCu

/* Functions the fast path can take over (a bit each). */
enum {
    NV2A_API_VSCONST = 1u << 0,   /* D3DDevice_SetVertexShaderConstant */
    NV2A_API_VSHADER = 1u << 1,   /* D3DDevice_LoadVertexShader */
    NV2A_API_PSHADER = 1u << 2,   /* D3DDevice_SetPixelShader */
    NV2A_API_TEXTURE = 1u << 3,   /* D3DDevice_SetTexture */
    NV2A_API_ALL     = NV2A_API_VSCONST | NV2A_API_VSHADER | NV2A_API_PSHADER | NV2A_API_TEXTURE,
    NV2A_API_NOPS    = 4          /* bits above */
};

/* Read by the generated hooks: 1 when any function is taken over, 0 when
 * none, -1 until the first hook has read the switches
 * (tools/recomp --api-fast emits `if (g_recomp_api_fast && handler(...))`). */
extern volatile int g_recomp_api_fast;

/* The functions taken over (NV2A_API_*); reads the switches once. */
unsigned nv2a_api_fast_mask(void);
/* The game's choice, before the guest runs: a comma list of names, "all" or
 * "none". RECOMP_DEBUG=api_fast=... replaces it. Returns unknown names. */
int nv2a_api_fast_set(const char *list);

/* For the walker: is any function taken over? Reads the switches if no
 * hook has yet. */
static inline int nv2a_api_on(void)
{
    int v = g_recomp_api_fast;
    return v > 0 || (v < 0 && nv2a_api_fast_mask() != 0);
}

/* Guest side: queue a SET_TRANSFORM_CONSTANT load of n dwords at constant
 * slot `slot` (CONSTANT_LOAD's value), for the marker at stream address
 * mark_va. 0 when the queue is full: the caller runs the original code. */
int nv2a_api_queue_vsconst(uint32_t mark_va, uint32_t slot, const uint32_t *w, uint32_t n,
                           uint32_t words_saved);

/* Guest side, the general record: the methods a function would write at
 * mark_va, as its words a[0..na) then b[0..nb) (headers and parameters).
 * They must pass nv2a_api_words_ok. op: the function's NV2A_API_* bit (for
 * the counts). 0 when the queue is full or the words are not plain
 * methods: the caller runs the original code. */
int nv2a_api_queue_push(uint32_t mark_va, unsigned op, const uint32_t *a, uint32_t na,
                        const uint32_t *b, uint32_t nb);
/* 1 when w[0..n) is a whole run of plain method headers and their
 * parameters on subchannel 0 (incrementing or not), none of them a jump,
 * call, return, software method or the NV097 object's notify, flip and
 * semaphore methods (below 0x0180, 0x1D6C, 0x1D70): what a record may hold. */
int nv2a_api_words_ok(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb);

/* Walker side: a marker word at stream address va. 1 when a record was
 * applied (the word is consumed), 0 when it is not a record's (the walker
 * reads it as the plain header it is). */
int nv2a_api_marker(uint32_t va);
/* A walk stopped out of step: the queued records cannot be placed. */
void nv2a_api_drop(void);

/* RECOMP_DEBUG=api_fast_check=1: the handler queues its record and marker,
 * then lets the function's body write the methods too; the walker compares
 * each record with the methods after its marker, and runs the methods. A
 * whole run's proof that the records say exactly what the methods say. */
int nv2a_api_check(void);

/* Counts: records queued and applied, push-buffer words the guest did not
 * write (and the walker did not decode), markers that matched no record,
 * records dropped, queue-full fallbacks. */
typedef struct {
    uint64_t queued, applied, words_saved, stray, dropped, full;
    uint64_t checked_ok, checked_bad;   /* api_fast_check */
    uint64_t op_applied[NV2A_API_NOPS]; /* by function (bit order) */
    /* api_fast_check, handlers that run the body themselves
     * (xbox_api_d3d.c): calls whose guest memory after the body was what
     * the handler would have left, was not, or could not be compared
     * (the body made room in the push buffer first). */
    uint64_t state_ok, state_bad, state_skipped;
    uint64_t fallback;                  /* handlers that let the body run */
} nv2a_api_stats;
/* xbox_api_d3d.c's check result for one call: 1 equal, 0 not, -1 skipped. */
void nv2a_api_note_state(int result);
/* A handler that declined (switch on, but no room, a case it does not take). */
void nv2a_api_note_fallback(void);
void nv2a_api_get_stats(nv2a_api_stats *out);
/* One [API] line on stderr. */
void nv2a_api_report(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PB_API_H */
