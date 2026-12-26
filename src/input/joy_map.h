/**
 * xbox_input -- a joystick SDL has no game controller mapping for (a flight
 * stick, a HOTAS throttle, rudder pedals) as a controller.
 *
 * joy_map.c writes the SDL mapping string such a device is missing;
 * xinput_device.c gives it to SDL, and from there the device is a game
 * controller like any other: ports, merging, hot-plug, input.background, the
 * overlay and the button prompts need no code of their own. Only its axes are
 * kept out of SDL's mapping and read here: a
 * device nobody touches must add nothing, and where its axes rest (a stick a
 * little off, a throttle where it was left) SDL's one value per control does
 * not say. Pure: no SDL here, tests/input_joystick checks it on every host.
 *
 * The idea, and the starting point of the default map, are nacholuver1's
 * (Crimson-Skies-High-Road-To-Revenge-Repo 5b178eec, MIT; NOTICE).
 */
#ifndef XBOX_INPUT_JOY_MAP_H
#define XBOX_INPUT_JOY_MAP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xbox_joy_dev {
    const char *guid;           /* SDL's, 32 hex digits */
    const char *name;           /* may be NULL */
    unsigned vid, pid;
    int throttle;               /* SDL knows it as a throttle unit */
    int naxes, nbuttons, nhats;
    int end_rest;               /* one of its first two axes rests at an end (XBOX_JOY_END) */
} xbox_joy_dev;

#define XBOX_JOY_INPUTS 4       /* inputs per control */

#define XBOX_JOY_AXES 32        /* axes of a device that count */
#define XBOX_JOY_CONTROLS 20
#define XBOX_JOY_END 24000      /* a stick's X or Y never rests out here: a wheel's pedal does */
#define XBOX_JOY_PRESSED 20000  /* xbox_JoyLeverValue from which an axis presses a button */

/* An axis on a control. half: '+' or '-', that half of it alone. */
typedef struct { int axis; char half, turn; } xbox_joy_lever;   /* axis -1: none */
typedef struct {
    xbox_joy_lever t[XBOX_JOY_CONTROLS][XBOX_JOY_INPUTS];   /* lx ly rx ry lt rt (SDL's order), a b x y
                                                     * black white start back l3 r3 up down left right */
    unsigned char button[256 / 8];                  /* a bit for each button that is bound */
    unsigned char hat[10];                          /* each hat's directions that are */
    unsigned axes;                                  /* a bit for each axis that is */
    int pressable;                                  /* has a button or a hat bound */
    int stick;                                      /* X and Y are a stick's: no pedals, no throttle unit */
} xbox_joy_levers;

/* An axis on a trigger or a button: 0..32767 for its raw value. */
int xbox_JoyLeverValue(const xbox_joy_lever *l, int raw);
/* An axis on a stick: -32768..32767 for its raw value; 0 around where it
 * rested when the device was first heard (JOY_STICK_REST to each side), and
 * around the centre when that was not near it. */
int xbox_JoyStickValue(const xbox_joy_lever *l, int raw, int rest);
/* The axes in the mapping's own words ("righttrigger:a3~,"), for the log. */
void xbox_JoyLeversText(const xbox_joy_levers *l, char *out, size_t size);

/* The device's SDL mapping: the defaults (README.md, "Flight sticks"), then
 * `user` over them (input.joystick, RECOMP_INPUT_JOYSTICK):
 *
 *   entry;entry;...      entry = [VID:PID:]control=input[,input]
 *                              | [VID:PID:]off
 *   control  lx ly rx ry lt rt a b x y black white start back l3 r3
 *            up down left right, or dpad (a whole hat)
 *   input    bN, aN, +aN or -aN (half the axis), ~ after an axis turns it
 *            round, hN.M (hat N, 1 up 2 right 4 down 8 left), hN for dpad;
 *            hats 0 to 9 (SDL reads one digit)
 *
 * An entry replaces all of its control's inputs ("rt=" leaves it with none),
 * and an input it names leaves the default control it was on. VID:PID (hex)
 * keeps an entry to one device. What cannot be read is counted in *bad (may
 * be NULL) and ignored.
 *
 * 1 with the mapping in out and the axes in *levers, 0 when
 * the device is not to be opened: off, a wheel by its name or its pedal's
 * rest, or not something to play with (under two axes or no buttons, and
 * neither pedals nor a throttle unit). */
int xbox_JoyMapBuild(char *out, size_t size, xbox_joy_levers *levers,
                     const xbox_joy_dev *dev, const char *user, int *bad);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_JOY_MAP_H */
