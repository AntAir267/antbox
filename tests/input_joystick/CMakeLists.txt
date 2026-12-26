# input_joystick - joysticks SDL has no controller mapping for (flight sticks,
# HOTAS, pedals) reach the title (src/input/joy_map.c, xinput_device.c).
#   input_joystick_map   the mapping strings: defaults, rebinding, what is not
#                        opened (pure)
#   input_joystick_*     SDL virtual joysticks through the window thread's
#                        event path, one arm per process; real SDL, no device,
#                        SKIP when the host lists a real joystick
#   input_joystick_idle, _idle_headless, and with _late (they say where their
#                        axes and switches are a moment after they are opened)
#                        or _bound (axes on buttons)
#                        a stick, pedals and wheels nobody touches: pads,
#                        prompts and ports as without them, step by step
#   cmake --build <build> --target input_joystick_map_test input_joystick_test input_joystick_idle_test
#   ctest -R input_joystick
# POSIX SDL hosts.

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
find_package(SDL2 REQUIRED)
enable_testing()
add_executable(input_joystick_map_test test_map.c ${INPUT_SRC}/joy_map.c)
target_include_directories(input_joystick_map_test PRIVATE ${INPUT_SRC})
target_compile_options(input_joystick_map_test PRIVATE -Wall -Wextra)
add_test(NAME input_joystick_map COMMAND input_joystick_map_test)

add_executable(input_joystick_test test_main.c)
target_include_directories(input_joystick_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_joystick_test PRIVATE xbox_input platform SDL2::SDL2)
foreach(arm play headless rebind off claimed)
    add_test(NAME input_joystick_${arm} COMMAND input_joystick_test ${arm})
    set(env "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
    if(arm STREQUAL "rebind")
        list(APPEND env "RECOMP_INPUT_JOYSTICK=a=b0\;rt=a3\;dpad=")
    elseif(arm STREQUAL "off")
        list(APPEND env "RECOMP_INPUT_JOYSTICK=off")
    elseif(arm STREQUAL "claimed")
        list(APPEND env "RECOMP_WHEEL_STEER=1234:5678:0")
    endif()
    set_tests_properties(input_joystick_${arm} PROPERTIES
        ENVIRONMENT "${env}" SKIP_RETURN_CODE 77)
endforeach()

add_executable(input_joystick_idle_test test_idle.c)
target_include_directories(input_joystick_idle_test PRIVATE ${INPUT_SRC})
target_compile_options(input_joystick_idle_test PRIVATE -Wall -Wextra)
target_link_libraries(input_joystick_idle_test PRIVATE xbox_input platform SDL2::SDL2)
foreach(arm idle idle_headless idle_late idle_late_headless idle_bound)
    add_test(NAME input_joystick_${arm} COMMAND input_joystick_idle_test ${arm})
    set_tests_properties(input_joystick_${arm} PROPERTIES
        ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy" SKIP_RETURN_CODE 77 TIMEOUT 600)
endforeach()
# Every axis on a button as well.
set_tests_properties(input_joystick_idle_bound PROPERTIES
    ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy;RECOMP_INPUT_JOYSTICK=a=a0\;x=a1\;up=a2\;start=a3")
