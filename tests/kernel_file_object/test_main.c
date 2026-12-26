/*
 * Guest FILE_OBJECTs for file handles (D4, 2026-12-21).
 *
 * A title passes IoQueryFileInformation (75) and IoQueryVolumeInformation
 * (76) the FILE_OBJECT pointer ObReferenceObjectByHandle gave it for a file
 * handle (Galleon calls 76). That reference used to write NULL, and both
 * calls returned STATUS_INVALID_PARAMETER.
 *
 * Covers, through the thunk dispatcher: the body and its fields (header
 * counts and type, Type, Flags, CurrentByteOffset); a second reference and
 * a duplicated handle giving the same pointer; an independent open of the
 * same file giving another; both Io* queries, ReturnedLength included; a
 * query through the pointer after every handle is closed; the object's end
 * at the last dereference; type mismatches both ways; invalid pointers; a
 * short buffer.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp, g_ecx;
extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-64s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define G16(va) (*(volatile uint16_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define G8(va)  (*(volatile uint8_t  *)((uintptr_t)(va) + g_xbox_mem_offset))
#define GP(va)  ((uint8_t *)((uintptr_t)(va) + g_xbox_mem_offset))

enum { ORD_IOQFILE = 75, ORD_IOQVOL = 76, ORD_NTCLOSE = 187, ORD_NTEVENT = 189,
       ORD_NTCREATE = 190, ORD_NTDUP = 197, ORD_NTWRITE = 236, ORD_OBREF = 246,
       ORD_OBDEREF = 250, ORD_OBREFOBJ = 251 };
static const uint32_t ORDS[] = { ORD_IOQFILE, ORD_IOQVOL, ORD_NTCLOSE, ORD_NTEVENT,
    ORD_NTCREATE, ORD_NTDUP, ORD_NTWRITE, ORD_OBREF, ORD_OBDEREF, ORD_OBREFOBJ };
#define NORDS (sizeof ORDS / sizeof ORDS[0])

static uint32_t g_thunks, g_stack, g_scratch;

static recomp_func_t lookup_ord(uint32_t ordinal)
{
    unsigned i;
    for (i = 0; i < NORDS; i++)
        if (ORDS[i] == ordinal)
            return recomp_lookup_kernel(G32(g_thunks + 4 * i));
    return NULL;
}

static uint32_t call(uint32_t ordinal, int argc, const uint32_t *argv)
{
    recomp_func_t fn = lookup_ord(ordinal);
    int i;
    if (!fn) {
        printf("  ordinal %u did not resolve\n", ordinal);
        failures++;
        return 0xFFFFFFFFu;
    }
    G32(g_stack) = 0xBEEF0001u;
    for (i = 0; i < argc; i++)
        G32(g_stack + 4 + 4 * i) = argv[i];
    g_esp = g_stack;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}
#define CALL(ord, ...) call((ord), \
    (int)(sizeof((uint32_t[]){__VA_ARGS__}) / 4), (uint32_t[]){__VA_ARGS__})

static void fastcall(uint32_t ordinal, uint32_t ecx)
{
    recomp_func_t fn = lookup_ord(ordinal);
    g_ecx = ecx;
    if (fn) fn();
}

static uint32_t file_type(void)   { return XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE; }
static uint32_t thread_type(void) { return XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE; }

static uint32_t open_file(const char *path, uint32_t disposition)
{
    uint32_t oa = g_scratch + 0x100, str = g_scratch + 0x140;
    uint32_t ph = g_scratch + 0x10, ios = g_scratch + 0x18;
    uint16_t n = (uint16_t)strlen(path);
    memcpy(GP(str + 8), path, n + 1);
    G16(str) = n; G16(str + 2) = (uint16_t)(n + 1); G32(str + 4) = str + 8;
    G32(oa) = 0; G32(oa + 4) = str; G32(oa + 8) = 0x40;
    G32(ph) = 0;
    /* R|W|SYNCHRONIZE, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE */
    if (CALL(ORD_NTCREATE, ph, 0xC0100000u, oa, ios, 0, 0x80, 3, disposition, 0x60) != 0)
        return 0;
    return G32(ph);
}

/* ObReferenceObjectByHandle(h, type, &object): the status; *out the object. */
static uint32_t obref(uint32_t h, uint32_t type, uint32_t *out)
{
    uint32_t st;
    G32(g_scratch + 0x200) = 0xCCCCCCCCu;
    st = CALL(ORD_OBREF, h, type, g_scratch + 0x200);
    *out = G32(g_scratch + 0x200);
    return st;
}

static uint32_t ioquery(uint32_t ord, uint32_t fo, uint32_t cls, uint32_t len, uint32_t *ret)
{
    uint32_t st;
    memset(GP(g_scratch + 0x400), 0xAB, 0x100);
    G32(g_scratch + 0x500) = 0xCCCCCCCCu;
    st = CALL(ord, fo, cls, len, g_scratch + 0x400, g_scratch + 0x500);
    if (ret) *ret = G32(g_scratch + 0x500);
    return st;
}

static void test_file_objects(void)
{
    char d[200];
    uint32_t h, dup, other, ev, obj, obj2, obj3, st, ret;
    const char text[] = "hello world";

    printf("a file handle has a guest FILE_OBJECT\n");
    h = open_file("T:\\fileobj.dat", 5 /* OVERWRITE_IF */);
    check(h != 0, "the file opens", NULL);
    memcpy(GP(g_scratch + 0x600), text, sizeof text - 1);
    st = CALL(ORD_NTWRITE, h, 0, 0, 0, g_scratch + 0x20, g_scratch + 0x600,
              (uint32_t)(sizeof text - 1), 0);
    check(st == 0, "11 bytes written", NULL);

    st = obref(h, file_type(), &obj);
    snprintf(d, sizeof d, "status 0x%08X object 0x%08X", st, obj);
    check(st == 0 && obj && obj != 0xCCCCCCCCu, "ObReferenceObjectByHandle(&IoFileObjectType) gives one", d);
    if (!obj || obj == 0xCCCCCCCCu)
        return;
    snprintf(d, sizeof d, "pointers %u handles %u type 0x%08X",
             G32(obj - 0x10), G32(obj - 0xC), G32(obj - 8));
    check(G32(obj - 0x10) == 2 && G32(obj - 0xC) == 1 && G32(obj - 8) == file_type(),
          "its header: 2 pointer refs (1 + the handle), 1 handle, the file type", d);
    snprintf(d, sizeof d, "type %u flags 0x%02X", G16(obj), G8(obj + 3));
    check(G16(obj) == 5 && (G8(obj + 3) & 0x02), "Type IO_TYPE_FILE, FO_SYNCHRONOUS_IO", d);
    snprintf(d, sizeof d, "offset %u", G32(obj + 0x18));
    check(G32(obj + 0x18) == 11 && G32(obj + 0x1C) == 0, "CurrentByteOffset is 11 after the write", d);
    check(G32(obj + 4) == 0 && G32(obj + 8) == 0, "no device or context pointer (no host pointers)", NULL);

    st = obref(h, 0, &obj2);
    check(st == 0 && obj2 == obj, "a second reference (no type) gives the same pointer", NULL);
    check(G32(obj - 0x10) == 3, "and counts it", NULL);

    printf("a duplicated handle leads to the same object\n");
    G32(g_scratch + 0x30) = 0;
    st = CALL(ORD_NTDUP, h, g_scratch + 0x30, 2);
    dup = G32(g_scratch + 0x30);
    check(st == 0 && dup && dup != h, "NtDuplicateObject gives a new token", NULL);
    st = obref(dup, file_type(), &obj3);
    snprintf(d, sizeof d, "0x%08X vs 0x%08X", obj3, obj);
    check(st == 0 && obj3 == obj, "its object is the same pointer", d);
    snprintf(d, sizeof d, "handles %u pointers %u", G32(obj - 0xC), G32(obj - 0x10));
    check(G32(obj - 0xC) == 2 && G32(obj - 0x10) == 5, "2 handles, 3 refs + 2 handles", d);

    printf("an independent open is another object\n");
    other = open_file("T:\\fileobj.dat", 1 /* OPEN */);
    st = obref(other, file_type(), &obj2);
    check(st == 0 && obj2 && obj2 != obj, "a second open of the name: another pointer", NULL);
    fastcall(ORD_OBDEREF, obj2);
    CALL(ORD_NTCLOSE, other);

    printf("IoQueryFileInformation / IoQueryVolumeInformation\n");
    st = ioquery(ORD_IOQFILE, obj, 5 /* FileStandardInformation */, 0x18, &ret);
    snprintf(d, sizeof d, "status 0x%08X EndOfFile %u returned %u", st, G32(g_scratch + 0x408), ret);
    check(st == 0 && G32(g_scratch + 0x408) == 11 && ret && ret != 0xCCCCCCCCu,
          "FileStandardInformation: EndOfFile 11, ReturnedLength set", d);
    st = ioquery(ORD_IOQFILE, obj, 14 /* FilePositionInformation */, 8, &ret);
    snprintf(d, sizeof d, "status 0x%08X position %u returned %u", st, G32(g_scratch + 0x400), ret);
    check(st == 0 && G32(g_scratch + 0x400) == 11 && ret == 8, "FilePositionInformation: 11, 8 bytes", d);
    st = ioquery(ORD_IOQVOL, obj, 3 /* FileFsSizeInformation */, 24, &ret);
    snprintf(d, sizeof d, "status 0x%08X bytes/sector %u sectors/cluster %u", st,
             G32(g_scratch + 0x410 + 4), G32(g_scratch + 0x410));
    check(st == 0 && G32(g_scratch + 0x414) == 512 && G32(g_scratch + 0x410) == 32,
          "FileFsSizeInformation: 512-byte sectors, 32 a cluster", d);
    st = ioquery(ORD_IOQFILE, obj, 5, 4, &ret);
    snprintf(d, sizeof d, "status 0x%08X first byte 0x%02X", st, G8(g_scratch + 0x400));
    check(st == 0xC0000004u && G8(g_scratch + 0x400) == 0xAB && G8(g_scratch + 0x417) == 0xAB,
          "a short buffer: INFO_LENGTH_MISMATCH, nothing written", d);
    st = ioquery(ORD_IOQVOL, obj, 3, 8, &ret);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0xC0000004u && G8(g_scratch + 0x408) == 0xAB,
          "a short FileFsSizeInformation buffer: the same", d);

    printf("the object outlives its handles while referenced\n");
    CALL(ORD_NTCLOSE, h);
    CALL(ORD_NTCLOSE, dup);
    snprintf(d, sizeof d, "handles %u pointers %u", G32(obj - 0xC), G32(obj - 0x10));
    check(G32(obj - 0xC) == 0 && G32(obj - 0x10) == 3, "no handles, 3 refs", d);
    st = ioquery(ORD_IOQFILE, obj, 5, 0x18, &ret);
    snprintf(d, sizeof d, "status 0x%08X EndOfFile %u", st, G32(g_scratch + 0x408));
    check(st == 0 && G32(g_scratch + 0x408) == 11, "a query through it still answers", d);
    fastcall(ORD_OBREFOBJ, obj);
    check(G32(obj - 0x10) == 4, "ObfReferenceObject counts", NULL);
    fastcall(ORD_OBDEREF, obj);
    fastcall(ORD_OBDEREF, obj);
    fastcall(ORD_OBDEREF, obj);
    st = ioquery(ORD_IOQFILE, obj, 5, 0x18, &ret);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "one reference left: still there", d);
    fastcall(ORD_OBDEREF, obj);
    st = ioquery(ORD_IOQFILE, obj, 5, 0x18, &ret);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0xC000000Du, "the last dereference ends it (INVALID_PARAMETER after)", d);

    printf("DUPLICATE_CLOSE_SOURCE moves the handle to the duplicate\n");
    h = open_file("T:\\fileobj.dat", 1);
    st = obref(h, file_type(), &obj);
    check(st == 0 && obj, "a fresh object", NULL);
    G32(g_scratch + 0x30) = 0;
    st = CALL(ORD_NTDUP, h, g_scratch + 0x30, 3 /* CLOSE_SOURCE | SAME_ACCESS */);
    dup = G32(g_scratch + 0x30);
    snprintf(d, sizeof d, "status 0x%08X handles %u", st, obj ? G32(obj - 0xC) : 99);
    check(st == 0 && dup && G32(obj - 0xC) == 1, "still one handle, the duplicate", d);
    st = obref(dup, file_type(), &obj2);
    check(st == 0 && obj2 == obj, "the duplicate leads to the same object", NULL);
    fastcall(ORD_OBDEREF, obj2);
    CALL(ORD_NTCLOSE, h);           /* the stale source: nothing left to close */
    st = ioquery(ORD_IOQFILE, obj, 5, 0x18, &ret);
    snprintf(d, sizeof d, "status 0x%08X EndOfFile %u", st, G32(g_scratch + 0x408));
    check(st == 0 && G32(g_scratch + 0x408) == 11 && G32(obj - 0xC) == 1,
          "a close of the stale source token changes nothing", d);
    CALL(ORD_NTCLOSE, dup);
    st = ioquery(ORD_IOQFILE, obj, 5, 0x18, &ret);
    check(st == 0, "after the duplicate's close, the reference still answers", NULL);
    fastcall(ORD_OBDEREF, obj);
    check(ioquery(ORD_IOQFILE, obj, 5, 0x18, NULL) == 0xC000000Du, "and goes with it", NULL);

    printf("mismatches and bad pointers\n");
    h = open_file("T:\\fileobj.dat", 1);
    st = obref(h, thread_type(), &obj);
    snprintf(d, sizeof d, "status 0x%08X object 0x%08X", st, obj);
    check(st == 0xC0000024u && obj == 0, "a file asked as a thread: OBJECT_TYPE_MISMATCH", d);
    G32(g_scratch + 0x40) = 0;
    CALL(ORD_NTEVENT, g_scratch + 0x40, 0, 0, 0);
    ev = G32(g_scratch + 0x40);
    st = obref(ev, file_type(), &obj);
    snprintf(d, sizeof d, "status 0x%08X object 0x%08X", st, obj);
    check(ev && st == 0xC0000024u && obj == 0, "an event asked as a file: OBJECT_TYPE_MISMATCH", d);
    st = obref(ev, 0, &obj);
    check(st == 0 && obj == 0, "an event with no type: success, NULL, as before", NULL);
    check(ioquery(ORD_IOQFILE, 0, 5, 0x18, NULL) == 0xC000000Du, "IoQueryFileInformation(NULL): INVALID_PARAMETER", NULL);
    check(ioquery(ORD_IOQVOL, g_scratch + 0x800, 3, 24, NULL) == 0xC000000Du,
          "IoQueryVolumeInformation(not an object): INVALID_PARAMETER", NULL);
    CALL(ORD_NTCLOSE, ev);
    CALL(ORD_NTCLOSE, h);
}

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long len;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    b = malloc((size_t)len);
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)len;
    return b;
}

int main(int argc, char **argv)
{
    char tmpl[] = "/tmp/kfileobjXXXXXX", cmd[300];
    size_t n = 0;
    unsigned char *xbe;
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!mkdtemp(tmpl)) return 2;
    setenv("XDG_DATA_HOME", tmpl, 1);

    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || !xbox_MemoryLayoutInit(xbe, n)) {
        printf("cannot map guest memory (run tools/conformance/mkxbe.py)\n");
        return 2;
    }
    g_thunks  = xbox_HeapAlloc(0x1000, 4096);
    g_stack   = xbox_HeapAlloc(0x1000, 4096);
    g_scratch = xbox_HeapAlloc(0x1000, 4096);
    for (i = 0; i < NORDS; i++)
        G32(g_thunks + 4 * i) = 0x80000000u | ORDS[i];
    G32(g_thunks + 4 * NORDS) = 0;
    xbox_kernel_set_thunk_address(g_thunks, NORDS + 1);
    xbox_kernel_bridge_init();

    test_file_objects();

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmpl);
    (void)system(cmd);
    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
