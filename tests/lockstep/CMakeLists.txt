cmake_minimum_required(VERSION 3.20)
project(lockstep_test C)
# The determinism gate without a game (test_main.c says what each mode does):
# the hash and trace writer, the lockstep clock, and a simulated title whose
# traces tools/lockstep/compare.py compares.
#   cmake -S tests/lockstep -B build-lockstep -G Ninja && ninja -C build-lockstep
#   ctest --test-dir build-lockstep
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(lockstep_test test_main.c)
target_include_directories(lockstep_test PRIVATE ../../src/platform)
target_link_libraries(lockstep_test PRIVATE platform)
enable_testing()
foreach(mode unit clock1 clock2)
    add_test(NAME lockstep_${mode} COMMAND lockstep_test ${mode}
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()

# Three runs of the simulated title: two renderer speeds, and one whose
# logic changes at tick 17. Each ends itself after 30 ticks.
set(T ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME lockstep_game_a COMMAND lockstep_test game ${T}/game_a.trace 1)
add_test(NAME lockstep_game_b COMMAND lockstep_test game ${T}/game_b.trace 2)
add_test(NAME lockstep_game_bug COMMAND lockstep_test game ${T}/game_bug.trace 3 17)
set_tests_properties(lockstep_game_a lockstep_game_b lockstep_game_bug
                     PROPERTIES FIXTURES_SETUP lockstep_traces)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    set(CMP ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/lockstep/compare.py)
    add_test(NAME lockstep_compare_same
             COMMAND ${Python3_EXECUTABLE} ${CMP} ${T}/game_a.trace ${T}/game_b.trace)
    add_test(NAME lockstep_compare_bug
             COMMAND ${Python3_EXECUTABLE} ${CMP} ${T}/game_a.trace ${T}/game_bug.trace)
    # compare.py exits 0 when the same; 1 on a difference, where the
    # expected output decides.
    set_tests_properties(lockstep_compare_bug PROPERTIES
        PASS_REGULAR_EXPRESSION "first difference: record 17, tick A 17 / B 17.*0x00101000-0x00102000")
    set_tests_properties(lockstep_compare_same lockstep_compare_bug
                         PROPERTIES FIXTURES_REQUIRED lockstep_traces)
endif()
