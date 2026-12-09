cmake_minimum_required(VERSION 3.20)
project(memscan_test C)
set(CMAKE_C_STANDARD 11)
# The value scanner (memscan.c) needs only the C library; nothing of the
# runtime is built.
add_executable(memscan_test test_main.c ../../src/kernel/memscan.c)
target_include_directories(memscan_test PRIVATE ../../src/kernel)
if(NOT WIN32)
    target_link_libraries(memscan_test PRIVATE m)
endif()
enable_testing()
add_test(NAME memscan COMMAND memscan_test)
