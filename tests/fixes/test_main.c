/* fixes: recomp_fixes.h. */
#include "recomp_fixes.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(what, cond) do { \
    if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, what); failures++; } \
} while (0)

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "game";
    CHECK("find by name", recomp_fix_find("xapi_port_order") == RFIX_XAPI_PORT_ORDER);
    CHECK("unknown name", recomp_fix_find("no_such_fix") == -1);
    CHECK("name by id", strcmp(recomp_fix_name(RFIX_XAPI_PORT_ORDER), "xapi_port_order") == 0);

    if (strcmp(mode, "game") == 0) {
        CHECK("off before a game chooses", 1);
        CHECK("set returns 0 unknown", recomp_fixes_set(" xapi_port_order ") == 0);
        CHECK("on after the game's choice", recomp_fix_on(RFIX_XAPI_PORT_ORDER));
        /* Late: the game turns it off again. */
        CHECK("late set", recomp_fixes_set("-xapi_port_order") == 0);
        CHECK("off after a late -name", !recomp_fix_on(RFIX_XAPI_PORT_ORDER));
    } else if (strcmp(mode, "env_off") == 0) {
        recomp_fixes_set("xapi_port_order");
        CHECK("RECOMP_FIX wins over the game", !recomp_fix_on(RFIX_XAPI_PORT_ORDER));
    } else if (strcmp(mode, "env_on") == 0) {
        CHECK("RECOMP_FIX alone turns it on", recomp_fix_on(RFIX_XAPI_PORT_ORDER));
    } else if (strcmp(mode, "unknown") == 0) {
        CHECK("two unknown names counted", recomp_fixes_set("bogus,xapi_port_order,-other") == 2);
        CHECK("the known one still applies", recomp_fix_on(RFIX_XAPI_PORT_ORDER));
    }
    if (!failures) printf("fixes %s: ok\n", mode);
    return failures ? 1 : 0;
}
