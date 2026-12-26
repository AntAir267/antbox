cmake_minimum_required(VERSION 3.20)
project(kernel_file_object_test C)
# Guest FILE_OBJECTs (ObReferenceObjectByHandle on a file, IoQueryFileInformation,
# IoQueryVolumeInformation), driven through the thunk dispatcher against a real
# mapped guest window (xbox_MemoryLayoutInit on the synthetic XBE), as
# kernel_memory_bridge_posix is. POSIX-only for the same reason: the save
# directory is pointed at a temporary one through XDG_DATA_HOME.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX host")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_file_object_test test_main.c)
target_include_directories(kernel_file_object_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_file_object_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_file_object_test
         COMMAND kernel_file_object_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
