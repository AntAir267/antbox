"""The state an nxdk_pgraph_tests test starts from, as a push buffer (for scenes.py).

abaire/nxdk_pgraph_tests (MIT; tests/hw_goldens/PROVENANCE.md) draws through pbkitplusplus's
NV2AState (abaire/pbkitplusplus, MIT). Every suite's Initialize starts with TestSuite::Initialize
(src/tests/test_suite.cpp) and every test with NV2AState::PrepareDraw (surface, CONTROL0, clear).
Host reproduces those method by method, so a scene ported from a test can be the test's own calls in
the same order: host.begin(QUADS), host.set_diffuse(...), host.set_vertex(...), host.end().

What Host leaves out: text (pb_print, masked out of the comparison by compare.py), the FTP and file
plumbing, and pbkit's pb_init state before the first suite (the state the tests rely on is set by
TestSuite::Initialize itself). Surfaces: colour at BUF0, zeta at ZETA, as scenes.py.
"""
import struct

from nvrcap import PushBuffer, f2u

W, H = 640, 480
BUF0, BUF1 = 0x01000000, 0x0112C000
ZETA = 0x02400000
VB_BASE = 0x03000000                      # vertex buffers (DrawArrays), after the zeta

# Methods (nxdk lib/pbkit/nv_regs.h, xemu hw/xbox/nv2a/nv2a_regs.h).
NO_OPERATION = 0x0100
FLIP_STALL = 0x0130
SURFACE_CLIP_H, SURFACE_CLIP_V, SURFACE_FORMAT, SURFACE_PITCH = 0x0200, 0x0204, 0x0208, 0x020C
SURFACE_COLOR_OFFSET, SURFACE_ZETA_OFFSET = 0x0210, 0x0214
COMBINER_ALPHA_ICW = 0x0260
COMBINER_SPECULAR_FOG_CW0, COMBINER_SPECULAR_FOG_CW1 = 0x0288, 0x028C
CONTROL0, LIGHT_CONTROL, COLOR_MATERIAL = 0x0290, 0x0294, 0x0298
FOG_MODE, FOG_GEN_MODE, FOG_ENABLE, FOG_COLOR = 0x029C, 0x02A0, 0x02A4, 0x02A8
WINDOW_CLIP_TYPE, WINDOW_CLIP_H, WINDOW_CLIP_V = 0x02B4, 0x02C0, 0x02E0
ALPHA_TEST_ENABLE, BLEND_ENABLE, CULL_FACE_ENABLE, DEPTH_TEST_ENABLE = 0x0300, 0x0304, 0x0308, 0x030C
LIGHTING_ENABLE, POINT_PARAMS_ENABLE, POINT_SMOOTH_ENABLE = 0x0314, 0x0318, 0x031C
STENCIL_TEST_ENABLE = 0x032C
POLY_OFFSET_FILL_ENABLE, POLYGON_OFFSET_SCALE_FACTOR, POLYGON_OFFSET_BIAS = 0x0338, 0x0384, 0x0388
ALPHA_FUNC, ALPHA_REF = 0x033C, 0x0340
BLEND_SFACTOR, BLEND_DFACTOR, BLEND_COLOR, BLEND_EQUATION = 0x0344, 0x0348, 0x034C, 0x0350
DEPTH_FUNC, COLOR_MASK, DEPTH_MASK, STENCIL_MASK = 0x0354, 0x0358, 0x035C, 0x0360
STENCIL_FUNC, STENCIL_FUNC_REF = 0x0364, 0x0368
STENCIL_OP_FAIL, STENCIL_OP_ZFAIL, STENCIL_OP_ZPASS = 0x0370, 0x0374, 0x0378
SHADE_MODEL, LINE_WIDTH = 0x037C, 0x0380
FRONT_POLYGON_MODE, BACK_POLYGON_MODE = 0x038C, 0x0390
CLIP_MIN, CLIP_MAX = 0x0394, 0x0398
CULL_FACE, FRONT_FACE, NORMALIZATION_ENABLE = 0x039C, 0x03A0, 0x03A4
MATERIAL_EMISSION, MATERIAL_ALPHA, SPECULAR_ENABLE = 0x03A8, 0x03B4, 0x03B8
LIGHT_ENABLE_MASK = 0x03BC
TEXTURE_MATRIX_ENABLE, POINT_SIZE = 0x0420, 0x043C
TEXGEN_S = 0x03C0
MODEL_VIEW_MATRIX, INVERSE_MODEL_VIEW_MATRIX, COMPOSITE_MATRIX = 0x0480, 0x0580, 0x0680
FOG_PARAMS, TEXGEN_VIEW_MODEL, FOG_PLANE, SPECULAR_PARAMS = 0x09C0, 0x09CC, 0x09D0, 0x09E0
FLAT_SHADE_OP = 0x09FC
SCENE_AMBIENT_COLOR, VIEWPORT_OFFSET, EYE_POSITION = 0x0A10, 0x0A20, 0x0A50
COMBINER_FACTOR0, COMBINER_FACTOR1, COMBINER_ALPHA_OCW, COMBINER_COLOR_ICW = 0x0A60, 0x0A80, 0x0AA0, 0x0AC0
VIEWPORT_SCALE, TRANSFORM_PROGRAM, TRANSFORM_CONSTANT = 0x0AF0, 0x0B00, 0x0B80
VERTEX3F, VERTEX4F, NORMAL3F = 0x1500, 0x1518, 0x1530
DIFFUSE_COLOR4F, DIFFUSE_COLOR4I, SPECULAR_COLOR4F, SPECULAR_COLOR4I = 0x1550, 0x156C, 0x1570, 0x158C
DIFFUSE_COLOR3F = 0x1560
TEXCOORD0_4F, TEXCOORD1_4F, TEXCOORD2_4F, TEXCOORD3_4F = 0x15A0, 0x15C8, 0x15F0, 0x1620
STIPPLE_CONTROL, STIPPLE_PATTERN = 0x147C, 0x1480
FOG_COORD = 0x1698
EDGE_FLAG, WEIGHT4F = 0x16BC, 0x16C0
VERTEX_DATA_ARRAY_FORMAT = 0x1760
BACK_MATERIAL_ALPHA, LIGHT_TWO_SIDE_ENABLE = 0x17AC, 0x17C4
BEGIN_END, INLINE_ARRAY = 0x17FC, 0x1818
VERTEX_DATA4UB, VERTEX_DATA4F_M = 0x1940, 0x1A00
VERTEX_DATA_ARRAY_OFFSET, BREAK_VERTEX_BUFFER_CACHE, DRAW_ARRAYS = 0x1720, 0x1710, 0x1810
TEXCOORD0_2F = 0x1590
TEXTURE_OFFSET, TEXTURE_FORMAT, TEXTURE_ADDRESS, TEXTURE_CONTROL0 =0x1B00, 0x1B04, 0x1B08, 0x1B0C
TEXTURE_CONTROL1, TEXTURE_FILTER, TEXTURE_IMAGE_RECT = 0x1B10, 0x1B14, 0x1B1C
TEXTURE_PALETTE, TEXTURE_BORDER_COLOR = 0x1B20, 0x1B24
ZMIN_MAX_CONTROL, SMOOTHING_CONTROL = 0x1D78, 0x1D7C
ZSTENCIL_CLEAR_VALUE, COLOR_CLEAR_VALUE, CLEAR_SURFACE = 0x1D8C, 0x1D90, 0x1D94
CLEAR_RECT_H, CLEAR_RECT_V = 0x1D98, 0x1D9C
SPECULAR_FOG_FACTOR, SPECULAR_PARAMS_BACK, COMBINER_COLOR_OCW = 0x1E20, 0x1E28, 0x1E40
COMBINER_CONTROL, SHADER_STAGE_PROGRAM, SHADER_OTHER_STAGE_INPUT = 0x1E60, 0x1E70, 0x1E78
TRANSFORM_EXECUTION_MODE, TRANSFORM_PROGRAM_CXT_WRITE_EN = 0x1E94, 0x1E98
TRANSFORM_PROGRAM_LOAD, TRANSFORM_PROGRAM_START, TRANSFORM_CONSTANT_LOAD = 0x1E9C, 0x1EA0, 0x1EA4

# BEGIN_END primitives (NV2AState::DrawPrimitive).
POINTS, LINES, LINE_LOOP, LINE_STRIP, TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN, QUADS, QUAD_STRIP, \
    POLYGON = range(1, 11)

# Combiner sources and mappings (NV2AState::CombinerSource, CombinerMapping, CombinerDest).
SRC_ZERO, SRC_C0, SRC_C1, SRC_FOG, SRC_DIFFUSE, SRC_SPECULAR = 0, 1, 2, 3, 4, 5
SRC_TEX0, SRC_TEX1, SRC_TEX2, SRC_TEX3, SRC_R0, SRC_R1, SRC_SPEC_R0_SUM, SRC_EF_PROD = range(8, 16)
MAP_UNSIGNED_IDENTITY, MAP_UNSIGNED_INVERT = 0, 1
DST_DISCARD, DST_R0 = 0, 0xC

# Vertex attribute slots.
A_POSITION, A_WEIGHT, A_NORMAL, A_DIFFUSE, A_SPECULAR, A_FOG, A_POINT_SIZE, A_BACK_DIFFUSE, \
    A_BACK_SPECULAR, A_TEX0, A_TEX1, A_TEX2, A_TEX3 = range(13)


def _f(*v):
    return [f2u(x) for x in v]


def mat_mul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def _f32(x):
    """x rounded to float32, as the test program's float math keeps it."""
    return struct.unpack('<f', struct.pack('<f', x))[0]


def mat_invert(m):
    """4x4 inverse (Gauss-Jordan); m row-major."""
    a = [list(map(float, row)) + [1.0 if i == j else 0.0 for j in range(4)] for i, row in enumerate(m)]
    for c in range(4):
        p = max(range(c, 4), key=lambda r: abs(a[r][c]))
        a[c], a[p] = a[p], a[c]
        pv = a[c][c]
        a[c] = [v / pv for v in a[c]]
        for r in range(4):
            if r != c:
                f = a[r][c]
                a[r] = [v - f * w for v, w in zip(a[r], a[c])]
    return [row[4:] for row in a]


def unproject(screen, inv, world_z):
    """XboxMath::UnprojectPoint(screen, inverse composite, world_z): the point at world z on the
    ray through the screen point's x, y, found from its unprojections at screen z 0 and 64000."""
    def through(z):
        v = (screen[0], screen[1], z, screen[3] if len(screen) > 3 else 1.0)
        p = [sum(v[i] * inv[i][j] for i in range(4)) for j in range(4)]
        return [p[0] / p[3], p[1] / p[3], p[2] / p[3]]
    n, f = through(0.0), through(64000.0)
    t = (world_z - n[2]) / (f[2] - n[2])
    return (n[0] + (f[0] - n[0]) * t, n[1] + (f[1] - n[1]) * t, world_z)


def identity():
    return [[1.0 if r == c else 0.0 for c in range(4)] for r in range(4)]


class Host:
    """NV2AState + TestSuite, writing a PushBuffer. zeta: 'z16' (TestSuite's default) or 'z24s8'."""

    def __init__(self, zeta='z16'):
        self.pb = PushBuffer()
        self.zeta = zeta
        self.float_depth = False
        self.program = None
        self.constants = {}               # the current program's uniforms, uploaded at each draw
        self.mv = identity()
        self.proj = identity()
        self.blobs = []                   # (physical offset, bytes): vertex buffers
        self.next_blob = VB_BASE

    def m(self, method, *args):
        self.pb.m(method, *args)

    def mf(self, method, *vals):
        self.pb.m(method, *_f(*vals))

    # -- surfaces ---------------------------------------------------------------------------
    def max_depth(self):
        if self.zeta == 'z16':
            return struct.unpack('<f', struct.pack('<I', 0x43FFF800))[0] if self.float_depth else 65535.0
        return struct.unpack('<f', struct.pack('<I', 0x7149F2CA))[0] if self.float_depth else 16777215.0

    def commit_surface(self):
        zeta = 1 if self.zeta == 'z16' else 2
        self.m(SURFACE_FORMAT, 0x8 | zeta << 4 | 1 << 8)      # A8R8G8B8, pitch
        self.m(SURFACE_CLIP_H, W << 16)
        self.m(SURFACE_CLIP_V, H << 16)
        self.mf(CLIP_MIN, 0.0)
        self.mf(CLIP_MAX, self.max_depth())

    def control0(self, stencil_write=True, w_buffered=False, texture_perspective=True):
        v = 1 if stencil_write else 0
        v |= (1 << 12) if self.float_depth else 0
        v |= (1 << 16) if w_buffered else 0
        v |= (1 << 20) if texture_perspective else 0
        self.m(CONTROL0, v)

    def clear(self, argb=0xFF000000, depth=0xFFFFFFFF, stencil=0):
        """NV2AState::Clear: CONTROL0, the colour, then depth and stencil, whole surface."""
        self.control0()
        self.m(CLEAR_RECT_H, (W - 1) << 16, (H - 1) << 16)
        self.m(ZSTENCIL_CLEAR_VALUE, 0, argb, 0xF0)           # ZSTENCIL, COLOR, CLEAR_SURFACE
        z = depth & 0xFFFF if self.zeta == 'z16' else (depth & 0xFFFFFF) << 8 | stencil
        self.m(CLEAR_RECT_H, (W - 1) << 16)
        self.m(CLEAR_RECT_V, (H - 1) << 16)
        self.m(ZSTENCIL_CLEAR_VALUE, z)
        self.m(CLEAR_SURFACE, 0x03)

    def prepare_draw(self, argb=0xFF000000, depth=0xFFFFFFFF, stencil=0):
        """NV2AState::PrepareDraw (texture stages are committed by the scenes that use them)."""
        self.commit_surface()
        self.clear(argb, depth, stencil)
        self.upload_constants()

    def finish(self):
        """The capture: the push buffer, with the vertex buffers' memory if any."""
        self.m(SURFACE_COLOR_OFFSET, BUF1)                   # next buffer, as scenes.flip
        self.m(FLIP_STALL, 0)
        return (self.pb, list(self.blobs)) if self.blobs else self.pb

    # -- TestSuite::Initialize ------------------------------------------------------------
    def suite_init(self):
        m, mf = self.m, self.mf
        m(SURFACE_COLOR_OFFSET, BUF0)
        m(SURFACE_ZETA_OFFSET, ZETA)
        mf(EYE_POSITION, 0.0, 0.0, 0.0, 1.0)
        m(ZMIN_MAX_CONTROL, 1)                                # CULL_NEAR_FAR, ZCLAMP CULL, IGNORE_W off
        m(SURFACE_PITCH, (W * 4) << 16 | W * 4)
        m(SURFACE_CLIP_H, W << 16)
        m(SURFACE_CLIP_V, H << 16)
        m(LIGHTING_ENABLE, 0)
        m(SPECULAR_ENABLE, 0)
        m(LIGHT_CONTROL, 1 << 17 | 1)                         # ALPHA_FROM_MATERIAL_SPECULAR | SEPARATE
        m(LIGHT_ENABLE_MASK, 0)
        m(COLOR_MATERIAL, 0)
        m(SCENE_AMBIENT_COLOR, 0, 0, 0)
        m(MATERIAL_EMISSION, 0, 0, 0)
        mf(MATERIAL_ALPHA, 1.0)
        mf(BACK_MATERIAL_ALPHA, 1.0)
        m(LIGHT_TWO_SIDE_ENABLE, 0)
        m(FRONT_POLYGON_MODE, 0x1B02)
        m(BACK_POLYGON_MODE, 0x1B02)
        m(POINT_PARAMS_ENABLE, 0)
        m(POINT_SMOOTH_ENABLE, 0)
        m(POINT_SIZE, 8)
        m(LINE_WIDTH, 8)
        m(0x1E74, 0)                                          # DOT_RGBMAPPING
        m(SHADE_MODEL, 0x1D01)
        m(FLAT_SHADE_OP, 0)                                   # VERTEX_LAST
        m(SMOOTHING_CONTROL, 0xFFFF0001)                      # SetSmoothingControl(true)
        m(WINDOW_CLIP_TYPE, 0)
        m(WINDOW_CLIP_H, W << 16)
        m(WINDOW_CLIP_V, H << 16)
        self.set_blend(True)
        m(COMBINER_COLOR_ICW, 0, 0, 0, 0)
        m(COMBINER_COLOR_ICW + 0x0C, 0, 0, 0, 0)
        m(COMBINER_ALPHA_ICW, 0, 0, 0, 0)
        m(COMBINER_ALPHA_ICW + 0x0C, 0, 0, 0, 0)
        m(COMBINER_COLOR_OCW, 0, 0, 0, 0)
        m(COMBINER_COLOR_OCW + 0x0C, 0, 0, 0, 0)
        m(COMBINER_ALPHA_OCW, 0, 0, 0, 0)
        m(COMBINER_ALPHA_OCW + 0x0C, 0, 0, 0, 0)
        self.combiner_control(1)
        self.input_color_combiner(0, (SRC_DIFFUSE, False, MAP_UNSIGNED_IDENTITY),
                                  (SRC_ZERO, False, MAP_UNSIGNED_INVERT))
        self.input_alpha_combiner(0, (SRC_DIFFUSE, True, MAP_UNSIGNED_IDENTITY),
                                  (SRC_ZERO, False, MAP_UNSIGNED_INVERT))
        m(COMBINER_COLOR_OCW, DST_R0 << 8)                    # AB discard, CD discard, sum R0
        m(COMBINER_ALPHA_OCW, DST_R0 << 8)
        self.final_combiner0(d=(SRC_R0, False, False))
        self.final_combiner1(g=(SRC_R0, True, False), specular_clamp=True)
        for i in range(4):
            m(TEXTURE_ADDRESS + 0x40 * i, 0x10101)
            m(TEXTURE_CONTROL0 + 0x40 * i, 0x3FFC0)
            m(TEXTURE_FILTER + 0x40 * i, 0x1012000)
        m(FOG_ENABLE, 0)
        mf(FOG_PLANE, 0.0, 0.0, 1.0, 0.0)
        m(FOG_GEN_MODE, 2)                                    # PLANAR
        m(FOG_MODE, 0x2601)                                   # LINEAR
        m(FOG_COLOR, 0xFFFFFFFF)
        m(TEXTURE_MATRIX_ENABLE, 0, 0, 0, 0)
        m(TEXGEN_VIEW_MODEL, 0)
        m(FRONT_FACE, 0x900)                                  # CW
        m(CULL_FACE, 0x405)                                   # BACK
        m(CULL_FACE_ENABLE, 1)
        m(COLOR_MASK, 0x01010101)
        m(DEPTH_TEST_ENABLE, 0)
        m(DEPTH_MASK, 1)
        m(DEPTH_FUNC, 0x201)
        m(STENCIL_TEST_ENABLE, 0)
        m(STENCIL_MASK, 0xFF)
        m(STENCIL_OP_FAIL, 0x1E00)
        m(STENCIL_OP_ZFAIL, 0x1E00)
        m(STENCIL_OP_ZPASS, 0x1E00)
        m(STENCIL_FUNC_REF, 0x7F)
        m(NORMALIZATION_ENABLE, 0)
        mf(WEIGHT4F, 0.0, 0.0, 0.0, 0.0)
        mf(NORMAL3F, 0.0, 0.0, 0.0)
        m(DIFFUSE_COLOR4I, 0)
        m(SPECULAR_COLOR4I, 0)
        for t in (TEXCOORD0_4F, TEXCOORD1_4F, TEXCOORD2_4F, TEXCOORD3_4F):
            mf(t, 0.0, 0.0, 0.0, 0.0)
        m(VERTEX_DATA4UB + 4 * A_BACK_DIFFUSE, 0xFFFFFFFF)
        m(VERTEX_DATA4UB + 4 * A_BACK_SPECULAR, 0)
        spec = (-0.803673, -2.7813, 2.97762, -0.64766, -2.36199, 2.71433)
        for i, v in enumerate(spec):
            mf(SPECULAR_PARAMS + 4 * i, v)
            mf(SPECULAR_PARAMS_BACK + 4 * i, 0.0)
        self.default_viewport_and_matrices()
        self.set_vertex_shader(None)
        m(SHADER_STAGE_PROGRAM, 0)
        m(SHADER_OTHER_STAGE_INPUT, 0)
        # ClearAllVertexAttributeStrideOverrides + the array formats a draw sets (none in use).
        m(VERTEX_DATA_ARRAY_FORMAT, *[0x02] * 16)

    # -- matrices ---------------------------------------------------------------------------
    def default_viewport_and_matrices(self):
        """NV2AState::SetDefaultViewportAndFixedFunctionMatrices (the nxdk default)."""
        self.m(WINDOW_CLIP_H, W << 16)
        self.m(WINDOW_CLIP_V, H << 16)
        zmax = 65535.0 if self.zeta == 'z16' else 16777215.0
        self.mf(VIEWPORT_OFFSET, 320.0, 240.0, 0.0, 0.0)
        self.mf(VIEWPORT_SCALE, 320.0, -240.0, zmax, 0.0)
        proj = identity()
        proj[0][0], proj[3][0] = 640.0, 640.0
        proj[1][1], proj[3][1] = -240.0, 240.0
        proj[2][2], proj[3][2] = zmax, 0.0
        self.set_model_view(identity())
        self.set_projection(proj)

    def xdk_default_viewport_and_matrices(self):
        """NV2AState::SetXDKDefaultViewportAndFixedFunctionMatrices: the XDK's viewport offset and a
        look-at from (0, 0, -7) through a 45 degree D3D perspective (near 1, far 200) and the
        standard D3D viewport for the zeta format."""
        import math
        f = _f32
        self.m(WINDOW_CLIP_H, W << 16)
        self.m(WINDOW_CLIP_V, H << 16)
        self.mf(VIEWPORT_OFFSET, 0.53125, 0.53125, 0.0, 0.0)
        self.mf(VIEWPORT_SCALE, 0.0, -0.0, 0.0, 0.0)
        # CreateD3DLookAtLH(eye (0,0,-7), at 0, up y): identity axes, translation (0, 0, 7).
        mv = identity()
        mv[3][2] = 7.0
        y_scale = f(1.0 / math.tan(f(math.pi * 0.25) * 0.5))
        z_adj = f(200.0 / (200.0 - 1.0))
        proj = [[f(y_scale / f(W / H)), 0.0, 0.0, 0.0], [0.0, y_scale, 0.0, 0.0], [0.0, 0.0, z_adj, 1.0],
                [0.0, 0.0, f(-1.0 * z_adj), 0.0]]
        vp = identity()
        vp[0][0] = vp[3][0] = W * 0.5
        vp[3][1] = H * 0.5
        vp[1][1] = -H * 0.5
        vp[2][2] = self.max_depth()
        vp[3][2] = 0.0
        self.mv = mv
        self.set_model_view(mv)
        self.set_projection([[f(v) for v in row] for row in mat_mul(proj, vp)])

    def set_model_view(self, mv):
        """matrix[row][col], row vectors (XboxMath): pushed transposed, inverse as 4x3."""
        self.mv = mv
        self.m(MODEL_VIEW_MATRIX, *_f(*[mv[c][r] for r in range(4) for c in range(4)]))
        inv = mat_invert(mv)
        # pb_push_4x3_matrix: the first three rows, four columns each.
        self.m(INVERSE_MODEL_VIEW_MATRIX, *_f(*[inv[r][c] for r in range(3) for c in range(4)]))
        self.set_projection(self.proj)

    def set_projection(self, proj):
        self.proj = proj
        comp = mat_mul(self.mv, proj)
        self.composite = comp
        self.m(COMPOSITE_MATRIX, *_f(*[comp[c][r] for r in range(4) for c in range(4)]))

    # -- vertex programs ---------------------------------------------------------------------
    def set_vertex_shader(self, words):
        """NV2AState::SetVertexShaderProgram: None for fixed function."""
        self.program = words
        self.constants = {}
        if words is None:
            self.m(TRANSFORM_EXECUTION_MODE, 0 | 1 << 2)      # FIXED, PRIV
            self.m(TRANSFORM_PROGRAM_CXT_WRITE_EN, 0)
            self.m(TRANSFORM_CONSTANT_LOAD, 0)
            return
        self.m(TRANSFORM_PROGRAM_START, 0)
        self.m(TRANSFORM_EXECUTION_MODE, 2 | 1 << 2)          # PROGRAM, PRIV
        self.m(TRANSFORM_PROGRAM_CXT_WRITE_EN, 0)
        self.m(TRANSFORM_PROGRAM_LOAD, 0)
        for i in range(0, len(words), 4):
            self.m(TRANSFORM_PROGRAM, *words[i:i + 4])

    def uniform(self, slot, *vals, raw=False):
        """VertexShaderProgram::SetUniform*: slot counts from c[96]; uploaded at the next draw."""
        self.constants[slot] = list(vals) if raw else _f(*vals)

    def upload_constants(self):
        if not self.constants:
            return
        first, last = min(self.constants), max(self.constants)
        words = []
        for s in range(first, last + 1):
            words += self.constants.get(s, [0, 0, 0, 0])
        self.m(TRANSFORM_CONSTANT_LOAD, 96 + first)
        for i in range(0, len(words), 16):
            self.m(TRANSFORM_CONSTANT, *words[i:i + 16])

    def set_constant(self, slot, x, y, z, w):
        """A raw constant write (CONSTANT_LOAD slot, then four words)."""
        self.m(TRANSFORM_CONSTANT_LOAD, slot)
        self.m(TRANSFORM_CONSTANT, x, y, z, w)

    # -- combiners ---------------------------------------------------------------------------
    def combiner_control(self, n, same_factor0=False, same_factor1=False, mux_msb=False):
        v = n
        if mux_msb:
            v |= 1 << 8
        if not same_factor0:
            v |= 1 << 12
        if not same_factor1:
            v |= 1 << 16
        self.m(COMBINER_CONTROL, v)

    @staticmethod
    def _icw(*chans):
        out = 0
        for i, ch in enumerate((list(chans) + [(SRC_ZERO, False, 0)] * 4)[:4]):
            src, alpha, mapping = ch
            out |= (src + (int(alpha) << 4) + (mapping << 5)) << (24 - 8 * i)
        return out

    def input_color_combiner(self, stage, *chans):
        self.m(COMBINER_COLOR_ICW + 4 * stage, self._icw(*chans))

    def input_alpha_combiner(self, stage, *chans):
        self.m(COMBINER_ALPHA_ICW + 4 * stage, self._icw(*chans))

    def final_combiner0(self, a=(SRC_ZERO, False, False), b=(SRC_ZERO, False, False),
                        c=(SRC_ZERO, False, False), d=(SRC_ZERO, False, False)):
        v = 0
        for i, (src, alpha, inv) in enumerate((a, b, c, d)):
            v |= (src + (int(alpha) << 4) + (int(inv) << 5)) << (24 - 8 * i)
        self.m(COMBINER_SPECULAR_FOG_CW0, v)

    def final_combiner0_just(self, src, alpha=False, invert=False):
        """SetFinalCombiner0Just: out = src (A zero, B zero, C zero, D src)."""
        self.final_combiner0(d=(src, alpha, invert))

    def final_combiner1(self, e=(SRC_ZERO, False, False), f=(SRC_ZERO, False, False),
                        g=(SRC_ZERO, False, False), invert_r0=False, invert_v1=False,
                        specular_clamp=False):
        v = 0
        for i, (src, alpha, inv) in enumerate((e, f, g)):
            v |= (src + (int(alpha) << 4) + (int(inv) << 5)) << (24 - 8 * i)
        if invert_r0:
            v += 1 << 5
        if invert_v1:
            v += 1 << 6
        if specular_clamp:
            v += 1 << 7
        self.m(COMBINER_SPECULAR_FOG_CW1, v)

    def final_combiner1_just(self, src, alpha=False, invert=False):
        """SetFinalCombiner1Just: alpha = src (G)."""
        self.final_combiner1(g=(src, alpha, invert))

    def set_blend(self, enable=True, func=0x8006, sfactor=0x302, dfactor=0x303):
        self.m(BLEND_ENABLE, int(enable))
        if enable:
            self.m(BLEND_EQUATION, func)
            self.m(BLEND_SFACTOR, sfactor)
            self.m(BLEND_DFACTOR, dfactor)

    # -- immediate-mode vertices -------------------------------------------------------------
    def begin(self, prim):
        """NV2AState::Begin: no constant upload (only PrepareDraw and the Draw* calls do that)."""
        self.m(BEGIN_END, prim)

    def end(self):
        self.m(BEGIN_END, 0)

    def set_vertex(self, x, y, z, w=None):
        if w is None:
            self.mf(VERTEX3F, x, y, z)
        else:
            self.mf(VERTEX4F, x, y, z, w)

    def set_diffuse(self, c):
        """SetDiffuse(uint32 ARGB)."""
        self.m(DIFFUSE_COLOR4I, c)

    def set_diffuse_f(self, r, g, b, a=1.0):
        self.mf(DIFFUSE_COLOR4F, r, g, b, a)

    def set_specular(self, c):
        self.m(SPECULAR_COLOR4I, c)

    def set_fog_coord(self, f):
        self.mf(FOG_COORD, f)

    def set_texcoord(self, stage, s, t, p=0.0, q=1.0):
        self.mf((TEXCOORD0_4F, TEXCOORD1_4F, TEXCOORD2_4F, TEXCOORD3_4F)[stage], s, t, p, q)

    def set_normal(self, x, y, z):
        self.mf(NORMAL3F, x, y, z)

    def set_texcoord0_2f(self, u, v):
        self.mf(TEXCOORD0_2F, u, v)

    def set_specular_f(self, r, g, b, a=1.0):
        self.mf(SPECULAR_COLOR4F, r, g, b, a)

    # -- vertex buffers ----------------------------------------------------------------------
    # pbkitplusplus's VertexBuffer: one Vertex struct a vertex, 13 float4 fields in attribute
    # order, 208 bytes; DrawArrays points each enabled attribute into it with that stride.
    VERTEX_FIELDS = ('pos', 'weight', 'normal', 'diffuse', 'specular', 'fog', 'point_size',
                     'back_diffuse', 'back_specular', 'tex0', 'tex1', 'tex2', 'tex3')
    DEFAULT_COUNTS = {'pos': 3, 'weight': 1, 'normal': 3, 'diffuse': 4, 'specular': 4, 'fog': 1,
                      'point_size': 1, 'back_diffuse': 4, 'back_specular': 4, 'tex0': 2, 'tex1': 2,
                      'tex2': 2, 'tex3': 2}

    def draw_arrays(self, verts, fields, prim=TRIANGLES, counts=None):
        """NV2AState::DrawArrays: verts are dicts of field -> up to 4 floats; fields the enabled
        attributes (the others get an empty array format)."""
        self.upload_constants()
        counts = dict(self.DEFAULT_COUNTS, **(counts or {}))
        data = bytearray()
        for v in verts:
            for fld in self.VERTEX_FIELDS:
                vals = list(v.get(fld, ())) + [0.0] * 4
                data += struct.pack('<4f', *vals[:4])
        base = self.next_blob
        self.blobs.append((base, bytes(data)))
        self.next_blob = (base + len(data) + 0xFFF) & ~0xFFF
        self.m(BREAK_VERTEX_BUFFER_CACHE, 0)
        for i, fld in enumerate(self.VERTEX_FIELDS):
            if fld in fields:
                self.m(VERTEX_DATA_ARRAY_FORMAT + 4 * i, 2 | counts[fld] << 4 | 208 << 8)
                self.m(VERTEX_DATA_ARRAY_OFFSET + 4 * i, (base + 16 * i) & 0x03FFFFFF)
            else:
                self.m(VERTEX_DATA_ARRAY_FORMAT + 4 * i, 2)
        for i in (13, 14, 15):
            self.m(VERTEX_DATA_ARRAY_FORMAT + 4 * i, 2)
        self.m(BEGIN_END, prim)
        start = 0
        while start < len(verts):
            n = min(255, len(verts) - start)
            self.m(DRAW_ARRAYS, (n - 1) << 24 | start)
            start += n
        self.m(BEGIN_END, 0)


    # -- textures ----------------------------------------------------------------------------
    def add_blob(self, data):
        """Memory for the capture (vertex buffers, textures): its physical offset, page aligned."""
        base = self.next_blob
        self.blobs.append((base, bytes(data)))
        self.next_blob = (base + len(data) + 0xFFF) & ~0xFFF
        return base

    def texture_stage(self, n, offset, fmt=0x06, size=(1, 1, 1), dims=2, cube=False,
                      border_from_color=True, levels=1, wrap=(3, 3, 3), filt=0x1012000,
                      border_color=0, lod=(0, 4095), image=(512, 512), cylwrap=(0, 0, 0, 0), aniso=1):
        """TextureStage::Commit for an enabled stage: size is (u, v, p) in texels (powers of two),
        dims GetDimensionality, wrap the U/V/P WrapModes, filt the FILTER word (SetFilter), image
        the stage's image dimensions (pitch and IMAGE_RECT, unused by swizzled formats), cylwrap
        the U/V/P/Q cylinder-wrap flags (SET_TEXTURE_ADDRESS bits 4, 12, 20, 24), aniso
        SetAnisotropy's 1, 2, 4 or 8 (SET_TEXTURE_CONTROL0 bits 5:4, its log2)."""
        def log2(v):
            return v.bit_length() - 1
        b = 0x40 * n
        self.m(TEXTURE_OFFSET + b, offset & 0x03FFFFFF)
        self.m(TEXTURE_CONTROL0 + b, 1 << 30 | lod[0] << 18 | lod[1] << 6 | log2(aniso) << 4)
        self.m(TEXTURE_FORMAT + b, 1 | int(cube) << 2 | int(border_from_color) << 3 | dims << 4
               | fmt << 8 | levels << 16 | log2(size[0]) << 20 | log2(size[1]) << 24
               | (log2(size[2]) << 28 if dims > 2 else 0))
        self.m(TEXTURE_CONTROL1 + b, (4 * image[0]) << 16)
        self.m(TEXTURE_IMAGE_RECT + b, image[0] << 16 | image[1])
        self.m(TEXTURE_ADDRESS + b, wrap[0] | wrap[1] << 8 | wrap[2] << 16 | int(cylwrap[0]) << 4
               | int(cylwrap[1]) << 12 | int(cylwrap[2]) << 20 | int(cylwrap[3]) << 24)
        self.m(TEXTURE_FILTER + b, filt)
        self.m(TEXTURE_PALETTE + b, 0)
        self.m(TEXTURE_BORDER_COLOR + b, border_color)
        self.mf(TEXTURE_BORDER_COLOR + b + 4, 0.0, 0.0, 0.0, 0.0)     # BUMP_ENV_MAT
        self.mf(TEXTURE_BORDER_COLOR + b + 0x14, 0.0)                 # BUMP_ENV_SCALE
        self.mf(TEXTURE_BORDER_COLOR + b + 0x18, 0.0)                 # BUMP_ENV_OFFSET
        self.m(TEXTURE_MATRIX_ENABLE + 4 * n, 0)
        self.m(TEXGEN_S + 16 * n, 0, 0, 0, 0)

    def texture_stage_off(self, n):
        self.m(TEXTURE_CONTROL0 + 0x40 * n, 0)

    def shader_stage_program(self, *modes):
        v = 0
        for i, md in enumerate(modes):
            v |= md << (5 * i)
        self.m(SHADER_STAGE_PROGRAM, v)


def tex_filter(min_f=1, mag_f=1, kernel=1, bias=0):
    """TextureStage::SetFilter: MIN_BOX_LOD0 1 .. MIN_TENT_TENT_LOD 6, MAG_BOX_LOD0 1, TENT 2."""
    return (bias & 0x1FFF) | kernel << 13 | min_f << 16 | mag_f << 24


WRAP_REPEAT, WRAP_MIRROR, WRAP_CLAMP_TO_EDGE, WRAP_BORDER, WRAP_CLAMP_TO_EDGE_OGL = range(1, 6)
STAGE_NONE, STAGE_2D_PROJECTIVE, STAGE_3D_PROJECTIVE, STAGE_CUBE_MAP = 0, 1, 2, 3


def swizzle(texels, w, h, d=1):
    """xbox-swizzle's swizzle_box / swizzle_rect for 32-bit texels: texels in linear order (slice,
    row, column), the Z-order bytes back (u, v and p bits interleaved while each axis lasts)."""
    out = [0] * (w * h * d)
    for z in range(d):
        for y in range(h):
            for x in range(w):
                bit, pos, xx, yy, zz, ww, hh, dd = 1, 0, x, y, z, w, h, d
                while ww > 1 or hh > 1 or dd > 1:
                    if ww > 1:
                        pos |= bit if xx & 1 else 0
                        xx >>= 1
                        bit <<= 1
                        ww >>= 1
                    if hh > 1:
                        pos |= bit if yy & 1 else 0
                        yy >>= 1
                        bit <<= 1
                        hh >>= 1
                    if dd > 1:
                        pos |= bit if zz & 1 else 0
                        zz >>= 1
                        bit <<= 1
                        dd >>= 1
                out[pos] = texels[(z * h + y) * w + x]
    return struct.pack('<%dI' % len(out), *out)


def rgba_checkerboard(buf, pitch, x0, y0, w, h, first=0xFF00FFFF, second=0xFF000000, size=8):
    """GenerateRGBACheckerboard (pbkitplusplus texture_generator.cpp) into buf, pitch in texels."""
    odd, even = first, second
    for y in range(h):
        if not y % size:
            odd, even = even, odd
        for x in range(w):
            buf[(y0 + y) * pitch + x0 + x] = odd if (x // size) & 1 else even


def colored_checkerboard(buf, pitch, x0, y0, w, h, colors, size=8):
    """GenerateColoredCheckerboard."""
    row = 0
    for y in range(h):
        if y and not y % size:
            row = (row + 1) % len(colors)
        idx = row
        for x in range(w):
            if x and not x % size:
                idx = (idx + 1) % len(colors)
            buf[(y0 + y) * pitch + x0 + x] = colors[idx]


def bitri(left, top, right, bottom, z=0.0, diffuse=(1.0, 1.0, 1.0, 1.0), specular=(1.0, 1.0, 1.0, 1.0)):
    """VertexBuffer::DefineBiTri: TL TR BR, TL BR BL (clockwise on screen), tex (0,0)..(1,1)."""
    def v(x, y, u, t):
        return {'pos': (x, y, z, 1.0), 'diffuse': diffuse, 'specular': specular,
                'normal': (0.0, 0.0, 1.0), 'tex0': (u, t), 'tex1': (u, t), 'tex2': (u, t), 'tex3': (u, t)}
    tl, tr, br, bl = v(left, top, 0, 0), v(right, top, 1, 0), v(right, bottom, 1, 1), v(left, bottom, 0, 1)
    return [tl, tr, br, tl, br, bl]


def perspective_shader_constants(host, fov_y, near, far, eye=(0.0, 0.0, -7.0), at=(0.0, 0.0, 0.0),
                                 z_max=None, d3d_viewport=True):
    """PerspectiveVertexShader (pbkitplusplus) after LookAt(eye, at), as ProjectionVertexShader::
    OnLoadConstants uploads it with SetTransposeOnUpload: model c[96], view c[100], projection x
    viewport c[104], the camera c[108], zero c[109], (-1, -0.5, 0.5, 1) c[110]. Float32 steps as
    the program computes them."""
    import math
    f = _f32
    zmax = host.max_depth() if z_max is None else z_max
    d = [at[i] - eye[i] for i in range(3)]
    n = math.sqrt(sum(c * c for c in d))
    z = [f(c / n) for c in d]
    up = (0.0, 1.0, 0.0)
    x = [up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]]
    n = math.sqrt(sum(c * c for c in x))
    x = [f(c / n) for c in x]
    y = [z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]]
    n = math.sqrt(sum(c * c for c in y))
    y = [f(c / n) for c in y]
    view = [[x[0], y[0], z[0], 0.0], [x[1], y[1], z[1], 0.0], [x[2], y[2], z[2], 0.0],
            [-sum(a * b for a, b in zip(x, eye)), -sum(a * b for a, b in zip(y, eye)),
             -sum(a * b for a, b in zip(z, eye)), 1.0]]
    aspect = f(W / H)
    y_scale = f(1.0 / math.tan(f(fov_y) * 0.5))
    fod = f(far / (far - near))
    proj = [[f(y_scale / aspect), 0.0, 0.0, 0.0], [0.0, y_scale, 0.0, 0.0], [0.0, 0.0, fod, 1.0],
            [0.0, 0.0, f(-near * fod), 0.0]]
    vp = identity()
    vp[0][0] = vp[3][0] = W * 0.5
    vp[3][1] = H * 0.5
    vp[1][1] = -H * 0.5
    if d3d_viewport:                       # CreateD3DViewport(w, h, zmax, 0, 1)
        vp[2][2], vp[3][2] = zmax, 0.0
    else:                                  # CalculateViewportMatrix, z_min 0
        vp[2][2], vp[3][2] = zmax * 0.5, zmax * 0.5
    pv = mat_mul(proj, vp)
    slot = 0
    for mtx in (identity(), view, pv):
        for r in range(4):                 # transposed on upload: column r as a row
            host.uniform(slot, *[mtx[c][r] for c in range(4)])
            slot += 1
    host.uniform(slot, eye[0], eye[1], eye[2], 1.0)
    host.uniform(slot + 1, 0.0, 0.0, 0.0, 0.0)
    host.uniform(slot + 2, -1.0, -0.5, 0.5, 1.0)
    return pv, view
