cmake_minimum_required(VERSION 3.20)
project(memory_reserve_posix_test C)
# The kernel's virtual memory calls above RAM (D10): the reservation table, and
# proof that a title which does not ask for it is answered exactly as before.
# expected_128.txt and expected_64.txt were written by this same program built
# on e19b4252, the tree before the table (128 MB is MechAssault 2's map).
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
add_custom_target(memory_reserve_posix_xbe ALL DEPENDS ${TEST_XBE})
add_executable(memory_reserve_posix_test test_main.c)
target_include_directories(memory_reserve_posix_test PRIVATE ../../src/kernel)
target_link_libraries(memory_reserve_posix_test PRIVATE xboxrecomp)
enable_testing()
set(T $<TARGET_FILE:memory_reserve_posix_test>)
add_test(NAME memory_reserve_table COMMAND ${T} ${TEST_XBE} table)
# Fixed addresses: with them randomised, a map of 512 MB or more crashes at
# start-up, table or not (ANTBOX.md, D10).
# Skipped where that is not allowed (a container's default rules).
add_test(NAME memory_reserve_table_2gb COMMAND sh -c
         "setarch -R true || exit 77; exec setarch -R '${T}' '${TEST_XBE}' table 2048")
set_tests_properties(memory_reserve_table_2gb PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME memory_reserve_notice_lock COMMAND ${T} ${TEST_XBE} lock)
foreach(mb 128 64)
    add_test(NAME memory_reserve_unchanged_${mb}
             COMMAND sh -c "${T} ${TEST_XBE} trace ${mb} > trace_${mb}.txt && diff ${CMAKE_CURRENT_SOURCE_DIR}/expected_${mb}.txt trace_${mb}.txt")
endforeach()
add_test(NAME memory_reserve_notice COMMAND sh -c
         "${T} ${TEST_XBE} trace 128 2>notice.txt >/dev/null && test $(grep 'reservation table off' notice.txt | cut -d, -f1 | sort | uniq -c | grep -c '^ *1 ') = 5")
add_test(NAME memory_reserve_no_notice_64 COMMAND sh -c
         "${T} ${TEST_XBE} trace 64 2>notice64.txt >/dev/null && ! grep -q 'reservation table off' notice64.txt")
