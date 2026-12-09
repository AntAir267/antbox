# recomp_musl_math: musl 1.2.5's double-precision sin, cos, tan, atan2, log2,
# log1p and expm1 (MIT, COPYRIGHT here; git.musl-libc.org commit 0784374),
# renamed recomp_sin and friends; plus AntBox's recomp_x87_shift.c. RECOMP_PORTABLE_MATH (recomp_types.h) routes
# the lifted x87 transcendentals here, so every host computes the same bits.
# src/libm.h lists what changed from upstream.
#
# Built the same way on every host: no FMA contraction and no fast-math, or
# the compiler would round differently per target. Included by the runtime
# and by the standalone tests (tests/x87_trig, tests/portable_math), hence
# the guard.
if(TARGET recomp_musl_math)
    return()
endif()

add_library(recomp_musl_math STATIC
    src/sin.c src/cos.c src/tan.c
    src/__sin.c src/__cos.c src/__tan.c
    src/__rem_pio2.c src/__rem_pio2_large.c src/scalbn.c
    src/atan.c src/atan2.c
    src/log2.c src/log2_data.c
    src/log1p.c src/expm1.c
    src/__math_divzero.c src/__math_invalid.c
    recomp_x87_shift.c)
set_target_properties(recomp_musl_math PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(recomp_musl_math PRIVATE src)
# recomp_x87_shift.c is AntBox's: the x87 helpers' correction, out of line.
set_source_files_properties(recomp_x87_shift.c PROPERTIES INCLUDE_DIRECTORIES
    "${CMAKE_CURRENT_SOURCE_DIR}/../../templates/runtime;${CMAKE_CURRENT_SOURCE_DIR}/../../src")
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    # /fp:precise does not contract on x64 (VS 2022 split that into
    # /fp:contract, off unless asked); the pragma in libm.h says it again.
    target_compile_options(recomp_musl_math PRIVATE /fp:precise /w)
else()
    # -w: upstream code, kept as it is (a parentheses warning, the volatile
    # barriers' set-but-unused, one maybe-uninitialized in rem_pio2_large).
    target_compile_options(recomp_musl_math PRIVATE
        -ffp-contract=off -fno-fast-math -w)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i.86|x86)$")
        target_compile_options(recomp_musl_math PRIVATE -msse2 -mfpmath=sse)
    endif()
endif()
if(NOT WIN32)
    # Only for floor and fabs (exact everywhere); the rest is here.
    target_link_libraries(recomp_musl_math PUBLIC m)
endif()
