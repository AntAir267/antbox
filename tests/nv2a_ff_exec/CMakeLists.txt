# nv2a_ff_exec - fixed-function lighting and skinning through the executor
# (src/kernel/nv2a_pb_exec.c draw_primitive): the methods into the light
# state, the lit or skinned program and its light rows as a backend sees
# them, the title's constants put back after the batch. No GPU.
#   cmake --build <build> --target nv2a_ff_exec
if(NOT DEFINED xboxrecomp_SOURCE_DIR)   # not inside the toolkit yet
    cmake_minimum_required(VERSION 3.20)
    project(nv2a_ff_exec_test C)
    enable_testing()
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../.. xboxrecomp)
    return()
endif()
add_executable(nv2a_ff_exec test_main.c)
target_link_libraries(nv2a_ff_exec PRIVATE xboxrecomp)
target_include_directories(nv2a_ff_exec PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel)
enable_testing()
add_test(NAME nv2a_ff_exec COMMAND nv2a_ff_exec)
