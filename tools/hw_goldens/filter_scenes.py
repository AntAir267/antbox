"""Scenes for texture filtering and depth state (ANTBOX.md "Sweep 3 (2026-12-21): texture filtering
and depth"), ported from abaire/nxdk_pgraph_tests (MIT) at commit
4996137, as pgraph_scenes.py's are (tests/hw_goldens/PROVENANCE.md): each builder names the test
function it follows, through pgraph.Host.

SCENES: name -> (golden path, builder, compare options), merged into scenes.SCENES.
"""
import pgraph
from pgraph import Host, W, H
from pgraph_scenes import shader

SCENES = {}

SZ_A8R8G8B8, LU_A8R8G8B8 = 0x06, 0x12


# ---- Texture anisotropy (texture_anisotropy_tests.cpp: Test; #430) -----------------------------
# A checkerboard floor to the horizon, point sampled from one level, with SET_TEXTURE_CONTROL0's
# maximum anisotropy 1, 2, 4 or 8. The console averages along the footprint whatever the min filter.
def anisotropy(level):
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    size = 128
    texels = [0] * (size * size)
    pgraph.rgba_checkerboard(texels, size, 0, 0, size, size, 0xFFFFFF00, 0xFF663333, 4)
    tex = host.add_blob(pgraph.swizzle(texels, size, size))
    host.texture_stage(0, tex, fmt=SZ_A8R8G8B8, size=(size, size, 1), wrap=(1, 1, 3), aniso=level)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.prepare_draw(0xFE202020)
    host.begin(pgraph.QUADS)
    for u, v, x, z in ((0.0, 0.0, -4.0, 200.0), (1.0, 0.0, 4.0, 200.0),
                       (1.0, 32.0, 4.0, 0.0), (0.0, 32.0, -4.0, 0.0)):
        host.set_texcoord0_2f(u, v)
        host.set_vertex(x, -1.5, z)
    host.end()
    return host.finish()


# cpu takes the console's own taps: what is left is texel edges a tap lands on (0.3-0.9% of the
# floor). A GPU's taps are its own, and its texel edges (1): how much contrast is left counts there.
# Golden 102 / 78 / 65 / 60 at 1x / 2x / 4x / 8x; an RDNA 3.5 card 77 / 64 / 60, RTX 4070 89 / 73 / 57: the
# tolerances let both in, and neither card's next lower level.
for _n, _bad, _con in ((1, 100, 0), (2, 150, 12.0), (4, 150, 9.0), (8, 400, 3.0)):
    SCENES['aniso_Anisotropy-%d' % _n] = (
        'Texture_anisotropy/Anisotropy-%d.png' % _n, (lambda n: lambda: anisotropy(n))(_n),
        {'max_bad': _bad, 'gpu': {'contrast': _con, 'region': (250, 256, 390, 360)} if _n > 1
         else {'max_bad': 400}})


# ---- W buffer (wbuf_tests.cpp: Test, CreateGeometryTests; #442) --------------------------------
# A primitive in screen space drawn W-buffered into Z24S8 with the polygon offset's bias and slope,
# the depth compared with the zeta surface the console wrote (the tests' _ZB.png).
_NEAR, _FAR = (16809768.0, 325.8057861328125), (16572698.0, 58.379993438720703)
WBUF_PRIMS = {
    'FloorQuad': (pgraph.QUADS, [(53.1875, -34.3125) + _NEAR, (586.75, -34.3125) + _NEAR,
                                 (1808.6875, 453.0) + _FAR, (-1168.6875, 453.0) + _FAR]),
    'RoofQuad': (pgraph.QUADS, [(-1168.6875, 0.0) + _FAR, (1808.6875, 0.0) + _FAR,
                                (586.75, 487.3125) + _NEAR, (53.1875, 487.3125) + _NEAR]),
    'WallQuad': (pgraph.QUADS, [(637.3125, -26.8125) + _NEAR, (637.3125, 506.75) + _NEAR,
                                (150.0, 1728.6875) + _FAR, (150.0, -1248.6875) + _FAR]),
    'TriH': (pgraph.TRIANGLES, [v for i, x in enumerate(range(160, 640, 20)) for v in (
        (x + 0.5, i + 0.5, 325.0, 325.0), (x + 10.5, i + 0.5, 325.0, 325.0),
        (x + 0.5, i + 200.0, 58.0, 58.0))]),
}


def show_zeta(host):
    """The Z24S8 surface over the whole frame: its dwords read as LU_A8R8G8B8, R and G as they are
    (depth bits 15:8 and 7:0) and A (bits 23:16) in blue."""
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_MASK, 0)
    host.m(pgraph.POLY_OFFSET_FILL_ENABLE, 0)
    host.m(pgraph.CONTROL0, 0x100000)
    host.m(pgraph.WINDOW_CLIP_H, W << 16)
    host.set_blend(False)
    host.texture_stage(0, pgraph.ZETA, fmt=LU_A8R8G8B8, image=(W, H))
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.combiner_control(1)
    host.m(pgraph.COMBINER_FACTOR0, 0xFFFFFF00)
    host.m(pgraph.COMBINER_FACTOR1, 0x000000FF)
    host.input_color_combiner(0, (pgraph.SRC_TEX0, False, 0), (pgraph.SRC_C0, False, 0),
                              (pgraph.SRC_TEX0, True, 0), (pgraph.SRC_C1, False, 0))
    host.final_combiner0_just(pgraph.SRC_R0)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.begin(pgraph.QUADS)
    for x, y in ((0.0, 0.0), (W, 0.0), (W, H), (0.0, H)):
        host.set_texcoord0_2f(x, y)
        host.set_vertex(x, y, 0.0, 1.0)
    host.end()


def wbuf(prim, bias, slope):
    """WBufTests::Test, WBuf24D, V1, clip left 150. SET_CLIP_MAX is the format's maximum, not 16
    times it: nothing drawn here reaches either."""
    host = Host('z24s8')
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.m(pgraph.WINDOW_CLIP_H, (W - 1) << 16 | 150)
    host.m(pgraph.WINDOW_CLIP_V, (H - 1) << 16)
    host.prepare_draw(0xFF251135)
    host.m(pgraph.CULL_FACE_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 1)
    host.m(pgraph.DEPTH_MASK, 1)
    host.m(pgraph.DEPTH_FUNC, 0x203)                          # LEQUAL
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    host.m(pgraph.STENCIL_MASK, 0)
    host.m(pgraph.ZMIN_MAX_CONTROL, 0x10)                     # ZCLAMP_EN CLAMP
    host.mf(pgraph.CLIP_MIN, 0.0)
    host.mf(pgraph.CLIP_MAX, 16777215.0)
    host.m(pgraph.CONTROL0, 0x100000 | 1 << 16)
    host.mf(pgraph.POLYGON_OFFSET_BIAS, 16.0 if bias else 0.0)
    host.mf(pgraph.POLYGON_OFFSET_SCALE_FACTOR, 65536.0 if slope else 0.0)
    host.m(pgraph.POLY_OFFSET_FILL_ENABLE, int(bias or slope))
    size = 256
    texels = [0] * (size * size)
    pgraph.rgba_checkerboard(texels, size, 0, 0, size, size)
    tex = host.add_blob(pgraph.swizzle(texels, size, size))
    host.texture_stage(0, tex, fmt=SZ_A8R8G8B8, size=(size, size, 1), wrap=(1, 1, 3))
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_TEX0, True)
    kind, verts = WBUF_PRIMS[prim]
    host.begin(kind)
    for v in verts:
        host.set_vertex(*v)
    host.end()
    show_zeta(host)
    return host.finish()


# The offset is the triangle's own: a constant times the slope of w at one of its first pixels. WallQuad's
# other triangle (x 497 up) takes it 6 px further along than the rule used here (nv2a_wbuf_slope), 10%
# off, so its region stops short of it. The edges' last pixels are a rasteriser's own on a GPU.
for _p in WBUF_PRIMS:
    for _b, _s in ((0, 0), (1, 0), (0, 1), (1, 1)):
        _n = 'WBuf24D_%s_V1_ZB%d_ZS%d' % (_p, _b, _s)
        # FloorQuad to the unit, so a lost bias (16 units) shows beside the slope
        _o = {'zeta_rel': 0.0 if _p == 'FloorQuad' else 0.005}
        if _p == 'WallQuad':
            _o['region'] = (0, 0, 490, H)
        SCENES['wbuf_' + _n] = ('W_buffering/%s_ZB.png' % _n,
                                (lambda p, b, s: lambda: wbuf(p, b, s))(_p, _b, _s), _o)
