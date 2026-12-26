/*
 * input_pad_claim test: see CMakeLists.txt.
 */
#include "input_backend.h"
#include "input_map.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

extern void xbox_InputSetMainPump(int on);              /* src/input/xinput_device.c */
extern void xbox_InputPadEvent(const SDL_Event *ev);

#define PRESS_MS 100    /* a normal press; the probe interval is 1000 */

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The window thread's pump, then the title's read of both ports, for ms.
 * Counts the reads of `port` that saw START down. */
static int run_for(int ms, DWORD port, DWORD rc_last[2])
{
    Uint32 end = SDL_GetTicks() + (Uint32)ms;
    int seen = 0;

    while (SDL_GetTicks() < end) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
            xbox_InputPadEvent(&ev);
        for (DWORD p = 0; p < 2; p++) {
            XBOX_INPUT_STATE st = { 0 };
            rc_last[p] = xbox_InputGetState(p, &st);
            if (p == port && rc_last[p] == ERROR_SUCCESS
                    && (st.Gamepad.wButtons & XBOX_GAMEPAD_START))
                seen++;
        }
        SDL_Delay(4);
    }
    return seen;
}

int main(void)
{
    SDL_Joystick *joy[2];
    DWORD rc[2];
    int seen;

    /* No host driver: a controller on this machine must not be opened. */
    setenv("SDL_JOYSTICK_HIDAPI", "0", 1);
    setenv("SDL_JOYSTICK_MFI", "0", 1);
    setenv("SDL_JOYSTICK_IOKIT", "0", 1);
    setenv("SDL_JOYSTICK_LINUX_CLASSIC", "0", 1);
    if (SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        printf("SKIP: SDL_Init: %s\n", SDL_GetError());
        return 77;
    }
    SDL_JoystickUpdate();
    if (SDL_NumJoysticks() != 0) {
        printf("SKIP: a real joystick is listed; not touching it\n");
        return 77;
    }
    for (int i = 0; i < 2; i++)
        if (SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX,
                                      SDL_CONTROLLER_BUTTON_MAX, 0) < 0) {
            printf("SKIP: no virtual joystick: %s\n", SDL_GetError());
            return 77;
        }
    if (SDL_NumJoysticks() != 2 || !SDL_JoystickIsVirtual(0) || !SDL_JoystickIsVirtual(1)
            || !SDL_IsGameController(0) || !SDL_IsGameController(1)) {
        printf("SKIP: the two virtual pads are not the only game controllers here\n");
        return 77;
    }

    xbox_InputSetMainPump(1);
    xbox_InputSetPlayers(2);
    xbox_InputInit();
    for (int i = 0; i < 2; i++) {
        joy[i] = SDL_JoystickOpen(i);
        if (!joy[i]) {
            printf("SKIP: SDL_JoystickOpen: %s\n", SDL_GetError());
            return 77;
        }
    }

    /* Nobody has pressed anything: no port has a pad, and the host was asked
     * less than a probe interval before each press comes. */
    for (int i = 0; i < 2; i++) {
        run_for(200, (DWORD)i, rc);
        /* Port 0 always answers: the keyboard is on it. */
        CHECK(i == 0 || rc[i] == ERROR_DEVICE_NOT_CONNECTED,
              "port %d is taken before its pad's first press", i);
        SDL_JoystickSetVirtualButton(joy[i], SDL_CONTROLLER_BUTTON_START, SDL_PRESSED);
        seen = run_for(PRESS_MS, (DWORD)i, rc);
        SDL_JoystickSetVirtualButton(joy[i], SDL_CONTROLLER_BUTTON_START, SDL_RELEASED);
        CHECK(seen > 0, "player %d's first press (%d ms) never reached the title", i + 1, PRESS_MS);
        run_for(50, (DWORD)i, rc);
        CHECK(rc[i] == ERROR_SUCCESS, "port %d is not connected after its pad's press", i);
    }

    xbox_InputShutdown();
    printf("input_pad_claim: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
