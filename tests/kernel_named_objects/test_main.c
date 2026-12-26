/*
 * Named kernel objects (kernel_bridge.c, "Named events, semaphores and
 * mutants").
 *
 * Before: NtCreateEvent / NtCreateSemaphore / NtCreateMutant ignored the
 * name, so two creates of one name made two objects, and ObOpenObjectByName
 * returned success with no handle. XAPI's CreateEvent(name) passes
 * OBJ_OPENIF and the named-objects directory (-4) and reads
 * STATUS_OBJECT_NAME_EXISTS as ERROR_ALREADY_EXISTS (nxdk lib/winapi/sync.c).
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

static uint8_t *mem;
static int failures;
#define G32(va) (*(volatile uint32_t *)(mem + (va)))
#define G16(va) (*(volatile uint16_t *)(mem + (va)))

enum { THUNK_VA = 0x10000, STACK_VA = 0x20000, OA_VA = 0x30000, STR_VA = 0x30020,
       TEXT_VA = 0x30040, H_VA = 0x30100, ZERO_VA = 0x30200 };
enum { S_EVENT, S_SEM, S_MUTANT, S_OPEN, S_CLOSE, S_SET, S_WAIT,
       S_EVTYPE, S_SEMTYPE, S_COUNT };
static const uint32_t ordinals[S_COUNT] = { 189, 193, 192, 243, 187, 225, 234, 16, 30 };

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-64s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint32_t call(int slot, int n, const uint32_t *a)
{
    recomp_func_t fn = recomp_lookup_kernel(G32(THUNK_VA + 4u * (uint32_t)slot));
    int i;
    if (!fn) return 0xFFFFFFFFu;
    G32(STACK_VA) = 0xBEEF0001u;
    for (i = 0; i < n; i++)
        G32(STACK_VA + 4u + 4u * (uint32_t)i) = a[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}

/* OBJECT_ATTRIBUTES at OA_VA naming `name` in the named-objects directory. */
static uint32_t oa(const char *name, uint32_t attrs)
{
    size_t n = strlen(name);
    memcpy(mem + TEXT_VA, name, n + 1);
    G16(STR_VA) = (uint16_t)n;
    G16(STR_VA + 2) = (uint16_t)(n + 1);
    G32(STR_VA + 4) = TEXT_VA;
    G32(OA_VA) = 0xFFFFFFFCu;           /* ObWin32NamedObjectsDirectory() */
    G32(OA_VA + 4) = STR_VA;
    G32(OA_VA + 8) = attrs;
    return OA_VA;
}

static uint32_t create_event(const char *name, uint32_t attrs, uint32_t *h)
{
    uint32_t a[4] = { H_VA, oa(name, attrs), 1 /* sync */, 0 }, st;
    G32(H_VA) = 0;
    st = call(S_EVENT, 4, a);
    *h = G32(H_VA);
    return st;
}

static uint32_t open_by_name(const char *name, uint32_t type, uint32_t *h)
{
    uint32_t a[4] = { oa(name, 0x40), type, 0, H_VA }, st;
    G32(H_VA) = 0xCCCCCCCCu;
    st = call(S_OPEN, 4, a);
    *h = G32(H_VA);
    return st;
}

static void close_h(uint32_t h) { call(S_CLOSE, 1, &h); }

static uint32_t wait0(uint32_t h)
{
    uint32_t a[4] = { h, 1, 0, ZERO_VA };
    return call(S_WAIT, 4, a);
}

int main(void)
{
    char detail[160];
    uint32_t st, h1, h2, h3, h4, evtype, semtype;
    int k;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) { printf("no guest memory\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    for (k = 0; k < S_COUNT; k++)
        G32(THUNK_VA + 4u * (uint32_t)k) = 0x80000000u | ordinals[k];
    xbox_kernel_set_thunk_address(THUNK_VA, S_COUNT);
    xbox_kernel_bridge_init();
    evtype = G32(THUNK_VA + 4u * S_EVTYPE);     /* &ExEventObjectType */
    semtype = G32(THUNK_VA + 4u * S_SEMTYPE);
    G32(ZERO_VA) = 0; G32(ZERO_VA + 4) = 0;

    /* ── create, create again ── */
    st = create_event("GameReady", 0x80, &h1);
    snprintf(detail, sizeof detail, "status 0x%08X, handle 0x%08X", st, h1);
    check(st == 0 && h1, "NtCreateEvent of a new name: STATUS_SUCCESS", detail);
    st = create_event("GameReady", 0x80, &h2);
    snprintf(detail, sizeof detail, "status 0x%08X, handle 0x%08X", st, h2);
    check(st == 0x40000000u && h2 && h2 != h1,
          "the same name with OBJ_OPENIF: STATUS_OBJECT_NAME_EXISTS, a new handle",
          detail);
    {
        uint32_t a[2] = { h2, 0 };
        call(S_SET, 2, a);
    }
    st = wait0(h1);
    snprintf(detail, sizeof detail, "wait 0x%08X", st);
    check(st == 0, "both handles name one event: a set through one, seen by the other",
          detail);
    st = wait0(h1);
    check(st == 0x102u, "and it was a synchronization event (the wait took it)", NULL);
    st = create_event("GameReady", 0, &h3);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000035u, "without OBJ_OPENIF: STATUS_OBJECT_NAME_COLLISION", detail);
    {
        uint32_t a[4] = { H_VA, oa("GameReady", 0x80), 0, 4 };
        st = call(S_SEM, 4, a);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0xC0000024u, "a semaphore of an event's name: STATUS_OBJECT_TYPE_MISMATCH",
              detail);
    }

    /* ── ObOpenObjectByName ── */
    st = open_by_name("gameready", evtype, &h3);
    snprintf(detail, sizeof detail, "status 0x%08X, handle 0x%08X", st, h3);
    check(st == 0 && h3 && h3 != 0xCCCCCCCCu,
          "ObOpenObjectByName(event type) finds it, case-insensitively", detail);
    {
        uint32_t a[2] = { h3, 0 };
        call(S_SET, 2, a);
    }
    check(wait0(h2) == 0, "the opened handle names the same event", NULL);
    st = open_by_name("GameReady", semtype, &h4);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000024u, "ObOpenObjectByName(semaphore type): type mismatch", detail);
    st = open_by_name("NoSuchName", evtype, &h4);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000034u, "an unknown name: STATUS_OBJECT_NAME_NOT_FOUND", detail);

    /* ── the name goes with the last handle ── */
    close_h(h1);
    close_h(h2);
    st = open_by_name("GameReady", evtype, &h4);
    check(st == 0, "with one handle left the name still opens", NULL);
    close_h(h4);
    close_h(h3);
    st = open_by_name("GameReady", evtype, &h4);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0xC0000034u, "after the last close the name is gone", detail);
    st = create_event("GameReady", 0x80, &h1);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == 0, "and a create makes a new object (STATUS_SUCCESS)", detail);
    close_h(h1);

    /* ── mutants and semaphores too ── */
    {
        uint32_t a[3] = { H_VA, oa("Lock", 0x80), 0 };
        st = call(S_MUTANT, 3, a);
        h1 = G32(H_VA);
        a[1] = oa("Lock", 0x80);
        st = call(S_MUTANT, 3, a);
        h2 = G32(H_VA);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0x40000000u && h2 != h1, "NtCreateMutant of a name that exists: EXISTS",
              detail);
        close_h(h1); close_h(h2);
    }
    {
        uint32_t a[4] = { H_VA, oa("Slots", 0x80), 1, 4 };
        st = call(S_SEM, 4, a);
        h1 = G32(H_VA);
        st = open_by_name("Slots", semtype, &h2);
        check(st == 0 && h2, "ObOpenObjectByName(semaphore type) opens a semaphore", NULL);
        check(wait0(h2) == 0 && wait0(h1) == 0x102u,
              "one count, taken through the opened handle", NULL);
        close_h(h1); close_h(h2);
    }
    {
        /* No name: unnamed creates are not looked up. */
        uint32_t a[4] = { H_VA, 0, 1, 0 };
        st = call(S_EVENT, 4, a);
        check(st == 0, "an unnamed create is unaffected", NULL);
    }

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
