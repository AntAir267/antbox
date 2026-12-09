cmake_minimum_required(VERSION 3.20)
project(partition_images_posix_test C)
# Partition images hold only what is written: the POSIX backend, Linux.
# From cdetv/xboxrecomp 702aea61, tests/partition_images (MIT).
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This regression covers the POSIX file backend on Linux")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(partition_images_posix_test test_main.c)
target_include_directories(partition_images_posix_test PRIVATE ../../src/kernel)
target_link_libraries(partition_images_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME partition_images_posix_test COMMAND partition_images_posix_test)
