/*
 * kernel_region_setting: the factory regions ExQueryNonVolatileSetting
 * reports (kernel_xbox.c, xbox_GetAvRegion / xbox_GetGameRegion).
 *
 * XC_FACTORY_AV_REGION (0x103) is NTSC-M 60 Hz, 0x00400100 (xemu's fresh
 * EEPROM has the same), always; the AVPACK
 * word AvSendTVEncoderOption gives D3D carries the same standard and
 * refresh. XC_FACTORY_GAME_REGION (0x104) is RECOMP_GAME_REGION, else the
 * region the title's certificate allows (North America first), else North
 * America. Both used to fall to the default case and read 0.
 */
#include "kernel.h"
#include "recomp_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* This settings-only test must never dispatch guest code. */
void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }
extern ptrdiff_t g_xbox_mem_offset;

static int bad;

static ULONG query(ULONG index)
{
    ULONG value = 0xdeadbeef, type = 0, length = 0;
    NTSTATUS status = xbox_ExQueryNonVolatileSetting(index, &type, &value,
                                                     sizeof value, &length);
    if (status || type != 4 || length != sizeof value) {
        fprintf(stderr, "index 0x%03lX: status=%lx type=%lu length=%lu\n",
                (unsigned long)index, (unsigned long)status,
                (unsigned long)type, (unsigned long)length);
        bad = 1;
    }
    return value;
}

static void expect_av(const char *setting, ULONG want)
{
    ULONG got, pack = 0;
    got = query(XC_FACTORY_AV_REGION);
    if (got != want) {
        fprintf(stderr, "AV region (%s): 0x%08lX, want 0x%08lX\n",
                setting ? setting : "(unset)", (unsigned long)got,
                (unsigned long)want);
        bad = 1;
    }
    xbox_AvSendTVEncoderOption(NULL, AV_OPTION_QUERY_AVPACK, 0, &pack);
    if ((pack & 0x00C0FF00u) != (want & 0x00C0FF00u)) {
        fprintf(stderr, "AV region (%s): AVPACK 0x%08lX disagrees "
                        "with the factory region 0x%08lX\n",
                setting ? setting : "(unset)", (unsigned long)pack,
                (unsigned long)want);
        bad = 1;
    }
}

static void expect_game(const char *setting, ULONG want, const char *why)
{
    ULONG got;
    recomp_env_set(RENV_GAME_REGION, setting);
    got = query(XC_FACTORY_GAME_REGION);
    if (got != want) {
        fprintf(stderr, "game region (%s, RECOMP_GAME_REGION=%s): %lu, want %lu\n",
                why, setting ? setting : "(unset)", (unsigned long)got,
                (unsigned long)want);
        bad = 1;
    }
}

int main(void)
{
    /* The XBE header at 0x10000 and its certificate, as the loader maps
     * them: "XBEH", +0x118 the certificate's address, GameRegion at +0xA0. */
    enum { BASE = 0x10000, CERT = 0x10180 };
    uint8_t *mem = calloc(1, 0x20000);
    uint32_t w;

    if (!mem)
        return 1;

    expect_av(NULL, 0x00400100);            /* NTSC-M 60 Hz, always */

    /* No guest memory: North America. */
    expect_game(NULL, 1, "no image");
    expect_game("japan", 2, "no image");
    expect_game("WORLD", 4, "no image");
    expect_game("na", 1, "no image");
    expect_game("4", 4, "no image");
    expect_game("klingon", 1, "no image");

    /* A certificate. */
    g_xbox_mem_offset = (ptrdiff_t)mem;
    memcpy(mem + BASE, "XBEH", 4);
    w = CERT;
    memcpy(mem + BASE + 0x118, &w, 4);
    w = 7;  memcpy(mem + CERT + 0xA0, &w, 4);
    expect_game(NULL, 1, "certificate allows all three");
    w = 6;  memcpy(mem + CERT + 0xA0, &w, 4);
    expect_game(NULL, 2, "certificate allows Japan and the rest");
    w = 4;  memcpy(mem + CERT + 0xA0, &w, 4);
    expect_game(NULL, 4, "certificate allows the rest of the world");
    expect_game("na", 1, "the setting wins over the certificate");
    w = 0x80000000u;  memcpy(mem + CERT + 0xA0, &w, 4);
    expect_game(NULL, 1, "certificate allows none of the three");
    memcpy(mem + BASE, "XXXX", 4);
    w = 4;  memcpy(mem + CERT + 0xA0, &w, 4);
    expect_game(NULL, 1, "no XBE header");
    g_xbox_mem_offset = 0;
    recomp_env_set(RENV_GAME_REGION, NULL);
    free(mem);

    if (bad)
        return 1;
    puts("PASS: factory AV region NTSC-M 60 Hz (AVPACK agrees), game region "
         "from the setting, the certificate, or North America.");
    return 0;
}
