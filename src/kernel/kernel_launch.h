/* kernel_launch.h - what HalReturnToFirmware does with a title's request to
 * start the Xbox Dashboard.
 *
 * XLaunchNewImage(NULL, &LD_LAUNCH_DASHBOARD) writes the launch data page
 * (XWriteTitleInfo: LaunchDataType at +0, the title id at +4, the image
 * path at +8, the LAUNCH_DATA at +0x400, whose first dword is the
 * dashboard's dwReason) and reboots with HalReturnToFirmware(2). On a console
 * the dashboard then opens the page the reason names: 2 memory, 3 settings,
 * 6 network settings, 7 new account, 9 account management, ... There is no
 * dashboard here, and ending the process for such a request looks like a
 * crash to the player: the game vanishes from a menu.
 *
 * So a request for a dashboard page is refused: HalReturnToFirmware returns
 * STATUS_NOT_SUPPORTED, XLaunchNewImage hands the title the error
 * (RtlNtStatusToDosError), and the title stays where it was. A title that
 * just quits (XLaunchNewImage(NULL, NULL), type -1; the main menu, reason 0)
 * or gives up (XapiBootToDash's reason 1, XLD_LAUNCH_DASHBOARD_ERROR) still
 * ends the process, as do every other routine and launch type. */
#ifndef XBOX_KERNEL_LAUNCH_H
#define XBOX_KERNEL_LAUNCH_H

#include <stdint.h>

#define XBOX_LDT_LAUNCH_DASHBOARD          1u
#define XBOX_XLD_LAUNCH_DASHBOARD_MAIN_MENU 0u
#define XBOX_XLD_LAUNCH_DASHBOARD_ERROR     1u
#define XBOX_RETURN_FIRMWARE_QUICK_REBOOT   2u

/* 1: refuse (return to the title with an error), 0: end the process. */
static inline int xbox_launch_dashboard_refused(uint32_t routine, uint32_t page,
                                                uint32_t type, uint32_t reason)
{
    if (routine != XBOX_RETURN_FIRMWARE_QUICK_REBOOT || !page)
        return 0;
    if (type != XBOX_LDT_LAUNCH_DASHBOARD)
        return 0;
    return reason != XBOX_XLD_LAUNCH_DASHBOARD_MAIN_MENU &&
           reason != XBOX_XLD_LAUNCH_DASHBOARD_ERROR;
}

/* XLaunchNewImage to another of the title's own programs, or to itself.
 *
 * A title on two XBEs (Test Drive's Default.xbe front end and TDGame.xbe
 * races) launches one from the other: XLaunchNewImage writes the page (type
 * LDT_TITLE, the image path, the LAUNCH_DATA the other program reads) and
 * reboots. Eve of Destruction does it to itself on a cold boot. Each XBE is
 * its own host program here, so the kernel asks the game which program an
 * image is (xbox_SetLaunchHandler), saves the page to a file and restarts
 * into that program (recomp_restart_set_program); the new run reads the file
 * back into its LaunchDataPage (RECOMP_LAUNCH_DATA), and XGetLaunchInfo
 * there sees what the old run wrote. */
#define XBOX_LDT_TITLE                  0u
#define XBOX_LDT_FROM_DEBUGGER_CMDLINE  3u
/* The page XLaunchNewImage fills: the header (type +0, title id +4, image
 * path +8) and LAUNCH_DATA's 3072 bytes at +0x400. */
#define XBOX_LAUNCH_PAGE_SIZE           0x1000u

/* The image a launch path names: its file name after the last '\', '/' or
 * ';' ("\Device\CdRom0;TDGame.xbe" and "d:\default.xbe" give "TDGame.xbe"
 * and "default.xbe"). */
static inline const char *xbox_launch_image_name(const char *path)
{
    const char *name = path, *p;
    if (!path)
        return "";
    for (p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ';')
            name = p + 1;
    return name;
}

/* 1: a launch of a title image the host may carry out -- a quick reboot
 * (routine 2) with a page of type LDT_TITLE (or a debugger command line) and
 * an image named. Quitting (no page, type -1) and dashboard launches stay
 * as they were. */
static inline int xbox_launch_is_title(uint32_t routine, uint32_t page,
                                       uint32_t type, const char *path)
{
    if (routine != XBOX_RETURN_FIRMWARE_QUICK_REBOOT || !page)
        return 0;
    if (type != XBOX_LDT_TITLE && type != XBOX_LDT_FROM_DEBUGGER_CMDLINE)
        return 0;
    return *xbox_launch_image_name(path) != 0;
}

/* Two image names alike, as the disc's file system compares them (case
 * folded). */
static inline int xbox_launch_same_image(const char *a, const char *b)
{
    if (!a || !b || !*a)
        return 0;
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y)
            return 0;
    }
    return *a == *b;
}

#endif
