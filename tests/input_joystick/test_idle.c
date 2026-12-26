/*
 * input_joystick test, the devices nobody touches: with a flight stick, pedals
 * or a wheel SDL cannot name plugged in and left alone, gamepads, prompts and
 * ports are what they are without them. The same session is played with and
 * without, and every step compared. See CMakeLists.txt.
 */
#include "input_backend.h"
#include "input_map.h"
#include "pad_glyphs.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void xbox_InputSetMainPump(int on);              /* src/input/xinput_device.c */
extern void xbox_InputPadEvent(const SDL_Event *ev);

static int g_fail, g_checks, g_headless;
static int g_late;              /* the devices say how they were left 60 ms after they are opened */
static Uint32 g_plugged;

#define PORTS 4
struct step {
    const char *what;
    DWORD rc[PORTS];
    XBOX_GAMEPAD pad[PORTS];
    int prompts;
};
static struct step g_step[96];
static int g_steps;

/* ---- the devices left alone ---- */

enum { STICK = 1, PEDALS = 2, WHEEL = 4, NAMED = 8 };
static struct idle {
    int kind;
    const char *name;
    SDL_JoystickType type;
    int naxes, nbuttons, nhats, pid;
    Sint16 rest[4];
    int held;                           /* a switch that stays down, or -1 */
    SDL_JoystickID id;
    SDL_Joystick *j;
} g_idle[] = {
    { STICK, "Idle Stick", SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x0001, { 3500, -900, 2500, -32768 }, 2, 0, NULL },
    { PEDALS, "Idle Rudder Pedals", SDL_JOYSTICK_TYPE_UNKNOWN, 3, 0, 0, 0x0002, { 32767, 32767, 3500, 0 }, -1, 0, NULL },
    { WHEEL, "Idle Device", SDL_JOYSTICK_TYPE_UNKNOWN, 2, 10, 0, 0x0003, { 200, 31900, 0, 0 }, -1, 0, NULL },
    { NAMED, "Idle Racing Wheel", SDL_JOYSTICK_TYPE_UNKNOWN, 3, 10, 1, 0x0004, { 3500, 0, 32767, 0 }, -1, 0, NULL },
};
#define IDLES ((int)(sizeof g_idle / sizeof g_idle[0]))

static int plug(const char *name, SDL_JoystickType type, int naxes, int nbuttons, int nhats, int vid, int pid)
{
    SDL_VirtualJoystickDesc d;
    memset(&d, 0, sizeof d);
    d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    d.type = (Uint16)type;
    d.naxes = (Uint16)naxes;
    d.nbuttons = (Uint16)nbuttons;
    d.nhats = (Uint16)nhats;
    d.vendor_id = (Uint16)vid;
    d.product_id = (Uint16)pid;
    d.name = name;
    return SDL_JoystickAttachVirtualEx(&d);
}

static void unplug(SDL_Joystick *j)
{
    SDL_JoystickID id = SDL_JoystickInstanceID(j);
    SDL_JoystickClose(j);
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_JoystickGetDeviceInstanceID(i) == id) {
            SDL_JoystickDetachVirtual(i);
            return;
        }
}

static void idle_plug(int kinds)
{
    for (int k = 0; k < IDLES; k++) {
        struct idle *d = &g_idle[k];
        int i;
        if (!(kinds & d->kind))
            continue;
        i = plug(d->name, d->type, d->naxes, d->nbuttons, d->nhats, 0x5151, d->pid);
        /* Where it was left, before anybody opens it. */
        d->j = SDL_JoystickOpen(i);
        if (g_late)
            continue;
        for (int a = 0; a < d->naxes; a++)
            SDL_JoystickSetVirtualAxis(d->j, a, d->rest[a]);
        if (d->held >= 0)
            SDL_JoystickSetVirtualButton(d->j, d->held, SDL_PRESSED);
        SDL_JoystickClose(d->j);
        d->j = SDL_JoystickOpen(i);
    }
    g_plugged = SDL_GetTicks();
}

static void idle_unplug(void)
{
    for (int k = 0; k < IDLES; k++)
        if (g_idle[k].j) {
            unplug(g_idle[k].j);
            g_idle[k].j = NULL;
        }
}

/* No axis of a real device is still. */
static void idle_jitter(int n)
{
    if (g_late && SDL_GetTicks() - g_plugged < 60)
        return;
    for (int k = 0; k < IDLES; k++)
        for (int a = 0; g_idle[k].j && a < g_idle[k].naxes; a++) {
            int v = g_idle[k].rest[a] + (n & 1 ? 1600 : -1600);
            if (a == 0 && g_idle[k].held >= 0)
                SDL_JoystickSetVirtualButton(g_idle[k].j, g_idle[k].held, SDL_PRESSED);
            SDL_JoystickSetVirtualAxis(g_idle[k].j, a, (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
        }
}

/* ---- the session ---- */

static struct step g_now;

static void run(void)
{
    static int n;
    for (int i = 0; i < 8; i++) {
        SDL_Event ev;
        idle_jitter(n++);
        if (!g_headless)
            while (SDL_PollEvent(&ev))
                xbox_InputPadEvent(&ev);
        for (DWORD p = 0; p < PORTS; p++) {
            XBOX_INPUT_STATE st;
            memset(&st, 0, sizeof st);
            g_now.rc[p] = xbox_InputGetState(p, &st);
            g_now.pad[p] = st.Gamepad;
        }
        SDL_Delay(2);
    }
    g_now.prompts = xbox_InputActivePadFamily();
}

static void step(const char *what)
{
    run();
    if (g_steps < (int)(sizeof g_step / sizeof g_step[0])) {
        g_step[g_steps] = g_now;
        g_step[g_steps++].what = what;
    }
}

/* Long enough for a device to be found and its rest known. */
static void settle(void)
{
    run();
    SDL_Delay(70);
    run();
    SDL_Delay(1100);            /* a port is looked at, and headless a device for, once a second */
    run();
    run();
}

static SDL_Joystick *pad_plug(int pid)
{
    return SDL_JoystickOpen(plug("Test Pad", SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX,
                                 SDL_CONTROLLER_BUTTON_MAX, 0, 0x3333, pid));
}

static void press(SDL_Joystick *p, int b, const char *what)
{
    SDL_JoystickSetVirtualButton(p, b, SDL_PRESSED);
    step(what);
    SDL_JoystickSetVirtualButton(p, b, SDL_RELEASED);
    step("let go");
}

static void push(SDL_Joystick *p, int a, int v, const char *what)
{
    SDL_JoystickSetVirtualAxis(p, a, (Sint16)v);
    step(what);
    SDL_JoystickSetVirtualAxis(p, a, (Sint16)(a >= SDL_CONTROLLER_AXIS_TRIGGERLEFT ? -32768 : 0));
    step("centred");
}

static void session(int kinds, int late)
{
    SDL_Joystick *p, *q;

    g_steps = 0;
    xbox_InputSetPlayers(1);
    xbox_InputSetFirstPadPort(0);
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
    if (!late)
        idle_plug(kinds);
    settle();
    step("nothing in the hand");
    p = pad_plug(0x0001);
    SDL_JoystickSetVirtualAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT, -32768);
    SDL_JoystickSetVirtualAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, -32768);
    settle();
    if (late) {
        idle_plug(kinds);
        settle();
    }
    step("one player, a pad");
    push(p, SDL_CONTROLLER_AXIS_LEFTX, -2500, "left x a little");
    push(p, SDL_CONTROLLER_AXIS_RIGHTX, -2500, "right x a little");
    push(p, SDL_CONTROLLER_AXIS_LEFTY, -25000, "left y");
    push(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 0, "right trigger half");
    press(p, SDL_CONTROLLER_BUTTON_B, "B");
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
    step("keyboard");
    push(p, SDL_CONTROLLER_AXIS_LEFTX, 25000, "pad again");

    xbox_InputSetPlayers(2);
    settle();
    q = pad_plug(0x0002);
    SDL_JoystickSetVirtualAxis(q, SDL_CONTROLLER_AXIS_TRIGGERLEFT, -32768);
    SDL_JoystickSetVirtualAxis(q, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, -32768);
    settle();
    step("two players");
    for (int i = 0; i < 2; i++) {       /* the first press only takes the port */
        press(p, SDL_CONTROLLER_BUTTON_A, "first pad A");
        press(q, SDL_CONTROLLER_BUTTON_B, "second pad B");
    }
    push(p, SDL_CONTROLLER_AXIS_LEFTX, -2500, "first pad left x a little");

    xbox_InputSetFirstPadPort(1);
    settle();
    for (int i = 0; i < 2; i++) {
        press(p, SDL_CONTROLLER_BUTTON_A, "from player 2: first pad A");
        press(q, SDL_CONTROLLER_BUTTON_B, "from player 2: second pad B");
    }
    xbox_InputSetFirstPadPort(0);
    settle();
    for (int i = 0; i < 2; i++) {
        press(p, SDL_CONTROLLER_BUTTON_A, "back: first pad A");
        press(q, SDL_CONTROLLER_BUTTON_B, "back: second pad B");
    }
    /* One player again: a tie goes to the same pad. */
    xbox_InputSetPlayers(1);
    settle();
    SDL_JoystickSetVirtualAxis(p, SDL_CONTROLLER_AXIS_LEFTX, 25000);
    SDL_JoystickSetVirtualAxis(q, SDL_CONTROLLER_AXIS_LEFTX, -25000);
    step("a tie");
    SDL_JoystickSetVirtualAxis(p, SDL_CONTROLLER_AXIS_LEFTX, 0);
    SDL_JoystickSetVirtualAxis(q, SDL_CONTROLLER_AXIS_LEFTX, 0);
    step("centred");
    xbox_InputSetPlayers(2);
    settle();

    unplug(p);
    settle();
    step("first pad gone");
    press(q, SDL_CONTROLLER_BUTTON_B, "second pad B alone");
    unplug(q);
    settle();
    step("no pad");
    idle_unplug();
    settle();
}

static void compare(const struct step *want, int n, const char *who)
{
    int said = 0;
    g_checks++;
    if (n != g_steps) {
        g_fail++;
        printf("FAIL %s: %d steps, not %d\n", who, g_steps, n);
        return;
    }
    for (int i = 0; i < n; i++) {
        const struct step *a = &want[i], *b = &g_step[i];
        g_checks++;
        for (int p = 0; p < PORTS; p++)
            if ((a->rc[p] != b->rc[p] || memcmp(&a->pad[p], &b->pad[p], sizeof a->pad[p])) && said++ < 8)
                printf("FAIL %s: step %d (%s), port %d: rc %u not %u, lx %d not %d, ly %d not %d, rx %d not %d, "
                       "a %u not %u, b %u not %u, rt %u not %u\n", who, i, a->what, p,
                       (unsigned)b->rc[p], (unsigned)a->rc[p], b->pad[p].sThumbLX, a->pad[p].sThumbLX,
                       b->pad[p].sThumbLY, a->pad[p].sThumbLY, b->pad[p].sThumbRX, a->pad[p].sThumbRX,
                       b->pad[p].bAnalogButtons[XBOX_BUTTON_A], a->pad[p].bAnalogButtons[XBOX_BUTTON_A],
                       b->pad[p].bAnalogButtons[XBOX_BUTTON_B], a->pad[p].bAnalogButtons[XBOX_BUTTON_B],
                       b->pad[p].bAnalogButtons[XBOX_BUTTON_RTRIGGER], a->pad[p].bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
        if (a->prompts != b->prompts && said++ < 8)
            printf("FAIL %s: step %d (%s): prompts %d not %d\n", who, i, a->what, b->prompts, a->prompts);
    }
    g_fail += said;
}

/* The session itself is worth comparing: the pads do reach their ports. */
static void session_is_real(const struct step *s, int n)
{
    int a0 = 0, b1 = 0, a1 = 0, b2 = 0, moved = 0;
    for (int i = 0; i < n; i++) {
        a0 |= !strcmp(s[i].what, "first pad A") && s[i].pad[0].bAnalogButtons[XBOX_BUTTON_A] == 255;
        b1 |= !strcmp(s[i].what, "second pad B") && s[i].pad[1].bAnalogButtons[XBOX_BUTTON_B] == 255;
        a1 |= !strcmp(s[i].what, "from player 2: first pad A") && s[i].pad[1].bAnalogButtons[XBOX_BUTTON_A] == 255
              && s[i].pad[0].bAnalogButtons[XBOX_BUTTON_A] == 0;
        b2 |= !strcmp(s[i].what, "from player 2: second pad B") && s[i].pad[2].bAnalogButtons[XBOX_BUTTON_B] == 255;
        moved |= !strcmp(s[i].what, "left x a little") && s[i].pad[0].sThumbLX < 0;
    }
    g_checks += 5;
    if (!a0 || !b1 || !a1 || !b2 || !moved) {
        g_fail++;
        printf("FAIL the pads alone: port 1 A %d, port 2 B %d; from player 2: A %d, B %d; left x %d\n",
               a0, b1, a1, b2, moved);
    }
}

/* Used and let go again, a device is as good as not there either. */
static void used(int kind, int a, int v, const char *who)
{
    struct idle *d = g_idle;
    SDL_Joystick *p;
    int prompts;

    while (d->kind != kind)
        d++;
    xbox_InputSetPlayers(1);
    idle_plug(kind);
    p = pad_plug(0x0001);
    settle();
    d->rest[a] = (Sint16)(d->rest[a] + v);      /* moved, and back */
    run();
    d->rest[a] = (Sint16)(d->rest[a] - v);
    SDL_Delay(5);
    run();
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
    run();
    prompts = g_now.prompts;
    SDL_JoystickSetVirtualAxis(p, a, -2500);
    run();
    g_checks += 2;
    if ((a ? -1 - g_now.pad[0].sThumbLY : g_now.pad[0].sThumbLX) != -2500) {
        g_fail++;
        printf("FAIL %s let go: the pad's axis %d gives %d, %d\n", who, a, g_now.pad[0].sThumbLX, g_now.pad[0].sThumbLY);
    }
    if (prompts != XBOX_PAD_FAMILY_KEYBOARD) {
        g_fail++;
        printf("FAIL %s let go: its noise took the prompts\n", who);
    }
    unplug(p);
    idle_unplug();
    settle();
}

/* A pad plugged in again plays, though the one that stayed took its port. */
static void pads_back(void)
{
    SDL_Joystick *p[3];

    xbox_InputSetFirstPadPort(1);
    xbox_InputSetPlayers(2);
    for (int i = 0; i < 2; i++)
        p[i] = pad_plug(0x0020 + i);
    settle();
    xbox_InputSetFirstPadPort(0);
    settle();
    unplug(p[0]);
    settle();
    p[0] = pad_plug(0x0020);
    settle();
    SDL_JoystickSetVirtualButton(p[0], SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
    SDL_JoystickSetVirtualButton(p[1], SDL_CONTROLLER_BUTTON_A, SDL_PRESSED);
    run();
    g_checks++;
    if (g_now.pad[0].bAnalogButtons[XBOX_BUTTON_A] != 255 || g_now.pad[0].bAnalogButtons[XBOX_BUTTON_B]
            || g_now.pad[1].bAnalogButtons[XBOX_BUTTON_B] != 255 || g_now.pad[1].bAnalogButtons[XBOX_BUTTON_A]) {
        g_fail++;
        printf("FAIL a pad is back: it is not player 2, or not alone there\n");
    }
    unplug(p[0]);
    unplug(p[1]);
    settle();

    xbox_InputSetFirstPadPort(1);
    for (int i = 0; i < 3; i++)
        p[i] = pad_plug(0x0020 + i);
    settle();
    xbox_InputSetPlayers(1);
    settle();
    unplug(p[0]);
    unplug(p[1]);
    settle();
    p[0] = pad_plug(0x0020);
    settle();
    SDL_JoystickSetVirtualButton(p[0], SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
    SDL_JoystickSetVirtualButton(p[2], SDL_CONTROLLER_BUTTON_A, SDL_PRESSED);
    run();
    g_checks++;
    if (g_now.pad[1].bAnalogButtons[XBOX_BUTTON_A] != 255 || g_now.pad[1].bAnalogButtons[XBOX_BUTTON_B] != 255) {
        g_fail++;
        printf("FAIL one player, a pad is back: a %u, b %u\n", g_now.pad[1].bAnalogButtons[XBOX_BUTTON_A],
               g_now.pad[1].bAnalogButtons[XBOX_BUTTON_B]);
    }
    unplug(p[0]);
    unplug(p[2]);
    settle();
    xbox_InputSetFirstPadPort(0);
    xbox_InputSetPlayers(2);
    settle();
}


/* No window, no joystick: what a gamepad alone had, it has. */
static void pads_alone(void)
{
    SDL_Joystick *p[4];

    xbox_InputSetFirstPadPort(0);
    xbox_InputSetPlayers(1);
    for (int i = 0; i < 4; i++)
        p[i] = pad_plug(0x0010 + i);
    settle();
    xbox_InputSetFirstPadPort(1);       /* one player: all four still play */
    settle();
    SDL_JoystickSetVirtualButton(p[3], SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
    run();
    g_checks++;
    if (g_now.pad[1].bAnalogButtons[XBOX_BUTTON_B] != 255) {
        g_fail++;
        printf("FAIL one player from port 2: the fourth pad is gone\n");
    }
    SDL_JoystickSetVirtualButton(p[3], SDL_CONTROLLER_BUTTON_B, SDL_RELEASED);
    xbox_InputSetPlayers(2);            /* three ports for four: and all four again */
    settle();
    xbox_InputSetPlayers(1);
    settle();
    SDL_JoystickSetVirtualButton(p[3], SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
    run();
    g_checks++;
    if (g_now.pad[1].bAnalogButtons[XBOX_BUTTON_B] != 255) {
        g_fail++;
        printf("FAIL one player again: the fourth pad is gone\n");
    }
    xbox_InputSetPlayers(2);            /* and port 1 is the keyboard's */
    settle();
    g_checks++;
    if (g_now.pad[0].bAnalogButtons[XBOX_BUTTON_B]) {
        g_fail++;
        printf("FAIL from player 2: a pad is on port 1\n");
    }
    SDL_JoystickSetVirtualButton(p[3], SDL_CONTROLLER_BUTTON_B, SDL_RELEASED);
    xbox_InputSetFirstPadPort(0);
    xbox_InputSetPlayers(2);
    settle();
    unplug(p[2]);
    unplug(p[3]);
    settle();
    unplug(p[0]);
    settle();
    SDL_JoystickSetVirtualButton(p[1], SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
    run();
    g_checks++;
    if (g_now.pad[0].bAnalogButtons[XBOX_BUTTON_B] != 255) {
        g_fail++;
        printf("FAIL the first pad went: nobody is player 1\n");
    }
    SDL_JoystickSetVirtualButton(p[1], SDL_CONTROLLER_BUTTON_B, SDL_RELEASED);
    unplug(p[1]);
    settle();
    pads_back();
}

/* The title goes on reading a pad while the window's thread is busy: how a
 * joystick was left is not settled by what SDL knew before. */
static void late_pump(void)
{
    SDL_Joystick *p;

    xbox_InputSetPlayers(1);
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
    p = pad_plug(0x0001);
    settle();
    g_late = 1;
    idle_plug(STICK | WHEEL);
    run();                              /* opened, and nothing told yet */
    g_headless = 1;
    for (int i = 0; i < 20; i++) {      /* reads, no events */
        run();
        SDL_Delay(20);
    }
    g_headless = 0;
    settle();
    g_late = 0;
    g_checks++;
    if (g_now.pad[0].bAnalogButtons[XBOX_BUTTON_A] || g_now.pad[0].bAnalogButtons[XBOX_BUTTON_RTRIGGER]
            || g_now.pad[0].sThumbLX || g_now.pad[0].sThumbLY != -1 || g_now.prompts != XBOX_PAD_FAMILY_KEYBOARD) {
        g_fail++;
        printf("FAIL a late window thread: a %u, rt %u, lx %d, ly %d, prompts %d\n",
               g_now.pad[0].bAnalogButtons[XBOX_BUTTON_A], g_now.pad[0].bAnalogButtons[XBOX_BUTTON_RTRIGGER],
               g_now.pad[0].sThumbLX, g_now.pad[0].sThumbLY, g_now.prompts);
    }
    unplug(p);
    idle_unplug();
    settle();
}

/* SDL tells nothing of a joystick while no window has the focus: how one was
 * left then is only known after. */
static void focus(void)
{
    static const struct idle left = { STICK, "Idle Focus", SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x0005,
                                      { 3500, 0, 0, -32768 }, 2, 0, NULL };
    struct idle keep = g_idle[0];
    SDL_Joystick *p;
    SDL_Event ev;

    for (int wheel = 0; wheel < 2; wheel++) {
        g_idle[0] = left;
        g_idle[0].pid += wheel;
        memset(g_idle[0].rest, 0, sizeof left.rest);    /* what SDL says meanwhile */
        g_idle[0].held = -1;
        xbox_InputSetPlayers(1);
        xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
        idle_plug(STICK);
        settle();
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_WINDOWEVENT;
        if (wheel) {                    /* the first time there was no word of it */
            ev.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
            xbox_InputPadEvent(&ev);
        }
        /* The title may look before the window's thread says so. */
        g_idle[0].rest[3] = -32768;
        g_headless = 1;                 /* no event taken out yet */
        run();
        SDL_JoystickUpdate();
        run();
        g_headless = 0;
        ev.window.event = SDL_WINDOWEVENT_FOCUS_GAINED;
        ev.window.timestamp = SDL_GetTicks();
        xbox_InputPadEvent(&ev);
        memcpy(g_idle[0].rest, left.rest, sizeof left.rest);
        if (wheel)
            g_idle[0].rest[1] = 31900;
        else
            g_idle[0].held = left.held;
        settle();
        xbox_InputSetPlayers(2);
        p = pad_plug(0x0001);
        settle();
        SDL_JoystickSetVirtualButton(p, SDL_CONTROLLER_BUTTON_B, SDL_PRESSED);
        run();
        SDL_JoystickSetVirtualButton(p, SDL_CONTROLLER_BUTTON_B, SDL_RELEASED);
        run();
        g_checks++;
        if (g_now.rc[1] == ERROR_SUCCESS || g_now.pad[0].bAnalogButtons[XBOX_BUTTON_A]
                || g_now.pad[0].bAnalogButtons[XBOX_BUTTON_RTRIGGER] || g_now.pad[0].sThumbLY != -1) {
            g_fail++;
            printf("FAIL the focus came: a %s left alone is in (port 2 rc %u, a %u, rt %u, ly %d)\n",
                   wheel ? "wheel" : "stick", (unsigned)g_now.rc[1], g_now.pad[0].bAnalogButtons[XBOX_BUTTON_A],
                   g_now.pad[0].bAnalogButtons[XBOX_BUTTON_RTRIGGER], g_now.pad[0].sThumbLY);
        }
        unplug(p);
        idle_unplug();
        settle();
    }
    g_idle[0] = keep;
}

int main(int argc, char **argv)
{
    static struct step want[sizeof g_step / sizeof g_step[0]];
    static const struct { int kinds, late; const char *who; } with[] = {
        { 0, 0, "nothing, again" }, { STICK, 0, "a stick" }, { PEDALS, 0, "pedals" },
        { WHEEL, 0, "a wheel with no name" }, { NAMED, 0, "a wheel by name only" },
        { STICK | PEDALS | WHEEL | NAMED, 0, "all of them" }, { STICK | PEDALS | WHEEL | NAMED, 1, "all, plugged in late" },
    };
    int n;

    setenv("SDL_JOYSTICK_HIDAPI", "0", 1);
    setenv("SDL_JOYSTICK_MFI", "0", 1);
    setenv("SDL_JOYSTICK_IOKIT", "0", 1);
    setenv("SDL_JOYSTICK_LINUX_CLASSIC", "0", 1);
    if (SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        printf("SKIP: SDL_Init: %s\n", SDL_GetError());
        return 77;
    }
    SDL_JoystickUpdate();
    if (SDL_NumJoysticks() != 0 || plug("Idle Stick", SDL_JOYSTICK_TYPE_FLIGHT_STICK, 4, 12, 1, 0x5151, 0x7f) != 0) {
        printf("SKIP: a real joystick is listed, or there are no virtual ones\n");
        return 77;
    }
    SDL_JoystickDetachVirtual(0);
    g_headless = argc > 1 && strstr(argv[1], "headless") != NULL;
    g_late = argc > 1 && strstr(argv[1], "late") != NULL;
    xbox_InputSetMainPump(!g_headless);
    xbox_InputInit();

    session(0, 0);
    session(0, 0);
    n = g_steps;
    memcpy(want, g_step, sizeof want);
    session_is_real(want, n);
    for (size_t i = 0; i < sizeof with / sizeof with[0]; i++) {
        session(with[i].kinds, with[i].late);
        compare(want, n, with[i].who);
    }
    if (g_headless) {
        pads_alone();
    } else {
        late_pump();
        focus();
    }
    used(STICK, 0, -25000, "a stick");
    used(WHEEL, 1, -50000, "a pedal");
    xbox_InputShutdown();
    printf("input_joystick %s: %d checks, %d failed\n", argc > 1 ? argv[1] : "idle", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
