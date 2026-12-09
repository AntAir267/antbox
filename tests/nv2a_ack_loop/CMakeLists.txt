cmake_minimum_required(VERSION 3.20)
project(nv2a_ack_loop_test C)
# The GPU thread (nv2a-ack) as a title sees it, with the real thread
# running: KeTickCount through a long walk, RECOMP_DEBUG=pb_wake's kicks.
# POSIX (each case in its own process).
#   cmake -S tests/nv2a_ack_loop -B build/ack_loop
#   cmake --build build/ack_loop --target nv2a_ack_loop_test
#   ctest --test-dir build/ack_loop
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(nv2a_ack_loop_test test_main.c)
target_include_directories(nv2a_ack_loop_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(nv2a_ack_loop_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME nv2a_ack_loop_test COMMAND nv2a_ack_loop_test)
