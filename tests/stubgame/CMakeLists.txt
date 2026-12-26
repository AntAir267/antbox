# The stub game (tests/stubgame/run.sh; tools/README.md, "The stub game"): the toolkit built on its own, as a game builds it, with
# the C the recompiler generated from the stub's XBE. tests/stubgame/run.sh configures it:
#   cmake -S tests/stubgame -B build/stubgame/build -G Ninja -DSTUBGAME_GEN_DIR=<gen>
#         -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake_minimum_required(VERSION 3.20)
project(stubgame C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# lld resolves the runtime libraries' calls in both directions (tools/nvr_replay does the same).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
    add_link_options(-fuse-ld=lld)
endif()

set(STUBGAME_GEN_DIR "" CACHE PATH "The recompiler's output for the stub's XBE (gen dir)")
if(NOT EXISTS "${STUBGAME_GEN_DIR}/recomp_dispatch.c")
    message(FATAL_ERROR "STUBGAME_GEN_DIR (${STUBGAME_GEN_DIR}) has no generated code; run tests/stubgame/run.sh")
endif()

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE PATH "Path to the AntBox toolkit")
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)
# Off Windows the kernel links OpenSSL::Crypto from its own subdirectory; found here first so the
# imported target is in scope for both (as the games do).
if(NOT WIN32)
    find_package(OpenSSL REQUIRED)
endif()
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB STUBGAME_GEN_SOURCES CONFIGURE_DEPENDS "${STUBGAME_GEN_DIR}/*.c")
add_executable(stubgame
    main.c
    ${XBOXRECOMP_DIR}/templates/new-game/src/recomp_manual.c   # the template's, unchanged
    ${STUBGAME_GEN_SOURCES})
target_link_libraries(stubgame PRIVATE xboxrecomp)
if(NOT WIN32)
    target_link_libraries(stubgame PRIVATE dl)
endif()
target_include_directories(stubgame PRIVATE
    ${STUBGAME_GEN_DIR}
    ${XBOXRECOMP_DIR}/include
    ${XBOXRECOMP_DIR}/src
    ${XBOXRECOMP_DIR}/src/kernel)
target_compile_options(stubgame PRIVATE
    "SHELL:-include \"${XBOXRECOMP_DIR}/src/platform/xr_log.h\"")
set_source_files_properties(${STUBGAME_GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
if(NOT WIN32)
    target_link_options(stubgame PRIVATE -rdynamic)
endif()
