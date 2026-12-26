/*
 * nv2a_pb_api.c - the API fast path's record queue and its application by
 * the walker. See nv2a_pb_api.h.
 */
#include "nv2a_pb_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_env.h"
#include "nv2a_pb_state.h"   /* nv2a_pb_exec_const */
#include <stddef.h>

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_merge_flush(void);
extern int nv2a_pb_scan_blocks(void);
extern ptrdiff_t xbox_GetMemoryOffset(void);

volatile int g_recomp_api_fast = -1;     /* -1: switches not read yet (the first hook reads them) */

/* ---- the switch ---- */
static int      s_mask_read;
static unsigned s_game_mask;
static unsigned s_mask;

static int parse_list(const char *list, unsigned *mask)
{
    char name[32];
    int unknown = 0;
    const char *p = list;
    *mask = 0;
    while (p && *p) {
        size_t n = strcspn(p, ",");
        if (n && n < sizeof name) {
            memcpy(name, p, n);
            name[n] = '\0';
            if (!strcmp(name, "all") || !strcmp(name, "1"))
                *mask = NV2A_API_ALL;
            else if (!strcmp(name, "none") || !strcmp(name, "0"))
                *mask = 0;
            else if (!strcmp(name, "vsconst"))
                *mask |= NV2A_API_VSCONST;
            else if (!strcmp(name, "vshader"))
                *mask |= NV2A_API_VSHADER;
            else if (!strcmp(name, "pshader"))
                *mask |= NV2A_API_PSHADER;
            else if (!strcmp(name, "texture"))
                *mask |= NV2A_API_TEXTURE;
            else {
                fprintf(stderr, "[API] api_fast: unknown function \"%s\" (vsconst, vshader,"
                        " pshader, texture, all, none)\n", name);
                unknown++;
            }
        }
        p += n;
        if (*p == ',')
            p++;
    }
    return unknown;
}

int nv2a_api_fast_set(const char *list)
{
    /* Only note the game's list: the switches are read at the first hook.
     * Reading them here would read the environment, and recomp_env keeps the
     * first read, so a game's later setenv defaults (TD2002's
     * RECOMP_PB_BACKEND, RECOMP_FLIP_PACING, RECOMP_TRACE, set after this
     * call in its main) were lost [verified: TD2002 ran on the CPU
     * rasteriser with no [vulkan] lines, 2026-12-10]. */
    int u = parse_list(list, &s_game_mask);
    s_mask_read = 0;
    g_recomp_api_fast = -1;
    return u;
}

static int s_check = -1;

int nv2a_api_check(void)
{
    if (s_check < 0) {
        const char *e = recomp_env(RENV_API_FAST_CHECK);
        s_check = e && e[0] && e[0] != '0';
    }
    return s_check;
}

unsigned nv2a_api_fast_mask(void)
{
    if (!s_mask_read) {
        const char *e = recomp_env(RENV_API_FAST);
        s_mask = s_game_mask;
        if (e)
            parse_list(e, &s_mask);
        s_mask_read = 1;
        g_recomp_api_fast = s_mask != 0;
        if (s_mask) {
            static int once;
            if (!once++)
                atexit(nv2a_api_report);
        }
        if (s_mask)
            fprintf(stderr, "[API] api_fast: taking over%s%s%s%s%s\n",
                    (s_mask & NV2A_API_VSCONST) ? " SetVertexShaderConstant" : "",
                    (s_mask & NV2A_API_VSHADER) ? " LoadVertexShader" : "",
                    (s_mask & NV2A_API_PSHADER) ? " SetPixelShader" : "",
                    (s_mask & NV2A_API_TEXTURE) ? " SetTexture" : "",
                    nv2a_api_check() ? " (check: the methods are written too, and each record"
                                       " is compared with them)" : "");
    }
    return s_mask;
}

/* ---- the queue: one producer at a time (a lock), the walker consumes ---- */
#define REC_N    16384u                 /* records (power of two) */
#define DATA_N   (1u << 22)             /* dwords of payload, 16 MB */

typedef struct {
    uint32_t va;            /* the marker's stream address (64 MB window) */
    uint32_t op;            /* NV2A_API_* */
    uint32_t push;          /* 1: the payload is the methods' words (nv2a_api_queue_push) */
    uint32_t slot, n;       /* vsconst: CONSTANT_LOAD value; payload dwords */
    uint32_t saved;         /* words the guest did not write */
    uint32_t check;         /* api_fast_check: the methods follow the marker */
    uint64_t data;          /* payload start (absolute, in dwords) */
} Rec;

static Rec       s_rec[REC_N];
static uint32_t *s_data;
static volatile uint64_t s_rw, s_rr;    /* records written, read */
static volatile uint64_t s_dw, s_dr;    /* payload dwords written (padding included), read */
static volatile int s_lock;
static nv2a_api_stats s_st;

#define VA_MASK 0x03FFFFFCu

static void lock(void)
{
    while (__atomic_exchange_n(&s_lock, 1, __ATOMIC_ACQUIRE))
        ;
}
static void unlock(void) { __atomic_store_n(&s_lock, 0, __ATOMIC_RELEASE); }

/* One record: payload a[0..na) then b[0..nb). */
static int queue(uint32_t mark_va, unsigned op, int push, uint32_t slot, const uint32_t *a,
                 uint32_t na, const uint32_t *b, uint32_t nb, uint32_t words_saved)
{
    uint64_t rr, dr, dw, pos;
    uint32_t n = na + nb;
    Rec *r;

    if (n > DATA_N / 4)
        return 0;
    lock();
    if (!s_data) {
        s_data = (uint32_t *)malloc((size_t)DATA_N * 4u);
        if (!s_data) {
            unlock();
            return 0;
        }
    }
    rr = __atomic_load_n(&s_rr, __ATOMIC_ACQUIRE);
    dr = __atomic_load_n(&s_dr, __ATOMIC_ACQUIRE);
    dw = s_dw;
    pos = dw % DATA_N;
    if (pos + n > DATA_N)
        dw += DATA_N - pos;             /* the payload never wraps */
    if (s_rw - rr >= REC_N || dw + n - dr > DATA_N) {
        s_st.full++;
        unlock();
        return 0;
    }
    if (na)
        memcpy(s_data + dw % DATA_N, a, (size_t)na * 4u);
    if (nb)
        memcpy(s_data + dw % DATA_N + na, b, (size_t)nb * 4u);
    r = &s_rec[s_rw % REC_N];
    r->va = mark_va & VA_MASK;
    r->op = op;
    r->push = (uint32_t)push;
    r->slot = slot;
    r->n = n;
    r->saved = words_saved;
    r->check = (uint32_t)nv2a_api_check();
    r->data = dw;
    s_dw = dw + n;
    s_st.queued++;
    __atomic_store_n(&s_rw, s_rw + 1, __ATOMIC_RELEASE);
    unlock();
    return 1;
}

int nv2a_api_queue_vsconst(uint32_t mark_va, uint32_t slot, const uint32_t *w, uint32_t n,
                           uint32_t words_saved)
{
    return queue(mark_va, NV2A_API_VSCONST, 0, slot, w, n, NULL, 0, words_saved);
}

/* A plain method header: incrementing or not, subchannel 0 (the 3D
 * object), not a jump, call or return; the methods the records may carry. */
static int plain_hdr(uint32_t h)
{
    uint32_t m = h & 0x1FFCu;
    if ((h & 0xE0030003u) != 0u && (h & 0xE0030003u) != 0x40000000u)
        return 0;
    if ((h >> 13) & 7u)
        return 0;
    /* no software method, notify, flip, wait or semaphore of the object's
     * own (0x0100..0x017C), no semaphore release (0x1D6C, 0x1D70), and not
     * the marker's slot */
    return m >= 0x0180u && m != 0x1D6Cu && m != 0x1D70u && m != (NV2A_API_MARK & 0x1FFCu);
}

int nv2a_api_words_ok(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb)
{
    uint32_t i = 0, n = na + nb;
#define W(k) ((k) < na ? a[k] : b[(k) - na])
    while (i < n) {
        uint32_t h = W(i), cnt = (h >> 18) & 0x7FFu;
        if (!plain_hdr(h) || cnt > n - i - 1u)
            return 0;
        i += 1u + cnt;
    }
#undef W
    return 1;
}

int nv2a_api_queue_push(uint32_t mark_va, unsigned op, const uint32_t *a, uint32_t na,
                        const uint32_t *b, uint32_t nb)
{
    if (!nv2a_api_words_ok(a, na, b, nb))
        return 0;
    return queue(mark_va, op, 1, 0, a, na, b, nb, na + nb - 1u);
}

/* What the walker would have run for the methods the function writes:
 * CONSTANT_LOAD, then SET_TRANSFORM_CONSTANT from 0x0B80 incrementing in
 * runs of at most 32 (each a header of its own), as the block path takes
 * them (nv2a_pb_exec_const), word by word where it does not. */
static void apply_vsconst(const Rec *r)
{
    const uint32_t *w = s_data + r->data % DATA_N;
    uint32_t left = r->n;

    nv2a_pb_exec_merge_flush();     /* its state lands outside the methods */
    nv2a_pb_exec_method(0, 0x1EA4u, r->slot);
    while (left) {
        uint32_t run = left < 32u ? left : 32u, m = 0x0B80u, i = 0;
        while (i < run) {
            uint32_t k = nv2a_pb_exec_const(m, 0, w + i, run - i);
            if (!k) {
                nv2a_pb_exec_method(0, m, w[i]);
                k = 1;
            }
            i += k;
            m += 4u * k;
        }
        w += run;
        left -= run;
    }
}

/* api_fast_check: the words after the marker are the methods the record
 * stands for, written by the function's own body. 1 when they are exactly
 * what the record holds (headers, CONSTANT_LOAD's value, every constant). */
static uint32_t s_bad_logged;
static int check_vsconst(const Rec *r, uint32_t va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint32_t *d = s_data + r->data % DATA_N;
    uint32_t p = va + 4u, left = r->n, i, bad = 0, w0;
    uint32_t want_hdr;
#define NEXT() ({ uint32_t w_ = *(const uint32_t *)(mem + p); p += 4u; w_; })
    /* The body's reservation may wrap the ring first: a jump right after
     * the marker. Nothing else in the methods is a jump (data words can
     * look like one). */
    w0 = *(const uint32_t *)(mem + p);
    if ((w0 & 3u) == 1u)
        p = 0x80000000u | (w0 & 0x03FFFFFCu);
    if (NEXT() != 0x00041EA4u) bad = 1;
    else if (NEXT() != r->slot) bad = 2;
    else if (!left) {
        if (NEXT() != 0x00000B80u) bad = 3;
    } else
        while (left && !bad) {
            uint32_t run = left < 32u ? left : 32u;
            want_hdr = (run << 18) | 0x0B80u;
            if (NEXT() != want_hdr) { bad = 4; break; }
            for (i = 0; i < run; i++)
                if (NEXT() != d[i]) { bad = 5; break; }
            d += run;
            left -= run;
        }
#undef NEXT
    if (bad && s_bad_logged++ < 8)
        fprintf(stderr, "[API] check: record at 0x%08X (slot %u, %u dwords) differs from the"
                " methods after it (step %u)\n", va, r->slot, r->n, bad);
    return !bad;
}

/* A general record: its words as the walker runs them from the ring
 * (nv2a_pb_scan.c): with its block paths on, index and inline-array runs,
 * immediate vertex runs and transform constants in blocks as far as the
 * executor takes them; every other word, and every word with them off,
 * through nv2a_pb_exec_method. The words passed nv2a_api_words_ok, so there
 * is nothing else in them. */
static void apply_push(const Rec *r)
{
    const uint32_t *w = s_data + r->data % DATA_N, *end = w + r->n;
    int blocks = nv2a_pb_scan_blocks();

    while (w < end) {
        uint32_t h = *w++, left = (h >> 18) & 0x7FFu, m = h & 0x1FFCu;
        int noninc = (h & 0xE0000000u) == 0x40000000u;
        while (left) {
            uint32_t k = 0;
            if (!blocks) {
                /* word by word */
            } else if (noninc && (m == 0x1800u || m == 0x1818u)) {
                if (nv2a_pb_exec_run(m, w, left))
                    k = left;
            } else if (!noninc && m - 0x1500u < 0x600u) {
                k = nv2a_pb_exec_imm(m, w, left);
            } else if (m - 0x0B80u < 0x80u) {
                k = nv2a_pb_exec_const(m, noninc, w, left);
            }
            if (!k) {
                nv2a_pb_exec_method(0, m, *w);
                k = 1;
            }
            w += k;
            left -= k;
            if (!noninc)
                m += 4u * k;
        }
    }
}

/* api_fast_check for a general record: the words after the marker are
 * exactly its payload. A jump right after the marker (the body's
 * reservation wrapped the ring first) is followed, as for vsconst. */
static int check_push(const Rec *r, uint32_t va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint32_t *d = s_data + r->data % DATA_N;
    uint32_t p = va + 4u, i, w0;

    w0 = *(const uint32_t *)(mem + p);
    if ((w0 & 3u) == 1u)
        p = 0x80000000u | (w0 & 0x03FFFFFCu);
    for (i = 0; i < r->n; i++, p += 4u)
        if (*(const uint32_t *)(mem + p) != d[i])
            break;
    if (i < r->n && s_bad_logged++ < 8)
        fprintf(stderr, "[API] check: record at 0x%08X (function bit 0x%X, %u words) differs"
                " from the methods after it at word %u (0x%08X, the record 0x%08X)\n", va,
                r->op, r->n, i, *(const uint32_t *)(mem + p), d[i]);
    return i == r->n;
}

int nv2a_api_marker(uint32_t va)
{
    uint64_t rr = s_rr;
    Rec *r;

    if (rr == __atomic_load_n(&s_rw, __ATOMIC_ACQUIRE)) {
        s_st.stray++;
        return 0;
    }
    r = &s_rec[rr % REC_N];
    if (r->va != (va & VA_MASK)) {
        s_st.stray++;
        return 0;
    }
    if (r->check) {
        /* The methods follow and run as always; the record is only
         * compared with them. */
        if (r->push ? check_push(r, va) : check_vsconst(r, va))
            s_st.checked_ok++;
        else
            s_st.checked_bad++;
    } else {
        unsigned b;
        if (r->push)
            apply_push(r);
        else
            apply_vsconst(r);
        s_st.applied++;
        s_st.words_saved += r->saved;
        for (b = 0; b < NV2A_API_NOPS; b++)
            if (r->op == 1u << b)
                s_st.op_applied[b]++;
    }
    __atomic_store_n(&s_dr, r->data + r->n, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rr, rr + 1, __ATOMIC_RELEASE);
    return 1;
}

void nv2a_api_drop(void)
{
    uint64_t w;
    lock();
    w = s_rw;
    if (w != s_rr) {
        s_st.dropped += w - s_rr;
        __atomic_store_n(&s_dr, s_dw, __ATOMIC_RELEASE);
        __atomic_store_n(&s_rr, w, __ATOMIC_RELEASE);
    }
    unlock();
}

void nv2a_api_note_state(int result)
{
    if (result > 0)
        __atomic_add_fetch(&s_st.state_ok, 1, __ATOMIC_RELAXED);
    else if (result == 0)
        __atomic_add_fetch(&s_st.state_bad, 1, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&s_st.state_skipped, 1, __ATOMIC_RELAXED);
}

void nv2a_api_note_fallback(void)
{
    __atomic_add_fetch(&s_st.fallback, 1, __ATOMIC_RELAXED);
}

void nv2a_api_get_stats(nv2a_api_stats *out)
{
    *out = s_st;
}

void nv2a_api_report(void)
{
    if (!s_mask)
        return;
    fprintf(stderr, "[API] api_fast: %llu records queued, %llu applied, %llu push-buffer words"
            " not written or decoded, %llu stray markers, %llu dropped, %llu queue-full fallbacks;"
            " check: %llu records equal to their methods, %llu not\n",
            (unsigned long long)s_st.queued, (unsigned long long)s_st.applied,
            (unsigned long long)s_st.words_saved, (unsigned long long)s_st.stray,
            (unsigned long long)s_st.dropped, (unsigned long long)s_st.full,
            (unsigned long long)s_st.checked_ok, (unsigned long long)s_st.checked_bad);
    fprintf(stderr, "[API] api_fast: applied by function: vsconst %llu, vshader %llu, pshader %llu,"
            " texture %llu; handlers that let the body run %llu; check, guest state after the"
            " body as the handler would leave it: %llu equal, %llu not, %llu not compared\n",
            (unsigned long long)s_st.op_applied[0], (unsigned long long)s_st.op_applied[1],
            (unsigned long long)s_st.op_applied[2], (unsigned long long)s_st.op_applied[3],
            (unsigned long long)s_st.fallback, (unsigned long long)s_st.state_ok,
            (unsigned long long)s_st.state_bad, (unsigned long long)s_st.state_skipped);
}
