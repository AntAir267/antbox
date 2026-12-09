cmake_minimum_required(VERSION 3.20)
project(apu_binstat_test C)
set(CMAKE_C_STANDARD 11)
# apu_binstat.c (the accounting) needs only the C library; nothing of the
# runtime is built.
add_executable(apu_binstat_test test_main.c ../../src/apu/apu_binstat.c)
target_include_directories(apu_binstat_test PRIVATE ../../src/apu)
if(NOT WIN32)
    target_link_libraries(apu_binstat_test PRIVATE m)
endif()
enable_testing()
add_test(NAME apu_binstat COMMAND apu_binstat_test)
