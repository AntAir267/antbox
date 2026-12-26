/*
 * input_joystick_map test: see CMakeLists.txt.
 */
#include "joy_map.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;

#define G "03000000341200007856000011010000"

/* The mapping after "GUID,name,", the levers after it, or "-" when the device is not opened. */
static const char *build(const xbox_joy_dev *d, const char *user, int *bad)
{
    static char maps[4][1024];          /* so two can be compared */
    static int turn;
    char *map = maps[turn++ & 3];
    xbox_joy_levers lev;
    const char *p;
    size_t n;

    if (!xbox_JoyMapBuild(map, 900, &lev, d, user, bad))
        return "-";
    n = strlen(map);
    xbox_JoyLeversText(&lev, map + n, sizeof maps[0] - n);
    p = strchr(map, ',');
    p = p ? strchr(p + 1, ',') : NULL;
    return p ? p + 1 : "?";
}

static void is(int line, const char *got, const char *want)
{
    g_checks++;
    if (strcmp(got, want)) {
        g_fail++;
        printf("FAIL line %d:\n  got  %s\n  want %s\n", line, got, want);
    }
}
#define IS(got, want) is(__LINE__, got, want)

/* Whether the mapping has the binding. */
static int has(const char *map, const char *b)
{
    size_t n = strlen(b);
    for (const char *p = map; (p = strstr(p, b)); p += n)
        if ((p == map || p[-1] == ',') && p[n] == ',')
            return 1;
    return 0;
}
#define HAS(m, b, yes) do { g_checks++; if (has(m, b) != (yes)) { g_fail++; \
    printf("FAIL line %d: %s %s in %s\n", __LINE__, b, (yes) ? "missing" : "still", m); } } while (0)

int main(void)
{
    const xbox_joy_dev stick = { G, "Test Stick", 0x1234, 0x5678, 0, 4, 12, 1, 0 };
    xbox_joy_dev d = stick;
    const char *m;
    char full[1024];
    int bad;

    IS(build(&stick, NULL, NULL),
       "lefttrigger:b1,righttrigger:b0,"
       "a:b2,b:b3,x:b4,y:b5,rightshoulder:b6,leftshoulder:b7,start:b8,back:b9,"
       "leftstick:b10,rightstick:b11,dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
       "leftx:a0,lefty:a1,rightx:a2,righttrigger:a3~,");
    IS(build(&stick, "", &bad), build(&stick, NULL, NULL));

    /* Which axis is which, by their number. */
    d.naxes = 2;
    m = build(&d, NULL, NULL);
    HAS(m, "leftx:a0", 1); HAS(m, "righttrigger:b0", 1);
    g_checks++;
    if (strstr(m, "a2") || strstr(m, "a3")) { g_fail++; printf("FAIL: an axis it has not: %s\n", m); }
    d.naxes = 3;
    m = build(&d, NULL, NULL);
    HAS(m, "righttrigger:a2~", 1); HAS(m, "rightx:a2", 0);
    d.naxes = 7;
    m = build(&d, NULL, NULL);
    HAS(m, "righttrigger:a2~", 1); HAS(m, "rightx:a5", 1);

    /* Few buttons, no hat: only what it has. */
    d = stick; d.nbuttons = 2; d.nhats = 0; d.naxes = 2;
    IS(build(&d, NULL, NULL), "lefttrigger:b1,righttrigger:b0,leftx:a0,lefty:a1,");

    /* A throttle unit steers nothing and its switches press nothing. */
    d = stick; d.throttle = 1; d.naxes = 5; d.nbuttons = 32; d.nhats = 0;
    IS(build(&d, NULL, NULL), "righttrigger:a2~,");
    d.naxes = 1; d.nbuttons = 0;
    IS(build(&d, NULL, NULL), "righttrigger:a0~,");
    /* Pedals: the rudder. */
    d = stick; d.name = "CH Pro PEDALS USB"; d.naxes = 3; d.nbuttons = 0; d.nhats = 0;
    IS(build(&d, NULL, NULL), "rightx:a2,");
    d.name = "Rudder"; d.naxes = 1;
    IS(build(&d, NULL, NULL), "rightx:a0,");
    /* Not controllers: a motion sensor, a button box, a knob. */
    d = stick; d.nbuttons = 0; d.nhats = 0; d.naxes = 6; d.name = "Some Motion Sensor";
    IS(build(&d, NULL, NULL), "-");
    d = stick; d.naxes = 0;
    IS(build(&d, NULL, NULL), "-");
    d.naxes = 1;
    IS(build(&d, NULL, NULL), "-");

    /* Wheels SDL has no type for: by name, by maker, by a pedal at rest where
     * a stick has X or Y. Pedals and a throttle rest at an end as they are. */
    {
        static const char *const wheels[] = { "G29 Driving Force Racing Wheel", "FANATEC CSL", "Some Wheelbase" };
        for (size_t i = 0; i < sizeof wheels / sizeof wheels[0]; i++) {
            d = stick; d.name = wheels[i];
            IS(build(&d, NULL, NULL), "-");
        }
        d = stick; d.vid = 0x0eb7;
        IS(build(&d, NULL, NULL), "-");
        d = stick; d.end_rest = 1;
        IS(build(&d, NULL, NULL), "-");
        d.name = "Rudder Pedals";
        IS(build(&d, NULL, NULL), "rightx:a2,");
        d.name = "Unit"; d.throttle = 1; d.nhats = 0;
        IS(build(&d, NULL, NULL), "righttrigger:a2~,");
    }

    /* A stick's axis: nothing around its rest, full at both ends. */
    {
        static const struct { const char *text; int rest, raw, want; } k[] = {
            { "lx=a0", 0, 0, 0 }, { "lx=a0", 0, 2999, 0 }, { "lx=a0", 0, 32767, 32767 }, { "lx=a0", 0, -32768, -32768 },
            { "lx=a0", 3500, 3500, 0 }, { "lx=a0", 3500, 6499, 0 }, { "lx=a0", 3500, 501, 0 },
            { "lx=a0", 3500, 32767, 32767 }, { "lx=a0", 3500, -32768, -32768 },
            { "lx=a0~", 0, 32767, -32767 }, { "lx=a0~", 0, -32768, 32767 }, { "lx=a0~", 0, 0, 0 },
            { "lx=+a0", 0, -32768, 0 }, { "lx=+a0", 0, 32767, 32767 }, { "lx=-a0", 0, 32767, 0 },
            /* left at an end: nothing there, and nothing at the centre */
            { "lx=a0", 32767, 32767, 0 }, { "lx=a0", 32767, 30000, 0 }, { "lx=a0", 32767, 0, 0 },
            { "lx=a0", 32767, -32768, -32768 },
        };
        for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
            xbox_joy_levers lev;
            int got;
            xbox_JoyMapBuild(full, sizeof full, &lev, &stick, k[i].text, &bad);
            got = xbox_JoyStickValue(&lev.t[0][0], k[i].raw, k[i].rest);
            g_checks++;
            if (got != k[i].want) {
                g_fail++; printf("FAIL: %s at %d, rest %d, is %d\n", k[i].text, k[i].raw, k[i].rest, got);
            }
        }
    }
    {
        xbox_joy_levers lev;
        g_checks++;
        if (!xbox_JoyMapBuild(full, sizeof full, &lev, &stick, "dpad=;rt=h0.1;a=b9", &bad) || lev.hat[0] != 1
                || !(lev.button[1] & 2) || !lev.pressable) {
            g_fail++; printf("FAIL: what is bound: hat %d\n", lev.hat[0]);
        }
    }

    /* A lever's trigger: the ends, the middle, each spelling. */
    {
        static const struct { const char *text; int raw[3], want[3]; } k[] = {
            { "lt=a2",   { -32768, 0, 32767 },  { 0, 16383, 32767 } },
            { "lt=a2~",  { 32767, 0, -32768 },  { 0, 16383, 32767 } },
            { "lt=+a2",  { -32768, 0, 32767 },  { 0, 0, 32767 } },
            { "lt=-a2",  { 32767, 0, -32768 },  { 0, 0, 32767 } },
            { "lt=+a2~", { 32767, 16384, 0 },   { 0, 16382, 32767 } },
            { "lt=+a2~", { 32767, 1, -32768 },  { 0, 32766, 0 } },
            { "lt=-a2~", { 32767, -1, -32768 }, { 0, 32766, 0 } },
            { "lt=-a2~", { -32768, -16384, 0 }, { 0, 16383, 32767 } },
        };
        for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
            char want[32];
            xbox_joy_levers lev;
            xbox_JoyMapBuild(full, sizeof full, &lev, &stick, k[i].text, &bad);
            for (int v = 0; v < 3; v++) {
                int got = xbox_JoyLeverValue(&lev.t[4][0], k[i].raw[v]);
                g_checks++;
                if (got < k[i].want[v] - 1 || got > k[i].want[v] + 1) {
                    g_fail++; printf("FAIL: %s at %d is %d\n", k[i].text, k[i].raw[v], got);
                }
            }
            snprintf(want, sizeof want, "lefttrigger:%s", k[i].text + 3);
            m = build(&stick, k[i].text, &bad);
            HAS(m, want, 1);
        }
    }

    /* An axis that presses a button stays out of SDL's part as well. */
    {
        xbox_joy_levers lev;
        g_checks++;
        if (!xbox_JoyMapBuild(full, sizeof full, &lev, &stick, "a=a0;up=-a1", &bad) || strstr(full, "a:a0")
                || strstr(full, "a1") || lev.t[6][0].axis != 0 || lev.t[16][0].axis != 1 || lev.t[16][0].half != '-'
                || xbox_JoyLeverValue(&lev.t[6][0], 700) >= XBOX_JOY_PRESSED
                || xbox_JoyLeverValue(&lev.t[6][0], 32767) < XBOX_JOY_PRESSED) {
            g_fail++; printf("FAIL: an axis on a button: %s\n", full);
        }
    }

    /* Rebinding: the control's inputs are replaced, the input leaves where
     * it was, the rest stays. */
    m = build(&stick, "a=b0", &bad);
    HAS(m, "a:b0", 1); HAS(m, "a:b2", 0); HAS(m, "righttrigger:b0", 0);
    HAS(m, "righttrigger:a3~", 1); HAS(m, "b:b3", 1);
    m = build(&stick, " RT = A3 , b0 ; lt = -a2 ", &bad);
    HAS(m, "righttrigger:a3", 1); HAS(m, "righttrigger:a3~", 0); HAS(m, "righttrigger:b0", 1);
    HAS(m, "lefttrigger:-a2", 1); HAS(m, "rightx:a2", 0); HAS(m, "lefttrigger:b1", 0);
    g_checks++;
    if (bad) { g_fail++; printf("FAIL: %d bad entries in a good text\n", bad); }
    /* A swap, either way round, and one input on two controls by asking. */
    m = build(&stick, "a=b3;b=b2", &bad);
    HAS(m, "a:b3", 1); HAS(m, "b:b2", 1); HAS(m, "a:b2", 0); HAS(m, "b:b3", 0);
    m = build(&stick, "a=b3;x=b3", &bad);
    HAS(m, "a:b3", 1); HAS(m, "x:b3", 1); HAS(m, "b:b3", 0);
    /* Nothing on a control; the D-pad off the hat; one direction. */
    m = build(&stick, "rt=;dpad=", &bad);
    HAS(m, "righttrigger:b0", 0); HAS(m, "righttrigger:a3~", 0); HAS(m, "dpup:h0.1", 0); HAS(m, "dpright:h0.2", 0);
    m = build(&stick, "a=h0.1", &bad);
    HAS(m, "a:h0.1", 1); HAS(m, "dpup:h0.1", 0); HAS(m, "dpdown:h0.4", 1);
    m = build(&stick, "dpad=h0", &bad);
    HAS(m, "dpup:h0.1", 1); HAS(m, "dpleft:h0.8", 1);
    /* An input the device has not is left out. */
    m = build(&stick, "a=b40,b2", &bad);
    HAS(m, "a:b2", 1); HAS(m, "a:b40", 0);

    /* One device's entries. */
    m = build(&stick, "1234:5678:a=b9;044f:b687:a=b8", &bad);
    HAS(m, "a:b9", 1); HAS(m, "a:b8", 0); HAS(m, "start:b8", 1);
    IS(build(&stick, "off", &bad), "-");
    IS(build(&stick, "1234:5678:off", &bad), "-");
    IS(build(&stick, "1234:5679:off", &bad), build(&stick, NULL, NULL));

    /* What cannot be read is counted and changes nothing. */
    snprintf(full, sizeof full, "%s", build(&stick, NULL, NULL));
    {
        static const char *const junk[] = { "a", "a=q1", "nope=b1", "a=b", "a=b1x", "a=h0", "dpad=b1",
            "a=h0.3", "a=+b1", "=b1", "a=a99999999999", "zzzz:5678:a=b1", "a=b1~", "a=b1,b2,b3,b4,b5",
            "a=,", "rt=b0,,", "rt=,b0", "rt=b0,", "dpad=h10", "a=h10.1",
            "a=b99,b0,b1,b2,b3" };
        for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++) {
            IS(build(&stick, junk[i], &bad), full);
            g_checks++;
            if (bad != 1) { g_fail++; printf("FAIL: \"%s\" counted %d times\n", junk[i], bad); }
        }
    }
    IS(build(&stick, ";; ;", &bad), full);

    /* A comma in the name would end SDL's field; a small buffer is refused. */
    d = stick; d.name = "Stick, the good one";
    xbox_joy_levers lev;
    xbox_JoyMapBuild(full, sizeof full, &lev, &d, NULL, NULL);
    g_checks++;
    if (strncmp(full, G ",Stick  the good one,lefttrigger:b1,", sizeof G ",Stick  the good one,lefttrigger:b1," - 1)) { g_fail++; printf("FAIL name: %s\n", full); }
    g_checks++;
    if (xbox_JoyMapBuild(full, 100, &lev, &d, NULL, NULL)) { g_fail++; printf("FAIL: a cut mapping was given\n"); }

    printf("input_joystick_map: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
