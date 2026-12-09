/*
 * Controller 1 as a racing wheel on the USB path (src/usb/usb_gamepad.c,
 * RECOMP_WHEEL_XID): the XID descriptor XAPI asks for when it enumerates a
 * controller carries the wheel subtype (0x10) on port 0 when, and only
 * when, RECOMP_WHEEL_XID is on and a wheel is configured (RECOMP_WHEEL_STEER);
 * every other field, and every other port, is the gamepad's as before. The
 * report sizes stay 20 in and 6 out, so the title reads the wheel through the
 * gamepad's report, as it reads a console wheel.
 */
#include "usb_gamepad.h"
#include "recomp_env.h"

#include <stdio.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* GET_DESCRIPTOR(XID) on the interface, as XAPI sends it (vendor, IN). */
static int xid_desc(int pad, uint8_t out[16])
{
    UsbSetup s;
    memset(&s, 0, sizeof s);
    s.bmRequestType = 0xC1;
    s.bRequest = 0x06;
    s.wValue = 0x4200;
    s.wLength = 16;
    memset(out, 0xEE, 16);
    return usb_gamepad_control(pad, &s, out, 16);
}

int main(void)
{
    uint8_t pad_desc[16], d[16];

    printf("XID wheel subtype (RECOMP_WHEEL_XID):\n");
    check(xid_desc(0, pad_desc) == 16 && pad_desc[1] == 0x42 && pad_desc[4] == 0x01
          && pad_desc[5] == 0x02, "default: port 0 is a gamepad (type 1, subtype 2)");

    recomp_env_set(RENV_INPUT_WHEEL_XID, "1");
    check(xid_desc(0, d) == 16 && d[5] == 0x02,
          "RECOMP_WHEEL_XID alone, no wheel configured: still a gamepad");

    recomp_env_set(RENV_INPUT_WHEEL_STEER, "044F:B696:0");
    check(xid_desc(0, d) == 16 && d[5] == 0x10, "with a wheel configured: port 0 is a wheel (0x10)");
    d[5] = pad_desc[5];
    check(memcmp(d, pad_desc, 16) == 0, "every other field is the gamepad's (type, report sizes)");
    check(xid_desc(1, d) == 16 && d[5] == 0x02, "port 1 stays a gamepad");

    recomp_env_set(RENV_INPUT_WHEEL_XID, "0");
    check(xid_desc(0, d) == 16 && d[5] == 0x02, "RECOMP_WHEEL_XID=0: a gamepad again");

    if (failures)
        printf("\n%d failure(s)\n", failures);
    else
        printf("\nall passed\n");
    return failures ? 1 : 0;
}
