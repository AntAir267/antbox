# nv2a_backend_smoke - a GPU render backend of the pushbuffer executor
# against the CPU rasteriser, on a POSIX host. Feeds nv2a_pb_exec_method() a
# hand-written method stream (surface, clear, quads, flip) once per backend
# and compares the presented frames within the golden limits. The backend is
# RECOMP_SMOKE_BACKEND (default metal); exit 77 (skipped) when the host has
# none. RECOMP_SMOKE_DUMP=<prefix> writes the frames as BMPs.
# With the argument vshhw (Vulkan): the vertex-program hardware records
# (tests/nv2a_vsh/hw) through the backends' GLSL on this GPU (vsh_hw_gpu.c);
# "vshhw -v" lists each mismatch.
#   cmake --build <build> --target nv2a_backend_smoke

add_executable(nv2a_backend_smoke smoke.c)
target_link_libraries(nv2a_backend_smoke PRIVATE xboxrecomp)
target_include_directories(nv2a_backend_smoke PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel)
if(XBOXRECOMP_HAVE_VULKAN)
    target_sources(nv2a_backend_smoke PRIVATE vsh_hw_gpu.c)
    target_include_directories(nv2a_backend_smoke PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/../nv2a_vsh/hw)
    if(XR_VK_DYN_H)
        # Vulkan through the runtime's pointers, as the backend (vk_dyn.h).
        set_source_files_properties(vsh_hw_gpu.c PROPERTIES
            COMPILE_OPTIONS "-include;${XR_VK_DYN_H}")
    endif()
endif()
if(XBOXRECOMP_HAVE_VULKAN AND UNIX AND NOT APPLE)
    # The window's back slot, with stand-ins for the window (winslot.c).
    target_sources(nv2a_backend_smoke PRIVATE winslot.c)
    target_compile_definitions(nv2a_backend_smoke PRIVATE SMOKE_WINSLOT=1)
    set_source_files_properties(winslot.c PROPERTIES COMPILE_OPTIONS "-include;${XR_VK_DYN_H}")
    foreach(f Running Vulkan BackTexture PublishTexture DropTexture)
        target_link_options(nv2a_backend_smoke PRIVATE "-Wl,--wrap=xbox_FramebufferWindow${f}")
    endforeach()
endif()
enable_testing()
add_test(NAME nv2a_backend_smoke COMMAND nv2a_backend_smoke)
add_test(NAME nv2a_backend_smoke_guard COMMAND nv2a_backend_smoke guard)
add_test(NAME nv2a_backend_smoke_noalias COMMAND nv2a_backend_smoke noalias)
add_test(NAME nv2a_backend_smoke_hdrswitch COMMAND nv2a_backend_smoke hdrswitch)
add_test(NAME nv2a_backend_smoke_dxt COMMAND nv2a_backend_smoke dxt)
add_test(NAME nv2a_backend_smoke_volume COMMAND nv2a_backend_smoke volume)
add_test(NAME nv2a_backend_smoke_cube2d COMMAND nv2a_backend_smoke cube2d)
# 16-bit back buffers (X1R5G5B5, R5G6B5) in guest memory and through the
# RECOMP_FB_DUMP writer: cpu, the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_fmt16 COMMAND nv2a_backend_smoke fmt16)
# State carried between draws (oFog; float depth; edge flag), cpu, the
# backend and the native renderer.
add_test(NAME nv2a_backend_smoke_vstate COMMAND nv2a_backend_smoke vstate)
# The named immediate-mode attribute methods (SET_DIFFUSE_COLOR*, TEXCOORDn_*):
# cpu, the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_immattr COMMAND nv2a_backend_smoke immattr)
add_test(NAME nv2a_backend_smoke_texshader COMMAND nv2a_backend_smoke texshader)
add_test(NAME nv2a_backend_smoke_signed COMMAND nv2a_backend_smoke signed)
add_test(NAME nv2a_backend_smoke_border COMMAND nv2a_backend_smoke border)
# Polygon line and point modes, the edge flag, flat shading's provoking
# vertex: cpu, the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_polymode COMMAND nv2a_backend_smoke polymode)
add_test(NAME nv2a_backend_smoke_raster COMMAND nv2a_backend_smoke raster)
add_test(NAME nv2a_backend_smoke_flat COMMAND nv2a_backend_smoke flat)
# The 2026-12-13 sweep's renderer batch (ANTBOX.md "Sweep 2026-12-13 batch 2:
# renderer"): cpu, the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_rbatch COMMAND nv2a_backend_smoke rbatch)
# Depth seeded from the zeta surface's guest bytes, and reseeded when the
# title rewrites them: cpu, the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_zseed COMMAND nv2a_backend_smoke zseed)
# The same with the contiguous window aliasing RAM (RECOMP_DEBUG=mem_alias):
# a colour pass in the window is the zeta's depth, seeded on the card by
# Vulkan, whose conversion is checked on all 2^24 depths first.
add_test(NAME nv2a_backend_smoke_zseed_alias COMMAND nv2a_backend_smoke zseed)
set_tests_properties(nv2a_backend_smoke_zseed_alias PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "RECOMP_DEBUG=mem_alias=1,zseed_gpu=check"
    FAIL_REGULAR_EXPRESSION "MISMATCH|could not be checked")
# A zeta the arena handed out read in RAM at its low 27 bits, as before (zeta_window=0).
add_test(NAME nv2a_backend_smoke_zseed_zwin0 COMMAND nv2a_backend_smoke zseed)
set_tests_properties(nv2a_backend_smoke_zseed_zwin0 PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "RECOMP_DEBUG=zeta_window=0"
    FAIL_REGULAR_EXPRESSION "MISMATCH|could not be checked")
# A colour target and a depth buffer over the same bytes go back to guest memory
# in the order they were drawn: the backend and the native renderer.
add_test(NAME nv2a_backend_smoke_wborder COMMAND nv2a_backend_smoke wborder)
set_tests_properties(nv2a_backend_smoke_wborder PROPERTIES SKIP_RETURN_CODE 77)
# RECOMP_DEBUG=wbuf_earlyz off against on, the GPU renderers (differences
# reported, not failed on).
add_test(NAME nv2a_backend_smoke_wbuf COMMAND nv2a_backend_smoke wbuf)
set_tests_properties(nv2a_backend_smoke nv2a_backend_smoke_guard nv2a_backend_smoke_noalias
    nv2a_backend_smoke_hdrswitch nv2a_backend_smoke_dxt nv2a_backend_smoke_volume
    nv2a_backend_smoke_cube2d nv2a_backend_smoke_fmt16 nv2a_backend_smoke_vstate nv2a_backend_smoke_texshader
    nv2a_backend_smoke_signed nv2a_backend_smoke_border nv2a_backend_smoke_polymode
    nv2a_backend_smoke_flat nv2a_backend_smoke_immattr nv2a_backend_smoke_raster
    nv2a_backend_smoke_zseed nv2a_backend_smoke_wbuf nv2a_backend_smoke_rbatch
    PROPERTIES SKIP_RETURN_CODE 77)
if(XBOXRECOMP_HAVE_VULKAN)
    add_test(NAME nv2a_backend_smoke_vshhw COMMAND nv2a_backend_smoke vshhw)
    set_tests_properties(nv2a_backend_smoke_vshhw PROPERTIES SKIP_RETURN_CODE 77)
    # Render-to-texture image layouts (vklayout_case), the backend and the
    # native renderer under VK_LAYER_KHRONOS_validation when it is installed:
    # any VUID it prints fails the test.
    add_test(NAME nv2a_backend_smoke_vklayout COMMAND nv2a_backend_smoke vklayout)
    set_tests_properties(nv2a_backend_smoke_vklayout PROPERTIES SKIP_RETURN_CODE 77
        ENVIRONMENT "RECOMP_DEBUG=vk_validation" FAIL_REGULAR_EXPRESSION "VUID-")
    # What a surface takes from guest memory and gives back (surfmem.h). The
    # depth seeds go through the CPU, whose staging and read-back it tests.
    add_test(NAME nv2a_backend_smoke_surfmem COMMAND nv2a_backend_smoke surfmem)
    set_tests_properties(nv2a_backend_smoke_surfmem PROPERTIES SKIP_RETURN_CODE 77
        ENVIRONMENT "RECOMP_DEBUG=vk_validation,zseed_gpu=0" FAIL_REGULAR_EXPRESSION "VUID-")
    add_test(NAME nv2a_backend_smoke_surfhdr COMMAND nv2a_backend_smoke surfhdr)
    set_tests_properties(nv2a_backend_smoke_surfhdr PROPERTIES SKIP_RETURN_CODE 77
        ENVIRONMENT "RECOMP_DEBUG=vk_validation" FAIL_REGULAR_EXPRESSION "VUID-")
endif()
if(XBOXRECOMP_HAVE_VULKAN AND UNIX AND NOT APPLE)
    # Every window slot taken is published or given back, both renderers; with
    # HDR, the title's gamma ramp in the 10-bit frame.
    add_test(NAME nv2a_backend_smoke_winslot COMMAND nv2a_backend_smoke winslot)
    add_test(NAME nv2a_backend_smoke_winslot_hdr COMMAND nv2a_backend_smoke winslot hdr)
    set_tests_properties(nv2a_backend_smoke_winslot nv2a_backend_smoke_winslot_hdr
        PROPERTIES SKIP_RETURN_CODE 77)
endif()
# The Vulkan column (MoltenVK on macOS, RADV on the Steam Deck).
if(XBOXRECOMP_HAVE_VULKAN AND APPLE)
    add_test(NAME nv2a_backend_smoke_vulkan COMMAND nv2a_backend_smoke)
    add_test(NAME nv2a_backend_smoke_vulkan_noalias COMMAND nv2a_backend_smoke noalias)
    add_test(NAME nv2a_backend_smoke_vulkan_hdrswitch COMMAND nv2a_backend_smoke hdrswitch)
    set_tests_properties(nv2a_backend_smoke_vulkan nv2a_backend_smoke_vulkan_noalias
        nv2a_backend_smoke_vulkan_hdrswitch
        PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "RECOMP_SMOKE_BACKEND=vulkan")
endif()
