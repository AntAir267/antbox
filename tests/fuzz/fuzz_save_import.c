/*
 * fuzz_save_import - the save importer's readers of a file the player picks
 * (a save from the internet, another console, a PS2 card): the zip reader
 * (unzip_to, files written under a scratch folder that is emptied each
 * run), the inflater (xbox_SaveImportInflate) and the PS2 save / card image
 * reader (ps2save_read_buffer). kernel_save_import.c is included so its
 * static zip reader runs as it is.
 *
 * Input: [u8 mode] then: zip: the zip file; inflate: [u32 out length] the
 * deflate stream; ps2: the file.
 */
#define _GNU_SOURCE
#include "fuzz.h"
#include "../../src/kernel/kernel_save_import.c"

#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static char s_dir[256], s_zip[300], s_dest[300];

static int rm_one(const char *p, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb; (void)flag; (void)ftw;
    return remove(p);
}

static void setup(void)
{
    if (s_dir[0])
        return;
    snprintf(s_dir, sizeof s_dir, "/tmp/fuzz_save_import.%d", (int)getpid());
    snprintf(s_zip, sizeof s_zip, "%s/in.zip", s_dir);
    snprintf(s_dest, sizeof s_dest, "%s/out", s_dir);
    mkdir(s_dir, 0700);
}

static void zip_case(const uint8_t *p, size_t n)
{
    FILE *f;
    char err[512];
    setup();
    nftw(s_dest, rm_one, 16, FTW_DEPTH | FTW_PHYS);
    mkdir(s_dest, 0700);
    f = fopen(s_zip, "wb");
    if (!f)
        abort();
    if (n && fwrite(p, 1, n, f) != n)
        abort();
    fclose(f);
    (void)unzip_to(s_zip, s_dest, err, sizeof err);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fz f = { data, size };
    switch (fz_u8(&f) % 3u) {
    case 0:
        zip_case(f.p, f.n);
        break;
    case 1: {
        size_t outlen = fz_u32(&f) % (1u << 20);
        uint8_t *in = (uint8_t *)malloc(f.n ? f.n : 1), *out = (uint8_t *)malloc(outlen ? outlen : 1);
        if (in && out) {
            memcpy(in, f.p, f.n);
            (void)xbox_SaveImportInflate(in, f.n, out, outlen);
        }
        free(in);
        free(out);
        break;
    }
    default: {
        static ps2save_b3 b3;
        char err[512];
        uint8_t *in = (uint8_t *)malloc(f.n ? f.n : 1);
        if (in) {
            memcpy(in, f.p, f.n);
            (void)ps2save_read_buffer(in, f.n, "fuzz", &b3, err, sizeof err);
        }
        free(in);
        break;
    }
    }
    return 0;
}
