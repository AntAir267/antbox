/*
 * lockstep.h - the determinism gate's state trace (docs/pipeline/lockstep.md).
 *
 * Ant's rule: a game's core (logic, physics, timing) must match exactly;
 * only the visuals may change. With RECOMP_DEBUG=lockstep the guest's clock
 * moves one vblank per flip released (host_time.h), and at each release this
 * hashes the title's declared state, 4 KB at a time, into a trace file. Two
 * runs of a scripted route (RECOMP_PAD_SCRIPT) then give the same trace when
 * the game's core did the same thing tick for tick, and
 * tools/lockstep/compare.py names the first tick and guest address where
 * they part:
 *   - two runs of one build: the run is deterministic;
 *   - a run before and after a change that must not touch the game (a
 *     renderer change, --plain-mem, the per-thread icall trace): it didn't.
 *
 * What is hashed, first match wins: RECOMP_DEBUG=lockstep_ranges; the
 * ranges the title declares from its main (xbox_LockstepDeclare, before its
 * first frame); the XBE's .data and .bss sections, which the loader names
 * (xbox_LockstepDefaultRange).
 *
 * When: by default at each release, once the state has stopped changing
 * (two hashes a millisecond apart agree, up to lockstep_settle ms: the
 * title's thread is then parked in its flip; a tick that never settles is
 * flagged). A title with a better point -- the top of its main loop, from a
 * game-only hook -- calls xbox_LockstepHashPoint there instead.
 *
 * Off unless lockstep is set; then nothing here runs.
 *
 * The trace (all little-endian):
 *   header  "AXLSTEP1", u32 version (1), u32 chunk bytes (4096), u32 mode,
 *           u32 range count, then per range u32 va, u32 len, char name[24]
 *   record  u32 tick, u32 flags (LOCKSTEP_FLAG_*, host_time.h), u32 count,
 *           then count x (u32 chunk index, u64 hash): the chunks whose hash
 *           changed since the record before (all of them in the first).
 * Chunks are numbered through the ranges in order; a range's last chunk may
 * be short.
 */
#ifndef XBOX_LOCKSTEP_H
#define XBOX_LOCKSTEP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_CHUNK      4096u
#define LS_MAX_RANGES 32
#define LS_NAME_LEN   24

typedef struct LsRange {
    uint32_t va, len;
    char name[LS_NAME_LEN];
} LsRange;

/* ── The parts that need no running title (tests/lockstep) ── */

/* A 64-bit hash of n bytes; the same on every host. */
uint64_t ls_hash(const void *p, size_t n);
/* Chunks in these ranges. */
uint32_t ls_chunk_count(const LsRange *r, int n);
/* Each chunk's hash into out[ls_chunk_count]; guest va is at host va + offset. */
void ls_hash_ranges(const LsRange *r, int n, uintptr_t offset, uint64_t *out);
/* "lo-hi,va+len,..." (hex or decimal; hi exclusive) into out; returns the
 * count, -1 on a malformed entry. */
int ls_parse_ranges(const char *s, LsRange *out, int max);

typedef struct LsTrace LsTrace;
LsTrace *ls_trace_open(const char *path, const LsRange *r, int n, uint32_t mode);
/* One record: the chunks of h that differ from the last record's. */
int  ls_trace_tick(LsTrace *t, uint32_t tick, uint32_t flags, const uint64_t *h);
void ls_trace_close(LsTrace *t);

/* ── In a run ── */

/* The title's state, from its main before its first frame (a call after the
 * first tick is too late and says so). Up to LS_MAX_RANGES. */
void xbox_LockstepDeclare(uint32_t va, uint32_t len, const char *name);
/* The loader: a section hashed when nothing else is declared. */
void xbox_LockstepDefaultRange(uint32_t va, uint32_t len, const char *name);
/* The loader: guest va is at host va + offset. Starts the tracing when
 * lockstep is on. */
void xbox_LockstepSetMemory(uintptr_t offset);
/* The title's own hash point (a game-only hook at the top of its main
 * loop): a record now, for the current tick, and no more at the releases. */
void xbox_LockstepHashPoint(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_LOCKSTEP_H */
