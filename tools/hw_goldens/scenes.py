"""AntBox's own scenes for frames captured on a real Xbox (abaire/nxdk_pgraph_tests_golden_results,
CC0; tests/hw_goldens/PROVENANCE.md).

These scenes were written before the program that drew those frames could be used (it had no
licence then; it is MIT now and pgraph_scenes.py ports its sources, merged at the end). Each
scene here is written from facts only: the golden's file name (the parameters it encodes) and what
the golden shows, measured from its pixels (rectangle extents, flat colours, corner colours). So a
scene reproduces the picture with its own method stream; where it had to choose something the
golden does not show (a quad's vertex order, the order of draws), the choice is said beside it.
Text the test program printed is masked out of the comparison (compare.py).

Every scene: a 640x480 A8R8G8B8 surface with a Z24S8 zeta, fixed-function vertices already in
screen pixels (identity composite, as tests/nv2a_backend_smoke), FLIP_STALL at the end.
"""
from nvrcap import PushBuffer, f2u

W, H = 640, 480
BUF0, BUF1 = 0x01000000, 0x0112C000
ZETA = 0x02400000


def setup(pb, clear_argb, zclear=0xFFFFFF00, clear_bits=0xF3):
    pb.m(0x1EA4, 0)                                          # CONSTANT_LOAD: row 0
    pb.m(0x0B80, *[f2u(1.0 if i % 5 == 0 else 0.0) for i in range(16)])  # composite = identity
    pb.m(0x0200, W << 16)                                    # SURFACE_CLIP_HORIZONTAL
    pb.m(0x0204, H << 16)                                    # SURFACE_CLIP_VERTICAL
    pb.m(0x0208, 0x00000128)                                 # SURFACE_FORMAT: A8R8G8B8, Z24S8
    pb.m(0x020C, (W * 4) << 16 | W * 4)                      # SURFACE_PITCH: zeta | colour
    pb.m(0x0210, BUF0)                                       # SURFACE_COLOR_OFFSET
    pb.m(0x0214, ZETA)                                       # SURFACE_ZETA_OFFSET
    pb.m(0x0304, 0)                                          # BLEND_ENABLE off
    pb.m(0x030C, 0)                                          # DEPTH_TEST_ENABLE off
    pb.m(0x032C, 0)                                          # STENCIL_TEST_ENABLE off
    pb.m(0x0308, 0)                                          # CULL_FACE_ENABLE off
    pb.m(0x037C, 0x1D01)                                     # SHADE_MODE smooth
    pb.m(0x1B0C, 0)                                          # texture stage 0 off
    # VERTEX_DATA_ARRAY_FORMAT: attr0 float4 position, attr3 D3DCOLOR, the rest unused.
    pb.m(0x1760, *[0x42 if a == 0 else 0x40 if a == 3 else 0x02 for a in range(16)])
    pb.m(0x1D90, clear_argb)                                 # COLOR_CLEAR_VALUE
    pb.m(0x1D8C, zclear)                                     # ZSTENCIL_CLEAR_VALUE
    pb.m(0x1D94, clear_bits)                                 # CLEAR_SURFACE


def tris(pb, verts):
    """TRIANGLES from (x, y, argb) vertices, through INLINE_ARRAY."""
    words = []
    for x, y, c in verts:
        words += [f2u(x), f2u(y), f2u(0.0), f2u(1.0), c]
    pb.m(0x17FC, 5)                                          # BEGIN_END: TRIANGLES
    pb.ni(0x1818, words)
    pb.m(0x17FC, 0)


def rect(pb, x0, y0, x1, y1, c):
    """A flat rectangle, two clockwise triangles; x1/y1 exclusive pixel edges."""
    tris(pb, [(x0, y0, c), (x1, y0, c), (x1, y1, c), (x0, y0, c), (x1, y1, c), (x0, y1, c)])


def flip(pb):
    pb.m(0x0210, BUF1)                                       # next buffer, as the XDK does
    pb.m(0x0130, 0)                                          # FLIP_STALL


# ---- Stencil_func --------------------------------------------------------------------------------
# What the golden shows (Stencil_func/<Func>.png): nine 80x80 squares, labelled with a stencil
# value, five at y 44 (x 125 + 81 i: 0x00 0x7E 0x7F 0x80 0xFF) and four at y 286 (0xFF 0x00 0x00
# 0xFF); "Green if Ref:0x7F (op) Val : true". A square is green (0x00BF00) where the test passes
# and blue (0x0000FF) where it fails; with Always the whole 410x410 box at (120, 40) is green, so
# the green is one quad over the box, and the gaps between squares hold a value no comparison
# with 0x7F above passes but Always/NotEqual-like ones do (black in Less/Equal/Never) [measured].
# The scene: stencil cleared to 0, each square drawn blue writing its value (ALWAYS, REPLACE),
# then the green box under the function with ref 0x7F, keeping the stencil.
STENCIL_FUNCS = {'Never': 0x200, 'Less': 0x201, 'Equal': 0x202, 'LessThanOrEqual': 0x203,
                 'Greater': 0x204, 'NotEqual': 0x205, 'GreaterThanOrEqual': 0x206, 'Always': 0x207}
STENCIL_SQUARES = [(125 + 81 * i, 44, v) for i, v in enumerate((0x00, 0x7E, 0x7F, 0x80, 0xFF))] \
    + [(125 + 81 * i, 286, v) for i, v in enumerate((0xFF, 0x00, 0x00, 0xFF))]


def stencil_func(func):
    pb = PushBuffer()
    setup(pb, 0xFF000000, zclear=0xFFFFFF00)
    pb.m(0x0290, 0x00100001)                                 # CONTROL0: stencil write enable
    pb.m(0x032C, 1)                                          # STENCIL_TEST_ENABLE
    pb.m(0x0360, 0xFF)                                       # STENCIL_MASK (write)
    pb.m(0x0364, 0x207, 0, 0xFF, 0x1E00, 0x1E00, 0x1E01)     # ALWAYS, ref, mask, KEEP KEEP REPLACE
    for x, y, v in STENCIL_SQUARES:
        pb.m(0x0368, v)                                      # STENCIL_FUNC_REF
        rect(pb, x, y, x + 80, y + 80, 0xFF0000FF)
    pb.m(0x0364, STENCIL_FUNCS[func], 0x7F, 0xFF, 0x1E00, 0x1E00, 0x1E00)
    rect(pb, 120, 40, 530, 450, 0xFF00BF00)
    pb.m(0x032C, 0)
    flip(pb)
    return pb


# ---- Window_clip ---------------------------------------------------------------------------------
# What the golden shows (Window_clip/<I|E>_x<x>y<y>_w<w>h<h>-x<x>y<y>_w<w>h<h>.png): on 0x111213,
# a 256x256 box at the origin, orange (0xFF7733) where drawn and teal (0x337788) where clipped;
# I_ (inclusive) draws orange only inside the windows, E_ (exclusive) only outside them; a window
# covers x..x+w inclusive (w128 covers 129 columns, w0 one) [measured]. The second rectangle in
# the name is the other windows': I_x0y0_w0h0-x16y16_w8h8 draws (0,0) and 16..24 [measured].
# NV2A semantics [verified: xemu pgraph.c SET_WINDOW_CLIP_*, pgraph/glsl/psh.c window clip]:
# eight windows, SET_WINDOW_CLIP_HORIZONTAL/VERTICAL[i] = min | max << 16 with max inclusive;
# SET_WINDOW_CLIP_TYPE 0 inclusive (kept inside any window), 1 exclusive (dropped inside any).
# The scene: teal box drawn with one window over everything, then the windows set (window 0 the
# first rectangle, windows 1..7 the second, each written: xemu's write-through to later slots
# is not relied on) and the orange box drawn over it.
def window_clip(exclusive, first, second):
    def reg(r):
        x, y, w, h = r
        return x | (x + w) << 16, y | (y + h) << 16
    pb = PushBuffer()
    setup(pb, 0xFF111213)
    pb.m(0x02B4, 0)                                          # WINDOW_CLIP_TYPE: inclusive
    pb.m(0x02C0, *[0xFFF << 16] * 8)                         # every window 0..4095
    pb.m(0x02E0, *[0xFFF << 16] * 8)
    rect(pb, 0, 0, 256, 256, 0xFF337788)
    h0, v0 = reg(first)
    h1, v1 = reg(second)
    pb.m(0x02B4, 1 if exclusive else 0)
    pb.m(0x02C0, h0, *[h1] * 7)
    pb.m(0x02E0, v0, *[v1] * 7)
    rect(pb, 0, 0, 256, 256, 0xFFFF7733)
    pb.m(0x02B4, 0)
    pb.m(0x02C0, *[0xFFF << 16] * 8)
    pb.m(0x02E0, *[0xFFF << 16] * 8)
    flip(pb)
    return pb


# ---- Front_face ----------------------------------------------------------------------------------
# What the golden shows (Front_face/FrontFace_<CW|CCW>_CF_<B|F|FaB>.png): two Gouraud quads on
# black, 172x386 at (138, 44) and (330, 44); corners (TL TR BL BR) red grey green blue on the left
# and blue green grey red on the right, each split along its TL-BR diagonal (the interior matches
# that split's interpolation, not the other's) [measured]. With FRONT_FACE CW and CULL_FACE BACK
# only the right one shows, with CCW only the left. NV2A semantics [verified: xemu gl/draw.c
# "Winding is reverse here because clip-space y-coordinates are inverted", vk/draw.c]: FRONT_FACE
# CW (0x900) is clockwise as displayed, y down. So the right quad is wound clockwise on screen,
# the left counter-clockwise (the choice the golden pins down; which is which is the test).
FRONT_FACE = {'CW': 0x900, 'CCW': 0x901}
CULL = {'F': 0x404, 'B': 0x405, 'FaB': 0x408}
RED, GREEN, BLUE, GREY = 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFF808080


def front_face(ff, cf):
    pb = PushBuffer()
    setup(pb, 0xFF000000)
    pb.m(0x0308, 1)                                          # CULL_FACE_ENABLE
    pb.m(0x039C, CULL[cf])                                   # CULL_FACE
    pb.m(0x03A0, FRONT_FACE[ff])                             # FRONT_FACE
    x0, x1, y0, y1 = 138, 310, 44, 430                       # left: counter-clockwise on screen
    tl, tr, bl, br = (x0, y0, RED), (x1, y0, GREY), (x0, y1, GREEN), (x1, y1, BLUE)
    tris(pb, [tl, br, tr, tl, bl, br])
    x0, x1 = 330, 502                                        # right: clockwise on screen
    tl, tr, bl, br = (x0, y0, BLUE), (x1, y0, GREEN), (x0, y1, GREY), (x1, y1, RED)
    tris(pb, [tl, tr, br, tl, br, bl])
    pb.m(0x0308, 0)
    flip(pb)
    return pb


def _win(s):
    """'x0y0_w128h128' -> (0, 0, 128, 128)."""
    import re
    m = re.fullmatch(r'x(\d+)y(\d+)_w(\d+)h(\d+)', s)
    return tuple(int(g) for g in m.groups())


def _window_scene(name):
    mode, rest = name.split('_', 1)
    a, b = rest.split('-')
    return lambda: window_clip(mode == 'E', _win(a), _win(b))


# name -> (golden path under the results tree, builder, compare options). Flat axis-aligned
# scenes must match to the pixel: a whole window of 81 pixels is one of the findings, and
# perceptualdiff's 100-pixel allowance would hide it.
EXACT = {'max_bad': 0}
SCENES = {}
for _f in ('Less', 'Equal', 'GreaterThanOrEqual', 'Always'):
    SCENES['stencil_' + _f] = ('Stencil_func/%s.png' % _f, (lambda f: lambda: stencil_func(f))(_f), EXACT)
# The last three: two windows apart (inclusive, so no one rectangle holds the clip: the
# per-fragment test), a one-pixel exclusive window at the corner, and a window reaching past
# the surface that holds the other (the scissor alone).
for _w in ('I_x0y0_w128h128-x0y0_w0h0', 'E_x0y0_w128h128-x0y0_w0h0',
           'I_x0y0_w0h0-x16y16_w8h8', 'E_x96y96_w64h64-x16y16_w8h8',
           'I_x96y96_w64h64-x16y16_w8h8', 'E_x0y0_w0h0-x16y16_w8h8',
           'I_x8y16_w3840h3840-x16y16_w8h8'):
    SCENES['window_' + _w] = ('Window_clip/%s.png' % _w, _window_scene(_w), EXACT)
for _ff in ('CW', 'CCW'):
    # Gouraud colours: within 2 levels of the hardware's on the Vulkan backends (AMD, 2026-12-01);
    # perceptualdiff's 100-pixel allowance kept for another driver's edge rounding.
    SCENES['frontface_%s_B' % _ff] = ('Front_face/FrontFace_%s_CF_B.png' % _ff,
                                      (lambda f: lambda: front_face(f, 'B'))(_ff), {})


# Scenes ported from the nxdk_pgraph_tests sources (MIT since; PROVENANCE.md): pgraph_scenes.py.
import pgraph_scenes  # noqa: E402
SCENES.update(pgraph_scenes.SCENES)

# The renderer batch of the 2026-12-13 sweep: render_scenes.py (same source, same licence).
import render_scenes  # noqa: E402
SCENES.update(render_scenes.SCENES)

# Texture filtering and depth, 2026-12-21: filter_scenes.py (same source, same licence).
import filter_scenes  # noqa: E402
SCENES.update(filter_scenes.SCENES)
