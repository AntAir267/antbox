"""Scenes for the renderer batch of the 2026-12-13 sweep (ANTBOX.md "Sweep 2026-12-13 batch 2:
renderer"), ported from abaire/nxdk_pgraph_tests (MIT) at commit
400ac7a0c930ea92ff41e10d32b935f2a634b3ae, as pgraph_scenes.py's are (tests/hw_goldens/PROVENANCE.md):
each builder names the test function it follows call for call, through pgraph.Host and the
pbkitplusplus calls (abaire/pbkitplusplus cdbd10de, MIT) written out below.

SCENES: name -> (golden path, builder, compare options), merged into scenes.SCENES.
"""
import struct

import pgraph
from pgraph import Host, W, H
from pgraph_scenes import shader

SCENES = {}

# SetVertexDataArrayFormat types (NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_*).
T_UB_D3D, T_S1, T_F, T_UB_OGL, T_S32K, T_CMP = 0, 1, 2, 4, 5, 6

# The 2D engine, on the subchannels XDK D3D binds it to (nv2a_pb_exec.c subch_class: image blit
# on 2, surfaces-2D on 3; a capture has no SET_OBJECT, and DMA handle 0 is base 0).
SUBCH_BLIT, SUBCH_SURF2D = 2, 3
NV09F_OPERATION, NV09F_POINT_IN, NV09F_POINT_OUT, NV09F_SIZE = 0x02FC, 0x0300, 0x0304, 0x0308
NV062_DMA_SRC, NV062_DMA_DST = 0x0184, 0x0188
NV062_FORMAT, NV062_PITCH, NV062_OFFSET_SRC, NV062_OFFSET_DST = 0x0300, 0x0304, 0x0308, 0x030C
NV062_A8R8G8B8 = 0x0A
NV09F_SRCCOPY = 3


def set_attr(host, index, typ, size, stride, offset=None):
    """surface_as_vertex_array_tests.cpp SetVertexAttribute."""
    host.m(pgraph.VERTEX_DATA_ARRAY_FORMAT + 4 * index, typ | size << 4 | stride << 8)
    if size and offset is not None:
        host.m(pgraph.VERTEX_DATA_ARRAY_OFFSET + 4 * index, offset & 0x03FFFFFF)


def clear_attr(host, index):
    set_attr(host, index, T_F, 0, 0)


def draw_arrays(host, prim, count, start=0):
    """surface_as_vertex_array_tests.cpp DrawArrays."""
    host.m(pgraph.BREAK_VERTEX_BUFFER_CACHE, 0)
    host.m(pgraph.BEGIN_END, prim)
    end = start + count
    while start < end:
        n = min(0xFF, end - start)
        host.m(pgraph.DRAW_ARRAYS, (n - 1) << 24 | start)
        start += n
    host.m(pgraph.BEGIN_END, 0)


def render_to_surface_start(host, addr, width, height, swizzle=False, fmt=0x8, zeta=None,
                            zeta_fmt=2, bpp=4, blend_cfg=None):
    """NV2AState::RenderToSurfaceStart(surface, color_format, zeta, zeta_format, w, h, swizzle):
    the pitches, the colour offset, SetBlend(SurfaceSupportsAlpha) and the surface format."""
    host.m(pgraph.SURFACE_ZETA_OFFSET, (zeta if zeta is not None else pgraph.ZETA) & 0x03FFFFFF)
    zeta_pitch = width * (2 if zeta_fmt == 1 else 4)
    host.m(pgraph.SURFACE_PITCH, (width * bpp) | zeta_pitch << 16)
    host.m(pgraph.SURFACE_COLOR_OFFSET, addr & 0x03FFFFFF)
    host.set_blend(fmt in (0x8, 0xC, 0x6, 0x7) if blend_cfg is None else blend_cfg)
    value = fmt | zeta_fmt << 4 | (2 if swizzle else 1) << 8
    if swizzle:
        value |= (width.bit_length() - 1) << 16 | (height.bit_length() - 1) << 24
    host.m(pgraph.SURFACE_FORMAT, value)
    if not swizzle:
        host.m(pgraph.SURFACE_CLIP_H, width << 16)
        host.m(pgraph.SURFACE_CLIP_V, height << 16)
    host.mf(pgraph.CLIP_MIN, 0.0)
    host.mf(pgraph.CLIP_MAX, 65535.0 if zeta_fmt == 1 else 16777215.0)


def render_to_surface_end(host, blend=False):
    """NV2AState::RenderToSurfaceEnd: back to the framebuffer (pbkit's colour and zeta DMA are
    rebased to it; here the framebuffer's own offsets), its format, and the blend kept before."""
    host.m(pgraph.SURFACE_COLOR_OFFSET, pgraph.BUF0)
    host.m(pgraph.SURFACE_ZETA_OFFSET, pgraph.ZETA)
    host.m(pgraph.SURFACE_PITCH, (W * 4) << 16 | W * 4)
    host.commit_surface()
    host.set_blend(blend)


def screen_quad(host, inv, left, top, right, bottom, z):
    """NV2AState::DrawScreenQuad through the fixed-function matrices (SetScreenVertex)."""
    host.begin(pgraph.QUADS)
    for x, y in ((left, top), (right, top), (right, bottom), (left, bottom)):
        host.set_vertex(*pgraph.unproject((x, y, z, 1.0), inv, z), 1.0)
    host.end()


# ---- Surface_as_vertex_array (surface_as_vertex_array_tests.cpp, nxdk_pgraph_tests #314, #362) ----
# Render into a surface, then bind its memory as a vertex array (L117, L123, L137): a backend
# that holds the target on the GPU must write it back before the vertex fetch reads it.
SAVA_W = SAVA_H = 64
SAVA_PITCH = SAVA_W * 4
SAVA_SIZE = SAVA_PITCH * SAVA_H
SAVA_QUADS = (
    (60.0, 45.0), (260.0, 45.0), (260.0, 205.0), (60.0, 205.0),
    (380.0, 45.0), (580.0, 45.0), (580.0, 205.0), (380.0, 205.0),
    (60.0, 265.0), (260.0, 265.0), (260.0, 425.0), (60.0, 425.0),
    (380.0, 265.0), (580.0, 265.0), (580.0, 425.0), (380.0, 425.0),
    (60.0, 80.0), (280.0, 80.0), (280.0, 400.0), (60.0, 400.0),
    (360.0, 80.0), (580.0, 80.0), (580.0, 400.0), (360.0, 400.0),
)
VTX_STRIDE = 16      # positions only (the test's Vertex struct is wider; the stride is its own)


class Sava:
    """SurfaceAsVertexArrayTests::Initialize, and the surfaces AllocateTestSurfaces makes."""

    def __init__(self, two=False, a_bytes=None, b_bytes=None):
        host = self.host = Host()
        host.suite_init()
        self.vb = host.add_blob(b''.join(struct.pack('<4f', x, y, 0.1, 1.0) for x, y in SAVA_QUADS))
        self.a = host.add_blob(a_bytes or bytes(SAVA_SIZE))
        self.b = host.add_blob(b_bytes or bytes(SAVA_SIZE)) if two or b_bytes else None
        for i in range(16):
            clear_attr(host, i)
        host.set_blend(False)
        host.xdk_default_viewport_and_matrices()
        self.inv = pgraph.mat_invert(host.composite)
        host.final_combiner0_just(pgraph.SRC_DIFFUSE)
        host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
        host.m(pgraph.DEPTH_TEST_ENABLE, 0)
        host.m(pgraph.CULL_FACE_ENABLE, 0)
        host.m(pgraph.ALPHA_TEST_ENABLE, 0)

    def render(self, addr, quads, swizzle=False):
        """Fixed-function screen quads ((rgb), (l, t, r, b)) into a 64x64 A8R8G8B8 surface."""
        host = self.host
        host.set_vertex_shader(None)
        render_to_surface_start(host, addr, SAVA_W, SAVA_H, swizzle)
        for (r, g, b), (l, t, rr, bb) in quads:
            host.set_diffuse_f(r, g, b, 1.0)
            screen_quad(host, self.inv, l, t, rr, bb, 0.5)
        render_to_surface_end(host)

    def draw_quads(self, diffuse):
        """DrawQuads: the 16 quads, the diffuse stream from the surface."""
        host = self.host
        host.set_vertex_shader(shader('passthrough.vsh'))
        host.prepare_draw(0xFF202020)
        set_attr(host, pgraph.A_POSITION, T_F, 4, VTX_STRIDE, self.vb)
        set_attr(host, pgraph.A_DIFFUSE, T_UB_D3D, 4, 4, diffuse)
        draw_arrays(host, pgraph.QUADS, 16)
        clear_attr(host, pgraph.A_POSITION)
        clear_attr(host, pgraph.A_DIFFUSE)

    def draw_surface_diffuse_quads(self, start):
        """DrawSurfaceDiffuseQuads(start_index)."""
        host = self.host
        host.set_vertex_shader(shader('passthrough.vsh'))
        set_attr(host, pgraph.A_POSITION, T_F, 4, VTX_STRIDE, self.vb)
        set_attr(host, pgraph.A_DIFFUSE, T_UB_D3D, 4, 4, self.a)
        draw_arrays(host, pgraph.QUADS, 8, start)
        clear_attr(host, pgraph.A_POSITION)
        clear_attr(host, pgraph.A_DIFFUSE)

    def draw_diffuse_plus_specular(self, diffuse, specular):
        """DrawDiffusePlusSpecularQuads: the two wide quads, diffuse + specular in combiner 0."""
        host = self.host
        host.set_vertex_shader(shader('passthrough.vsh'))
        host.prepare_draw(0xFF202020)
        host.combiner_control(1)
        one = (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT)
        host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, False, pgraph.MAP_UNSIGNED_IDENTITY), one,
                                  (pgraph.SRC_SPECULAR, False, pgraph.MAP_UNSIGNED_IDENTITY), one)
        host.m(pgraph.COMBINER_COLOR_OCW, pgraph.DST_R0 << 8)
        host.input_alpha_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY), one,
                                  (pgraph.SRC_SPECULAR, True, pgraph.MAP_UNSIGNED_IDENTITY), one)
        host.m(pgraph.COMBINER_ALPHA_OCW, pgraph.DST_R0 << 8)
        host.final_combiner0_just(pgraph.SRC_R0)
        host.final_combiner1_just(pgraph.SRC_R0, True)
        host.m(pgraph.SPECULAR_ENABLE, 1)
        set_attr(host, pgraph.A_POSITION, T_F, 4, VTX_STRIDE, self.vb + 16 * VTX_STRIDE)
        set_attr(host, pgraph.A_DIFFUSE, T_UB_D3D, 4, 4, diffuse)
        set_attr(host, pgraph.A_SPECULAR, T_UB_D3D, 4, 4, specular)
        draw_arrays(host, pgraph.QUADS, 8)
        host.m(pgraph.SPECULAR_ENABLE, 0)

    def render_over_consumed(self):
        """RenderOverConsumedVertexArray: red from the CPU drawn as the top quads, then green
        rendered over the same memory."""
        host = self.host
        host.prepare_draw(0xFF202020)
        self.draw_surface_diffuse_quads(0)
        self.render(self.a, [((0.0, 1.0, 0.0), (0.0, 0.0, 16.0, 1.0))])


RED, GREEN, BLUE, YELLOW = (1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0), (1.0, 1.0, 0.0)


def sava_linear():
    """TestLinearDiffuseArray."""
    s = Sava()
    s.render(s.a, [(RED, (0, 0, 4, 1)), (GREEN, (4, 0, 8, 1)), (BLUE, (8, 0, 12, 1)),
                   (YELLOW, (12, 0, 16, 1))])
    s.draw_quads(s.a)
    return s.host.finish()


def sava_swizzled():
    """TestSwizzledDiffuseArray: 2x2 blocks of a swizzled surface are 4 texels in a row."""
    s = Sava()
    s.render(s.a, [(RED, (0, 0, 2, 2)), (GREEN, (2, 0, 4, 2)), (BLUE, (0, 2, 2, 4)),
                   (YELLOW, (2, 2, 4, 4))], swizzle=True)
    s.draw_quads(s.a)
    return s.host.finish()


def sava_multistream():
    """TestMultiStream."""
    s = Sava(two=True)
    s.render(s.a, [((0.0, 1.0, 1.0), (0, 0, 4, 1)), ((0.0, 0.0, 0.0), (4, 0, 8, 1))])
    s.render(s.b, [((0.0, 0.0, 0.0), (0, 0, 4, 1)), ((1.0, 0.0, 1.0), (4, 0, 8, 1))])
    s.draw_diffuse_plus_specular(s.a, s.b)
    return s.host.finish()


def sava_dynamic_update():
    """TestDynamicUpdateLoop: four render-then-draw passes over one surface in one frame."""
    s = Sava()
    host = s.host
    host.prepare_draw(0xFF202020)
    set_attr(host, pgraph.A_DIFFUSE, T_UB_D3D, 4, 4, s.a)
    for n, rgb in enumerate((RED, GREEN, BLUE, YELLOW)):
        s.render(s.a, [(rgb, (0, 0, 4, 1))])
        host.set_vertex_shader(shader('passthrough.vsh'))
        set_attr(host, pgraph.A_POSITION, T_F, 4, VTX_STRIDE, s.vb + 4 * n * VTX_STRIDE)
        draw_arrays(host, pgraph.QUADS, 4)
    return host.finish()


def _red16():
    return struct.pack('<16I', *[0xFFFF0000] * 16) + bytes(SAVA_SIZE - 64)


def sava_render_over_direct():
    """TestRenderOverConsumedVertexArrayDirect."""
    s = Sava(a_bytes=_red16())
    s.render_over_consumed()
    s.draw_surface_diffuse_quads(8)
    return s.host.finish()


def sava_same_surface_two_streams():
    """TestSameSurfaceTwoStreams."""
    s = Sava()
    s.render(s.a, [(RED, (8, 0, 16, 1)), (BLUE, (24, 0, 32, 1))])
    s.draw_diffuse_plus_specular(s.a + 8 * 4, s.a + 24 * 4)
    return s.host.finish()


def sava_image_blit_over():
    """TestImageBlitOverVertexArray: an NV09F SRCCOPY over a consumed vertex array."""
    s = Sava(a_bytes=_red16(), b_bytes=struct.pack('<16I', *[0xFF00FF00] * 16) + bytes(SAVA_SIZE - 64))
    host = s.host
    host.prepare_draw(0xFF202020)
    s.draw_surface_diffuse_quads(0)
    m2 = lambda meth, v: host.pb.m(meth, v, subch=SUBCH_BLIT)      # noqa: E731
    m3 = lambda meth, v: host.pb.m(meth, v, subch=SUBCH_SURF2D)    # noqa: E731
    host.m(pgraph.NO_OPERATION, 0)
    m2(NV09F_OPERATION, NV09F_SRCCOPY)
    m3(NV062_DMA_SRC, 0)
    m3(NV062_DMA_DST, 0)
    m3(NV062_FORMAT, NV062_A8R8G8B8)
    m3(NV062_PITCH, SAVA_PITCH | SAVA_PITCH << 16)
    m3(NV062_OFFSET_SRC, s.b & 0x03FFFFFF)
    m3(NV062_OFFSET_DST, s.a & 0x03FFFFFF)
    m2(NV09F_POINT_IN, 0)
    m2(NV09F_POINT_OUT, 0)
    m2(NV09F_SIZE, 16 | 1 << 16)
    host.m(pgraph.NO_OPERATION, 0)
    s.draw_surface_diffuse_quads(8)
    return host.finish()


for _n, _b in (('LinearDiffuseArray', sava_linear), ('SwizzledDiffuseArray', sava_swizzled),
               ('MultiStream', sava_multistream), ('DynamicUpdateLoop', sava_dynamic_update),
               ('RenderOverConsumedVertexArrayDirect', sava_render_over_direct),
               ('SameSurfaceTwoStreams', sava_same_surface_two_streams),
               ('ImageBlitOverVertexArray', sava_image_blit_over)):
    SCENES['sava_' + _n] = ('Surface_as_vertex_array/%s.png' % _n, _b, {})


# ---- Degenerate_begin_end (degenerate_begin_end_tests.cpp) --------------------------------------
# A nonzero SET_BEGIN_END inside an open batch is ignored and the batch goes on (L181).
def begin_without_end():
    """DegenerateBeginEndTests::TestBeginWithoutEnd."""
    import math
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.prepare_draw(0xFE242424)
    z, header, width = 1.0, 80.0, 64.0
    x_offset = math.floor(W / 5.0)
    height = math.floor((H - header) / 10.0)
    pos = [x_offset, header + height]

    def tri():
        cx, cy = pos
        left = math.floor(cx - width / 2.0)
        right = math.floor(left + width)
        top, bottom = math.floor(cy - height / 2.0), math.floor(cy + height / 2.0)
        for x, y in ((left, bottom), (left, top), (right, top)):
            host.mf(pgraph.VERTEX3F, x, y, z)
        pos[0] += x_offset

    def quad():
        cx, cy = pos
        left = math.floor(cx - width / 2.0)
        right = math.floor(left + width)
        top, bottom = math.floor(cy - height / 2.0), math.floor(cy + height / 2.0)
        for x, y in ((right, bottom), (left, bottom), (left, top), (right, top)):
            host.mf(pgraph.VERTEX3F, x, y, z)
        pos[0] += x_offset

    colours = ((1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0), (0.75, 0.75, 0.75))
    rows = (((pgraph.TRIANGLES, tri), (pgraph.TRIANGLES, tri), (pgraph.TRIANGLES, tri), (pgraph.QUADS, quad)),
            ((pgraph.QUADS, quad), (pgraph.QUADS, quad), (pgraph.TRIANGLES, tri), (pgraph.TRIANGLES, tri)),
            ((pgraph.QUADS, quad), (pgraph.QUADS, quad), (pgraph.TRIANGLES, tri), (pgraph.QUADS, quad)),
            ((pgraph.POLYGON, quad), (pgraph.POLYGON, quad), (pgraph.TRIANGLES, tri), (pgraph.QUADS, quad)))
    for r, row in enumerate(rows):
        if r:
            pos[0] = x_offset
            pos[1] += height * 2.0
        for i, (prim, draw) in enumerate(row):
            host.mf(pgraph.DIFFUSE_COLOR3F, *colours[i])
            host.m(pgraph.BEGIN_END, prim)
            draw()
            if i in (0, 3):                       # the middle two have no END
                host.m(pgraph.BEGIN_END, 0)
    return host.finish()


SCENES['degen_BeginWithoutEnd'] = ('Degenerate_begin_end/BeginWithoutEnd.png', begin_without_end, {})


# ---- Depth_function (depth_function_tests.cpp) --------------------------------------------------
# SET_DEPTH_FUNC with a value outside 0x200..0x207 is ignored: the function before it stays (L151).
def depth_func():
    """DepthFunctionTests::Test."""
    import math
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    inv = pgraph.mat_invert(host.composite)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.prepare_draw(0xFF000000)
    host.mf(pgraph.CLIP_MIN, 0.0)
    host.mf(pgraph.CLIP_MAX, 16777216.0)
    host.m(pgraph.DEPTH_MASK, 1)
    host.m(pgraph.DEPTH_TEST_ENABLE, 1)
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    host.m(pgraph.STENCIL_MASK, 0)
    backdrop, behind, same, front = 0xFFAAAAAA, 0xFF3333FF, 0xFFFF3333, 0xFF33FF33
    behind_z, backdrop_z, front_z = 1.0, 0.0, -1.0
    strip_w, strip_h, top0, sw = 32.0, 96.0, 64.0, 24.0
    inset = (strip_w - sw) * 0.5
    ALWAYS = 0x207

    def sub(x, top, func, pre):
        host.m(pgraph.DEPTH_FUNC, ALWAYS)
        bottom = top + strip_h
        host.set_diffuse(backdrop)
        screen_quad(host, inv, x + inset, top, x + strip_w, bottom, backdrop_z)
        host.m(pgraph.DEPTH_FUNC, pre)
        host.m(pgraph.DEPTH_FUNC, func)
        host.set_diffuse(behind)
        screen_quad(host, inv, x, top + inset, x + sw, top + sw, behind_z)
        mid = math.floor((top + (bottom - top) * 0.5) - sw * 0.5)
        host.set_diffuse(same)
        screen_quad(host, inv, x, mid, x + sw, mid + sw, backdrop_z)
        host.set_diffuse(front)
        screen_quad(host, inv, x, bottom - (inset + sw), x + sw, bottom - inset, front_z)

    funcs = (0x207, 0x200, 0x201, 0x202, 0x203, 0x204, 0x205, 0x206)  # A N < = <= > != >=
    left = 32.0
    for f in funcs:
        sub(left, top0, f, f)
        left += 40.0
    host.m(pgraph.DEPTH_FUNC, ALWAYS)
    host.set_diffuse(backdrop)
    left, bad = 32.0, 0
    for f in funcs:
        sub(left, 200.0, bad, f)
        sub(left, 320.0, bad, ALWAYS)
        left += 40.0
        bad += 10
    return host.finish()


SCENES['depthfunc_DepthFunc'] = ('Depth_function/DepthFunc.png', depth_func, {})


# ---- Blend_surface (blend_surface_tests.cpp, nxdk_pgraph_tests #395) ----------------------------
# Destination alpha as blending reads it depends on the surface format (L129).
BLEND_SURF_FORMATS = (('X_Z1RGB5', 0x1, 2, 0x10), ('X_O1RGB5', 0x2, 2, 0x10), ('R5G6B5', 0x3, 2, 0x11),
                      ('X_ZRGB8', 0x4, 4, 0x12), ('X_ORGB8', 0x5, 4, 0x12),
                      ('XA_Z1A7RGB8', 0x6, 4, 0x12), ('XA_O1A7RGB8', 0x7, 4, 0x12),
                      ('ARGB8', 0x8, 4, 0x12))


def blend_dst_alpha(fmt, bpp, tex_fmt, sfactor):
    """BlendSurfaceTests::TestDstAlpha(surface_format, sfactor): eight 128x128 swatches, each a
    background of some alpha, then white 0x22FFFFFF blended ADD (sfactor) (ZERO), shown through a
    linear texture: the top half with the stored alpha, the bottom half opaque."""
    import math
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    inv = pgraph.mat_invert(host.composite)
    host.m(pgraph.ALPHA_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    host.prepare_draw(0xFF555555)
    size = 128
    tex = host.add_blob(bytes(size * size * 4))
    left, top = 32.0, 92.0
    spacing = size + 16.0
    for bg in (0x00000000, 0x40000000, 0x80000000, 0xFF000000,
               0x00FF0000, 0x40FF0000, 0x80FF0000, 0xFFFF0000):
        # prepare_texture
        render_to_surface_start(host, tex, size, size, fmt=fmt, zeta_fmt=1, bpp=bpp)
        host.final_combiner0_just(pgraph.SRC_DIFFUSE)
        host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
        host.set_blend(False)
        host.set_diffuse(bg)
        screen_quad(host, inv, 0.0, 0.0, size, size, 1.0)
        host.set_blend(True, 0x8006, sfactor, 0)               # ADD, sfactor, ZERO
        host.set_diffuse(0x22FFFFFF)
        screen_quad(host, inv, 0.0, 0.0, size, size, 1.0)
        host.set_blend(False)
        render_to_surface_end(host, blend=True)
        # draw_quad
        host.final_combiner0_just(pgraph.SRC_TEX0)
        host.final_combiner1_just(pgraph.SRC_TEX0, True)
        host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
        host.texture_stage(0, tex, fmt=tex_fmt, size=(size, size, 1), image=(size, size))
        host.m(pgraph.TEXTURE_CONTROL1, (bpp * size) << 16)
        middle = math.floor(top + size * 0.5)

        def tquad(l, t, r, b):
            host.begin(pgraph.QUADS)
            for x, y, u, v in ((l, t, 0.0, 0.0), (r, t, size, 0.0), (r, b, size, size), (l, b, 0.0, size)):
                for st in range(4):
                    host.set_texcoord(st, u, v, 0.0, 1.0)
                host.set_vertex(*pgraph.unproject((x, y, 0.0, 1.0), inv, 0.0), 1.0)
            host.end()
        tquad(left, top, left + size, middle)
        host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
        tquad(left, middle, left + size, top + size)
        host.texture_stage_off(0)
        host.shader_stage_program(0)
        left += spacing
        if left + spacing >= W:
            left = 32.0
            top += spacing + 16.0
    return host.finish()


for _name, _fmt, _bpp, _tf in BLEND_SURF_FORMATS:
    SCENES['blendsurf_DstAlpha_' + _name] = (
        'Blend_surface/DstAlpha_%s.png' % _name,
        (lambda f, b, t: lambda: blend_dst_alpha(f, b, t, 0x0304))(_fmt, _bpp, _tf), {})
    SCENES['blendsurf_1-DstAlpha_' + _name] = (
        'Blend_surface/1-DstAlpha_%s.png' % _name,
        (lambda f, b, t: lambda: blend_dst_alpha(f, b, t, 0x0305))(_fmt, _bpp, _tf), {})


# ---- Texgen (texgen_tests.cpp: TexgenTests), the sphere and reflection maps ------------------------
# A 256x128 SZ_R8G8B8A8 gradient (pbkitplusplus texture_generator.cpp GenerateSurface) on a
# fixed-function bi-tri, S/T (and R for the reflection map) generated, under each
# SET_TEXGEN_VIEW_MODEL. Only the two modes the view model changes are ported (L118); the
# linear ones need the texgen planes, which this file does not set up.
TEXGEN_VIEW_MODEL = 0x09CC
TG_SPHERE_MAP, TG_REFLECTION_MAP = 0x2402, 0x8512


def _texgen_gradient(w, h):
    """GenerateSurface: SDL RGBA8888 (R in the top byte), alpha x + y truncated to a byte."""
    texels = []
    for y in range(h):
        for x in range(w):
            xn = int(pgraph._f32(pgraph._f32(x * 255.0) / w))
            yn = int(pgraph._f32(pgraph._f32(y * 255.0) / h))
            texels.append(yn << 24 | xn << 16 | (255 - yn) << 8 | ((xn + yn) & 0xFF))
    return pgraph.swizzle(texels, w, h)


def texgen(mode, view_model):
    """TexgenTests::Initialize, then Test(mode, view_model)."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    tex = host.add_blob(_texgen_gradient(256, 128))
    host.combiner_control(1, True, True)
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.prepare_draw(0xFE202020)
    host.m(TEXGEN_VIEW_MODEL, view_model)
    host.texture_stage(0, tex, fmt=0x3C, size=(256, 128, 1), border_color=0xFF7F007F,
                       image=(256, 128))
    host.m(pgraph.TEXGEN_S, mode, mode, 0 if mode == TG_SPHERE_MAP else mode, 0)
    host.draw_arrays(pgraph.bitri(-2.75, 1.75, 2.75, -1.75), ('pos', 'diffuse', 'tex0'))
    return host.finish()


for _name, _mode in (('SphereMap', TG_SPHERE_MAP), ('ReflectionMap', TG_REFLECTION_MAP)):
    for _vm, _suffix in ((0, ''), (1, '_InfiniteViewer')):
        SCENES['texgen_' + _name + _suffix] = (
            'Texgen/%s%s.png' % (_name, _suffix), (lambda m, v: lambda: texgen(m, v))(_mode, _vm), {})
