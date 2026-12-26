# input_pad_claim - with local multiplayer on (xbox_InputSetPlayers), the
# button press that takes a port reaches the title: a press of 100 ms, on a
# port the title has just been told is empty, for player 1 and player 2
# (MechAssault 2, 2026-12-21). Two SDL virtual controllers and the
# window thread's event path (src/input/xinput_device.c); real SDL, no
# device, SKIP when the host lists a real joystick.
#   cmake --build <build> --target input_pad_claim_test && ctest -R input_pad_claim
# POSIX SDL hosts.

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
find_package(SDL2 REQUIRED)
add_executable(input_pad_claim_test test_main.c)
target_include_directories(input_pad_claim_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_pad_claim_test PRIVATE xbox_input platform SDL2::SDL2)
enable_testing()
add_test(NAME input_pad_claim COMMAND input_pad_claim_test)
set_tests_properties(input_pad_claim PROPERTIES
    ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy"
    SKIP_RETURN_CODE 77)
