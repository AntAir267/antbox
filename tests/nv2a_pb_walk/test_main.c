/*
 * nv2a_pb_walk: the pushbuffer walker's block paths against the
 * word-at-a-time path they replace, draw for draw: a run of ARRAY_ELEMENT16
 * or INLINE_ARRAY parameters handed to the executor in one call (BO-282,
 * nv2a_pb_exec_run; RECOMP_DEBUG=pb_block=0 turns it off) and a run of
 * immediate-mode vertex methods (BO-282.12, nv2a_pb_exec_imm;
 * RECOMP_DEBUG=pb_imm=0) and a run of SET_TRANSFORM_CONSTANT words
 * (nv2a_pb_exec_const; RECOMP_DEBUG=pb_const=0).
 *
 * Each stream is walked three times, each time in a fresh process (the
 * walker and the executor keep their state in statics): a word at a time,
 * with the index block path only (int029), and with all of them. A backend of this
 * test hashes every draw the executor hands it -- the primitive, the index
 * list, the inline payload, the stream tag -- and the three lists of hashes
 * must be the same, as must the index counters (largest batch, batches cut
 * at NV_MAX_INDICES, indices past 0xFFFF), the walks that stopped, and a
 * hash of the inline attribute values (SET_VERTEX_DATA*'s, which a draw
 * without an array for an attribute reads) and of the transform constants
 * (c[], the load slot) at every draw and at the end, with the constant
 * words counted.
 *
 * Streams:
 *   split     a batch of ARRAY_ELEMENT16 words cut into two walks at every
 *             word (a run's parameters carried over a walk's end)
 *   overflow  batches past NV_MAX_INDICES, after an odd ARRAY_ELEMENT32 and
 *             after none, cut inside the run that crosses the limit
 *   inline    INLINE_ARRAY batches, one past NV_MAX_INLINE, cut inside
 *   other     an incrementing ARRAY_ELEMENT16 header, subchannel 1, words
 *             outside BEGIN/END, a walk whose end is below its start (the
 *             ring's jump back), stream marks on a header and inside a run,
 *             a run cut by the end of the contiguous window
 *   limit     a walk past the walker's 0x100000-word limit, inside a run;
 *             the next walk's END draws the batch it stopped in
 *   imm       immediate-mode batches: every vertex form (VERTEX3F/4F,
 *             DATA2F/2S/4UB/4S/4F) and attribute, the named attribute
 *             methods (DIFFUSE_COLOR*, NORMAL3*, TEXCOORDn_*, FOG_COORD,
 *             WEIGHTnF) with a header over a gap between them, a header that completes a
 *             vertex and goes on to the next attribute, headers that run
 *             out of the vertex ranges into other methods, a vertex split
 *             over two walks at every word, stream marks on a header and
 *             inside a run, subchannel 1, non-incrementing headers, words
 *             outside BEGIN/END, a batch past NV_MAX_INLINE
 *   const     SET_TRANSFORM_CONSTANT runs: from every component, headers
 *             that run past 0x0BFC into the light methods, load slots near
 *             and past the 192 constants, non-incrementing headers,
 *             subchannel 1, a run split over two walks at every word,
 *             stream marks on a header and inside a run
 *   recorded  walks recorded in a race (RECOMP_DEBUG=pb_record): the files
 *             named on the command line, else <NV2A_TEST_RECORDINGS>/race.pbrec
 *             and, when it is there, race-crash.pbrec (the release gate: the
 *             full recordings, kept outside git beside the golden frames, as
 *             they are the game's data), else data/race.pbrec if there is one
 *
 *   nv2a_pb_walk_test [file.pbrec ...]
 *   nv2a_pb_walk_test bench file.pbrec [reps]   the walks' time, all three paths
 *
 * Exit 0 when both paths agree everywhere.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kernel.h"
#include "nv2a_pb_state.h"
#include "nv2a_pb_api.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
void nv2a_pb_scan(uint32_t start_va, uint32_t end_va);
uint32_t nv2a_pb_scan_stops(void);
extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

/* ---- the backend: a hash a draw ------------------------------------- */

static FILE *s_out;
static uint64_t s_draws;
static uint64_t s_inl = 1469598103934665603ull;   /* the inline values and constants at every draw */
static int s_bench;             /* timing: the draws are not hashed */
static int s_full;              /* push records: every draw also hashes the whole executor state */

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

/* The vertex state the block paths write: the inline attribute values, the
 * transform constants and their load slot. */
static uint64_t vsh_hash(uint64_t h)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    h = fnv(h, v->inl, sizeof v->inl);
    h = fnv(h, v->c, sizeof v->c);
    return fnv(h, &v->cload, sizeof v->cload);
}

static void t_on_draw(const struct nv2a_pb_draw *d)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t head[5] = { d->prim, d->idx_count, (uint32_t)d->inline_data,
                         d->inline_bytes, nv2a_pb_stream_tag() };
    s_draws++;
    if (s_bench)
        return;
    h = fnv(h, head, sizeof head);
    h = fnv(h, d->idx, (size_t)d->idx_count * 2u);
    if (d->inline_data)
        h = fnv(h, d->inline_buf, d->inline_bytes);
    if (s_full) {
        const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
        const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
        h = fnv(h, v, sizeof *v);
        h = fnv(h, g, sizeof *g);
    }
    fwrite(&h, 8, 1, s_out);
    s_inl = vsh_hash(s_inl);
}

static const struct nv2a_pb_backend s_tb = { .on_draw = t_on_draw };

/* ---- guest memory and the stream builders --------------------------- */

static uint8_t *s_mem;
static uint32_t s_wp;            /* where the builders write next (a VA) */

static void put(uint32_t w)
{
    memcpy(s_mem + s_wp, &w, 4);
    s_wp += 4;
}

/* A method header: count parameters, subchannel, non-incrementing or not. */
static void hdr(uint32_t method, uint32_t count, uint32_t subch, int noninc)
{
    put((noninc ? 0x40000000u : 0u) | count << 18 | subch << 13 | method);
}

static void m1(uint32_t method, uint32_t param)
{
    hdr(method, 1, 0, 0);
    put(param);
}

/* n ARRAY_ELEMENT16 words (two indices each, from v), in headers of at most
 * 2047 parameters. */
static uint32_t ae16(uint32_t n, uint32_t v)
{
    while (n) {
        uint32_t c = n > 2047u ? 2047u : n, i;
        hdr(0x1800, c, 0, 1);
        for (i = 0; i < c; i++, v += 2)
            put((v & 0xFFFFu) | ((v + 1u) & 0xFFFFu) << 16);
        n -= c;
    }
    return v;
}

#define BASE (XBOX_CONTIG_BASE + (24u << 20))

/* The walks of a stream built at BASE, cut at the given points (VAs). */
static void walk_cut(uint32_t start, uint32_t end, const uint32_t *cut, int ncut)
{
    uint32_t at = start;
    int i;
    for (i = 0; i < ncut; i++)
        if (cut[i] > at && cut[i] < end) {
            nv2a_pb_scan(at, cut[i]);
            at = cut[i];
        }
    nv2a_pb_scan(at, end);
}

static void stream_split(void)
{
    uint32_t len, p, start;
    for (p = 0; p < 2 + 40 + 1; p++) {
        s_wp = start = BASE;
        m1(0x17FC, 5);                   /* TRIANGLES */
        ae16(40, p * 7u);
        m1(0x17FC, 0);
        len = s_wp - start;
        {
            uint32_t cut = start + 8u + 4u * p;   /* after BEGIN's two words */
            walk_cut(start, start + len, &cut, 1);
        }
    }
}

static void stream_overflow(void)
{
    int odd, c;
    for (odd = 0; odd < 2; odd++)
        for (c = 0; c < 3; c++) {
            uint32_t start = s_wp = BASE, cut[2];
            m1(0x17FC, 5);
            if (odd)
                m1(0x1808, 7);           /* one ARRAY_ELEMENT32 index */
            /* NV_MAX_INDICES / 2 + 3 words: the limit falls inside a run. */
            ae16(NV_MAX_INDICES / 2u + 3u, 0);
            m1(0x17FC, 0);
            /* A cut before the limit, one at it, one past it. */
            cut[0] = start + 8u + (odd ? 8u : 0u) + 4u * (NV_MAX_INDICES / 2u - 2u + (uint32_t)c)
                   + 4u * ((NV_MAX_INDICES / 2u) / 2047u);
            cut[1] = cut[0] + 4u * 3u;
            walk_cut(start, s_wp, cut, 2);
        }
}

static void stream_inline(void)
{
    static const uint32_t words[] = { 12, 3000, NV_MAX_INLINE + 25 };
    int i;
    for (i = 0; i < 3; i++) {
        uint32_t start = s_wp = BASE, n = words[i], j, cut;
        /* Position: float3 at slot 0, stride 0 (the inline layout is the
         * walker's), the others off. */
        m1(0x1760, 0x2u | 3u << 4);
        for (j = 1; j < 16; j++)
            m1(0x1760 + 4u * j, 0x2u);
        m1(0x17FC, 8);                   /* QUADS */
        cut = s_wp + 4u + 4u * (n / 2u);
        while (n) {
            uint32_t c = n > 2047u ? 2047u : n, k;
            hdr(0x1818, c, 0, 1);
            for (k = 0; k < c; k++)
                put(0x3F800000u + k * 17u);
            n -= c;
        }
        m1(0x17FC, 0);
        walk_cut(start, s_wp, &cut, 1);
    }
}

static void stream_other(void)
{
    uint32_t start, mid, v;
    /* An incrementing header from 0x1800: its next words are other methods. */
    start = s_wp = BASE;
    m1(0x17FC, 5);
    ae16(6, 100);
    hdr(0x1800, 3, 0, 0);
    put(0x00050004u);
    put(0x00070006u);
    put(9u);                              /* 0x1808: ARRAY_ELEMENT32 */
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
    /* Subchannel 1, and words outside BEGIN/END. */
    start = s_wp = BASE;
    hdr(0x1800, 20, 1, 1);
    for (v = 0; v < 20; v++)
        put(v);
    ae16(30, 0);
    hdr(0x1818, 30, 0, 1);
    for (v = 0; v < 30; v++)
        put(v);
    m1(0x17FC, 5);
    ae16(12, 40);
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
    /* A walk that ends below its start: a batch high up, the jump back,
     * another at the bottom. */
    s_wp = BASE;
    m1(0x17FC, 5);
    ae16(25, 500);
    m1(0x17FC, 0);
    mid = s_wp;
    s_wp = BASE + (1u << 20);
    start = s_wp;
    m1(0x17FC, 6);
    ae16(25, 900);
    m1(0x17FC, 0);
    put((BASE & 0x0FFFFFFFu) | 1u);        /* jump to BASE */
    nv2a_pb_scan(start, mid);
    /* Stream marks: one on a header, one on a word inside a run. */
    start = s_wp = BASE;
    m1(0x17FC, 5);
    ae16(10, 0);
    mid = s_wp;
    ae16(30, 20);
    m1(0x17FC, 0);
    m1(0x17FC, 5);
    ae16(30, 200);
    m1(0x17FC, 0);
    nv2a_pb_stream_mark(mid, 3);                    /* the second header */
    nv2a_pb_stream_mark(mid + 4u + 4u * 11u, 4);    /* its 12th parameter */
    nv2a_pb_scan(start, s_wp);
    nv2a_pb_stream_tag_set(0);
    /* A run at the end of the contiguous window: the walk stops there (the
     * next word is outside it), the next walk's END draws what it got. */
    start = s_wp = XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - 24u;
    m1(0x17FC, 5);
    hdr(0x1800, 20, 0, 1);
    put(0x00010000u);
    put(0x00030002u);
    put(0x00050004u);
    nv2a_pb_scan(start, start + 4u * 40u);
    start = s_wp = BASE;
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
}

static void stream_limit(void)
{
    /* Batches of 1000 words, past the limit: the walk stops inside one
     * (word 0x100000), the next walk's END draws what it got. */
    uint32_t start = s_wp = BASE, b;
    for (b = 0; b < 1050u; b++) {
        m1(0x17FC, 5);
        ae16(1000, b);
        m1(0x17FC, 0);
    }
    nv2a_pb_scan(start, s_wp);
    start = s_wp;
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
}

/* Immediate-mode methods (BO-282.12). */
#define V3F   0x1500u
#define V4F   0x1518u
#define D2F   0x1880u       /* + attr * 8 */
#define D2S   0x1900u       /* + attr * 4 */
#define D4UB  0x1940u       /* + attr * 4 */
#define D4S   0x1980u       /* + attr * 8 */
#define D4F   0x1A00u       /* + attr * 16 */

static uint32_t fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* One vertex: a colour, a texture coordinate, then the position in form
 * k % 7 (the seventh: one DATA4F header for attributes 0 and 1, the vertex
 * complete in the middle of it). */
static void imm_vertex(uint32_t k)
{
    float x = (float)(k % 37) * 3.5f - 40.0f, y = (float)(k % 11) * 7.25f, z = 0.5f + k * 0.01f;
    m1(D4UB + 3u * 4u, 0x80402010u + k * 0x01030507u);
    hdr(D2F + 9u * 8u, 2, 0, 0);
    put(fbits(k * 0.125f));
    put(fbits(1.0f - k * 0.0625f));
    /* The named attribute methods (0x1530..0x16CF): a header over
     * DIFFUSE_COLOR3F and DIFFUSE_COLOR4UB; NORMAL3F run on over the gap
     * at 0x153C into NORMAL3S; TEXCOORD0_4S into TEXCOORD1_2F; FOG_COORD
     * and WEIGHT1F into WEIGHT2F. */
    switch (k % 4) {
    case 0:
        hdr(0x1560u, 4, 0, 0);
        put(fbits(k * 0.03f)); put(fbits(0.5f)); put(fbits(0.25f)); put(0x11223344u + k);
        break;
    case 1:
        hdr(0x1530u, 5, 0, 0);
        put(fbits(0.6f)); put(fbits(-0.8f)); put(fbits(k * 0.01f)); put(0xDEADu);
        put(0x80007FFFu + k);
        break;
    case 2:
        hdr(0x15B0u, 4, 0, 0);
        put((k & 0xFFFFu) | 0x8001u << 16); put(3u | 0xFFFEu << 16);
        put(fbits(0.5f)); put(fbits(k * 0.5f));
        break;
    default:
        hdr(0x1698u, 4, 0, 0);
        put(fbits(k * 2.0f)); put(fbits(0.75f)); put(fbits(0.125f)); put(fbits(0.375f));
        break;
    }
    switch (k % 7) {
    case 0: hdr(V4F, 4, 0, 0); put(fbits(x)); put(fbits(y)); put(fbits(z)); put(fbits(1.0f)); break;
    case 1: hdr(V3F, 3, 0, 0); put(fbits(x)); put(fbits(y)); put(fbits(z)); break;
    case 2: hdr(D4F, 4, 0, 0); put(fbits(x)); put(fbits(y)); put(fbits(z)); put(fbits(0.5f)); break;
    case 3: hdr(D2F, 2, 0, 0); put(fbits(x)); put(fbits(y)); break;
    case 4: m1(D2S, ((uint32_t)(int16_t)(-3 * (int)k) & 0xFFFFu) | (k * 9u) << 16); break;
    case 5: hdr(D4S, 2, 0, 0); put((k & 0xFFFFu) | 0xFFF0u << 16); put(7u | 0x8000u << 16); break;
    default:
        hdr(D4F, 8, 0, 0);
        put(fbits(x)); put(fbits(y)); put(fbits(z)); put(fbits(1.0f));
        put(fbits(0.25f)); put(fbits(0.5f)); put(fbits(0.75f)); put(fbits((float)k));
        break;
    }
}

static void stream_imm(void)
{
    uint32_t start, k, p, mid, n0;
    /* Every form, the batch walked whole and then split at every word of
     * its first vertices (a vertex's parameters carried over a walk's end). */
    for (p = 0; p < 1 + 60; p++) {
        start = s_wp = BASE;
        m1(0x17FC, 8);                   /* QUADS */
        for (k = 0; k < 48; k++)
            imm_vertex(k + p);
        m1(0x17FC, 0);
        {
            uint32_t cut = start + 8u + 4u * p;
            walk_cut(start, s_wp, p ? &cut : NULL, p ? 1 : 0);
        }
    }
    /* Headers that run out of the vertex ranges: DATA4F of attribute 15
     * into the texture methods, VERTEX3F into 0x150C.. and VERTEX4F, the
     * last DATA2F into DATA2S. */
    start = s_wp = BASE;
    m1(0x17FC, 5);                       /* TRIANGLES */
    for (k = 0; k < 6; k++) {
        hdr(D4F + 15u * 16u, 8, 0, 0);
        put(fbits(1.0f)); put(fbits(2.0f)); put(fbits(3.0f)); put(fbits(4.0f));
        put(0x00100000u + k * 0x1000u); put(0x0001022Au); put(0x00030303u); put(0x40000000u);
        hdr(V3F, 8, 0, 0);
        put(fbits(k * 1.0f)); put(fbits(2.0f)); put(fbits(3.0f));
        put(fbits(9.0f)); put(fbits(9.0f)); put(fbits(9.0f));
        put(fbits(5.0f)); put(fbits(6.0f));
        hdr(D2F + 15u * 8u, 4, 0, 0);
        put(fbits(0.5f)); put(fbits(0.25f)); put(0x00020001u); put(0x00040003u);
        hdr(V4F, 4, 0, 0); put(fbits(k * 2.0f)); put(fbits(1.0f)); put(fbits(0.0f)); put(fbits(1.0f));
    }
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
    /* Subchannel 1, non-incrementing headers, words outside BEGIN/END. */
    start = s_wp = BASE;
    hdr(V4F, 4, 1, 0);
    put(fbits(1.0f)); put(fbits(2.0f)); put(fbits(3.0f)); put(fbits(4.0f));
    hdr(D4F, 4, 0, 0);                   /* no primitive: nothing is kept */
    put(fbits(7.0f)); put(fbits(8.0f)); put(fbits(9.0f)); put(fbits(1.0f));
    m1(0x17FC, 6);                       /* TRIANGLE_FAN */
    for (k = 0; k < 9; k++) {
        hdr(D4UB, 3, 0, 1);              /* the position's slot three times */
        put(0x00000001u + k); put(0x00010000u + k); put(0x01000000u + k);
        hdr(D4F + 12u, 5, 0, 1);         /* w five times: five vertices */
        put(fbits(1.0f)); put(fbits(0.5f)); put(fbits(0.25f)); put(fbits(2.0f)); put(fbits(1.0f));
        imm_vertex(k * 3u);
    }
    m1(0x17FC, 0);
    nv2a_pb_scan(start, s_wp);
    /* Stream marks: one on an immediate-mode header, one on a word inside
     * a run (a DATA4F header's third), in two batches. */
    start = s_wp = BASE;
    m1(0x17FC, 8);
    for (k = 0; k < 12; k++)
        imm_vertex(k);
    mid = s_wp;
    imm_vertex(2);                       /* D4UB, D2F, D4F: the D4F header at mid + 20 */
    for (k = 0; k < 12; k++)
        imm_vertex(k + 100u);
    m1(0x17FC, 0);
    m1(0x17FC, 8);
    for (k = 0; k < 8; k++)
        imm_vertex(k + 200u);
    m1(0x17FC, 0);
    nv2a_pb_stream_mark(mid + 8u, 5);                  /* the D2F header */
    nv2a_pb_stream_mark(mid + 20u + 4u + 8u, 6);       /* the D4F run's third word */
    nv2a_pb_scan(start, s_wp);
    nv2a_pb_stream_tag_set(0);
    /* A batch past NV_MAX_INLINE vertices (the flush keeps the strip's
     * last two), cut in the middle of a vertex. */
    start = s_wp = BASE;
    m1(0x17FC, 9);                       /* QUAD_STRIP */
    n0 = NV_MAX_INLINE / (16u * 4u) + 77u;
    for (k = 0; k < n0; k++)
        imm_vertex(k);
    m1(0x17FC, 0);
    {
        uint32_t cut = start + (s_wp - start) / 8u * 4u + 4u;   /* a word near the middle */
        walk_cut(start, s_wp, &cut, 1);
    }
}

/* SET_TRANSFORM_CONSTANT (nv2a_pb_exec_const). */
#define XCONST 0x0B80u
#define XCLOAD 0x1EA4u      /* SET_TRANSFORM_CONSTANT_LOAD */

/* A draw, so the constants are hashed here as well as at the end. */
static void const_draw(uint32_t v)
{
    m1(0x17FC, 5);
    ae16(3, v);
    m1(0x17FC, 0);
}

/* count words from method, values from seed. */
static void const_run(uint32_t method, uint32_t count, uint32_t subch, int noninc, uint32_t seed)
{
    uint32_t i;
    hdr(method, count, subch, noninc);
    for (i = 0; i < count; i++)
        put(fbits((float)(seed + i) * 0.5f - 7.0f));
}

static void stream_const(void)
{
    static const uint32_t loads[] = { 0, 5, 96, 185, 188, 190, 191, 192, 200, 0xFFFFFFFEu };
    uint32_t start, i, k, mid, cut;
    /* From every component, and lengths that end inside a constant, at the
     * range's end and past it (into the light methods at 0x0C00), at every
     * load slot above: near and past the 192 constants, and one that wraps. */
    start = s_wp = BASE;
    for (i = 0; i < sizeof loads / sizeof loads[0]; i++)
        for (k = 0; k < 32; k += 3) {
            m1(XCLOAD, loads[i]);
            const_run(XCONST + 4u * k, (k * 7u) % 45u + 1u, 0, 0, i * 100u + k);
            const_draw(k);
        }
    nv2a_pb_scan(start, s_wp);
    /* Non-incrementing headers: one component again and again (component
     * 3 moves the slot on at each word), and subchannel 1 (not the 3D
     * class: nothing is stored). */
    start = s_wp = BASE;
    for (k = 0; k < 4; k++) {
        m1(XCLOAD, 10u + k);
        const_run(XCONST + 4u * k + 16u * k, 9, 0, 1, 50u * k);
        const_draw(k);
        const_run(XCONST, 8, 1, 0, 70u * k);
        const_draw(k);
    }
    m1(XCLOAD, 189);
    const_run(XCONST + 12u, 7, 0, 1, 3);
    const_draw(1);
    nv2a_pb_scan(start, s_wp);
    /* Eight constants in one header, the run split over two walks at every
     * word (the run's words carried over a walk's end). */
    for (k = 0; k < 1 + 34; k++) {
        start = s_wp = BASE;
        m1(XCLOAD, 40);
        const_run(XCONST, 32, 0, 0, 900u + k);
        const_draw(k);
        cut = start + 8u + 4u * k;
        walk_cut(start, s_wp, k ? &cut : NULL, k ? 1 : 0);
    }
    /* Stream marks: one on a constant header, one on a word inside a run. */
    start = s_wp = BASE;
    m1(XCLOAD, 60);
    const_run(XCONST, 32, 0, 0, 300);
    mid = s_wp;
    const_run(XCONST, 32, 0, 0, 400);
    const_draw(5);
    const_run(XCONST + 8u, 30, 0, 0, 500);
    const_draw(6);
    nv2a_pb_stream_mark(mid, 7);                    /* the second header */
    nv2a_pb_stream_mark(mid + 4u + 4u * 13u, 8);    /* its 14th parameter */
    nv2a_pb_scan(start, s_wp);
    nv2a_pb_stream_tag_set(0);
}

/* The API fast path (nv2a_pb_api.h): SetVertexShaderConstant as the
 * methods XDK 4361 writes (CONSTANT_LOAD, then runs of 32 constant words,
 * a header each) or as one record and its marker word. Both must draw the
 * same, in every mode, with the walk cut right at a marker, and a stray
 * marker (no record for it) is nothing. */
static void api_vsconst(int records, uint32_t slot, uint32_t n, uint32_t seed)
{
    uint32_t w[768], i, left, at;
    for (i = 0; i < n; i++)
        w[i] = fbits((float)(seed + i) * 0.25f - 3.0f);
    if (records) {
        uint32_t saved = n ? 1u + (n + 31u) / 32u + n : 2u;
        nv2a_api_queue_vsconst(s_wp, slot, w, n, saved);
        put(NV2A_API_MARK);
        return;
    }
    m1(XCLOAD, slot);
    if (!n)
        hdr(XCONST, 0, 0, 0);
    for (at = 0, left = n; left; ) {
        uint32_t run = left < 32u ? left : 32u;
        hdr(XCONST, run, 0, 0);
        for (i = 0; i < run; i++)
            put(w[at + i]);
        at += run;
        left -= run;
    }
}

static void stream_api(int records)
{
    static const uint32_t counts[] = { 1, 8, 9, 0, 48, 3, 2 };
    uint32_t start, cut[2], k;
    nv2a_api_fast_set(records ? "vsconst" : "none");
    start = s_wp = BASE;
    cut[0] = cut[1] = 0;
    for (k = 0; k < sizeof counts / sizeof counts[0]; k++) {
        api_vsconst(records, 96u + 5u * k - 20u, counts[k] * 4u, 100u * k);
        const_draw(k);
        if (k == 2)
            put(NV2A_API_MARK);                     /* stray: no record */
        if (k == 3)
            cut[0] = s_wp;                          /* the next marker ends a walk */
    }
    api_vsconst(records, 120, 16, 7);               /* two in a row */
    api_vsconst(records, 140, 4, 9);
    cut[1] = s_wp - 4u;
    const_draw(9);
    walk_cut(start, s_wp, cut, 2);
}

/* The API fast path's general records (nv2a_api_queue_push): the methods a
 * taken-over function writes (SetTexture's, SetPixelShader's,
 * LoadVertexShader's, and runs the walker's block paths take: constants,
 * indices, immediate vertices) as words in the ring or as one record and
 * its marker. Both must leave the whole executor state the same at every
 * draw (s_full), in every mode, with walks cut at a marker; a record whose
 * words are not plain methods is refused (the methods are written instead). */
static uint32_t s_pw[2100], s_pn;
static void pw(uint32_t w) { s_pw[s_pn++] = w; }
static void ph(uint32_t method, uint32_t count, int noninc)
{
    pw((noninc ? 0x40000000u : 0u) | count << 18 | method);
}

static void push_block(int records, unsigned op)
{
    uint32_t i;
    if (records && nv2a_api_queue_push(s_wp, op, s_pw, s_pn > 3 ? 3 : s_pn,
                                       s_pw + (s_pn > 3 ? 3 : s_pn), s_pn > 3 ? s_pn - 3 : 0))
        put(NV2A_API_MARK);
    else
        for (i = 0; i < s_pn; i++)
            put(s_pw[i]);
    s_pn = 0;
}

static void push_texture(int records, uint32_t stage, uint32_t seed, int rect, int ctl0)
{
    ph(0x1B00 + 0x40 * stage, 2, 0);
    pw(0x00100000u + seed * 0x1000u);
    pw(0x0001022Au | (seed & 3u) << 4);
    if (rect) {
        ph(0x1B10 + 0x40 * stage, 1, 0);
        pw((seed % 7u + 1u) << 22);
        ph(0x1B1C + 0x40 * stage, 1, 0);
        pw((seed % 300u + 1u) << 16 | (seed % 200u + 1u));
    }
    if (ctl0) {
        ph(0x1B0C + 0x40 * stage, 1, 0);
        pw(seed & 1u ? 0x4003FFC0u : 0u);
    }
    push_block(records, NV2A_API_TEXTURE);
}

static void push_pshader(int records, uint32_t seed, int spec)
{
    uint32_t i;
    ph(0x0260, 8, 0);
    for (i = 0; i < 8; i++)
        pw(seed * 0x01010101u + i);
    ph(0x0A60, 32, 0);
    for (i = 0; i < 32; i++)
        pw((seed + i) * 0x00102030u);
    ph(0x17F8, 1, 0);
    pw(seed & 0xFFu);
    ph(0x1E20, 2, 0);
    pw(seed * 3u);
    pw(seed * 5u);
    ph(0x1E40, 9, 0);
    for (i = 0; i < 9; i++)
        pw(seed + 0x11u * i);
    ph(0x1E74, 2, 0);
    pw(seed & 0xFFFu);
    pw(seed << 12);
    if (spec) {
        ph(0x0288, 2, 0);
        pw(seed * 7u);
        pw(seed * 11u);
    }
    push_block(records, NV2A_API_PSHADER);
}

static void push_vshader(int records, uint32_t slot, uint32_t n4, uint32_t seed)
{
    uint32_t i, left = n4 * 4u;
    ph(0x1E9C, 1, 0);
    pw(slot);
    while (left) {
        uint32_t run = left < 32u ? left : 32u;
        ph(0x0B00, run, 0);
        for (i = 0; i < run; i++)
            pw(seed * 0x9E3779B9u + i * 0x01000193u);
        left -= run;
    }
    /* and constants in the same record: the block path's runs */
    ph(XCLOAD, 1, 0);
    pw(96u + seed % 40u);
    ph(XCONST, 12, 0);
    for (i = 0; i < 12; i++)
        pw(fbits((float)(seed + i) * 0.125f));
    ph(XCONST + 8u, 5, 1);
    for (i = 0; i < 5; i++)
        pw(fbits((float)i - (float)seed));
    push_block(records, NV2A_API_VSHADER);
}

/* A whole draw in one record: BEGIN_END, indices (the block path), END; and
 * one of immediate vertices (SET_VERTEX4F runs). */
static void push_draws(int records, uint32_t v)
{
    uint32_t i, k;
    ph(0x17FC, 1, 0);
    pw(5);
    ph(0x1800, 6, 1);
    for (i = 0; i < 6; i++, v += 2)
        pw((v & 0xFFFFu) | ((v + 1u) & 0xFFFFu) << 16);
    ph(0x17FC, 1, 0);
    pw(0);
    push_block(records, NV2A_API_TEXTURE);
    ph(0x17FC, 1, 0);
    pw(6);
    for (k = 0; k < 4; k++) {
        ph(0x1518, 4, 0);
        for (i = 0; i < 4; i++)
            pw(fbits((float)(v + k * 4u + i) * 0.5f));
    }
    ph(0x17FC, 1, 0);
    pw(0);
    push_block(records, NV2A_API_TEXTURE);
}

static void stream_push(int records)
{
    uint32_t start, cut[3], k;
    s_full = 1;
    nv2a_api_fast_set(records ? "all" : "none");
    start = s_wp = BASE;
    cut[0] = cut[1] = cut[2] = 0;
    for (k = 0; k < 6; k++) {
        push_texture(records, k & 3u, 17u * k + 1u, k & 1u, k % 3u == 0);
        const_draw(k);
        push_pshader(records, 5u * k + 2u, k & 1u);
        if (k == 2)
            cut[0] = s_wp;                          /* the next marker starts a walk */
        push_vshader(records, 3u * k, k + 1u, k);
        const_draw(k + 10u);
        push_draws(records, 40u * k);
        if (k == 4)
            cut[1] = s_wp - 4u;                     /* a walk ends at a marker */
    }
    /* Not plain methods: a jump, another subchannel, a software method: no
     * record, the words go into the ring as they are. */
    if (records) {
        static const uint32_t bad[][2] = { { 0x20000001u, 0 }, { 0x00042000u | 0x0200u, 7 },
                                           { 0x00040100u, 1 }, { 0x00081B00u, 1 } };
        for (k = 0; k < 4; k++)
            if (nv2a_api_queue_push(s_wp, NV2A_API_TEXTURE, bad[k], 2, NULL, 0)) {
                printf("FAIL push: a record of 0x%08X 0x%08X was taken\n", bad[k][0], bad[k][1]);
                exit(4);
            }
    }
    push_texture(records, 2, 99, 1, 1);
    push_texture(records, 3, 98, 0, 1);             /* two in a row */
    cut[2] = s_wp;
    const_draw(77);
    walk_cut(start, s_wp, cut, 3);
}

/* ---- recorded walks -------------------------------------------------- */

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(*len ? *len : 1);
    if (fread(b, 1, *len, f) != *len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

/* Replays every walk; the number of walks, -1 for a malformed file. With
 * `t` the time in the walker (the copy into guest memory not counted). */
static long replay_file(const char *path, double *t)
{
    size_t len, at = 8;
    uint8_t *b = slurp(path, &len);
    long walks = 0;
    uint32_t v;
    if (!b || len < 8 || memcmp(b, "PBRC", 4) || (memcpy(&v, b + 4, 4), v != 1)) {
        free(b);
        return -1;
    }
    while (at < len) {
        uint32_t w[4], i;
        struct timespec t0, t1;
        if (at + 16 > len || memcmp(b + at, "WALK", 4))
            break;
        memcpy(w, b + at, 16);
        at += 16;
        for (i = 0; i < w[3]; i++) {
            uint32_t r[2];
            if (at + 8 > len)
                break;
            memcpy(r, b + at, 8);
            at += 8;
            if (at + 4ull * r[1] > len)
                break;
            memcpy(s_mem + r[0], b + at, 4ull * r[1]);
            at += 4ull * r[1];
        }
        if (i < w[3])
            break;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        nv2a_pb_scan(w[1], w[2]);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (t)
            *t += (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
        walks++;
    }
    free(b);
    return at == len ? walks : -1;
}

/* ---- one pass, in a child process ------------------------------------ */

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

/* The stream `what` a word at a time (mode 0), with the index block path
 * (1, int029) or with both block paths (2); the draws' hashes, then a
 * trailer of counters, to `out`. Runs in a child. */
/* NV044 SET_MONOCHROME_COLOR0 (0x0310) on subchannel 5, as XDK D3D ends a
 * kick: the value latches into PGRAPH 0x400B10 whole, and DMA_GET moves to
 * the address it carries when that is where the walk is; a value naming
 * another address latches but leaves GET alone. Run in its own process. */
static int marker_case(void)
{
    static uint8_t xbe[0x1000];
    volatile uint32_t *regs;
    uint32_t start, at, v, bad = 0;

    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 2;
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    regs = (volatile uint32_t *)(s_mem + 0xFD000000u);
    recomp_env_set(RENV_PB_EXEC, "1");
    nv2a_pb_set_backend(&s_tb);
    nv2a_pb_exec_method(0, 0x0100, 0);
    s_wp = start = BASE;
    m1(0x0100, 0);
    at = s_wp & 0x0FFFFFFFu;                       /* the header's address */
    v = ((at * 8u | 0x13u) << 2) | 1u;
    hdr(0x0310, 1, 5, 0);
    put(v);
    m1(0x0100, 0);
    regs[0x800044u / 4] = 0x1234u;
    nv2a_pb_scan(start, s_wp);
    if (regs[0x400B10u / 4] != v || regs[0x800044u / 4] != at) {
        printf("  marker: 0x400B10 0x%08X (want 0x%08X), GET 0x%08X (want 0x%08X)\n",
               regs[0x400B10u / 4], v, regs[0x800044u / 4], at);
        bad++;
    }
    start = s_wp;
    v = (((at + 0x1000u) * 8u | 0x14u) << 2);      /* names somewhere else */
    hdr(0x0310, 1, 5, 0);
    put(v);
    regs[0x800044u / 4] = 0x1234u;
    nv2a_pb_scan(start, s_wp);
    if (regs[0x400B10u / 4] != v || regs[0x800044u / 4] != 0x1234u) {
        printf("  marker elsewhere: 0x400B10 0x%08X (want 0x%08X), GET 0x%08X (want 0x1234)\n",
               regs[0x400B10u / 4], v, regs[0x800044u / 4]);
        bad++;
    }
    printf("%s marker: NV044 0x0310 latch and DMA_GET\n", bad ? "FAIL" : "ok  ");
    return bad ? 1 : 0;
}

/* DMA_GET follows a long walk (nv2a_pb_scan.c get_follow): one walk over
 * 0x10000 bytes, as after a title ran ahead. The scan itself leaves GET where
 * it last put it, which must be within 0x3000 bytes of the end (D3D takes
 * 0x8000 to be safe). In a called block GET is in the block, as on the
 * console, with DMA_SUBROUTINE naming the way back; past a jump to the ring's
 * start, where no PUT has been, it is there at once. */
static int get_case(void)
{
    static uint8_t xbe[0x1000];
    volatile uint32_t *regs;
    uint32_t start, end, sub, i, get, bad = 0;

    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 2;
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    regs = (volatile uint32_t *)(s_mem + 0xFD000000u);
    recomp_env_set(RENV_PB_EXEC, "1");
    nv2a_pb_set_backend(&s_tb);
    nv2a_pb_exec_method(0, 0x0100, 0);
    s_wp = start = BASE;
    for (i = 0; i < 0x2000u; i++)
        m1(0x0100, 0);
    end = s_wp;
    regs[0x800044u / 4] = start & 0x0FFFFFFFu;
    nv2a_pb_scan(start, end);
    get = regs[0x800044u / 4];
    if (get > (end & 0x0FFFFFFFu) || (end & 0x0FFFFFFFu) - get > 0x3000u) {
        printf("  GET 0x%08X after a walk to 0x%08X\n", get, end & 0x0FFFFFFFu);
        bad++;
    }
    /* A call out of the ring, 0x4000 bytes of it, and back. */
    start = end;
    sub = BASE + 0x40000u;
    put(((sub & 0x0FFFFFFFu) & ~3u) | 2u);
    end = s_wp;
    s_wp = sub;
    for (i = 0; i < 0x800u; i++)
        m1(0x0100, 0);
    put(0x00020000u);
    regs[0x800044u / 4] = start & 0x0FFFFFFFu;
    nv2a_pb_scan(start, end);
    get = regs[0x800044u / 4];
    if (get < (sub & 0x0FFFFFFFu) || get > (sub & 0x0FFFFFFFu) + 0x4000u
            || (sub & 0x0FFFFFFFu) + 0x4000u - get > 0x3000u
            || (regs[0x324Cu / 4] & ~3u) != ((start & 0x0FFFFFFFu) + 4u)) {
        printf("  GET 0x%08X, DMA_SUBROUTINE 0x%08X in a called block\n", get, regs[0x324Cu / 4]);
        bad++;
    }
    /* The wrap: a jump to words below every PUT so far. */
    start = BASE + 0x20000u;
    s_wp = start;
    put(((BASE - 0x8000u) & 0x0FFFFFFFu) | 1u);
    s_wp = BASE - 0x8000u;
    for (i = 0; i < 0x200u; i++)
        m1(0x0100, 0);
    end = s_wp;
    regs[0x800044u / 4] = start & 0x0FFFFFFFu;
    nv2a_pb_scan(start, end);
    get = regs[0x800044u / 4];
    if (get < ((BASE - 0x8000u) & 0x0FFFFFFFu) || get >= (end & 0x0FFFFFFFu)) {
        printf("  GET 0x%08X after a jump to 0x%08X\n", get, (BASE - 0x8000u) & 0x0FFFFFFFu);
        bad++;
    }
    /* A fence release just into a walk: GET is at it, not a step behind. */
    start = s_wp = BASE + 0x30000u;
    m1(0x0100, 0);
    hdr(0x1D70, 1, 0, 0);
    i = s_wp & 0x0FFFFFFFu;
    put(0x1234u);
    m1(0x0100, 0);
    regs[0x800044u / 4] = start & 0x0FFFFFFFu;
    nv2a_pb_scan(start, s_wp);
    if (regs[0x800044u / 4] != i) {
        printf("  GET 0x%08X at a release at 0x%08X\n", regs[0x800044u / 4], i);
        bad++;
    }
    printf("%s get: DMA_GET follows a long walk\n", bad ? "FAIL" : "ok  ");
    return bad ? 1 : 0;
}

/* Draw merging (nv2a_pb_exec.c merge_end): three four-vertex fans with a
 * NOP between, a state method, then two triangle batches. Merged: two
 * draws, the fans as nv2a_prim_to_list's triangles (0,1,2 0,2,3 ...) and the
 * six triangle indices; RECOMP_DEBUG=draw_merge=0: five draws as sent. */
static struct { uint32_t prim, n; uint16_t idx[64]; } s_md[16];
static int s_mdn;

static void m_on_draw(const struct nv2a_pb_draw *d)
{
    if (s_mdn < 16) {
        s_md[s_mdn].prim = d->prim;
        s_md[s_mdn].n = d->idx_count;
        memcpy(s_md[s_mdn].idx, d->idx, (d->idx_count < 64 ? d->idx_count : 64) * 2u);
    }
    s_mdn++;
}

static const struct nv2a_pb_backend s_mb = { .on_draw = m_on_draw };

static int merge_case(int on)
{
    static uint8_t xbe[0x1000];
    static const uint16_t fans[] = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7, 8, 9, 10, 8, 10, 11 };
    uint32_t start, f, bad = 0;

    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 2;
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    recomp_env_set(RENV_PB_EXEC, "1");
    if (!on)
        recomp_env_set(RENV_DRAW_MERGE, "0");
    nv2a_pb_set_backend(&s_mb);
    nv2a_pb_exec_method(0, 0x0100, 0);
    s_wp = start = BASE;
    for (f = 0; f < 3; f++) {
        m1(0x17FC, 7);                             /* TRIANGLE_FAN */
        hdr(0x1800, 2, 0, 1);
        put((4u * f) | (4u * f + 1u) << 16);
        put((4u * f + 2u) | (4u * f + 3u) << 16);
        m1(0x17FC, 0);
        m1(0x0100, 0);
    }
    m1(0x0354, 0x203);                             /* DEPTH_FUNC: a state method */
    for (f = 0; f < 2; f++) {
        m1(0x17FC, 5);                             /* TRIANGLES */
        hdr(0x1800, 3, 0, 1);
        put(20u | 21u << 16);
        put(22u | 23u << 16);
        put(24u | 25u << 16);
        m1(0x17FC, 0);
    }
    nv2a_pb_scan(start, s_wp);
    if (on) {
        bad += s_mdn != 2;
        if (s_mdn >= 2) {
            bad += s_md[0].prim != 5 || s_md[0].n != 18 || memcmp(s_md[0].idx, fans, sizeof fans);
            bad += s_md[1].prim != 5 || s_md[1].n != 12;
        }
    } else {
        bad += s_mdn != 5;
        if (s_mdn >= 1)
            bad += s_md[0].prim != 7 || s_md[0].n != 4;
    }
    printf("%s merge %s: %d draws, the first prim %u with %u indices\n", bad ? "FAIL" : "ok  ",
           on ? "on" : "off", s_mdn, s_mdn ? s_md[0].prim : 0, s_mdn ? s_md[0].n : 0);
    return bad ? 1 : 0;
}

static const char *const s_mode[3] = { "word at a time", "index block path", "all block paths" };

static int pass(const char *what, int mode, const char *out, int reps)
{
    static uint8_t xbe[0x1000];
    uint32_t tr[8];
    double t = 0;
    int rep;

    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 2;
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    recomp_env_set(RENV_PB_EXEC, "1");
    recomp_env_set(RENV_PB_BLOCK, mode ? "1" : "0");
    recomp_env_set(RENV_PB_IMM, mode == 2 ? "1" : "0");
    recomp_env_set(RENV_PB_CONST, mode == 2 ? "1" : "0");
    nv2a_pb_set_backend(&s_tb);
    s_out = fopen(out, "wb");
    if (!s_out)
        return 2;
    s_bench = reps > 0;
    /* The executor's first method sets it up (its first-call path). */
    nv2a_pb_exec_method(0, 0x0100, 0);   /* NO_OPERATION */
    if (!strcmp(what, "split"))
        stream_split();
    else if (!strcmp(what, "overflow"))
        stream_overflow();
    else if (!strcmp(what, "inline"))
        stream_inline();
    else if (!strcmp(what, "other"))
        stream_other();
    else if (!strcmp(what, "limit"))
        stream_limit();
    else if (!strcmp(what, "imm"))
        stream_imm();
    else if (!strcmp(what, "const"))
        stream_const();
    else if (!strcmp(what, "api_methods"))
        stream_api(0);
    else if (!strcmp(what, "api_records"))
        stream_api(1);
    else if (!strcmp(what, "push_methods"))
        stream_push(0);
    else if (!strcmp(what, "push_records"))
        stream_push(1);
    else
        for (rep = 0; rep < (reps > 0 ? reps : 1); rep++)
            if (replay_file(what, &t) < 0)
                return 3;
    nv2a_pb_exec_idx_stats(&tr[0], &tr[1], &tr[2]);
    tr[3] = nv2a_pb_scan_stops();
    tr[4] = (uint32_t)s_draws;
    s_inl = vsh_hash(s_inl);
    s_inl = fnv(s_inl, &nv2a_pb_vsh_state()->const_dwords, 4);
    tr[5] = (uint32_t)s_inl;
    tr[6] = (uint32_t)(s_inl >> 32);
    tr[7] = 0xFFFFFFFFu;
    fwrite(tr, 4, 8, s_out);
    fclose(s_out);
    if (reps > 0)
        printf("  %s, %s: %d reps, %.3f ms in the walker (%.3f a pass)\n",
               what, s_mode[mode], reps, t * 1e3, t * 1e3 / reps);
    return 0;
}

static int run_pass(const char *self, const char *what, int mode, const char *out, int reps)
{
    pid_t p = fork();
    int st;
    (void)self;
    if (p == 0) {
        fflush(stdout);
        _exit(pass(what, mode, out, reps));
    }
    if (p < 0 || waitpid(p, &st, 0) != p)
        return 99;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 98;
}

/* The three passes of one stream; 1 when they agree. */
static int compare(const char *self, const char *what)
{
    char f[3][64];
    uint8_t *b[3];
    size_t l[3], i;
    int r[3], m, same = 1, ok = 1;
    for (m = 0; m < 3; m++) {
        snprintf(f[m], sizeof f[m], "/tmp/nv2a_pb_walk.%d.%d", (int)getpid(), m);
        r[m] = run_pass(self, what, m, f[m], 0);
        l[m] = 0;
        b[m] = slurp(f[m], &l[m]);
        unlink(f[m]);
        if (r[m] || !b[m] || l[m] < 32)
            ok = 0;
    }
    if (!ok) {
        printf("FAIL %s: a pass failed (exit %d, %d, %d)\n", what, r[0], r[1], r[2]);
        for (m = 0; m < 3; m++)
            free(b[m]);
        return 0;
    }
    for (m = 1; m < 3; m++)
        if (l[m] != l[0] || memcmp(b[m], b[0], l[0]))
            same = 0;
    {
        uint32_t tr[8];
        uint64_t dig = fnv(1469598103934665603ull, b[2], l[2] - 32);
        memcpy(tr, b[2] + l[2] - 32, 32);
        printf("%s %s: %u draws, largest batch %u, cut %u, past 0xFFFF %u, walks stopped %u,"
               " draws fnv1a %016llx, vertex state %08x%08x\n", same ? "ok  " : "FAIL", what,
               tr[4], tr[0], tr[1], tr[2], tr[3], (unsigned long long)dig, tr[6], tr[5]);
    }
    if (!same)
        for (m = 1; m < 3; m++) {
            for (i = 0; i < l[0] && i < l[m] && b[0][i] == b[m][i]; i++)
                ;
            if (i < l[0] || i < l[m])
                printf("     %s vs %s: first difference at byte %zu (draw %zu) of %zu / %zu\n",
                       s_mode[0], s_mode[m], i, i / 8, l[0], l[m]);
        }
    for (m = 0; m < 3; m++)
        free(b[m]);
    return same;
}

/* Two streams that must draw the same, in every mode (the API fast path's
 * records against the methods they stand for). */
static int compare_pair(const char *self, const char *a, const char *b)
{
    char f[2][64];
    uint8_t *buf[2];
    size_t l[2];
    int m, k, same = 1;
    for (m = 0; m < 3; m++) {
        for (k = 0; k < 2; k++) {
            snprintf(f[k], sizeof f[k], "/tmp/nv2a_pb_walk.%d.p%d", (int)getpid(), k);
            if (run_pass(self, k ? b : a, m, f[k], 0))
                same = 0;
            l[k] = 0;
            buf[k] = slurp(f[k], &l[k]);
            unlink(f[k]);
        }
        if (!buf[0] || !buf[1] || l[0] != l[1] || memcmp(buf[0], buf[1], l[0])) {
            size_t i = 0;
            while (buf[0] && buf[1] && i < l[0] && i < l[1] && buf[0][i] == buf[1][i])
                i++;
            printf("     %s: %s vs %s: first difference at byte %zu (draw %zu) of %zu / %zu\n",
                   s_mode[m], a, b, i, i / 8, l[0], l[1]);
            same = 0;
        }
        free(buf[0]);
        free(buf[1]);
    }
    printf("%s %s = %s in all three modes\n", same ? "ok  " : "FAIL", b, a);
    return same;
}

int main(int argc, char **argv)
{
    static const char *synth[] = { "split", "overflow", "inline", "other", "limit", "imm", "const",
                                   "api_records", "push_records" };
    int i, fails = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 2 && !strcmp(argv[1], "bench")) {
        int reps = argc > 3 ? atoi(argv[3]) : 5;
        char f[64];
        snprintf(f, sizeof f, "/tmp/nv2a_pb_walk.%d.bench", (int)getpid());
        for (i = 0; i < 3; i++)
            if (run_pass(argv[0], argv[2], i, f, reps))
                return 1;
        unlink(f);
        return 0;
    }
    for (i = 0; i < (int)(sizeof synth / sizeof synth[0]); i++)
        fails += !compare(argv[0], synth[i]);
    {
        pid_t p = fork();
        int st = 0;
        if (p == 0) {
            fflush(stdout);
            _exit(marker_case());
        }
        fails += p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0;
    }
    {
        pid_t p = fork();
        int st = 0;
        if (p == 0) {
            fflush(stdout);
            _exit(get_case());
        }
        fails += p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0;
    }
    for (i = 0; i < 2; i++) {
        pid_t p = fork();
        int st = 0;
        if (p == 0) {
            fflush(stdout);
            _exit(merge_case(i));
        }
        fails += p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0;
    }
    fails += !compare_pair(argv[0], "api_methods", "api_records");
    fails += !compare_pair(argv[0], "push_methods", "push_records");
    if (argc > 1)
        for (i = 1; i < argc; i++)
            fails += !compare(argv[0], argv[i]);
    else {
        /* NV2A_TEST_RECORDINGS=<dir> (the release gate): <dir>/race.pbrec,
         * the full recording kept outside git beside the golden frames; it
         * must be there when the variable is set. */
        const char *dir = getenv("NV2A_TEST_RECORDINGS");
        if (dir && *dir) {
            static char path[1024];
            snprintf(path, sizeof path, "%s/race.pbrec", dir);
            fails += !compare(argv[0], path);
            /* BO-282.12: the crash camera's spark shower, 4.1 M immediate-
             * mode headers; replayed when the set has it. */
            snprintf(path, sizeof path, "%s/race-crash.pbrec", dir);
            if (access(path, R_OK) == 0)
                fails += !compare(argv[0], path);
            else
                printf("skip %s: not in the recording set\n", path);
        }
#ifdef PB_WALK_DATA
        else if (access(PB_WALK_DATA, R_OK) == 0)
            fails += !compare(argv[0], PB_WALK_DATA);
        else
            printf("skip recorded: no NV2A_TEST_RECORDINGS and no %s (a recording is the"
                   " game's data and stays out of git)\n", PB_WALK_DATA);
#endif
    }
    printf("nv2a_pb_walk: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
