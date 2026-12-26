cmake_minimum_required(VERSION 3.20)
project(memory_layout_posix_test C)
# The POSIX counterpart to the Windows-only regressions beside it: this one
# exists to pin down what the Xbox memory model must do on a host whose page
# size is not 4 KB and whose low address space is not available.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX mapping path")
endif()
set(CMAKE_C_STANDARD 11)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_subdirectory(../.. runtime)

# The guest window needs an XBE header to map; the synthetic one is enough
# (tools/conformance/test.xbe is generated, not checked in).
set(TEST_XBE ${CMAKE_CURRENT_BINARY_DIR}/test.xbe)
add_custom_command(OUTPUT ${TEST_XBE}
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py ${TEST_XBE}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py)
add_custom_target(memory_layout_posix_xbe ALL DEPENDS ${TEST_XBE})
add_executable(memory_layout_posix_test test_main.c)
target_include_directories(memory_layout_posix_test PRIVATE ../../src/kernel)
target_link_libraries(memory_layout_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME memory_layout_posix_test
         COMMAND memory_layout_posix_test
                 ${TEST_XBE})
