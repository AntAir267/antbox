# Hardware goldens: where they come from

`golden/` holds the frames copied unchanged from
[abaire/nxdk_pgraph_tests_golden_results](https://github.com/abaire/nxdk_pgraph_tests_golden_results)
at commit 5325854dcbaa9b251dc53a28433c7f6e08d76bdc (fetched 2026-12-01), `results/<Suite>/<name>.png`, same paths here.
Licence: CC0 1.0 Universal (the repository's LICENSE); captured by abaire on XBOX 1.0 hardware.

## The first 13 (2026-12-01): scenes.py

Stencil_func, Window_clip, Front_face. When these were added the program that drew them
(abaire/nxdk_pgraph_tests) had no stated licence, so it was not read: those scenes
(tools/hw_goldens/scenes.py) are AntBox's own, written from the file names and the pixels of the
frames, with the NV2A semantics they rely on checked in xemu (cited in scenes.py).

## The other 192 (2026-12-08): pgraph_scenes.py

The maintainer decided on 2026-12-08 that code or data whose licence is missing or unclear may be used with
credit, and removed on request. The program also carries an MIT licence now
(nxdk_pgraph_tests commit 889419b043ed3eeee47f9fa31fc9f52433e4ec28, LICENSE copied to
tools/hw_goldens/pgraph_tests/LICENSE; its libraries pbkitplusplus and xbox_math3d are MIT too).
So these scenes are ported from its sources:

- tools/hw_goldens/pgraph_tests/shaders/: the tests' vertex-shader sources (.vsh), copied
  unchanged by tools/hw_goldens/import_pgraph.py, which also extracts
  vertex_shader_exceptional_value_tests_generated.cpp's tables into
  pgraph_tests/vsh_exceptional.json.
- tools/hw_goldens/pgraph.py: NV2AState / TestSuite set-up and draw helpers, rewritten in Python
  from pbkitplusplus and nxdk_pgraph_tests.
- tools/hw_goldens/vsh.py: an assembler for those .vsh sources, checked against
  abaire/nv2a_vsh_cpu's disassembler tests (Unlicense) in test_vsh.py.
- tools/hw_goldens/pgraph_scenes.py: the scenes, one builder per ported test function:
  Vertex_shader_exceptional_{MAC,MOV,ILU,paths}, Vertex_shader_rounding_tests
  (AdjacentGeometry), Vertex_shader_independence_tests, Edge_flag, Stipple_tests, Fog, Fog_vsh,
  Fog_inf_coord, ZMinMaxControl (Ctrl_*), Shade_model (Prog_*).

Added on branch texfix (2026-12-08), the same way: Texture_border (2D_BorderTex_SZ,
3D_BorderTex_SZ_* and Cube_BorderTex_SZ_*, texture_border_tests.cpp) and Texture_cubemap
CubemapZeroVectorFilters (texture_cubemap_tests.cpp), 17 frames; their textures are generated as
pbkitplusplus's texture_generator.cpp and xbox-swizzle do (pgraph.py rgba_checkerboard,
colored_checkerboard, swizzle).

Credit: test scenes, shaders and hardware frames by Erik Abair (abaire) and the
nxdk_pgraph_tests contributors, https://github.com/abaire/nxdk_pgraph_tests (MIT) and
https://github.com/abaire/nxdk_pgraph_tests_golden_results (CC0). Removed on request.

Copy only the goldens a scene uses; keep the set small.

## Line_width, 7 more (2026-12-08, branch rasterfix): pgraph_scenes.py line_width

Line_width/Line_0000.0, 0000.4, 0001.0, 0003.0, 0008.0, 0016.0, 0064.0 from the same commit. The
scene is written from the frames, not the test's source (not at hand): the Edge_flag drawing in
polygon mode LINE on the Stipple background with SET_LINE_WIDTH set; it reproduces the width-1
frame pixel for pixel. Same credit as above.

## Fog_gen, Fog_param, Fog_exceptional_value, Fog_eye_space_W, Fog_planar_vsh: 252 more (2026-12-08, branch fogsuites)

Fog_gen (60), Fog_param (54), Fog_exceptional_value (96), Fog_eye_space_W (36) and Fog_planar_vsh
(6) from the same commit, the whole of each suite. The test sources were not on disk and are not
cloned: the scenes (pgraph_scenes.py fog_gen, fog_param, fog_zero_bias, fog_exc, fog_exc_params,
fog_eye_w, fog_planar_zero, fog_planar_sweep) were written from descriptions of fog_gen_tests.cpp,
fog_param_tests.cpp, fog_exceptional_value_tests.cpp, fog_eye_space_w_tests.cpp and fog_tests.cpp
(FogPlanarVertexShaderTests), pbkitplusplus's perspective_vertex_shader.h defaults (and
pbkitplusplus / xbox_math3d's UnprojectPoint, pgraph.py unproject) read with WebFetch on
github.com, call by call with their constants. Two shaders the suites load are AntBox's own
rewrites from those descriptions, not copies:
projection_vertex_shader_no_lighting_explicit_fog.vsh (oFog = c[120]) and
projection_vertex_shader_no_lighting_rcp_fog.vsh (oFog = 1 / c[120]), both
projection_vertex_shader_no_lighting.vsh with the fog line changed. Not ported:
FogExceptionalValueTests' FogQuant-linear and InfNaNMul-fog_x (newer than this golden commit;
they read pixels back). Same credit as above.

## Point_size (18) and Lighting_Two_Sided (1), 2026-12-08, branch fogsuites

Point_size/PointSmooth{On,Off}_{01,04,08,16}_{FF,VS} and LargestPointSize_{FF,VS}, and
Lighting_Two_Sided/TwoSidedVertexShader, from the same commit, the same way (pgraph_scenes.py
point_size_grid, point_size_largest, lighting_two_sided_vsh, from descriptions of
point_size_tests.cpp and lighting_two_sided_tests.cpp). Same credit as above.

## Lighting_Two_Sided (3 more) and Point_size (4 more), 2026-12-09, branch gpufeat

Lighting_Two_Sided/TwoSidedLighting, BackMaterialSource, BackMaterialSourceAlpha and
Point_size/SmallestPointSize_FF, SmallestPointSize_VS, VSPointSize, InsideBeginEnd from the same
commit. pgraph_scenes.py lighting_two_sided, back_material_source, back_material_source_alpha
(lighting_two_sided_vsh now shares their set-up), point_size_smallest, point_size_vs,
point_size_inside_begin_end, ported from lighting_two_sided_tests.cpp and point_size_tests.cpp
(nxdk_pgraph_tests 889419b0, MIT) and pbkitplusplus's nv2astate.cpp (SetScreenVertex,
SetBackDiffuse, SetPointSize), nxdk_ext.h (NV097_SET_SCENE_AMBIENT_COLOR_BACK 0x17A0,
NV097_SET_MATERIAL_EMISSION_BACK 0x17B0) and xbox_math3d's UnprojectPoint (MIT), read with gh.
pgraph_tests/shaders/passthrough_diffuse_from_point_size_mul_const.vsh is the test's own shader,
copied unchanged. Same credit as above.

## Fog_coord_vec4 (40), 2026-12-08, branch sweep-gfx

Fog_coord_vec4/<mask>-<x>_<y>_<z>_<w> from the same commit, all but CoordNotSet (the carry-over
from earlier draws, not ported). pgraph_scenes.py fog_vec4, from fog_tests.cpp's
FogVec4CoordTests (read with WebFetch on github.com: green fog, SET_FOG_PARAMS 1, 1, 0, linear,
background 0xFF303030, the Fog triangles) and its fog_vec4_*.vsh shaders (fog_vec4_w_x.vsh and
fog_vec4_yzw.vsh read: the Fog_vsh transform, then "mov oFog.<mask>, #fog_value.<mask>", one
instruction per component for the underscore names); the scene builds the shader text itself.
Same credit as above.

## Texture_perspective_enable (2) and TextureWrapMode (1), 2026-12-09, branch run17-gfx

Texture_perspective_enable/TexPerspective_Untextured, _Textured and
TextureWrapMode/CylinderWrapping from the same commit. pgraph_scenes.py tex_perspective and
cylinder_wrapping, ported from texture_perspective_enable_tests.cpp and texture_wrap_mode_tests.cpp
(nxdk_pgraph_tests 889419b0, MIT) and pbkitplusplus e24f3335's texture_generator.cpp
(GenerateRGBRadialGradient, MIT), read with gh. The texpersp_*_Off scenes compare the left half
only (compare.py region): bit 20 clear. Same credit as above.

## Logic_op (18), 2026-12-10, branch run23-checks

Logic_op/Op_<op> (the 16 ops), BlendPrecedence and NoopDepthStencil from
abaire/nxdk_pgraph_tests_golden_results commit b7fae951c7cca317e286ee7f1d4c7e083bab2fde (the suite
came after the commit above; CC0, XBOX 1.0 hardware), copied unchanged. pgraph_scenes.py logic_op,
logic_blend_precedence, logic_noop_depth_stencil, ported from logic_op_tests.cpp (nxdk_pgraph_tests
master, MIT) and pbkitplusplus's nv2astate.h/.cpp (DrawScreenQuad, SetScreenVertex, SetDiffuse,
SetColorMask, SetBlend; MIT), read with gh. NoopDepthStencil's PGRAPH 0x880 write (colour/zeta limit
errors off) is a register poke, not a method, and is left out. Same credit as above.

## Surface_as_vertex_array (7), Degenerate_begin_end (1), Depth_function (1), Blend_surface (16), Texgen (4), 2026-12-14, branch sw-render

Surface_as_vertex_array/{LinearDiffuseArray, SwizzledDiffuseArray, MultiStream, DynamicUpdateLoop,
RenderOverConsumedVertexArrayDirect, SameSurfaceTwoStreams, ImageBlitOverVertexArray},
Degenerate_begin_end/BeginWithoutEnd, Depth_function/DepthFunc and Blend_surface/DstAlpha_<fmt> and
1-DstAlpha_<fmt> (the eight colour formats) and Texgen/{SphereMap, ReflectionMap}{,_InfiniteViewer}
from the golden commit at the top (5325854), copied unchanged. tools/hw_goldens/render_scenes.py ports
them from nxdk_pgraph_tests 400ac7a0 (MIT): surface_as_vertex_array_tests.cpp,
degenerate_begin_end_tests.cpp, depth_function_tests.cpp, blend_surface_tests.cpp and
texgen_tests.cpp, with pbkitplusplus cdbd10de's nv2astate.cpp (render-to-surface set-up) and
texture_generator.cpp (GenerateSurface; MIT), read with gh. Same credit as above.

## Color_space_convert (10), 2026-12-21, branch dec-yuv

Color_space_convert/{Diffuse_OffVsOn, YUY2_OffVsOn, UYVY_OffVsOn, BreakdownCombiner_YUY2,
BreakdownCombiner_UYVY, Stage1_YUV_WithStage0_RGB, YUY2_FilterPreConvert, YUV_MacropixelLuma,
PipelineOrder_FogBlendAlpha, FullRangeCrYCb} from abaire/nxdk_pgraph_tests_golden_results at
commit 91ff0b66d25e571989e6ef43ada23cb128653aec (CC0-1.0; downloaded
2026-12-21, each file's git blob hash checked), copied unchanged: newer than the commit at the top,
which predates the test. tools/hw_goldens/pgraph_scenes.py (csc_*) ports them from nxdk_pgraph_tests
d1206d2 (MIT) color_space_convert_tests.cpp, from the local mirror. Same credit as above.

## Texture_anisotropy (4) and W_buffering (16), 2026-12-21, branch s3-gfx

Texture_anisotropy/Anisotropy-{1,2,4,8} and W_buffering/WBuf24D_{FloorQuad,RoofQuad,WallQuad,TriH}_
V1_ZB{0,1}_ZS{0,1}_ZB.png from the golden commit at the top (5325854), copied unchanged from the
local copy. The _ZB images are the zeta surface's dwords as RGBA (compare.py compare_zeta).
tools/hw_goldens/filter_scenes.py ports them from nxdk_pgraph_tests 4996137 (MIT):
texture_anisotropy_tests.cpp (Test) and wbuf_tests.cpp (Test, CreateGeometryTests), from the local
mirror; SET_CLIP_MAX is 16777215 there, not 16 times it. The tests' newer frames (AnisoTaps-*,
OffsetRef_*, OffsetSetup_*) are not on disk; what their descriptions say of the console is cited
where it is used. Same credit as above.
