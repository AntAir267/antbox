# tests/fuzz - libFuzzer harnesses for the parts of AntBox that read bytes a
# game (or a player's file) supplies. One harness per reader, each built from
# only the AntBox sources it needs, with ASan and UBSan.
#
#   FUZZ_ENGINE=libfuzzer (default; clang): -fsanitize=fuzzer,address,undefined
#   FUZZ_ENGINE=replay    (any compiler): replay_main.c runs each file named,
#                          the regression replays (replay.sh, ctest) use it
#   FUZZ_RUNTIME=ON       also fuzz_pb, which links the whole runtime library
#                          (built with the same sanitizers; slow to build)
#
#   CC=clang-20 cmake -S tests/fuzz -B build/fuzz && cmake --build build/fuzz -j
#   tests/fuzz/run.sh smoke|long ...   (what the farm and cloud jobs run)
#
# ctest replays tests/fuzz/regress/<harness>/ (synthetic inputs only).
cmake_minimum_required(VERSION 3.20)
project(antbox_fuzz C CXX)
set(CMAKE_C_STANDARD 11)

set(FUZZ_ENGINE "libfuzzer" CACHE STRING "libfuzzer or replay")
option(FUZZ_RUNTIME "build fuzz_pb against the whole runtime library" OFF)

set(XR ${CMAKE_CURRENT_LIST_DIR}/../..)
set(SRC ${XR}/src)

# Alignment is left out: the readers load words through casts on x86 and
# arm64 hosts, where an unaligned load is defined by the hardware.
set(SAN_FLAGS -fsanitize=address,undefined -fno-sanitize=alignment
              -fno-sanitize-recover=all -fno-omit-frame-pointer -g -O1)
if(FUZZ_ENGINE STREQUAL "libfuzzer")
    set(ENGINE_COMPILE -fsanitize=fuzzer-no-link)
    set(ENGINE_LINK -fsanitize=fuzzer)
    set(ENGINE_SRC)
else()
    set(ENGINE_COMPILE)
    set(ENGINE_LINK)
    set(ENGINE_SRC ${CMAKE_CURRENT_LIST_DIR}/replay_main.c)
endif()

enable_testing()
set(FUZZ_TARGETS)

# fuzz_target(NAME SOURCES <files> INCLUDES <dirs> [LIBS <libs>])
function(fuzz_target name)
    cmake_parse_arguments(F "" "" "SOURCES;INCLUDES;LIBS" ${ARGN})
    add_executable(${name} ${CMAKE_CURRENT_LIST_DIR}/${name}.c ${F_SOURCES} ${ENGINE_SRC})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${F_INCLUDES})
    target_compile_options(${name} PRIVATE ${SAN_FLAGS} ${ENGINE_COMPILE})
    target_link_options(${name} PRIVATE ${SAN_FLAGS} ${ENGINE_LINK})
    if(NOT WIN32)
        target_link_libraries(${name} PRIVATE m ${F_LIBS})
    endif()
    if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/regress/${name})
        add_test(NAME regress_${name}
                 COMMAND ${CMAKE_CURRENT_LIST_DIR}/replay.sh $<TARGET_FILE:${name}>
                         ${CMAKE_CURRENT_LIST_DIR}/regress/${name})
    endif()
    set(FUZZ_TARGETS ${FUZZ_TARGETS} ${name} PARENT_SCOPE)
endfunction()

fuzz_target(fuzz_xbe_load
    SOURCES ${SRC}/kernel/xbe_image.c
    INCLUDES ${SRC}/kernel ${SRC})
fuzz_target(fuzz_xdvdfs
    SOURCES ${SRC}/install/xdvdfs.c
    INCLUDES ${SRC}/install)
fuzz_target(fuzz_tex
    SOURCES ${SRC}/kernel/nv2a_backend_common.c ${SRC}/platform/host_time.c
            ${SRC}/platform/recomp_env.c
    INCLUDES ${SRC}/kernel ${SRC}/d3d ${SRC}/platform ${SRC})
fuzz_target(fuzz_vsh
    SOURCES ${SRC}/kernel/nv2a_vsh_cpu.c ${SRC}/d3d/d3d8_vsh_parse.c ${SRC}/d3d/d3d8_vsh_glsl.c
    INCLUDES ${SRC}/kernel ${SRC}/d3d)
fuzz_target(fuzz_combiners
    SOURCES ${SRC}/d3d/d3d8_combiners_parse.c ${SRC}/d3d/d3d8_combiners_glsl.c
    INCLUDES ${SRC}/kernel ${SRC}/d3d)
fuzz_target(fuzz_adpcm
    INCLUDES ${SRC}/apu)
fuzz_target(fuzz_dsp56k
    SOURCES ${SRC}/apu/apu_dsp56k.c
    INCLUDES ${SRC}/apu)
fuzz_target(fuzz_apu_gp
    SOURCES ${SRC}/apu/apu_gp.c ${SRC}/apu/apu_dsp56k.c
    INCLUDES ${SRC}/apu)
fuzz_target(fuzz_save_import
    SOURCES ${SRC}/kernel/kernel_ps2save.c ${SRC}/kernel/kernel_console_keys.c
            ${SRC}/kernel/kernel_crypto.c ${SRC}/platform/recomp_save_dir.c
            ${SRC}/platform/recomp_env.c ${SRC}/platform/recomp_exe_dir.c
            ${CMAKE_CURRENT_LIST_DIR}/stubs_kernel.c
    INCLUDES ${SRC}/platform ${SRC}/kernel ${SRC})
fuzz_target(fuzz_cfg
    SOURCES ${SRC}/enhance/recomp_cfg.c
    INCLUDES ${SRC}/enhance)
fuzz_target(fuzz_path
    SOURCES ${SRC}/kernel/kernel_path.c ${SRC}/platform/recomp_env.c
    INCLUDES ${SRC}/kernel ${SRC}/platform ${SRC})

if(FUZZ_RUNTIME)
    # The runtime library with the same instrumentation (the walker and the
    # executor reach most of it), then the harness against it.
    add_compile_options(${SAN_FLAGS} ${ENGINE_COMPILE})
    add_link_options(${SAN_FLAGS})
    add_subdirectory(${XR} xboxrecomp)
    fuzz_target(fuzz_pb
        INCLUDES ${SRC}/kernel ${SRC}/d3d ${SRC}/platform ${SRC}
        LIBS xboxrecomp)
endif()

message(STATUS "fuzz targets: ${FUZZ_TARGETS} (engine ${FUZZ_ENGINE})")
