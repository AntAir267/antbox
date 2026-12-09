# pb_writers - RECOMP_TRACE=pb_writers (src/kernel/nv2a_pb_writers.c): method
# classes, and on Linux x86-64 the store trap and the walker's counts.
#   cmake -S tests/pb_writers -B build/pb_writers && cmake --build build/pb_writers
#   ctest --test-dir build/pb_writers
cmake_minimum_required(VERSION 3.20)
project(pb_writers_test C)
set(CMAKE_C_STANDARD 11)
add_executable(pb_writers_test test_main.c ../../src/kernel/nv2a_pb_writers.c
    ../../src/platform/recomp_env.c ../../src/platform/recomp_exe_dir.c)
target_include_directories(pb_writers_test PRIVATE ../../src/kernel ../../src/platform ../../src)
if(UNIX)
    target_link_libraries(pb_writers_test PRIVATE dl)
    target_compile_definitions(pb_writers_test PRIVATE _GNU_SOURCE)
endif()
if(WIN32)
    target_link_libraries(pb_writers_test PRIVATE shell32)
endif()
enable_testing()
add_test(NAME pb_writers COMMAND pb_writers_test)
