cmake_minimum_required(VERSION 3.20)
project(kernel_data_layout_test C)
# Every kernel data export has storage of its own, and the clock tick writes
# only the clocks. Cross-platform, like tests/kernel_time.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_data_layout_test test_main.c)
target_include_directories(kernel_data_layout_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_data_layout_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_data_layout_test COMMAND kernel_data_layout_test)
