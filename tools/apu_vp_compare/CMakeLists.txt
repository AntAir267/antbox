cmake_minimum_required(VERSION 3.20)
project(apu_vp_compare C)
set(CMAKE_C_STANDARD 11)
# The voice processor, old against new, on the same voice lists
# (README.md). harness_new: src/apu/apu_voice.c. harness_old, only with
# -DAPU_VP_OLD_SRC=<dir>: <dir>/apu/apu_vp.c of a tree from before the
# rewrite (git archive acf085a8 src | tar -x -C <somewhere>; pass
# <somewhere>/src). Both build with the runtime's flags for the APU (-O2,
# -fwrapv, -fno-strict-aliasing).
set(ANTBOX_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
add_subdirectory(${ANTBOX_ROOT} runtime)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

function(vp_harness name srcroot vpfile)
    add_executable(${name} harness.c)
    target_compile_definitions(${name} PRIVATE _USE_MATH_DEFINES
        VP_SOURCE="${srcroot}/apu/${vpfile}")
    target_include_directories(${name} PRIVATE ${srcroot} ${srcroot}/apu ${srcroot}/platform
        ${srcroot}/nv2a)
    target_compile_options(${name} PRIVATE -O2 -fwrapv -fno-strict-aliasing)
    target_link_libraries(${name} PRIVATE recomp_env platform m)
endfunction()

vp_harness(harness_new ${ANTBOX_ROOT}/src apu_voice.c)
if(APU_VP_OLD_SRC)
    vp_harness(harness_old ${APU_VP_OLD_SRC} apu_vp.c)
endif()
