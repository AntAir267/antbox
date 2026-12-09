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
            else {
                fprintf(stderr, "[API] api_fast: unknown function \"%s\" (vsconst, all, none)\n", name);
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
    int u = parse_list(list, &s_game_mask);
    s_mask_read = 0;
    nv2a_api_fast_mask();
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
            fprintf(stderr, "[API] api_fast: taking over%s%s\n",
                    (s_mask & NV2A_API_VSCONST) ? " SetVertexShaderConstant" : "",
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
    uint32_t slot, n;       /* vsconst: CONSTANT_LOAD value, dword count */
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

int nv2a_api_queue_vsconst(uint32_t mark_va, uint32_t slot, const uint32_t *w, uint32_t n,
                           uint32_t words_saved)
{
    uint64_t rr, dr, dw, pos;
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
    memcpy(s_data + dw % DATA_N, w, (size_t)n * 4u);
    r = &s_rec[s_rw % REC_N];
    r->va = mark_va & VA_MASK;
    r->op = NV2A_API_VSCONST;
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

/* What the walker would have run for the methods the function writes:
 * CONSTANT_LOAD, then SET_TRANSFORM_CONSTANT from 0x0B80 incrementing in
 * runs of at most 32 (each a header of its own), as the block path takes
 * them (nv2a_pb_exec_const), word by word where it does not. */
static void apply_vsconst(const Rec *r)
{
    const uint32_t *w = s_data + r->data % DATA_N;
    uint32_t left = r->n;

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
        if (r->op == NV2A_API_VSCONST) {
            if (check_vsconst(r, va))
                s_st.checked_ok++;
            else
                s_st.checked_bad++;
        }
    } else {
        if (r->op == NV2A_API_VSCONST)
            apply_vsconst(r);
        s_st.applied++;
        s_st.words_saved += r->saved;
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
}
