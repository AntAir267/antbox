cmake_minimum_required(VERSION 3.20)
project(kernel_named_objects_test C)
# Named events, semaphores and mutants, and ObOpenObjectByName, through the
# thunk table. Cross-platform, like tests/kernel_bridge.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_named_objects_test test_main.c)
target_include_directories(kernel_named_objects_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_named_objects_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_named_objects_test COMMAND kernel_named_objects_test)
