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
 * Off unless RECOMP_DEBUG=api_fast=<list> or the game's
 * nv2a_api_fast_set(list) (from its main, like recomp_fixes_set) names the
 * functions; RECOMP_DEBUG wins. Names: vsconst (and "all", "none").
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
    NV2A_API_ALL     = NV2A_API_VSCONST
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

/* Guest side: queue a SET_TRANSFORM_CONSTANT load of n dwords at constant
 * slot `slot` (CONSTANT_LOAD's value), for the marker at stream address
 * mark_va. 0 when the queue is full: the caller runs the original code. */
int nv2a_api_queue_vsconst(uint32_t mark_va, uint32_t slot, const uint32_t *w, uint32_t n,
                           uint32_t words_saved);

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
} nv2a_api_stats;
void nv2a_api_get_stats(nv2a_api_stats *out);
/* One [API] line on stderr. */
void nv2a_api_report(void);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PB_API_H */
