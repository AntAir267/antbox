/*
 * rc.h - the replacement check: run a lifted original and the hand-written
 * code that replaces it from the same inputs, and compare what each left
 * (ANTBOX.md "Sweep 2 decisions (2026-12-21): hand-written replacements").
 *
 * A replacement is native code that stands in for a lifted guest function:
 * a toolkit handler (xdk/api_fast.toml, xdk/host_overrides.toml) or a game's
 * own function returned by its recomp_lookup_manual. The rule (D11,
 * 2026-12-21): each one has a test that runs both from the same inputs and
 * compares the guest-visible results. This file is that test's harness; it
 * is plain C over the runtime's register globals (recomp_types.h), so a test
 * links it next to the lifted original, the replacement and whatever the two
 * call.
 *
 * One case:
 *   1. the test sets the inputs: registers in g_eax..., the stack at g_esp
 *      (the return address at [g_esp], the arguments above it), guest memory;
 *   2. rc_run snapshots them (registers, x87, SSE, MMX, the memory window),
 *      runs the original, keeps what it left, restores the snapshot;
 *   3. runs the replacement; a replacement in hook form returns 1 when it did
 *      the function's work, 0 when it declined -- the harness checks that a
 *      decline changed nothing and had no effect, then the original runs, as
 *      the hook would let it;
 *   4. the case's normalise() turns a modelled effect into the original's
 *      form (the API fast path's records become the methods they stand for);
 *   5. compares: every register not in `ignore`, the x87 stack and its
 *      control state, SSE and MMX, every byte of the window but the dead
 *      stack (RC_DEAD_STACK bytes below the entry esp). The first
 *      differences are printed with the input value beside them.
 *
 * Effects: an external sink the test stubs (a kernel call, a GPU push, a
 * file write) calls rc_effect(). A case whose replacement is not allowed
 * external effects (RC_EFFECTS_NONE) fails when one is seen, and the harness
 * never needs to run a real sink twice: tests stub every sink.
 */
#ifndef REPLACE_CHECK_RC_H
#define REPLACE_CHECK_RC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What a case compares (bits for rc_case.ignore). */
enum {
    RC_EAX = 1u << 0, RC_ECX = 1u << 1, RC_EDX = 1u << 2, RC_EBX = 1u << 3,
    RC_ESP = 1u << 4, RC_EBP = 1u << 5, RC_ESI = 1u << 6, RC_EDI = 1u << 7,
    RC_FLAGS = 1u << 8,       /* g_eflags (popfd's image) and g_df */
    RC_X87 = 1u << 9,         /* g_fp_stack, g_fp_top, control word, cc, cmp */
    RC_SSE = 1u << 10,        /* g_xmm0..7, g_mxcsr */
    RC_MMX = 1u << 11,        /* g_mm0..7 */
    RC_MEM = 1u << 12,        /* the guest memory window, byte by byte */
    RC_ENV = 1u << 13,        /* g_fs_base, g_eh_target (g_seh_ebp is restored, not compared) */
    /* The registers stdcall and cdecl leave undefined at return. A case
     * ignores them only when its replacement's notes say the callers do not
     * read them (the API fast path's "Not reproduced: eax"). */
    RC_SCRATCH = RC_EAX | RC_ECX | RC_EDX
};

/* Bytes below the entry esp the memory compare skips: dead once the
 * function returns (the original's saved registers and locals). A case with
 * live data that close below the stack sets its own dead_stack. A decline
 * is compared over the whole window, dead stack included. The x87 compare
 * covers all eight slots (no tags are kept): a replacement that leaves a
 * different value in an empty slot fails; ignore RC_X87 only with a reason. */
#define RC_DEAD_STACK 0x10000u

enum { RC_TAKEN = 1, RC_DECLINED = 0, RC_ANY = -1 };
enum { RC_EFFECTS_NONE = 0, RC_EFFECTS_MODELLED = 1 };

typedef struct rc_case {
    const char *name;
    void (*original)(void);       /* the lifted original, its replacement off */
    /* the replacement: hook form returns 1 taken / 0 declined; a full
     * replacement (recomp_lookup_manual's) is wrapped to return 1 */
    int (*replacement)(void);
    void (*reset)(void);          /* optional: clear the test's effect sinks, before each run */
    /* optional: after a taken replacement, its modelled effects in the
     * original's form; nonzero when they are not in the form the model
     * needs (a missing marker, a push pointer not where it should be):
     * the case fails */
    int (*normalise)(void);
    unsigned ignore;              /* RC_* the replacement does not reproduce (documented) */
    int expect;                   /* RC_TAKEN, RC_DECLINED or RC_ANY */
    uint32_t dead_stack;          /* bytes below the entry esp not compared; 0: RC_DEAD_STACK */
    int effects;                  /* RC_EFFECTS_NONE: an rc_effect() in the replacement fails the case */
} rc_case;

/* The guest memory window the cases compare: guest addresses [lo, hi) at
 * host address base + va. */
void rc_window(uint8_t *base, uint32_t lo, uint32_t hi);

/* Run one case from the inputs in the globals and memory now. 0 when the
 * replacement left what the original left (or declined as expected); the
 * globals and memory are then the original's after-state. Single-threaded:
 * nothing else may run guest code while a case runs. */
int rc_run(const rc_case *c);

/* The dword at guest va as the case's inputs had it (for a normalise()
 * that checks the replacement left the rest of the region alone). */
uint32_t rc_input32(uint32_t va);

/* An external effect (a stubbed sink calls it). */
void rc_effect(const char *what);

/* Cases run and failed so far; rc_summary prints one line and returns the
 * process exit code (0 all passed). */
int rc_failures(void);
int rc_summary(const char *suite);

/* For tests of the harness itself: what the last rc_run found (a bit per
 * RC_* that differed, RC_MEM for memory; 1u << 16 a decline against
 * expect, 1u << 17 a forbidden effect, ...). */
unsigned rc_last_diff(void);
#define RC_DIFF_EXPECT (1u << 16)
#define RC_DIFF_EFFECT (1u << 17)
#define RC_DIFF_DECLINE (1u << 18)     /* declined, but changed the state or had an effect */
#define RC_DIFF_NORMALISE (1u << 19)   /* normalise() refused the modelled effect */

/* ---- record and replay (the first slice; ANTBOX.md) ----------------------
 *
 * A capture is one call's inputs: the registers and the guest ranges the
 * recorder named (the arguments, the structures the function reads, its
 * code when the replacement checks it). File format (little endian):
 *   "RCAP" u32 version (1), u32 name length, name bytes,
 *   the registers (rc_regs, below), u32 range count,
 *   then per range u32 va, u32 length, bytes.
 * rc_capture_write stores whole 4 KB pages covering each range (the window
 * must sit on page bounds, every range inside it), so a replay
 * never invents bytes the run had. Replay puts the pages in a window whose
 * other pages are not mapped (POSIX: PROT_NONE), so an original or
 * replacement that touches a page outside the capture faults there; the
 * sample is then invalid (reported, not a failure) and the recorder's ranges
 * need widening. Any other fault is a real crash and is not caught. */
typedef struct rc_regs {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t eflags;
    int32_t df;
    uint32_t fs_base, seh_ebp, eh_target;
    double fp[8];
    int32_t fp_top;
    uint16_t fp_cw, fp_cc;
    int32_t fp_cmp;
    uint32_t mxcsr;
    uint8_t xmm[8][16];
    uint8_t mm[8][8];
} rc_regs;

typedef struct rc_range { uint32_t va, n; } rc_range;

void rc_regs_get(rc_regs *r);
void rc_regs_set(const rc_regs *r);

/* Write the current registers and the ranges' bytes (from the window) as a
 * capture. 0 on success. */
int rc_capture_write(const char *path, const char *name, const rc_range *ranges, uint32_t n);

/* Replay a capture: a fresh window of `size` bytes (guest 0..size) with only
 * the captured pages readable, the registers set, then rc_run(c). Returns 0
 * pass, 1 fail, 2 invalid (a page outside the capture was touched, or the
 * file is not a capture). With window_out the replay window stays the
 * harness's (its coverage too) until the next rc_window or rc_replay; the
 * caller unmaps it after that. POSIX only; elsewhere 2. */
int rc_replay(const char *path, const rc_case *c, uint32_t size, uint8_t **window_out);

#ifdef __cplusplus
}
#endif

#endif /* REPLACE_CHECK_RC_H */
