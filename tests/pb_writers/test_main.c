/*
 * pb_writers - RECOMP_TRACE=pb_writers (src/kernel/nv2a_pb_writers.c): the
 * method classes, and on Linux x86-64 the trap itself: stores into a tracked
 * page of a two-view window are credited to the recompiled function that made
 * them (read from this executable's own symbol table, as in a game), through
 * memcpy too, and to "host" with none on the stack; the walker's counts.
 *   cmake -S tests/pb_writers -B build/pb_writers && cmake --build build/pb_writers
 *   ctest --test-dir build/pb_writers
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_pb_writers.h"
#include "xbox_memory_layout.h"

static int s_fail;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail++; } } while (0)

/* The runtime's views (nv2a_pbw_init); unused here, the test hands its own. */
int xbox_MemoryViews(xbox_mem_view *out, int max)
{
    (void)out; (void)max;
    return 0;
}

static void classes(void)
{
    CHECK(nv2a_pbw_class(0, 0x17FC) == PBW_DRAW);        /* BEGIN_END */
    CHECK(nv2a_pbw_class(0, 0x1800) == PBW_DRAW);        /* ARRAY_ELEMENT16 */
    CHECK(nv2a_pbw_class(0, 0x1818) == PBW_DRAW);        /* INLINE_ARRAY */
    CHECK(nv2a_pbw_class(0, 0x1880) == PBW_DRAW);        /* SET_VERTEX_DATA2F */
    CHECK(nv2a_pbw_class(0, 0x0B80) == PBW_VCONST);
    CHECK(nv2a_pbw_class(0, 0x1EA4) == PBW_VCONST);      /* CONSTANT_LOAD */
    CHECK(nv2a_pbw_class(0, 0x0B00) == PBW_SHADER);      /* program words */
    CHECK(nv2a_pbw_class(0, 0x0260) == PBW_SHADER);      /* combiner alpha in */
    CHECK(nv2a_pbw_class(0, 0x0480) == PBW_XFORM);       /* matrices */
    CHECK(nv2a_pbw_class(0, 0x0304) == PBW_RSTATE);      /* ALPHA_FUNC_ENABLE */
    CHECK(nv2a_pbw_class(0, 0x1B00) == PBW_TEX);         /* stage 0 OFFSET */
    CHECK(nv2a_pbw_class(0, 0x1B44) == PBW_TEX);         /* stage 1 FORMAT */
    CHECK(nv2a_pbw_class(0, 0x1B5C) == PBW_TEX);         /* stage 1 IMAGE_RECT */
    CHECK(nv2a_pbw_class(0, 0x1B08) == PBW_TSTATE);      /* stage 0 ADDRESS */
    CHECK(nv2a_pbw_class(0, 0x1B54) == PBW_TSTATE);      /* stage 1 FILTER */
    CHECK(nv2a_pbw_class(0, 0x1720) == PBW_VBUF);        /* array offset 0 */
    CHECK(nv2a_pbw_class(0, 0x1760) == PBW_VBUF);        /* array format 0 */
    CHECK(nv2a_pbw_class(0, 0x1D94) == PBW_SURF);        /* CLEAR_SURFACE */
    CHECK(nv2a_pbw_class(0, 0x0210) == PBW_SURF);        /* color offset */
    CHECK(nv2a_pbw_class(0, 0x1D70) == PBW_SYNC);        /* semaphore release */
    CHECK(nv2a_pbw_class(1, 0x0300) == PBW_SYNC);        /* other subchannel */
    CHECK(strcmp(nv2a_pbw_class_name(PBW_VCONST), "vconst") == 0);
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include <unistd.h>

#define CONTIG 0x80000000u
#define WIN    (64u * 1024u)

/* "Recompiled functions": named as the recompiler names them, so the
 * symbol-table reader finds them as it would in a game. */
__attribute__((noinline)) void sub_00012340(volatile uint32_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v + 1;
}

__attribute__((noinline)) void sub_00056780(uint8_t *dst, const void *src, size_t n)
{
    memcpy(dst, src, n);
    __asm__ volatile("" ::: "memory");
}

static void trap(void)
{
    void *views[2];
    uint8_t *a, *b;
    uint32_t src[8], i;
    int fd = memfd_create("pbw", 0);

    CHECK(fd >= 0);
    if (fd < 0 || ftruncate(fd, WIN) != 0)
        return;
    a = mmap(NULL, WIN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    b = mmap(NULL, WIN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED);
    views[0] = a;
    views[1] = b;
    CHECK(nv2a_pbw_test_start(views, 2, WIN, NULL));

    /* Before the walker has read the page: nothing is tracked. */
    sub_00012340((volatile uint32_t *)(a + 0x100), 0x00041EA4u);
    CHECK(nv2a_pbw_test_writer(0x100) == PBW_UNTRACKED);
    nv2a_pbw_header(CONTIG + 0x100, 0, 0x1EA4, 1, 0);   /* tracks the page */
    CHECK(nv2a_pbw_test_count(PBW_UNTRACKED, PBW_VCONST, PBW_REREAD, 0) == 1);

    /* Through view a, by a recompiled function. */
    sub_00012340((volatile uint32_t *)(a + 0x100), 0x00041EA4u);
    CHECK(nv2a_pbw_test_writer(0x100) == 0x00012340u);
    CHECK(nv2a_pbw_test_writer(0x104) == 0x00012340u);
    CHECK(*(volatile uint32_t *)(b + 0x104) == 0x00041EA5u);   /* the store landed */

    /* Through the other view, by memcpy inside a recompiled function. */
    for (i = 0; i < 8; i++)
        src[i] = 0x00081B00u + i;
    sub_00056780(b + 0x200, src, sizeof src);
    CHECK(nv2a_pbw_test_writer(0x200) == 0x00056780u);
    CHECK(nv2a_pbw_test_writer(0x21C) == 0x00056780u);
    CHECK(memcmp(a + 0x200, src, sizeof src) == 0);

    /* By code with no recompiled function on its stack. */
    *(volatile uint32_t *)(a + 0x300) = 0x0004030Cu;
    CHECK(nv2a_pbw_test_writer(0x300) == PBW_HOST);

    /* The page is closed again after each store. */
    CHECK(nv2a_pbw_test_faults() >= 4);

    /* The walker: fresh once, then a re-read until written again. */
    nv2a_pbw_header(CONTIG + 0x100, 0, 0x1EA4, 1, 0);
    nv2a_pbw_header(CONTIG + 0x100, 0, 0x1EA4, 1, 0);
    nv2a_pbw_header(CONTIG + 0x200, 0, 0x1B00, 2, 0);
    nv2a_pbw_header(CONTIG + 0x300, 0, 0x030C, 1, 0);
    nv2a_pbw_header(CONTIG + 0x8000, 0, 0x17FC, 1, 1);  /* in a subroutine */
    CHECK(nv2a_pbw_test_count(0x00012340u, PBW_VCONST, PBW_FRESH, 0) == 1);
    CHECK(nv2a_pbw_test_count(0x00012340u, PBW_VCONST, PBW_REREAD, 0) == 1);
    CHECK(nv2a_pbw_test_count(0x00056780u, PBW_TEX, PBW_FRESH, 1) == 2);
    CHECK(nv2a_pbw_test_count(PBW_HOST, PBW_RSTATE, PBW_FRESH, 0) == 1);
    CHECK(nv2a_pbw_test_count(PBW_UNTRACKED, PBW_DRAW, PBW_INCALL, 0) == 1);
    sub_00012340((volatile uint32_t *)(a + 0x100), 0x00041EA4u);
    nv2a_pbw_header(CONTIG + 0x100, 0, 0x1EA4, 1, 0);
    CHECK(nv2a_pbw_test_count(0x00012340u, PBW_VCONST, PBW_FRESH, 0) == 2);
    /* A subroutine's page is never tracked: a store there doesn't trap. */
    *(volatile uint32_t *)(a + 0x8000) = 1;
    CHECK(nv2a_pbw_test_writer(0x8000) == PBW_UNTRACKED);
}
#endif

int main(void)
{
    classes();
#if defined(__linux__) && defined(__x86_64__)
    trap();
#endif
    if (s_fail) {
        fprintf(stderr, "pb_writers: %d failed\n", s_fail);
        return 1;
    }
    printf("pb_writers: ok\n");
    return 0;
}
