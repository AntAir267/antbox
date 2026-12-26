/*
 * xbox_api_d3d.c - XDK D3D8 functions AntBox runs natively (the API fast
 * path, nv2a_pb_api.h; ANTBOX.md "API fast-path pilot (TD2002)").
 *
 * Each handler is called by a hook tools/recomp --api-fast puts at the top
 * of the matched function (xdk/api_fast.toml names the function, the XDK
 * builds and the data it needs). It runs with the guest's registers in
 * g_eax... and its stack at g_esp, as the function would. Handled: it does
 * the function's guest-visible work, pops its frame as its `ret` would and
 * returns 1; the recompiled body is skipped. Not handled (switch off, no
 * room): it changes nothing and returns 0, and the body runs.
 *
 * Every offset is per XDK build and checked against that build's code
 * (cited at each); a handler is listed only for the builds it was checked on.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xbox_memory_layout.h"   /* RECOMP_TLS */
#include "nv2a_pb_api.h"

extern RECOMP_TLS uint32_t g_esp;
extern ptrdiff_t xbox_GetMemoryOffset(void);

static inline uint8_t *gp(uint32_t va)
{
    return (uint8_t *)xbox_GetMemoryOffset() + va;
}
static inline uint32_t rd32(uint32_t va) { uint32_t v; memcpy(&v, gp(va), 4); return v; }
static inline void wr32(uint32_t va, uint32_t v) { memcpy(gp(va), &v, 4); }

/* D3DDevice_SetVertexShaderConstant(INT Register, CONST void *pData,
 * DWORD ConstantCount), XDK 4361, stdcall (ret 12). TDGame 0x000E8A40 and
 * the front end's 0x000AF290 [verified: their recompiled bodies, 2026-12-07]:
 *   dev = *D3D_pDevice; slot = Register + 96; n = ConstantCount * 4 dwords;
 *   unless dev->Flags (+8) has 0x10, the constants are copied into the
 *   device's shadow at dev + 0xB98 + slot * 16;
 *   then n + 0x1A dwords are reserved (XMETAL_StartPushCount: [dev+0] the
 *   push pointer, [dev+4] its threshold) and written: CONSTANT_LOAD (0x1EA4)
 *   = slot, then SET_TRANSFORM_CONSTANT (0x0B80) runs of 32, a header each;
 *   [dev+0] moves past them.
 * Here: the shadow copy, the same; the methods become one record and one
 * marker word, written where they would have started. With the marker not
 * clear of the threshold the body runs instead (it then makes room). */
int xbox_api_SetVertexShaderConstant_4361(uint32_t d3d_pdevice)
{
    uint32_t esp = g_esp;
    uint32_t reg = rd32(esp + 4), data = rd32(esp + 8), count = rd32(esp + 12);
    uint32_t dev, slot, n, push, words;

    if (!(nv2a_api_fast_mask() & NV2A_API_VSCONST))
        return 0;
    dev = rd32(d3d_pdevice);
    slot = reg + 0x60u;
    n = count * 4u;
    push = rd32(dev + 0);
    if (!dev || n > 4u * 192u || push + 4u >= rd32(dev + 4))
        return 0;
    words = 2u + (n + 31u) / 32u + n;        /* the methods it would write */
    if (n == 0)
        words = 3u;                          /* CONSTANT_LOAD and an empty run */
    if (!nv2a_api_queue_vsconst(push, slot, (const uint32_t *)gp(data), n, words - 1u))
        return 0;
    wr32(push, NV2A_API_MARK);
    wr32(dev + 0, push + 4u);
    if (nv2a_api_check())
        return 0;           /* the body writes the methods after the marker */
    if (!(*gp(dev + 8) & 0x10u))
        memmove(gp(dev + 0xB98u + slot * 16u), gp(data), (size_t)n * 4u);
    g_esp = esp + 16u;                       /* ret 12 */
    return 1;
}

/* ---- handlers that check the code they stand in for ----------------------
 *
 * The handlers below were written from TD2002's two XBEs (XDK 4361), whose
 * D3D functions are the same code but for the addresses of D3D's globals and
 * the call targets. Before its first call a handler compares the function's
 * code in guest memory with what it was written from: a hash of its bytes
 * with those operands zeroed (tools/xdk/api_sig.py prints it; no XDK code is
 * kept here), and the same for each callee whose work it does itself. The
 * addresses it needs (D3D_pDevice, D3D's dirty flags, the render-state
 * shadow) are read out of the operands, and the operands that must name the
 * same global are checked to. Any other code (another 4361 title built
 * differently, a patched function): the handler never takes a call.
 *
 * The work is put in two lists first, the guest stores the body would do
 * (gw) and the methods it would write (the record), then:
 *   - normally the stores are done, the record queued, the marker written
 *     where the methods would have started, and the frame popped;
 *   - with RECOMP_DEBUG=api_fast_check=1 the record and marker are queued
 *     and written as usual, then the handler calls the recompiled body
 *     itself (it writes its methods after the marker, which the walker
 *     compares with the record) and compares guest memory afterwards with
 *     the stores it would have done: the D3D device, the globals it names
 *     and every address it would have written hold exactly the values the
 *     handler predicted, and nothing else in them changed
 *     (nv2a_api_note_state). */

typedef void (*recomp_func_t)(void);
extern recomp_func_t recomp_lookup(uint32_t xbox_va);

typedef struct {
    uint32_t n;                 /* bytes */
    uint64_t hash;              /* FNV-1a 64 of the bytes, the operands below zeroed */
    uint16_t abs_off[8];        /* 4-byte address operands (read into the handler's slots) */
    uint8_t  nabs;
    uint16_t rel_off[6];        /* rel32 call/jmp operands */
    uint8_t  nrel;
} CodeSig;

/* 1 when the code at va has the signature; its address operands into abs[],
 * its call targets into rel[]. */
static int code_sig(uint32_t va, const CodeSig *s, uint32_t *abs, uint32_t *rel)
{
    const uint8_t *b;
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t k, a = 0, r = 0;

    if (va < 0x10000u || va > 0x0FFFFFFFu)
        return 0;
    b = gp(va);
    for (k = 0; k < s->n; k++) {
        int masked = 0;
        if (a < s->nabs && k >= s->abs_off[a] && k < s->abs_off[a] + 4u)
            masked = 1;
        if (r < s->nrel && k >= s->rel_off[r] && k < s->rel_off[r] + 4u)
            masked = 1;
        h ^= masked ? 0u : b[k];
        h *= 0x100000001B3ull;
        if (a < s->nabs && k == s->abs_off[a] + 3u) {
            if (abs)
                abs[a] = rd32(va + s->abs_off[a]);
            a++;
        }
        if (r < s->nrel && k == s->rel_off[r] + 3u) {
            if (rel)
                rel[r] = va + s->rel_off[r] + 4u + rd32(va + s->rel_off[r]);
            r++;
        }
    }
    return h == s->hash;
}

/* Signatures, XDK 4361 (TD2002 TDGame.xbe / Default.xbe, 2026-12-10).
 * XBOX_API_TEST_SIGS: the replacement check (tools/replace_check) builds
 * this file with the signatures of its stand-in originals instead (no XDK
 * code may be kept in the toolkit to lift); the handlers are otherwise the
 * same code. Never defined in a build of the runtime. */
#ifdef XBOX_API_TEST_SIGS
#include XBOX_API_TEST_SIGS
#else
static const CodeSig k_sig_lvs = {          /* D3DDevice_LoadVertexShader 0x000E85D0 / 0x000AEE20 */
    84, 0x3CAC3E20CB7859F2ull, { 0x3 }, 1, { 0x1D, 0x2A }, 2 };
static const CodeSig k_sig_lvs_shadow = {   /* its shadow copy 0x000E8040 / 0x000AE890 */
    170, 0x80D3499A63FA7230ull, { 0xE }, 1, { 0 }, 0 };
static const CodeSig k_sig_reserve = {      /* its push-buffer reservation 0x000EDE90 / 0x000B1DE0 */
    72, 0x5042EB0E52DD4929ull, { 0x1D }, 1, { 0x41 }, 1 };
static const CodeSig k_sig_ps = {           /* D3DDevice_SetPixelShader 0x000EB560 / 0x000B09E0 */
    458, 0x3A1D49E957517AB9ull, { 0x9, 0x1E, 0x2A, 0x40, 0x45, 0xB1, 0x1B2, 0x1BF }, 8,
    { 0x4B, 0x57, 0x60, 0xC2, 0xCF }, 5 };
static const CodeSig k_sig_tex = {          /* D3DDevice_SetTexture 0x000EADC0 / 0x000AE000 */
    378, 0x75DD6A17134736D1ull, { 0xC, 0x80, 0x8C, 0x134, 0x142, 0x15E, 0x16B }, 7,
    { 0x3F, 0x5A, 0xA5 }, 3 };
#endif

/* The guest stores a handler would do, in order (a later store to the same
 * address wins). */
#define GW_MAX 1600u
typedef struct { uint32_t va, v; } GW;
static RECOMP_TLS GW t_gw[GW_MAX];
static RECOMP_TLS uint32_t t_ngw;
static RECOMP_TLS int t_over;          /* more stores than GW_MAX: decline */
static RECOMP_TLS int t_in_body;       /* check mode: the body runs, the handler stands back */

static void gw(uint32_t va, uint32_t v)
{
    if (t_ngw < GW_MAX)
        t_gw[t_ngw++] = (GW){ va, v };
    else
        t_over = 1;
}
/* The value at va once the stores so far are done. */
static uint32_t cur(uint32_t va)
{
    uint32_t i = t_ngw;
    while (i--)
        if (t_gw[i].va == va)
            return t_gw[i].v;
    return rd32(va);
}
static int stored(uint32_t va)
{
    uint32_t i;
    for (i = 0; i < t_ngw; i++)
        if (t_gw[i].va == va)
            return 1;
    return 0;
}

/* Check mode: the regions compared before and after the body. */
typedef struct { uint32_t va, n; } Region;
/* The device's first 0x2200 bytes: every field the bodies above store to
 * (0x0, 0xC + 4 * stage, 0x370..0x37C, 0xA78 + 4 * stage, the constant and
 * program shadows from 0xB98 to 0x2018) [verified: their disassembly].
 * Past it lie fields other threads move while a body runs (the vblank and
 * swap bookkeeping at 0x22EC, 0x241C, 0x245C..0x2474: one call in ~1500 saw
 * them change in a TD2002 race when the device was compared to 0x2AD0). */
#define DEV_SPAN 0x2200u
#define SNAP_MAX ((DEV_SPAN + 0x1D8u + 4u) / 4u)
static RECOMP_TLS uint32_t t_snap[SNAP_MAX];

static uint32_t s_state_logged;

/* Check mode: call the recompiled body at `self` (its hook sees t_in_body
 * and lets it run) with the same `nargs` stack arguments and return
 * address, then compare. The device's push pointer at dev_push the body
 * moves past its methods (want_push); when it is elsewhere the body made
 * room first, which moves other bookkeeping, and the call is not compared. */
static void check_by_body(const char *name, uint32_t self, uint32_t nargs, const Region *rg,
                          uint32_t nrg, uint32_t dev_push, uint32_t want_push)
{
    recomp_func_t fn = recomp_lookup(self);
    uint32_t esp = g_esp, i, j, k, bad = 0, bad_va = 0, bad_want = 0, bad_got = 0;

    for (i = 0, k = 0; i < nrg; i++) {
        memcpy(&t_snap[k], gp(rg[i].va), rg[i].n);
        k += rg[i].n / 4u;
    }
    if (!fn) {
        nv2a_api_note_state(-1);
        for (i = 0; i < t_ngw; i++)
            wr32(t_gw[i].va, t_gw[i].v);
        g_esp = esp + 4u + 4u * nargs;
        return;
    }
    g_esp = esp - 4u * (1u + nargs);
    for (i = 0; i <= nargs; i++)
        wr32(g_esp + 4u * i, rd32(esp + 4u * i));
    t_in_body = 1;
    fn();
    t_in_body = 0;
    if (g_esp != esp && s_state_logged++ < 8)
        fprintf(stderr, "[API] check: %s's body left esp 0x%08X, not 0x%08X\n", name, g_esp, esp);
    g_esp = esp + 4u + 4u * nargs;         /* the outer function's ret */
    if (rd32(dev_push) != want_push) {
        nv2a_api_note_state(-1);
        return;
    }
    /* every predicted store holds */
    for (i = 0; i < t_ngw && !bad; i++)
        if (rd32(t_gw[i].va) != cur(t_gw[i].va)) {
            bad = 1;
            bad_va = t_gw[i].va;
            bad_want = cur(bad_va);
            bad_got = rd32(bad_va);
        }
    /* and nothing else in the regions changed */
    for (i = 0, k = 0; i < nrg && !bad; i++)
        for (j = 0; j < rg[i].n / 4u; j++, k++) {
            uint32_t va = rg[i].va + 4u * j, want;
            if (va == dev_push)
                continue;
            want = stored(va) ? cur(va) : t_snap[k];
            if (want != rd32(va)) {
                bad = 2;
                bad_va = va;
                bad_want = want;
                bad_got = rd32(va);
                break;
            }
        }
    nv2a_api_note_state(!bad);
    if (bad && s_state_logged++ < 16)
        fprintf(stderr, "[API] check: %s: after the body 0x%08X holds 0x%08X, the handler would"
                " leave 0x%08X (%s)\n", name, bad_va, bad_got, bad_want,
                bad == 1 ? "a store it predicted" : "a store it did not predict");
}

/* The end of a handler that took the call: the record is queued (by the
 * caller) and the marker written; the stores are done, or in check mode the
 * body runs and is compared. */
static void finish(const char *name, uint32_t self, uint32_t nargs, uint32_t dev, uint32_t push,
                   uint32_t nwords, const Region *rg, uint32_t nrg)
{
    uint32_t i;
    wr32(push, NV2A_API_MARK);
    wr32(dev, push + 4u);
    if (nv2a_api_check()) {
        check_by_body(name, self, nargs, rg, nrg, dev, push + 4u + 4u * nwords);
        return;
    }
    for (i = 0; i < t_ngw; i++)
        wr32(t_gw[i].va, t_gw[i].v);
    g_esp += 4u + 4u * nargs;
}

/* The room a handler needs beyond the body's own: one word (the marker
 * before the body's methods) in check mode. */
static uint32_t chk(void) { return nv2a_api_check() ? 4u : 0u; }

/* The signature checks, once per function address. */
typedef struct { uint32_t self; int ok; uint32_t a[8]; } SigCache;

static int sig_once(SigCache *c, uint32_t self, const char *name,
                    int (*verify)(uint32_t, uint32_t *))
{
    if (c->self != self) {
        int ok = verify(self, c->a);
        fprintf(stderr, "[API] %s at 0x%08X: %s\n", name, self,
                ok ? "the code the handler was written from" : "other code: not taken over");
        c->ok = ok;
        __atomic_store_n(&c->self, self, __ATOMIC_RELEASE);
    }
    return c->ok;
}

/* D3DDevice_LoadVertexShader(DWORD Handle, DWORD Address), XDK 4361,
 * stdcall (ret 8) [verified: TDGame 0x000E85D0, Default 0x000AEE20]:
 *   dev = *D3D_pDevice; vs = Handle - 1;
 *   unless dev->Flags (+8) has 0x10, the shadow copy (0x000E8040): it walks
 *   the program's own push-buffer words at vs + 0x114 up to a zero header
 *   (the count is the header's bits from 18 up); a count of 1 points the
 *   constant shadow at dev + 0xB98 + word * 16; a header whose low 16 bits
 *   are 0x0B00 (SET_TRANSFORM_PROGRAM) copies its words to the program
 *   shadow, dev + 0x1798 + Address * 16 onwards; any other header's words go
 *   to the constant shadow; both move on;
 *   n = [vs + 0xC]; room for n + 2 words (0x000EDE90: the body makes room
 *   when push + 4 * (n + 2) is not below the threshold [dev + 4] + 0x200);
 *   PROGRAM_LOAD (0x1E9C) = Address, then the n words from vs + 0x114.
 * Not taken: no room, a shadow copy through the constant pointer before a
 * count of 1 set it (it starts as Address itself), a walk past 4096 words
 * or GW_MAX stores, words that are not plain methods. */
static int verify_lvs(uint32_t self, uint32_t *a)
{
    uint32_t rel[2], sa[1], ra[1];
    if (!code_sig(self, &k_sig_lvs, a, rel))
        return 0;
    if (!code_sig(rel[0], &k_sig_lvs_shadow, sa, NULL) || sa[0] != a[0])
        return 0;
    return code_sig(rel[1], &k_sig_reserve, ra, NULL);
}

int xbox_api_LoadVertexShader_4361(uint32_t self)
{
    static SigCache sc;
    uint32_t esp = g_esp, handle, addr, dev, vs, n, push;
    Region rg[1];

    if (t_in_body || !(nv2a_api_fast_mask() & NV2A_API_VSHADER))
        return 0;
    if (!sig_once(&sc, self, "D3DDevice_LoadVertexShader", verify_lvs))
        return 0;
    handle = rd32(esp + 4);
    addr = rd32(esp + 8);
    dev = rd32(sc.a[0]);
    vs = handle - 1u;
    t_ngw = 0;
    t_over = 0;
    if (!dev)
        goto decline;
    n = rd32(vs + 0xCu);
    push = rd32(dev);
    /* check mode: the body runs after the marker, so it needs the room
     * one word further on (else it makes room first, and the methods after
     * the marker are not its own) */
    if (n > 4096u || push + 4u * (n + 2u) + chk() >= rd32(dev + 4u) + 0x200u)
        goto decline;
    if (!(*gp(dev + 8u) & 0x10u)) {
        uint32_t p = vs + 0x114u, prog = dev + 0x1798u + (addr << 4), cst = 0, h, cnt, i;
        uint32_t walked = 0;
        int cst_set = 0;
        h = rd32(p);
        for (;;) {
            cnt = h >> 18;
            p += 4u;
            if (cnt == 1u) {
                cst = (rd32(p) << 4) + dev + 0xB98u;
                cst_set = 1;
            } else if ((h & 0xFFFFu) == 0x0B00u) {
                if (cnt > 4096u)
                    goto decline;
                for (i = 0; i < cnt; i++)
                    gw(prog + 4u * i, rd32(p + 4u * i));
                prog += 4u * cnt;
            } else {
                if ((!cst_set && cnt) || cnt > 4096u)
                    goto decline;
                for (i = 0; i < cnt; i++)
                    gw(cst + 4u * i, rd32(p + 4u * i));
                cst += 4u * cnt;
            }
            walked += 1u + cnt;
            if (t_over || walked > 4096u)
                goto decline;
            h = rd32(p + 4u * cnt);
            p += 4u * cnt;
            if (!h)
                break;
        }
    }
    {
        const uint32_t head[2] = { 0x00041E9Cu, addr };
        if (!nv2a_api_queue_push(push, NV2A_API_VSHADER, head, 2,
                                 (const uint32_t *)gp(vs + 0x114u), n))
            goto decline;
    }
    rg[0] = (Region){ dev, DEV_SPAN };
    finish("LoadVertexShader", self, 2, dev, push, n + 2u, rg, 1);
    return 1;
decline:
    nv2a_api_note_fallback();
    return 0;
}

/* D3DDevice_SetPixelShader(DWORD Handle), XDK 4361, stdcall (ret 4)
 * [verified: TDGame 0x000EB560, Default 0x000B09E0]. With a shader, after
 * one (the old [dev + 0x370] not 0), and room ([dev] below [dev + 4]):
 *   [dev+0x370] = Handle; def = [Handle + 8];
 *   [dev+0x374] = def[0x24] | def[0x20]; [dev+0x378] = def[0xEC] & 0x100;
 *   [dev+0x37C] = def[0xD8]; dirty |= 0x4000;
 *   methods: 0x0260 x8 = def[0x00..], 0x0A60 x32 = def[0x28..], 0x17F8 =
 *   def[0xA8], 0x1E20 x2 = def[0xAC..], 0x1E40 x9 = def[0xB4..], 0x1E74 x2 =
 *   def[0xDC..], and when [dev+0x374] is not 0, 0x0288 x2 = def[0x20..];
 *   unless dev->Flags has 0x10: the render-state shadow's first 0x39 dwords
 *   = def[0..], and its dword at +0x1D4 = def[0xD8].
 * Not taken: no shader (Handle 0) or none before (the body sets the
 * combiner's defaults then), no room. */
static int verify_ps(uint32_t self, uint32_t *a)
{
    if (!code_sig(self, &k_sig_ps, a, NULL))
        return 0;
    /* a: the device pointer, dirty flags x3, the texture-factor state,
     * dirty flags, the render-state shadow, its dword at +0x1D4 */
    return a[1] == a[2] && a[1] == a[3] && a[1] == a[5] && a[7] == a[6] + 0x1D4u;
}

int xbox_api_SetPixelShader_4361(uint32_t self)
{
    static SigCache sc;
    uint32_t esp = g_esp, h, dev, old, push, def, v374, w[0x40], nw = 0, i, dirty, rs;
    Region rg[3];

    if (t_in_body || !(nv2a_api_fast_mask() & NV2A_API_PSHADER))
        return 0;
    if (!sig_once(&sc, self, "D3DDevice_SetPixelShader", verify_ps))
        return 0;
    dirty = sc.a[1];
    rs = sc.a[6];
    h = rd32(esp + 4);
    dev = rd32(sc.a[0]);
    t_ngw = 0;
    t_over = 0;
    if (!dev || !h)
        goto decline;
    old = rd32(dev + 0x370u);
    push = rd32(dev);
    if (!old || push + chk() >= rd32(dev + 4u))
        goto decline;
    gw(dev + 0x370u, h);
    def = rd32(h + 8u);
    v374 = rd32(def + 0x24u) | rd32(def + 0x20u);
    gw(dev + 0x374u, v374);
    gw(dev + 0x378u, rd32(def + 0xECu) & 0x100u);
    gw(dev + 0x37Cu, rd32(def + 0xD8u));
    gw(dirty, cur(dirty) | 0x4000u);
    w[nw++] = 0x00200260u;
    for (i = 0; i < 8u; i++)
        w[nw++] = rd32(def + 4u * i);
    w[nw++] = 0x00800A60u;
    for (i = 0; i < 32u; i++)
        w[nw++] = rd32(def + 0x28u + 4u * i);
    w[nw++] = 0x000417F8u;
    w[nw++] = rd32(def + 0xA8u);
    w[nw++] = 0x00081E20u;
    w[nw++] = rd32(def + 0xACu);
    w[nw++] = rd32(def + 0xB0u);
    w[nw++] = 0x00241E40u;
    for (i = 0; i < 9u; i++)
        w[nw++] = rd32(def + 0xB4u + 4u * i);
    w[nw++] = 0x00081E74u;
    w[nw++] = rd32(def + 0xDCu);
    w[nw++] = rd32(def + 0xE0u);
    if (v374) {
        w[nw++] = 0x00080288u;
        w[nw++] = rd32(def + 0x20u);
        w[nw++] = rd32(def + 0x24u);
    }
    if (!(*gp(dev + 8u) & 0x10u)) {
        for (i = 0; i < 0x39u; i++)
            gw(rs + 4u * i, rd32(def + 4u * i));
        gw(sc.a[7], rd32(def + 0xD8u));
    }
    if (!nv2a_api_queue_push(push, NV2A_API_PSHADER, w, nw, NULL, 0))
        goto decline;
    rg[0] = (Region){ dev, DEV_SPAN };
    rg[1] = (Region){ dirty, 4u };
    rg[2] = (Region){ rs, 0x1D8u };
    finish("SetPixelShader", self, 1, dev, push, nw, rg, 3);
    return 1;
decline:
    nv2a_api_note_fallback();
    return 0;
}

/* D3DDevice_SetTexture(DWORD Stage, D3DBaseTexture *pTexture), XDK 4361,
 * stdcall (ret 8) [verified: TDGame 0x000EADC0, Default 0x000AE000]:
 *   old = [dev + 0xA78 + Stage*4]; if old: [old+8] = [dev+0x30] and its
 *   reference count drops ([old] -= 0x80000; when ([old] & 0x78FFFF) is
 *   then 0 the body frees it: not taken); the slot = pTexture;
 *   none: SET_TEXTURE_CONTROL0(Stage) (0x1B0C + Stage*0x40) = 0,
 *   [dev + 0xC + Stage*4] = -1, dirty |= 0x4800;
 *   else: [tex] += 0x80000; SET_TEXTURE_OFFSET, FORMAT(Stage) = tex[4],
 *   tex[0xC]; with a size (tex[0x10], a linear texture) CONTROL1 = the pitch
 *   ((byte tex[0x13] + 1) * 64) << 16 and IMAGE_RECT = (width << 16) |
 *   height; when the format's bits 0xF4 differ from [dev + 0xC + Stage*4]
 *   they go there, dirty |= 0x4000, and with no old texture CONTROL0(Stage)
 *   = [dev + 0x360 + Stage*4], dirty |= 0x800.
 * Room: [dev] below [dev + 4], else the body makes room (not taken). */
static int verify_tex(uint32_t self, uint32_t *a)
{
    if (!code_sig(self, &k_sig_tex, a, NULL))
        return 0;
    return a[1] == a[2] && a[1] == a[3] && a[1] == a[4] && a[1] == a[5] && a[1] == a[6];
}

int xbox_api_SetTexture_4361(uint32_t self)
{
    static SigCache sc;
    uint32_t esp = g_esp, stage, tex, dev, old, push, dirty, w[12], nw = 0, slot;
    Region rg[2];

    if (t_in_body || !(nv2a_api_fast_mask() & NV2A_API_TEXTURE))
        return 0;
    if (!sig_once(&sc, self, "D3DDevice_SetTexture", verify_tex))
        return 0;
    dirty = sc.a[1];
    stage = rd32(esp + 4);
    tex = rd32(esp + 8);
    dev = rd32(sc.a[0]);
    t_ngw = 0;
    t_over = 0;
    if (!dev)
        goto decline;
    slot = dev + 0xA78u + stage * 4u;
    old = rd32(slot);
    if (old && !((rd32(old) - 0x80000u) & 0x78FFFFu))
        goto decline;
    push = rd32(dev);
    if (push + chk() >= rd32(dev + 4u))
        goto decline;
    if (old) {
        gw(old + 8u, rd32(dev + 0x30u));
        gw(old, rd32(old) - 0x80000u);
    }
    gw(slot, tex);
    if (!tex) {
        w[nw++] = (stage << 6) + 0x41B0Cu;
        w[nw++] = 0;
        gw(dev + 0xCu + stage * 4u, 0xFFFFFFFFu);
        gw(dirty, cur(dirty) | 0x4800u);
    } else {
        uint32_t size, fb;
        gw(tex, cur(tex) + 0x80000u);
        w[nw++] = (stage + 0x206Cu) << 6;
        w[nw++] = cur(tex + 4u);
        w[nw++] = cur(tex + 0xCu);
        size = cur(tex + 0x10u);
        if (size) {
            uint32_t wd = (size & 0xFFFu) + 1u, ht = ((size >> 12) & 0xFFFu) + 1u;
            uint32_t pitch = (((cur(tex + 0x10u) >> 24) & 0xFFu) + 1u) << 6 << 16;
            w[nw++] = (stage << 6) + 0x41B10u;
            w[nw++] = pitch;
            w[nw++] = (stage << 6) + 0x41B1Cu;
            w[nw++] = (wd << 16) | ht;
        }
        fb = cur(tex + 0xCu) & 0xF4u;
        if (cur(dev + 0xCu + stage * 4u) != fb) {
            gw(dev + 0xCu + stage * 4u, fb);
            gw(dirty, cur(dirty) | 0x4000u);
            if (!old) {
                w[nw++] = (stage << 6) + 0x41B0Cu;
                w[nw++] = cur(dev + 0x360u + stage * 4u);
                gw(dirty, cur(dirty) | 0x800u);
            }
        }
    }
    if (!nv2a_api_queue_push(push, NV2A_API_TEXTURE, w, nw, NULL, 0))
        goto decline;
    rg[0] = (Region){ dev, DEV_SPAN };
    rg[1] = (Region){ dirty, 4u };
    finish("SetTexture", self, 2, dev, push, nw, rg, 2);
    return 1;
decline:
    nv2a_api_note_fallback();
    return 0;
}
