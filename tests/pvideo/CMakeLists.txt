cmake_minimum_required(VERSION 3.20)
project(pvideo_test C)
# The NV2A video overlay's registers, source rectangle, YUV conversion and
# CPU composite (src/kernel/xbox_pvideo.c), with no GPU and no runtime.
#   cmake -S tests/pvideo -B build/t-pvideo -G Ninja && cmake --build build/t-pvideo
#   build/t-pvideo/pvideo_test
set(CMAKE_C_STANDARD 11)
add_executable(pvideo_test test_main.c ../../src/kernel/xbox_pvideo.c)
target_include_directories(pvideo_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME pvideo_test COMMAND pvideo_test)
