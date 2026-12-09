/* The guest memory value scanner (src/kernel/memscan.c) on a buffer that
 * stands for guest RAM: find, the narrowing ops, types, ranges, the command
 * parser and the dump file. */
#include "memscan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define BASE 0x10000u
#define LEN  0x4000u
static uint8_t ram[LEN];
static FILE *out;

static void put32(uint32_t va, uint32_t v) { memcpy(ram + (va - BASE), &v, 4); }
static void putf(uint32_t va, float v) { memcpy(ram + (va - BASE), &v, 4); }

static void test_lives(void)
{
    MemScan s;
    memscan_init(&s);
    memset(ram, 0, sizeof ram);
    put32(0x10100, 3);              /* lives */
    put32(0x10200, 3);              /* something else that is 3 */
    put32(0x10300, 3);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_U32, "3", out) == 3);
    put32(0x10100, 2);              /* a life lost */
    put32(0x10300, 7);
    CHECK(memscan_next(&s, ram, BASE, LEN, "eq", "2", out) == 1);
    CHECK(memscan_list(&s, ram, BASE, LEN, 10, out) == 1);
    put32(0x10100, 1);
    CHECK(memscan_next(&s, ram, BASE, LEN, "decby", "1", out) == 1);
    CHECK(memscan_next(&s, ram, BASE, LEN, "unchanged", NULL, out) == 1);
    CHECK(memscan_next(&s, ram, BASE, LEN, "bogus", NULL, out) == -1);
    CHECK(memscan_next(&s, ram, BASE, LEN, "eq", NULL, out) == -1);
    memscan_free(&s);
}

static void test_unknown_start(void)
{
    MemScan s;
    memscan_init(&s);
    memset(ram, 0, sizeof ram);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_U16, NULL, out) == LEN / 2);
    ram[0x40] = 5;                  /* u16 at 0x10040 increases */
    ram[0x81] = 1;                  /* u16 at 0x10080 increases (high byte) */
    CHECK(memscan_next(&s, ram, BASE, LEN, "changed", NULL, out) == 2);
    ram[0x40] = 4;
    CHECK(memscan_next(&s, ram, BASE, LEN, "dec", NULL, out) == 1);
    memscan_free(&s);
}

static void test_float_and_signed(void)
{
    MemScan s;
    memscan_init(&s);
    memset(ram, 0, sizeof ram);
    putf(0x10010, 100.0f);
    putf(0x10020, 100.00001f);      /* equal within the tolerance */
    putf(0x10030, 101.0f);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_F32, "100", out) == 2);
    putf(0x10010, 87.5f);
    CHECK(memscan_next(&s, ram, BASE, LEN, "lt", "90", out) == 1);
    memscan_free(&s);

    memset(ram, 0, sizeof ram);
    ram[0x7] = 0xFF;                /* s8 -1 */
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_S8, "-1", out) == 1);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_U8, "255", out) == 1);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_U8, "0xFF", out) == 1);
    CHECK(memscan_find(&s, ram, BASE, LEN, MS_U8, "x", out) == -1);
    memscan_free(&s);
}

static void test_commands_and_range(void)
{
    MemScan s;
    memscan_init(&s);
    memset(ram, 0, sizeof ram);
    put32(0x10100, 42);
    put32(0x12000, 42);
    CHECK(memscan_command(&s, ram, BASE, LEN, "range 0x11000 0x13000", out) == 0);
    CHECK(memscan_command(&s, ram, BASE, LEN, "  find u32 42  # comment", out) == 0);
    CHECK(s.count == 1 && s.base_va == 0x11000);
    CHECK(memscan_command(&s, ram, BASE, LEN, "count", out) == 0);
    CHECK(memscan_command(&s, ram, BASE, LEN, "find q32 1", out) == -1);
    CHECK(memscan_command(&s, ram, BASE, LEN, "frobnicate", out) == -1);
    CHECK(memscan_command(&s, ram, BASE, LEN, "", out) == 0);
    CHECK(memscan_command(&s, ram, BASE, LEN, "range 0 0", out) == 0);
    CHECK(memscan_command(&s, ram, BASE, LEN, "find u32 42", out) == 0 && s.count == 2);
    memscan_free(&s);
}

static void test_dump(void)
{
    char path[] = "memscan_test_dump.bin";
    MemScanDumpHeader h;
    uint8_t back[16];
    FILE *f;

    memset(ram, 0, sizeof ram);
    put32(0x10104, 0xDEADBEEF);
    CHECK(memscan_dump(ram, BASE, LEN, 0x10100, 0x10110, path) == 0);
    f = fopen(path, "rb");
    CHECK(f != NULL);
    if (f) {
        CHECK(fread(&h, sizeof h, 1, f) == 1);
        CHECK(!memcmp(h.magic, MEMSCAN_DUMP_MAGIC, 8) && h.base_va == 0x10100 && h.size == 16);
        CHECK(fread(back, 1, 16, f) == 16 && !memcmp(back + 4, "\xEF\xBE\xAD\xDE", 4));
        fclose(f);
    }
    remove(path);
}

int main(void)
{
    out = tmpfile();
    if (!out)
        out = stderr;
    test_lives();
    test_unknown_start();
    test_float_and_signed();
    test_commands_and_range();
    test_dump();
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    printf("memscan: ok\n");
    return 0;
}
