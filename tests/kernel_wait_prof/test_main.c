/* The kernel wait profiler's table (src/kernel/wait_prof.c): sites kept
 * apart by thread, ordinal, call site and via; totals, longest, timeouts;
 * the via scan; the report's order and row limit. */
#include "wait_prof.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static WaitProfTable t;

static const WaitProfSite *find(uint32_t thread, uint32_t ord, uint32_t caller, uint32_t via0)
{
    for (int i = 0; i < WAIT_PROF_SITES; i++) {
        const WaitProfSite *s = &t.site[i];
        if (s->used && s->thread == thread && s->ordinal == ord && s->caller == caller && s->via[0] == via0)
            return s;
    }
    return NULL;
}

static void test_sites(void)
{
    const uint32_t a[2] = {0x11100, 0x11200}, b[2] = {0x11300, 0};
    const WaitProfSite *s;

    wait_prof_clear(&t);
    wait_prof_add(&t, 0, 159, 0x12345, a, 2000000, 0);
    wait_prof_add(&t, 0, 159, 0x12345, a, 5000000, WAIT_PROF_STATUS_TIMEOUT);
    wait_prof_add(&t, 1, 159, 0x12345, a, 1000000, 0);        /* another thread */
    wait_prof_add(&t, 0, 99, 0x12345, a, 1000000, 0);         /* another ordinal */
    wait_prof_add(&t, 0, 159, 0x12345, b, 1000000, 0);        /* another via */
    wait_prof_add(&t, 0, 159, 0x22222, NULL, 1000000, 0);     /* no via */
    s = find(0, 159, 0x12345, 0x11100);
    CHECK(s && s->n == 2 && s->tot_ns == 7000000 && s->max_ns == 5000000 && s->timeouts == 1);
    CHECK(find(1, 159, 0x12345, 0x11100) && find(0, 99, 0x12345, 0x11100));
    CHECK(find(0, 159, 0x12345, 0x11300) && find(0, 159, 0x22222, 0));
    CHECK(t.calls == 6 && t.dropped == 0);
}

static void test_full_table(void)
{
    wait_prof_clear(&t);
    for (uint32_t i = 0; i < WAIT_PROF_SITES + 5; i++)
        wait_prof_add(&t, 0, 159, 0x10000 + i * 4, NULL, 1, 0);
    CHECK(t.dropped == 5 && t.calls == WAIT_PROF_SITES + 5);
    wait_prof_add(&t, 0, 159, 0x10000, NULL, 1, 0);           /* an existing site still counts */
    CHECK(t.dropped == 5);
}

static void test_via(void)
{
    uint32_t via[2];
    const uint32_t stack[] = {5, 0x12345 /* the caller itself */, 0x700000 /* data */, 0x11040,
                              7, 0x20000, 0x11050};
    CHECK(wait_prof_via(stack, 7, 0x12345, 0x11000, 0x30000, via) == 2);
    CHECK(via[0] == 0x11040 && via[1] == 0x20000);
    CHECK(wait_prof_via(stack, 3, 0x12345, 0x11000, 0x30000, via) == 0 && via[0] == 0 && via[1] == 0);
}

static void test_report(void)
{
    char buf[8192];
    FILE *f = tmpfile();
    size_t n, len;

    wait_prof_clear(&t);
    wait_prof_add(&t, 0, 99, 0x11111, NULL, 1000000, 0);
    wait_prof_add(&t, 2, 159, 0x22222, NULL, 9000000, WAIT_PROF_STATUS_TIMEOUT);
    wait_prof_add(&t, 1, 277, 0x33333, NULL, 4000000, 0);
    n = wait_prof_report(&t, f, 2);
    CHECK(n == 2);
    rewind(f);
    len = fread(buf, 1, sizeof buf - 1, f);
    buf[len] = 0;
    fclose(f);
    CHECK(strstr(buf, "3 blocking kernel calls at 3 sites, 14.0 ms") != NULL);
    {
        const char *k = strstr(buf, "KeWaitForSingleObject"), *r = strstr(buf, "RtlEnterCriticalSection");
        CHECK(k && r && k < r);                                 /* by total time */
        CHECK(strstr(buf, "KeDelayExecutionThread") == NULL);  /* past the row limit */
        CHECK(strstr(buf, "1 more sites") != NULL);
    }
    CHECK(wait_prof_name(159) && !strcmp(wait_prof_name(159), "KeWaitForSingleObject"));
    CHECK(wait_prof_name(1) == NULL);
}

int main(void)
{
    test_sites();
    test_full_table();
    test_via();
    test_report();
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    printf("kernel_wait_prof: ok\n");
    return 0;
}
