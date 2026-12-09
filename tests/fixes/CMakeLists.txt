# fixes - recomp_fixes.h: a game's choice, RECOMP_FIX on top, unknown names,
# and docs/FIXES-CATALOGUE.md matching the header.
#   cmake -S tests/fixes -B build/fixes && cmake --build build/fixes
#   ctest --test-dir build/fixes
cmake_minimum_required(VERSION 3.20)
project(fixes_test C)
set(CMAKE_C_STANDARD 11)
add_executable(fixes_test test_main.c ../../src/platform/recomp_fixes.c
    ../../src/platform/recomp_env.c ../../src/platform/recomp_exe_dir.c)
target_include_directories(fixes_test PRIVATE ../../src/platform ../../src)
if(WIN32)
    target_link_libraries(fixes_test PRIVATE shell32)
endif()
enable_testing()
add_test(NAME fixes_game COMMAND fixes_test game)
add_test(NAME fixes_env_off COMMAND ${CMAKE_COMMAND} -E env RECOMP_FIX=-xapi_port_order
    $<TARGET_FILE:fixes_test> env_off)
add_test(NAME fixes_env_on COMMAND ${CMAKE_COMMAND} -E env RECOMP_FIX=xapi_port_order
    $<TARGET_FILE:fixes_test> env_on)
add_test(NAME fixes_none COMMAND ${CMAKE_COMMAND} -E env RECOMP_FIX=none
    $<TARGET_FILE:fixes_test> env_off)
add_test(NAME fixes_unknown COMMAND fixes_test unknown)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME fixes_catalogue_current
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/fixes/catalogue.py --check)
endif()
