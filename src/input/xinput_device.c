/**
 * Xbox Input Compatibility Layer
 *
 * The host backends behind input_core.c (input_backend.h): each one reads
 * a host pad and maps it to the Duke layout through the table in
 * input_map.c, so both hosts map controls the same way.
 *
 *   _WIN32 -> Windows XInput (also Proton/Wine)
 *   POSIX  -> SDL2 GameController
 */

#include "input_backend.h"
#include "recomp_env.h"
#include "input_map.h"
#include "keyboard.h"
#include "wheel_pad.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ======================================================================== */
#if defined(_WIN32) && !defined(XBOXRECOMP_WIN_VULKAN)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#include <string.h>
#include "pad_glyphs.h"
#pragma comment(lib, "xinput.lib")

/* The keyboard on port 0 is shared with the SDL backend (keyboard.c); the
 * window procedures in fb_present.c and nv2a_pb_d3d11.c record the keys. */

_Static_assert(sizeof(XINPUT_GAMEPAD) == sizeof(XBOX_HOST_XINPUT_GAMEPAD)
               && offsetof(XINPUT_GAMEPAD, bLeftTrigger) == offsetof(XBOX_HOST_XINPUT_GAMEPAD, bLeftTrigger)
               && offsetof(XINPUT_GAMEPAD, sThumbRY) == offsetof(XBOX_HOST_XINPUT_GAMEPAD, sThumbRY),
               "XBOX_HOST_XINPUT_GAMEPAD must match XINPUT_GAMEPAD");

/* One player: every host pad, merged. XInputGetState on an empty user index is
 * slow, so an empty one is asked once a second. */
static DWORD xi_read_merged(XBOX_HOST_XINPUT_GAMEPAD *pad, DWORD *packet)
{
    static ULONGLONG last[XUSER_MAX_COUNT];
    static BYTE empty[XUSER_MAX_COUNT];
    ULONGLONG now = GetTickCount64();
    DWORD rc = ERROR_DEVICE_NOT_CONNECTED, sum = 0;

    memset(pad, 0, sizeof *pad);
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        XINPUT_STATE xi;
        XBOX_HOST_XINPUT_GAMEPAD one;
        if (empty[i] && now - last[i] < 1000)
            continue;
        last[i] = now;
        empty[i] = XInputGetState(i, &xi) != ERROR_SUCCESS;
        if (empty[i])
            continue;
        memcpy(&one, &xi.Gamepad, sizeof one);
        xbox_InputMergeXInput(pad, &one);
        sum += xi.dwPacketNumber;
        rc = ERROR_SUCCESS;
    }
    *packet = sum;
    return rc;
}

static DWORD xi_get_state(DWORD port, XBOX_INPUT_STATE *out)
{
    XINPUT_STATE xi;
    XBOX_HOST_XINPUT_GAMEPAD pad;
    DWORD rc;

    /* Input > First controller: player 2 leaves port 0 to the keyboard. */
    if (port < (DWORD)xbox_InputFirstPadPort())
        return ERROR_DEVICE_NOT_CONNECTED;
    if (xbox_InputPadsMerged()) {
        if (port != (DWORD)xbox_InputFirstPadPort())
            return ERROR_DEVICE_NOT_CONNECTED;
        rc = xi_read_merged(&pad, &out->dwPacketNumber);
        if (rc != ERROR_SUCCESS)
            return rc;
    } else {
        rc = XInputGetState(port - xbox_InputFirstPadPort(), &xi);
        if (rc != ERROR_SUCCESS)
            return rc;
        memcpy(&pad, &xi.Gamepad, sizeof pad);
        out->dwPacketNumber = xi.dwPacketNumber;
    }
    if (xbox_InputFaceLayoutNintendo())
        xbox_InputMirrorFaceXInput(&pad);
    xbox_InputMapXInput(&pad, &out->Gamepad);
    /* XInput has no per-press event: a pad button held after the keyboard
     * was last used makes the pad the device in use again (an XInput pad is
     * an Xbox 360 / One / Series one). */
    if (xbox_InputActivePadFamily() == XBOX_PAD_FAMILY_KEYBOARD
            && (out->Gamepad.wButtons || memchr(out->Gamepad.bAnalogButtons, 0xFF, 8)))
        xbox_InputSetActivePad(XBOX_PAD_FAMILY_XBOX_MODERN, 0);
    return ERROR_SUCCESS;
}

static DWORD xi_set_state(DWORD port, const XBOX_VIBRATION *v)
{
    XINPUT_VIBRATION xv;
    xv.wLeftMotorSpeed  = v->wLeftMotorSpeed;
    xv.wRightMotorSpeed = v->wRightMotorSpeed;
    if (port < (DWORD)xbox_InputFirstPadPort())
        return ERROR_DEVICE_NOT_CONNECTED;
    if (xbox_InputPadsMerged()) {
        DWORD rc = ERROR_DEVICE_NOT_CONNECTED;
        if (port != (DWORD)xbox_InputFirstPadPort())
            return rc;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++)     /* rumble on all */
            if (XInputSetState(i, &xv) == ERROR_SUCCESS)
                rc = ERROR_SUCCESS;
        return rc;
    }
    return XInputSetState(port - xbox_InputFirstPadPort(), &xv);
}

static uint64_t xi_now_ms(void) { return GetTickCount64(); }

/* Under Wine XInputGetState has been seen to return ERROR_SUCCESS and an
 * idle pad for an empty user index. If a Wine/Proton build does that, the
 * connection probe has to move to XInputGetCapabilities. */
const xbox_input_backend xbox_input_host_backend = {
    NULL, xi_get_state, xi_set_state, xbox_InputKeyboardPoll, xi_now_ms, NULL
};

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  SDL2 GameController backend  ===================== */
/* ======================================================================== */

#include <SDL.h>
#include "pad_glyphs.h"
#include "mkb_input.h"
#include "joy_map.h"
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include "../platform/xr_log.h"   /* the print gate (also force-included) */

#define PAD_OPEN_MAX 8
static struct {
    SDL_GameController *c;
    SDL_JoystickID id;
    int port;                         /* -1: no input yet */
} g_open[PAD_OPEN_MAX];

/* Port -> controller. Read by the pad thread (OHCI) under g_pads_lock;
 * changed only by the thread that pumps SDL events (or, headless, by the
 * pad thread itself). */
static SDL_GameController *g_pads[XBOX_MAX_CONTROLLERS];
static pthread_mutex_t g_pads_lock = PTHREAD_MUTEX_INITIALIZER;
/* sdl_shutdown ran: the pads are closed and none is opened again. Under
 * g_pads_lock. */
static int g_pads_closed;
/* How long the stop is given to reach the devices before the pads close. */
#define XBOX_RUMBLE_FLUSH_MS 40
/* A pad that was playing a rumble a moment ago may still have its stop
 * waiting inside SDL (see sdl_shutdown): the stop is given this long to go
 * out while SDL is updated. SDL's Xbox One driver sends one rumble packet
 * per 50 ms on Bluetooth (HIDAPI_DriverXboxOne_UpdateRumble, 10 ms on USB)
 * and holds a newer one back until its next update; the packet itself gets
 * the rumble thread and the close another 30 ms. */
#define XBOX_RUMBLE_SETTLE_MS 150
/* A rumble that ended longer ago than this has had its stop sent by the
 * title's own polling: no settling at the end. */
#define XBOX_RUMBLE_RECENT_MS 600
static uint64_t sdl_now_ms(void);
/* When a nonzero level was last given to a pad (0: never). Under
 * g_pads_lock. */
static uint64_t g_last_on_ms;

/* Set by the window (src/video/fb_present_sdl.c) when the process main thread
 * runs the SDL event loop. Its SDL_PumpEvents already updates the
 * controllers, so this side only reads them: one event loop, not two threads
 * racing to pump. */
static volatile int g_main_pump;
void xbox_InputSetMainPump(int on) { g_main_pump = on; }
int xbox_InputMainPumpActive(void) { return g_main_pump; }

/* Whether a controller is open, i.e. whether SDL may still be in use here. */
int xbox_InputAnyOpen(void)
{
    int any = 0;
    pthread_mutex_lock(&g_pads_lock);
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++)
        if (g_pads[i])
            any = 1;
    for (int k = 0; k < PAD_OPEN_MAX; k++)
        if (g_open[k].c)
            any = 1;
    pthread_mutex_unlock(&g_pads_lock);
    return any;
}
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

_Static_assert(SDL_CONTROLLER_BUTTON_A == XBOX_SDL_BUTTON_A
               && SDL_CONTROLLER_BUTTON_START == XBOX_SDL_BUTTON_START
               && SDL_CONTROLLER_BUTTON_LEFTSHOULDER == XBOX_SDL_BUTTON_LEFTSHOULDER
               && SDL_CONTROLLER_BUTTON_DPAD_RIGHT == XBOX_SDL_BUTTON_DPAD_RIGHT,
               "XBOX_SDL_BUTTON_* must match SDL_GameControllerButton");
_Static_assert(SDL_CONTROLLER_AXIS_LEFTX == XBOX_SDL_AXIS_LEFTX
               && SDL_CONTROLLER_AXIS_RIGHTY == XBOX_SDL_AXIS_RIGHTY
               && SDL_CONTROLLER_AXIS_TRIGGERRIGHT == XBOX_SDL_AXIS_TRIGGERRIGHT,
               "XBOX_SDL_AXIS_* must match SDL_GameControllerAxis");

/* ── With a window: every game controller open, ports by first input ──
 *
 * The window's thread pumps SDL events, and everything that opens, closes
 * or enumerates controllers happens there (xbox_InputPadEvent): under
 * sdl2-compat a joystick call from a second thread races the event pump
 * (fb_present_sdl.c, BO-76). Every attached game controller is opened, and
 * a port goes to a controller when it first presses a button: player 1 is
 * the pad the player picked up. (Not an axis: a device whose trigger rests
 * at full, a mapping off by a sign, would take port 1 by doing nothing.)
 * Ports in SDL's device order put some other device on port 1 on the
 * Bazzite and the Steam Controller (Steam Input's virtual pad) on port 2,
 * while the title reads player 1. Hotplug: a controller added is opened,
 * one removed frees its port.
 *
 * That is for a title with players to tell apart. With one player
 * (xbox_InputPadsMerged) no port is claimed: every controller open feeds the
 * first port, whichever pressed first and whatever came and went, so a silent
 * device a handheld also lists costs nothing.
 *
 * Without a window (headless, nothing pumps) the pad thread opens the
 * controllers present at its first read, in device order, as before. */
static void pad_rest_forget(SDL_GameController *c);

static void pad_describe(SDL_GameController *c, char *out, size_t n)
{
    SDL_Joystick *j = SDL_GameControllerGetJoystick(c);
    const char *name = SDL_GameControllerName(c);
    snprintf(out, n, "\"%s\" %04x:%04x player %d", name ? name : "?",
             SDL_GameControllerGetVendor(c), SDL_GameControllerGetProduct(c),
             j ? SDL_JoystickGetPlayerIndex(j) : -1);
}

/* The pad whose prompts the title should draw (pad_glyphs.h): this one
 * pressed a button, or is the first one of a headless run. SDL's own type
 * first, the USB ids for what it has no type for. A Nintendo pad's face
 * buttons come by their printed letters when SDL's hint says so (its
 * default). */
static void pad_active(SDL_GameController *c)
{
    static SDL_GameController *last;
    static int said;
    xbox_pad_family f = XBOX_PAD_FAMILY_XBOX;
    const char *sd = getenv("SteamDeck");
    int labels = 0;

    if (!c)
        return;
    switch (SDL_GameControllerGetType(c)) {
    case SDL_CONTROLLER_TYPE_XBOX360:
    case SDL_CONTROLLER_TYPE_XBOXONE:
        f = XBOX_PAD_FAMILY_XBOX_MODERN;
        break;
    case SDL_CONTROLLER_TYPE_PS3:
    case SDL_CONTROLLER_TYPE_PS4:
        f = XBOX_PAD_FAMILY_PLAYSTATION;
        break;
    case SDL_CONTROLLER_TYPE_PS5:
        f = XBOX_PAD_FAMILY_PLAYSTATION5;
        break;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
#if SDL_VERSION_ATLEAST(2, 24, 0)
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
#endif
        f = XBOX_PAD_FAMILY_NINTENDO;
        labels = SDL_GetHintBoolean(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, SDL_TRUE)
                     == SDL_TRUE;
        break;
    default:
        break;
    }
    f = xbox_PadFamilyFromIds(f, SDL_GameControllerGetVendor(c),
                              SDL_GameControllerGetProduct(c), SDL_GameControllerName(c),
                              sd && sd[0] == '1');
    if (c != last || !said) {
        static const char *const fam[] = { "unknown (xbox original)", "xbox modern", "playstation", "nintendo", "steam", "playstation 5 (DualSense)", "none", "keyboard" };
        char d[160];
        const char *name = SDL_GameControllerName(c);
        snprintf(d, sizeof d, "\"%s\" %04x:%04x", name ? name : "?",
                 SDL_GameControllerGetVendor(c), SDL_GameControllerGetProduct(c));
        fprintf(stderr, "[INPUT] controller %s in use: family %s (SDL type %d)\n", d, fam[f],
                (int)SDL_GameControllerGetType(c));
        last = c;
        said = 1;
    }
    xbox_InputSetActivePad(f, labels);
}

/* The models joy_adopt gave a mapping, for as long as SDL keeps it (a second
 * one of a model, or the same one plugged in again, finds it there), and the
 * open devices of those models. Under g_pads_lock. */
static struct joy_model {
    struct joy_model *next;
    SDL_JoystickGUID guid;
    xbox_joy_levers levers;
    char map[2048];                     /* as given to SDL */
} *g_joy_model;
static struct joy_open {
    SDL_GameController *c;
    SDL_Joystick *j;
    SDL_JoystickID id;
    const struct joy_model *m;
    Uint32 opened;                      /* SDL_GetTicks */
    int settled;                        /* listened to for long enough, */
    Uint32 settled_at;                  /* then */
    int asked;                          /* the window's thread is to look */
    int wheel;                          /* rests like one after all: left alone */
    struct { int16_t rest, at; uint8_t known, moved; } axis[XBOX_JOY_AXES];
    uint8_t hat[10];                    /* as last heard in an event, */
    unsigned down;                      /* and the controls an axis presses (a bit each) */
    XBOX_HOST_SDL_GAMEPAD pad;          /* what it gives now */
    int awake;                          /* used since it was opened: until then it is not there */
} g_joy[PAD_OPEN_MAX + XBOX_MAX_CONTROLLERS];

/* The model whose mapping SDL uses for a device. It takes one for another
 * firmware version of the model too, so it is asked what it uses; map is
 * its answer, freed here. */
static const struct joy_model *joy_model_of(SDL_JoystickGUID g, char *map)
{
    const struct joy_model *m = map && strlen(map) > 32 ? g_joy_model : NULL;

    for (; m; m = m->next) {
        /* The GUID but for a checksum of the name (2-3) and the version
         * (12-13), then the name and all that is bound. */
        size_t n = strlen(m->map + 32);
        const char *end;
        if (strlen(map) < 32 + n)
            continue;
        end = map + 32 + n;
        if (!memcmp(m->guid.data, g.data, 2) && !memcmp(m->guid.data + 4, g.data + 4, 8)
                && !memcmp(m->guid.data + 14, g.data + 14, 2) && !strncmp(map + 32, m->map + 32, n)
                && (!*end || !strncmp(end, "platform:", 9) || !strncmp(end, "crc:", 4)))
            break;
    }
    SDL_free(map);
    return m;
}

static const struct joy_model *joy_model_at(int i)
{
    return joy_model_of(SDL_JoystickGetDeviceGUID(i), SDL_GameControllerMappingForDeviceIndex(i));
}

static struct joy_open *joy_of(SDL_GameController *c)
{
    for (int k = 0; c && k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        if (g_joy[k].c == c)
            return &g_joy[k];
    return NULL;
}

static void joy_update(struct joy_open *o, Uint32 now, int fresh);

/* A controller was opened: one of those models is remembered as such. */
static void joy_opened(SDL_GameController *c)
{
    SDL_Joystick *j = c ? SDL_GameControllerGetJoystick(c) : NULL;
    const struct joy_model *m = j ? joy_model_of(SDL_JoystickGetGUID(j), SDL_GameControllerMapping(c))
                                  : NULL;

    if (!m || joy_of(c))
        return;
    for (int k = 0; k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        if (!g_joy[k].c) {
            memset(&g_joy[k], 0, sizeof g_joy[k]);
            g_joy[k].c = c;
            g_joy[k].j = j;
            g_joy[k].m = m;
            g_joy[k].id = SDL_JoystickInstanceID(j);
            g_joy[k].opened = SDL_GetTicks();
            SDL_JoystickSetPlayerIndex(j, -1);      /* the pads' lights count without it */
            joy_update(&g_joy[k], g_joy[k].opened, 1);
            return;
        }
}

/* The window lost the focus: SDL keeps a joystick's input to itself until one
 * has it again (unless its hint says otherwise). Under g_pads_lock. */
static int g_joy_unwatched;
/* The event that has the window's thread settle the devices (joy_update_all). */
static Uint32 g_joy_look;

/* How long after it is opened a device is only listened to: what is down or
 * off centre by then was left so (a switch, a throttle, a pedal's rest). The
 * first look after that is still part of it, however late. */
#define JOY_SETTLE_MS 250
/* An axis moved, and is not just noisy. */
#define JOY_MOVED 8000

static void pad_read(SDL_GameController *c, XBOX_HOST_SDL_GAMEPAD *pad);
static void pad_rest_filter(SDL_GameController *c, XBOX_HOST_SDL_GAMEPAD *pad, int settling);

/* The controls (joy_map.h's order) an axis presses, for the raw values. */
static unsigned joy_pressed(const struct joy_open *o)
{
    unsigned down = 0;

    for (int t = XBOX_SDL_AXIS_COUNT; t < XBOX_JOY_CONTROLS; t++)
        for (int i = 0; i < XBOX_JOY_INPUTS; i++) {
            const xbox_joy_lever *v = &o->m->levers.t[t][i];
            if (v->axis >= 0 && o->axis[v->axis].moved
                    && xbox_JoyLeverValue(v, SDL_JoystickGetAxis(o->j, v->axis)) >= XBOX_JOY_PRESSED)
                down |= 1u << t;
        }
    return down;
}

/* What the device gives, into o->pad: nothing for what is as it was found. Its
 * buttons and hats come from SDL's mapping, its axes from here. A stick's axis
 * counts from its rest; a lever stays where it is put, so it counts from its
 * first move on. fresh: SDL has just heard the devices; without that nothing
 * is taken for settled. Under g_pads_lock. */
static void joy_update(struct joy_open *o, Uint32 now, int fresh)
{
    static const uint8_t button[XBOX_JOY_CONTROLS - XBOX_SDL_AXIS_COUNT] = {
        SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_BACK,
        SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK,
        SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
        SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
    };
    const xbox_joy_levers *l = &o->m->levers;
    int settling = !o->settled, naxes = SDL_JoystickNumAxes(o->j);
    unsigned down;

    if (o->wheel)
        return;
    if (g_joy_unwatched) {                      /* SDL says nothing true now */
        memset(&o->pad, 0, sizeof o->pad);
        return;
    }
    for (int a = 0; a < naxes && a < XBOX_JOY_AXES; a++) {
        Sint16 first, raw = SDL_JoystickGetAxis(o->j, a);
        if (((settling && !o->axis[a].moved) || !o->axis[a].known) && SDL_JoystickGetAxisInitialState(o->j, a, &first)) {
            o->axis[a].known = 1;
            o->axis[a].rest = o->axis[a].at = settling ? raw : first;
        }
        if (o->axis[a].known && !settling && abs(raw - o->axis[a].rest) >= JOY_MOVED)
            o->axis[a].moved = 1;
    }
    pad_read(o->c, &o->pad);
    pad_rest_filter(o->c, &o->pad, settling);
    if (settling) {
        memset(&o->pad, 0, sizeof o->pad);
        o->settled = fresh && (Sint32)(now - o->opened) >= JOY_SETTLE_MS;
        o->settled_at = now;
        /* What joy_adopt could not see yet. */
        if (o->settled && l->stick && (abs((int)o->axis[0].rest) >= XBOX_JOY_END
                                       || abs((int)o->axis[1].rest) >= XBOX_JOY_END)) {
            o->wheel = 1;
            XR_NOTICE("[INPUT] joystick \"%s\" rests at an end like a wheel's pedal: left alone\n",
                      SDL_JoystickName(o->j) ? SDL_JoystickName(o->j) : "?");
        }
        return;
    }
    for (int t = 0; t < XBOX_SDL_AXIS_COUNT; t++)
        for (int i = 0; i < XBOX_JOY_INPUTS; i++) {
            const xbox_joy_lever *v = &l->t[t][i];
            int got = 0, moved, rest;
            if (v->axis < 0 || !o->axis[v->axis].known)
                continue;
            moved = o->axis[v->axis].moved;
            rest = o->axis[v->axis].rest;
            if (t >= XBOX_SDL_AXIS_TRIGGERLEFT)
                got = moved ? xbox_JoyLeverValue(v, SDL_JoystickGetAxis(o->j, v->axis)) : 0;
            else if (moved || (o->awake && abs(rest) < JOY_MOVED))
                got = xbox_JoyStickValue(v, SDL_JoystickGetAxis(o->j, v->axis), rest);
            if (abs(got) > abs((int)o->pad.axis[t]))
                o->pad.axis[t] = (int16_t)got;
        }
    down = joy_pressed(o);
    for (int t = XBOX_SDL_AXIS_COUNT; t < XBOX_JOY_CONTROLS; t++)
        if (down >> t & 1)
            o->pad.button[button[t - XBOX_SDL_AXIS_COUNT]] = 1;
    if (!o->awake) {
        for (int b = 0; b < XBOX_SDL_BUTTON_COUNT; b++)
            o->awake |= o->pad.button[b] != 0;
        for (int t = 0; t < XBOX_SDL_AXIS_COUNT; t++)
            o->awake |= o->pad.axis[t] != 0;
        if (o->awake)
            xbox_InputProbeSoon();              /* the title last heard nobody is there */
    }
}

/* Every joystick, at a title's read; 1 when SDL was updated for it (headless).
 * With a window SDL is updated by its thread alone, which may be late: that
 * one is asked for the look that settles a device (joy_look). */
static int joy_update_all(void)
{
    int open = 0, asleep = 0, ask = 0;
    Uint32 now = SDL_GetTicks();

    for (int k = 0; k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        open |= g_joy[k].c != NULL;
    if (open && !g_main_pump)
        SDL_GameControllerUpdate();
    for (int k = 0; open && k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        if (g_joy[k].c && SDL_GameControllerGetAttached(g_joy[k].c)) {
            joy_update(&g_joy[k], now, !g_main_pump);
            asleep |= !g_joy[k].awake && !g_joy[k].wheel;
            if (!g_joy[k].settled && !g_joy[k].asked && (Sint32)(now - g_joy[k].opened) >= JOY_SETTLE_MS)
                ask = g_joy[k].asked = 1;
        }
    if (ask && g_main_pump && g_joy_look) {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = g_joy_look;
        SDL_PushEvent(&ev);
    }
    /* Without a window no event says that one was used: only a look does. */
    xbox_InputProbeAlways(asleep && !g_main_pump);
    return open && !g_main_pump;
}

/* Window thread: SDL hears the devices now, and those that have been open for
 * long enough are settled by it. */
static void joy_look(void)
{
    SDL_GameControllerUpdate();
    pthread_mutex_lock(&g_pads_lock);
    for (int k = 0; k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        if (g_joy[k].c && SDL_GameControllerGetAttached(g_joy[k].c)) {
            g_joy[k].asked = 0;
            joy_update(&g_joy[k], SDL_GetTicks(), 1);
        }
    pthread_mutex_unlock(&g_pads_lock);
}

/* Window thread: the focus went, or is there again: what is down or off centre
 * then was left so meanwhile. The first time it comes, all there was before is
 * worth nothing: a window starts without it and nothing says so. */
static void joy_focus(int on)
{
    static int had;

    pthread_mutex_lock(&g_pads_lock);
    g_joy_unwatched = !on && !SDL_GetHintBoolean(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, SDL_FALSE);
    for (int k = 0; on && k < (int)(sizeof g_joy / sizeof g_joy[0]); k++) {
        g_joy[k].settled = g_joy[k].asked = 0;
        g_joy[k].opened = SDL_GetTicks();
        if (!had) {
            g_joy[k].awake = 0;
            memset(g_joy[k].axis, 0, sizeof g_joy[k].axis);
        }
    }
    had |= on;
    pthread_mutex_unlock(&g_pads_lock);
}

/* Is the open controller with this instance id a joystick that was given its
 * mapping here? Then SDL's controller events for it are left to joy_event. */
static struct joy_open *joy_by_id(SDL_JoystickID id)
{
    for (int k = 0; k < (int)(sizeof g_joy / sizeof g_joy[0]); k++)
        if (g_joy[k].c && g_joy[k].id == id)
            return &g_joy[k];
    return NULL;
}

static int pad_is_joystick(SDL_JoystickID id)
{
    int is;

    pthread_mutex_lock(&g_pads_lock);
    is = joy_by_id(id) != NULL;
    pthread_mutex_unlock(&g_pads_lock);
    return is;
}

/* What a joystick's event is worth: none of SDL's controller events is used
 * for such a device. JOY_PRESS, something bound was pressed, or the lever of a
 * device with nothing to press was moved: takes a port. JOY_MOVE: an axis that
 * is bound moved, by more than noise since it last did. */
enum { JOY_NONE, JOY_MOVE, JOY_PRESS };
static int joy_event(const SDL_Event *ev)
{
    struct joy_open *o;
    int what = JOY_NONE;

    pthread_mutex_lock(&g_pads_lock);
    o = joy_by_id(ev->jbutton.which);           /* the same place in all of them */
    if (o && SDL_GameControllerGetAttached(o->c)) {     /* SDL centres one that goes */
        const xbox_joy_levers *l = &o->m->levers;
        /* Not what came with the look that settled it. */
        int heard = o->settled && (Sint32)(ev->common.timestamp - o->settled_at) > 20;
        joy_update(o, ev->common.timestamp, 1);
        if (ev->type == SDL_JOYBUTTONDOWN) {
            if (l->button[ev->jbutton.button / 8] >> ev->jbutton.button % 8 & 1)
                what = JOY_PRESS;
        } else if (ev->type == SDL_JOYHATMOTION && ev->jhat.hat < sizeof o->hat) {
            if (l->hat[ev->jhat.hat] & ev->jhat.value & ~o->hat[ev->jhat.hat])
                what = JOY_PRESS;
            o->hat[ev->jhat.hat] = ev->jhat.value;
        } else if (ev->type == SDL_JOYAXISMOTION && ev->jaxis.axis < XBOX_JOY_AXES) {
            int a = ev->jaxis.axis;
            unsigned down = joy_pressed(o);
            if (heard && o->axis[a].known && l->axes >> a & 1
                    && abs(ev->jaxis.value - o->axis[a].at) >= JOY_MOVED) {
                o->axis[a].at = ev->jaxis.value;
                what = JOY_MOVE;
                for (int i = 0; i < XBOX_JOY_INPUTS && !l->pressable; i++)
                    if (l->t[XBOX_SDL_AXIS_TRIGGERLEFT][i].axis == a || l->t[XBOX_SDL_AXIS_TRIGGERRIGHT][i].axis == a)
                        what = JOY_PRESS;
            }
            if (down & ~o->down)
                what = JOY_PRESS;
            o->down = down;
        }
        if (!heard || o->wheel)
            what = JOY_NONE;
    }
    pthread_mutex_unlock(&g_pads_lock);
    return what;
}

/* A joystick SDL has no mapping for (a flight stick, a HOTAS) is given one
 * (joy_map.c), and is a game controller to SDL and to everything here from
 * then on. A device with a mapping, a wheel the wheel code reads and any
 * other wheel are left as they are. Under g_pads_lock, on the thread that
 * opens the controllers. */
static void joy_adopt(int i)
{
    static Uint32 seen[16];             /* looked at before, 0-based id + 1 */
    static unsigned n_seen;
    SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
    SDL_JoystickType type;
    SDL_Joystick *j;
    xbox_joy_dev d;
    char guid[33], lev[256];
    struct joy_model *m;
    int bad = 0;

    if (g_pads_closed || id < 0 || SDL_IsGameController(i)
            || xbox_InputWheelClaims(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)))
        return;
    type = SDL_JoystickGetDeviceType(i);
    if (type == SDL_JOYSTICK_TYPE_WHEEL)
        return;
    for (unsigned k = 0; k < sizeof seen / sizeof seen[0]; k++)
        if (seen[k] == (Uint32)id + 1u)
            return;
    seen[n_seen++ % (sizeof seen / sizeof seen[0])] = (Uint32)id + 1u;
    /* Its axes and buttons are only known once it is open. */
    j = SDL_JoystickOpen(i);
    if (!j)
        return;
    SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(j), guid, sizeof guid);
    d.guid = guid;
    d.name = SDL_JoystickName(j);
    d.vid = SDL_JoystickGetVendor(j);
    d.pid = SDL_JoystickGetProduct(j);
    d.throttle = type == SDL_JOYSTICK_TYPE_THROTTLE;
    d.naxes = SDL_JoystickNumAxes(j);
    d.nbuttons = SDL_JoystickNumButtons(j);
    d.nhats = SDL_JoystickNumHats(j);
    d.end_rest = abs((int)SDL_JoystickGetAxis(j, 0)) >= XBOX_JOY_END
                 || (d.naxes > 1 && abs((int)SDL_JoystickGetAxis(j, 1)) >= XBOX_JOY_END);
    m = calloc(1, sizeof *m);
    if (m && xbox_JoyMapBuild(m->map, sizeof m->map, &m->levers, &d, recomp_env(RENV_INPUT_JOYSTICK), &bad)) {
        if (SDL_GameControllerAddMapping(m->map) < 0 || !SDL_IsGameController(i))
            XR_NOTICE("[INPUT] joystick \"%s\": SDL did not take its mapping: %s\n",
                      d.name ? d.name : "?", SDL_GetError());
        else {
            xbox_JoyLeversText(&m->levers, lev, sizeof lev);
            XR_NOTICE("[INPUT] joystick \"%s\" %04x:%04x (%d axes, %d buttons, %d hats) used as a "
                      "controller: %s%s\n", d.name ? d.name : "?", d.vid, d.pid, d.naxes, d.nbuttons,
                      d.nhats, m->map, lev);
            m->guid = SDL_JoystickGetGUID(j);
            m->next = g_joy_model;
            g_joy_model = m;
            m = NULL;
        }
    } else {
        XR_NOTICE("[INPUT] joystick \"%s\" %04x:%04x (%d axes, %d buttons) not used\n",
                  d.name ? d.name : "?", d.vid, d.pid, d.naxes, d.nbuttons);
    }
    if (bad)
        XR_NOTICE("[INPUT] input.joystick: %d entr%s not understood and left out\n", bad,
                  bad == 1 ? "y" : "ies");
    free(m);
    SDL_JoystickClose(j);
}

/* RECOMP_TRACE=input_diag: the raw number of what moved, for input.joystick. */
static void joy_diag(const SDL_Event *ev)
{
    static Sint16 last[8][16];

    if (!recomp_env(RENV_INPUT_DIAG))
        return;
    if (ev->type == SDL_JOYBUTTONDOWN) {
        fprintf(stderr, "[INPUT] joystick %d: b%d\n", (int)ev->jbutton.which, ev->jbutton.button);
    } else if (ev->type == SDL_JOYHATMOTION && ev->jhat.value) {
        fprintf(stderr, "[INPUT] joystick %d: h%d.%d\n", (int)ev->jhat.which, ev->jhat.hat, ev->jhat.value);
    } else if (ev->type == SDL_JOYAXISMOTION && ev->jaxis.axis < 16) {
        Sint16 *l = &last[ev->jaxis.which & 7][ev->jaxis.axis];
        if (abs((int)ev->jaxis.value - *l) >= 12000) {
            *l = ev->jaxis.value;
            fprintf(stderr, "[INPUT] joystick %d: a%d at %d\n", (int)ev->jaxis.which, ev->jaxis.axis, *l);
        }
    }
}

/* Window thread: let the controller in slot k of g_open go, and its port.
 * Under g_pads_lock. */
static void pad_close(int k)
{
    if (g_open[k].port >= 0)
        g_pads[g_open[k].port] = NULL;
    pad_rest_forget(g_open[k].c);
    SDL_GameControllerClose(g_open[k].c);
    g_open[k].c = NULL;
}

/* Window thread: open the controller at device index i if it is not open. */
static void pad_open_index(int i)
{
    SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
    int k, free_k = -1;
    char d[160];

    pthread_mutex_lock(&g_pads_lock);
    joy_adopt(i);
    pthread_mutex_unlock(&g_pads_lock);
    if (!SDL_IsGameController(i)
        || xbox_InputWheelClaims(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)))
        return;
    /* Gamepads from the front, as if no stick was there (the order they merge
     * in), sticks from the back; the last ones give way to a gamepad. */
    pthread_mutex_lock(&g_pads_lock);
    for (k = 0; k < PAD_OPEN_MAX; k++)
        if (g_open[k].c && g_open[k].id == id) {
            pthread_mutex_unlock(&g_pads_lock);
            return;
        }
    if (joy_model_at(i)) {
        for (k = PAD_OPEN_MAX - 1; k >= 0 && free_k < 0; k--)
            if (!g_open[k].c)
                free_k = k;
    } else {
        for (k = 0; k < PAD_OPEN_MAX && free_k < 0; k++)
            if (!g_open[k].c || joy_of(g_open[k].c))
                free_k = k;
        if (free_k >= 0 && g_open[free_k].c)
            pad_close(free_k);
    }
    pthread_mutex_unlock(&g_pads_lock);
    if (free_k < 0)
        return;
    /* Under the lock: the end of the run (sdl_shutdown) reads the table
     * from another thread, and after it nothing is opened. */
    pthread_mutex_lock(&g_pads_lock);
    if (!g_pads_closed)
        g_open[free_k].c = SDL_GameControllerOpen(i);
    if (g_open[free_k].c) {
        g_open[free_k].id = id;
        g_open[free_k].port = -1;
        joy_opened(g_open[free_k].c);
    }
    pthread_mutex_unlock(&g_pads_lock);
    if (!g_open[free_k].c)
        return;
    pad_describe(g_open[free_k].c, d, sizeof d);
#if defined(__APPLE__) && SDL_VERSION_ATLEAST(2, 24, 0)
    {
        /* Which of SDL's macOS drivers has the pad decides how its rumble
         * ends (sdl_shutdown): HIDAPI has a device path, Apple's
         * GameController framework (SDL_mfijoystick.m) has none. */
        const char *pa = SDL_GameControllerPath(g_open[free_k].c);
        size_t l = strlen(d);
        snprintf(d + l, sizeof d - l, " [%s]", pa && *pa ? "HIDAPI" : "GameController framework");
    }
#endif
    XR_NOTICE( "[INPUT] controller %s opened; it gets a port at its first input\n", d);
}

/* Window thread: Input > First controller changed, so every controller gives
 * its port back and takes one again at its next button press. */
static unsigned g_first_pad_gen;

static void pad_reassign(void)
{
    unsigned gen = xbox_InputFirstPadGeneration();
    int freed;

    if (gen == g_first_pad_gen)
        return;
    g_first_pad_gen = gen;
    freed = 0;
    pthread_mutex_lock(&g_pads_lock);
    for (int k = 0; k < PAD_OPEN_MAX; k++)
        if (g_open[k].c && g_open[k].port >= 0) {
            g_pads[g_open[k].port] = NULL;
            g_open[k].port = -1;
            freed++;
        }
    pthread_mutex_unlock(&g_pads_lock);
    if (freed)
        fprintf(stderr, "[INPUT] first controller is player %d now; ports taken again at the next press\n",
            xbox_InputFirstPadPort() + 1);
}

/* Window thread: the lowest free port for the controller with this
 * instance id, if it has none yet (from player 2 with Input > First
 * controller at Player 2). */
static void pad_claim(SDL_JoystickID id)
{
    char d[160];

    pthread_mutex_lock(&g_pads_lock);
    for (int k = 0; k < PAD_OPEN_MAX; k++) {
        if (!g_open[k].c || g_open[k].id != id || g_open[k].port >= 0)
            continue;
        for (int p = xbox_InputFirstPadPort(); p < XBOX_MAX_CONTROLLERS; p++) {
            if (!g_pads[p]) {
                g_pads[p] = g_open[k].c;
                g_open[k].port = p;
                break;
            }
        }
        if (g_open[k].port >= 0) {
            pad_describe(g_open[k].c, d, sizeof d);
            fprintf(stderr, "[INPUT] controller %s -> port %d (player %d), at its first input\n",
                    d, g_open[k].port, g_open[k].port + 1);
            /* The title last heard this port was empty, and is not told
             * otherwise until the next probe, up to a second on: the press
             * that took the port would be over by then. */
            xbox_InputProbeSoon();
        }
        break;
    }
    pthread_mutex_unlock(&g_pads_lock);
}

static void pad_active_id(SDL_JoystickID id)
{
    pthread_mutex_lock(&g_pads_lock);           /* the end of the run closes them */
    for (int k = 0; k < PAD_OPEN_MAX; k++)
        if (g_open[k].c && g_open[k].id == id)
            pad_active(g_open[k].c);
    pthread_mutex_unlock(&g_pads_lock);
}

void xbox_InputPadEvent(const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_CONTROLLERDEVICEADDED:
        pad_open_index(ev->cdevice.which);
        if (!joy_model_at(ev->cdevice.which))   /* a joystick's first use asks */
            xbox_InputProbeSoon();
        break;
    /* SDL sends no CONTROLLERDEVICEADDED for a joystick it has no mapping for
     * yet: the first of a model, and one plugged in together with it. */
    case SDL_JOYDEVICEADDED:
        if (!SDL_IsGameController(ev->jdevice.which)
                || joy_model_at(ev->jdevice.which))
            pad_open_index(ev->jdevice.which);
        break;
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYHATMOTION:
    case SDL_JOYAXISMOTION:
        joy_diag(ev);
        switch (joy_event(ev)) {
        case JOY_PRESS:
            pad_reassign();
            if (!xbox_InputPadsMerged())
                pad_claim(ev->jbutton.which);
            if (ev->type != SDL_JOYAXISMOTION) {
                pad_active_id(ev->jbutton.which);
                break;
            }
            /* fall through */
        case JOY_MOVE:
            if (xbox_InputActivePadFamily() == XBOX_PAD_FAMILY_KEYBOARD)
                pad_active_id(ev->jbutton.which);
            break;
        default:
            break;
        }
        break;
    case SDL_CONTROLLERDEVICEREMOVED:
        for (int k = 0; k < PAD_OPEN_MAX; k++) {
            if (!g_open[k].c || g_open[k].id != ev->cdevice.which)
                continue;
            pthread_mutex_lock(&g_pads_lock);
            pad_close(k);
            pthread_mutex_unlock(&g_pads_lock);
            if (g_open[k].port >= 0)
                fprintf(stderr, "[INPUT] controller on port %d removed; the port is free\n",
                        g_open[k].port);
            else
                fprintf(stderr, "[INPUT] controller removed (it had no port)\n");
        }
        break;
    /* A stick pushed well over or a trigger pulled is the pad in use too:
     * a player who only steers after typing must get the pad's prompts back.
     * Only while the keyboard is the device in use, so motion noise does
     * not keep resetting it. */
    case SDL_CONTROLLERAXISMOTION:
        if (xbox_InputActivePadFamily() == XBOX_PAD_FAMILY_KEYBOARD
                && (ev->caxis.value > 16000 || ev->caxis.value < -16000)
                && !pad_is_joystick(ev->caxis.which))
            pad_active_id(ev->caxis.which);
        break;
    case SDL_CONTROLLERBUTTONDOWN:
        if (pad_is_joystick(ev->cbutton.which))
            break;
        pad_reassign();
        if (!xbox_InputPadsMerged())
            pad_claim(ev->cbutton.which);
        pad_active_id(ev->cbutton.which);
        break;
    /* A pad in the hand must not go on shaking for a game that is not in
     * front: the motors stop with the window's focus and come back with it
     * (input_core.c). */
    case SDL_WINDOWEVENT:
        if (ev->window.event == SDL_WINDOWEVENT_FOCUS_LOST
                || ev->window.event == SDL_WINDOWEVENT_MINIMIZED
                || ev->window.event == SDL_WINDOWEVENT_HIDDEN) {
            if (ev->window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                joy_focus(0);
            xbox_InputSetBackground(1);
        }
        else if (ev->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
            joy_focus(1);
            xbox_InputSetBackground(0);
        }
        else if (ev->window.event == SDL_WINDOWEVENT_SHOWN
                 || ev->window.event == SDL_WINDOWEVENT_RESTORED) {
            /* Back on screen, in front or not: as its focus says. */
            SDL_Window *w = SDL_GetWindowFromID(ev->window.windowID);
            if (w)
                xbox_InputSetBackground(!(SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS));
        }
        break;
    case SDL_APP_WILLENTERBACKGROUND:
        xbox_InputSetBackground(1);
        break;
    case SDL_APP_DIDENTERFOREGROUND:
        xbox_InputSetBackground(0);
        break;
    default:
        if (g_joy_look && ev->type == g_joy_look)
            joy_look();
        break;
    }
}

static int pad_has_port(SDL_JoystickID id)
{
    for (int p = 0; p < XBOX_MAX_CONTROLLERS; p++)
        if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == id)
            return 1;
    return 0;
}

/* Headless: up to XBOX_MAX_CONTROLLERS attached game controllers, in
 * device order, on the pad thread (nothing else uses SDL then). */
static void open_controllers(void)
{
    static int from;                    /* the port they were counted from */
    SDL_GameController *had[XBOX_MAX_CONTROLLERS], *stick[XBOX_MAX_CONTROLLERS], *was[XBOX_MAX_CONTROLLERS];
    int slot = xbox_InputFirstPadPort(), first = slot, sticks = 0, moved = 0;

    if (g_pads_closed)
        return;
    memcpy(had, g_pads, sizeof had);
    /* A pad unplugged since: its slot is free for the next one (or for it again). */
    for (int p = 0; p < XBOX_MAX_CONTROLLERS; p++)
        if (g_pads[p] && !SDL_GameControllerGetAttached(g_pads[p])) {
            pad_rest_forget(g_pads[p]);
            SDL_GameControllerClose(g_pads[p]);
            g_pads[p] = NULL;
        }
    /* Joysticks step aside: the gamepads are given their ports as if none was
     * there, and a joystick has one that is left. */
    for (int p = 0; p < XBOX_MAX_CONTROLLERS; p++)
        if (joy_of(g_pads[p])) {
            stick[sticks++] = g_pads[p];
            g_pads[p] = NULL;
        }
    /* Input > First controller changed: every port given back and taken anew.
     * One player has all of them whatever their ports: nothing to move, but
     * ports counted from the second one had no room for a fourth pad. */
    if (xbox_InputPadsMerged() ? from != 0 : from != first) {
        from = slot = xbox_InputPadsMerged() ? 0 : first;
        moved = 1;
        memcpy(was, g_pads, sizeof was);
        memset(g_pads, 0, sizeof g_pads);
    }
    for (int i = 0; i < SDL_NumJoysticks() && slot < XBOX_MAX_CONTROLLERS; i++) {
        if (!SDL_IsGameController(i) || joy_model_at(i)
            || xbox_InputWheelClaims(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)))
            continue;
        if (!g_pads[slot])
            g_pads[slot] = SDL_GameControllerOpen(i);
        slot++;
    }
    for (int p = 0; moved && p < XBOX_MAX_CONTROLLERS; p++)
        if (was[p]) {                           /* open once more by now, or without a port */
            int kept = 0;
            for (int q = 0; q < XBOX_MAX_CONTROLLERS; q++)
                kept |= g_pads[q] == was[p] || (q > p && was[q] == was[p]);
            if (!kept)
                pad_rest_forget(was[p]);
            SDL_GameControllerClose(was[p]);
        }
    /* A pad without a port (it was plugged in again) while another has two of
     * them, its own and one that was left: the later of the two is for it. */
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        int twice = -1;
        if (!SDL_IsGameController(i) || joy_model_at(i) || pad_has_port(SDL_JoystickGetDeviceInstanceID(i))
            || xbox_InputWheelClaims(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)))
            continue;
        for (int p = first; p < XBOX_MAX_CONTROLLERS; p++)
            for (int q = first; q < p; q++)
                if (g_pads[p] && g_pads[p] == g_pads[q])
                    twice = p;
        if (twice >= 0) {
            SDL_GameController *c = SDL_GameControllerOpen(i);
            if (c) {
                SDL_GameControllerClose(g_pads[twice]);     /* open for its other port */
                g_pads[twice] = c;
            }
        }
    }
    for (int k = 0; k < sticks; k++) {
        int p = first;
        while (p < XBOX_MAX_CONTROLLERS && g_pads[p])
            p++;
        if (p < XBOX_MAX_CONTROLLERS) {
            g_pads[p] = stick[k];
        } else {
            pad_rest_forget(stick[k]);
            SDL_GameControllerClose(stick[k]);
        }
    }
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        int p = first;
        joy_adopt(i);
        while (p < XBOX_MAX_CONTROLLERS && g_pads[p])
            p++;
        if (p == XBOX_MAX_CONTROLLERS)
            break;
        if (!SDL_IsGameController(i) || !joy_model_at(i) || pad_has_port(SDL_JoystickGetDeviceInstanceID(i))
            || xbox_InputWheelClaims(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i)))
            continue;
        g_pads[p] = SDL_GameControllerOpen(i);
        joy_opened(g_pads[p]);
    }
    if (memcmp(had, g_pads, sizeof had))
        xbox_InputProbeSoon();                  /* what the title knows of the ports is old */
}

static void sdl_init(void)
{
    /* Game controllers pull in SDL events; keep SIGINT/SIGTERM default. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    xbox_InputWheelInit();                  /* RECOMP_WHEEL_*: nothing unless set */
#if defined(__ANDROID__)
    {
        /* RECOMP_ANDROID_VIBRATION_FLOOR=<0..65535>: the title's motor
         * speeds under it are silence, in place of the rumble gate's 800
         * (and on again from half as much more, as the gate's 1200 is).
         * 0: no gate. It was the only floor before the gate; an override
         * now. */
        const char *f = getenv("RECOMP_ANDROID_VIBRATION_FLOOR");
        if (f && *f) {
            int floor_v = atoi(f);
            if (floor_v < 0) floor_v = 0;
            if (floor_v > 43690) floor_v = 43690;
            xbox_InputSetRumbleGate((unsigned)floor_v, (unsigned)floor_v * 3u / 2u);
        }
    }
#endif
    if (g_main_pump) {
        g_joy_look = SDL_RegisterEvents(1);
        if (g_joy_look == (Uint32)-1)
            g_joy_look = 0;
        /* The window's thread (xbox_InputInit from fb_present_sdl.c): open
         * what is attached now; the ADDED events SDL also sends for these
         * find them open. */
        for (int i = 0; i < SDL_NumJoysticks(); i++)
            pad_open_index(i);
        return;
    }
    pthread_mutex_lock(&g_pads_lock);
    open_controllers();
    if (!joy_of(g_pads[0]))
        pad_active(g_pads[0]);
    pthread_mutex_unlock(&g_pads_lock);
}

static void pad_read(SDL_GameController *c, XBOX_HOST_SDL_GAMEPAD *pad)
{
    for (int b = 0; b < XBOX_SDL_BUTTON_COUNT; b++)
        pad->button[b] = SDL_GameControllerGetButton(c, (SDL_GameControllerButton)b) ? 1 : 0;
    for (int a = 0; a < XBOX_SDL_AXIS_COUNT; a++)
        pad->axis[a] = SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)a);
}

/* What a merge must not take from a device doing nothing: a button down since
 * it opened, an axis resting off centre (a trigger that rests at full, a
 * mapping off by a sign). Each counts from its first real move. While settling
 * (a joystick, joy_update) all of it is still the rest. */
#define PAD_AXIS_MOVED 4000
static struct {
    SDL_GameController *c;
    int16_t rest[XBOX_SDL_AXIS_COUNT];
    uint8_t moved[XBOX_SDL_AXIS_COUNT];
    uint8_t up[XBOX_SDL_BUTTON_COUNT];
} g_rest[PAD_OPEN_MAX + XBOX_MAX_CONTROLLERS];

static void pad_rest_forget(SDL_GameController *c)
{
    for (int k = 0; k < (int)(sizeof g_rest / sizeof g_rest[0]); k++)
        if (g_rest[k].c == c)
            g_rest[k].c = NULL;
    if (joy_of(c))
        joy_of(c)->c = NULL;
}

static void pad_rest_filter(SDL_GameController *c, XBOX_HOST_SDL_GAMEPAD *pad, int settling)
{
    int k, slot = -1;

    for (k = 0; k < (int)(sizeof g_rest / sizeof g_rest[0]); k++) {
        if (g_rest[k].c == c) {
            slot = k;
            break;
        }
        if (slot < 0 && !g_rest[k].c)
            slot = k;
    }
    if (slot < 0)
        return;
    if (g_rest[slot].c != c || settling) {
        memset(&g_rest[slot], 0, sizeof g_rest[slot]);
        g_rest[slot].c = c;
        memcpy(g_rest[slot].rest, pad->axis, sizeof pad->axis);
    }
    for (int b = 0; b < XBOX_SDL_BUTTON_COUNT; b++) {
        if (!pad->button[b])
            g_rest[slot].up[b] = 1;
        else if (settling)
            g_rest[slot].up[b] = 0;
        else if (!g_rest[slot].up[b])
            pad->button[b] = 0;
    }
    for (int a = 0; a < XBOX_SDL_AXIS_COUNT; a++) {
        int rest = g_rest[slot].rest[a], d = abs((int)pad->axis[a] - rest);
        if (d >= PAD_AXIS_MOVED)
            g_rest[slot].moved[a] = 1;
        if (abs(rest) >= PAD_AXIS_MOVED && !g_rest[slot].moved[a])
            pad->axis[a] = 0;
    }
}

/* One player: every controller open, merged. Under g_pads_lock. */
static int pads_read_merged(XBOX_HOST_SDL_GAMEPAD *pad)
{
    int n = 0;

    memset(pad, 0, sizeof *pad);
    for (int k = 0; k < PAD_OPEN_MAX + XBOX_MAX_CONTROLLERS; k++) {
        SDL_GameController *c = k < PAD_OPEN_MAX ? g_open[k].c : g_pads[k - PAD_OPEN_MAX];
        XBOX_HOST_SDL_GAMEPAD one;
        int seen = 0;
        if (!c || !SDL_GameControllerGetAttached(c))
            continue;
        for (int j = 0; j < PAD_OPEN_MAX && k >= PAD_OPEN_MAX; j++)
            seen |= g_open[j].c == c;
        if (seen)
            continue;
        if (joy_of(c)) {
            if (!joy_of(c)->awake)
                continue;
            one = joy_of(c)->pad;
        } else {
            pad_read(c, &one);
            pad_rest_filter(c, &one, 0);
        }
        if (xbox_InputFaceLayoutNintendo())
            xbox_InputMirrorFaceSdl(&one);
        xbox_InputMergeSdl(pad, &one);
        n++;
    }
    return n;
}

static DWORD sdl_get_state(DWORD port, XBOX_INPUT_STATE *out)
{
    SDL_GameController *c;
    XBOX_HOST_SDL_GAMEPAD pad;
    int updated = 0;

    /* Held across the reads: the window's thread closes a removed
     * controller only under the lock. */
    pthread_mutex_lock(&g_pads_lock);
    if (!g_main_pump && !g_pads_closed) {
        /* Headless, nothing pumps SDL's events: a pad plugged in or out later is
         * found here, once a second (as XboxXBERecomp polls SDL's device events
         * from its own thread, MIT). */
        static uint64_t next_ms;
        uint64_t now = sdl_now_ms();
        if (now >= next_ms) {
            next_ms = now + 1000;
            SDL_GameControllerUpdate();
            open_controllers();
        }
    }
    if (!g_pads_closed)
        updated = joy_update_all();
    if (xbox_InputPadsMerged()) {
        int n = 0;
        if (port == (DWORD)xbox_InputFirstPadPort() && !g_pads_closed) {
            if (!g_main_pump && !updated)
                SDL_GameControllerUpdate();
            n = pads_read_merged(&pad);
        }
        pthread_mutex_unlock(&g_pads_lock);
        if (!n)
            return ERROR_DEVICE_NOT_CONNECTED;
        out->dwPacketNumber = ++g_packet[port];
        xbox_InputMapSdl(&pad, &out->Gamepad);
        return ERROR_SUCCESS;
    }
    c = g_pads[port];
    if (!c || !SDL_GameControllerGetAttached(c)) {
        pthread_mutex_unlock(&g_pads_lock);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (!g_main_pump && !updated)
        SDL_GameControllerUpdate();

    if (joy_of(c)) {
        if (!joy_of(c)->awake) {
            pthread_mutex_unlock(&g_pads_lock);
            return ERROR_DEVICE_NOT_CONNECTED;
        }
        pad = joy_of(c)->pad;
    } else {
        pad_read(c, &pad);
    }
    pthread_mutex_unlock(&g_pads_lock);
    out->dwPacketNumber = ++g_packet[port];
    if (xbox_InputFaceLayoutNintendo())
        xbox_InputMirrorFaceSdl(&pad);
    xbox_InputMapSdl(&pad, &out->Gamepad);
    return ERROR_SUCCESS;
}

/* The motors' levels, after the rumble curve (input_core.c): given to the
 * pad as they are. */
static void pad_rumble(SDL_GameController *c, DWORD port, const XBOX_VIBRATION *v);

static DWORD sdl_set_state(DWORD port, const XBOX_VIBRATION *v)
{
    SDL_GameController *c;

    pthread_mutex_lock(&g_pads_lock);
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER)) {
        pthread_mutex_unlock(&g_pads_lock);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (xbox_InputPadsMerged()) {
        int n = 0;
        if (port == (DWORD)xbox_InputFirstPadPort())
            for (int k = 0; k < PAD_OPEN_MAX + XBOX_MAX_CONTROLLERS; k++) {
                int seen = 0;
                c = k < PAD_OPEN_MAX ? g_open[k].c : g_pads[k - PAD_OPEN_MAX];
                for (int j = 0; j < PAD_OPEN_MAX && k >= PAD_OPEN_MAX; j++)
                    seen |= g_open[j].c == c;
                if (c && !seen && !(joy_of(c) && !joy_of(c)->awake)) {
                    pad_rumble(c, 0, v);    /* rumble on all */
                    n++;
                }
            }
        pthread_mutex_unlock(&g_pads_lock);
        return n ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
    }
    c = g_pads[port];
    if (!c || (joy_of(c) && !joy_of(c)->awake)) {
        pthread_mutex_unlock(&g_pads_lock);
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    pad_rumble(c, port, v);
    pthread_mutex_unlock(&g_pads_lock);
    return ERROR_SUCCESS;
}

/* Under g_pads_lock. */
static void pad_rumble(SDL_GameController *c, DWORD port, const XBOX_VIBRATION *v)
{
    (void)port;
    /* SDL rumble needs a duration: XBOX_RUMBLE_EFFECT_MS, which
     * input_core.c renews every XBOX_RUMBLE_REFRESH_MS while the level is
     * held (the same level again only moves SDL's expiry on: no write to the
     * device, no gap). SDL ends an effect that is not renewed, at its next
     * update, so a pad poll that hangs is silence in a quarter of a second.
     * That timer is SDL's, in this process: a process killed outright has
     * nothing left to end the effect, which is why every other end goes
     * through sdl_shutdown. 0 stops it. */
#if defined(__ANDROID__)
    /* SDL2's Android joystick driver cannot rumble a pad (2.32.10,
     * src/joystick/android/SDL_sysjoystick.c: ANDROID_JoystickRumble is
     * SDL_Unsupported), and a handheld's built-in pad has no motors anyway:
     * the first pad's rumble goes to the device's own vibrator when that pad
     * is the built-in one (android_vibration.c), and the pad is told to
     * stop. */
    if (port == 0) {
        extern int xbox_AndroidVibration(unsigned left, unsigned right, int pad_can_rumble,
                                         int vendor, int product);
        if (!xbox_AndroidVibration(v->wLeftMotorSpeed, v->wRightMotorSpeed,
                                   SDL_GameControllerHasRumble(c) == SDL_TRUE,
                                   SDL_GameControllerGetVendor(c),
                                   SDL_GameControllerGetProduct(c))) {
            SDL_GameControllerRumble(c, 0, 0, 0);
            return;
        }
    }
#endif
    if (v->wLeftMotorSpeed || v->wRightMotorSpeed)
        g_last_on_ms = sdl_now_ms();
    SDL_GameControllerRumble(c, v->wLeftMotorSpeed, v->wRightMotorSpeed,
                             (v->wLeftMotorSpeed || v->wRightMotorSpeed) ? XBOX_RUMBLE_EFFECT_MS : 0);
}

/* The end of the run (input_core.c, motors already set to zero through
 * sdl_set_state): every open pad stopped once more by hand, triggers too,
 * then closed. SDL's HIDAPI drivers write rumble from a queue on a thread
 * of their own, and a stop still in that queue when the process ends is
 * never written: the pad then plays the last level for ever. The wait lets
 * the queue drain, and closing a pad waits for its pending rumble as well
 * (HIDAPI_JoystickClose).
 *
 * That is not all of it. SDL's Xbox One driver (a Series pad over Bluetooth
 * on macOS) sends a rumble packet only when its previous one is 50 ms old
 * (10 ms on USB); a rumble asked for earlier is kept as "pending" and goes
 * out from the driver's next update, which is SDL_JoystickUpdate. At the end
 * of the run nobody updated SDL any more: a stop asked for within 50 ms of
 * the last level change stayed pending, the pad was closed, and the pad
 * (its packet says "loop 235 times") played the last level on its own for
 * minutes. So a pad that played a rumble a moment ago is given SDL's updates
 * here until the stop is out.
 *
 * Nothing opens or reads a pad after this: the title's threads run on until
 * the process is gone. */
static void sdl_shutdown(void)
{
    SDL_GameController *all[PAD_OPEN_MAX + XBOX_MAX_CONTROLLERS];
    int n = 0, recent = 0;

    xbox_InputWheelShutdown();              /* the wheel's force off first, before anything is let go */

    pthread_mutex_lock(&g_pads_lock);
    g_pads_closed = 1;
    memset(g_joy, 0, sizeof g_joy);         /* an event still to come finds none */
    for (int k = 0; k < PAD_OPEN_MAX; k++) {
        if (g_open[k].c)
            all[n++] = g_open[k].c;
        g_open[k].c = NULL;
    }
    for (int p = 0; p < XBOX_MAX_CONTROLLERS; p++) {
        int seen = 0;
        for (int i = 0; i < n; i++)
            seen |= all[i] == g_pads[p];
        if (g_pads[p] && !seen)             /* headless: opened by port */
            all[n++] = g_pads[p];
        g_pads[p] = NULL;
    }
    if (n && SDL_WasInit(SDL_INIT_GAMECONTROLLER)) {
        for (int i = 0; i < n; i++) {
            SDL_GameControllerRumble(all[i], 0, 0, 0);
            SDL_GameControllerRumbleTriggers(all[i], 0, 0, 0);
        }
        recent = g_last_on_ms && sdl_now_ms() - g_last_on_ms < XBOX_RUMBLE_RECENT_MS;
        if (recent) {
            /* The drivers send what they held back; the zero stays zero
             * (asking again changes nothing in SDL). */
            for (int t = 0; t < XBOX_RUMBLE_SETTLE_MS; t += 5) {
                SDL_GameControllerUpdate();
                SDL_Delay(5);
            }
        } else {
            SDL_Delay(XBOX_RUMBLE_FLUSH_MS);
        }
        for (int i = 0; i < n; i++)
            SDL_GameControllerClose(all[i]);
    }
    pthread_mutex_unlock(&g_pads_lock);
}

static uint64_t sdl_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The mouse + keyboard layer, an SDL host's only (mkb_input.c). */
static int sdl_mkb(DWORD port, XBOX_INPUT_STATE *inout)
{
    if (!mkb_enabled())
        return -1;
    return mkb_merge(port, inout);
}

const xbox_input_backend xbox_input_host_backend = {
    sdl_init, sdl_get_state, sdl_set_state, xbox_InputKeyboardPoll, sdl_now_ms,
    sdl_shutdown, sdl_mkb
};

#endif /* _WIN32 */
