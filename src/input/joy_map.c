/**
 * xbox_input -- the SDL mapping of a joystick that has none. See joy_map.h.
 *
 * After nacholuver1's Crimson-Skies-High-Road-To-Revenge-Repo, commit
 * 5b178eec (src/common/hotas_map.h, MIT, (c) 2026 nacholuver1; NOTICE): the
 * stick and twist axes, the trigger on RT, the second button on LT, and
 * rebinding control by control. Written for AntBox on SDL's own mappings;
 * A, B, X and Y come in that order here, and the throttle is bound.
 */
#include "joy_map.h"

#include <stdio.h>
#include <string.h>

enum { C_LX, C_LY, C_RX, C_RY, C_LT, C_RT, C_A, C_B, C_X, C_Y, C_BLACK, C_WHITE,
       C_START, C_BACK, C_L3, C_R3, C_UP, C_DOWN, C_LEFT, C_RIGHT, C_COUNT };

static const struct { const char *id, *sdl; } k_control[C_COUNT] = {
    { "lx", "leftx" }, { "ly", "lefty" }, { "rx", "rightx" }, { "ry", "righty" },
    { "lt", "lefttrigger" }, { "rt", "righttrigger" },
    { "a", "a" }, { "b", "b" }, { "x", "x" }, { "y", "y" },
    { "black", "rightshoulder" }, { "white", "leftshoulder" },
    { "start", "start" }, { "back", "back" }, { "l3", "leftstick" }, { "r3", "rightstick" },
    { "up", "dpup" }, { "down", "dpdown" }, { "left", "dpleft" }, { "right", "dpright" },
};

_Static_assert(C_COUNT == XBOX_JOY_CONTROLS, "joy_map.h");

#define IN_MAX XBOX_JOY_INPUTS

typedef struct { char kind; char half; char turn; int n, mask; } joy_in;   /* kind 0: none */
typedef struct { joy_in in[C_COUNT][IN_MAX]; } joy_map;

static void add(joy_map *m, int c, joy_in in)
{
    for (int i = 0; i < IN_MAX; i++)
        if (!m->in[c][i].kind) {
            m->in[c][i] = in;
            return;
        }
}

static joy_in button(int n)         { joy_in i = { 'b', 0, 0, n, 0 }; return i; }
static joy_in axis(int n, int turn) { joy_in i = { 'a', 0, (char)turn, n, 0 }; return i; }

/* A hat's four directions, on the D-pad. */
static void add_hat(joy_map *m, int n)
{
    static const struct { int c, mask; } d[4] = { { C_UP, 1 }, { C_RIGHT, 2 }, { C_DOWN, 4 }, { C_LEFT, 8 } };
    for (int i = 0; i < 4; i++) {
        joy_in in = { 'h', 0, 0, n, d[i].mask };
        add(m, d[i].c, in);
    }
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int has_word(const char *s, const char *w)
{
    for (; s && *s; s++) {
        size_t i = 0;
        while (w[i] && lower((unsigned char)s[i]) == w[i])
            i++;
        if (!w[i])
            return 1;
    }
    return 0;
}

static int is_pedals(const xbox_joy_dev *d)
{
    return has_word(d->name, "pedal") || has_word(d->name, "rudder");
}

/* A wheel SDL does not know as one: its pedals and its rim are no stick. By
 * the words of its name or its maker (Fanatec makes nothing else), or by a
 * pedal where a stick has X or Y: that rests at an end, a stick never does. */
static int is_wheel(const xbox_joy_dev *d)
{
    static const char *const words[] = { "wheel", "racing", "driving", "steering", "fanatec",
                                         "simucube", "simagic", "cammus" };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        if (has_word(d->name, words[i]))
            return 1;
    return d->vid == 0x0eb7 || (d->end_rest && !d->throttle && !is_pedals(d));
}

/* The defaults. SDL numbers a joystick's axes in the order the device lists
 * them and does not say what each is, so which is the twist and which the
 * throttle goes by how many there are:
 *   3      X, Y, throttle          (a stick with a lever and no twist)
 *   4, 5   X, Y, twist, throttle   (Logitech Extreme 3D, T.16000M)
 *   6 up   X, Y, throttle, two rotaries, twist (the HID order Z Rx Ry Rz)
 * [guess: from the HID usages' order; no real device was here to ask]. */
static void defaults(joy_map *m, const xbox_joy_dev *d)
{
    static const int btn[] = { C_RT, C_LT, C_A, C_B, C_X, C_Y, C_BLACK, C_WHITE,
                               C_START, C_BACK, C_L3, C_R3 };
    int twist, lever;

    if (is_pedals(d)) {             /* the rudder; the toe brakes rest at an end */
        add(m, C_RX, axis(d->naxes >= 3 ? 2 : 0, 0));
        return;
    }
    if (d->nhats > 0)
        add_hat(m, 0);
    if (d->throttle) {
        /* Its switches stay down where they are left: not buttons to hold. */
        add(m, C_RT, axis(d->naxes >= 3 ? 2 : 0, 1));
        return;
    }
    twist = d->naxes >= 6 ? 5 : d->naxes >= 4 ? 2 : -1;
    lever = d->naxes >= 6 ? 2 : d->naxes >= 4 ? 3 : d->naxes == 3 ? 2 : -1;
    add(m, C_LX, axis(0, 0));
    add(m, C_LY, axis(1, 0));
    if (twist >= 0)
        add(m, C_RX, axis(twist, 0));
    for (int i = 0; i < (int)(sizeof btn / sizeof btn[0]) && i < d->nbuttons; i++)
        add(m, btn[i], button(i));
    /* Forward is the axis' low end; back is no throttle, so a parked lever
     * holds nothing. */
    if (lever >= 0)
        add(m, C_RT, axis(lever, 1));
}

/* A decimal number at *p, moved past it; -1 when there is none. */
static int number(const char **p, const char *e)
{
    int n = -1;
    while (*p < e && **p >= '0' && **p <= '9' && n < 1000)
        n = (n < 0 ? 0 : n * 10) + (*(*p)++ - '0');
    return n;
}

/* One input, [p, e). Returns 0 when it is not one. */
static int parse_input(const char *p, const char *e, joy_in *in)
{
    memset(in, 0, sizeof *in);
    if (p < e && (*p == '+' || *p == '-'))
        in->half = *p++;
    if (p >= e)
        return 0;
    in->kind = (char)lower((unsigned char)*p++);
    if ((in->kind != 'a' && in->kind != 'b' && in->kind != 'h') || (in->half && in->kind != 'a'))
        return 0;
    if ((in->n = number(&p, e)) < 0)
        return 0;
    if (in->kind == 'a' && p < e && *p == '~') {
        in->turn = 1;
        p++;
    }
    if (in->kind == 'h' && in->n > 9)
        return 0;                   /* SDL reads a hat's number as one digit */
    if (in->kind == 'h' && p < e && *p == '.') {
        p++;
        in->mask = number(&p, e);
        if (in->mask != 1 && in->mask != 2 && in->mask != 4 && in->mask != 8)
            return 0;
    }
    return p == e;
}

static int on_device(const xbox_joy_dev *d, const joy_in *in)
{
    return in->n < (in->kind == 'a' ? (d->naxes < XBOX_JOY_AXES ? d->naxes : XBOX_JOY_AXES) : in->kind == 'b' ? d->nbuttons : d->nhats);
}

static void trim(const char **p, const char **e)
{
    while (*p < *e && **p == ' ') (*p)++;
    while (*p < *e && (*e)[-1] == ' ') (*e)--;
}

static int is_word(const char *p, const char *e, const char *w)
{
    while (p < e && *w && lower((unsigned char)*p) == *w) { p++; w++; }
    return p == e && !*w;
}

/* "VID:PID:" at *p: 1 this device's (moved past it) or not there, 0 another's. */
static int for_device(const char **p, const char *e, const xbox_joy_dev *d)
{
    char b[10];
    unsigned v, q;
    int used = 0;

    if (e - *p < 10 || (*p)[4] != ':' || (*p)[9] != ':')
        return 1;
    memcpy(b, *p, 9);
    b[9] = 0;
    if (sscanf(b, "%4x:%4x%n", &v, &q, &used) != 2 || used != 9)
        return 1;                   /* then no control has that name either */
    *p += 10;
    return v == d->vid && q == d->pid;
}

/* The user's entries. Returns 0 when the device is switched off. */
static int user_map(joy_map *m, const char *text, const xbox_joy_dev *d, int *bad)
{
    /* Pass 0 takes what the entries name away from the defaults (a named
     * control's inputs, a named input wherever it was), pass 1 binds. */
    for (int pass = 0; pass < 2; pass++) {
        for (const char *s = text; *s;) {
            const char *e = s + strcspn(s, ";"), *next = *e ? e + 1 : e, *p = s, *eq;
            joy_in list[IN_MAX];
            int n = 0, given = 0, c = -1, dpad = 0, ok = 1;

            s = next;
            trim(&p, &e);
            if (p == e || !for_device(&p, e, d))
                continue;
            if (is_word(p, e, "off"))
                return 0;
            for (eq = p; eq < e && *eq != '='; eq++)
                ;
            if (eq < e) {
                const char *ce = eq;
                trim(&p, &ce);
                dpad = is_word(p, ce, "dpad");
                for (int i = 0; i < C_COUNT; i++)
                    if (is_word(p, ce, k_control[i].id))
                        c = i;
            }
            if (c < 0 && !dpad)
                ok = 0;
            p = ok ? eq + 1 : e;
            trim(&p, &e);
            for (int more = p < e; ok && more;) {   /* nothing at all: unbound */
                const char *ie = p, *after;
                joy_in in;
                while (ie < e && *ie != ',')
                    ie++;
                more = ie < e;
                after = more ? ie + 1 : e;
                trim(&p, &ie);
                if (!parse_input(p, ie, &in) || ++given > IN_MAX
                        || (in.kind == 'h' && !in.mask) != dpad || (dpad && in.kind != 'h'))
                    ok = 0;
                else if (on_device(d, &in))
                    list[n++] = in;
                p = after;
            }
            if (!ok) {
                if (pass == 0 && bad)
                    (*bad)++;
                continue;
            }
            if (pass == 0) {
                for (int k = 0; k < C_COUNT; k++)
                    for (int i = 0; i < IN_MAX; i++)
                        for (int j = 0; j < n; j++)
                            if (m->in[k][i].kind == list[j].kind && m->in[k][i].n == list[j].n
                                    && (!list[j].mask || m->in[k][i].mask == list[j].mask))
                                m->in[k][i].kind = 0;
            }
            for (int k = dpad ? C_UP : c; k <= (dpad ? C_RIGHT : c); k++)
                memset(m->in[k], 0, sizeof m->in[k]);
            for (int j = 0; pass == 1 && j < n; j++) {
                if (dpad)
                    add_hat(m, list[j].n);
                else
                    add(m, c, list[j]);
            }
        }
    }
    return 1;
}

int xbox_JoyLeverValue(const xbox_joy_lever *l, int raw)
{
    int lo = l->half ? 0 : -32768, hi = l->half == '-' ? -32768 : 32767;
    double f;

    if (l->turn) {
        int t = lo;
        lo = hi;
        hi = t;
    }
    f = (double)(raw - lo) / (double)(hi - lo);
    return f < 0.0 || f > 1.0 ? 0 : (int)(f * 32767.0);     /* outside: a half axis' other half */
}

#define JOY_STICK_REST 3000     /* noise and a tired spring, to each side */
#define JOY_STICK_OFF  8000     /* rests further out than this: not at its centre */

int xbox_JoyStickValue(const xbox_joy_lever *l, int raw, int rest)
{
    int centre = rest > -JOY_STICK_OFF && rest < JOY_STICK_OFF ? rest : 0;
    int d = raw - centre, edge = d < 0 ? -32768 - centre : 32767 - centre, v;

    if ((raw - rest < JOY_STICK_REST && rest - raw < JOY_STICK_REST)
            || (d < JOY_STICK_REST && d > -JOY_STICK_REST)
            || (l->half == '+' && d < 0) || (l->half == '-' && d > 0))
        return 0;
    /* From nothing at the edge of the rest to full at the end of the axis. */
    v = (int)((double)((d < 0 ? -d : d) - JOY_STICK_REST) * (d < 0 ? 32768.0 : 32767.0)
              / (double)((edge < 0 ? -edge : edge) - JOY_STICK_REST));
    if (d < 0)
        v = -v;
    if (l->turn)
        v = v == -32768 ? 32767 : -v;
    return v;
}

void xbox_JoyLeversText(const xbox_joy_levers *l, char *out, size_t size)
{
    size_t at = 0;

    if (size)
        out[0] = 0;
    for (int t = 0; t < C_COUNT; t++)
        for (int i = 0; i < IN_MAX; i++) {
            const xbox_joy_lever *v = &l->t[t][i];
            const char half[2] = { v->half, 0 };
            int w;
            if (v->axis < 0 || at >= size)
                continue;
            w = snprintf(out + at, size - at, "%s:%sa%d%s,", k_control[t].sdl, half, v->axis,
                         v->turn ? "~" : "");
            at += w > 0 ? (size_t)w : 0;
        }
}

int xbox_JoyMapBuild(char *out, size_t size, xbox_joy_levers *levers, const xbox_joy_dev *d,
                     const char *user, int *bad)
{
    joy_map m;
    char name[64];
    size_t at, n = 0;
    int w, any = 0;

    if (bad)
        *bad = 0;
    /* Not a thing to play with: an accelerometer, a lone knob, a box of
     * buttons. A handheld lists such devices beside its pad. */
    if (is_pedals(d) || d->throttle ? d->naxes < 1 : d->naxes < 2 || d->nbuttons < 1)
        return 0;
    if (is_wheel(d))
        return 0;
    memset(&m, 0, sizeof m);
    defaults(&m, d);
    if (user && !user_map(&m, user, d, bad))
        return 0;

    for (const char *s = d->name && *d->name ? d->name : "Joystick"; *s && n < sizeof name - 1; s++)
        name[n++] = *s == ',' || *s == ':' || (unsigned char)*s < ' ' ? ' ' : *s;
    name[n] = 0;
    w = snprintf(out, size, "%s,%s,", d->guid, name);
    if (w < 0 || (size_t)w >= size)
        return 0;
    at = (size_t)w;
    memset(levers, 0, sizeof *levers);
    levers->stick = !is_pedals(d) && !d->throttle;
    for (int t = 0; t < C_COUNT; t++)
        for (int i = 0; i < IN_MAX; i++)
            levers->t[t][i].axis = -1;
    for (int c = 0; c < C_COUNT; c++)
        for (int i = 0; i < IN_MAX; i++) {
            const joy_in *in = &m.in[c][i];
            if (!in->kind)
                continue;
            if (in->kind == 'a') {
                levers->axes |= 1u << in->n;
                levers->t[c][i].axis = in->n;
                levers->t[c][i].half = in->half;
                levers->t[c][i].turn = in->turn;
                any = 1;
                continue;
            }
            levers->pressable = 1;
            if (in->kind == 'b' && in->n < 256)
                levers->button[in->n / 8] |= (unsigned char)(1 << in->n % 8);
            if (in->kind == 'h')
                levers->hat[in->n] |= (unsigned char)in->mask;
            if (in->kind == 'h')
                w = snprintf(out + at, size - at, "%s:h%d.%d,", k_control[c].sdl, in->n, in->mask);
            else
                w = snprintf(out + at, size - at, "%s:b%d,", k_control[c].sdl, in->n);
            if (w < 0 || (size_t)w >= size - at)
                return 0;
            at += (size_t)w;
            any = 1;
        }
    return any;
}
