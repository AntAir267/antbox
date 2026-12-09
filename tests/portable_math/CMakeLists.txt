cmake_minimum_required(VERSION 3.20)
project(portable_math_regression C)
enable_testing()
add_subdirectory(../../third_party/musl-math musl-math)
# Compiled as generated code is, but with contraction off as the library is:
# the x87 helpers are inline here, and a contracted FMA in their correction
# would be this build's choice, not the maths'.
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set(PM_FP_FLAGS /fp:precise)
else()
    set(PM_FP_FLAGS -ffp-contract=off)
endif()
foreach(name test bench)
    add_executable(portable-math-${name} portable_math_${name}.c)
    target_compile_definitions(portable-math-${name} PRIVATE RECOMP_PORTABLE_MATH=1)
    target_compile_options(portable-math-${name} PRIVATE ${PM_FP_FLAGS})
    target_include_directories(portable-math-${name} PRIVATE ../../templates/runtime ../../src)
    target_link_libraries(portable-math-${name} PRIVATE recomp_musl_math)
endforeach()
# Every host must give the checked-in hashes: run this on Linux and on
# Windows (MSVC and MinGW) in the gate.
add_test(NAME portable-math-vectors COMMAND portable-math-test)
