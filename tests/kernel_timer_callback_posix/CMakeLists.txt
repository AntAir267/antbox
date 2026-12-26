cmake_minimum_required(VERSION 3.20)
project(kernel_timer_callback_posix_test C)
# A short D3D timer callback chain through the real timer thread (D7). The real
# memory model, hence POSIX.
if(WIN32)
    message(FATAL_ERROR "This regression uses the POSIX mapping path")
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
add_custom_target(kernel_timer_callback_posix_xbe ALL DEPENDS ${TEST_XBE})
add_executable(kernel_timer_callback_posix_test test_main.c)
target_include_directories(kernel_timer_callback_posix_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_timer_callback_posix_test PRIVATE xboxrecomp)
target_link_options(kernel_timer_callback_posix_test PRIVATE -Wl,--wrap=VirtualAlloc)
enable_testing()
set(T $<TARGET_FILE:kernel_timer_callback_posix_test>)
add_test(NAME kernel_timer_callback_posix_test COMMAND ${T} ${TEST_XBE})
# A callback 20 ms late in an 8 ms chain, twice: refused, as on the console, and said once.
add_test(NAME kernel_timer_callback_refused COMMAND sh -c
         "RECOMP_TRACE=ptimer ${T} ${TEST_XBE} stall 2>stall.txt && test $(grep -c 'callback chain stopped' stall.txt) = 1 && grep -q 'callback chain stopped.*serviced late' stall.txt && test $(grep -c 'PTIMER. ended' stall.txt) = 2")
# No interrupt connected and no GPU window: a DPC must not send the timer thread
# to the PTIMER registers.
add_test(NAME kernel_timer_no_gpu COMMAND ${T} ${TEST_XBE} nogpu)
# An alarm written just before a drain that finds only a cancelled DPC.
add_test(NAME kernel_timer_cancelled_dpc COMMAND ${T} ${TEST_XBE} cancel)
