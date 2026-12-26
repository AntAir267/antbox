/*
 * input_joystick test: see CMakeLists.txt.
 */
#include "input_backend.h"
#include "input_map.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void xbox_InputSetMainPump(int on);              /* src/input/xinput_device.c */
extern void xbox_InputPadEvent(const SDL_Event *ev);

static int g_fail, g_checks, g_headless;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static XBOX_INPUT_STATE g_st[2];
static DWORD g_rc[2];

/* The window thread's pump and the title's reads, a few times over. */
static void run(void)
{
    for (int i = 0; i < 8; i++) {
        SDL_Event ev;
        if (!g_headless)
            while (SDL_PollEvent(&ev))
                xbox_InputPadEvent(&ev);
        for (DWORD p = 0; p < 2; p++) {
            memset(&g_st[p], 0, sizeof g_st[p]);
            g_rc[p] = xbox_InputGetState(p, &g_st[p]);
        }
        SDL_Delay(2);
    }
}

#define PAD (g_st[0].Gamepad)
#define ANALOG(b) (PAD.bAnalogButtons[XBOX_BUTTON_##b])

static int idle(void)
{
    static const XBOX_GAMEPAD none;
    XBOX_GAMEPAD g = PAD;
    if (g.sThumbLY == -1) g.sThumbLY = 0;               /* SDL's 0, as -1 - v */
    if (g.sThumbRY == -1) g.sThumbRY = 0;
    return !memcmp(&g, &none, sizeof g);
}

/* The title polls on while the window's thread has not brought in the stick's
 * first report yet, then it has, and the stick has been listened to for long
 * enough to know how it was left. */
static void settle(void)
{
    for (int i = 0; i < 5; i++)
        xbox_InputGetState(0, &g_st[0]);
    run();
    SDL_Delay(1100);                    /* an empty port is looked at once a second */
    run();
    SDL_Delay(20);
    run();
}

/* A virtual joystick, its device index or -1. */
static int attach(SDL_JoystickType type, int naxes, int nbuttons, int nhats, int vid, int pid)
{
    SDL_VirtualJoystickDesc d;
    static const char *const names[] = { "Virtual Stick", "Virtual hint:Stick" };
    memset(&d, 0, sizeof d);
    d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    d.type = (Uint16)type;
    d.naxes = (Uint16)naxes;
    d.nbuttons = (Uint16)nbuttons;
    d.nhats = (Uint16)nhats;
    d.vendor_id = (Uint16)vid;
    d.product_id = (Uint16)pid;
    d.name = names[pid == 0x8889];
    return SDL_JoystickAttachVirtualEx(&d);
}

static void button(SDL_Joystick *j, int b, int down)
{
    SDL_JoystickSetVirtualButton(j, b, down ? SDL_PRESSED : SDL_RELEASED);
    run();
}

static void axis(SDL_Joystick *j, int a, int v)
{
    SDL_JoystickSetVirtualAxis(j, a, (Sint16)v);
    run();
}

static void stick_drives(SDL_Joystick *j, const char *what)
{
    static const struct { int b; int analog; WORD digital; } k[] = {
        { 0, XBOX_BUTTON_RTRIGGER, 0 }, { 1, XBOX_BUTTON_LTRIGGER, 0 }, { 2, XBOX_BUTTON_A, 0 },
        { 3, XBOX_BUTTON_B, 0 }, { 4, XBOX_BUTTON_X, 0 }, { 5, XBOX_BUTTON_Y, 0 },
        { 6, XBOX_BUTTON_BLACK, 0 }, { 7, XBOX_BUTTON_WHITE, 0 },
        { 8, -1, XBOX_GAMEPAD_START }, { 9, -1, XBOX_GAMEPAD_BACK },
    };
    static const struct { int hat; WORD digital; } h[] = {
        { SDL_HAT_UP, XBOX_GAMEPAD_DPAD_UP }, { SDL_HAT_DOWN, XBOX_GAMEPAD_DPAD_DOWN },
        { SDL_HAT_LEFT, XBOX_GAMEPAD_DPAD_LEFT }, { SDL_HAT_RIGHT, XBOX_GAMEPAD_DPAD_RIGHT },
        { SDL_HAT_RIGHTUP, XBOX_GAMEPAD_DPAD_RIGHT | XBOX_GAMEPAD_DPAD_UP },
    };

    /* The throttle was left half way: nothing until it is moved. */
    settle();
    CHECK(g_rc[0] == ERROR_SUCCESS && idle(), "%s: something is held at rest (rt %u)", what, ANALOG(RTRIGGER));
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        button(j, k[i].b, 1);
        if (k[i].analog >= 0)
            CHECK(PAD.bAnalogButtons[k[i].analog] == 255 && !PAD.wButtons, "%s: button %d", what, k[i].b);
        else
            CHECK(PAD.wButtons == k[i].digital, "%s: button %d: 0x%04X", what, k[i].b, PAD.wButtons);
        button(j, k[i].b, 0);
        CHECK(idle(), "%s: button %d stays down", what, k[i].b);
    }
    for (size_t i = 0; i < sizeof h / sizeof h[0]; i++) {
        SDL_JoystickSetVirtualHat(j, 0, (Uint8)h[i].hat);
        run();
        CHECK(PAD.wButtons == h[i].digital, "%s: hat %d: 0x%04X", what, h[i].hat, PAD.wButtons);
    }
    SDL_JoystickSetVirtualHat(j, 0, SDL_HAT_CENTERED);
    axis(j, 0, 32767);
    CHECK(PAD.sThumbLX == 32767, "%s: stick right: %d", what, PAD.sThumbLX);
    axis(j, 0, 0);
    axis(j, 1, -32768);
    CHECK(PAD.sThumbLY == 32767, "%s: stick forward: %d", what, PAD.sThumbLY);
    axis(j, 1, 0);
    axis(j, 2, -20000);
    CHECK(PAD.sThumbRX < -18000 && PAD.sThumbRX > -20000, "%s: twist left: %d", what, PAD.sThumbRX);
    axis(j, 2, 0);
    axis(j, 3, -32768);
    CHECK(ANALOG(RTRIGGER) == 255, "%s: throttle forward: %u", what, ANALOG(RTRIGGER));
    axis(j, 3, 0);
    CHECK(ANALOG(RTRIGGER) >= 126 && ANALOG(RTRIGGER) <= 128, "%s: throttle half: %u", what, ANALOG(RTRIGGER));
    button(j, 0, 1);
    CHECK(ANALOG(RTRIGGER) == 255, "%s: the trigger under half throttle: %u", what, ANALOG(RTRIGGER));
    button(j, 0, 0);
    axis(j, 3, 32767);
    CHECK(idle(), "%s: throttle back is not nothing (rt %u)", what, ANALOG(RTRIGGER));
}

static void play(void)
{
    SDL_Joystick *j, *w, *p;
    int i;

    j = SDL_JoystickOpen(0);
    stick_drives(j, "there at start");

    /* input.background: neutral behind another window, and until let go. */
    xbox_InputSetBackgroundNeutral(1);
    xbox_InputSetBackground(1);
    button(j, 2, 1);
    CHECK(idle(), "the stick plays in the background");
    xbox_InputSetBackground(0);
    run();
    CHECK(idle(), "a button held since the background counts");
    button(j, 2, 0);
    button(j, 2, 1);
    CHECK(ANALOG(A) == 255, "no A after the background");
    /* Unplugged with a button down: nothing stays held. */
    SDL_JoystickDetachVirtual(0);
    run();
    CHECK(idle(), "a button of an unplugged stick stays held");
    SDL_JoystickClose(j);

    /* Plugged in late: the same model again, then one never seen. */
    for (i = 0; i < 2; i++) {
        attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x1234, i ? 0x9999 : 0x5678);
        run();
        j = SDL_JoystickOpen(0);
        stick_drives(j, i ? "another, late" : "plugged in again");
        SDL_JoystickDetachVirtual(0);
        run();
        SDL_JoystickClose(j);
    }

    /* A wheel nobody configured stays as it was: not opened. */
    attach(SDL_JOYSTICK_TYPE_WHEEL, 4, 12, 1, 0x1111, 0x2222);
    settle();
    CHECK(!SDL_IsGameController(0), "a wheel was made a controller");
    w = SDL_JoystickOpen(0);
    axis(w, 0, 32767);
    button(w, 2, 1);
    CHECK(idle(), "an unconfigured wheel drives the game");
    SDL_JoystickDetachVirtual(0);
    run();
    SDL_JoystickClose(w);

    /* Two players, a pad and a stick: a port each, by the first press. */
    xbox_InputSetPlayers(2);
    attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, 0x4444);
    attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x1234, 0x5678);
    settle();
    p = SDL_JoystickOpen(0);
    j = SDL_JoystickOpen(1);
    CHECK(g_rc[1] == ERROR_DEVICE_NOT_CONNECTED, "port 2 taken before a press");
    button(j, 2, 1);
    CHECK(ANALOG(A) == 255, "the stick's first press did not take player 1");
    button(j, 2, 0);
    /* Twice: a port nobody has read since the background swallows one press. */
    button(p, SDL_CONTROLLER_BUTTON_B, 1);
    button(p, SDL_CONTROLLER_BUTTON_B, 0);
    button(p, SDL_CONTROLLER_BUTTON_B, 1);
    CHECK(g_rc[1] == ERROR_SUCCESS && g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255 && idle(),
          "the pad is not player 2 (rc %u, B %u; player 1: buttons 0x%04X, rt %u, a %u, lx %d ly %d)",
          (unsigned)g_rc[1], g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_B], PAD.wButtons,
          ANALOG(RTRIGGER), ANALOG(A), PAD.sThumbLX, PAD.sThumbLY);
    SDL_JoystickClose(j);
    SDL_JoystickClose(p);
    SDL_JoystickDetachVirtual(1);
    SDL_JoystickDetachVirtual(0);
    run();

    /* Two of a model nobody has seen, plugged in together: both are opened. */
    attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 2, 2, 0, 0x1234, 0x7777);
    attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 2, 2, 0, 0x1234, 0x7777);
    settle();
    j = SDL_JoystickOpen(0);
    p = SDL_JoystickOpen(1);
    /* And a stick of two buttons takes its port with the trigger. */
    button(j, 0, 1);
    CHECK(ANALOG(RTRIGGER) == 255, "the first twin's trigger did not take player 1");
    button(p, 1, 1);
    CHECK(g_rc[1] == ERROR_SUCCESS && g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 255,
          "the second twin did not take player 2");
    SDL_JoystickClose(j);
    SDL_JoystickClose(p);
    SDL_JoystickDetachVirtual(1);
    SDL_JoystickDetachVirtual(0);
    run();
    xbox_InputSetPlayers(1);

    /* A throttle left at full: nothing, but the trigger on the same control works. */
    attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x1234, 0x5678);
    j = SDL_JoystickOpen(0);
    SDL_JoystickSetVirtualAxis(j, 3, -32768);
    SDL_JoystickClose(j);               /* opened anew it is where the lever was left */
    settle();
    j = SDL_JoystickOpen(0);
    CHECK(idle(), "a throttle left at full holds %u", ANALOG(RTRIGGER));
    button(j, 0, 1);
    CHECK(ANALOG(RTRIGGER) == 255, "no trigger beside a throttle left at full");
    button(j, 0, 0);
    CHECK(idle(), "the trigger woke the throttle: %u", ANALOG(RTRIGGER));
    SDL_JoystickClose(j);
    SDL_JoystickDetachVirtual(0);
    run();

    /* A throttle unit of its own: one lever, no buttons. */
    attach(SDL_JOYSTICK_TYPE_THROTTLE, 1, 0, 0, 0x1234, 0x8888);
    settle();
    CHECK(SDL_IsGameController(0), "a throttle unit is not opened");
    j = SDL_JoystickOpen(0);
    axis(j, 0, 32767);
    axis(j, 0, -32768);
    CHECK(ANALOG(RTRIGGER) == 255, "the throttle unit gives %u", ANALOG(RTRIGGER));
    SDL_JoystickClose(j);
    SDL_JoystickDetachVirtual(0);
    run();

    /* One of two axes, left at full, of a name SDL would read as its own: SDL
     * says 0 for both axes until it has heard of them. */
    attach(SDL_JOYSTICK_TYPE_THROTTLE, 2, 1, 0, 0x1234, 0x8889);
    run();
    CHECK(SDL_IsGameController(0), "the name kept the mapping out");
    j = SDL_JoystickOpen(0);
    axis(j, 0, -32768);
    settle();
    CHECK(idle(), "a two-axis throttle left at full holds %u", ANALOG(RTRIGGER));
    axis(j, 0, 32767);
    axis(j, 0, -32768);
    CHECK(ANALOG(RTRIGGER) == 255, "a two-axis throttle gives %u", ANALOG(RTRIGGER));
    SDL_JoystickClose(j);
    SDL_JoystickDetachVirtual(0);
    run();

    /* With players: a switch that is bound to nothing takes no port, a lever
     * with nothing to press beside it does, once it is moved. */
    xbox_InputSetPlayers(2);
    attach(SDL_JOYSTICK_TYPE_THROTTLE, 1, 3, 0, 0x1234, 0x888A);
    attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, 0x4444);
    j = SDL_JoystickOpen(0);
    SDL_JoystickSetVirtualAxis(j, 0, -30000);   /* where it was left */
    SDL_JoystickClose(j);
    settle();
    j = SDL_JoystickOpen(0);
    p = SDL_JoystickOpen(1);
    button(j, 2, 1);
    button(p, SDL_CONTROLLER_BUTTON_B, 1);
    button(p, SDL_CONTROLLER_BUTTON_B, 0);
    button(p, SDL_CONTROLLER_BUTTON_B, 1);
    CHECK(ANALOG(B) == 255, "a bound-to-nothing switch or a parked throttle took player 1");
    axis(j, 0, 32767);
    axis(j, 0, -32768);
    CHECK(g_rc[1] == ERROR_SUCCESS && g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255,
          "a moved throttle took no port");
    SDL_JoystickClose(j);
    SDL_JoystickClose(p);
    SDL_JoystickDetachVirtual(1);
    SDL_JoystickDetachVirtual(0);
    run();

    /* A lever moved before its device has a port counts once it has. */
    attach(SDL_JOYSTICK_TYPE_THROTTLE, 2, 0, 1, 0x1234, 0x888B);
    settle();
    j = SDL_JoystickOpen(0);
    axis(j, 0, 32767);
    axis(j, 0, -32768);
    SDL_JoystickSetVirtualHat(j, 0, SDL_HAT_UP);
    run();
    CHECK(ANALOG(RTRIGGER) == 255 && (PAD.wButtons & XBOX_GAMEPAD_DPAD_UP),
          "a lever moved before its port: rt %u, buttons 0x%04X", ANALOG(RTRIGGER), PAD.wButtons);
    SDL_JoystickClose(j);
    SDL_JoystickDetachVirtual(0);
    run();
    xbox_InputSetPlayers(1);

    /* A gamepad of the name and ids of a throttle unit is not one. */
    attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x1234, 0x8888);
    settle();
    p = SDL_JoystickOpen(0);
    axis(p, SDL_CONTROLLER_AXIS_LEFTX, 32767);
    axis(p, SDL_CONTROLLER_AXIS_LEFTX, -32768);
    CHECK(PAD.sThumbLX == -32768 && ANALOG(RTRIGGER) == 0, "a gamepad got a throttle: lx %d rt %u",
          PAD.sThumbLX, ANALOG(RTRIGGER));
    SDL_JoystickClose(p);
}

/* No window: a pad comes before the stick that was there; when the stick goes it
 * keeps its port and takes no second one. */
static void headless_unplug(SDL_Joystick *stick)
{
    SDL_Joystick *p;

    xbox_InputSetPlayers(2);
    attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, 0x4444);
    SDL_Delay(1100);                    /* the next look for devices */
    run();
    CHECK(g_rc[0] == ERROR_SUCCESS && g_rc[1] == ERROR_SUCCESS, "not both there: %u %u",
          (unsigned)g_rc[0], (unsigned)g_rc[1]);
    p = SDL_JoystickOpen(1);
    button(stick, 2, 1);
    CHECK(g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255 && idle(), "the stick did not move up for the pad");
    SDL_JoystickClose(stick);
    SDL_JoystickDetachVirtual(0);
    SDL_Delay(1100);
    run();
    button(p, SDL_CONTROLLER_BUTTON_B, 1);
    CHECK(ANALOG(B) == 255, "the pad lost its port");
    CHECK(g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 0, "the pad is on both ports");
    SDL_JoystickClose(p);
    SDL_JoystickDetachVirtual(0);

    /* Three pads and a stick, then a fourth pad: the stick gives way. */
    for (int i = 0; i < 3; i++)
        attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, 0x4444);
    attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x1234, 0x5678);
    SDL_Delay(1100);
    run();
    attach(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, 0x4444);
    SDL_Delay(1100);
    run();
    p = SDL_JoystickOpen(4);
    SDL_JoystickSetVirtualButton(p, SDL_CONTROLLER_BUTTON_B, 1);
    for (int i = 0; i < 4; i++) {
        memset(&g_st[1], 0, sizeof g_st[1]);
        g_rc[1] = xbox_InputGetState(3, &g_st[1]);
        SDL_Delay(2);
    }
    CHECK(g_rc[1] == ERROR_SUCCESS && g_st[1].Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255,
          "the fourth pad got no port beside a stick");
    SDL_JoystickClose(p);
}

int main(int argc, char **argv)
{
    const char *arm = argc > 1 ? argv[1] : "play";
    SDL_Joystick *j;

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
    if (attach(SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x1234, 0x5678) != 0) {
        printf("SKIP: no virtual joystick: %s\n", SDL_GetError());
        return 77;
    }
    if (SDL_IsGameController(0)) {
        printf("SKIP: this SDL maps a flight stick itself\n");
        return 77;
    }
    g_headless = !strcmp(arm, "headless");
    xbox_InputSetMainPump(!g_headless);
    xbox_InputInit();

    if (!strcmp(arm, "play")) {
        play();
    } else {
        j = SDL_JoystickOpen(0);
        settle();
        if (g_headless) {
            stick_drives(j, "headless");
            headless_unplug(j);
            j = NULL;
        } else if (!strcmp(arm, "rebind")) {            /* a=b0;rt=a3;dpad= */
            button(j, 0, 1);
            CHECK(ANALOG(A) == 255 && ANALOG(RTRIGGER) == 0, "the trigger is not A alone");
            button(j, 0, 0);
            axis(j, 3, -32768);
            axis(j, 3, 32767);
            CHECK(ANALOG(RTRIGGER) == 255, "the turned throttle: %u", ANALOG(RTRIGGER));
            axis(j, 3, -32768);
            SDL_JoystickSetVirtualHat(j, 0, SDL_HAT_UP);
            run();
            CHECK(idle(), "the unbound hat does something");
        } else {                                        /* off; claimed by the wheel code */
            CHECK(!SDL_IsGameController(0), "%s: made a controller", arm);
            button(j, 2, 1);
            axis(j, 1, -32768);
            CHECK(ANALOG(A) == 0 && PAD.sThumbLY == 0, "%s: the stick drives the pad", arm);
            if (!strcmp(arm, "claimed")) {
                axis(j, 0, 32767);
                CHECK(PAD.sThumbLX > 20000, "the wheel stopped steering: %d", PAD.sThumbLX);
            }
        }
        if (j)
            SDL_JoystickClose(j);
    }

    xbox_InputShutdown();
    printf("input_joystick %s: %d checks, %d failed\n", arm, g_checks, g_fail);
    return g_fail ? 1 : 0;
}
