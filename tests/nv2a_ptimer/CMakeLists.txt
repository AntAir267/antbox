cmake_minimum_required(VERSION 3.20)
project(nv2a_ptimer_test C)
# Cross-platform, as tests/vblank_ack: the PTIMER model is plain register
# words and the guest clock, the same on both hosts.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(nv2a_ptimer_test test_main.c)
target_include_directories(nv2a_ptimer_test PRIVATE ../../src/kernel)
target_link_libraries(nv2a_ptimer_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME nv2a_ptimer_test COMMAND nv2a_ptimer_test)
