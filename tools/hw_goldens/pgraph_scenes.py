"""Scenes ported from abaire/nxdk_pgraph_tests (MIT; tests/hw_goldens/PROVENANCE.md).

Unlike scenes.py's own scenes (rebuilt from the goldens' pixels), these follow the test program's
source call for call: each builder names the test function it ports, and draws through pgraph.Host,
which reproduces TestSuite::Initialize and NV2AState::PrepareDraw. The shaders are the tests' own
sources (pgraph_tests/shaders, assembled by vsh.py), the data tables theirs (pgraph_tests/*.json,
import_pgraph.py).

SCENES: name -> (golden path, builder, compare options), merged into scenes.SCENES.
"""
import functools
import json
import os
import struct

import pgraph
import vsh
from pgraph import Host, W, H

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'pgraph_tests')


@functools.lru_cache(maxsize=None)
def shader(rel):
    with open(os.path.join(DATA, 'shaders', rel)) as f:
        return tuple(vsh.assemble(f.read()))


@functools.lru_cache(maxsize=None)
def _json(name):
    with open(os.path.join(DATA, name)) as f:
        return json.load(f)


def _bits(f):
    return struct.unpack('<I', struct.pack('<f', f))[0]


SCENES = {}
EXACT = {'max_bad': 0}

# ---- Vertex shader exceptional values (src/tests/vertex_shader_exceptional_value_tests.cpp) -----
# A grid of 18x16 quads: per record, the shader under test's result lane compared bit for bit with
# the hardware's (green when equal, red when not), beside a reference cell; then a row of SGE
# comparisons. On the Xbox every hw and rf cell is green. xemu #3184 and its kin.
K_ZERO, K_ONE, K_NEG_ONE = 0x00000000, 0x3F800000, 0xBF800000
K_NAN, K_NEG_ZERO, K_DENORMAL = 0x7FFFFFFF, 0x80000000, 0x00400000
K_QUARTER, K_HALF, K_THREE_QUARTERS = 0x3E800000, 0x3F000000, 0x3F400000
SLOT_A, SLOT_B, SLOT_C, SLOT_EXPECTED, SLOT_LANE, SLOT_G_MINUS_R, SLOT_RED = 96, 97, 98, 100, 102, 103, 104
FIRST_RECORD_ROW, COMPARATOR_ROW = 1, 15
CELL_HW, CELL_REF, CELL_ARL_READ, CELL_ARL_HW = 22, 25, 22, 25


def _exc_cell(host, row, col, v1=None, v9=None):
    left = float(20 + 10 * col)
    top = float(25 + 25 * row)
    right, bottom = left + 18.0, top + 16.0

    def vertex(x, y):
        if v1 is not None:
            host.m(pgraph.VERTEX_DATA4F_M + 16 * pgraph.A_WEIGHT, *v1)
        if v9 is not None:
            host.m(pgraph.TEXCOORD0_4F, *v9)
        host.set_vertex(x, y, 0.1, 1.0)

    host.begin(pgraph.QUADS)
    vertex(left, top)
    vertex(right, top)
    vertex(right, bottom)
    vertex(left, bottom)
    host.end()


def _exc_verdict_colors(host):
    host.set_constant(SLOT_G_MINUS_R, K_NEG_ONE, K_ONE, K_ZERO, K_ZERO)
    host.set_constant(SLOT_RED, K_ONE, K_ZERO, K_ZERO, K_ONE)


def _exc_lane(host, lane):
    host.set_constant(SLOT_LANE, *[K_ONE if lane == i else K_ZERO for i in range(4)])


def _exc_init():
    host = Host()
    host.suite_init()
    # VshExceptionalValueRenderer::Initialize: texture stage 0 off, no shader stage program.
    host.m(pgraph.SHADER_STAGE_PROGRAM, 0)
    return host


def _exc_comparator_row(host):
    host.set_vertex_shader(shader('vertex_shader_exceptional/mac_sge.vsh'))
    _exc_verdict_colors(host)
    _exc_lane(host, 0)
    host.set_constant(SLOT_EXPECTED, *[K_ONE] * 4)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    for a, b, col in ((K_NAN, K_NAN, 13), (K_NEG_ZERO, K_ZERO, 22), (K_ZERO, K_DENORMAL, 31)):
        host.set_constant(SLOT_A, a, a, a, a)
        host.set_constant(SLOT_B, b, b, b, b)
        _exc_cell(host, COMPARATOR_ROW, col)


def _exc_draw(case):
    """VshExceptionalValueRenderer::Draw(const VshExcTestCase &)."""
    host = _exc_init()
    host.prepare_draw(0xFF303030)
    host.combiner_control(1, True, True)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    _exc_verdict_colors(host)
    words = shader(case['shader'] + '.vsh')
    ref = shader('vertex_shader_exceptional/ref.vsh')
    for i, rec in enumerate(case['records']):
        row = FIRST_RECORD_ROW + i
        host.set_constant(SLOT_A, *rec['a'])
        host.set_constant(SLOT_B, *rec['b'])
        host.set_constant(SLOT_C, *rec['c'])
        _exc_lane(host, rec['lane'])
        host.set_vertex_shader(words)
        host.set_constant(SLOT_EXPECTED, *[rec['hw']] * 4)
        _exc_cell(host, row, CELL_HW, v1=rec['a'])
        host.set_vertex_shader(ref)
        host.set_constant(SLOT_EXPECTED, *[rec['hw']] * 4)
        _exc_cell(host, row, CELL_REF)
    _exc_comparator_row(host)
    return host.finish()


def _arl_marker(index):
    levels = (K_QUARTER, K_HALF, K_THREE_QUARTERS, K_ONE)
    return [levels[index & 3], levels[(index >> 2) & 3], K_ONE, K_ONE]


def _exc_draw_arl(case):
    """VshExceptionalValueRenderer::Draw(const VshExcArlTestCase &)."""
    host = _exc_init()
    host.prepare_draw(0xFF303030)
    host.combiner_control(1, True, True)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    arl = shader('vertex_shader_exceptional/arl.vsh')
    color = shader('vertex_shader_exceptional/color.vsh')
    for index in range(16):
        host.set_constant(index, *_arl_marker(index))
    host.set_constant(191, K_ONE, K_ZERO, K_ONE, K_ONE)
    for i, rec in enumerate(case['arl']):
        row = FIRST_RECORD_ROW + i
        host.set_vertex_shader(arl)
        _exc_cell(host, row, CELL_ARL_READ, v9=rec['a'])
        host.set_vertex_shader(color)
        if rec['reads_zero']:
            host.set_constant(SLOT_A, K_ZERO, K_ZERO, K_ZERO, K_ZERO)
        else:
            host.set_constant(SLOT_A, *_arl_marker(rec['index']))
        _exc_cell(host, row, CELL_ARL_HW)
    return host.finish()


_EXC_SUITES = {'Mac': 'Vertex_shader_exceptional_MAC', 'Mov': 'Vertex_shader_exceptional_MOV',
               'Ilu': 'Vertex_shader_exceptional_ILU', 'Paths': 'Vertex_shader_exceptional_paths'}
_EXC_SHORT = {'Mac': 'vshexc_mac_', 'Mov': 'vshexc_mov_', 'Ilu': 'vshexc_ilu_', 'Paths': 'vshexc_paths_'}


def _add_exceptional():
    for suite, cases in _json('vsh_exceptional.json').items():
        for case in cases:
            build = (lambda c: lambda: _exc_draw_arl(c))(case) if 'arl' in case else \
                (lambda c: lambda: _exc_draw(c))(case)
            SCENES[_EXC_SHORT[suite] + case['name']] = ('%s/%s.png' % (_EXC_SUITES[suite], case['name']),
                                                        build, EXACT)


_add_exceptional()


def _passthrough_init(blend=True):
    """Initialize of the suites that draw screen-space vertices through passthrough.vsh."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    if blend:
        host.set_blend(True)
    return host


# ---- Edge flag and stipple (edge_flag_tests.cpp, stipple_tests.cpp) ----------------------------
# One drawing of every primitive type, palette-coloured per vertex. Edge flag: polygons in LINE
# mode, SET_EDGE_FLAG 0x16BC hiding edges (xemu #706). Stipple: STIPPLE_CONTROL 0x147C and the
# 32-row pattern at 0x1480 (xemu #705). Rasterised edges and points differ by a pixel between
# rasterisers, so these compare with the default allowance: a missing feature changes thousands.
PALETTE = (0xFFFF3333, 0xFF33FF33, 0xFF3333FF, 0xFFFFFF33, 0xFF33FFFF, 0xFFFF33FF, 0xFF808080, 0xFFFFFFFF)
PRIM_SHAPES = (
    (pgraph.POINTS, ((19.0, 15.0), (56.0, 29.0), (74.0, 77.0), (45.694406, 101.330152), (36.0, 38.369815),
                     (14.0, 23.0), (85.0, 98.0), (31.0, 40.0), (98.0, 38.0), (17.0, 104.0), (78.0, 65.0),
                     (31.644774, 49.0), (105.0, 11.968842), (9.0, 40.0), (105.962647, 76.068491), (80.0, 87.0))),
    (pgraph.LINE_LOOP, ((196.0, 47.0), (194.0, 19.0), (182.0, 97.0), (106.18625, 80.0), (127.0, 94.58163),
                        (133.597443, 13.763389), (205.0, 62.0), (115.54392, 16.0), (122.0, 3.0),
                        (117.062706, 87.735558), (201.0, 28.664894), (146.114091, 10.0), (205.356591, 88.0),
                        (125.0, 107.0), (190.828953, 35.510304), (163.0, 105.956814))),
    (pgraph.TRIANGLES, ((265.185925, 35.0), (249.778838, 22.523717), (310.0, 19.0), (243.978231, 47.650185),
                        (304.0, 37.0), (232.0, 102.522615))),
    (pgraph.QUAD_STRIP, ((0.0, 239.0), (0.0, 120.0), (52.5, 225.4), (54.75, 175.5), (105.0, 239.0),
                         (105.0, 120.0))),
    (pgraph.TRIANGLE_FAN, ((158.5, 205.0), (115.545455, 239.0), (120.318182, 120.0), (147.045455, 157.4),
                           (158.5, 128.5), (166.136364, 145.5), (204.318182, 159.1), (209.75, 239.0))),
    (pgraph.POLYGON, ((218.0, 232.0), (237.772727, 142.1), (258.772727, 120.0), (302.681818, 169.3),
                      (317.0, 230.5))),
    (pgraph.QUADS, ((0.0, 350.0), (60.0, 340.0), (58.5, 425.4), (12.75, 407.5))),
)


def _draw_prims(host, x, y):
    for prim, pts in PRIM_SHAPES:
        host.begin(prim)
        for i, (px, py) in enumerate(pts):
            host.set_diffuse(PALETTE[i % len(PALETTE)])
            host.set_vertex(x + px, y + py, 1.0)
        host.end()


def edge_flag(enabled):
    """EdgeFlagTests::Test."""
    host = _passthrough_init()
    host.m(pgraph.FRONT_POLYGON_MODE, 0x1B01)                  # LINE
    host.m(pgraph.BACK_POLYGON_MODE, 0x1B01)
    host.prepare_draw(0xFF303234)
    host.m(pgraph.EDGE_FLAG, int(enabled))
    x, y = W * 0.25, H * 0.10
    _draw_prims(host, x, y)
    inner = (
        (pgraph.TRIANGLES, ((365.185925, 35.0), (349.778838, 22.523717), (410.0, 19.0), (344.0, 48.0),
                            (404.0, 37.0), (332.0, 103.0)), lambda i: enabled or (i & 1)),
        (pgraph.POLYGON, ((320.0, 232.0), (340.0, 142.1), (361.0, 120.0), (405.0, 169.3), (419.0, 230.5)),
         lambda i: enabled or not (i & 1)),
        (pgraph.QUADS, ((100.0, 350.0), (160.0, 340.0), (158.5, 425.4), (112.75, 407.5)),
         lambda i: enabled or not (i & 1)),
    )
    for prim, pts, flag in inner:
        host.begin(prim)
        for i, (px, py) in enumerate(pts):
            host.m(pgraph.EDGE_FLAG, int(bool(flag(i))))
            host.set_diffuse(PALETTE[i % len(PALETTE)])
            host.set_vertex(x + px, y + py, 1.0)
        host.end()
    return host.finish()


STIPPLE_PATTERNS = {
    'Zero': [0] * 32,
    'Border': [0] + [0x7FFFFFFE] * 30 + [0],
    'Alternating': [0xAAAAAAAA] * 32,
    'Checkered': ([0x0F0F0F0F] * 4 + [0xF0F0F0F0] * 4) * 4,
    'Asymmetric': [0xC0C0FFFF] * 8 + [0x3030FFFF] * 8 + [0x00008CEF] * 8 + [0x0F000F0F] * 8,
}


def stipple(enabled, pattern):
    """StippleTests::Test."""
    host = _passthrough_init()
    host.prepare_draw(0xFF202224)
    host.m(pgraph.STIPPLE_CONTROL, int(enabled))
    host.m(pgraph.STIPPLE_PATTERN, *STIPPLE_PATTERNS[pattern])
    _draw_prims(host, W * 0.25, H * 0.10)
    host.begin(pgraph.QUADS)
    host.set_diffuse(0xFFFFFFFF)
    for vx, vy in ((288.0, 384.0), (352.0, 384.0), (352.0, 448.0), (288.0, 448.0)):
        host.set_vertex(vx, vy, 1.0)
    host.end()
    return host.finish()


for _e in (False, True):
    SCENES['edgeflag_' + ('Enabled' if _e else 'Disabled')] = (
        'Edge_flag/%s.png' % ('Enabled' if _e else 'Disabled'), (lambda e: lambda: edge_flag(e))(_e), {})
SCENES['stipple_Checkered_Off'] = ('Stipple_tests/Checkered_Off.png', lambda: stipple(False, 'Checkered'), {})
for _p in STIPPLE_PATTERNS:
    SCENES['stipple_%s_On' % _p] = ('Stipple_tests/%s_On.png' % _p, (lambda p: lambda: stipple(True, p))(_p), {})


# ---- Line width (line_width_tests.cpp) ---------------------------------------------------------
# Written from the frames (Line_width/Line_WWWW.F: width WWWW + F/8 pixels), not from the test's
# source: the Edge_flag drawing (polygon mode LINE, every edge flag on, no inner panel) on the
# Stipple background, SET_LINE_WIDTH 0x380 in 1/8 pixels. Line_0000.0 draws no lines (points
# only); Line_0064.0's 512 is past 0x1FF and ignored, so the suite's width 1 stays. The rule these
# fit is nv2a_line_covers (nv2a_backend_common.h), exact at width 1.
def line_width(w8):
    """LineWidthTests (from the goldens)."""
    host = _passthrough_init()
    host.m(pgraph.FRONT_POLYGON_MODE, 0x1B01)                  # LINE
    host.m(pgraph.BACK_POLYGON_MODE, 0x1B01)
    host.prepare_draw(0xFF202224)
    host.m(pgraph.LINE_WIDTH, w8)
    _draw_prims(host, W * 0.25, H * 0.10)
    return host.finish()


for _w8 in (0, 4, 8, 24, 64, 128, 512):
    _n = 'Line_%04d.%d' % (_w8 // 8, _w8 % 8)
    SCENES['linewidth_' + _n] = ('Line_width/%s.png' % _n, (lambda w: lambda: line_width(w))(_w8), {})


# ---- Vertex shader rounding: AdjacentGeometry (vertex_shader_rounding_tests.cpp) ---------------
# A 400x200 light grey quad, then a 4x2 grid of 100x100 green quads shifted by a subpixel bias:
# grey seams between neighbours show inconsistent edge rounding; the hardware snaps at 1/16 pixel
# past the half (NV2AState::NV2ARound, 0.5625).
def adjacent_geometry(bias):
    """VertexShaderRoundingTests::TestAdjacentGeometry."""
    host = Host()
    host.suite_init()
    host.m(pgraph.SHADER_STAGE_PROGRAM, 0)
    host.prepare_draw(0xFE404040)
    host.combiner_control(1, True, True)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.set_vertex_shader(shader('passthrough.vsh'))
    q = 100.0
    row_start = float(W // 2) - q * 2
    left, top = row_start, float(H // 2) - q
    z = 1.0
    bz = pgraph._f32(z + 0.0001)
    host.begin(pgraph.QUADS)
    host.set_diffuse(0xFFE0E0E0)
    for vx, vy in ((left, top), (left + q * 4, top), (left + q * 4, top + q * 2), (left, top + q * 2)):
        host.set_vertex(vx, vy, bz, 1.0)
    host.end()
    for _ in range(2):
        bottom = top + q
        for _ in range(4):
            right = left + q
            host.begin(pgraph.QUADS)
            host.set_diffuse(0xFF009900)
            for vx, vy in ((left, top), (right, top), (right, bottom), (left, bottom)):
                host.set_vertex(pgraph._f32(vx + bias), pgraph._f32(vy + bias), z, 1.0)
            host.end()
            left += q
        left, top = row_start, bottom
    return host.finish()


for _b in (0.0, 0.001, 0.4999, 0.5, 0.5624, 0.5625, 0.5626, 0.999, 1.0):
    SCENES['vshround_AdjacentGeometry_%.4f' % _b] = (
        'Vertex_shader_rounding_tests/AdjacentGeometry_%.4f.png' % _b,
        (lambda b: lambda: adjacent_geometry(b))(_b), EXACT)


# ---- Vertex shader independence (vertex_shader_independence_tests.cpp) -------------------------
# MAC_ILU_Independence: "dp3 r0.x, r8.wyz, r8.wyz + rsq r1.z, r0.x" -- paired MAC and ILU ops read
# their inputs before either writes (xemu #721, the Ghoulies butler head). Light blue expected.
# Multioutput: a MAC (and an ILU) op writing oPos and a temp from R12 reads the old oPos.
MAC_ILU_SHADER = (
    0x00000000, 0x0020001b, 0x0836106c, 0x2070f800,      # mov oPos, v0
    0x00000000, 0x0020061b, 0x0836106c, 0x2070f818,      # mov oD0, v3
    0x00000000, 0x002c001b, 0x0c36106c, 0x2f000ff8,      # mov r0, c0
    0x00000000, 0x002c201b, 0x0c36106c, 0x2f100ff8,      # mov r1, c1
    0x00000000, 0x002c401b, 0x0c36106c, 0x2f800ff8,      # mov r8, c2
    0x00000000, 0x08A000DA, 0x85B50800, 0x18020000,      # dp3 r0.x, r8.wyz, r8.wyz + rsq r1.z, r0.x
    0x00000000, 0x0020001b, 0x0836106c, 0x2070f800,      # mov oPos, v0
    0x00000000, 0x0020061b, 0x0836106c, 0x2070f818,      # mov oD0, v3
    0x00000000, 0x002c401b, 0x0c36106c, 0x2f800ff8,      # mov r8, c2
    0x00000000, 0x0020001b, 0x1436106c, 0x2070f819,      # mov oD0, r1
)


def _independence_init():
    host = Host()
    host.suite_init()
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    return host


def mac_ilu_independence():
    """VertexShaderIndependenceTests::TestMACILUIndependence."""
    host = _independence_init()
    left = float(int(W / 5.0))
    right = left + (W - left * 2.0)
    top = float(int(H / 8.0))
    bottom = top + (H - top * 2.0)
    host.prepare_draw(0xFE333333)
    host.set_vertex_shader(list(MAC_ILU_SHADER))
    host.uniform(0, 1.0, 0.0, 0.0, 0.0)
    host.uniform(1, 0.5, 0.5, 0.0, 1.0)
    host.uniform(2, 0.0, 0.0, 0.0, 8.0)
    host.draw_arrays(pgraph.bitri(left, top, right, bottom), ('pos', 'diffuse', 'specular'))
    host.set_vertex_shader(None)
    return host.finish()


def multioutput():
    """VertexShaderIndependenceTests::TestMultiOutput."""
    host = _independence_init()
    host.prepare_draw(0xFE333333)
    host.m(pgraph.SPECULAR_ENABLE, 1)
    size, half = 256.0, 128.0
    left = (W - size) / 2.0
    top = (H - size) / 2.0 + 16.0
    z = 1.0
    red, green = 0.5, 0.5
    mio = shader('vertex_shader_mac_independence_tests.vsh')
    passthrough = shader('passthrough.vsh')

    def quad(x0, y0, x1, y1):
        host.begin(pgraph.QUADS)
        for vx, vy in ((x0, y0), (x1, y0), (x1, y1), (x0, y1)):
            host.set_vertex(vx, vy, z)
        host.end()

    host.set_vertex_shader(passthrough)
    host.begin(pgraph.QUADS)
    host.set_diffuse_f(red, green, 0.0, 1.0)
    for vx, vy in ((left, top), (left + half, top), (left + half, top + size), (left, top + size)):
        host.set_vertex(vx, vy, z)
    host.end()
    host.set_vertex_shader(mio)
    host.set_diffuse_f(red, 0.0, 0.0, 1.0)
    host.set_specular_f(0.0, green, 0.0, 1.0)
    quad(left + half, top, left + size, top + half)
    host.set_vertex_shader(passthrough)
    host.begin(pgraph.QUADS)
    host.set_diffuse_f(red, red, red, 1.0)
    for vx, vy in ((left, top + half), (left + half, top + half), (left + half, top + size), (left, top + size)):
        host.set_vertex(vx, vy, z)
    host.end()
    host.set_vertex_shader(mio)
    host.set_diffuse_f(red, 0.0, 0.0, 1.0)
    host.final_combiner0_just(pgraph.SRC_SPECULAR)
    quad(left + half, top + half, left + size, top + size)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.set_vertex_shader(None)
    return host.finish()


SCENES['vshindep_MAC_ILU_Independence'] = ('Vertex_shader_independence_tests/MAC_ILU_Independence.png',
                                           mac_ilu_independence, EXACT)
SCENES['vshindep_Multioutput'] = ('Vertex_shader_independence_tests/Multioutput.png', multioutput, EXACT)


# ---- Fog (fog_tests.cpp: FogTests, FogCustomShaderTests, FogInfiniteFogCoordinateTests) --------
# Four white triangles from z 0 to 200 in reddish-purple planar fog, the six fog modes; fixed
# function ("Fog"), through projection_vertex_shader_no_lighting.vsh with oFog = W ("Fog_vsh"), and
# with oFog = 1/0 = +inf ("Fog_inf_coord", xemu #2474's kin). Smooth gradients: the default allowance.
FOG_MODES = {'linear': 0x2601, 'exp': 0x800, 'exp2': 0x801, 'exp_abs': 0x802, 'exp2_abs': 0x803,
             'linear_abs': 0x804}
FOG_TRIANGLES = (((-1.5, -1.5, 0.0), (-2.5, 0.6, 0.0), (-0.5, 0.6, 0.0)),
                 ((0.0, -1.5, 5.0), (-1.0, 0.75, 10.0), (2.0, 0.75, 20.0)),
                 ((5.0, -2.0, 30.0), (3.0, 2.0, 40.0), (12.0, 2.0, 70.0)),
                 ((20.0, -10.0, 50.0), (12.0, 10.0, 125.0), (80.0, 10.0, 200.0)))


def fog(mode, variant):
    """FogTests::Initialize (+ the variant's) and FogTests::Test(mode, PLANAR, 0xFF)."""
    f = pgraph._f32
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
    host.m(pgraph.FOG_ENABLE, 1)
    if variant != 'ff':
        host.set_vertex_shader(shader('projection_vertex_shader_no_lighting.vsh' if variant == 'vsh'
                                      else 'fog_infinite_fogc_test.vsh'))
        pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0, z_max=float(0x7FFF),
                                            d3d_viewport=False)
    host.prepare_draw(0xFF303030)
    host.m(pgraph.FOG_COLOR, 0x7F2030 + (0xFF << 24))
    host.m(pgraph.FOG_GEN_MODE, 2)
    host.m(pgraph.FOG_MODE, FOG_MODES[mode])
    bias, mult = 0.0, 1.0
    if mode.startswith('linear'):
        mult = f(-1.0 / (200.0 - 1.0))
        bias = f(1.0 + -200.0 * mult)
    elif mode.startswith('exp2'):
        bias, mult = 1.5, f(-0.025 / (2.0 * f(2.3548)))
    else:
        bias, mult = 1.5, f(-0.025 / (2.0 * f(5.5452)))
    host.mf(pgraph.FOG_PARAMS, bias, mult, 0.0)
    verts = [{'pos': p, 'diffuse': (1.0, 1.0, 1.0, 1.0)} for tri in FOG_TRIANGLES for p in tri]
    host.draw_arrays(verts, ('pos', 'diffuse'))
    return host.finish()


for _suite, _variant in (('Fog', 'ff'), ('Fog_vsh', 'vsh'), ('Fog_inf_coord', 'inf')):
    for _m in FOG_MODES:
        SCENES['%s_%s' % (_suite.lower(), _m)] = ('%s/AFF-%s-planar.png' % (_suite, _m),
                                                 (lambda m, v: lambda: fog(m, v))(_m, _variant), {})


# ---- Fog_coord_vec4 (fog_tests.cpp: FogVec4CoordTests) -------------------------------------------
# The Fog_vsh triangles in green linear fog whose factor is the program's oFog, written with every
# write mask, in one instruction (XZ: "mov oFog.xz, #fog_value.xz") or one component per
# instruction in the order named (W_X: "mov oFog.w, #fog_value.w" then "mov oFog.x, ..."; the
# tests' fog_vec4_*.vsh). On the hardware any masked write puts the result's x in the fog
# register's x, which the fog unit reads (xemu glsl/vsh-prog.c fog_mask_str): YZW with (0, 0.5,
# 0.75, 1) fogs by 0.5 (yzww's x), W alone by w. CoordNotSet (the carry-over) is not ported.
FOG_VEC4_TESTS = (('X', (0.0, 0.0, 0.0, 0.0)), ('X', (0.9, 0.0, 0.0, 0.0)),
                  ('Y', (0.0, 0.0, 0.0, 0.0)), ('Y', (0.0, 0.1, 0.0, 0.0)), ('Y', (0.0, 0.6, 0.0, 0.0)),
                  ('Z', (0.0, 0.0, 0.0, 0.0)), ('Z', (0.0, 0.0, 0.2, 0.0)), ('Z', (0.0, 0.0, 0.8, 0.0)),
                  ('W', (0.0, 0.25, 0.0, 0.0)), ('W', (0.5, 0.5, 0.0, 0.0)), ('W', (1.0, 0.0, 0.0, 0.5)),
                  ('W', (0.3, 0.3, 0.3, 1.0)),
                  ('XY', (0.25, 0.5, 0.0, 0.0)), ('XY', (0.65, 0.75, 0.0, 0.0)),
                  ('XZ', (0.25, 0.0, 0.75, 0.0)), ('XZ', (0.65, 0.0, 0.33, 0.0)),
                  ('XW', (0.25, 0.0, 0.0, 0.5)), ('XW', (0.65, 0.0, 0.0, 0.0)),
                  ('YZ', (0.0, 0.5, 0.75, 0.0)), ('YZ', (0.0, 0.75, 0.33, 0.0)),
                  ('YW', (0.0, 0.5, 0.0, 1.0)), ('YW', (0.0, 0.75, 0.0, 0.0)),
                  ('ZW', (0.0, 0.0, 0.33, 0.0)), ('ZW', (0.0, 0.0, 0.75, 1.0)),
                  ('XYZ', (0.25, 0.5, 0.75, 0.0)), ('XYZ', (0.65, 0.75, 0.33, 0.0)),
                  ('XZW', (0.25, 0.0, 0.75, 1.0)), ('XZW', (0.65, 0.0, 0.33, 0.0)),
                  ('YZW', (0.0, 0.5, 0.75, 1.0)), ('YZW', (0.0, 0.75, 0.33, 0.0)),
                  ('XYZW', (0.25, 0.5, 0.75, 1.0)), ('XYZW', (0.65, 0.75, 0.33, 0.0)),
                  ('W_X', (0.25, 0.0, 0.0, 0.5)), ('W_X', (0.65, 0.0, 0.0, 0.0)),
                  ('W_Y', (0.0, 0.75, 0.75, 0.25)), ('W_Y', (1.0, 0.0, 1.0, 0.75)),
                  ('W_Z_Y_X', (0.25, 0.5, 0.75, 1.0)), ('W_Z_Y_X', (1.0, 0.75, 0.5, 0.25)),
                  ('X_Y_Z_W', (0.0, 0.33, 0.66, 0.9)), ('X_Y_Z_W', (1.0, 0.25, 0.75, 0.5)))
FOG_VEC4_VSH = """#model_matrix matrix4 96
#view_matrix matrix4 100
#projection_matrix matrix4 104
#fog_value vector 120
%matmul4x4 r0 iPos #model_matrix
%matmul4x4 r1 r0 #view_matrix
%matmul4x4 r0 r1 #projection_matrix
rcp r1.x, r0.w
mul oPos.xyz, r0, r1.x
mov oPos.w, r0
mov oD0, iDiffuse
"""


@functools.lru_cache(maxsize=None)
def _fog_vec4_shader(masks):
    lines = ''.join('mov oFog.%s, #fog_value.%s\n' % (m.lower(), m.lower()) for m in masks.split('_'))
    return tuple(vsh.assemble(FOG_VEC4_VSH + lines))


def fog_vec4(masks, value):
    """FogCustomShaderTests::Initialize, FogVec4CoordTests::Initialize and Test(config)."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    host.m(pgraph.FOG_ENABLE, 1)
    host.set_vertex_shader(_fog_vec4_shader(masks))
    pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0, z_max=float(0x7FFF),
                                        d3d_viewport=False)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)          # alpha 1
    host.m(pgraph.FOG_COLOR, 0x0000FF00)
    host.m(pgraph.FOG_GEN_MODE, 0)
    host.m(pgraph.FOG_MODE, FOG_MODES['linear'])
    host.mf(pgraph.FOG_PARAMS, 1.0, 1.0, 0.0)                       # factor = oFog.x
    host.uniform(24, *value)
    # out = fog * fog colour + (1 - fog) * diffuse
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_FOG, False, False),
                         c=(pgraph.SRC_DIFFUSE, False, False))
    host.prepare_draw(0xFF303030)
    verts = [{'pos': p, 'diffuse': (1.0, 1.0, 1.0, 1.0)} for tri in FOG_TRIANGLES for p in tri]
    host.draw_arrays(verts, ('pos', 'diffuse'))
    return host.finish()


for _masks, _v in FOG_VEC4_TESTS:
    _n = '%s-%s' % (_masks, '_'.join('%.2f' % c for c in _v))
    SCENES['fogvec4_' + _n] = ('Fog_coord_vec4/%s.png' % _n,
                               (lambda m, v: lambda: fog_vec4(m, v))(_masks, _v), {})


# ---- Fog_gen (fog_gen_tests.cpp: FogGenTests) -----------------------------------------------------
# Rows of 22-px blue quads, each with its own fog coordinate (50 down by 0.2) and z (-6 up by 0.5;
# the right edge 1 deeper), specular alpha 0 / 1 / 0.75 / 0.25 at the corners, in red fog under every
# SET_FOG_GEN_MODE and fog mode: fixed function ("FF", immediate mode) and through
# projection_vertex_shader_no_lighting_explicit_fog.vsh, whose oFog is a constant ("VS").
FOG_GEN_MODES = {'spec_alpha': 0, 'radial': 1, 'planar': 2, 'abs_planar': 3, 'fog_x': 6}


def fog_gen(mode, gen, ff):
    """FogGenTests::Initialize and Test(name, mode, gen, ff)."""
    f = pgraph._f32
    host = Host()
    host.suite_init()
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.SPECULAR_ENABLE, 1)
    host.m(pgraph.LIGHT_CONTROL, 1)                           # SEPARATE_SPECULAR
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1(g=(pgraph.SRC_DIFFUSE, True, False), specular_clamp=True)
    host.xdk_default_viewport_and_matrices()
    if ff:
        host.set_vertex_shader(None)
        inv = pgraph.mat_invert(host.composite)
    else:
        host.set_vertex_shader(shader('projection_vertex_shader_no_lighting_explicit_fog.vsh'))
        pv, view = pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0,
                                                       d3d_viewport=False)
        inv = pgraph.mat_invert(pgraph.mat_mul(view, pv))
    host.m(pgraph.FOG_COLOR, 0xDD0000FF)
    host.m(pgraph.FOG_GEN_MODE, FOG_GEN_MODES[gen])
    host.m(pgraph.FOG_MODE, FOG_MODES[mode])
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 2.0, 0.0)
    spec_ff = gen == 'spec_alpha' and ff
    if mode.startswith('linear'):
        if spec_ff:
            bias, mult = 0.0, 2.0
        else:
            mult = f(-1.0 / 200.0)
            bias = f(1.0 + -200.0 * mult)
    elif mode.startswith('exp2'):
        bias, mult = (0.5, f((1.0 / 32.0) ** 0.5)) if spec_ff else (1.5, f(-0.025 / (2.0 * f(2.3548))))
    else:
        bias, mult = (0.5, 1.0 / 16.0) if spec_ff else (1.5, f(-0.025 / (2.0 * f(5.5452))))
    host.mf(pgraph.FOG_PARAMS, bias, mult, 0.0)
    host.prepare_draw(0xFF232623)

    def vertex(x, y, z, spec_a):
        host.set_specular_f(0.0, 0.0, 0.0, spec_a)
        host.set_vertex(*pgraph.unproject((x, y, z, 1.0), inv, z), 1.0)

    left, top, right, bottom = 48.0, 70.0, float(W - (48 + 22)), float(H - 22)
    z, fog_x = -6.0, 50.0
    while top < bottom:
        if ff:
            host.set_fog_coord(fog_x)
        else:
            host.uniform(24, fog_x, 0.0, 0.0, 0.0)
            host.upload_constants()
        r, b = left + 22.0, top + 22.0
        host.begin(pgraph.QUADS)
        host.set_normal(0.0, 0.0, -1.0)
        host.set_diffuse_f(0.0, 0.0, 1.0, 1.0)
        vertex(left, top, z, 0.0)
        vertex(r, top, z + 1.0, 1.0)
        vertex(r, b, z + 1.0, 0.75)
        vertex(left, b, z, 0.25)
        host.end()
        left += 24.0
        if left >= right:
            left = 48.0
            top += 24.0
        z += 0.5
        fog_x -= 0.2
    return host.finish()


for _ff in (False, True):
    for _g in FOG_GEN_MODES:
        for _m in FOG_MODES:
            SCENES['foggen_%s-%s-%s' % ('ff' if _ff else 'vs', _m, _g)] = (
                'Fog_gen/FogGen_%s-%s-%s.png' % ('FF' if _ff else 'VS', _m, _g),
                (lambda m, g, ff: lambda: fog_gen(m, g, ff))(_m, _g, _ff), {})


# ---- Fog_param (fog_param_tests.cpp: FogParamTests) -----------------------------------------------
# Fixed function, FOG_X: rows of 24-px blue quads whose fog coordinate steps from -1.4 by 0.01, in red
# fog, under SET_FOG_PARAMS (the mode's "zero" bias, multiplier m) for eight m of each sign; and
# FogZeroBias, flat teal quads at fog coordinate -1 with the bias stepping from 1.0 by 0.005.
FOG_PARAM_MODES = {'lin': (0x2601, 2.0), 'exp': (0x800, 1.51), 'exp2': (0x801, 1.5),
                   'exp_abs': (0x802, 1.5075), 'exp2_abs': (0x803, 1.5), 'lin_abs': (0x804, 2.0)}


def _fog_param_host():
    host = Host()
    host.suite_init()
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.FOG_COLOR, 0xFF0000FF)
    host.m(pgraph.FOG_GEN_MODE, 6)                            # FOG_X
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 2.0, 0.0)
    host.combiner_control(1)
    host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, False, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))
    host.input_alpha_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, True, pgraph.MAP_UNSIGNED_INVERT))
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1(g=(pgraph.SRC_DIFFUSE, True, False), specular_clamp=True)
    host.xdk_default_viewport_and_matrices()
    host.set_vertex_shader(None)
    return host, pgraph.mat_invert(host.composite)


def _fog_param_quad(host, inv, left, top, size, z, right_dz, diffuse):
    def vertex(x, y, zz):
        host.set_vertex(*pgraph.unproject((x, y, zz, 1.0), inv, zz), 1.0)
    host.begin(pgraph.QUADS)
    host.set_normal(0.0, 0.0, -1.0)
    host.set_diffuse_f(*diffuse)
    vertex(left, top, z)
    vertex(left + size, top, z + right_dz)
    vertex(left + size, top + size, z + right_dz)
    vertex(left, top + size, z)
    host.end()


def fog_param(mode, mult):
    """FogParamTests::Test(name, mode, ZeroBias(mode), mult)."""
    host, inv = _fog_param_host()
    fmode, bias = FOG_PARAM_MODES[mode]
    host.m(pgraph.FOG_MODE, fmode)
    host.mf(pgraph.FOG_PARAMS, bias, mult, 0.0)
    host.prepare_draw(0xFF231F23)
    left, top, right, bottom = 60.0, 70.0, float(W - (60 + 24)), float(H - 24)
    fog_x = pgraph._f32(-1.4)
    while top < bottom:
        host.set_fog_coord(fog_x)
        _fog_param_quad(host, inv, left, top, 24.0, 0.0, 1.0, (0.0, 0.0, 1.0, 1.0))
        left += 25.0
        if left >= right:
            left = 60.0
            top += 25.0
        fog_x = pgraph._f32(fog_x + pgraph._f32(0.01))
    return host.finish()


def fog_zero_bias(mode):
    """FogParamTests::TestBiasZeroPoint(name, mode)."""
    host, inv = _fog_param_host()
    fmode, _ = FOG_PARAM_MODES[mode]
    host.m(pgraph.FOG_COLOR, 0xFF0000FF)
    host.m(pgraph.FOG_GEN_MODE, 6)
    host.m(pgraph.FOG_MODE, fmode)
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 2.0, 0.0)
    host.prepare_draw(0xFF231F23)
    host.set_fog_coord(-1.0)
    left, top, right, bottom = 48.0, 46.0, float(W - (48 + 24)), float(H - 24)
    bias = 1.0
    while top < bottom:
        host.mf(pgraph.FOG_PARAMS, bias, 0.0, 0.0)
        _fog_param_quad(host, inv, left, top, 24.0, 1.0, 0.0, (0.0, 0.5, 0.5, 1.0))
        left += 26.0
        if left >= right:
            left = 48.0
            top += 25.0
        bias = pgraph._f32(bias + pgraph._f32(0.005))
    return host.finish()


for _m in FOG_PARAM_MODES:
    for _v in (1.0, 2.0, -1.0, -2.0, 0.5, -0.5, -0.25, 0.25):
        SCENES['fogparam_%.2f-%s' % (_v, _m)] = ('Fog_param/FogParam%.2f-%s.png' % (_v, _m),
                                                (lambda m, v: lambda: fog_param(m, v))(_m, _v), {})
    SCENES['fogparam_zerobias-%s' % _m] = ('Fog_param/FogZeroBias-%s.png' % _m,
                                           (lambda m: lambda: fog_zero_bias(m))(_m), {})


# ---- Fog_exceptional_value (fog_exceptional_value_tests.cpp: FogExceptionalValueTests) --------------
# 64-px quads through projection_vertex_shader_no_lighting_explicit_fog.vsh (oFog a constant; "RCP-":
# its reciprocal, _rcp_fog.vsh), one per fog value from 0 through +-Inf, NaNs, +-Max and the
# denormals, in red fog under four gen modes and the six fog modes; "INF-" / "NaN-": oFog +Inf / NaN
# under 4 biases x 6 multipliers. Diffuse and specular per corner.
FOG_EXC_VALUES = (0x00000000, 0x3F800000, 0x41200000, 0x42C80000, 0x447A0000, 0xBF9EB852, 0xC12C0000,
                  0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001, 0xFF800001, 0x7F7FFFFF,
                  0xFF7FFFFF, 0x00800000, 0x80800000, 0x007FFFFF, 0x807FFFFF, 0x00000001, 0x80000001)
FOG_EXC_GENS = ('spec_alpha', 'planar', 'abs_planar', 'fog_x')
_N = (0.099014754297667, 0.990147542976674)


def _fog_exc_host(rcp=False):
    f = pgraph._f32
    host = Host()
    host.suite_init()
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.SPECULAR_ENABLE, 1)
    host.m(pgraph.LIGHT_CONTROL, 1)                           # SEPARATE_SPECULAR
    host.combiner_control(1)
    host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, False, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))
    host.input_alpha_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, True, pgraph.MAP_UNSIGNED_INVERT))
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1(g=(pgraph.SRC_DIFFUSE, True, False), specular_clamp=True)
    host.xdk_default_viewport_and_matrices()
    host.set_vertex_shader(shader('projection_vertex_shader_no_lighting_rcp_fog.vsh' if rcp
                                  else 'projection_vertex_shader_no_lighting_explicit_fog.vsh'))
    pv, view = pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0,
                                                   d3d_viewport=False)
    return host, pgraph.mat_invert(pgraph.mat_mul(view, pv))


def _fog_exc_params(mode):
    f = pgraph._f32
    if mode.startswith('linear'):
        mult = f(-1.0 / (200.0 - 1.0))
        return f(1.0 + -200.0 * mult), mult
    if mode.startswith('exp2'):
        return 1.5, f(-0.025 / (2.0 * f(2.3548)))
    return 1.5, f(-0.025 / (2.0 * f(5.5452)))


def _fog_exc_quad(host, inv, left, top):
    right, bottom = left + 64.0, top + 64.0
    corners = ((left, top, 0.0, (0.25, 0.5, 0.5, 1.0), 0.0, (-_N[0], -_N[0], -_N[1])),
               (right, top, 2.0, (0.25, 0.25, 0.75, 1.0), 1.0, (_N[0], -_N[0], -_N[1])),
               (right, bottom, 2.0, (0.25, 0.0, 1.0, 1.0), 0.75, (_N[0], _N[0], -_N[1])),
               (left, bottom, 0.0, (0.25, 0.75, 0.25, 1.0), 0.25, (-_N[0], _N[0], -_N[1])))
    host.begin(pgraph.QUADS)
    for x, y, z, diffuse, spec_a, normal in corners:
        host.set_diffuse_f(*diffuse)
        host.set_specular_f(0.0, 0.0, 0.0, spec_a)
        host.set_normal(*normal)
        host.set_vertex(*pgraph.unproject((x, y, z, 1.0), inv, z), 1.0)
    host.end()


def _fog_exc_setup(host, mode, gen):
    host.m(pgraph.FOG_COLOR, 0xDD0000FF)
    host.m(pgraph.FOG_GEN_MODE, FOG_GEN_MODES[gen])
    host.m(pgraph.FOG_MODE, FOG_MODES[mode])


def fog_exc(mode, gen, rcp):
    """FogExceptionalValueTests::Test(name, mode, gen, use_rcp)."""
    host, inv = _fog_exc_host(rcp)
    _fog_exc_setup(host, mode, gen)
    host.mf(pgraph.FOG_PARAMS, *_fog_exc_params(mode), 0.0)
    host.prepare_draw(0xFF232623)
    left, top, right = 48.0, 70.0, float(W - (48 + 64))
    for bits in FOG_EXC_VALUES:
        host.uniform(24, bits, 0, 0, 0, raw=True)
        host.upload_constants()
        _fog_exc_quad(host, inv, left, top)
        left += 88.0
        if left >= right:
            left = 48.0
            top += 102.0
    return host.finish()


def fog_exc_params(mode, gen, bits):
    """FogExceptionalValueTests::TestParams(name, mode, gen, bits)."""
    f = pgraph._f32
    host, inv = _fog_exc_host()
    host.uniform(24, bits, 0, 0, 0, raw=True)
    host.prepare_draw(0xFF232623)
    _fog_exc_setup(host, mode, gen)
    mults = (f(-1.0 / 199.0), f(-0.025 / (2.0 * f(5.5452))), f(-0.025 / (2.0 * f(2.3548))), 1.0, 0.0,
             -1000.0)
    left, top, right = 48.0, 70.0, float(W - (48 + 64))
    for bias in (-1.0, 1.0, 1.5, 1000.0):
        for mult in mults:
            host.mf(pgraph.FOG_PARAMS, bias, mult, 0.0)
            _fog_exc_quad(host, inv, left, top)
            left += 88.0
            if left >= right:
                left = 48.0
                top += 102.0
    return host.finish()


for _g in FOG_EXC_GENS:
    for _m in FOG_MODES:
        _n = '%s-%s' % (_m, _g)
        SCENES['fogexc_' + _n] = ('Fog_exceptional_value/FogExc-%s.png' % _n,
                                  (lambda m, g: lambda: fog_exc(m, g, False))(_m, _g), {})
        SCENES['fogexc_rcp-' + _n] = ('Fog_exceptional_value/RCP-FogExc-%s.png' % _n,
                                      (lambda m, g: lambda: fog_exc(m, g, True))(_m, _g), {})
        SCENES['fogexc_inf-' + _n] = ('Fog_exceptional_value/INF-FogExc-%s.png' % _n,
                                      (lambda m, g: lambda: fog_exc_params(m, g, 0x7F800000))(_m, _g), {})
        SCENES['fogexc_nan-' + _n] = ('Fog_exceptional_value/NaN-FogExc-%s.png' % _n,
                                      (lambda m, g: lambda: fog_exc_params(m, g, 0x7FC00000))(_m, _g), {})


# ---- Fog_planar_vsh (fog_tests.cpp: FogPlanarVertexShaderTests) ------------------------------------
# A Tron 2.0 set-up: a vertex program writing oFog from c[120] (mov, or rcp), SET_FOG_GEN_MODE PLANAR
# or FOG_X, a zero fog plane, LINEAR fog with bias 2.48148155 and multiplier -0.0007407407 in black
# fog: Fog's four grey triangles ("ZeroPlane_*"), or eight white swatches at oFog 0..2500 showing the
# factor as grey ("Sweep_*"). The shaders are PerspectiveVertexShaderNoLighting's defaults (near 1,
# far 10, z 0..0x7FFF) looking from (0, 0, -7).
FOG_PLANAR_BIAS, FOG_PLANAR_MULT = 2.48148155, -0.0007407407


def _fog_planar_state(host, gen):
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.FOG_COLOR, 0x00000000)
    host.m(pgraph.FOG_GEN_MODE, FOG_GEN_MODES[gen])
    host.m(pgraph.FOG_MODE, FOG_MODES['linear'])
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 0.0, 0.0)
    host.mf(pgraph.FOG_PARAMS, FOG_PLANAR_BIAS, FOG_PLANAR_MULT, 0.0)


def _fog_planar_host(rcp):
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    host.set_vertex_shader(shader('projection_vertex_shader_no_lighting_rcp_fog.vsh' if rcp
                                  else 'projection_vertex_shader_no_lighting_explicit_fog.vsh'))
    pv, view = pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 10.0,
                                                   z_max=float(0x7FFF), d3d_viewport=False)
    return host, pgraph.mat_invert(pgraph.mat_mul(view, pv))


def fog_planar_zero(gen, rcp, value):
    """FogPlanarVertexShaderTests::TestPlanarZeroPlane."""
    host, _ = _fog_planar_host(rcp)
    host.uniform(24, value, 0.0, 0.0, 0.0)
    _fog_planar_state(host, gen)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
    host.prepare_draw(0xFF232623)
    verts = [{'pos': p, 'diffuse': (0.5, 0.5, 0.5, 1.0)} for tri in FOG_TRIANGLES for p in tri]
    host.draw_arrays(verts, ('pos', 'diffuse'))
    return host.finish()


def fog_planar_sweep(gen):
    """FogPlanarVertexShaderTests::TestFogFactorSweep."""
    host, inv = _fog_planar_host(False)
    _fog_planar_state(host, gen)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_ZERO, False, False))
    host.final_combiner1_just(pgraph.SRC_ZERO, False, True)
    host.prepare_draw(0xFF202020)
    for i, v in enumerate((0.0, 1.0, 650.0, 1000.0, 1325.0, 1650.0, 2000.0, 2500.0)):
        host.uniform(24, v, 0.0, 0.0, 0.0)
        host.upload_constants()
        left, right, top, bottom = 36.0 + 72.0 * i, 92.0 + 72.0 * i, 90.0, 350.0
        host.begin(pgraph.QUADS)
        host.set_diffuse_f(1.0, 1.0, 1.0, 1.0)
        for x, y in ((left, top), (right, top), (right, bottom), (left, bottom)):
            host.set_vertex(*pgraph.unproject((x, y, 0.0, 1.0), inv, 0.0), 1.0)
        host.end()
    return host.finish()


for _name, _builder in (('ZeroPlane_RCP1_Planar', lambda: fog_planar_zero('planar', True, 1.0)),
                        ('ZeroPlane_RCP1_FogX', lambda: fog_planar_zero('fog_x', True, 1.0)),
                        ('ZeroPlane_MOV1_Planar', lambda: fog_planar_zero('planar', False, 1.0)),
                        ('ZeroPlane_RCP0_Planar', lambda: fog_planar_zero('planar', True, 0.0)),
                        ('Sweep_Planar', lambda: fog_planar_sweep('planar')),
                        ('Sweep_FogX', lambda: fog_planar_sweep('fog_x'))):
    SCENES['fogplanarvsh_' + _name] = ('Fog_planar_vsh/%s.png' % _name, _builder, {})


# ---- Fog_eye_space_W (fog_eye_space_w_tests.cpp: FogEyeSpaceWTests) --------------------------------
# Fixed function, immediate mode: strips of 16 quads whose eye z runs 3..40 across the screen, in
# light-blue fog under PLANAR / ABS_PLANAR / RADIAL and LINEAR / EXP / EXP2, each strip with its own
# model-view: scaled by k ("MVScale"), the vertex's w scaled ("VertexW", the vertex itself times w),
# a projective w column 1 + a x ("MVProjective"), or the w column zeroed and [3][3] = w ("MVZeroW").
# The composite (the screen position) stays the XDK default's.
FOG_EYEW_GENS = {'planar': 2, 'abs_planar': 3, 'radial': 1}
FOG_EYEW_MODES = {'lin': 0x2601, 'exp': 0x800, 'exp2': 0x801}
FOG_EYEW_VARIANTS = {
    'MVScale': ((1.0, False), (0.5, False), (2.0, False), (18.0, False), (-1.0, False)),
    'VertexW': ((1.0, False), (0.5, False), (2.0, False), (18.0, False)),
    'MVProjective': ((0.0, False), (0.02, False), (0.05, False), (-0.02, False)),
    'MVZeroW': ((1.0, False), (0.0, False), (-0.0, False), (1e-6, False), (-1e-6, False), (0.0, True)),
}


def fog_eye_w(variant, gen, mode):
    """FogEyeSpaceWTests::Initialize and Test(name, variant, gen, fog)."""
    f = pgraph._f32
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.m(pgraph.LIGHTING_ENABLE, 0)
    host.m(pgraph.SPECULAR_ENABLE, 0)
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.FOG_COLOR, 0xFF64B4D2)
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 1.0, 0.0)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1(g=(pgraph.SRC_DIFFUSE, True, False))
    host.xdk_default_viewport_and_matrices()
    host.m(pgraph.FOG_GEN_MODE, FOG_EYEW_GENS[gen])
    host.m(pgraph.FOG_MODE, FOG_EYEW_MODES[mode])
    if mode == 'lin':
        mult = f(-1.0 / 60.0)
        bias = f(1.0 + -60.0 * mult)
    elif mode == 'exp':
        bias, mult = 1.5, f(-0.03 / (2.0 * f(5.5452)))
    else:
        bias, mult = 1.5, f(-0.04 / (2.0 * f(2.3548)))
    host.mf(pgraph.FOG_PARAMS, bias, mult, 0.0)
    host.prepare_draw(0xFF232623)
    inv = pgraph.mat_invert(host.composite)
    default_mv = [row[:] for row in host.mv]
    eye_to_world_z = -default_mv[3][2]
    for i, (value, zero_xyz) in enumerate(FOG_EYEW_VARIANTS[variant]):
        mv = [row[:] for row in default_mv]
        scale = 1.0
        if variant == 'MVScale':
            mv = [[v * value for v in row] for row in mv]
        elif variant == 'VertexW':
            scale = value
        elif variant == 'MVProjective':
            for row in mv:
                row[3] += value * row[0]
        else:
            for row in mv:
                if zero_xyz:
                    row[0] = row[1] = row[2] = 0.0
                row[3] = 0.0
            mv[3][3] = value
        host.m(pgraph.MODEL_VIEW_MATRIX, *pgraph._f(*[mv[c][r] for r in range(4) for c in range(4)]))
        top = 25.0 + 25.0 * (2 + 2 * i)
        bottom = top + 45.0
        host.begin(pgraph.QUADS)
        host.set_diffuse_f(0.15, 0.15, 0.2, 1.0)
        seg = 490.0 / 16.0
        for k in range(16):
            x0 = 130.0 + seg * k
            x1 = x0 + seg
            for x, y in ((x0, top), (x1, top), (x1, bottom), (x0, bottom)):
                eye_z = 3.0 + 37.0 * (x - 130.0) / 490.0
                world_z = eye_z + eye_to_world_z
                w = pgraph.unproject((x, y, world_z, 1.0), inv, world_z)
                host.set_vertex(w[0] * scale, w[1] * scale, w[2] * scale, scale)
        host.end()
    return host.finish()


for _v in FOG_EYEW_VARIANTS:
    for _g in FOG_EYEW_GENS:
        for _m in FOG_EYEW_MODES:
            SCENES['fogeyew_%s-%s-%s' % (_v, _g, _m)] = ('Fog_eye_space_W/%s-%s-%s.png' % (_v, _g, _m),
                                                         (lambda v, g, m: lambda: fog_eye_w(v, g, m))(_v, _g, _m),
                                                         {})


# ---- Point_size (point_size_tests.cpp: PointSizeTests) ---------------------------------------------
# Grids of points, each with SET_POINT_SIZE one step (1/8 px units) bigger than the last, smooth
# (SET_POINT_SMOOTH_ENABLE) or not, fixed function (positions unprojected through the XDK default
# composite) or through passthrough.vsh in screen space; and the largest size, 0x2F0, beside 64-px
# rulers.
def _point_size_host(vs):
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_MASK, 0)
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    host.m(pgraph.STENCIL_MASK, 0)
    host.set_vertex_shader(shader('passthrough.vsh') if vs else None)
    return host, pgraph.mat_invert(host.composite)


def _point_vertex(host, inv, vs, x, y, z):
    if vs:
        host.set_vertex(x, y, z, 1.0)
    else:
        host.set_vertex(*pgraph.unproject((x, y, z, 1.0), inv, z), 1.0)


def point_size_grid(smooth, inc, vs):
    """PointSizeTests::Test(name, smooth, inc, use_shader)."""
    host, inv = _point_size_host(vs)
    host.prepare_draw(0xFF222322)
    host.m(pgraph.POINT_SMOOTH_ENABLE, 1 if smooth else 0)
    x_step, y_step = (40, 30) if inc == 1 else (64, 64)
    size = 0
    r = 0.1
    y = 100
    while y < 480:
        b = 0.1
        x = 20
        while x < 640:
            host.m(pgraph.POINT_SIZE, size)
            size += inc
            host.begin(pgraph.POINTS)
            host.set_diffuse_f(r, 0.65, b, 1.0)
            _point_vertex(host, inv, vs, float(x), float(y), 0.5)
            host.end()
            b += 0.1
            x += x_step
        r += 0.1
        y += y_step
    host.m(pgraph.POINT_SMOOTH_ENABLE, 0)
    return host.finish()


def point_size_largest(vs):
    """PointSizeTests::TestLargestPointSize."""
    host, inv = _point_size_host(vs)
    host.prepare_draw(0xFF444444)
    host.m(pgraph.POINT_SMOOTH_ENABLE, 0)

    def quad(l, t, r, b):
        for x, y in ((l, t), (r, t), (r, b), (l, b)):
            _point_vertex(host, inv, vs, x, y, 1.0)

    def draw(cy):
        cx = float((W - 64) // 3)
        host.set_diffuse(0xFFBBBBBB)
        host.begin(pgraph.POINTS)
        _point_vertex(host, inv, vs, cx, cy, 1.0)
        host.end()
        host.set_diffuse(0xFF00BB00)
        cx *= 2.0
        left, top = cx - 32.0, cy - 32.0
        rects = ((left, top, left + 64.0, top + 64.0), (left - 4.0, top, left - 2.0, top + 64.0),
                 (left, top - 4.0, left + 64.0, top - 2.0))
        if vs:
            host.begin(pgraph.QUADS)
            for rc in rects:
                quad(*rc)
            host.end()
        else:
            for rc in rects:
                host.begin(pgraph.QUADS)
                quad(*rc)
                host.end()
        host.set_diffuse(0xFFFFFFFF)
        host.m(pgraph.POINT_SIZE, 0x2F0)
        host.begin(pgraph.POINTS)
        _point_vertex(host, inv, vs, cx, cy, 1.0)
        host.end()

    cy = float((H - 64) // 3)
    host.m(pgraph.POINT_SIZE, 0x08)
    draw(cy)
    host.m(pgraph.POINT_SIZE, 0x1FF)
    draw(cy * 2.0)
    return host.finish()


def _unprojected_vertex(host, inv, x, y, z):
    """UnprojectPoint(result, (x, y, z, 1)) (the inverse composite, over w), then SetVertex of
    the vector (VERTEX4F, w 1)."""
    v = (x, y, z, 1.0)
    p = [sum(v[i] * inv[i][j] for i in range(4)) for j in range(4)]
    host.set_vertex(p[0] / p[3], p[1] / p[3], p[2] / p[3], 1.0)


POINT_PARAMS = 0x0A30          # SCALE_FACTOR_A, B, C, SIZE_RANGE, _DUP_1, _DUP_2, SCALE_BIAS, MIN_SIZE


def point_size_smallest(vs):
    """PointSizeTests::TestSmallestPointSize: sizes 0..8 (1/8 px units); through passthrough.vsh
    the size is the vertex's own (v6, ignored without point params) with smoothing on."""
    host, inv = _point_size_host(vs)
    host.prepare_draw(0xFF444444)
    host.m(pgraph.POINT_SMOOTH_ENABLE, 1 if vs else 0)
    host.set_diffuse(0xFFFFFFFF)
    left, inc = 16.0, float((W - 32 - 8) // 7)
    for i in range(9):
        if vs:
            host.draw_arrays([{'pos': (left, 240.0, 1.0, 1.0), 'point_size': (i / 8.0,)}],
                             ('pos', 'point_size'), prim=pgraph.POINTS)
        else:
            host.m(pgraph.POINT_SIZE, i)
            host.begin(pgraph.POINTS)
            _unprojected_vertex(host, inv, left, 240.0, 1.0)
            host.end()
        left += inc
    return host.finish()


def point_size_vs():
    """PointSizeTests::TestVertexShaderPointSize: SET_POINT_SIZE alone sizes a program's points
    without point params (the left, immediate, through passthrough.vsh; the right a vertex
    buffer's v6 through passthrough_diffuse_from_point_size_mul_const.vsh, coloured v6 / 64);
    with them, oPts does."""
    host, _ = _point_size_host(False)
    passthrough = shader('passthrough.vsh')
    pts = shader('passthrough_diffuse_from_point_size_mul_const.vsh')
    host.prepare_draw(0xFF444444)

    def draw(y, imm, ia):
        host.m(pgraph.POINT_SIZE, int(imm * 8.0))
        host.set_vertex_shader(passthrough)
        host.set_diffuse(0xFFFF0000)
        host.begin(pgraph.POINTS)
        host.set_vertex(128.0, y, 1.0, 1.0)
        host.end()
        host.set_vertex_shader(pts)
        host.uniform(120 - 96, 1.0 / 64.0, 1.0 / 64.0, 1.0 / 64.0, 1.0)
        host.draw_arrays([{'pos': (400.0, y, 1.0, 1.0), 'point_size': (ia,)}],
                         ('pos', 'point_size'), prim=pgraph.POINTS)

    host.m(pgraph.POINT_SMOOTH_ENABLE, 0)
    host.m(pgraph.POINT_PARAMS_ENABLE, 0)
    y = 150.0
    draw(y, 30.0, 2.0)
    y += 60.0
    draw(y, 10.0, 50.0)
    y += 60.0 + 16.0
    host.m(pgraph.POINT_PARAMS_ENABLE, 1)
    host.mf(POINT_PARAMS, 1.0, 0.0, 0.0, 64.0, 64.0, 64.0, 0.0, 1.0)
    draw(y, 30.0, 2.0)
    y += 60.0
    host.mf(POINT_PARAMS, 0.25)
    draw(y, 10.0, 25.0)
    return host.finish()


def point_size_inside_begin_end():
    """PointSizeTests::TestPointSizeInsideBeginEnd: SET_POINT_SIZE between BEGIN and END."""
    host, inv = _point_size_host(False)
    host.prepare_draw(0xFF444444)
    host.m(pgraph.POINT_SMOOTH_ENABLE, 0)
    host.m(pgraph.POINT_PARAMS_ENABLE, 0)

    def size(px):
        host.m(pgraph.POINT_SIZE, min(int(px * 8.0), 0x1FF))

    def pt(x, row):
        _unprojected_vertex(host, inv, x, 33.0 + 25.0 * row, 1.0)

    host.set_diffuse(0xFFFFFFFF)
    size(32.0)
    host.begin(pgraph.POINTS)
    pt(480.0, 3)
    host.end()
    host.set_diffuse(0xFF00FF00)
    size(4.0)
    host.begin(pgraph.POINTS)
    size(32.0)
    pt(480.0, 5)
    host.end()
    host.set_diffuse(0xFF00FFFF)
    host.begin(pgraph.POINTS)
    pt(480.0, 7)
    host.end()
    host.set_diffuse(0xFFFFFF00)
    size(8.0)
    host.begin(pgraph.POINTS)
    pt(480.0, 9)
    size(32.0)
    pt(560.0, 9)
    host.end()
    host.set_diffuse(0xFFFF00FF)
    size(16.0)
    host.begin(pgraph.POINTS)
    pt(480.0, 11)
    host.end()
    size(1.0)
    return host.finish()


for _sm in (True, False):
    for _inc in (1, 4, 8, 16):
        for _vs in (False, True):
            _n = 'PointSmooth%s_%02d_%s' % ('On' if _sm else 'Off', _inc, 'VS' if _vs else 'FF')
            SCENES['pointsize_' + _n] = ('Point_size/%s.png' % _n,
                                         (lambda sm, inc, vs: lambda: point_size_grid(sm, inc, vs))(_sm, _inc, _vs),
                                         {})
for _vs in (False, True):
    _n = 'LargestPointSize_%s' % ('VS' if _vs else 'FF')
    SCENES['pointsize_' + _n] = ('Point_size/%s.png' % _n, (lambda vs: lambda: point_size_largest(vs))(_vs), {})
    _n = 'SmallestPointSize_%s' % ('VS' if _vs else 'FF')
    SCENES['pointsize_' + _n] = ('Point_size/%s.png' % _n, (lambda vs: lambda: point_size_smallest(vs))(_vs), {})
SCENES['pointsize_VSPointSize'] = ('Point_size/VSPointSize.png', point_size_vs, {})
SCENES['pointsize_InsideBeginEnd'] = ('Point_size/InsideBeginEnd.png', point_size_inside_begin_end, {})


# ---- Lighting_Two_Sided (lighting_two_sided_tests.cpp) -------------------------------------------
# SET_LIGHT_TWO_SIDE_ENABLE: a polygon facing away takes oB0/oB1, which the fixed-function unit lights
# with the back light colours, back material and the normal negated.
LIGHT0_AMBIENT, LIGHT0_DIFFUSE, LIGHT0_SPECULAR = 0x1000, 0x100C, 0x1018
LIGHT0_LOCAL_RANGE, LIGHT0_INF_HALF, LIGHT0_INF_DIR = 0x1024, 0x1028, 0x1034
BACK_LIGHT0_AMBIENT, BACK_LIGHT0_DIFFUSE, BACK_LIGHT0_SPECULAR = 0x0C00, 0x0C0C, 0x0C18
SCENE_AMBIENT_COLOR_BACK, MATERIAL_EMISSION_BACK = 0x17A0, 0x17B0


def _two_sided_host():
    """LightingTwoSidedTests::Initialize."""
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    host.m(pgraph.LIGHT_CONTROL, 0x1)
    host.m(pgraph.CULL_FACE_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 1)
    host.combiner_control(1)
    host.m(pgraph.COMBINER_COLOR_OCW, pgraph.DST_R0 << 8)     # SetOutputColorCombiner(0, -, -, R0)
    host.m(pgraph.COMBINER_ALPHA_OCW, pgraph.DST_R0 << 8)
    host.final_combiner0_just(pgraph.SRC_R0)
    host.final_combiner1(g=(pgraph.SRC_R0, True, False), specular_clamp=True)
    return host


def _diffuse_only(host):
    """SetDiffuseOnlyPixelShader."""
    host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, False, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))
    host.input_alpha_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))


def _two_sided_vertex_colours(host):
    """SetVertexColorAttributes."""
    for attr, v in ((pgraph.A_DIFFUSE, (1.0, 1.0, 1.0, 1.0)), (pgraph.A_SPECULAR, (0.0, 1.0, 0.0, 1.0)),
                    (pgraph.A_BACK_DIFFUSE, (0.7, 0.0, 1.0, 1.0)), (pgraph.A_BACK_SPECULAR, (0.5, 0.0, 0.5, 1.0))):
        host.mf(pgraph.VERTEX_DATA4F_M + 16 * attr, *v)


def _rgba(r, g, b, a):
    """pbkitplusplus TO_RGBA: r in the low byte, each channel truncated."""
    return int(a * 255.0) << 24 | int(b * 255.0) << 16 | int(g * 255.0) << 8 | int(r * 255.0)


def _screen_vertex(host, inv, x, y):
    """NV2AState::SetScreenVertex(x, y): XboxMath::UnprojectPoint of (x, y, 0, 1), over w."""
    v = (x, y, 0.0, 1.0)
    p = [sum(v[i] * inv[i][j] for i in range(4)) for j in range(4)]
    host.set_vertex(p[0] / p[3], p[1] / p[3], p[2] / p[3], 1.0)


def lighting_two_sided():
    """LightingTwoSidedTests::Test (TwoSidedLighting)."""
    host = _two_sided_host()
    host.set_vertex_shader(None)
    _diffuse_only(host)
    host.m(pgraph.COLOR_MATERIAL, 0)
    host.mf(pgraph.SCENE_AMBIENT_COLOR, 0.031373, 0.031373, 0.031373)
    host.m(pgraph.MATERIAL_EMISSION, 0, 0, 0)
    host.mf(pgraph.MATERIAL_ALPHA, 1.0)
    host.m(SCENE_AMBIENT_COLOR_BACK, 0, 0, 0)
    host.m(MATERIAL_EMISSION_BACK, 0, 0, 0)
    host.mf(pgraph.BACK_MATERIAL_ALPHA, 0.5)
    host.m(pgraph.SPECULAR_ENABLE, 0)
    host.m(LIGHT0_AMBIENT, 0, 0, 0)                               # SetLight
    host.mf(LIGHT0_DIFFUSE, 1.0, 0.0, 0.25)
    host.mf(LIGHT0_SPECULAR, 0.0, 1.0, 0.0)
    host.mf(BACK_LIGHT0_AMBIENT, 0.0, 0.0, 0.25)
    host.mf(BACK_LIGHT0_DIFFUSE, 0.0, 0.75, 0.35)
    host.mf(BACK_LIGHT0_SPECULAR, 0.66, 0.0, 0.66)
    host.mf(LIGHT0_LOCAL_RANGE, 1e30)
    host.m(LIGHT0_INF_HALF, 0, 0, 0)
    host.mf(LIGHT0_INF_DIR, 0.0, 0.0, 1.0)
    host.m(pgraph.LIGHT_ENABLE_MASK, 1)                           # LIGHT0_INFINITE
    _two_sided_vertex_colours(host)
    host.m(pgraph.LIGHTING_ENABLE, 1)
    host.prepare_draw(0xFF424243)
    z = -1.0
    for two_sided, y0, y1 in ((True, 0.1, 1.5), (False, -1.5, -0.1)):
        host.m(pgraph.LIGHT_TWO_SIDE_ENABLE, 1 if two_sided else 0)
        for normal, pts in (((0.0, 0.0, 1.0), ((-1.5, y0), (-1.25, y1), (-0.35, y1), (-0.25, y0))),
                            ((0.0, 0.0, -1.0), ((0.25, y0), (1.25, y0), (1.35, y1), (0.1, y1)))):
            host.begin(pgraph.QUADS)
            host.set_normal(*normal)
            for x, y in pts:
                host.set_vertex(x, y, z)
            host.end()
    return host.finish()


def lighting_two_sided_vsh():
    """LightingTwoSidedTests::TestVertexShader (TwoSidedVertexShader): passthrough.vsh, lighting
    off, a clockwise (front) and a counter-clockwise (back) quad with red diffuse and blue back
    diffuse, under SET_LIGHT_TWO_SIDE_ENABLE on (top) and off (bottom)."""
    host = _two_sided_host()
    host.set_vertex_shader(shader('passthrough.vsh'))
    _diffuse_only(host)
    _two_sided_vertex_colours(host)
    host.m(pgraph.LIGHTING_ENABLE, 0)
    host.prepare_draw(0xFF424243)
    for two_sided in (True, False):
        host.m(pgraph.LIGHT_TWO_SIDE_ENABLE, 1 if two_sided else 0)
        top = 100.0 if two_sided else 260.0
        bottom = top + 120.0

        def v(x, y):
            return {'pos': (x, y, 0.0, 1.0), 'diffuse': (1.0, 0.2, 0.2, 1.0),
                    'back_diffuse': (0.2, 0.2, 1.0, 1.0)}
        l, r = 150.0, 310.0
        verts = [v(l, bottom), v(l, top), v(r, top), v(r, bottom)]
        l, r = 330.0, 490.0
        verts += [v(l, bottom), v(r, bottom), v(r, top), v(l, top)]
        host.draw_arrays(verts, ('pos', 'diffuse', 'back_diffuse'), prim=pgraph.QUADS)
    return host.finish()


def _back_material_lighting(host):
    """SetBackMaterialSourceLighting."""
    host.m(pgraph.LIGHTING_ENABLE, 1)
    host.m(pgraph.SPECULAR_ENABLE, 1)
    host.m(pgraph.LIGHT_CONTROL, 0x1)                             # SEPARATE_SPECULAR
    host.m(pgraph.LIGHT_TWO_SIDE_ENABLE, 1)
    host.m(pgraph.SCENE_AMBIENT_COLOR, 0, 0, 0)
    host.m(pgraph.MATERIAL_EMISSION, 0, 0, 0)
    host.mf(pgraph.MATERIAL_ALPHA, 1.0)
    host.mf(pgraph.BACK_MATERIAL_ALPHA, 1.0)
    host.m(LIGHT0_AMBIENT, 0, 0, 0)
    host.m(LIGHT0_DIFFUSE, 0, 0, 0)
    host.m(LIGHT0_SPECULAR, 0, 0, 0)
    for base in (pgraph.SPECULAR_PARAMS, pgraph.SPECULAR_PARAMS_BACK):
        host.mf(base, -0.170208, -0.855843, 1.68563)
        host.mf(base + 0x0C, -0.0, -0.494592, 1.49459)
    host.mf(LIGHT0_LOCAL_RANGE, 1e30)
    host.mf(LIGHT0_INF_HALF, 0.0, 0.0, 1.0)
    host.mf(LIGHT0_INF_DIR, 0.0, 0.0, 1.0)
    host.m(pgraph.LIGHT_ENABLE_MASK, 1)


def _back_quad(host, inv, left, top, right, bottom, alphas):
    host.begin(pgraph.QUADS)
    host.set_normal(0.0, 0.0, -1.0)
    host.set_diffuse_f(0.0, 0.75, 0.0, alphas[0])
    host.set_specular_f(0.75, 0.0, 0.0, alphas[1])
    host.m(pgraph.VERTEX_DATA4UB + 4 * pgraph.A_BACK_DIFFUSE, _rgba(0.0, 0.0, 0.75, alphas[2]))
    host.m(pgraph.VERTEX_DATA4UB + 4 * pgraph.A_BACK_SPECULAR, _rgba(0.75, 0.0, 0.75, alphas[3]))
    for x, y in ((left, bottom), (right, bottom), (right, top), (left, top)):
        _screen_vertex(host, inv, x, y)
    host.end()


def back_material_source():
    """LightingTwoSidedTests::TestBackMaterialSource: back-facing quads, one back lighting term a
    row, the back SET_COLOR_MATERIAL field material / vertex diffuse / vertex specular a column."""
    host = _two_sided_host()
    host.set_vertex_shader(None)
    inv = pgraph.mat_invert(host.composite)
    spec = (pgraph.SRC_SPECULAR, False, pgraph.MAP_UNSIGNED_IDENTITY)
    one = (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT)
    host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, False, pgraph.MAP_UNSIGNED_IDENTITY), one,
                              spec, one)
    host.input_alpha_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY), one)
    _back_material_lighting(host)
    host.prepare_draw(0xFF101010)
    rows = ((8, 0.25, 0.5, 0.0, 0.0, 0.0), (10, 0.0, 0.0, 0.5, 0.0, 0.0),
            (12, 0.0, 0.0, 0.0, 0.5, 0.0), (14, 0.0, 0.0, 0.0, 0.0, 0.5))
    for row, (shift, scene, emi, amb, dif, spc) in enumerate(rows):
        host.mf(SCENE_AMBIENT_COLOR_BACK, scene, scene, scene)
        host.mf(MATERIAL_EMISSION_BACK, emi, emi, emi)
        host.mf(BACK_LIGHT0_AMBIENT, amb, amb, amb)
        host.mf(BACK_LIGHT0_DIFFUSE, dif, dif, dif)
        host.mf(BACK_LIGHT0_SPECULAR, spc, spc, spc)
        top = (70.0, 170.0, 270.0, 370.0)[row]
        for col, left in enumerate((130.0, 300.0, 470.0)):
            host.m(pgraph.COLOR_MATERIAL, col << shift)
            _back_quad(host, inv, left, top, left + 150.0, top + 80.0, (1.0, 1.0, 1.0, 1.0))
    host.m(pgraph.COLOR_MATERIAL, 0)
    host.m(pgraph.LIGHT_TWO_SIDE_ENABLE, 0)
    return host.finish()


def back_material_source_alpha():
    """LightingTwoSidedTests::TestBackMaterialSourceAlpha: the back diffuse alpha from the back
    material, the vertex diffuse or the vertex specular, as grey."""
    host = _two_sided_host()
    host.set_vertex_shader(None)
    inv = pgraph.mat_invert(host.composite)
    host.input_color_combiner(0, (pgraph.SRC_DIFFUSE, True, pgraph.MAP_UNSIGNED_IDENTITY),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))
    host.input_alpha_combiner(0, (pgraph.SRC_ZERO, True, pgraph.MAP_UNSIGNED_INVERT),
                              (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT))
    _back_material_lighting(host)
    host.m(SCENE_AMBIENT_COLOR_BACK, 0, 0, 0)
    host.m(MATERIAL_EMISSION_BACK, 0, 0, 0)
    host.m(BACK_LIGHT0_AMBIENT, 0, 0, 0)
    host.m(BACK_LIGHT0_DIFFUSE, 0, 0, 0)
    host.m(BACK_LIGHT0_SPECULAR, 0, 0, 0)
    host.mf(pgraph.BACK_MATERIAL_ALPHA, 0.1)
    host.prepare_draw(0xFF101010)
    for col, left in enumerate((130.0, 300.0, 470.0)):
        host.m(pgraph.COLOR_MATERIAL, col << 12)
        _back_quad(host, inv, left, 170.0, left + 150.0, 330.0, (0.3, 0.5, 0.7, 0.9))
    host.m(pgraph.COLOR_MATERIAL, 0)
    host.m(pgraph.LIGHT_TWO_SIDE_ENABLE, 0)
    return host.finish()


SCENES['twosided_TwoSidedLighting'] = ('Lighting_Two_Sided/TwoSidedLighting.png', lighting_two_sided, {})
SCENES['twosided_TwoSidedVertexShader'] = ('Lighting_Two_Sided/TwoSidedVertexShader.png',
                                           lighting_two_sided_vsh, {})
SCENES['twosided_BackMaterialSource'] = ('Lighting_Two_Sided/BackMaterialSource.png',
                                         back_material_source, {})
SCENES['twosided_BackMaterialSourceAlpha'] = ('Lighting_Two_Sided/BackMaterialSourceAlpha.png',
                                              back_material_source_alpha, {})


# ---- ZMinMaxControl, programmable (z_min_max_control_tests.cpp: Test) --------------------------
# Six blocks of 16x16 quads through passthrough.vsh with Z (and W) stepping through and past the
# clip range 10..100, under each SET_ZMIN_MAX_CONTROL 0x1D78 mode (near/far cull, clamp or cull,
# ignore W), Z or W buffered (xemu #709). Flat quads: the edges must match.
def zminmax(mode, w_buffered):
    """ZMinMaxControlTests::Test."""
    f = pgraph._f32
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.prepare_draw(0xFF222228)
    near, far = 10.0, 100.0
    host.mf(pgraph.CLIP_MIN, near)
    host.mf(pgraph.CLIP_MAX, far)
    host.m(pgraph.ZMIN_MAX_CONTROL, mode)
    host.control0(stencil_write=False, w_buffered=w_buffered)
    host.mf(pgraph.VIEWPORT_SCALE, 320.0, -240.0, host.max_depth(), 1.0 if w_buffered else 0.0)
    small, spacing = 16, 4
    step = small + spacing
    left, top = float(int(W / 5.0)), float(int(H / 10.0))
    right, bottom = W - left, H - top
    region_w = f((right - left) * f(0.33))
    region_h = (bottom - top) * 0.5
    per_row = int(f(region_w - small)) // step
    per_col = int(region_h - small) // step
    col_size = float(small) + float(per_col) * step
    num = per_row * per_col

    def block(x_off, y_off, zw):
        z_max, w_max = far * 1.5, far * 1.5
        z_inc = f(z_max / f(num + 1.0))
        w_inc = f(w_max / f(num + 1.0))
        z_left, w_left = 0.0, 0.0
        roz, row = f(z_inc * 0.75), f(w_inc * 0.75)
        y = y_off
        for _ in range(per_col):
            x = x_off
            for _ in range(per_row):
                z_right, w_right = f(z_left + roz), f(w_left + row)
                lz, rz = f(0.25 + f(f(z_left / z_max) * 0.75)), f(0.25 + f(f(z_right / z_max) * 0.75))
                lw, rw = f(0.25 + f(f(w_left / w_max) * 0.75)), f(0.25 + f(f(w_right / w_max) * 0.75))
                if zw == 'z_inc_w_one':
                    lc, rc = (lz, lz, lz), (rz, rz, rz)
                    w_left = w_right = 1.0
                elif zw == 'z_inc_w_inc':
                    lc, rc = (lz, 0.25, lw), (rz, 0.25, rw)
                elif zw == 'z_nf_w_inc':
                    lc, rc = (0.33, 0.25, lw), (0.33, 0.25, rw)
                    z_left, z_right = f(near * 0.8), f(far * 1.2)
                elif zw == 'z_nf_w_nf':
                    lc, rc = (0.33, 0.75, 0.25), (0.33, 0.75, 0.8)
                    z_left, z_right = f(near * 0.8), f(far * 1.2)
                    w_left, w_right = f(near * 0.8), f(far * 1.2)
                elif zw == 'z_inc_w_ten':
                    lc, rc = (lz, lz, 0.25), (rz, rz, 0.8)
                    w_left = w_right = 10.0
                else:                                           # z_inc_w_frac
                    lc, rc = (0.75, lz, lz), (rz, rz, 0.8)
                    w_left, w_right = 0.01, 0.0001
                for (vx, vy, vz, vw), c in (((x, y, z_left, w_left), lc), ((x + small, y, z_right, w_right), rc),
                                            ((x + small, y + small, z_right, w_right), rc),
                                            ((x, y + small, z_left, w_left), lc)):
                    host.mf(pgraph.DIFFUSE_COLOR3F, *c)
                    host.set_vertex(vx, vy, vz, vw)
                z_left = f(z_left + z_inc)
                w_left = f(w_left + w_inc)
                x += step
            y += step

    host.begin(pgraph.QUADS)
    x_off = 90.0
    y_off = top + spacing + (region_h - col_size) * 0.5
    block(x_off, y_off, 'z_inc_w_one')
    block(x_off, y_off + region_h, 'z_nf_w_inc')
    x_off = f(x_off + region_w + 90.0)
    block(x_off, y_off, 'z_inc_w_frac')
    block(x_off, y_off + region_h, 'z_nf_w_nf')
    x_off = f(x_off + region_w + 90.0)
    block(x_off, y_off, 'z_inc_w_inc')
    block(x_off, y_off + region_h, 'z_inc_w_ten')
    host.end()
    return host.finish()


for _wb in (False, True):
    for _nf in (0, 1):
        for _cl in (0, 0x10):
            for _iw in (0, 0x100):
                _name = 'Ctrl' + ('_WBuf' if _wb else '') + ('_NEARFAR' if _nf else '') + \
                    ('_ZCLAMP' if _cl else '_ZCULL') + ('_IgnW' if _iw else '')
                SCENES['zminmax_' + _name] = ('ZMinMaxControl/%s.png' % _name,
                                              (lambda md, wb: lambda: zminmax(md, wb))(_nf | _cl | _iw, _wb), EXACT)


# ---- Shade model, programmable (shade_model_tests.cpp: TestShadeModel) -------------------------
# Flat versus smooth shading and the provoking vertex (SET_FLAT_SHADE_OP 0x9FC, xemu #704) for
# each primitive, through the projection shader with per-vertex diffuse colours.
SM_NORMALS = ((0.5773502691896258, -0.5773502691896258, 0.5773502691896258), (0.0, 0.0, 1.0),
              (0.4082482904638631, 0.4082482904638631, 0.8164965809277261), (-0.66667, 0.66667, 0.3333333),
              (0.3015, 0.3015, 0.9045), (0.4851, 0.4851, 0.7276), (0.6247, 0.6247, 0.4685),
              (0.2673, 0.5345, 0.8018), (0.6767, 0.6767, 0.29), (0.7317, 0.3049, 0.6097),
              (0.6172, 0.7715, 0.1543), (0.6527, 0.272, 0.7071), (0.7861, 0.3276, 0.5241),
              (0.6509, 0.6509, 0.3906))
SM_DIFFUSE = (0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFCCCCCC, 0xFFFF33CC, 0xFFFFCC33, 0xFFCCFF33,
              0xFF33FFCC, 0xFF33CCFF, 0xFFCC33FF, 0xFF991111, 0xFF119911, 0xFF111199, 0xFF666666)
_L, _R, _T, _B = -2.75, 2.75, 1.75, -1.75
SM_PRIMS = {
    'Tri': (pgraph.TRIANGLES, ((_L, _T, 0, 0), (0, _T, 1, 0), (_L, 0, 0, 1), (_R, _T, 1, 0), (0.10, _B, 0.1, 1),
                               (0.25, 0, 0.25, 0.5), (-0.4, _B, 0.5, 1), (-1.4, -1.4, 0.2, 0.5), (0, 0, 1, 0))),
    'TriStrip': (pgraph.TRIANGLE_STRIP, ((_L, 0, 0, 0), (-2.25, _T, 0, 1), (-2.0, _B, 0, 0), (-1.3, 1.6, 1.15, 0.25),
                                         (0, -1.5, 1.3, 0.75), (0.4, 1.0, 1.7, 0.33), (1.4, -0.6, 0.7, 0.7),
                                         (_R, _T, 0.5, 0.5))),
    'TriFan': (pgraph.TRIANGLE_FAN, ((0, -0.75, 1, 1), (-2.25, _B, 0, 0), (-2.0, _T, 0, 1), (-0.6, 0.65, 1.15, 0.25),
                                     (0, 1.5, 1.3, 0.75), (0.4, 1.0, 1.7, 0.33), (2.4, 0.6, 0.7, 0.7),
                                     (_R, _B, 0.5, 0.5))),
    'Quad': (pgraph.QUADS, ((_L, _T, 0, 0), (-0.4, _T, 1, 0), (-0.4, _B, 1, 1), (_L, _B, 0, 1), (0.15, _T, 0, 0),
                            (_R, _T, 1, 0), (_R, _B, 1, 1), (0, _B, 0, 1))),
    'QuadStrip': (pgraph.QUAD_STRIP, ((_L, _B, 0.33, 0.33), (_L, _T, 1, 1), (0, -1.35, 0.7, 0.1), (0, 1.0, 0, 0.9),
                                      (_R, _B, 0.33, 0.33), (_R, _T, 0, 0.7))),
    'Poly': (pgraph.POLYGON, ((_L, _B, 0.33, 0.33), (-1.4, 1.1, 0.7, 0.1), (-0.3, _T, 0.1, 0.7), (2.0, 0.3, 0, 0.9),
                              (_R, -1.5, 0.7, 0.7))),
}


def shade_model(prim, flat, first):
    """ShadeModelTests::Initialize + TestShadeModel(model, provoking, primitive, no texture)."""
    host = Host()
    host.suite_init()
    host.mf(pgraph.SPECULAR_PARAMS, *[struct.unpack('<f', struct.pack('<I', v))[0] for v in
                                      (0xbf34dce5, 0xc020743f, 0x40333d06, 0xbf003612, 0xbff852a5, 0x401c1bce)])
    # The Prog tests set a Z24S8 zeta, which stays for the rest of the suite; in the suite's
    # (alphabetical) order ProgLM_* and ProgTex_* run first, so the shader is made with Z24's
    # maximum. Depth test is off: the maximum only places z inside the clip range.
    host.zeta = 'z24s8'
    host.set_vertex_shader(shader('projection_vertex_shader_no_lighting.vsh'))
    pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0, z_max=host.max_depth())
    host.xdk_default_viewport_and_matrices()
    host.prepare_draw(0xFF2C302E, 0xFFFFFF, 0x80)
    host.m(pgraph.LIGHTING_ENABLE, 0)
    host.m(pgraph.SPECULAR_ENABLE, 1)
    host.m(pgraph.SHADE_MODEL, 0x1D00 if flat else 0x1D01)
    host.m(pgraph.FLAT_SHADE_OP, 1 if first else 0)
    host.m(pgraph.LIGHT_CONTROL, 0x10001)
    host.m(pgraph.FRONT_POLYGON_MODE, 0x1B02)
    host.m(pgraph.BACK_POLYGON_MODE, 0x1B02)
    code, verts = SM_PRIMS[prim]
    host.begin(code)
    for i, (x, y, u, v) in enumerate(verts):
        host.set_normal(*SM_NORMALS[i])
        host.set_diffuse(SM_DIFFUSE[i])
        host.set_texcoord0_2f(u, v)
        host.set_vertex(x, y, 0.1, 1.0)
    host.end()
    return host.finish()


for _p in SM_PRIMS:
    for _fl in (True, False):
        for _fi in (True, False):
            _name = 'Prog_%s_%s_%s' % (_p, 'Flat' if _fl else 'Smooth', 'First' if _fi else 'Last')
            SCENES['shademodel_' + _name] = ('Shade_model/%s.png' % _name,
                                             (lambda p, fl, fi: lambda: shade_model(p, fl, fi))(_p, _fl, _fi), {})


# ---- Texture_border (texture_border_tests.cpp) -----------------------------------------------
# Textures with their own border (FORMAT BORDER_SOURCE = texture): the image in memory is the
# bordered one, max(16, 2 size) per axis, a 0xCCCCCC/0x444444 checkerboard with the texture 4 texels
# in. Sampled with WRAP_BORDER, s, t in 0..1 show the texture, -4/size..1+4/size the border too.
BORDER_SIZES = ((1, 1), (2, 2), (4, 4), (8, 8), (16, 16), (32, 32), (16, 1), (8, 2), (4, 8))
BORDER_MASKS = (0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFF00FF, 0xFFFFFF00, 0xFF00FFFF)


def _bordered(n):
    return n * 2 if n >= 8 else 16


def _bordered_2d(w, h):
    """GenerateBordered2DSurface(w, h, swizzle)."""
    bw, bh = _bordered(w), _bordered(h)
    buf = [0] * (bw * bh)
    pgraph.rgba_checkerboard(buf, bw, 0, 0, bw, bh, 0xFFCCCCCC, 0xFF444444, 2)
    pgraph.colored_checkerboard(buf, bw, 4, 4, w, h, (0xFF0000FF, 0x660000FF, 0xFF00FF00, 0x6600FF00,
                                                      0xFFFF4444, 0x66FF4444, 0xFFFFFFFF, 0x66FFFFFF), 2)
    return pgraph.swizzle(buf, bw, bh)


def _bordered_layer(bw, bh, w, h, i):
    layer = [0] * (bw * bh)
    pgraph.rgba_checkerboard(layer, bw, 0, 0, bw, bh, 0xFFCCCCCC, 0xFF444444, 2)
    if i is not None:
        mask = BORDER_MASKS[i % len(BORDER_MASKS)]
        pgraph.rgba_checkerboard(layer, bw, 4, 4, w, h, 0xFFFFFFFF & mask, 0xFF777777 & mask, 1)
    return layer


def _bordered_3d(w, h, d):
    """GenerateBordered3DSurface: 4 border slices, d texture slices, 4 border slices; the slices
    past those (the swizzled depth is max(16, 2 d)) are left as the allocation was (zero here)."""
    bw, bh, bd = _bordered(w), _bordered(h), _bordered(d)
    buf = []
    for z in range(bd):
        if z < 8 + d:
            buf += _bordered_layer(bw, bh, w, h, z - 4 if 4 <= z < 4 + d else None)
        else:
            buf += [0] * (bw * bh)
    return pgraph.swizzle(buf, bw, bh, bd)


def _bordered_cube(w, h):
    """GenerateBorderedCubemapSurface: six faces one after the other, each swizzled alone."""
    bw, bh = _bordered(w), _bordered(h)
    return b''.join(pgraph.swizzle(_bordered_layer(bw, bh, w, h, i), bw, bh) for i in range(6))


def _border_grid(host, items, draw):
    """The tests' layout: 64x64 quads 32 apart, six a row, the first set above the middle."""
    per_row = int((W - 32.0) // 96.0)
    end = 32.0 + 96.0 * per_row
    rows = -(-len(items) // per_row)
    for border, top in ((False, H * 0.5 - (96.0 * rows - 32.0)), (True, H * 0.5 + 32.0)):
        left = 32.0
        for item in items:
            draw(item, left, top, border)
            left += 96.0
            if left >= end:
                left = 32.0
                top += 96.0


def _border_quad(host, stage, left, top, s0, t0, s1, t1, p=0.0):
    host.begin(pgraph.QUADS)
    for x, y, s, t in ((left, top, s0, t0), (left + 64.0, top, s1, t0),
                       (left + 64.0, top + 64.0, s1, t1), (left, top + 64.0, s0, t1)):
        host.set_texcoord(stage, s, t, p, 1.0)
        host.set_vertex(x, y, 1.0, 1.0)
    host.end()


def texborder_2d_sz():
    """TextureBorderTests::Test2DBorderedSwizzled: each size drawn 0..1, then with its border."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.prepare_draw(0xFE181818)
    host.shader_stage_program(pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_2D_PROJECTIVE)
    host.final_combiner0_just(pgraph.SRC_TEX2)
    host.final_combiner1_just(pgraph.SRC_TEX2, True)
    texs = {wh: host.add_blob(_bordered_2d(*wh)) for wh in BORDER_SIZES}

    def draw(wh, left, top, border):
        for n in (0, 1, 3):
            host.texture_stage_off(n)
        host.texture_stage(2, texs[wh], size=(wh[0], wh[1], 1), border_from_color=False,
                           wrap=(pgraph.WRAP_BORDER, pgraph.WRAP_BORDER, pgraph.WRAP_CLAMP_TO_EDGE),
                           filt=pgraph.tex_filter(6, 1), border_color=0xFFFF00FF)
        bs, bt = (4.0 / wh[0], 4.0 / wh[1]) if border else (0.0, 0.0)
        _border_quad(host, 2, left, top, -bs, -bt, 1.0 + bs, 1.0 + bt)
    _border_grid(host, BORDER_SIZES, draw)
    return host.finish()


def texborder_3d_sz(w, h):
    """TextureBorderTests::Test3DBorderedSwizzled(w, h): 4 slices, p at ten depths."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.prepare_draw(0xFE181818)
    host.shader_stage_program(pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_3D_PROJECTIVE)
    tex = host.add_blob(_bordered_3d(w, h, 4))
    for n in (0, 1, 3):
        host.texture_stage_off(n)
    host.texture_stage(2, tex, size=(w, h, 4), dims=3, border_from_color=False,
                       wrap=(pgraph.WRAP_BORDER,) * 3, filt=pgraph.tex_filter(1, 1),
                       border_color=0xFF7777FF, image=(512, 512))
    host.final_combiner0_just(pgraph.SRC_TEX2)
    host.final_combiner1_just(pgraph.SRC_TEX2, True)
    depths = [v / 4.0 for v in (0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 2.75)]

    def draw(p, left, top, border):
        bs, bt = (4.0 / w, 4.0 / h) if border else (0.0, 0.0)
        _border_quad(host, 2, left, top, -bs, -bt, 1.0 + bs, 1.0 + bt, p)
    _border_grid(host, depths, draw)
    return host.finish()


CUBE_POINTS = ((-1.0, -1.0, -1.0), (-1.0, -1.0, 1.0), (1.0, -1.0, 1.0), (1.0, -1.0, -1.0),
               (-1.0, 1.0, -1.0), (-1.0, 1.0, 1.0), (1.0, 1.0, 1.0), (1.0, 1.0, -1.0))
CUBE_FACES = ((3, 7, 6, 2), (1, 5, 4, 0), (4, 5, 6, 7), (1, 0, 3, 2), (2, 6, 5, 1), (0, 4, 7, 3))


def _model_matrix(rot, trans):
    """XboxMath MatrixRotate (Z, then Y, then X, row vectors) then MatrixTranslate."""
    import math
    f = pgraph._f32
    m = pgraph.identity()
    sz, cz = f(math.sin(f(rot[2]))), f(math.cos(f(rot[2])))
    rz = pgraph.identity()
    rz[0][0], rz[0][1], rz[1][0], rz[1][1] = cz, sz, -sz, cz
    sy, cy = f(math.sin(f(rot[1]))), f(math.cos(f(rot[1])))
    ry = pgraph.identity()
    ry[0][0], ry[0][2], ry[2][0], ry[2][2] = cy, -sy, sy, cy
    sx, cx = f(math.sin(f(rot[0]))), f(math.cos(f(rot[0])))
    rx = pgraph.identity()
    rx[1][1], rx[1][2], rx[2][1], rx[2][2] = cx, sx, -sx, cx
    for r in (rz, ry, rx):
        m = pgraph.mat_mul(m, r)
    t = pgraph.identity()
    t[3][0], t[3][1], t[3][2] = trans
    return pgraph.mat_mul(m, t)


def texborder_cube_sz(w):
    """TextureBorderTests::TestCubemapBorderedSwizzled(w, w): four cubes, the lower two with s, t
    pushed out by the border's 4 texels."""
    import math
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('projection_vertex_shader_no_lighting.vsh'))
    pgraph.perspective_shader_constants(host, math.pi * 0.25, 1.0, 200.0, z_max=host.max_depth())
    tex = host.add_blob(_bordered_cube(w, w))
    host.shader_stage_program(pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_CUBE_MAP)
    for n in (0, 1, 2):
        host.texture_stage_off(n)
    host.texture_stage(3, tex, size=(w, w, 1), cube=True, border_from_color=False,
                       wrap=(pgraph.WRAP_BORDER,) * 3, filt=pgraph.tex_filter(6, 1),
                       border_color=0xFF7777FF)
    host.final_combiner0_just(pgraph.SRC_TEX3)
    host.final_combiner1_just(pgraph.SRC_TEX3, True)
    host.prepare_draw(0xFE121212)
    bmin, bmax = -4.0 / w, 1.0 + 4.0 / w
    for x, y, rx, border in ((-1.5, 1.5, 0.25, False), (1.5, 1.5, 1.25, False),
                             (-1.5, -1.5, 0.25, True), (1.5, -1.5, 1.25, True)):
        mtx = _model_matrix((math.pi * rx, math.pi * 0.25, 0.0), (x, y, 2.0))
        for r in range(4):
            host.uniform(r, *[mtx[c][r] for c in range(4)])
        host.upload_constants()
        host.begin(pgraph.QUADS)
        for face in CUBE_FACES:
            for i in face:
                vx, vy, vz = CUBE_POINTS[i]
                s, t = vx, vy
                if border:
                    s = bmin if s <= 0.0 else bmax
                    t = bmin if t <= 0.0 else bmax
                host.set_texcoord(3, s, t, vz, 1.0)
                host.set_vertex(vx, vy, vz, 1.0)
        host.end()
    return host.finish()


SCENES['texborder_2D_BorderTex_SZ'] = ('Texture_border/2D_BorderTex_SZ.png', texborder_2d_sz, {})
for _w, _h in BORDER_SIZES:
    SCENES['texborder_3D_BorderTex_SZ_%dx%d' % (_w, _h)] = (
        'Texture_border/3D_BorderTex_SZ_%dx%d.png' % (_w, _h),
        (lambda w, h: lambda: texborder_3d_sz(w, h))(_w, _h), {})
    if _w == _h:
        SCENES['texborder_Cube_BorderTex_SZ_%dx%d' % (_w, _h)] = (
            'Texture_border/Cube_BorderTex_SZ_%dx%d.png' % (_w, _h),
            (lambda w: lambda: texborder_cube_sz(w))(_w), {})


# ---- Texture_cubemap CubemapZeroVectorFilters (texture_cubemap_tests.cpp) ---------------------
# A 64x64, 4-level SZ_A8B8G8R8 cube map sampled with the direction (0, 0, 0) in stage 3 under each
# min filter (columns) and both mag filters (rows): the zero direction reads face +X at s = t = 0,
# so level 0 or 3's texel (0, 0) for the box filters and, for the tent ones, a quarter each of
# (0, 0), the row's last texel, the column's last texel and the level's last texel.
def _marker_cubemap():
    """GenerateMipmappedMarkerCubemap."""
    base = (0xFF0000A0, 0xFF00A000, 0xFFA00000, 0xFFA0A0A0)
    marker = (0xFFFF00FF, 0xFF00FFFF, 0xFFFFFF00, 0xFFFFFFFF)
    others = (0xFF603030, 0xFFFF80C0, 0xFF306030, 0xFF80C0FF, 0xFF303060)

    def abgr(c):
        return (c & 0xFF00FF00) | ((c & 0x00FF0000) >> 16) | ((c & 0xFF) << 16)
    out = b''
    for face in range(6):
        data = b''
        for level in range(4):
            w = h = 64 >> level
            texels = []
            for y in range(h):
                for x in range(w):
                    if face:
                        c = others[face - 1]
                    elif x == w - 1 and y == h - 1:
                        c = 0xFF008080
                    elif x == w - 1:
                        c = 0xFF000000
                    elif y == h - 1:
                        c = 0xFF808000
                    elif (x, y) == (0, 0):
                        c = marker[level]
                    elif (x, y) == (1, 0):
                        c = 0xFFFF8000
                    elif (x, y) == (0, 1):
                        c = 0xFF8000FF
                    elif (x, y) == (1, 1):
                        c = 0xFF00FF80
                    else:
                        c = base[level]
                    texels.append(abgr(c))
            data += pgraph.swizzle(texels, w, h)
        out += data + b'\0' * (-len(data) % 128)
    return out


def cubemap_zero_vector_filters():
    """TextureCubemapTests::Initialize + TestCubemapZeroVectorFilters."""
    import math
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('projection_vertex_shader_no_lighting.vsh'))
    pgraph.perspective_shader_constants(host, math.pi * 0.25, 1.0, 200.0, z_max=host.max_depth())
    host.xdk_default_viewport_and_matrices()
    host.shader_stage_program(pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_NONE, pgraph.STAGE_CUBE_MAP)
    tex = host.add_blob(_marker_cubemap())
    host.final_combiner0_just(pgraph.SRC_TEX3)
    host.final_combiner1_just(pgraph.SRC_TEX3, True)
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.prepare_draw(0xFE303030)
    row = 3
    for mag in (1, 2):
        col = 6
        for mn in (1, 2, 3, 4, 5, 6):
            for n in (0, 1, 2):
                host.texture_stage_off(n)
            host.texture_stage(3, tex, fmt=0x3A, size=(64, 64, 1), cube=True, levels=4,
                               wrap=(pgraph.WRAP_REPEAT, pgraph.WRAP_REPEAT, pgraph.WRAP_CLAMP_TO_EDGE),
                               filt=pgraph.tex_filter(mn, mag), border_color=0xFFFF0000, lod=(0, 0xFFF))
            left, top = float(20 + 10 * col), float(25 + 25 * row)
            host.begin(pgraph.QUADS)
            for x, y in ((left, top), (left + 44.0, top), (left + 44.0, top + 44.0), (left, top + 44.0)):
                host.set_texcoord(3, 0.0, 0.0, 0.0, 1.0)
                host.set_vertex(x, y, 0.0, 1.0)
            host.end()
            col += 5
        row += 2
    return host.finish()


SCENES['texcube_CubemapZeroVectorFilters'] = ('Texture_cubemap/CubemapZeroVectorFilters.png',
                                              cubemap_zero_vector_filters, {})


# ---- Texture perspective enable (texture_perspective_enable_tests.cpp) -------------------------
# SET_CONTROL0 bit 20 (TEXTURE_PERSPECTIVE_ENABLE): clear in the left column, set in the right.
# Two bitris through passthrough.vsh at w (UL, UR, LR, LL) = (inf, 1, 0.980578, 0) and
# (inf, 1, 2.980578, -0.5). The _Off scenes compare only the left half (perspective off, every
# attribute screen-linear); the right column's corners at w 0 and inf are the whole scene's.
TEXPERSP_W = ((float('inf'), 1.0, 0.980578, 0.0), (float('inf'), 1.0, 2.980578, -0.5))


def tex_perspective(textured):
    """TexturePerspectiveEnableTests::Test(name, textured)."""
    host = _passthrough_init(blend=False)
    host.prepare_draw(0xFE323232)
    qw, qh = W / 5.0, H / 5.0

    def bitri(left, top, w):
        wul, wur, wlr, wll = w
        right, bottom = left + qw, top + qh
        host.begin(pgraph.TRIANGLES)
        for x, y, c, uv, ww in ((left, top, (1.0, 0.0, 0.0), (0.0, 0.0), wul),
                                (right, bottom, (0.0, 0.0, 1.0), (1.0, 1.0), wlr),
                                (left, bottom, (0.0, 1.0, 0.0), (0.0, 1.0), wll),
                                (left, top, (1.0, 0.0, 0.0), (0.0, 0.0), wul),
                                (right, top, (0.5, 0.5, 0.5), (1.0, 0.0), wur),
                                (right, bottom, (0.0, 0.0, 1.0), (1.0, 1.0), wlr)):
            host.set_diffuse_f(c[0], c[1], c[2], 1.0)
            host.set_texcoord0_2f(uv[0], uv[1])
            host.set_vertex(x, y, 1.0, ww)
        host.end()

    if textured:
        buf = [0] * (256 * 256)
        pgraph.rgba_checkerboard(buf, 256, 0, 0, 256, 256)
        tex = host.add_blob(pgraph.swizzle(buf, 256, 256))
        host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
        host.texture_stage(0, tex, fmt=0x3A, size=(256, 256, 1))
        host.final_combiner0_just(pgraph.SRC_TEX0)
        host.final_combiner1_just(pgraph.SRC_TEX0, True)
    for persp, left in ((False, qw), (True, qw * 3.0)):
        host.control0(stencil_write=False, texture_perspective=persp)
        bitri(left, qh, TEXPERSP_W[0])
        bitri(left, qh * 3.0, TEXPERSP_W[1])
    return host.finish()


for _t in (False, True):
    _n = 'Textured' if _t else 'Untextured'
    SCENES['texpersp_' + _n] = ('Texture_perspective_enable/TexPerspective_%s.png' % _n,
                                functools.partial(tex_perspective, _t), {})
    SCENES['texpersp_' + _n + '_Off'] = ('Texture_perspective_enable/TexPerspective_%s.png' % _n,
                                         functools.partial(tex_perspective, _t),
                                         {'region': (0, 0, W // 2, H)})


# ---- Cylinder wrapping (texture_wrap_mode_tests.cpp) --------------------------------------------
def _radial_gradient(w, h):
    """GenerateSwizzledRGBRadialGradient(w, h) with its defaults (mask 0xFFFFFF, alpha 0xFF,
    linear), in float32 as the C++."""
    import math
    f = pgraph._f32
    cx, cy = f((w - 1) / 2.0), f((h - 1) / 2.0)
    maxd = f(math.sqrt(f(f(cx * cx) + f(cy * cy))))
    texels = []
    for y in range(h):
        for x in range(w):
            dx, dy = f(x - cx), f(y - cy)
            nd = f(f(math.sqrt(f(f(dx * dx) + f(dy * dy)))) / maxd)
            r = int(f(f(f(x / w) * nd) * 255.0))
            g = int(f(f(f(y / h) * nd) * 255.0))
            b = int(f(f(0.75 * nd) * 255.0))
            texels.append(r | g << 8 | b << 16 | 0xFF << 24)
    return pgraph.swizzle(texels, w, h)


def cylinder_wrapping():
    """TextureWrapModeTests::TestCylinderWrapping: U REPEAT, V MIRROR, a 128-pixel screen quad over
    u, v 0.5 .. 1.5 (dBig) and 0.9 .. 1.1 (dSmall), CYLWRAP off (left) and on (right)."""
    host = Host()
    host.suite_init()
    host.xdk_default_viewport_and_matrices()
    host.set_vertex_shader(None)
    inv = pgraph.mat_invert(host.composite)
    tex = host.add_blob(_radial_gradient(256, 256))
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)

    def stage(cyl):
        host.texture_stage(0, tex, fmt=0x3A, size=(256, 256, 1),
                           wrap=(pgraph.WRAP_REPEAT, pgraph.WRAP_MIRROR, pgraph.WRAP_CLAMP_TO_EDGE),
                           cylwrap=(cyl, cyl, False, False))

    stage(False)
    host.prepare_draw()

    def quad(left, top, d, u0):
        host.begin(pgraph.QUADS)
        for x, y, u, v in ((left, top, u0, u0), (left + 128.0, top, u0 + d, u0),
                           (left + 128.0, top + 128.0, u0 + d, u0 + d), (left, top + 128.0, u0, u0 + d)):
            host.set_texcoord0_2f(u, v)
            p = pgraph.unproject((x, y, 1.0, 1.0), inv, 1.0)
            host.set_vertex(p[0], p[1], p[2], 1.0)
        host.end()

    for top, d in ((96.0, 1.0), (240.0, 0.2)):
        for cyl, left in ((False, 96.0), (True, 96.0 + 128.0 + 192.0)):
            stage(cyl)
            quad(left, top, d, 1.0 - d * 0.5)
    return host.finish()


SCENES['texwrap_CylinderWrapping'] = ('TextureWrapMode/CylinderWrapping.png', cylinder_wrapping, {})


# ---- Logic_op (logic_op_tests.cpp: LogicOpTests) ---------------------------------------------------
# Four destination columns (000000, FFFFFF, 3C0F55, 9933CC) over a 202020 background, then F0CCAA
# drawn across their bottom halves and the gaps with one SET_LOGIC_OP and only R, G, B written.
# BlendPrecedence: blending (ONE, ONE, ADD), XOR, and both -- the logic op wins. NoopDepthStencil:
# a NOOP draw writes no colour but still writes stencil (left) and depth (right). xemu stores the
# two methods and draws neither (gl/constants.h's map is under FIXME, vk logicOpEnable false).
LOGIC_OP_ENABLE, LOGIC_OP = 0x17BC, 0x17C0
STENCIL_FUNC_MASK = 0x036C
LOGIC_OPS = ('CLEAR', 'AND', 'AND_REVERSE', 'COPY', 'AND_INVERTED', 'NOOP', 'XOR', 'OR', 'NOR', 'EQUIV',
             'INVERT', 'OR_REVERSE', 'COPY_INVERTED', 'OR_INVERTED', 'NAND', 'SET')   # 0x1500 + index
LO_BACKGROUND, LO_SOURCE = 0x202020, 0xF0CCAA
LO_DESTINATIONS = (0x000000, 0xFFFFFF, 0x3C0F55, 0x9933CC)
LO_LEFT, LO_WIDTH = (60.0, 195.0, 330.0, 465.0), 110.0
LO_TOP, LO_MIDDLE, LO_BOTTOM = 120.0, 240.0, 360.0
RGB_WRITE = 0x00010101


def _logic_op(host, enable, op=0x1503):
    host.m(LOGIC_OP_ENABLE, int(enable))
    host.m(LOGIC_OP, op)


def _logic_host(zeta='z16'):
    """LogicOpTests::Initialize, PrepareDraw(0xFF202020) and SetupCommonState."""
    host = Host(zeta)
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    host.prepare_draw(0xFF000000 | LO_BACKGROUND, 0xFFFFFFFF, 0)
    _logic_op(host, False)
    host.set_blend(False)
    host.m(pgraph.COLOR_MASK, 0x01010101)
    host.m(pgraph.ALPHA_TEST_ENABLE, 0)
    host.m(pgraph.ALPHA_FUNC, 0x207)                              # ALWAYS
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
    host.m(pgraph.LIGHTING_ENABLE, 0)
    host.m(pgraph.FOG_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_MASK, 0)
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    return host, pgraph.mat_invert(host.composite)


def _logic_rect(host, inv, rgb, left, top, right, bottom):
    """FillRect: SetDiffuse(r, g, b, 1) as floats, then DrawScreenQuad at world z 1."""
    host.set_diffuse_f(((rgb >> 16) & 0xFF) / 255.0, ((rgb >> 8) & 0xFF) / 255.0, (rgb & 0xFF) / 255.0, 1.0)
    host.begin(pgraph.QUADS)
    for x, y in ((left, top), (right, top), (right, bottom), (left, bottom)):
        host.set_vertex(*pgraph.unproject((x, y, 1.0, 1.0), inv, 1.0), 1.0)
    host.end()


def logic_op(index):
    """LogicOpTests::TestOp."""
    host, inv = _logic_host()
    for left, dst in zip(LO_LEFT, LO_DESTINATIONS):
        _logic_rect(host, inv, dst, left, LO_TOP, left + LO_WIDTH, LO_BOTTOM)
    host.m(pgraph.COLOR_MASK, RGB_WRITE)
    _logic_op(host, True, 0x1500 + index)
    _logic_rect(host, inv, LO_SOURCE, LO_LEFT[0] - 20.0, LO_MIDDLE, LO_LEFT[3] + LO_WIDTH + 20.0, LO_BOTTOM)
    _logic_op(host, False)
    host.m(pgraph.COLOR_MASK, 0x01010101)
    return host.finish()


def logic_blend_precedence():
    """LogicOpTests::TestBlendPrecedence."""
    host, inv = _logic_host()
    for left in LO_LEFT[:3]:
        _logic_rect(host, inv, 0x3C0F55, left, LO_TOP, left + LO_WIDTH, LO_BOTTOM)
    host.m(pgraph.COLOR_MASK, RGB_WRITE)
    for left, blend, logic in zip(LO_LEFT, (True, False, True), (False, True, True)):
        host.set_blend(blend, 0x8006, 0x0001, 0x0001)
        _logic_op(host, logic, 0x1506)
        _logic_rect(host, inv, LO_SOURCE, left, LO_MIDDLE, left + LO_WIDTH, LO_BOTTOM)
    _logic_op(host, False)
    host.set_blend(False)
    host.m(pgraph.COLOR_MASK, 0x01010101)
    return host.finish()


def logic_noop_depth_stencil():
    """LogicOpTests::TestNoopDepthStencil (Z24S8 cleared to the maximum and stencil 0; the
    PGRAPH 0x880 write that turns off colour/zeta limit errors is not a method and is left out)."""
    host, inv = _logic_host('z24s8')
    stencil_left, depth_left, width, margin = 80.0, 360.0, 200.0, 30.0
    host.m(pgraph.STENCIL_TEST_ENABLE, 1)
    host.m(pgraph.STENCIL_MASK, 0xFF)
    host.m(STENCIL_FUNC_MASK, 0xFF)
    host.m(pgraph.STENCIL_FUNC_REF, 0)
    host.m(pgraph.STENCIL_FUNC, 0x207)                            # ALWAYS
    host.m(pgraph.STENCIL_OP_FAIL, 0x1E00)
    host.m(pgraph.STENCIL_OP_ZFAIL, 0x1E00)
    host.m(pgraph.STENCIL_OP_ZPASS, 0x1E02)                       # INCR
    _logic_op(host, True, 0x1505)
    _logic_rect(host, inv, 0xFF0000, stencil_left, LO_TOP, stencil_left + width, LO_BOTTOM)
    _logic_op(host, False)
    host.m(pgraph.STENCIL_OP_ZPASS, 0x1E00)
    host.m(pgraph.STENCIL_FUNC_REF, 1)
    host.m(pgraph.STENCIL_FUNC, 0x202)                            # EQUAL
    _logic_rect(host, inv, 0x00BF00, stencil_left - margin, LO_MIDDLE, stencil_left + width + margin, LO_BOTTOM)
    host.m(pgraph.STENCIL_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_TEST_ENABLE, 1)
    host.m(pgraph.DEPTH_FUNC, 0x207)                              # ALWAYS
    host.m(pgraph.DEPTH_MASK, 1)
    _logic_op(host, True, 0x1505)
    _logic_rect(host, inv, 0xFF0000, depth_left, LO_TOP, depth_left + width, LO_BOTTOM)
    _logic_op(host, False)
    host.m(pgraph.DEPTH_FUNC, 0x201)                              # LESS
    host.m(pgraph.DEPTH_MASK, 0)
    _logic_rect(host, inv, 0x0000BF, depth_left - margin, LO_MIDDLE, depth_left + width + margin, LO_BOTTOM)
    host.m(pgraph.DEPTH_TEST_ENABLE, 0)
    host.m(pgraph.DEPTH_MASK, 1)
    return host.finish()


for _i, _op in enumerate(LOGIC_OPS):
    SCENES['logicop_Op_' + _op] = ('Logic_op/Op_%s.png' % _op, (lambda i: lambda: logic_op(i))(_i), {})
SCENES['logicop_BlendPrecedence'] = ('Logic_op/BlendPrecedence.png', logic_blend_precedence, {})
SCENES['logicop_NoopDepthStencil'] = ('Logic_op/NoopDepthStencil.png', logic_noop_depth_stencil, {})


# ---- Fog_carryover (fog_carryover_tests.cpp: FogCarryoverTests) ----------------------------------
# A vertex program that does not write oFog fogs with the oFog earlier vertices left (DR-156; xemu
# pgraph_vsh_carryover_update). Red fog (ABGR 0xFF0000FF) over blue, SPEC_ALPHA gen, the fog params'
# bias chosen so the fog coordinate alone decides. The first program is passthrough.vsh (oFog = iFog,
# set per vertex), the second passthrough_just_position_and_color.vsh (no oFog). Text is masked.
CARRY_FOG_MODES = ('linear', 'exp', 'exp2', 'exp_abs', 'exp2_abs', 'linear_abs')
CARRY_ZERO_BIAS = {'linear': 2.0, 'linear_abs': 2.0, 'exp': 1.51, 'exp_abs': 1.51, 'exp2': 1.5, 'exp2_abs': 1.5}
CARRY_FOG_COORD = {'linear': 0.6, 'linear_abs': 0.6, 'exp': 0.1, 'exp_abs': 0.1, 'exp2': 0.2, 'exp2_abs': 0.2}


def _carry_host():
    """FogCarryoverTests::Initialize."""
    host = Host()
    host.suite_init()
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.FOG_COLOR, 0xFF0000FF)
    host.m(pgraph.FOG_GEN_MODE, FOG_GEN_MODES['spec_alpha'])
    host.mf(pgraph.FOG_PLANE, 0.0, 0.0, 2.0, 0.0)
    host.combiner_control(1)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1(g=(pgraph.SRC_DIFFUSE, True, False), specular_clamp=True)
    return host


def fog_carryover():
    """FogCarryoverTests::Test: per fog mode, a triangle with its fog coordinate (left, drawn twice)
    and one by a program that writes no oFog (right). On the hardware both are fogged alike."""
    host = _carry_host()
    host.prepare_draw(0xFF201F20)
    width, height, spacing = 96.0, 42.0, 8.0
    start_x = (float(W) - width * 2.0) / 3.0
    top = 62.0
    for mode in CARRY_FOG_MODES:
        def tri(left, top=top, mode=mode):
            right, bottom = left + width, top + height
            host.begin(pgraph.TRIANGLES)
            host.set_diffuse_f(0.0, 0.0, 1.0, 1.0)
            host.set_specular_f(0.0, 0.0, 1.0, 1.0)
            host.set_fog_coord(CARRY_FOG_COORD[mode])
            host.set_vertex(left, top, 0.0)
            host.set_vertex(right, top, 0.0)
            host.set_vertex(left + (right - left) * 0.5, bottom, 0.0)
            host.end()
        host.set_vertex_shader(shader('passthrough.vsh'))
        host.m(pgraph.FOG_MODE, FOG_MODES[mode])
        host.mf(pgraph.FOG_PARAMS, CARRY_ZERO_BIAS[mode], -1.0, 0.0)
        tri(start_x)
        tri(start_x)
        host.set_vertex_shader(shader('passthrough_just_position_and_color.vsh'))
        tri(start_x * 2.0)
        top += height + spacing
    return host.finish()


def fog_carryover_vertex_slots():
    """FogCarryoverTests::TestVertexSlots: per row a batch of 8 + k unfogged points and one fogged
    marker, all at x 100, then 16 points by the program without oFog. On the hardware points 5 and
    11 are red in every row, the rest blue: six carried values used round robin, continuing
    across draws."""
    host = _carry_host()
    draw = shader('passthrough.vsh')
    carry = shader('passthrough_just_position_and_color.vsh')
    host.set_vertex_shader(draw)
    host.prepare_draw(0xFFAAAAAA)
    host.m(pgraph.FOG_MODE, FOG_MODES['exp'])
    host.mf(pgraph.FOG_PARAMS, CARRY_ZERO_BIAS['exp'], -1.0, 0.0)
    host.m(pgraph.POINT_SIZE, 16 * 8)
    for extra in range(8):
        cy = 25.0 + 25.0 * float(1 + extra * 2) + 8.0
        host.set_vertex_shader(draw)
        host.begin(pgraph.POINTS)
        host.set_diffuse_f(0.0, 0.0, 1.0, 1.0)
        host.set_specular_f(0.0, 0.0, 1.0, 1.0)
        for _ in range(8 + extra):
            host.set_fog_coord(0.0)
            host.set_vertex(100.0, cy, 0.0)
        host.set_fog_coord(0.6)
        host.set_vertex(100.0, cy, 0.0)
        host.end()
        host.set_vertex_shader(carry)
        host.begin(pgraph.POINTS)
        host.set_diffuse_f(0.0, 0.0, 1.0, 1.0)
        for i in range(16):
            host.set_vertex(180.0 + 24.0 * i, cy, 0.0)
        host.end()
    host.m(pgraph.POINT_SIZE, 8)
    return host.finish()


SCENES['fogcarry_FogCarryover'] = ('Fog_carryover/FogCarryover.png', fog_carryover, {})
SCENES['fogcarry_CarryoverVertexSlots'] = ('Fog_carryover/CarryoverVertexSlots.png',
                                           fog_carryover_vertex_slots, {})


def fog_vec4_unset():
    """FogVec4CoordTests::TestUnset (Fog_coord_vec4/CoordNotSet): the XYZW shader with fog_value
    (0.25, 0.95, 0.5, 0.75) drawn twice, then the same transform with no oFog write, fogging toward
    C0 (0.5, 0, 0.75) over white. On the hardware the last draw takes the carried oFog.x 0.25."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(None)
    host.xdk_default_viewport_and_matrices()
    host.m(pgraph.FOG_ENABLE, 1)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)
    host.m(pgraph.FOG_COLOR, 0x0000FF00)
    host.m(pgraph.FOG_GEN_MODE, 0)
    host.m(pgraph.FOG_MODE, FOG_MODES['linear'])
    host.mf(pgraph.FOG_PARAMS, 1.0, 1.0, 0.0)
    verts = [{'pos': p, 'diffuse': (1.0, 1.0, 1.0, 1.0)} for tri in FOG_TRIANGLES for p in tri]
    for _ in range(2):
        host.set_vertex_shader(_fog_vec4_shader('XYZW'))
        pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0, z_max=float(0x7FFF),
                                            d3d_viewport=False)
        host.uniform(24, 0.25, 0.95, 0.5, 0.75)
        host.prepare_draw(0xFFFF00FF)
        host.draw_arrays(verts, ('pos', 'diffuse'))
    host.set_vertex_shader(tuple(vsh.assemble(FOG_VEC4_VSH)))
    pgraph.perspective_shader_constants(host, 3.14159265358979 * 0.25, 1.0, 200.0, z_max=float(0x7FFF),
                                        d3d_viewport=False)
    host.prepare_draw(0xFF341010)
    host.m(pgraph.SPECULAR_FOG_FACTOR, 0xFF7F00BF)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_C0, False, False),
                         c=(pgraph.SRC_DIFFUSE, False, False))
    host.draw_arrays(verts, ('pos', 'diffuse'))
    return host.finish()


SCENES['fogvec4_CoordNotSet'] = ('Fog_coord_vec4/CoordNotSet.png', fog_vec4_unset, {})


# ---- Texture_signed_component_tests NegativeEncoding (texture_signed_component_tests.cpp) ---------
# 16x16 SZ_A8R8G8B8 textures whose four bytes all hold one value (00 01 40 7F 80 81 C0 FE FF, a
# column each), point sampled, read out by combiner stage 0 as max(0, t) ("+", UNSIGNED_IDENTITY),
# max(0, -t) ("-", SIGNED_NEGATE) or (t + 1) / 2 ("h", t SIGNED_IDENTITY * 0.5 + 0.5), alpha 1.
# Rows: U+ unsigned; S+ S- Sh with R, G, B signed; A+ A- Ah with only alpha signed (alpha readout).
# On the hardware a signed byte reads as its two's complement value times 2/255 (DR-155): S+ of 7F
# is 254, S- of 81 is 254, Sh of FF is 127. The U+, S+ and S- rows (the decode) compare exactly:
# the old / 127 read 7F and 81 as 255 there. The whole frame compares at tol 1: the "h" rows land
# on .5 (01: 128.5, hardware 129) and the GPU backends' combiner output rounds those down
# [verified on an RDNA 3.5 card, 2026-12-11: Sh/Ah one level low on vulkan/native, the cpu path only at C0].
MAP_SIGNED_IDENTITY, MAP_SIGNED_NEGATE, MAP_HALFBIAS_NEGATE = 6, 7, 5
NEG_ENC_VALUES = (0x00, 0x01, 0x40, 0x7F, 0x80, 0x81, 0xC0, 0xFE, 0xFF)
NEG_ENC_ROWS = ((0x0, False, '+'), (0xE, False, '+'), (0xE, False, '-'), (0xE, False, 'h'),
                (0x1, True, '+'), (0x1, True, '-'), (0x1, True, 'h'))   # sign bits: A 1, R 2, G 4, B 8


def _neg_enc_readout(host, alpha, readout):
    """TextureSignedComponentTests::SetReadoutCombiner(SRC_TEX0, alpha, readout)."""
    one = (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT)
    host.combiner_control(1)
    if readout == 'h':
        half = (pgraph.SRC_ZERO, False, MAP_HALFBIAS_NEGATE)
        host.input_color_combiner(0, (pgraph.SRC_TEX0, alpha, MAP_SIGNED_IDENTITY), half, half, one)
    elif readout == '+':
        host.input_color_combiner(0, (pgraph.SRC_TEX0, alpha, pgraph.MAP_UNSIGNED_IDENTITY), one)
    else:
        host.input_color_combiner(0, (pgraph.SRC_TEX0, alpha, MAP_SIGNED_NEGATE), one)
    host.m(pgraph.COMBINER_COLOR_OCW, pgraph.DST_R0 << 8)
    host.input_alpha_combiner(0)
    host.m(pgraph.COMBINER_ALPHA_OCW, 0)
    host.final_combiner0_just(pgraph.SRC_R0)
    host.final_combiner1_just(pgraph.SRC_ZERO, True, True)


def tex_signed_negative_encoding():
    """TextureSignedComponentTests::TestNegativeEncoding (ConfigurePatchTestState: passthrough.vsh,
    stage 0 alone, 2D projective, blend and alpha test off)."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.set_blend(False)
    host.m(pgraph.ALPHA_TEST_ENABLE, 0)
    host.m(0x1E74, 0)                                             # DOT_RGBMAPPING
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.m(pgraph.SHADER_OTHER_STAGE_INPUT, 0)
    for n in (1, 2, 3):
        host.texture_stage_off(n)
    texs = [host.add_blob(struct.pack('<I', v * 0x01010101) * 256) for v in NEG_ENC_VALUES]
    host.prepare_draw(0xFF202020)
    for c, tex in enumerate(texs):
        left = 20.0 + 10.0 * (4 + 6 * c)
        for r, (signs, alpha, readout) in enumerate(NEG_ENC_ROWS):
            filt = pgraph.tex_filter(1, 1, 1) | ((signs & 1) << 28 | (signs >> 1 & 1) << 29
                                                 | (signs >> 2 & 1) << 30 | (signs >> 3 & 1) << 31)
            host.texture_stage(0, tex, size=(16, 16, 1), filt=filt)
            _neg_enc_readout(host, alpha, readout)
            top = 25.0 + 25.0 * (3 + 2 * r)
            right, bottom = left + 52.0, top + 44.0
            host.begin(pgraph.QUADS)
            host.set_diffuse(0xFFFFFFFF)
            for (x, y, u, v) in ((left, top, 0.0, 0.0), (right, top, 1.0, 0.0),
                                 (right, bottom, 1.0, 1.0), (left, bottom, 0.0, 1.0)):
                host.set_texcoord0_2f(u, v)
                host.set_vertex(x, y, 1.0)
            host.end()
    return host.finish()


SCENES['texsigned_NegativeEncoding'] = ('Texture_signed_component_tests/NegativeEncoding.png',
                                        tex_signed_negative_encoding,
                                        {'tol': 0, 'max_bad': 0, 'region': (0, 0, W, 250)})
SCENES['texsigned_NegativeEncoding_all'] = ('Texture_signed_component_tests/NegativeEncoding.png',
                                            tex_signed_negative_encoding, {'tol': 1, 'max_bad': 0})


# ---- Color space convert (src/tests/color_space_convert_tests.cpp, nxdk_pgraph_tests d1206d2) --
# SET_CONTROL0's COLOR_SPACE_CONVERT (bits 31:28): 1 CrYCb to RGB (studio swing), 2 full range. The
# combiners work in YCbCr (a YUY2 / UYVY texel is sampled raw, R=Y G=Cb B=Cr) and the conversion
# comes after the final combiner, before the alpha test and blending (xemu #1185, Breakdown's FMV
# tint). The test is newer than the golden commit here (5325854, 2026-12-02; the test 2026-12-03):
# its frames are not on disk. Until they are, each scene checks probes, the colours the test's own
# description gives for the hardware (and the raw rows, which are the input bytes), at quad
# centres (compare.py probes; the full-frame comparison takes over once the golden is copied).
CSC_CLEAR = 0xFF202020
CSC_SWATCHES = ((16, 128, 128), (235, 128, 128), (126, 128, 128), (81, 90, 240),
                (145, 54, 34), (41, 240, 110), (0, 128, 128), (255, 0, 255))
CSC_FULL_SWATCHES = ((0, 128, 128), (255, 128, 128), (128, 128, 128), (76, 85, 255),
                     (150, 44, 21), (29, 255, 107), (0, 128, 128), (255, 0, 255))
# What the test states the hardware makes of a studio swatch (the others it does not state).
CSC_STUDIO = {0: (0, 0, 0), 1: (254, 255, 254), 5: (0, 3, 253), 6: (0, 0, 0)}
CSC_TEX_W, CSC_TEX_H = 128, 64
LC_YUY2, LC_UYVY, SZ_A8R8G8B8 = 0x24, 0x25, 0x06
TEXCOORD1_2F = 0x15B8
CSC_MAP_EXPAND_NORMAL, CSC_MAP_SIGNED_IDENTITY = 2, 6


def _csc_control0(host, mode):
    """SetColorSpaceConvert: STENCIL_WRITE_ENABLE | Z_FORMAT_FIXED | TEXTURE_PERSPECTIVE_ENABLE |
    the mode in bits 31:28 (xemu ea019931cc NV097_SET_CONTROL0_COLOR_SPACE_CONVERT 0xF0000000)."""
    host.m(pgraph.CONTROL0, 1 | 1 << 20 | (mode & 0xF) << 28)


def _csc_host():
    """ColorSpaceConvertTests::Initialize + ResetState: passthrough.vsh, both stages off, the
    combiners cleared (one stage), final combiner diffuse, blend and alpha test off, fog off."""
    host = Host()
    host.suite_init()
    host.set_vertex_shader(shader('passthrough.vsh'))
    host.texture_stage_off(0)
    host.texture_stage_off(1)
    host.shader_stage_program(pgraph.STAGE_NONE)
    for base in (pgraph.COMBINER_COLOR_ICW, pgraph.COMBINER_ALPHA_ICW, pgraph.COMBINER_COLOR_OCW,
                 pgraph.COMBINER_ALPHA_OCW):
        host.m(base, *[0] * 8)
    host.m(pgraph.COMBINER_FACTOR0 + 8, 0)
    host.m(pgraph.COMBINER_FACTOR0 + 12, 0)
    host.combiner_control(1)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
    host.set_blend(False)
    host.m(pgraph.ALPHA_REF, 0)
    host.m(pgraph.ALPHA_TEST_ENABLE, 0)
    host.m(pgraph.FOG_ENABLE, 0)
    host.m(pgraph.FOG_GEN_MODE, 2)                              # PLANAR
    host.m(pgraph.FOG_MODE, 0x2601)                             # LINEAR
    host.mf(pgraph.FOG_PARAMS, 0.0, 0.0, 0.0)
    host.m(pgraph.FOG_COLOR, 0xFFFFFFFF)
    _csc_control0(host, 0)
    return host


def _csc_yuv_stripes(yuy2, swatches):
    """FillYUVStripeTexture: 128x64 linear, one stripe per swatch, every pair Y Y Cb Cr."""
    stripe = CSC_TEX_W // len(swatches)
    out = bytearray()
    for _ in range(CSC_TEX_H):
        for x in range(0, CSC_TEX_W, 2):
            y, cb, cr = swatches[min(x // stripe, len(swatches) - 1)]
            out += bytes((y, cb, y, cr) if yuy2 else (cb, y, cr, y))
    return bytes(out)


def _csc_yuv_macropixels(yuy2, left, right):
    """FillYUVMacropixelTexture: (y0, y1, cb, cr) pairs, left half and right half."""
    out = bytearray()
    for _ in range(CSC_TEX_H):
        for x in range(0, CSC_TEX_W, 2):
            y0, y1, cb, cr = left if x < CSC_TEX_W // 2 else right
            out += bytes((y0, cb, y1, cr) if yuy2 else (cb, y0, cr, y1))
    return bytes(out)


def _csc_linear_stage(host, n, tex, fmt, filt=None):
    """ConfigureLinearYUVStage: 128x64, 2 bytes a texel, clamp to edge, box filter by default."""
    host.texture_stage(n, tex, fmt=fmt, size=(CSC_TEX_W, CSC_TEX_H, 1), image=(CSC_TEX_W, CSC_TEX_H),
                       filt=filt if filt is not None else pgraph.tex_filter(1, 1, 1))
    host.m(pgraph.TEXTURE_CONTROL1 + 0x40 * n, (2 * CSC_TEX_W) << 16)


def _csc_diffuse_quad(host, left, top, right, bottom, rgb, a=255):
    host.begin(pgraph.QUADS)
    host.set_diffuse_f(rgb[0] / 255.0, rgb[1] / 255.0, rgb[2] / 255.0, a / 255.0)
    for x, y in ((left, top), (right, top), (right, bottom), (left, bottom)):
        host.set_vertex(x, y, 0.1, 1.0)
    host.end()


def _csc_tex_quad(host, left, top, right, bottom, uv0, uv1, diffuse=(1.0, 1.0, 1.0, 1.0), uv1_t1=None):
    """DrawTexturedQuad (and the dual-stage quads: uv1_t1 the stage 1 coordinates)."""
    host.begin(pgraph.QUADS)
    host.set_diffuse_f(*diffuse)
    for (x, y, i, j) in ((left, top, 0, 0), (right, top, 1, 0), (right, bottom, 1, 1), (left, bottom, 0, 1)):
        host.set_texcoord0_2f((uv0[0], uv1[0])[i], (uv0[1], uv1[1])[j])
        if uv1_t1 is not None:
            a, b = uv1_t1
            host.mf(TEXCOORD1_2F, (a[0], b[0])[i], (a[1], b[1])[j])
        host.set_vertex(x, y, 0.1, 1.0)
    host.end()


def _csc_row_probes(y, values, x0=40.0, step=70.0, width=60.0, tol=2):
    return [(int(x0 + i * step + width / 2), y, rgb, tol) for i, rgb in values]


def _csc_swatch_probes(y_raw, y_conv, x0=40.0, step=70.0, width=60.0):
    raw = _csc_row_probes(y_raw, enumerate(CSC_SWATCHES), x0, step, width, 1)
    return raw + _csc_row_probes(y_conv, sorted(CSC_STUDIO.items()), x0, step, width)


def csc_diffuse_off_vs_on():
    """TestDiffuseOffVsOn: eight untextured swatches of raw (Y, Cb, Cr), conversion off then on."""
    host = _csc_host()
    host.prepare_draw(CSC_CLEAR)
    for mode, top in ((0, 100.0), (1, 250.0)):
        _csc_control0(host, mode)
        for i, s in enumerate(CSC_SWATCHES):
            left = 40.0 + i * 70.0
            _csc_diffuse_quad(host, left, top, left + 60.0, top + 110.0, s)
    return host.finish()


def csc_yuv_off_vs_on(fmt):
    """TestYUVFormatOffVsOn: the swatches as a linear YUY2 / UYVY texture through a pass-through
    combiner, conversion off then on (texels not converted on fetch)."""
    host = _csc_host()
    tex = host.add_blob(_csc_yuv_stripes(fmt == LC_YUY2, CSC_SWATCHES))
    _csc_linear_stage(host, 0, tex, fmt)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_TEX0, True)
    host.prepare_draw(CSC_CLEAR)
    for mode, top in ((0, 100.0), (1, 250.0)):
        _csc_control0(host, mode)
        _csc_tex_quad(host, 40.0, top, 600.0, top + 110.0, (0.0, 0.0), (float(CSC_TEX_W), float(CSC_TEX_H)))
    return host.finish()


def csc_breakdown(fmt):
    """TestBreakdownCombiner: Breakdown's FMV chain on the swatch texture, conversion on:
    r0 = t0 * v0; r1 = (2 t0 - 1) * v0; r1 = r1 * 0.5 + 0.5; r0 = (r0.r, r1.g, r1.b), with v0 the
    chroma scales (1, 0.8, 0.647) then (1, 0, 0)."""
    host = _csc_host()
    tex = host.add_blob(_csc_yuv_stripes(fmt == LC_YUY2, CSC_SWATCHES))
    _csc_linear_stage(host, 0, tex, fmt)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.combiner_control(4)
    ident, alpha_ident = pgraph.MAP_UNSIGNED_IDENTITY, pgraph.MAP_UNSIGNED_IDENTITY
    one = (pgraph.SRC_ZERO, False, pgraph.MAP_UNSIGNED_INVERT)
    host.input_color_combiner(0, (pgraph.SRC_TEX0, False, ident), (pgraph.SRC_DIFFUSE, False, ident))
    host.m(pgraph.COMBINER_COLOR_OCW, pgraph.DST_R0 << 4)
    host.input_alpha_combiner(0, (pgraph.SRC_TEX0, True, alpha_ident), (pgraph.SRC_DIFFUSE, True, alpha_ident))
    host.m(pgraph.COMBINER_ALPHA_OCW, pgraph.DST_R0 << 4)
    host.input_color_combiner(1, (pgraph.SRC_TEX0, False, CSC_MAP_EXPAND_NORMAL), (pgraph.SRC_DIFFUSE, False, ident))
    host.m(pgraph.COMBINER_COLOR_OCW + 4, 0xD << 4)               # AB -> R1
    host.m(pgraph.COMBINER_FACTOR0 + 8, 0xFF808080)
    host.input_color_combiner(2, (pgraph.SRC_R1, False, CSC_MAP_SIGNED_IDENTITY), (pgraph.SRC_C0, False, ident),
                              (pgraph.SRC_C0, False, ident), one)
    host.m(pgraph.COMBINER_COLOR_OCW + 8, 0xD << 8)               # sum -> R1
    host.m(pgraph.COMBINER_FACTOR0 + 12, 0x00FF0000)
    host.input_color_combiner(3, (pgraph.SRC_R0, False, ident), (pgraph.SRC_C0, False, ident),
                              (pgraph.SRC_R1, False, ident), (pgraph.SRC_C0, False, pgraph.MAP_UNSIGNED_INVERT))
    host.m(pgraph.COMBINER_COLOR_OCW + 12, pgraph.DST_R0 << 8)    # sum -> R0
    host.final_combiner0_just(pgraph.SRC_R0)
    host.final_combiner1_just(pgraph.SRC_R0, True)
    host.prepare_draw(CSC_CLEAR)
    _csc_control0(host, 1)
    for top, cb, cr in ((100.0, 0.8, 0.647), (250.0, 0.0, 0.0)):
        _csc_tex_quad(host, 40.0, top, 600.0, top + 110.0, (0.0, 0.0), (float(CSC_TEX_W), float(CSC_TEX_H)),
                      diffuse=(1.0, cb, cr, 1.0))
    return host.finish()


def csc_stage1_yuv_stage0_rgb():
    """TestStage1YUVWithStage0RGB: the same raw swatches as a swizzled A8R8G8B8 texture on stage 0
    and a linear YUY2 one on stage 1, each read alone, conversion off (left) and on (right)."""
    host = _csc_host()
    texels = []
    stripe = CSC_TEX_W // len(CSC_SWATCHES)
    for _ in range(CSC_TEX_H):
        for x in range(CSC_TEX_W):
            y, cb, cr = CSC_SWATCHES[min(x // stripe, len(CSC_SWATCHES) - 1)]
            texels.append(0xFF000000 | y << 16 | cb << 8 | cr)
    t0 = host.add_blob(pgraph.swizzle(texels, CSC_TEX_W, CSC_TEX_H))
    t1 = host.add_blob(_csc_yuv_stripes(True, CSC_SWATCHES))
    host.texture_stage(0, t0, fmt=SZ_A8R8G8B8, size=(CSC_TEX_W, CSC_TEX_H, 1),
                       image=(CSC_TEX_W, CSC_TEX_H), filt=pgraph.tex_filter(1, 1, 1))
    _csc_linear_stage(host, 1, t1, LC_YUY2)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE, pgraph.STAGE_2D_PROJECTIVE)
    host.prepare_draw(CSC_CLEAR)
    wh = (float(CSC_TEX_W), float(CSC_TEX_H))
    for src, top in ((pgraph.SRC_TEX1, 100.0), (pgraph.SRC_TEX0, 250.0)):
        host.final_combiner0_just(src)
        host.final_combiner1_just(src, True)
        for mode, left in ((0, 40.0), (1, 340.0)):
            _csc_control0(host, mode)
            _csc_tex_quad(host, left, top, left + 256.0, top + 110.0, (0.0, 0.0), (1.0, 1.0),
                          uv1_t1=((0.0, 0.0), wh))
    return host.finish()


def csc_filter_pre_convert():
    """TestYUY2FilterPreConvert: tent filtering across a step (255, 128, 255) | (16, 128, 128),
    u 62..66 over 560 px, conversion off then on: filtered in YCbCr, then converted."""
    host = _csc_host()
    tex = host.add_blob(_csc_yuv_stripes(True, ((255, 128, 255), (16, 128, 128))))
    _csc_linear_stage(host, 0, tex, LC_YUY2, pgraph.tex_filter(2, 2, 1))
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE)
    host.final_combiner0_just(pgraph.SRC_TEX0)
    host.final_combiner1_just(pgraph.SRC_TEX0, True)
    host.prepare_draw(CSC_CLEAR)
    for mode, top in ((0, 100.0), (1, 250.0)):
        _csc_control0(host, mode)
        _csc_tex_quad(host, 40.0, top, 600.0, top + 110.0, (62.0, 16.0), (66.0, 48.0))
    return host.finish()


def csc_macropixel_luma():
    """TestYUVMacropixelLuma: texels 62..66 (two macropixels, Y0 != Y1) of YUY2 (stage 0) and UYVY
    (stage 1), nearest (left) and tent (right), conversion on."""
    host = _csc_host()
    left, right = (235, 16, 128, 128), (41, 200, 240, 110)
    t0 = host.add_blob(_csc_yuv_macropixels(True, left, right))
    t1 = host.add_blob(_csc_yuv_macropixels(False, left, right))
    _csc_linear_stage(host, 0, t0, LC_YUY2)
    _csc_linear_stage(host, 1, t1, LC_UYVY)
    host.shader_stage_program(pgraph.STAGE_2D_PROJECTIVE, pgraph.STAGE_2D_PROJECTIVE)
    host.prepare_draw(CSC_CLEAR)
    _csc_control0(host, 1)
    uv = ((62.0, 16.0), (66.0, 48.0))
    for x, filt in ((40.0, None), (340.0, pgraph.tex_filter(2, 2, 1))):
        if filt is not None:
            _csc_linear_stage(host, 0, t0, LC_YUY2, filt)
            _csc_linear_stage(host, 1, t1, LC_UYVY, filt)
        for src, top in ((pgraph.SRC_TEX0, 100.0), (pgraph.SRC_TEX1, 250.0)):
            host.final_combiner0_just(src)
            host.final_combiner1_just(src, True)
            _csc_tex_quad(host, x, top, x + 256.0, top + 110.0, uv[0], uv[1], uv1_t1=uv)
    return host.finish()


def csc_pipeline_order():
    """TestPipelineOrderFogBlendAlpha: fog (FOG_X, linear 1 + x - 1) mixing studio white diffuse
    toward studio black fog, conversion off (left) then on (right); YCbCr red at 50% over opaque
    blue, conversion off then on; alpha test > 0x80 on alpha 0x40, 0x80, 0xC0 with it on."""
    host = _csc_host()
    host.prepare_draw(CSC_CLEAR)
    host.m(pgraph.FOG_ENABLE, 1)
    host.m(pgraph.FOG_MODE, 0x2601)
    host.m(pgraph.FOG_GEN_MODE, 6)                              # FOG_X
    host.mf(pgraph.FOG_PARAMS, 1.0, 1.0, 0.0)
    host.m(pgraph.FOG_COLOR, 0xFF808010)                        # (Y 16, Cb 128, Cr 128)
    host.final_combiner0(a=(pgraph.SRC_FOG, True, False), b=(pgraph.SRC_DIFFUSE, False, False),
                         c=(pgraph.SRC_FOG, False, False))
    host.final_combiner1_just(pgraph.SRC_DIFFUSE, True)
    for mode, x0 in ((0, 40.0), (1, 340.0)):
        _csc_control0(host, mode)
        for i, f in enumerate((0.0, 0.5, 1.0)):
            left = x0 + i * 85.0
            host.begin(pgraph.QUADS)
            host.set_diffuse_f(235.0 / 255.0, 128.0 / 255.0, 128.0 / 255.0, 1.0)
            host.set_fog_coord(f)
            for x, y in ((left, 75.0), (left + 75.0, 75.0), (left + 75.0, 145.0), (left, 145.0)):
                host.set_vertex(x, y, 0.1, 1.0)
            host.end()
    host.m(pgraph.FOG_ENABLE, 0)
    host.final_combiner0_just(pgraph.SRC_DIFFUSE)
    _csc_control0(host, 0)
    host.set_blend(False)
    _csc_diffuse_quad(host, 40.0, 200.0, 285.0, 270.0, (0, 0, 255))
    _csc_diffuse_quad(host, 340.0, 200.0, 585.0, 270.0, (0, 0, 255))
    host.set_blend(True)
    _csc_diffuse_quad(host, 60.0, 210.0, 265.0, 260.0, (81, 90, 240), 128)
    _csc_control0(host, 1)
    _csc_diffuse_quad(host, 360.0, 210.0, 565.0, 260.0, (81, 90, 240), 128)
    host.set_blend(False)
    host.m(pgraph.ALPHA_REF, 0x80)
    host.m(pgraph.ALPHA_TEST_ENABLE, 1)
    host.m(pgraph.ALPHA_FUNC, 0x204)                            # GREATER
    _csc_control0(host, 1)
    for i, a in enumerate((0x40, 0x80, 0xC0)):
        left = 40.0 + i * 180.0
        _csc_diffuse_quad(host, left, 325.0, left + 140.0, 390.0, (235, 128, 128), a)
    host.m(pgraph.ALPHA_TEST_ENABLE, 0)
    return host.finish()


def csc_full_range():
    """TestFullRangeCrYCb: mode 1 on the studio swatches, mode 2 on them, mode 2 on full-range ones."""
    host = _csc_host()
    host.prepare_draw(CSC_CLEAR)
    for mode, top, sw in ((1, 98.0, CSC_SWATCHES), (2, 198.0, CSC_SWATCHES), (2, 298.0, CSC_FULL_SWATCHES)):
        _csc_control0(host, mode)
        for i, s in enumerate(sw):
            left = 40.0 + i * 70.0
            _csc_diffuse_quad(host, left, top, left + 60.0, top + 70.0, s)
    return host.finish()


def _csc_scene(name, build, probes):
    SCENES['csc_' + name] = ('Color_space_convert/%s.png' % name, build, {'probes': probes})


def _csc_tex_swatch_probes(y_raw, y_conv):
    # 128 texels over 560 px: a 16-texel swatch is 70 px, its centre 40 + 70 i + 35.
    return _csc_swatch_probes(y_raw, y_conv, 40.0, 70.0, 70.0)


_csc_scene('Diffuse_OffVsOn', csc_diffuse_off_vs_on, _csc_swatch_probes(155, 305))
_csc_scene('YUY2_OffVsOn', lambda: csc_yuv_off_vs_on(LC_YUY2), _csc_tex_swatch_probes(155, 305))
_csc_scene('UYVY_OffVsOn', lambda: csc_yuv_off_vs_on(LC_UYVY), _csc_tex_swatch_probes(155, 305))
# Stated: neutral swatches stay untinted under both chroma scales; studio black and white then
# convert as without the chain (Cb, Cr 128 -> 0.5 +- an LSB). And the desaturated row is pure
# grey: its Red, Grn and Blu swatches are their luma alone (the fitted conversion's value of
# (Y, 128, 128), tol 3 for an LSB of chroma either way), which a bypassed chain would not give.
_BREAKDOWN = _csc_row_probes(155, ((0, (0, 0, 0)), (1, (254, 255, 254))), 40.0, 70.0, 70.0) \
    + _csc_row_probes(305, ((0, (0, 0, 0)), (1, (254, 255, 254))), 40.0, 70.0, 70.0) \
    + _csc_row_probes(305, ((3, (75, 76, 75)), (4, (149, 150, 149)), (5, (28, 29, 28))), 40.0, 70.0, 70.0, 3)
_csc_scene('BreakdownCombiner_YUY2', lambda: csc_breakdown(LC_YUY2), _BREAKDOWN)
_csc_scene('BreakdownCombiner_UYVY', lambda: csc_breakdown(LC_UYVY), _BREAKDOWN)
# 128 texels over 256 px: a swatch is 32 px.
_csc_scene('Stage1_YUV_WithStage0_RGB', csc_stage1_yuv_stage0_rgb,
           [p for top in (155, 305) for p in
            _csc_row_probes(top, enumerate(CSC_SWATCHES), 40.0, 32.0, 32.0, 1)
            + _csc_row_probes(top, sorted(CSC_STUDIO.items()), 340.0, 32.0, 32.0)])
# u = 64 (the step) at x 320; the ramp is 1.7 levels a pixel there, hence the wider tolerance.
_csc_scene('YUY2_FilterPreConvert', csc_filter_pre_convert,
           [(320, 155, (136, 128, 192), 3), (320, 305, (241, 88, 139), 4),
            (60, 155, (255, 128, 255), 1), (580, 155, (16, 128, 128), 1)])
# Nearest: four 64-px bands; tent: u 63, 64, 65 at x 404, 468, 532 (3.4 luma a pixel at u 63).
_MACRO = []
for _top in (155, 305):
    _MACRO += [(72, _top, (254, 255, 254), 2), (136, _top, (0, 0, 0), 2), (200, _top, (0, 3, 253), 2),
               (264, _top, (183, 188, 255), 2), (404, _top, (125, 126, 125), 3),
               (468, _top, (0, 1, 128), 3), (532, _top, (93, 98, 255), 3)]
_csc_scene('YUV_MacropixelLuma', csc_macropixel_luma, _MACRO)
_csc_scene('PipelineOrder_FogBlendAlpha', csc_pipeline_order,
           [(377, 110, (0, 0, 0), 2), (462, 110, (126, 127, 126), 2), (547, 110, (254, 255, 254), 2),
            (77, 110, (16, 128, 128), 2), (247, 110, (235, 128, 128), 2),
            (462, 235, (127, 1, 127), 2), (345, 235, (0, 0, 255), 1),
            (110, 357, (32, 32, 32), 0), (290, 357, (32, 32, 32), 0), (470, 357, (254, 255, 254), 2)])
_csc_scene('FullRangeCrYCb', csc_full_range,
           _csc_row_probes(133, sorted(CSC_STUDIO.items()))
           + _csc_row_probes(233, ((0, (16, 16, 16)), (1, (235, 235, 235))))
           + _csc_row_probes(333, ((0, (0, 0, 0)), (1, (255, 255, 255)), (2, (128, 128, 128)))))
