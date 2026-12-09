/*
 * wait_prof.c - the kernel wait profiler's table; see wait_prof.h.
 *
 * Idea from LegendaryXP's MechAssault2-recomp RECOMP_WAIT_PROF (MIT,
 * (c) 2026 thebe); written here.
 */
#include "wait_prof.h"

#include <stdlib.h>
#include <string.h>

void wait_prof_clear(WaitProfTable *t)
{
    memset(t, 0, sizeof *t);
}

static unsigned site_hash(uint32_t thread, uint32_t ordinal, uint32_t caller, const uint32_t *via)
{
    uint32_t h = caller * 2654435761u;
    h ^= ordinal * 40503u + thread * 97u;
    h ^= via[0] * 2246822519u;
    h ^= via[1] * 3266489917u;
    return h % WAIT_PROF_SITES;
}

void wait_prof_add(WaitProfTable *t, uint32_t thread, uint32_t ordinal, uint32_t caller,
                   const uint32_t via_in[WAIT_PROF_VIA], uint64_t ns, uint32_t status)
{
    static const uint32_t none[WAIT_PROF_VIA];
    const uint32_t *via = via_in ? via_in : none;
    unsigned h = site_hash(thread, ordinal, caller, via);
    int i;

    t->calls++;
    for (i = 0; i < WAIT_PROF_SITES; i++, h = (h + 1) % WAIT_PROF_SITES) {
        WaitProfSite *s = &t->site[h];
        if (!s->used) {
            s->used = 1;
            s->thread = thread;
            s->ordinal = ordinal;
            s->caller = caller;
            memcpy(s->via, via, sizeof s->via);
        } else if (s->thread != thread || s->ordinal != ordinal || s->caller != caller
                   || memcmp(s->via, via, sizeof s->via)) {
            continue;
        }
        s->n++;
        s->tot_ns += ns;
        if (ns > s->max_ns)
            s->max_ns = ns;
        if (status == WAIT_PROF_STATUS_TIMEOUT)
            s->timeouts++;
        return;
    }
    t->dropped++;
}

int wait_prof_via(const uint32_t *stack, size_t n, uint32_t caller,
                  uint32_t code_lo, uint32_t code_hi, uint32_t via[WAIT_PROF_VIA])
{
    size_t i;
    int k = 0;

    memset(via, 0, WAIT_PROF_VIA * sizeof via[0]);
    for (i = 0; i < n && k < WAIT_PROF_VIA; i++) {
        uint32_t v = stack[i];
        if (v >= code_lo && v < code_hi && v != caller)
            via[k++] = v;
    }
    return k;
}

const char *wait_prof_name(uint32_t ordinal)
{
    switch (ordinal) {
    case 99:  return "KeDelayExecutionThread";
    case 158: return "KeWaitForMultipleObjects";
    case 159: return "KeWaitForSingleObject";
    case 190: return "NtCreateFile";
    case 202: return "NtOpenFile";
    case 219: return "NtReadFile";
    case 233: return "NtWaitForSingleObject";
    case 234: return "NtWaitForSingleObjectEx";
    case 235: return "NtWaitForMultipleObjectsEx";
    case 236: return "NtWriteFile";
    case 238: return "NtYieldExecution";
    case 277: return "RtlEnterCriticalSection";
    default:  return NULL;
    }
}

static int by_total(const void *a, const void *b)
{
    const WaitProfSite *x = (const WaitProfSite *)a, *y = (const WaitProfSite *)b;
    if (x->used != y->used)
        return x->used ? -1 : 1;
    if (x->tot_ns != y->tot_ns)
        return x->tot_ns > y->tot_ns ? -1 : 1;
    if (x->caller != y->caller)
        return x->caller < y->caller ? -1 : 1;
    return 0;
}

size_t wait_prof_report(WaitProfTable *t, FILE *f, size_t top)
{
    size_t i, used = 0, shown = 0;
    uint64_t all = 0;

    qsort(t->site, WAIT_PROF_SITES, sizeof t->site[0], by_total);
    for (i = 0; i < WAIT_PROF_SITES && t->site[i].used; i++) {
        used++;
        all += t->site[i].tot_ns;
    }
    fprintf(f, "[WAITPROF] %llu blocking kernel calls at %zu sites, %.1f ms in all%s\n",
            (unsigned long long)t->calls, used, all / 1e6,
            t->dropped ? " (table full: some calls not counted)" : "");
    fprintf(f, "[WAITPROF]  thr ordinal                       site       via                   "
               "calls    total ms  max ms  timeouts\n");
    for (i = 0; i < used && (!top || shown < top); i++, shown++) {
        const WaitProfSite *s = &t->site[i];
        const char *name = wait_prof_name(s->ordinal);
        char ord[40];
        if (name)
            snprintf(ord, sizeof ord, "%u %s", s->ordinal, name);
        else
            snprintf(ord, sizeof ord, "%u", s->ordinal);
        fprintf(f, "[WAITPROF]  t%-2u %-29.29s 0x%08X 0x%08X 0x%08X %7u %11.1f %7.1f %9u\n",
                s->thread, ord, s->caller, s->via[0], s->via[1], s->n,
                s->tot_ns / 1e6, s->max_ns / 1e6, s->timeouts);
    }
    if (shown < used)
        fprintf(f, "[WAITPROF]  ... %zu more sites\n", used - shown);
    fflush(f);
    return shown;
}
