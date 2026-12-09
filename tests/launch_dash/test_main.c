/* What HalReturnToFirmware refuses: a request for a dashboard page. */
#include <stdio.h>
#include <string.h>
#include "kernel_launch.h"

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail++; } } while (0)

int main(void)
{
    const uint32_t page = 0x80B97000u;
    /* Burnout 3: CREATE NEW ACCOUNT (7), MANAGE ACCOUNTS (9), network settings (6), 8 */
    CHECK(xbox_launch_dashboard_refused(2, page, 1, 7));
    CHECK(xbox_launch_dashboard_refused(2, page, 1, 9));
    CHECK(xbox_launch_dashboard_refused(2, page, 1, 6));
    CHECK(xbox_launch_dashboard_refused(2, page, 1, 8));
    CHECK(xbox_launch_dashboard_refused(2, page, 1, 2));    /* memory */
    /* a quit stays a quit */
    CHECK(!xbox_launch_dashboard_refused(2, page, 1, 0));   /* the main menu */
    CHECK(!xbox_launch_dashboard_refused(2, page, 1, 1));   /* XapiBootToDash: an error */
    CHECK(!xbox_launch_dashboard_refused(2, page, 0xFFFFFFFFu, 0)); /* XLaunchNewImage(NULL, NULL) */
    CHECK(!xbox_launch_dashboard_refused(2, page, 0, 7));   /* another title (LDT_TITLE) */
    CHECK(!xbox_launch_dashboard_refused(2, 0, 1, 7));      /* no page */
    CHECK(!xbox_launch_dashboard_refused(1, page, 1, 7));   /* a reboot */
    CHECK(!xbox_launch_dashboard_refused(4, page, 1, 7));
    /* A launch of one of the title's own images (Test Drive's two XBEs, EOD
     * relaunching itself): the image name, and which launches are titles. */
    CHECK(!strcmp(xbox_launch_image_name("\\Device\\CdRom0;TDGame.xbe"), "TDGame.xbe"));
    CHECK(!strcmp(xbox_launch_image_name("d:\\default.xbe"), "default.xbe"));
    CHECK(!strcmp(xbox_launch_image_name("default.xbe"), "default.xbe"));
    CHECK(!strcmp(xbox_launch_image_name("\\Device\\CdRom0;"), ""));
    CHECK(!strcmp(xbox_launch_image_name(NULL), ""));
    CHECK(xbox_launch_is_title(2, page, XBOX_LDT_TITLE, "\\Device\\CdRom0;TDGame.xbe"));
    CHECK(xbox_launch_is_title(2, page, XBOX_LDT_FROM_DEBUGGER_CMDLINE, "d:\\default.xbe"));
    CHECK(!xbox_launch_is_title(2, page, 1, "d:\\default.xbe"));          /* the dashboard */
    CHECK(!xbox_launch_is_title(2, page, 0xFFFFFFFFu, ""));                /* a quit */
    CHECK(!xbox_launch_is_title(2, page, XBOX_LDT_TITLE, "\\Device\\CdRom0;")); /* no image */
    CHECK(!xbox_launch_is_title(2, 0, XBOX_LDT_TITLE, "d:\\default.xbe"));  /* no page */
    CHECK(!xbox_launch_is_title(1, page, XBOX_LDT_TITLE, "d:\\default.xbe")); /* a reboot */
    CHECK(xbox_launch_same_image("Default.xbe", "default.XBE"));
    CHECK(!xbox_launch_same_image("Default.xbe", "TDGame.xbe"));
    CHECK(!xbox_launch_same_image("default.xbe", "default.xb"));
    CHECK(!xbox_launch_same_image("", ""));
    if (s_fail) {
        printf("%d failed\n", s_fail);
        return 1;
    }
    printf("launch_dash: all passed\n");
    return 0;
}
