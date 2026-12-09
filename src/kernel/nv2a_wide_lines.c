/* BO-385: lines one guest pixel wide at any render scale, for the GPU
 * backends (nv2a_backend_common.h has the why and the contract). Its own
 * file: it runs the CPU vertex program (nv2a_vsh_cpu.c), which the unit
 * tests that link nv2a_backend_common.c do not carry. */
#include "nv2a_backend_common.h"
#include "nv2a_vsh_cpu.h"
#include "recomp_env.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* BO-385: lines one guest pixel wide at any render scale (the header); since
 * branch rasterfix at 1x too, for the hardware's line pixels
 * (nv2a_line_quad), which no host line mode draws. */
int nv2a_wide_lines(const struct nv2a_pb_vsh *v, enum nv2a_topology topo, uint32_t w, uint32_t hw)
{
    static int on = -1;

    if (on < 0) {
        const char *e = recomp_env(RENV_WIDE_LINES);
        on = !(e && e[0] == '0');
    }
    return on && topo == NV2A_TOPO_LINES && hw >= w && !v->fog_enable;
}

/* The same with fog on too, for a pass-through stage that sends the fog
 * distance nv2a_lines_expand leaves in w (Vulkan's and the native
 * renderer's vs_pass; the frozen Metal one does not). */
int nv2a_wide_lines_fog(const struct nv2a_pb_vsh *v, enum nv2a_topology topo,
                        uint32_t w, uint32_t hw)
{
    if (!v->fog_enable)
        return nv2a_wide_lines(v, topo, w, hw);
    {
        static int on = -1;
        if (on < 0) {
            const char *e = recomp_env(RENV_WIDE_LINES);
            on = !(e && e[0] == '0');
        }
        return on && topo == NV2A_TOPO_LINES && hw >= w;
    }
}

uint32_t nv2a_lines_expand(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                           const uint32_t *lidx, uint32_t n, uint32_t lo, uint32_t count,
                           const uint8_t *mem, float *out, uint32_t *oidx)
{
    /* The pass-through inputs: position, colours, the four texture sets. */
    static const int pass[NV2A_WL_F4] = { 0, 3, 4, 9, 10, 11, 12 };
    static const int all[NV2A_VSH_INPUTS] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    static float *in, (*c)[4];
    static uint8_t *okv;
    static uint32_t cap;
    const int nin = d->program ? NV2A_VSH_INPUTS : NV2A_WL_F4;
    uint32_t i, k = 0, nv = 0;

    if (count > cap) {
        float *a = (float *)realloc(in, (size_t)count * NV2A_VSH_INPUTS * 16u);
        uint8_t *b = a ? (uint8_t *)realloc(okv, count) : NULL;
        if (a)
            in = a;
        if (!b)
            return 0;
        okv = b;
        cap = count;
    }
    if (!c && !(c = (float (*)[4])malloc(sizeof v->c)))
        return 0;
    nv2a_vtx_gather(d, d->program ? all : pass, nin, lo, count, v->inl, mem, in);
    if (d->program) {
        /* The program writes constants only with CXT_WRITE_EN: a copy, so a
         * batch's own writes stay out of the state the GPU draws with. */
        memcpy(c, v->c, sizeof v->c);
        for (i = 0; i < count; i++) {
            float *x = in + (size_t)i * NV2A_VSH_INPUTS * 4u;
            Nv2aVshOut o;
            int q, t;

            nv2a_vsh_run_fog((const uint32_t (*)[4])v->prog, v->start, c, v->cxt_write,
                             (const float (*)[4])x, v->fog_carry, &o);
            /* As the software rasteriser's vsh_transform: w 0 is 1, the
             * colours clamped, oD1 (0, 0, 0, 1) without specular. */
            if (o.o[NV2A_VSH_O_POS][3] == 0.0f)
                o.o[NV2A_VSH_O_POS][3] = 1.0f;
            okv[i] = o.ok && o.o[NV2A_VSH_O_POS][3] > 0.0f;
            for (q = 0; q < 4; q++)
                okv[i] &= isfinite(o.o[NV2A_VSH_O_POS][q]) != 0;
            x[0] = o.o[NV2A_VSH_O_POS][0], x[1] = o.o[NV2A_VSH_O_POS][1];
            x[2] = o.o[NV2A_VSH_O_POS][2];
            /* w: with fog on, the fog distance (oFog.x), which vs_pass sends
             * on for the per-pixel fog function as the GLSL program does (an
             * infinite one as +-2^126, D3D8_GLSL_FOG; nv2a_wide_lines_fog);
             * else 1/w as before. vs_pass draws at w 1 either way. */
            if (v->fog_enable) {
                float fd = o.o[NV2A_VSH_O_FOG][0];
                x[3] = isinf(fd) ? (fd > 0.0f ? 8.507059e37f : -8.507059e37f)
                                 : nv2a_fog_dist_clamp(fd);
            } else {
                x[3] = 1.0f / o.o[NV2A_VSH_O_POS][3];
            }
            for (q = 0; q < 4; q++) {
                float a = o.o[NV2A_VSH_O_D0][q], b = o.o[NV2A_VSH_O_D1][q];
                x[4 + q] = a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
                x[8 + q] = b < 0.0f ? 0.0f : b > 1.0f ? 1.0f : b;
                for (t = 0; t < 4; t++)
                    x[12 + 4 * t + q] = o.o[NV2A_VSH_O_T0 + t][q];
            }
            if (!v->spec_enable) {
                x[8] = x[9] = x[10] = 0.0f;
                x[11] = 1.0f;
            } else if (!(v->light_ctl & (1u << 17))) {
                x[11] = 1.0f;
            }
        }
    } else {
        for (i = 0; i < count; i++) {
            const float *x = in + (size_t)i * NV2A_WL_F4 * 4u;
            okv[i] = isfinite(x[0]) && isfinite(x[1]) && isfinite(x[2]);
        }
    }
    for (i = 0; i + 1 < n; i += 2) {
        uint32_t a = lidx[i], b = lidx[i + 1], e;
        const float *pa, *pb;
        float qx[4], qy[4];
        /* corners a + o, a - o, b + o, b - o in nv2a_line_quad's order */
        static const int pick[4] = { 3, 0, 2, 1 };

        if (a >= count || b >= count || !okv[a] || !okv[b])
            continue;
        pa = in + (size_t)a * nin * 4u;
        pb = in + (size_t)b * nin * 4u;
        /* The hardware's line (nv2a_line_quad) from the 1/16-snapped ends,
         * its ties moved a 1/256 pixel step (a GPU's sub-pixel grid) to
         * where the hardware puts them. vs_pass leaves the corners as they
         * are (pt.w). A line of no length draws nothing. */
        if (!nv2a_line_quad(nv2a_snap16(pa[0]), nv2a_snap16(pa[1]),
                            nv2a_snap16(pb[0]), nv2a_snap16(pb[1]),
                            nv2a_line_width(v), 1.0f / 256.0f, 0.0f, qx, qy))
            continue;
        for (e = 0; e < 4; e++) {
            const float *p = e < 2 ? pa : pb;
            float *o = out + (size_t)(nv + e) * NV2A_WL_F4 * 4u;
            memcpy(o, p, NV2A_WL_F4 * 16u);
            o[0] = qx[pick[e]];
            o[1] = qy[pick[e]];
            if (!d->program && v->fog_enable)
                o[3] = 1.0f;               /* pre-transformed: no fog distance, factor 1 */
        }
        /* Each triangle starts at an `a` corner: under flat shading the
         * pair's first end is the provoking one (nv2a_prim_to_list_pv). */
        oidx[k++] = nv, oidx[k++] = nv + 1, oidx[k++] = nv + 2;
        oidx[k++] = nv + 1, oidx[k++] = nv + 3, oidx[k++] = nv + 2;
        nv += 4;
    }
    return k;
}

/* Polygon modes on the GPU renderers (nv2a_backend_common.h). */
uint32_t nv2a_poly_outline(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                           const struct nv2a_poly_plan *p, uint32_t lo, uint32_t count,
                           const uint8_t *mem, uint32_t *out)
{
    static const int all[NV2A_VSH_INPUTS] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    static const int pos[1] = { 0 };
    static float *in, *xy, (*c)[4];
    static uint8_t *okv;
    static uint32_t cap;
    struct nv2a_outline_face f;
    const int nin = d->program ? NV2A_VSH_INPUTS : 1;
    uint32_t i;

    if (!p->cull)
        return nv2a_prim_to_outline(d->prim, d->idx, d->idx_count, lo, d->edge,
                                    nv2a_edge_flag(v), p->points, NULL, out);
    if (count > cap) {
        float *a = (float *)realloc(in, (size_t)count * NV2A_VSH_INPUTS * 16u);
        float *b = a ? (float *)realloc(xy, (size_t)count * 8u) : NULL;
        uint8_t *o = b ? (uint8_t *)realloc(okv, count) : NULL;
        if (a)
            in = a;
        if (b)
            xy = b;
        if (!o)
            return 0;
        okv = o;
        cap = count;
    }
    if (!c && !(c = (float (*)[4])malloc(sizeof v->c)))
        return 0;
    nv2a_vtx_gather(d, d->program ? all : pos, nin, lo, count, v->inl, mem, in);
    if (d->program)
        memcpy(c, v->c, sizeof v->c);      /* the batch's own writes stay out */
    for (i = 0; i < count; i++) {
        const float *x = in + (size_t)i * nin * 4u;
        float px = x[0], py = x[1], w = 1.0f;
        if (d->program) {
            Nv2aVshOut o;
            nv2a_vsh_run_fog((const uint32_t (*)[4])v->prog, v->start, c, v->cxt_write,
                             (const float (*)[4])x, v->fog_carry, &o);
            px = o.o[NV2A_VSH_O_POS][0];
            py = o.o[NV2A_VSH_O_POS][1];
            w = o.o[NV2A_VSH_O_POS][3] == 0.0f ? 1.0f : o.o[NV2A_VSH_O_POS][3];
            okv[i] = o.ok != 0;
        } else {
            okv[i] = 1;
        }
        okv[i] = okv[i] && w > 0.0f && isfinite(px) && isfinite(py);
        xy[2 * i] = px;
        xy[2 * i + 1] = py;
    }
    f.xy = xy;
    f.ok = okv;
    f.cull = p->cull;
    f.cw_front = v->front_face == 0x900;
    return nv2a_prim_to_outline(d->prim, d->idx, d->idx_count, lo, d->edge,
                                nv2a_edge_flag(v), p->points, &f, out);
}
