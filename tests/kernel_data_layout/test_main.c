/*
 * The kernel data page: no two exports share storage.
 *
 * KeInterruptTime was given 0x520 of the page, inside IdexChannelObject's
 * reserved 0x500-0x6FF. Its High2Time (+8) was the Flink of the channel's
 * DeviceQueue.DeviceListHead (+0x28), so the 1 ms clock tick kept writing the
 * time's high half over an empty circular list. XAPI's file cancel (Double
 * S.T.E.A.L 2, sub_00112972) walks that list and stops only at its head: it
 * went on through low memory, took address 0 for an entry (its IRP at
 * 0 - 0x3C) and faulted at 0xFFFFFFC9.
 *
 * Asks for each export as a title does (its thunk, or the call for the ones
 * routed as functions), so it knows no offsets. The sizes are the console's
 * (nxdk xboxkrnl.h), except the object types from 16 to 71 and 259: an
 * OBJECT_TYPE is 28 bytes, but those slots hold one word that only stands for
 * the type, 16 bytes apart.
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

extern ptrdiff_t g_xbox_mem_offset;
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;

static uint8_t *mem;
static int failures;
#define G32(va) (*(volatile uint32_t *)(mem + (va)))

enum { THUNK_VA = 0x10000, STACK_VA = 0x20000, IDEX_LIST = 0x28 };

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-64s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static const struct { uint32_t ordinal, size; const char *name; int string; } EXPORTS[] = {
    {  16,   4, "ExEventObjectType", 0 },
    {  22,   4, "ExMutantObjectType", 0 },
    {  30,   4, "ExSemaphoreObjectType", 0 },
    {  31,   4, "ExTimerObjectType", 0 },
    {  40,   4, "HalDiskCachePartitionCount", 0 },
    {  41,   8, "HalDiskModelNumber", 1 },
    {  42,   8, "HalDiskSerialNumber", 1 },
    {  64,   4, "IoCompletionObjectType", 0 },
    {  70,   4, "IoDeviceObjectType", 0 },
    {  71,   4, "IoFileObjectType", 0 },
    { 102,  32, "MmGlobalData", 0 },
    { 120,  12, "KeInterruptTime", 0 },
    { 154,  12, "KeSystemTime", 0 },
    { 156,   4, "KeTickCount", 0 },
    { 157,   4, "KeTimeIncrement", 0 },
    { 162,  20, "KiBugCheckData", 0 },
    { 164,   4, "LaunchDataPage", 0 },
    { 240,  28, "ObDirectoryObjectType", 0 },
    { 245,  48, "ObpObjectHandleTable", 0 },
    { 249,  28, "ObSymbolicLinkObjectType", 0 },
    { 259,   4, "PsThreadObjectType", 0 },
    { 322,   8, "XboxHardwareInfo", 0 },
    { 323,  16, "XboxHDKey", 0 },
    { 324,   8, "XboxKrnlVersion", 0 },
    { 325,  16, "XboxSignatureKey", 0 },
    { 326,   8, "XeImageFileName", 1 },
    { 353,  16, "XboxLANKey", 0 },
    { 354, 256, "XboxAlternateSignatureKeys", 0 },
    { 355, 284, "XePublicKeyData", 0 },
    { 356,   4, "HalBootSMCVideoMode", 0 },
    { 357, 512, "IdexChannelObject", 0 },   /* the runtime's reserved region */
};
#define N ((int)(sizeof EXPORTS / sizeof EXPORTS[0]))

/* An export's address: its thunk, or what the call gives for an export the
 * bridge still routes as a function. */
static uint32_t export_va(int k)
{
    uint32_t va = G32(THUNK_VA + 4u * (uint32_t)k);
    recomp_func_t fn = recomp_lookup_kernel(va);
    if (!fn) return va;
    G32(STACK_VA) = 0xBEEF0001u;
    g_esp = STACK_VA;
    g_eax = 0;
    fn();
    return g_eax;
}

/* KeInterruptTime, KeSystemTime, KeTickCount */
static int is_clock(uint32_t ordinal)
{
    return ordinal == 120 || ordinal == 154 || ordinal == 156;
}

int main(void)
{
    static uint32_t r_va[N];
    static struct { uint32_t va, size; const char *name; } r[2 * N];
    uint32_t kdata, head = 0;
    char detail[200];
    int k, j, n = 0, inside = 1, clash = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) { printf("no guest memory\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    for (k = 0; k < N; k++)
        G32(THUNK_VA + 4u * (uint32_t)k) = 0x80000000u | EXPORTS[k].ordinal;
    xbox_kernel_set_thunk_address(THUNK_VA, N);
    xbox_kernel_bridge_init();
    kdata = XBOX_KERNEL_DATA_BASE;

    for (k = 0; k < N; k++) {
        uint32_t va = export_va(k);
        r_va[k] = va;
        r[n].va = va; r[n].size = EXPORTS[k].size; r[n++].name = EXPORTS[k].name;
        if (EXPORTS[k].string) {            /* its text: MaximumLength bytes at Buffer */
            r[n].va = G32(va + 4); r[n].size = G32(va) >> 16; r[n++].name = "(its text)";
        }
        if (EXPORTS[k].ordinal == 357) head = va + IDEX_LIST;
    }
    for (k = 0; k < n; k++)
        if (r[k].va < kdata || r[k].va + r[k].size > kdata + XBOX_KERNEL_DATA_SIZE) {
            printf("    %s at 0x%08X is outside the page\n", r[k].name, r[k].va);
            inside = 0;
        }
    check(inside, "every data export lies in the kernel data page", NULL);
    for (k = 0; k < n; k++)
        for (j = k + 1; j < n; j++)
            if (r[k].va < r[j].va + r[j].size && r[j].va < r[k].va + r[k].size) {
                printf("    %s (+0x%03X, %u) and %s (+0x%03X, %u) overlap\n",
                       r[k].name, r[k].va - kdata, r[k].size,
                       r[j].name, r[j].va - kdata, r[j].size);
                clash++;
            }
    check(!clash, "no two of them overlap", NULL);

    check(G32(head) == head && G32(head + 4) == head, "the IDE queue starts empty", NULL);
    /* A clock tick writes the three clocks and nothing else in the page. */
    {
        static uint8_t before[XBOX_KERNEL_DATA_SIZE];
        uint32_t off, stray = 0, moved = 0, clock;

        for (k = 0; k < N; k++)
            if (is_clock(EXPORTS[k].ordinal))
                memset(mem + r_va[k], 0xA5, EXPORTS[k].size);
        memcpy(before, mem + kdata, sizeof before);
        xbox_KeTimeDataUpdate();
        for (k = 0; k < N; k++)
            if (is_clock(EXPORTS[k].ordinal)
                && memcmp(before + (r_va[k] - kdata), mem + r_va[k], EXPORTS[k].size) != 0)
                moved++;
        check(moved == 3, "a clock tick writes all three clocks", NULL);
        for (off = 0; off < XBOX_KERNEL_DATA_SIZE; off++) {
            if (before[off] == mem[kdata + off])
                continue;
            for (clock = 0, k = 0; k < N; k++)
                if (is_clock(EXPORTS[k].ordinal) && kdata + off >= r_va[k]
                    && kdata + off < r_va[k] + EXPORTS[k].size)
                    clock = 1;
            if (!clock && !stray++)
                printf("    +0x%03X changed\n", off);
        }
        check(!stray, "and nothing else in the page", NULL);
    }
    snprintf(detail, sizeof detail, "head 0x%08X, links 0x%08X 0x%08X",
             head, G32(head), G32(head + 4));
    check(G32(head) == head && G32(head + 4) == head,
          "and the IDE queue is still empty", detail);

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
