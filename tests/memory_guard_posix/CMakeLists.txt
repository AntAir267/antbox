cmake_minimum_required(VERSION 3.20)
project(memory_guard_posix_test C)
# The 4 GB past the guest window stay reserved and inaccessible
# (xbox_memory_layout.c). Linux: MAP_FIXED_NOREPLACE probes them.
if(WIN32 OR APPLE)
    message(FATAL_ERROR "This regression covers the Linux mapping path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(memory_guard_posix_test test_main.c)
target_include_directories(memory_guard_posix_test PRIVATE ../../src/kernel)
target_link_libraries(memory_guard_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME memory_guard_posix_test
         COMMAND memory_guard_posix_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
