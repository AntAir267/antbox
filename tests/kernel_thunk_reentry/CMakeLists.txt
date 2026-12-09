cmake_minimum_required(VERSION 3.20)
project(kernel_thunk_reentry_test C)
# A DPC that makes a kernel call while the one guest CPU's owner is at a
# kernel call's entry (RECOMP_DEBUG=cpu=one): the outer call still runs its own
# bridge.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_thunk_reentry_test test_main.c)
target_include_directories(kernel_thunk_reentry_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(kernel_thunk_reentry_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_thunk_reentry_test COMMAND kernel_thunk_reentry_test)
