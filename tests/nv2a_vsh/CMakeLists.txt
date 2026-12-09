cmake_minimum_required(VERSION 3.20)
project(nv2a_vsh_regression C)
enable_testing()

set(KERNEL ../../src/kernel)
set(D3D ../../src/d3d)

# Hand-encoded XDK-shaped programs against the interpreter.
add_executable(nv2a-vsh-test test_main.c ${KERNEL}/nv2a_vsh_cpu.c)
# Upstream's epilogue regression, on the stateless API.
add_executable(nv2a-vsh-epilogue nv2a_vsh_epilogue_test.c ${KERNEL}/nv2a_vsh_cpu.c)
# Interpreter and parser against their pre-nv2a_vsh_fields.h versions.
add_executable(nv2a-vsh-fuzz nv2a_vsh_fuzz.c
    ${KERNEL}/nv2a_vsh_cpu.c ${D3D}/d3d8_vsh_parse.c
    oracle/nv2a_vsh_cpu_a374605.c oracle/d3d8_vsh_parse_a374605.c)
# Bit-exact results measured on a real Xbox (hw/README.md).
add_executable(nv2a-vsh-hw nv2a_vsh_hw_test.c ${KERNEL}/nv2a_vsh_cpu.c)
# The same through the other fast paths: scalar, and (GCC/Clang) the
# vector-extension form ARM builds use.
add_executable(nv2a-vsh-hw-scalar nv2a_vsh_hw_test.c ${KERNEL}/nv2a_vsh_cpu.c)
target_compile_definitions(nv2a-vsh-hw-scalar PRIVATE NV2A_VSH_NO_SIMD)
set(hw_variants nv2a-vsh-hw-scalar)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_executable(nv2a-vsh-hw-vecext nv2a_vsh_hw_test.c ${KERNEL}/nv2a_vsh_cpu.c)
    target_compile_definitions(nv2a-vsh-hw-vecext PRIVATE NV2A_VSH_VECEXT)
    list(APPEND hw_variants nv2a-vsh-hw-vecext)
endif()
# Throughput (not a test): nv2a-vsh-bench [vertices].
add_executable(nv2a-vsh-bench nv2a_vsh_bench.c ${KERNEL}/nv2a_vsh_cpu.c)

foreach(t nv2a-vsh-test nv2a-vsh-epilogue nv2a-vsh-fuzz nv2a-vsh-hw ${hw_variants}
        nv2a-vsh-bench)
    target_include_directories(${t} PRIVATE ${KERNEL} ${D3D})
    if(NOT WIN32)
        target_link_libraries(${t} PRIVATE m)
    endif()
endforeach()

add_test(NAME nv2a-vsh-programs COMMAND nv2a-vsh-test)
add_test(NAME nv2a-vsh-epilogue COMMAND nv2a-vsh-epilogue)
add_test(NAME nv2a-vsh-fuzz COMMAND nv2a-vsh-fuzz)
add_test(NAME nv2a-vsh-hw COMMAND nv2a-vsh-hw)
foreach(t ${hw_variants})
    add_test(NAME ${t} COMMAND ${t})
endforeach()
