/**
 * kernel_bridge.c - Bridge between translated game code and kernel functions
 *
 * Problem:
 *   Translated game code calls kernel functions via indirect calls through
 *   the kernel thunk table at VA 0x0036B7C0. In the XBE file, these entries
 *   contain unresolved ordinals (0x80000000 | ordinal). On real Xbox hardware,
 *   the kernel loader replaces these with actual function pointers before the
 *   game runs.
 *
 * Solution:
 *   1. After xbox_MemoryLayoutInit copies .rdata, call xbox_kernel_bridge_init()
 *   2. Replace each ordinal entry in Xbox memory with a synthetic VA
 *   3. When RECOMP_ICALL encounters a synthetic VA, route it to a per-ordinal
 *      bridge function that reads args from the simulated Xbox stack, translates
 *      pointer arguments from Xbox VA→native, and calls the kernel function.
 *
 * Synthetic VA scheme:
 *   Each thunk slot i gets VA 0xFE000000 + i*4
 *   The lookup function checks this range and dispatches appropriately.
 *
 * Why per-ordinal bridges instead of a generic trampoline:
 *   Kernel functions receive Xbox pointers (32-bit VAs) that must be translated
 *   to native pointers by adding g_xbox_mem_offset. Different functions have
 *   different parameter layouts (pointer vs value), so each needs its own bridge.
 */

#include "kernel.h"
#include "kernel_console_keys.h"
#include "kernel_launch.h"
#include "kernel_missing.h"
#include "kernel_pacing.h"
#include "nv2a_ptimer.h"
#include "kernel_wake.h"
#include "kernel_wait_prof.h"
#include "recomp_env.h"
#include "recomp_exit_hook.h"
#include "platform/recomp_restart.h"
#include "platform/host_time.h"
#include "platform/android_host.h"   /* the fastest core (Android) */
#include "platform/latency_trace.h"
#include "platform/timeline_trace.h"   /* RECOMP_TRACE=timeline */
#include "xbox_memory_layout.h"
#include "recomp_icall_feedback.h"
#include "xbox_crash.h"
#include "xbox_seh.h"
#include <stdio.h>
#ifndef _WIN32
#include <pthread.h>
#endif
/* stdlib.h is load-bearing, not tidiness. Without it C89 implicit declaration
 * makes malloc return `int`, so bridge_spawn_thread truncated its heap pointer
 * to 32 bits and sign-extended it into a `struct bridge_thread_start *`. Every
 * subsequent s->field wrote to an address that had nothing to do with the
 * allocation. MSVC says so (C4013 + C4047 "differs in levels of indirection")
 * but only as warnings, and this file is compiled with /W4 /WX-. */
#include <stdlib.h>
#include <float.h>
/* Section B string helpers: wcslen helper, case folding.
 * ctype.h/wctype.h are not pulled in by the platform headers on either host. */
#include <string.h>
#include <ctype.h>
#include <wctype.h>
#include "../platform/xr_log.h"   /* the print gate (also force-included) */
#include "nvr/nvr_capture.h"

/* Access to recompiled code registers. Per-thread: RECOMP_TLS comes from
 * xbox_memory_layout.h and must match the definitions there -- a plain extern
 * here binds to the TLS template rather than the calling thread's copy, which
 * reads as every register being zero. */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;
extern RECOMP_TLS uint32_t g_seh_ebp;
extern RECOMP_TLS uint32_t g_ebp;
extern ptrdiff_t g_xbox_mem_offset;

/* Dispatch table lookup (for function pointer args) */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
/* Timer DPCs run on a host thread, which needs a guest stack under it. */
int  xbox_worker_stack_alloc(void);

recomp_func_t recomp_lookup_manual(uint32_t xbox_va);

/* Memory access - same as recomp_types.h MEM32 but without the #define guard */
#define BRIDGE_MEM32(addr) (*(volatile uint32_t *)((uintptr_t)(addr) + g_xbox_mem_offset))

/* Translate Xbox VA to native pointer (NULL-safe: 0 → NULL) */
#define XBOX_TO_NATIVE(va) ((va) ? (void*)((uintptr_t)(va) + g_xbox_mem_offset) : NULL)

/* ── Guest buffers the host is about to touch ───────────
 *
 * A bridge turns a guest VA into a host pointer by adding an offset, so a VA
 * the guest got wrong does not fail the call -- it faults inside the kernel
 * implementation, on a host stack with no recompiled frame in it and a fault
 * address that means nothing on its own.
 *
 * The dangerous shape is an address AND a length that both come from the
 * guest. NtReadFile is the clearest case: the host WRITES `length` bytes
 * through the pointer, so a buffer near the top of the mapping, or a length
 * that does not match the buffer it names, walks the host past the end of
 * guest memory writing file contents into whatever follows. Nothing above this
 * layer can catch it, because xbox_NtReadFile receives a host pointer and a
 * count and cannot know where the mapping ends.
 */
static int bridge_va_mapped(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;
    uint64_t mapped = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    if (va < 0x1000)            /* page zero is deliberately unmapped */
        return 0;
    if (end <= mapped)
        return 1;
    return va >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

/* STATUS_ACCESS_VIOLATION is what NT answers for a user buffer it cannot
 * touch, and it is far more useful to a title than a host crash: the call
 * fails, the guest gets a status it has a branch for, and the log names the
 * export, the buffer and the length. Warned once per export so a title that
 * does this in a loop does not bury the rest of the log. */
static int bridge_buf_ok(uint32_t va, uint32_t bytes, const char *export_name)
{
    static const char *seen[16];
    static int distinct;
    int i;

    if (!bytes)                                   /* nothing is accessed */
        return 1;
    if (va && bridge_va_mapped(va, bytes))
        return 1;

    for (i = 0; i < distinct; ++i)
        if (seen[i] == export_name)
            return 0;
    if (distinct < (int)(sizeof(seen) / sizeof(seen[0])))
        seen[distinct++] = export_name;

    fprintf(stderr,
            "  [KERNEL] %s: buffer 0x%08X length %u is not mapped guest "
            "memory; returning STATUS_ACCESS_VIOLATION\n",
            export_name, va, (unsigned)bytes);
    fflush(stderr);
    return 0;
}

/* ── Synthetic VA range (for function exports) ─────────── */

#define KERNEL_VA_BASE  0xFE000000u
#define KERNEL_VA_END   (KERNEL_VA_BASE + XBOX_KERNEL_THUNK_TABLE_SIZE * 4)

/* ── Kernel data exports ──────────────────────────────────
 *
 * Some kernel ordinals are DATA exports (structs/variables), not functions.
 * The game reads their thunk entries and dereferences the result to access
 * the data. These cannot use synthetic VAs — they must point to real,
 * dereferenceable addresses in the Xbox VA space.
 *
 * We allocate a "kernel data area" at XBOX_KERNEL_DATA_BASE and populate
 * it with the expected structures.
 */

#define BRIDGE_MEM16(addr) (*(volatile uint16_t *)((uintptr_t)(addr) + g_xbox_mem_offset))
#define BRIDGE_MEM8(addr)  (*(volatile uint8_t  *)((uintptr_t)(addr) + g_xbox_mem_offset))

/**
 * Get the Xbox VA of data for a kernel DATA export ordinal.
 * Returns 0 if the ordinal is not a data export (i.e., it's a function).
 */
static uint32_t kernel_data_va_for_ordinal(ULONG ordinal)
{
    /* Ordinals here are checked BEFORE function routing (see the thunk build
     * loop), so an ordinal listed by mistake turns a real kernel function into
     * a data address -- the title then calls it and jumps into kernel data.
     *
     * This table had a whole block shifted. 17 (ExFreePool), 65
     * (IoCreateDevice), 327 (XeLoadSection) and 328 (XeUnloadSection) are all
     * functions and were all being handed data addresses; Crimson Skies imports
     * every one of them. In the other direction, the genuine exports at 16, 353,
     * 354, 355, 356 and 357 got no thunk at all, so a title reading
     * XboxLANKey or KeTimeIncrement read whatever the function fallback left.
     *
     * test_bridge_ordinals.py now checks every entry below against the export
     * table, which is why the block cannot drift again unnoticed. */
    switch (ordinal) {
    case  16: return XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE;
    case  22: return XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE;
    case  30: return XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE;
    case  31: return XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE;
    case  40: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_CACHE_PARTS;
    case  41: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_MODEL_STR;
    case  42: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_SERIAL_STR;
    case  64: return XBOX_KERNEL_DATA_BASE + KDATA_IO_COMPLETION_TYPE;
    case  70: return XBOX_KERNEL_DATA_BASE + KDATA_IO_DEVICE_TYPE;
    case  71: return XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE;
    /* KeInterruptTime and KeSystemTime are KSYSTEM_TIME variables, not
     * functions: XAPI's GetTickCount-style readers load the export's
     * address from the thunk and read it. As function bridges the thunk
     * held a synthetic VA, and a read got whatever lies there. */
    case 120: return XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME;
    case 154: return XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME;
    case 156: return XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT;
    case 157: return XBOX_KERNEL_DATA_BASE + KDATA_TIME_INCREMENT;
    case 164: return XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE;
    case 259: return XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE;
    case 322: return XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO;
    case 323: return XBOX_KERNEL_DATA_BASE + KDATA_HD_KEY;
    case 324: return XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION;
    case 325: return XBOX_KERNEL_DATA_BASE + KDATA_SIGNATURE_KEY;
    case 326: return XBOX_KERNEL_DATA_BASE + KDATA_XE_IMAGE_FILENAME;
    case 353: return XBOX_KERNEL_DATA_BASE + KDATA_LAN_KEY;
    case 354: return XBOX_KERNEL_DATA_BASE + KDATA_ALT_SIGNATURE_KEYS;
    case 355: return XBOX_KERNEL_DATA_BASE + KDATA_XE_PUBLIC_KEY;
    case 356: return XBOX_KERNEL_DATA_BASE + KDATA_BOOT_SMC_VIDEO;
    case 357: return XBOX_KERNEL_DATA_BASE + KDATA_IDEX_CHANNEL;
    default:  return 0;  /* Not a data export */
    }
}

/**
 * Initialize kernel data export values at the kernel data area.
 * Called during bridge init, after Xbox memory is mapped.
 */
static void kernel_data_init(void)
{
    /* XboxHardwareInfo (ordinal 322) - XBOX_HARDWARE_INFO
     *   +0: ULONG Flags (0 = retail, 0x20 = devkit)
     *   +4: UCHAR GpuRevision
     *   +5: UCHAR McpRevision
     */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 0) = 0;   /* Retail */
    BRIDGE_MEM8(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 4) = 0xA1; /* NV2A A1 */
    BRIDGE_MEM8(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 5) = 0xB1; /* MCPX B1 */

    /* XboxKrnlVersion (ordinal 324) - XBOX_KRNL_VERSION
     *   +0: USHORT Major (1)
     *   +2: USHORT Minor (0)
     *   +4: USHORT Build (5849 = XDK version)
     *   +6: USHORT Qfe (0)
     */
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 0) = 1;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 2) = 0;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 4) = 5849;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 6) = 0;

    /* KeTickCount (156), KeInterruptTime (120) and KeSystemTime (154), from
     * the guest's clocks; the ke-tick thread (xbox_memory_layout.c) keeps
     * them current every millisecond. */
    xbox_KeTimeDataUpdate();

    /* LaunchDataPage (ordinal 164).
     *
     * This is how a title receives a command line. XGetLaunchInfo reads the
     * page, takes LaunchDataType from its first dword, and copies 3072 bytes
     * from +0x400; a type of 3 means those bytes *are* the command line.
     * Half-Life 2 does exactly that in sub_00596710, and falls back to the
     * empty string at 0x00772EA7 when the call fails -- which is what a NULL
     * page produces, so the engine started with no arguments and no map.
     *
     * On hardware the launcher fills this in before rebooting into the title.
     * RECOMP_CMDLINE does the same thing here, so a title can be told to load
     * a level the way the console would tell it: "+map intro".
     */
    {
        const char *cmdline = recomp_env(RENV_CMDLINE);
        const char *launch_file = recomp_env(RENV_LAUNCH_DATA);
        int from_launch = 0;

        /* A launch from the run before (HalReturnToFirmware below, and
         * kernel_launch.h): the page it saved, as XLaunchNewImage wrote it.
         * It wins over RECOMP_CMDLINE, as the console's launch would. The
         * file is used once, and the variable doesn't follow a later
         * restart. */
        if (launch_file && *launch_file) {
            FILE *f = fopen(launch_file, "rb");
            uint32_t page = f ? xbox_HeapAlloc(XBOX_LAUNCH_PAGE_SIZE, 4096) : 0;
            if (page) {
                uint8_t buf[XBOX_LAUNCH_PAGE_SIZE];
                size_t got = fread(buf, 1, sizeof buf, f), i;
                for (i = 0; i < XBOX_LAUNCH_PAGE_SIZE; i++)
                    BRIDGE_MEM8(page + (uint32_t)i) = i < got ? buf[i] : 0;
                BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) = page;
                fprintf(stderr, "  Launch data: type %u from the run before at 0x%08X"
                                " (%s, %zu bytes)\n", BRIDGE_MEM32(page), page, launch_file, got);
                from_launch = 1;
            } else {
                fprintf(stderr, "  Launch data: %s from the run before could not be read\n",
                        launch_file);
            }
            if (f)
                fclose(f);
            remove(launch_file);
            recomp_restart_setenv("RECOMP_LAUNCH_DATA=");
        }

        if (from_launch) {
            /* done */
        } else if (cmdline && *cmdline) {
            uint32_t page = xbox_HeapAlloc(0x1000 + 0x0C00, 4096);
            if (page) {
                size_t n = strlen(cmdline);
                size_t i;

                if (n > 0x0BFF)
                    n = 0x0BFF;
                BRIDGE_MEM32(page + 0) = 3;          /* LaunchDataType */
                /* The running title's id (certificate +8), which XAPI
                 * compares with its own: this used to be Half-Life 2's,
                 * 0x45410091, for every title. */
                {
                    uint32_t cert = 0, tid = 0;
                    if (BRIDGE_MEM32(XBOX_BASE_ADDRESS) == 0x48454258u) /* "XBEH" */
                        cert = BRIDGE_MEM32(XBOX_BASE_ADDRESS + 0x118);
                    if (cert >= XBOX_BASE_ADDRESS && cert < 0x00800000u)
                        tid = BRIDGE_MEM32(cert + 8);
                    BRIDGE_MEM32(page + 4) = tid;        /* title id */
                }
                for (i = 0; i < n; i++)
                    BRIDGE_MEM8(page + 0x400 + (uint32_t)i) =
                        (uint8_t)cmdline[i];
                BRIDGE_MEM8(page + 0x400 + (uint32_t)n) = 0;

                BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) =
                    page;
                fprintf(stderr, "  Launch data: type 3 at 0x%08X, "
                                "command line %s\n", page, cmdline);
            } else {
                BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) = 0;
            }
        } else {
            BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) = 0;
        }
    }

    /* Object-type exports. Each gets a DISTINCT non-zero value rather than 0.
     *
     * They were all zero, which is wrong twice over: a title that null-checks
     * one sees "no such type", and a title that distinguishes two of them --
     * ObReferenceObjectByHandle takes an expected type and compares it -- sees
     * every type as equal, so a mutant handle passes a check meant for events.
     * The values are opaque to the game; only identity and non-nullness matter,
     * so they are the export ordinal offset into the kernel data area, which
     * also makes a stray one recognisable in a crash dump.
     */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE)    = XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE)     = XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE)    = XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE) = XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE)     = XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE)      = XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE;

    /* KeTimeIncrement (ordinal 157) - 100ns units per clock tick. 0x2710 is
     * 1 ms, which is what KeTickCount above is updated at. A title dividing by
     * this to convert ticks to time gets a division by zero if it is left 0. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TIME_INCREMENT) = 0x2710;

    /* HalBootSMCVideoMode (ordinal 356) - the AV pack the SMC reported at
     * boot. Stock 0; 1 (HDTV pack) when xbox_SetVideoSettings asked for
     * 480p/720p/1080i, since XGetVideoFlags keeps those only on 1. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_BOOT_SMC_VIDEO) = xbox_HalBootSMCVideoMode;

    /* IdexChannelObject is a structure, not an opaque pointer. Guest file-close
     * code walks DeviceQueue.DeviceListHead at +0x28. Host-backed synchronous
     * I/O does not enqueue guest IRPs, so this must be an empty circular list.
     * Reserve separate storage: the old 16-byte slot overlapped the key exports. */
    {
        uint32_t channel=XBOX_KERNEL_DATA_BASE + KDATA_IDEX_CHANNEL;
        memset(XBOX_TO_NATIVE(channel),0,0x200);
        BRIDGE_MEM32(channel+0x28)=channel+0x28;
        BRIDGE_MEM32(channel+0x2C)=channel+0x28;
    }

    /* HalDiskCachePartitionCount (ordinal 40) - number of cache partitions.
     * Retail consoles report 3 (X, Y, Z). Titles size a partition array from
     * this, so 0 gives a zero-length array and 1 hides two drives. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_DISK_CACHE_PARTS) = 3;

    /* IoCompletionObjectType (ordinal 64) - type object */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_IO_COMPLETION_TYPE) = 0;

    /* IoDeviceObjectType (ordinal 71) - type object (stub: 0) */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_IO_DEVICE_TYPE) = 0;

    /* XboxHDKey (ordinal 323) - 16 bytes of zeros (no key) */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_HD_KEY) + g_xbox_mem_offset), 0, 16);

    /* XboxSignatureKey (ordinal 325) - 16 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_SIGNATURE_KEY) + g_xbox_mem_offset), 0, 16);

    /* An opted-in console key (kernel_console_keys.h): the console's HDD key
     * and the signature key the kernel derives from the XBE certificate, so
     * a save signed by an original console verifies. Both stay zero without
     * one, which is what every save the port made so far is signed with. */
    {
        uint8_t hd[16];
        if (xbox_ConsoleKeyLoad(hd)) {
            uint8_t sig[16];
            uint32_t cert = 0;
            if (BRIDGE_MEM32(XBOX_BASE_ADDRESS) == 0x48454258u /* "XBEH" */)
                cert = BRIDGE_MEM32(XBOX_BASE_ADDRESS + 0x118);
            if (cert >= XBOX_BASE_ADDRESS && cert < 0x00800000u) {
                xbox_ConsoleKeyDeriveSignature(
                    (const uint8_t *)((uintptr_t)(cert + 0xC0) + g_xbox_mem_offset), sig);
                memcpy(xbox_HDKey, hd, 16);
                memcpy(xbox_SignatureKey, sig, 16);
                memcpy((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_HD_KEY) + g_xbox_mem_offset), hd, 16);
                memcpy((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_SIGNATURE_KEY) + g_xbox_mem_offset), sig, 16);
                fprintf(stderr, "[KERNEL] %s\n", xbox_ConsoleKeyStatus());
            } else {
                fprintf(stderr, "[KERNEL] console key not used: no XBE certificate found\n");
            }
        }
    }

    /* XboxLANKey (ordinals 326, 355) - 16 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_LAN_KEY) + g_xbox_mem_offset), 0, 16);

    /* XboxAlternateSignatureKeys (ordinals 327, 356) - 256 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_ALT_SIGNATURE_KEYS) + g_xbox_mem_offset), 0, 256);

    /* XePublicKeyData (ordinal 357) - 284 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_XE_PUBLIC_KEY) + g_xbox_mem_offset), 0, 284);

    /* HAL disk identity strings (ordinals 41/42). The exported symbol is an
     * XBOX_ANSI_STRING whose Buffer must be an Xbox VA the title can deref --
     * HalRandGather reads the bytes for entropy. Build the struct and its text
     * inside the kernel data area so both are addressable. */
    {
        struct { uint32_t str_off, buf_off; const char *text; } d[] = {
            { KDATA_DISK_MODEL_STR,  KDATA_DISK_MODEL_BUF,  "XBOXRECOMP VIRTUAL HDD" },
            { KDATA_DISK_SERIAL_STR, KDATA_DISK_SERIAL_BUF, "XR0000000000" },
            /* XeImageFileName (ordinal 326). Declared but never filled in, so
             * its Buffer held whatever was in the page -- Half-Life 2's CRT
             * reads it while working out the running image's path, took the
             * uninitialised bytes as a char*, and dereferenced 0x68737572
             * (the ASCII "rush"). A disc-booted title's value looks like this. */
            { KDATA_XE_IMAGE_FILENAME, KDATA_XE_IMAGE_BUF,
              "\\Device\\CdRom0\\default.xbe" },
        };
        for (int k = 0; k < (int)(sizeof(d) / sizeof(d[0])); k++) {
            uint32_t str_va = XBOX_KERNEL_DATA_BASE + d[k].str_off;
            uint32_t buf_va = XBOX_KERNEL_DATA_BASE + d[k].buf_off;
            size_t len = strlen(d[k].text);
            memcpy(XBOX_TO_NATIVE(buf_va), d[k].text, len + 1);
            BRIDGE_MEM16(str_va + 0) = (uint16_t)len;        /* Length */
            BRIDGE_MEM16(str_va + 2) = (uint16_t)(len + 1);  /* MaximumLength */
            BRIDGE_MEM32(str_va + 4) = buf_va;               /* Buffer (Xbox VA) */
        }
    }

    fprintf(stderr, "  Kernel data exports: initialized at Xbox VA 0x%08X\n",
            XBOX_KERNEL_DATA_BASE);
}

/* ── Per-slot ordinal and bridge function ────────────────── */

/* Ordinal for each slot (read from Xbox memory during init) */
static ULONG g_slot_ordinals[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* Log counter - limit output to avoid flooding */
/* Calls per ordinal, for the ranking in the periodic summary. 378 counters
 * is smaller than one of the strings this file prints. */
static unsigned long long g_ordinal_calls[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* The kernel-call counter is 64-bit so it cannot wrap. It was a signed 32-bit
 * int, and on the int042 soak the title's stop-a-sound spin wrapped it past
 * 2^31: negative is <= any budget, so KERNEL_LOG_ON() (count <= budget) turned
 * full tracing back on and flooded the log with 9.5 M lines (BO-351). */
static unsigned long long g_kernel_call_count = 0;

/* How many kernel calls get logged before the log goes quiet.
 *
 * The cap keeps a title that makes thousands of calls from burying the
 * console, but a bring-up that gets past early init then has no visibility at
 * exactly the point it stops being obvious. Override with
 * RECOMP_KERNEL_LOG_BUDGET, the same way RECOMP_TRACE_BUDGET works for the
 * function tracer. 0 silences the log entirely.
 */
static long kernel_log_budget(void)
{
    static long budget = -1;

    if (budget < 0) {
        const char *env = recomp_env(RENV_KERNEL_LOG_BUDGET);
        budget = env ? strtol(env, NULL, 0) : 200;
        if (budget < 0)
            budget = 0;
    }
    return budget;
}

/* The gate as a callable, a getter and a setter for the counter, so
 * tests/kernel_call_count can drive the counter past its old wrap point
 * without making two billion calls, and see both the stored count and the
 * trace decision. Production code reaches the gate through the macros below;
 * the test is the only other caller, which is why they carry a name rather
 * than staying anonymous behind the macro. The budget is a non-negative long,
 * so casting it to the counter's type is value-preserving and keeps the
 * comparison unsigned. */
int xbox_kernel_log_on(void)
{
    return g_kernel_call_count <= (unsigned long long)kernel_log_budget();
}
int xbox_kernel_log_on_half(void)
{
    return g_kernel_call_count <= (unsigned long long)(kernel_log_budget() / 2);
}
unsigned long long xbox_kernel_call_count(void)
{
    return g_kernel_call_count;
}
void xbox_kernel_set_call_count(unsigned long long count)
{
    g_kernel_call_count = count;
}

#define KERNEL_LOG_ON()      (xbox_kernel_log_on())
/* Some sites logged at a tighter cap than the rest; keep them proportional. */
#define KERNEL_LOG_ON_HALF() (xbox_kernel_log_on_half())

/* Read Xbox stack arg as uint32_t.
 * After kernel_thunk_dispatch pops the dummy return address (g_esp += 4),
 * arg0 is at g_esp+0, arg1 at g_esp+4, etc. */
#define STACK_ARG(n) ((uint32_t)BRIDGE_MEM32(g_esp + (n) * 4))

/* Guest return address of the call currently in a bridge. */
RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* ── Per-ordinal bridge functions ─────────────────────────
 *
 * Each bridge reads args from the Xbox stack, translates pointer
 * args from Xbox VA→native, calls the kernel function, and stores
 * the result in g_eax.
 *
 * Xbox cdecl: args pushed right-to-left, caller cleans stack.
 * Xbox stdcall: args pushed right-to-left, callee cleans stack.
 * In our case the caller (translated code) does "PUSH32" for each arg
 * before calling, and the kernel function's ret-N is handled by the
 * translated code's own stack adjustment.
 */

/* ── PsCreateSystemThreadEx (ordinal 255) ────────────────
 * NTSTATUS PsCreateSystemThreadEx(
 *   PHANDLE ThreadHandle,      // arg0: Xbox VA → pointer
 *   ULONG ThreadExtraSize,     // arg1: value
 *   ULONG KernelStackSize,     // arg2: value
 *   ULONG TlsDataSize,         // arg3: value
 *   PULONG ThreadId,           // arg4: Xbox VA → pointer (can be NULL)
 *   PVOID StartContext1,       // arg5: Xbox VA → opaque
 *   PVOID StartContext2,       // arg6: Xbox VA → opaque
 *   BOOLEAN CreateSuspended,   // arg7: value
 *   BOOLEAN DebugStack,        // arg8: value
 *   PXBOX_SYSTEM_ROUTINE StartRoutine  // arg9: Xbox function pointer
 * )
 *
 * For static recompilation, we don't create a real thread.
 * Instead we call the StartRoutine synchronously via RECOMP_ICALL.
 * This is correct because on Xbox, the entry point creates a system
 * thread and returns, and the thread runs the actual game.
 */
static int g_thread_call_count = 0;

/* Thread entry shim. Sets up the new thread's own simulated stack, pushes the
 * two Xbox start-context arguments plus the dummy return address the callee's
 * `ret` consumes, and runs. */
/* Set on threads this bridge spawned; see PsTerminateSystemThread. */
static RECOMP_TLS int g_is_spawned_thread = 0;

/* This thread's simulated stack, so both exits can give it back. Thread-local
 * for the obvious reason, and needed at all because the common exit is
 * ExitThread from PsTerminateSystemThread -- bridge_thread_main's own return
 * path is the rare one. */
static RECOMP_TLS uint32_t g_thread_stack_top = 0;

struct bridge_thread_start {
    recomp_func_t fn;
    uint32_t ctx1, ctx2, stack_top, routine, obj_va, tls_size;
    int cpu_id;         /* its slot on the one guest CPU, -1 without cpu=one */
};

/* Lay out a thread's TLS the way the Xbox kernel does.
 *
 * PsCreateSystemThreadEx takes a TlsDataSize, and the kernel carves that many
 * bytes off the top of the new thread's stack: KTHREAD.TlsData (+0x28) points
 * at them and NtTib.StackBase, fs:[4], is the address just past them. XAPI's
 * entry point stores -(TlsDataSize/4) as the image's TLS index, so
 * [fs:[4] + index*4] and [[fs:[0x28]]+0x28] are the same dword -- the thread
 * startup writes it through the second, the CRT reads it through the first.
 *
 * The loader cannot know that size: it is computed at run time from the TLS
 * directory in .rdata, and a title's header copy of that directory can be
 * all zeros. The loader therefore built a 4-byte block, fs:[4] sat 4 bytes past
 * it, and the CRT read its per-thread pointer from 0x90 bytes below the block
 * -- zeros on most threads (so the CRT's exit path cleared guest address 0xC)
 * and, on one loader thread, the tail of a texture someone else had allocated
 * next to that thread's TIB, which faulted.
 *
 * `kthread` is the object fs:[0x28] names for this thread; `top` is where the
 * block ends. Returns the new fs:[4], 0 when there was nothing to do. */
static uint32_t bridge_layout_tls(uint32_t kthread, uint32_t top,
                                  uint32_t tls_size)
{
    uint32_t data;

    if (!kthread || !top || !tls_size || (tls_size & 3) || tls_size > 0x10000)
        return 0;
    data = (top - tls_size) & ~0xFu;
    memset(XBOX_TO_NATIVE(data), 0, top - data);
    BRIDGE_MEM32(kthread + 0x28) = data;              /* KTHREAD.TlsData */
    BRIDGE_MEM32(g_fs_base + 0x04) = data + tls_size; /* NtTib.StackBase */
    return data + tls_size;
}

/* Name the calling thread for the OS, because under Wine GetCurrentThreadId is
 * the Windows tid and top -H shows the Linux one; the name is what joins them.
 * 15 characters is the Linux comm limit. */
static void thread_set_os_name(const char *name)
{
#ifdef _WIN32
    typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
    static set_desc_fn set_desc;
    static int resolved;
    WCHAR w[16];
    int i;

    if (!resolved) {
        HMODULE m = GetModuleHandleA("kernelbase.dll");
        if (!m) m = GetModuleHandleA("kernel32.dll");
        if (m) set_desc = (set_desc_fn)(void *)GetProcAddress(m, "SetThreadDescription");
        resolved = 1;
    }
    if (!set_desc)
        return;
    for (i = 0; name[i] && i < 15; i++)
        w[i] = (WCHAR)name[i];
    w[i] = 0;
    set_desc(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

void xbox_log_thread_role(const char *role, uint32_t routine)
{
#if defined(__ANDROID__)
    /* The executor on the fastest core (see xbox_GuestCpuMask), unless the
     * guest threads are unpinned too (RECOMP_GUEST_CPUS=all) or
     * RECOMP_ANDROID_EXEC_CPU=off; =<n> names the core. */
    if (role && !strcmp(role, "nv2a-ack")) {
        const char *e = getenv("RECOMP_ANDROID_EXEC_CPU"), *g = recomp_env(RENV_GUEST_CPUS);
        int cpu = e && *e >= '0' && *e <= '9' ? atoi(e) : recomp_android_fast_cpu();
        if (!(e && !strcmp(e, "off")) && !(g && !strcmp(g, "all")) && cpu >= 0
                && SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu))
            fprintf(stderr, "  [KERNEL] executor thread on cpu %d (the fastest core)\n", cpu);
    }
#endif
    static DWORD main_tid;   /* the thread that logged process-main */
    char os[16];

    /* Workers are told apart by the low 16 bits of their routine. */
    if (routine && !strcmp(role, "guest-worker"))
        snprintf(os, sizeof os, "guest-w-%04X", (unsigned)(routine & 0xFFFF));
    else
        snprintf(os, sizeof os, "%.15s", role);
    if (!strcmp(role, "process-main"))
        main_tid = GetCurrentThreadId();
    /* Not the initial thread: on Linux (Wine included) its name is the
     * process comm, so renaming it to guest-main breaks pgrep and ps. */
    if (GetCurrentThreadId() != main_tid)
        thread_set_os_name(os);
    /* Known to the hang report, by this name, and the timeline's row. */
    xbox_crash_thread_register(os);
    xbox_TlThreadName(os);
#if defined(__ANDROID__)
    {
        /* The hot threads get an ADPF performance hint session (android_perf.c). */
        extern void xbox_AndroidPerfThread(const char *role);
        xbox_AndroidPerfThread(role);
    }
#endif
    if (routine)
        fprintf(stderr, "[THREAD] tid=%lu role=%s routine=0x%08X\n",
                (unsigned long)GetCurrentThreadId(), role, routine);
    else
        fprintf(stderr, "[THREAD] tid=%lu role=%s\n",
                (unsigned long)GetCurrentThreadId(), role);
    fflush(stderr);
}

/* Milliseconds since the first call (GetTickCount, monotonic). */
unsigned long xbox_log_ms(void)
{
    static DWORD t0;
    DWORD now = GetTickCount();

    if (!t0)
        t0 = now ? now : 1;
    return (unsigned long)(now - t0);
}

static void bridge_write_handle(uint32_t handle_va, HANDLE h);
/* Named events, semaphores and mutants (below, after the handle table). */
enum { NAMED_EVENT = 1, NAMED_SEMAPHORE, NAMED_MUTANT };
static uint32_t named_open_existing(uint32_t oa_va, int kind, uint32_t handle_va,
                                    int create);
static void named_created(uint32_t oa_va, int kind, HANDLE h);
static void named_closed(HANDLE h);

/* ── Guest thread objects ─────────────────────────────────
 *
 * A thread handle has to lead to something in guest memory. XAPI's
 * GetExitCodeThread is
 *
 *     ObReferenceObjectByHandle(h, &PsThreadObjectType, &thread);
 *     code = thread->Header.SignalState ? thread->ExitStatus : STILL_ACTIVE;
 *     ObfDereferenceObject(thread);
 *
 * reading SignalState at +4 and ExitStatus at +0x120. ObReferenceObjectByHandle
 * used to hand back NULL, so the title read guest page 0, saw STILL_ACTIVE
 * forever, and spun on it after a loader thread exited.
 *
 * Every spawned thread now gets a zeroed 0x200-byte object (Type 6 =
 * ThreadObject), carved from contiguous pages because that allocator is
 * locked and kernel objects live up there on hardware anyway. The object is
 * reference counted host-side: one reference for the running thread, one per
 * handle token, one per ObReferenceObjectByHandle. When the thread ends, by
 * PsTerminateSystemThread or by returning, ExitStatus is written and then
 * SignalState is set to 1. KeWaitForSingleObject on the object waits on the
 * host thread through the KE shadow table. A slot goes back to the pool once
 * its last reference is dropped.
 */
#define THOBJ_SIZE        0x200u
#define THOBJ_SIGNAL      0x004u
#define THOBJ_EXIT_STATUS 0x120u
#define THOBJ_UNIQUE_ID   0x12Cu              /* ETHREAD.UniqueThread: XAPI's GetCurrentThreadId */
#define THOBJ_MAX         256
#define THOBJ_PER_PAGE    (0x1000u / THOBJ_SIZE)

static uint32_t s_thobj_va[THOBJ_MAX];     /* 0 = slot never carved */
static LONG     s_thobj_refs[THOBJ_MAX];   /* 0 = free */
static uint32_t s_thobj_count;             /* slots carved so far */
static uint32_t s_token_thobj[16384];      /* token index -> object VA */
static volatile LONG s_thobj_lock;
static RECOMP_TLS uint32_t g_thread_obj_va;

static void ke_shadow_insert(uint32_t guest_va, HANDLE host);
static void ke_shadow_remove(uint32_t guest_va);

static void thobj_lock(void)
{
    while (InterlockedCompareExchange(&s_thobj_lock, 1, 0) != 0)
        SwitchToThread();
}

static void thobj_unlock(void) { InterlockedExchange(&s_thobj_lock, 0); }

/* Slot of a thread object VA, or -1. Lock held. */
static int thobj_slot(uint32_t va)
{
    uint32_t i;

    if (!va)
        return -1;
    for (i = 0; i < s_thobj_count; i++)
        if (s_thobj_va[i] == va)
            return (int)i;
    return -1;
}

/* A fresh object holding one reference (the thread's). */
static uint32_t thobj_alloc(void)
{
    uint32_t i, va = 0;

    thobj_lock();
    for (i = 0; i < s_thobj_count; i++)
        if (s_thobj_refs[i] == 0)
            break;
    if (i == s_thobj_count && s_thobj_count < THOBJ_MAX) {
        uint32_t page = xbox_ContiguousAllocEx(0x1000, 0x1000, 0, 0xFFFFFFFFu);
        uint32_t k;

        if (page) {
            for (k = 0; k < THOBJ_PER_PAGE && s_thobj_count < THOBJ_MAX; k++)
                s_thobj_va[s_thobj_count++] = page + k * THOBJ_SIZE;
        }
    }
    if (i < s_thobj_count) {
        va = s_thobj_va[i];
        s_thobj_refs[i] = 1;
    }
    thobj_unlock();

    if (!va) {
        fprintf(stderr, "  [KERNEL] no guest thread object (pool of %d full)\n",
                THOBJ_MAX);
        fflush(stderr);
        return 0;
    }
    memset(XBOX_TO_NATIVE(va), 0, THOBJ_SIZE);
    xbox_WakeNewThreadObject(va);                 /* priority 0 again */
    BRIDGE_MEM8(va + 0) = 6;                      /* Type: ThreadObject */
    BRIDGE_MEM8(va + 2) = (uint8_t)(THOBJ_SIZE / 4);
    BRIDGE_MEM32(va + 8)  = va + 8;               /* WaitListHead, empty */
    BRIDGE_MEM32(va + 12) = va + 8;
    BRIDGE_MEM32(va + THOBJ_EXIT_STATUS) = 0x103; /* STILL_ACTIVE */
    /* A title's own locks compare this with the holder's. Never 0, the "no
     * owner" of those locks, and never reused, as on the console. */
    {
        static volatile LONG next_id;
        BRIDGE_MEM32(va + THOBJ_UNIQUE_ID) = (uint32_t)InterlockedIncrement(&next_id) * 4u;
    }
    return va;
}

static void thobj_ref(uint32_t va)
{
    int s;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0)
        s_thobj_refs[s]++;
    thobj_unlock();
}

static void thobj_unref(uint32_t va)
{
    int s, freed = 0;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0 && --s_thobj_refs[s] == 0)
        freed = 1;
    thobj_unlock();
    if (freed)
        ke_shadow_remove(va);   /* closes the shadow's host thread handle */
}

/* The thread has ended: publish ExitStatus, then SignalState, then drop the
 * thread's own reference. */
static void gapc_forget(uint32_t key);

static void thobj_exit(uint32_t va, uint32_t status)
{
    if (!va)
        return;
    gapc_forget(va);
    BRIDGE_MEM32(va + THOBJ_EXIT_STATUS) = status;
    InterlockedExchange((volatile LONG *)XBOX_TO_NATIVE(va + THOBJ_SIGNAL), 1);
    thobj_unref(va);
}

/* Handle tokens that lead to a thread object. */
static void thobj_attach_token(uint32_t token, uint32_t va)
{
    uint32_t i = token & 0x00FFFFFFu;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384 || !va)
        return;
    thobj_ref(va);
    thobj_lock();
    i = InterlockedExchange((volatile LONG *)&s_token_thobj[i], (LONG)va);
    thobj_unlock();
    if (i)
        thobj_unref(i);   /* a stale mapping the slot never cleared */
}

static uint32_t thobj_from_token(uint32_t token)
{
    uint32_t i = token & 0x00FFFFFFu;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384)
        return 0;
    return s_token_thobj[i];
}

static void thobj_detach_token(uint32_t token)
{
    uint32_t i = token & 0x00FFFFFFu, va;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384)
        return;
    va = (uint32_t)InterlockedExchange((volatile LONG *)&s_token_thobj[i], 0);
    if (va)
        thobj_unref(va);
}

/* The calling thread's object; the main thread gets one on first use and
 * keeps it (it never ends while the title runs). */
/* The host thread behind an object thobj_current made (the main thread, a
 * host thread that calls in), for KeSetBasePriorityThread from another
 * thread. Workers' objects have theirs in the KE shadow from spawn; these
 * are kept apart from it so a wait on the main thread's object behaves as
 * it did. Append-only: a handful of threads ever get here. */
#define THOBJ_HOST_MAX 32
static struct { volatile LONG va; HANDLE host; } s_thobj_host[THOBJ_HOST_MAX];
static volatile LONG s_thobj_host_n;

static uint32_t thobj_current(void)
{
    if (!g_thread_obj_va) {
        HANDLE self = NULL;

        g_thread_obj_va = thobj_alloc();
        /* A shim that duplicates a thread it did not create to the
         * current-thread pseudo-handle (the POSIX one did, before
         * self_thread_object) would name whoever used it, so that one is
         * not kept. */
        if (g_thread_obj_va
                && DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                                   GetCurrentProcess(), &self, 0, FALSE,
                                   DUPLICATE_SAME_ACCESS)
                && self && self != (HANDLE)(LONG_PTR)-2) {
            LONG i = InterlockedIncrement(&s_thobj_host_n) - 1;
            if (i < THOBJ_HOST_MAX) {
                s_thobj_host[i].host = self;
                InterlockedExchange(&s_thobj_host[i].va, (LONG)g_thread_obj_va);
            } else {
                CloseHandle(self);
            }
        }
    }
    return g_thread_obj_va;
}

static HANDLE thobj_host_of(uint32_t va)
{
    LONG n = InterlockedCompareExchange(&s_thobj_host_n, 0, 0), i;

    if (n > THOBJ_HOST_MAX)
        n = THOBJ_HOST_MAX;
    for (i = 0; i < n; i++)
        if ((uint32_t)InterlockedCompareExchange(&s_thobj_host[i].va, 0, 0) == va)
            return s_thobj_host[i].host;
    return NULL;
}

uint32_t xbox_ThreadObjectForTib(void)
{
    return thobj_current();
}

static void bridge_run_thread_inline(recomp_func_t fn, uint32_t ctx1,
                                     uint32_t ctx2)
{
    /* g_seh_ebp is put back too: generated code may skip republishing it
     * after a call, on the rule that a call leaves it as it found it
     * (translator.py, _narrow_ebp_publishes). */
    uint32_t seh = g_seh_ebp;

    g_esp -= 4; BRIDGE_MEM32(g_esp) = ctx2;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = ctx1;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    g_seh_ebp = g_esp;
    fn();
    g_esp += 12;
    g_seh_ebp = seh;
}

/* A spawned thread's TIB and TLS block (xbox_AllocThreadTib), given back when
 * it ends. Kept: a title that starts a thread per load or sound left one live
 * block behind each time, and each may hold the whole of a big freed block
 * (heap_split off). */
static RECOMP_TLS uint32_t g_thread_tib;

/* The last guest work of a spawned thread, on both its ways out. */
static void worker_end(uint32_t status)
{
    uint32_t tib = g_thread_tib, obj = g_thread_obj_va;

    if (tib && recomp_env_int(RENV_TIB_FREE, 1)) {
        /* A handle may keep the object alive: its TlsData does not go on
         * pointing into the block. */
        if (obj) {
            uint32_t off = BRIDGE_MEM32(obj + 0x28) - tib;
            if (off < xbox_HeapBlockSize(tib))
                BRIDGE_MEM32(obj + 0x28) = 0;
        }
    } else {
        tib = 0;
    }
    thobj_exit(obj, status);
    g_thread_obj_va = 0;
    g_thread_tib = 0;
    if (tib) {
        g_fs_base = 0;      /* not the main thread's: irql_publish writes there */
        xbox_HeapFree(tib);
    }
}

static DWORD WINAPI bridge_thread_main(LPVOID param)
{
    struct bridge_thread_start *s = (struct bridge_thread_start *)param;
    recomp_func_t fn = s->fn;
    uint32_t ctx1 = s->ctx1, ctx2 = s->ctx2;
    int cpu_id = s->cpu_id;

    xbox_log_thread_role("guest-worker", s->routine);
    xbox_GuestThreadPin("guest-worker");

    /* Own register set (RECOMP_TLS), own simulated stack -- and own TIB.
     *
     * The TIB carries the SEH chain head and, through fs:[4], the CRT's
     * per-thread data. Sharing one made "which thread am I" a single answer
     * for every thread, which is how two of them ended up inside _lock() each
     * holding the lock the other wanted. */
    g_is_spawned_thread = 1;
    g_esp = s->stack_top;
    g_thread_stack_top = s->stack_top;
    g_thread_obj_va = s->obj_va;
    xbox_WakeGuestThread(s->obj_va);
    {
        uint32_t tib = xbox_AllocThreadTib();
        g_thread_tib = tib;
        if (tib)
            g_fs_base = tib;
        else
            fprintf(stderr, "  [KERNEL] worker thread has no TIB of its own;"
                            " it shares the main thread's\n");
        /* The thread object stands in for the KTHREAD, so fs:[0x28] names it
         * and its TlsData is this thread's own, at the top of its stack. */
        if (tib && s->obj_va) {
            BRIDGE_MEM32(tib + 0x28) = s->obj_va;
            if (s->tls_size) {
                uint32_t top = (s->stack_top + 16) & ~0xFu;
                if (bridge_layout_tls(s->obj_va, top, s->tls_size))
                    g_esp = ((top - s->tls_size) & ~0xFu) - 16;
            }
        }
    }
    free(s);

    /* cpu=one: the slot its creator made, and its turn on the CPU before
     * its first instruction (a thread created suspended waits here for its
     * resume). Nothing without it. */
    xbox_CpuThreadAdopt(cpu_id);
    xbox_CpuJoin();
    bridge_run_thread_inline(fn, ctx1, ctx2);
    xbox_CpuPart();

    fprintf(stderr, "  [KERNEL] worker thread returned (eax=0x%08X)\n", g_eax);
    fflush(stderr);
    /* The routine returned instead of calling PsTerminateSystemThread; the
     * stack is still ours to give back. */
    xbox_FreeThreadStack(g_thread_stack_top);
    g_thread_stack_top = 0;
    /* The kernel's thread startup ends a returning routine with
     * PsTerminateSystemThread(STATUS_SUCCESS). */
    worker_end(0);
    return 0;
}

static HANDLE bridge_spawn_thread(recomp_func_t fn, uint32_t ctx1,
                                  uint32_t ctx2, uint32_t stack_top,
                                  uint32_t routine, uint32_t obj_va,
                                  uint32_t tls_size, int suspended)
{
    struct bridge_thread_start *s = malloc(sizeof(*s));
    HANDLE th;

    if (!s) return NULL;
    s->fn = fn; s->ctx1 = ctx1; s->ctx2 = ctx2; s->stack_top = stack_top;
    s->routine = routine;
    s->obj_va = obj_va;
    s->tls_size = tls_size;

    /* On the one guest CPU (cpu=one) the suspend count is the scheduler's,
     * and the host thread starts at once and waits for its turn. */
    s->cpu_id = xbox_CpuThreadCreate(suspended);
    th = CreateThread(NULL, 0, bridge_thread_main, s,
                      suspended && s->cpu_id < 0 ? CREATE_SUSPENDED : 0, NULL);
    if (th) {
        xbox_CpuThreadBind(s->cpu_id, th);
        xbox_CpuThreadObject(s->cpu_id, obj_va);
    } else {
        xbox_CpuThreadDrop(s->cpu_id);
    }
    if (!th) free(s);
    /* Record the game thread so a host-tick-driven title's watchdog can sample
     * it via xbox_thread_debug_handle. Harmless for default-model titles: they
     * spawn workers too, but never read it back. See kernel_thread.c. */
    else xbox_set_game_thread(th);
    return th;
}

/* A worker with its guest thread object: the object is made first and holds
 * an extra reference until the handle token owns one, so a worker that ends
 * at once cannot free it underneath us. The KE shadow gets its own duplicate
 * of the host thread handle, which is what KeWaitForSingleObject waits on. */
static HANDLE bridge_spawn_guest_thread(recomp_func_t fn, uint32_t ctx1,
                                        uint32_t ctx2, uint32_t stack_top,
                                        uint32_t routine, uint32_t handle_va,
                                        uint32_t tls_size, int suspended,
                                        uint32_t thread_id_va)
{
    uint32_t obj = thobj_alloc();
    HANDLE th, shadow = NULL;

    thobj_ref(obj);
    /* PsCreateSystemThread(Ex)'s ThreadId: the new thread's UniqueThread, the
     * value its own GetCurrentThreadId ([fs:[0x28]+0x12C]) reads, written
     * before it can run, as the console's kernel does. XAPI's CreateThread
     * hands it back as lpThreadId; Test Drive: Eve of Destruction keys its
     * task table on it, and its timer task, never finding itself, never saw
     * the stop flag its creator waited on. */
    if (thread_id_va && obj)
        BRIDGE_MEM32(thread_id_va) = BRIDGE_MEM32(obj + THOBJ_UNIQUE_ID);
    th = bridge_spawn_thread(fn, ctx1, ctx2, stack_top, routine, obj, tls_size,
                             suspended);
    if (!th) {
        thobj_unref(obj);   /* the thread's own: it never ran */
    } else {
        if (obj && DuplicateHandle(GetCurrentProcess(), th, GetCurrentProcess(),
                                   &shadow, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            ke_shadow_insert(obj, shadow);
            xbox_CpuThreadBindHandle(th, shadow);
        }
        if (handle_va) {
            bridge_write_handle(handle_va, th);
            thobj_attach_token(BRIDGE_MEM32(handle_va), obj);
        }
    }
    thobj_unref(obj);
    return th;
}

/* Two ways a title expects its first PsCreateSystemThreadEx to behave.
 *
 * INLINE (default): the first call IS the game starting -- run the routine
 * inline, inheriting register state, and it drives its own main loop forever.
 * This is what Halo and Crimson Skies need and the historical behavior.
 *
 * SPAWN: the title's entry spawns an init thread and RETURNS, expecting the host
 * to drive the per-frame tick afterwards (Burnout 3 is tick-driven). Here the
 * first call must spawn a real thread and return, so control comes back to the
 * host. Opt in with xbox_SetThreadMode before the game starts. See
 * docs/technical/burnout3-reunification.md. */
/* XBOX_THREAD_MODE_* and xbox_SetThreadMode are declared in xbox_memory_layout.h. */
static int g_thread_mode = XBOX_THREAD_MODE_INLINE;
void xbox_SetThreadMode(int mode) { g_thread_mode = mode; }

static void bridge_PsCreateSystemThreadEx(void)
{
    uint32_t xbox_handle_ptr = STACK_ARG(0);
    uint32_t tls_size        = STACK_ARG(3);
    uint32_t thread_id_ptr   = STACK_ARG(4);   /* PULONG ThreadId, may be NULL */
    uint32_t start_context1  = STACK_ARG(5);
    uint32_t start_context2  = STACK_ARG(6);
    /* CreateSuspended, a BOOLEAN: only the low byte means anything (XAPI's
     * CreateThread pushes its flags masked with 0xFFFFFF01). A thread created
     * suspended must not run before NtResumeThread: MechAssault 2's Bink
     * creates its worker suspended, then creates the events in the worker's
     * context and resumes it. Started at once, the worker waited on a handle
     * not yet written and crashed (now and then, under load). */
    int      create_suspended = (STACK_ARG(7) & 0xFFu) != 0;
    uint32_t start_routine   = STACK_ARG(9);
    /* In SPAWN mode there is no privileged "first call": every thread is real,
     * so the entry can return. In INLINE mode the first call runs the game. */
    int is_first_call = (g_thread_mode == XBOX_THREAD_MODE_INLINE)
                        && (g_thread_call_count == 0);
    g_thread_call_count++;

    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx #%d: routine=0x%08X ctx1=0x%08X ctx2=0x%08X%s\n",
            g_thread_call_count, start_routine, start_context1, start_context2,
            create_suspended ? " (suspended)" : "");
    fflush(stderr);

    /* Write a fake handle to the output pointer */
    if (xbox_handle_ptr) {
        BRIDGE_MEM32(xbox_handle_ptr) = 0xBEEF0001;  /* fake handle */
    }

    /* Call the start routine synchronously through the recomp dispatch.
     * Xbox thread start routines receive two parameters:
     *   void ThreadRoutine(PVOID StartContext1, PVOID StartContext2)
     * We push both onto the simulated stack (right-to-left).
     *
     * First call: the game's main thread entry point. Must run synchronously
     * and inherit the current register state (this IS the game starting).
     *
     * Subsequent calls: worker threads. Must save/restore ALL global registers
     * because on real Xbox each thread has its own register set. Without this,
     * the worker clobbers the caller's g_esi, g_ebx, etc. */
    if (start_routine) {
        recomp_func_t fn = recomp_lookup(start_routine);
        if (!fn) fn = recomp_lookup_manual(start_routine);
        if (fn) {
            if (is_first_call) {
                /* Main game thread: run directly, inheriting register state */
                xbox_log_thread_role("guest-main", start_routine);
                xbox_GuestThreadPin("guest-main");
                xbox_WakeGuestThread(thobj_current());
                xbox_CpuJoin();                     /* cpu=one */
                xbox_CpuThreadObjectSelf(thobj_current());
                /* The main TIB's fs:[0x28] object is not the thread object:
                 * it gets the id too. */
                BRIDGE_MEM32(BRIDGE_MEM32(g_fs_base + 0x28) + THOBJ_UNIQUE_ID) =
                    BRIDGE_MEM32(thobj_current() + THOBJ_UNIQUE_ID);
                if (thread_id_ptr)
                    BRIDGE_MEM32(thread_id_ptr) =
                        BRIDGE_MEM32(thobj_current() + THOBJ_UNIQUE_ID);
                /* Its TLS too: the stack is already in use, so the block
                 * comes from the heap, and the main TIB's fs:[0x28] object
                 * gets the TlsData pointer (see bridge_layout_tls). */
                if (tls_size) {
                    uint32_t blk = xbox_HeapAlloc((tls_size + 0xFu) & ~0xFu, 16);
                    uint32_t fs4 = blk ? bridge_layout_tls(
                        BRIDGE_MEM32(g_fs_base + 0x28),
                        blk + ((tls_size + 0xFu) & ~0xFu), tls_size) : 0;
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: %u-byte"
                            " TLS at 0x%08X, fs:[4] = 0x%08X\n", tls_size,
                            fs4 ? fs4 - tls_size : 0, fs4);
                    fflush(stderr);
                }
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context2;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context1;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                fn();
                g_esp += 12;
                fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: main thread returned (g_eax=0x%08X)\n", g_eax);
                fflush(stderr);
            } else {
                /* Worker thread: a real one.
                 *
                 * This used to run the routine synchronously and restore the
                 * caller's registers afterwards, which is fine only for a
                 * worker that finishes. Halo's cache/file worker does not -- it
                 * blocks on an event waiting for requests, so CreateThread
                 * never returned and startup deadlocked before the main loop.
                 *
                 * Now that the register set is thread-local (RECOMP_TLS), a
                 * spawned thread gets its own, and the caller's is untouched by
                 * construction rather than by save/restore. */
                /* RECOMP_WORKERS=inline runs a title's worker routines on
                 * the calling thread instead of spawning one.
                 *
                 * Not a mode to ship a title in -- a worker that blocks
                 * waiting for requests never returns, and the caller never
                 * gets control back. It is a bisecting tool: when something
                 * only goes wrong with two guest threads running, this says so
                 * in one run, and the answer separates a concurrency bug from
                 * everything else it might have been. */
                const char *inline_workers = recomp_env(RENV_WORKERS);
                uint32_t stack_top;

                if (inline_workers && !strcmp(inline_workers, "inline")) {
                    fprintf(stderr, "  [KERNEL] workers=inline: running "
                            "worker 0x%08X on this thread\n", start_routine);
                    fflush(stderr);
                    bridge_run_thread_inline(fn, start_context1, start_context2);
                    return;
                }

                stack_top = xbox_AllocThreadStack(STACK_ARG(2));  /* KernelStackSize */

                if (!stack_top) {
                    /* No guest memory for its stack: the create fails and
                     * nothing runs (STATUS_INSUFFICIENT_RESOURCES when
                     * MmCreateKernelStack fails: Cxbx-Reloaded's
                     * PsCreateSystemThreadEx, GPL, read only; the console's
                     * own kernel [guess: the same]). It used
                     * to run the worker inline here, on its creator, which
                     * deadlocks a creator that then waits on it
                     * (xbox_AllocThreadStack). */
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: no guest "
                            "memory for worker 0x%08X's stack: "
                            "STATUS_INSUFFICIENT_RESOURCES\n", start_routine);
                    fflush(stderr);
                    if (xbox_handle_ptr)
                        BRIDGE_MEM32(xbox_handle_ptr) = 0;
                    g_eax = 0xC000009Au;        /* STATUS_INSUFFICIENT_RESOURCES */
                    return;
                } else {
                    bridge_spawn_guest_thread(fn, start_context1, start_context2,
                                              stack_top, start_routine,
                                              xbox_handle_ptr, tls_size,
                                              create_suspended, thread_id_ptr);
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: spawned "
                            "worker 0x%08X (ctx=0x%08X, stack top 0x%08X)\n",
                            start_routine, start_context1, stack_top);
                    fflush(stderr);
                }
            }
        } else {
            XR_ERROR( "  [KERNEL] PsCreateSystemThreadEx: start routine 0x%08X not found in dispatch!\n",
                    start_routine);
        }
    }

    g_eax = 0; /* STATUS_SUCCESS */
}

/* ── NtClose (ordinal 187) ───────────────────────────────
 * NTSTATUS NtClose(HANDLE Handle)
 * Handle is a value (not a pointer), so safe for generic call.
 */

/* Asynchronous-handle bookkeeping, defined with the file bridges below. */
static void bridge_note_async_handle(uint32_t token);
static void bridge_forget_async_handle(uint32_t token);
static int  bridge_handle_is_async(uint32_t token);

/* Handle-table helpers; defined further below. Xbox memory slots are 32-bit
 * but native HANDLEs are 64-bit pointers, so handles are kept in a table and
 * referenced by tagged 32-bit tokens. */
static void   bridge_write_handle(uint32_t handle_va, HANDLE h);
static HANDLE bridge_take_handle(uint32_t token);
/* Guest file objects; defined after the handle table. */
static int    fobj_token_closed(uint32_t token, HANDLE h);
static HANDLE bridge_peek_handle(uint32_t token);
static void   bridge_close_token(uint32_t raw_handle);

static void bridge_NtClose(void)
{
    uint32_t raw_handle = STACK_ARG(0);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtClose: handle=0x%08X\n", raw_handle);
        fflush(stderr);
    }

    bridge_close_token(raw_handle);
    g_eax = 0; /* STATUS_SUCCESS */
}

static void bridge_close_token(uint32_t raw_handle)
{
    bridge_forget_async_handle(raw_handle);
    thobj_detach_token(raw_handle);

    /* Close real handles but skip fake/synthetic ones */
    if (raw_handle && raw_handle != 0xDEAD0001u && raw_handle != 0xBEEF0010u
            && !(raw_handle >= 0xDEAD0100u && raw_handle < 0xDEAD0110u)) {   /* symbolic links */
        /* A file object still referenced (or still open through a
         * duplicate) keeps its host handle; it is closed at the object's
         * end (Guest file objects). Its mapping goes before the token is
         * freed, so a token handed out again never meets the old object. */
        int keep = fobj_token_closed(raw_handle, bridge_peek_handle(raw_handle));
        HANDLE h = bridge_take_handle(raw_handle);
        if (keep)
            h = NULL;
        if (h && h != INVALID_HANDLE_VALUE) {
            named_closed(h);   /* a named object's last handle drops its name */
            xbox_NtClose(h);   /* finishes a pending file overwrite first */
        }
    }
}

/* ── MmAllocateContiguousMemory (ordinal 165) ─────────────
 * PVOID MmAllocateContiguousMemory(ULONG NumberOfBytes)
 */
/* A new contiguous block gets the protection asked for (upstream d991982).
 * A title may make its own blocks read-only (MmSetAddressProtect), free them,
 * and get the same pages back: the allocator makes them writable before it
 * zeroes them (xbox_ContiguousAllocEx), and this applies what the caller
 * asked for -- the cache bits are dropped by the protection mapping. */
static void contig_protect(uint32_t xbox_va, uint32_t size, uint32_t prot)
{
    if (xbox_va && size)
        xbox_MmSetAddressProtect(XBOX_TO_NATIVE(xbox_va), size, prot);
}

static void bridge_MmAllocateContiguousMemory(void)
{
    uint32_t size = STACK_ARG(0);

    /* From the contiguous window, not the general heap: the caller is
     * entitled to assume (VA & 0x0FFFFFFF) | 0x80000000 == VA, because that
     * is how a driver converts between the address it holds and the one it
     * hands the hardware. See xbox_ContiguousAlloc. */
    uint32_t xbox_va = xbox_ContiguousAlloc(size, 4096);

    if (KERNEL_LOG_ON_HALF()) {
        fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemory: size=%u → Xbox VA 0x%08X\n",
                size, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── MmAllocateSystemMemory (ordinal 167) ─────────────────
 * PVOID MmAllocateSystemMemory(ULONG NumberOfBytes, ULONG Protect)
 *
 * The kernel's own page allocator: whole pages, not the title's heap, and not
 * required to be physically contiguous. Titles use it for large buffers they
 * intend to keep -- Half-Life 2 takes one while loading a level, right after
 * it opens the .bsp.
 *
 * Unbridged this returned 0, and a NULL from an allocator is not a failure the
 * caller checks for here; it carried the pointer into graphics setup and hung
 * touching the NV2A aperture with it. Page-aligned out of the ordinary heap is
 * the right answer: the distinction the console draws between system memory
 * and the title heap is about which pool the pages come from, and there is one
 * pool here.
 *
 * Zeroed, because the console hands out zeroed pages and callers assume it.
 */
static void bridge_MmAllocateSystemMemory(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t prot = STACK_ARG(1);
    uint32_t xbox_va;

    (void)prot;
    if (!size) {
        g_eax = 0;
        return;
    }
    xbox_va = xbox_HeapAlloc(size, 4096);
    if (xbox_va)
        memset((void *)((uintptr_t)xbox_va + g_xbox_mem_offset), 0, size);
    else
        fprintf(stderr, "  [KERNEL] MmAllocateSystemMemory: %u bytes REFUSED\n",
                size);
    g_eax = xbox_va;
}

/* ── MmAllocateContiguousMemoryEx (ordinal 166) ───────────
 * PVOID MmAllocateContiguousMemoryEx(SIZE_T size, ULONG_PTR low, ULONG_PTR high,
 *                                     ULONG alignment, ULONG protect)
 */
/* Contiguous memory is addressed through the physical-memory mirror: physical
 * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
 * physical addresses check the returned pointer against that, so the address
 * has to be honoured rather than satisfied from the general heap. */
#define XBOX_PHYSICAL_MIRROR_BASE 0x80000000u

static void bridge_MmAllocateContiguousMemoryEx(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t low = STACK_ARG(1);
    uint32_t high = STACK_ARG(2);
    uint32_t align = STACK_ARG(3);
    uint32_t prot = STACK_ARG(4);
    uint32_t xbox_va;

    /*
     * A caller that constrains the range to exactly one allocation's worth is
     * demanding a specific physical address, not expressing a preference.
     * Halo does this for its two big pools and asserts on the result
     * (physical_memory_map.c:46) - XPhysicalAlloc passes lowest = the address
     * it wants and highest = lowest + size - 1, then requires
     * 0x80000000 | lowest back. Satisfying that from the heap fails the assert
     * and leaves its whole memory map wrong.
     *
     * Pages that are taken or past the window are not claimed: the general
     * path below then tries what else the range allows, or refuses.
     */
    if (low && high >= low && (uint64_t)(high - low) + 1 <= (uint64_t)size + 0x1000
            && xbox_ContiguousClaim(XBOX_PHYSICAL_MIRROR_BASE + low, size)) {
        xbox_va = XBOX_PHYSICAL_MIRROR_BASE + low;
        contig_protect(xbox_va, size, 0x04);   /* writable for the zeroing */

        /* The console hands out zeroed pages here, and titles rely on it:
         * pool headers and free-list roots are assumed clear, so whatever the
         * backing view happened to contain shows up later as structures that
         * are "allocated" but full of garbage. */
        memset((void *)((uintptr_t)xbox_va + g_xbox_mem_offset), 0, size);
        contig_protect(xbox_va, size, prot);

        if (KERNEL_LOG_ON_HALF()) {
            fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemoryEx: size=%u "
                    "pinned phys 0x%08X -> Xbox VA 0x%08X (zeroed)\n",
                    size, low, xbox_va);
            fflush(stderr);
        }
        g_eax = xbox_va;
        return;
    }

    if (align < 4096) align = 4096;
    /* Lowest/highest are physical and inclusive; the window maps physical P
     * at XBOX_CONTIG_BASE + P, so the arena can honour them directly. */
    if (high < low) {
        g_eax = 0;
        return;
    }
    xbox_va = xbox_ContiguousAllocEx(size, align, low, high);
    contig_protect(xbox_va, size, prot);

    /* A refusal is the title's problem only if it says who asked: the guest
     * return address and the stack above it (the XDK wrapper's callers). */
    if (!xbox_va) {
        static int n;
        if (n++ < 8) {
            int k;
            fprintf(stderr, "  [CONTIG] refused: caller 0x%08X size=%u low=0x%08X "
                    "high=0x%08X align=%u prot=0x%X stack:", g_xbox_kernel_caller,
                    size, low, high, align, prot);
            for (k = 5; k < 40; k++)
                fprintf(stderr, " %08X", STACK_ARG(k));
            fprintf(stderr, "\n");
        }
    }
    if (KERNEL_LOG_ON_HALF()) {
        fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemoryEx: size=%u align=%u → Xbox VA 0x%08X\n",
                size, align, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── MmFreeContiguousMemory (ordinal 171) ─────────────────
 * VOID MmFreeContiguousMemory(PVOID BaseAddress)
 */
static void bridge_MmFreeContiguousMemory(void)
{
    uint32_t addr = STACK_ARG(0);

    /* Back to the arena it came from. This used to call xbox_HeapFree, which
     * never matches a window address, so nothing contiguous was ever
     * reclaimed. The heap is still tried for an address the arena does not
     * own, which is harmless: it ignores what it never handed out. */
    if (!xbox_ContiguousFree(addr))
        xbox_HeapFree(addr);
    g_eax = 0;
}

/* A title that raised its map (xbox_SetMapSize) without asking for the
 * reservation table (xbox_SetReservationTable), at a request the table would
 * have answered differently: said once per kind of request, so its port can
 * see whether the table would gain it anything. Changes nothing. */
enum { RSV_MISS_QUERY, RSV_MISS_FIXED, RSV_MISS_BIG, RSV_MISS_COMMIT, RSV_MISS_FREE };

static void reserve_table_missed(int kind, uint32_t va, uint32_t size)
{
    static const char *const what[] = {
        "a query above RAM", "a reserve at an address above RAM",
        "a reserve the heap could not hold", "a commit above RAM outside the heap",
        "a free above RAM outside the heap" };
    static volatile LONG said[5];

    if (InterlockedCompareExchange(&said[kind], 0, 0) || g_xbox_map_size <= g_xbox_total_ram || xbox_ReservationTableOn())
        return;
    if (kind != RSV_MISS_BIG && (va < g_xbox_total_ram || va >= 0x7FFE0000u))
        return;
    /* The heap's part: the same either way. Not by looking for the block: that
     * takes the heap's lock, which these calls did not take before, and a
     * thread stopped inside it would hang this one. */
    if ((kind == RSV_MISS_COMMIT || kind == RSV_MISS_FREE) && va < xbox_HeapEnd())
        return;
    if (InterlockedExchange(&said[kind], 1))
        return;
    fprintf(stderr, "  [KERNEL] reservation table off (xbox_SetReservationTable):"
            " %s, 0x%08X size %u, called from 0x%08X, would be answered"
            " differently with it\n", what[kind], va, size, g_xbox_kernel_caller);
    fflush(stderr);
}

/* ── NtAllocateVirtualMemory (ordinal 184) ────────────────
 * NTSTATUS NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits,
 *     PULONG AllocationSize, ULONG AllocationType, ULONG Protect)
 */
static void bridge_NtAllocateVirtualMemory(void)
{
    uint32_t base_ptr = STACK_ARG(0);  /* PVOID* in Xbox VA */
    uint32_t zero_bits = STACK_ARG(1);
    uint32_t size_ptr = STACK_ARG(2);  /* PULONG in Xbox VA */
    uint32_t alloc_type = STACK_ARG(3);
    uint32_t protect = STACK_ARG(4);

    /* Read the requested size from Xbox memory */
    uint32_t size = size_ptr ? BRIDGE_MEM32(size_ptr) : 0;
    /* Read the base address hint (0 = let kernel choose) */
    uint32_t base_hint = base_ptr ? BRIDGE_MEM32(base_ptr) : 0;

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: base=0x%08X size=%u type=0x%X prot=0x%X\n",
                base_hint, size, alloc_type, protect);
        fflush(stderr);
    }

    if (size == 0) {
        g_eax = 0xC0000045u; /* STATUS_INVALID_PAGE_PROTECTION */
        return;
    }

    /* Above RAM with the reservation table on: it answers. */
    if (base_hint && xbox_ReservationTableOn()
            && (xbox_ReserveOwns(base_hint) || xbox_ReserveOwns(base_hint + size - 1)
                || (base_hint >= g_xbox_total_ram && (alloc_type & 0x2000)))) {
        g_eax = (alloc_type & 0x2000)
            ? xbox_ReservePlace(&base_hint, &size, (alloc_type & 0x1000) != 0, protect)
            : xbox_ReserveCommit(&base_hint, &size, protect);
        if (g_eax == 0) {
            BRIDGE_MEM32(base_ptr) = base_hint;
            BRIDGE_MEM32(size_ptr) = size;
        }
        return;
    }
    if (base_hint)
        reserve_table_missed((alloc_type & 0x2000) ? RSV_MISS_FIXED : RSV_MISS_COMMIT,
                             base_hint, size);

    /*
     * Xbox NtAllocateVirtualMemory supports two modes:
     * - MEM_RESERVE (0x2000): Reserve virtual address space
     * - MEM_COMMIT  (0x1000): Commit pages within a reserved region
     * - MEM_RESERVE|MEM_COMMIT (0x3000): Both in one call
     *
     * Our Xbox heap (bump allocator) always commits memory immediately,
     * so MEM_COMMIT on an already-reserved region is a no-op.
     * Only allocate new memory when MEM_RESERVE is requested.
     */
    /* An address above physical RAM is not free memory -- it aliases.
     *
     * The runtime maps 64 MB and then mirrors it at 64 MB intervals,
     * because real Xbox RAM wraps on a 26-bit address bus. So a guest that
     * sub-allocates past the top of RAM does not get fresh pages, it gets
     * low memory that something else already owns, and the two quietly
     * share storage. Half-Life 2 put a CUtlRBTree element array at
     * 0x0CB80000, which aliases 0x00B80000; other regions it took land
     * inside the live heap (0x05B80000 -> 0x01B80000).
     *
     * Real hardware wraps *physical* addresses while translating virtual
     * ones, so this never happens there. Modelling every guest address as
     * physical is the gap, and that is a bigger change than a bridge fix.
     * Until then, say so: silent aliasing surfaces as corrupted data
     * structures far from here, which is the worst way to find it.
     */
    if (base_hint >= (g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram)) {
        static unsigned warned;
        if (warned++ < 8)
            fprintf(stderr,
                    "  [KERNEL] WARNING: allocation at 0x%08X is above "
                    "%u MB mapped; it aliases 0x%08X\n",
                    base_hint,
                    (unsigned)((g_xbox_map_size ? g_xbox_map_size
                                                : g_xbox_total_ram)
                               / (1024 * 1024)),
                    (uint32_t)(base_hint % (g_xbox_map_size
                                            ? g_xbox_map_size
                                            : g_xbox_total_ram)));
        fflush(stderr);
    }

    if (base_hint != 0 && (alloc_type & 0x2000) == 0) {
        /* MEM_COMMIT only, on an already-reserved region.
         * The memory is already committed by our bump allocator.
         * Don't change the base address - just return success. Pages the title
         * made read-only or no-access get the protection asked for, as on NT:
         * they stayed unwritable after a commit that said it had worked. */
        xbox_HeapReprotect(base_hint, size, protect);
        if (KERNEL_LOG_ON()) {
            fprintf(stderr, "  [KERNEL] → MEM_COMMIT on existing region 0x%08X, no-op\n", base_hint);
            fflush(stderr);
        }
        g_eax = 0; /* STATUS_SUCCESS */
        return;
    }

    /* Allocate from Xbox heap (MEM_RESERVE or MEM_RESERVE|MEM_COMMIT).
     *
     * A pure MEM_RESERVE costs no RAM on real hardware -- it takes address
     * space out of a 4 GB range, not pages out of the 64 MB of memory -- so
     * titles reserve far more than the console physically has and commit a
     * fraction of it. Our heap is a bump allocator that commits everything it
     * hands out, so a large reserve asks for RAM that does not exist.
     *
     * Half-Life 2's XBE header sets PeHeapReserve to 128 MB, and its CRT
     * reserves exactly that during RtlCreateHeap. Failing it returned
     * STATUS_NO_MEMORY, RtlCreateHeap returned 0, and CRT init aborted before
     * main -- on a console with 64 MB, asking for 128 MB is normal, not an
     * error.
     *
     * So a reserve that does not fit is clamped to what the heap can actually
     * back, and the caller is told the real size through the IN/OUT RegionSize
     * parameter, which is where the API already reports the rounded figure.
     *
     * ponytail: the honest fix is a reserve that costs nothing and a commit
     * that backs pages on demand, which needs the allocator to separate the
     * two. This clamp is enough for a title that reserves generously and
     * commits little, and it fails loudly and later rather than silently and
     * at startup if one does not. */
    /* A kernel-chosen address is 64 KB-aligned, as on the console. Unreal
     * Engine 2's FMallocXbox indexes its pools by address bits 16-23; a pool
     * on a 4 KB boundary straddles two slots and frees hit the wrong pool. */
    uint32_t va_align = base_hint ? 4096u : 0x10000u;
    /* And it takes whole 64 KB granules: the console's allocation
     * granularity is 64 KB for the region, not only for its base, so the
     * next kernel-chosen region starts on a granule of its own. Two 68 KB
     * reserves took 0x11000 each and the second began inside the first's
     * last granule -- the same pool-slot clash as above. The caller is told
     * the page-rounded size, as on NT (dimitris-lagos d04f15d0, MIT, the
     * granule half). [verified: NT's allocation granularity is 64 KB,
     * SYSTEM_INFO.dwAllocationGranularity] [guess: the Xbox kernel's MM
     * keeps it, as the 64 KB-aligned bases above suggest] */
    uint32_t span = base_hint ? (size + 0xFFFu) & ~0xFFFu
                              : (size + 0xFFFFu) & ~0xFFFFu;
    if (span < size) {                       /* rounding wrapped 4 GB */
        g_eax = 0xC0000017u;
        return;
    }
    size = (size + 0xFFFu) & ~0xFFFu;
    uint32_t xbox_va = xbox_HeapAlloc(span, va_align);
    if (!xbox_va && (alloc_type & 0x2000) && !(alloc_type & 0x1000)
            && xbox_ReservationTableOn()) {
        /* All of it from the table, or a refusal: never cut down, which is
         * what made a title write past what it was given. */
        uint32_t rb = 0, rs = size;

        g_eax = xbox_ReservePlace(&rb, &rs, 0, protect);
        if (g_eax == 0) {
            if (base_ptr) BRIDGE_MEM32(base_ptr) = rb;
            if (size_ptr) BRIDGE_MEM32(size_ptr) = rs;
        }
        return;
    }
    if (!xbox_va && (alloc_type & 0x2000) && !(alloc_type & 0x1000)) {
        reserve_table_missed(RSV_MISS_BIG, 0, size);
        /* A pure reservation too big for the heap. Take it from the mapped
         * space above RAM, where it costs no heap and the pages are distinct.
         *
         * Clamping instead -- handing back a fraction of what was asked for --
         * is what broke Half-Life 2. It reserves 128 MB and then 200 MB, got
         * 32 MB and 12.5 MB, and then sub-allocated across the range it
         * believed it owned. That walks past the top of RAM, where the mirrors
         * alias low memory, so its containers quietly shared storage with the
         * live heap. Granting the full range is both more honest and less
         * damaging. Returns 0 unless the title asked for a mapping larger than
         * RAM, so nothing changes for titles that did not. */
        xbox_va = xbox_ReserveAlloc(span, va_align);
        if (xbox_va) {
            fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: reserve of %u"
                            " granted at 0x%08X above RAM\n", size, xbox_va);
            fflush(stderr);
        }
    }
    if (!xbox_va && (alloc_type & 0x2000) && !(alloc_type & 0x1000)) {
        uint32_t want = span;
        while (want > 0x10000 && !xbox_va) {
            want /= 2;
            if (!base_hint)                  /* still whole granules */
                want = (want + 0xFFFFu) & ~0xFFFFu;
            xbox_va = xbox_HeapAlloc(want, va_align);
        }
        if (xbox_va) {
            fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: reserve of %u "
                            "clamped to %u (heap cannot back the full range)\n",
                    size, want);
            fflush(stderr);
            size = want;
        }
    }
    if (!xbox_va) {
        g_eax = 0xC0000017u; /* STATUS_NO_MEMORY */
        return;
    }

    /* Write back the allocated address and actual size */
    if (base_ptr) BRIDGE_MEM32(base_ptr) = xbox_va;
    if (size_ptr) BRIDGE_MEM32(size_ptr) = size;

    g_eax = 0; /* STATUS_SUCCESS */
}

/* ── NtFreeVirtualMemory (ordinal 199) ────────────────────
 * NTSTATUS NtFreeVirtualMemory(PVOID *BaseAddress, PULONG FreeSize,
 *     ULONG FreeType)
 */
/* -- NtQueryVirtualMemory (ordinal 217, 2 args = 8 bytes) --------------
 *
 * Xbox takes two arguments, not NT's four:
 *
 *     NTSTATUS NtQueryVirtualMemory(PVOID BaseAddress,
 *                                   PMEMORY_BASIC_INFORMATION Info);
 *
 * This has to be a guest-side answer. The existing xbox_NtQueryVirtualMemory
 * in kernel_memory.c calls the host VirtualQuery and memcpy's a host
 * MEMORY_BASIC_INFORMATION into guest memory, whose pointer fields are 64-bit
 * on an x64 build -- so every field after BaseAddress lands in the wrong place.
 *
 * It also has to exist at all. Without a bridge entry the thunk is left
 * unbridged, and a title's CRT heap creation calls this to probe its heap
 * region: RtlCreateHeap does
 *
 *     call NtQueryVirtualMemory ; test eax,eax ; jl fail
 *     cmp  mbi.BaseAddress, requested ; jne fail
 *     cmp  mbi.State, MEM_FREE        ; je  fail
 *
 * and returns 0 on any of those. On Half-Life 2 that null heap propagated
 * silently through the rest of CRT init.
 *
 * Guest MEMORY_BASIC_INFORMATION, 32-bit, 28 bytes:
 *     +0x00 BaseAddress   +0x04 AllocationBase  +0x08 AllocationProtect
 *     +0x0C RegionSize    +0x10 State           +0x14 Protect
 *     +0x18 Type
 *
 * The guest is one flat committed mapping, so that is what we report: any
 * address inside it is MEM_COMMIT / PAGE_READWRITE / MEM_PRIVATE, and anything
 * outside is MEM_FREE rather than an error, which is the honest answer and the
 * one that lets a caller distinguish the two.
 */
static void bridge_NtQueryVirtualMemory(void)
{
    uint32_t base_va = STACK_ARG(0);
    uint32_t info_va = STACK_ARG(1);
    uint32_t page_base = base_va & ~0xFFFu;

    if (!info_va) {
        g_eax = 0xC000000Du;               /* STATUS_INVALID_PARAMETER */
        return;
    }

    if (base_va >= g_xbox_total_ram && xbox_ReservationTableOn()) {
        uint32_t info[7], k;

        g_eax = xbox_ReserveQuery(base_va, info);
        for (k = 0; g_eax == 0 && k < 7; k++)
            BRIDGE_MEM32(info_va + 4 * k) = info[k];
        return;
    }
    reserve_table_missed(RSV_MISS_QUERY, base_va, 0);

    BRIDGE_MEM32(info_va + 0x00) = page_base;          /* BaseAddress */
    BRIDGE_MEM32(info_va + 0x04) = page_base;          /* AllocationBase */
    BRIDGE_MEM32(info_va + 0x08) = 0x04;               /* PAGE_READWRITE */
    BRIDGE_MEM32(info_va + 0x14) = 0x04;               /* Protect */
    BRIDGE_MEM32(info_va + 0x18) = 0x20000;            /* MEM_PRIVATE */

    if (page_base >= g_xbox_code_lo && page_base < XBOX_TOTAL_RAM) {
        BRIDGE_MEM32(info_va + 0x0C) = XBOX_TOTAL_RAM - page_base; /* RegionSize */
        BRIDGE_MEM32(info_va + 0x10) = 0x1000;         /* MEM_COMMIT */
    } else {
        BRIDGE_MEM32(info_va + 0x0C) = 0x1000;
        BRIDGE_MEM32(info_va + 0x10) = 0x10000;        /* MEM_FREE */
        BRIDGE_MEM32(info_va + 0x08) = 0;
        BRIDGE_MEM32(info_va + 0x18) = 0;
    }

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtQueryVirtualMemory: base=0x%08X -> "
                        "state=0x%X size=%u\n", base_va,
                        BRIDGE_MEM32(info_va + 0x10),
                        BRIDGE_MEM32(info_va + 0x0C));
        fflush(stderr);
    }
    g_eax = 0;                                          /* STATUS_SUCCESS */
}

/* NtFreeVirtualMemory, answered in guest terms.
 *
 * Both pointer arguments are guest addresses of guest values: *BaseAddress is
 * a 32-bit guest VA and *FreeSize a 32-bit byte count. This used to hand
 * XBOX_TO_NATIVE(base_ptr) to xbox_NtFreeVirtualMemory as a host PVOID *, which
 * read 8 bytes there -- the guest VA plus the next stack word -- and called the
 * host VirtualFree on the result. That failed every time (one title: 51,215
 * "NtFreeVirtualMemory failed ... err=487" in four minutes, 95% of the kernel
 * log), and even a correct read would have released a slice of the guest RAM
 * view out from under the title.
 *
 * Guest memory is one committed mapping, and the regions a title frees here
 * came from bridge_NtAllocateVirtualMemory, i.e. from xbox_HeapAlloc (or
 * xbox_ReserveAlloc above RAM). So:
 *
 *   MEM_DECOMMIT  the pages stay mapped; they are zeroed, which is what the
 *                 title sees on hardware when it commits them again (a
 *                 recommit is a no-op in the allocate bridge).
 *   MEM_RELEASE   the heap block goes back to xbox_HeapFree. A reservation
 *                 above RAM comes from a bump allocator and is not reused.
 *
 * NT rounds the range out to whole pages and writes the rounded base and
 * size back, and so does this. */
#define BRIDGE_MEM_DECOMMIT 0x4000u
#define BRIDGE_MEM_RELEASE  0x8000u

static void bridge_NtFreeVirtualMemory(void)
{
    static unsigned long decommits, releases, refused;
    static uint64_t decommit_bytes;
    uint32_t base_ptr = STACK_ARG(0);
    uint32_t size_ptr = STACK_ARG(1);
    uint32_t free_type = STACK_ARG(2);
    uint32_t base, size, page_base, end;
    uint32_t mapped = (uint32_t)(g_xbox_map_size ? g_xbox_map_size
                                                 : g_xbox_total_ram);

    if (!base_ptr || !size_ptr || !bridge_va_mapped(base_ptr, 4)
            || !bridge_va_mapped(size_ptr, 4)) {
        g_eax = 0xC0000005u;                    /* STATUS_ACCESS_VIOLATION */
        return;
    }
    base = BRIDGE_MEM32(base_ptr);
    size = BRIDGE_MEM32(size_ptr);

    if ((free_type != BRIDGE_MEM_DECOMMIT && free_type != BRIDGE_MEM_RELEASE)
            || (free_type == BRIDGE_MEM_RELEASE && size != 0)) {
        g_eax = 0xC00000F0u;           /* STATUS_INVALID_PARAMETER_2..3 */
        if (refused++ < 8) {
            fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X "
                    "size=%u type=0x%X refused (bad type/size)\n",
                    base, size, free_type);
            fflush(stderr);
        }
        return;
    }

    if (xbox_ReserveOwns(base)) {
        g_eax = xbox_ReserveFree(&base, &size, free_type == BRIDGE_MEM_RELEASE);
        if (g_eax == 0) {
            BRIDGE_MEM32(base_ptr) = base;
            BRIDGE_MEM32(size_ptr) = size;
        }
        return;
    }
    reserve_table_missed(RSV_MISS_FREE, base, size);

    /* Only the dynamic heap and the reservations above RAM are ever handed
     * out by the allocate bridge. Anything lower is the image or the stacks,
     * and zeroing it on a stray request would be far worse than refusing. */
    page_base = base & ~0xFFFu;
    if (page_base < XBOX_HEAP_BASE || page_base >= mapped) {
        g_eax = 0xC00000A0u;                /* STATUS_MEMORY_NOT_ALLOCATED */
        if (refused++ < 8) {
            fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X "
                    "type=0x%X outside guest memory\n", base, free_type);
            fflush(stderr);
        }
        return;
    }

    if (free_type == BRIDGE_MEM_RELEASE) {
        size = xbox_HeapBlockSize(page_base);
        /* Heap space no live block holds: released already, or never handed
         * out. NT fails that with STATUS_MEMORY_NOT_ALLOCATED and writes
         * nothing back; reporting a release of nothing as done is not what a
         * title that releases a buffer twice would see (JSRF's graffiti
         * cache builder does, on every scene change: spriteice/xboxrecomp
         * 8fb950e, MIT). A reservation above RAM is released as before. */
        if (!size && xbox_HeapIsFreeSpace(page_base)) {
            g_eax = 0xC00000A0u;            /* STATUS_MEMORY_NOT_ALLOCATED */
            if (refused++ < 8) {
                fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: MEM_RELEASE of "
                        "0x%08X, which no live heap block holds, refused;"
                        " called from 0x%08X\n", base, g_xbox_kernel_caller);
                fflush(stderr);
            }
            return;
        }
        xbox_HeapFree(page_base);          /* ignores what it never handed out */
        releases++;
    } else {
        /* FreeSize 0 means "the whole region from here". */
        if (!size) {
            size = xbox_HeapBlockSize(page_base);
            if (xbox_ReservationTableOn())
                base = page_base;           /* what the size is counted from */
        }
        /* From the heap's part into the table's: neither side's to decommit. */
        if (size && xbox_ReservationTableOn()
                && ((uint64_t)base + size > mapped || xbox_ReserveOwns(base + size - 1))) {
            g_eax = 0xC000001Au;                /* STATUS_UNABLE_TO_FREE_VM */
            return;
        }
        end = (uint32_t)(((uint64_t)base + size + 0xFFFu) & ~(uint64_t)0xFFFu);
        if (end > mapped || end < page_base)
            end = mapped;
        size = end - page_base;
        xbox_HeapReprotect(page_base, size, 0x04);   /* writable for the zeroing */
        if (size)
            memset(XBOX_TO_NATIVE(page_base), 0, size);
        decommits++;
        decommit_bytes += size;
    }

    BRIDGE_MEM32(base_ptr) = page_base;
    BRIDGE_MEM32(size_ptr) = size;
    g_eax = 0;                                          /* STATUS_SUCCESS */

    /* Hot on a title with a growable heap: one decommits ~200 times a
     * second. A running summary, not a line per call. */
    if (KERNEL_LOG_ON() || decommits + releases <= 4
            || ((decommits + releases) & 0x3FFFu) == 0) {
        fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X size=%u "
                "type=0x%X (decommits=%lu/%llu KB releases=%lu)\n",
                page_base, size, free_type, decommits,
                (unsigned long long)(decommit_bytes / 1024), releases);
        fflush(stderr);
    }
}

/* ── ExAllocatePool / ExAllocatePoolWithTag (ordinals 15, 16) ─
 * Must allocate from Xbox heap so the returned pointer is an Xbox VA
 * that can be accessed via MEM32(). Native HeapAlloc returns 64-bit
 * pointers that get truncated and produce garbage Xbox VAs.
 */
/* ExQueryNonVolatileSetting(ValueIndex, Type, Value, ValueLength, ResultLength)
 *
 * Titles read region, language and AV settings from EEPROM through this very
 * early in boot. Ordinal 24 was previously routed to bridge_ExQueryPoolBlockSize,
 * so the call returned a pool size where the game expected a settings blob. */
/* ── FscGetCacheSize (35) / FscSetCacheSize (37) ───────────
 *
 * The Xbox filesystem cache, sized in 4 KB pages. A title that streams from a
 * pack file resizes it around the work: Half-Life 2's pack scanner
 * (sub_0041E650) reads the current size, sets 1 MB for the scan, and puts the
 * old value back when it is done.
 *
 * There is no cache here -- reads go to the host filesystem, which has its
 * own -- so the size is only ever a number the title stores and restores.
 * Keeping it is still worth doing: unbridged, the getter returned 0, and a
 * title that saves that and restores it later is restoring a cache size of
 * zero pages. 64 KB is the console's own default.
 */
#define XBOX_FSCACHE_DEFAULT_PAGES 16u      /* 64 KB in 4 KB pages */

static uint32_t g_fscache_pages = XBOX_FSCACHE_DEFAULT_PAGES;

static void bridge_FscGetCacheSize(void)
{
    g_eax = g_fscache_pages;
}

static void bridge_FscSetCacheSize(void)
{
    uint32_t pages = STACK_ARG(0);

    /* The kernel rejects a request it cannot satisfy and leaves the current
     * size alone; the caller checks for a negative status. Nothing here can
     * fail, so accept it and remember what was asked for. */
    g_fscache_pages = pages;
    g_eax = STATUS_SUCCESS;
}

/* ── RtlCompareMemory (268) / RtlCompareMemoryUlong (269) ──
 *
 * Both answer "how far do these match", counted in bytes from the start, and
 * both are used to decide whether a buffer needs work rather than to do it.
 * Unbridged they returned 0, which reads as "differs at the first byte" -- the
 * safe-looking answer that is wrong whenever the caller is checking for a
 * region it can skip.
 *
 * RtlCompareMemoryUlong compares against a repeating ULONG and only ever
 * examines whole ULONGs, so a length that is not a multiple of four leaves the
 * remainder uncompared; the count it returns is still in bytes.
 */
static void bridge_RtlCompareMemory(void)
{
    uint32_t a_va   = STACK_ARG(0);
    uint32_t b_va   = STACK_ARG(1);
    uint32_t length = STACK_ARG(2);
    const uint8_t *a, *b;
    uint32_t i;

    if (!a_va || !b_va || !length) {
        g_eax = 0;
        return;
    }
    a = (const uint8_t *)XBOX_TO_NATIVE(a_va);
    b = (const uint8_t *)XBOX_TO_NATIVE(b_va);
    for (i = 0; i < length; i++) {
        if (a[i] != b[i])
            break;
    }
    g_eax = i;
}

static void bridge_RtlCompareMemoryUlong(void)
{
    uint32_t base_va = STACK_ARG(0);
    uint32_t length  = STACK_ARG(1);
    uint32_t pattern = STACK_ARG(2);
    uint32_t i;

    if (!base_va) {
        g_eax = 0;
        return;
    }
    length &= ~3u;                      /* whole ULONGs only */
    for (i = 0; i < length; i += 4) {
        if (BRIDGE_MEM32(base_va + i) != pattern)
            break;
    }
    g_eax = i;
}

static void bridge_ExQueryNonVolatileSetting(void)
{
    uint32_t value_index  = STACK_ARG(0);
    uint32_t type_va      = STACK_ARG(1);
    uint32_t value_va     = STACK_ARG(2);
    uint32_t value_length = STACK_ARG(3);
    uint32_t result_va    = STACK_ARG(4);

    NTSTATUS st;

    /* Once per setting: which of them a title reads says what it expects
     * of the console (the time zone's fields, the AV pack, parental
     * control), and an unanswered one reads as zeros. */
    {
        static uint8_t said[256];
        if (value_index < 256 && !said[value_index]++) {
            fprintf(stderr, "  [KERNEL] ExQueryNonVolatileSetting: index 0x%02X (%u bytes)\n",
                    value_index, value_length);
            fflush(stderr);
        }
    }
    st = xbox_ExQueryNonVolatileSetting(
        value_index,
        type_va   ? (PULONG)&BRIDGE_MEM32(type_va)   : NULL,
        value_va  ? (PVOID)((uintptr_t)value_va + g_xbox_mem_offset) : NULL,
        value_length,
        result_va ? (PULONG)&BRIDGE_MEM32(result_va) : NULL);

    g_eax = (uint32_t)st;
}

/* Whether the file name at the end of `path` (`len` bytes: "d:\\LOGO1.xmv",
 * the launch data's "\\Device\\CdRom0;Stats.xbe") is in the comma list
 * `list`, any case. */
static int path_name_listed(const char *list, const char *path, size_t len)
{
    const char *name, *p;
    size_t n;

    if (!list || !*list || !path)
        return 0;
    name = path;
    for (p = path; p < path + len && *p; p++)
        if (*p == ';' || *p == '\\' || *p == '/' || *p == ':')
            name = p + 1;
    n = (size_t)(p - name);
    while (*list) {
        size_t k = strcspn(list, ","), i;
        for (i = 0; i < k && i < n
                    && tolower((unsigned char)list[i]) == tolower((unsigned char)name[i]); i++)
            ;
        if (k == n && n && i == n)
            return 1;
        list += k;
        if (*list == ',')
            list++;
    }
    return 0;
}

/* A program on the disc this build cannot run (RECOMP_LAUNCH_RESTART). */
static int launch_restarts(const char *path)
{
    return path && path_name_listed(recomp_env(RENV_LAUNCH_RESTART), path, strlen(path));
}

/* XLaunchNewImage to one of the title's own programs (kernel_launch.h,
 * kernel.h). */
static xbox_launch_handler_fn s_launch_handler;
static char s_launch_image[64];

void xbox_SetLaunchHandler(xbox_launch_handler_fn fn)
{
    s_launch_handler = fn;
}

void xbox_SetLaunchImage(const char *image)
{
    snprintf(s_launch_image, sizeof s_launch_image, "%s", image ? image : "");
}

/* Carry out a launch of `path` (a title image): the game's program for it,
 * or this program again for the running image. The page goes to a file in
 * the save folder that the next run reads back (RECOMP_LAUNCH_DATA), and the
 * restart happens at the exit that follows. 0: not one this host runs. */
static int launch_title(uint32_t page, uint32_t type, const char *path)
{
    const char *image = xbox_launch_image_name(path);
    const char *prog = s_launch_handler ? s_launch_handler(image, type) : NULL;
    int self = !prog && xbox_launch_same_image(image, s_launch_image);
    char file[1100], kv[1200];
    FILE *f;
    uint32_t i;

    if (!prog && !self)
        return 0;
    if (!recomp_restart_available()) {
        fprintf(stderr, "  [KERNEL] the title launched %s, but this host cannot restart:"
                        " the title exits\n", image);
        return 0;
    }
    if (!xbox_path_save_dir(file, 1024))
        snprintf(file, 1024, ".");
    strncat(file, "/launch_data.bin", sizeof file - strlen(file) - 1);
    f = fopen(file, "wb");
    if (!f) {
        fprintf(stderr, "  [KERNEL] the title launched %s; its launch data could not be"
                        " saved to %s: the title exits\n", image, file);
        return 0;
    }
    for (i = 0; i < XBOX_LAUNCH_PAGE_SIZE; i++)
        fputc(BRIDGE_MEM8(page + i), f);
    fclose(f);
    snprintf(kv, sizeof kv, "RECOMP_LAUNCH_DATA=%s", file);
    recomp_restart_setenv(kv);
    recomp_restart_set_program(prog);
    fprintf(stderr, "  [KERNEL] the title launched %s (type %u): %s, with its launch"
                    " data (%s)\n", image, type, prog ? prog : "this program again", file);
    recomp_restart_request(prog ? "the title launched another of its programs"
                                : "the title launched itself again");
    return 1;
}

/* HalReturnToFirmware(Routine) - the title asking to reboot or quit.
 *
 * It never returns on hardware. Returning here would let the game run on past
 * a decision to quit, which reads as a hang rather than an exit. */
static void bridge_HalReturnToFirmware(void)
{
    uint32_t routine = STACK_ARG(0);

    /* Routine 2 is a quick reboot, which on Xbox is how a title hands off to
     * another image: XLaunchNewImage fills the launch data page and reboots.
     * So "the title is exiting" and "the title is launching something" look
     * identical here, and the launch page is what tells them apart. */
    {
        uint32_t page = BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE);

        if (page) {
            char path[64];
            uint32_t i;

            for (i = 0; i < sizeof(path) - 1; i++) {
                uint8_t c = BRIDGE_MEM8(page + 8 + i);
                if (!c) break;
                path[i] = (char)c;
            }
            path[i] = 0;
            fprintf(stderr, "  [KERNEL] launch data page 0x%08X:"
                            " type=%u titleid=0x%08X path='%s'\n",
                    page, BRIDGE_MEM32(page), BRIDGE_MEM32(page + 4), path);
            /* XapiBootToDash packs its reason and two parameters into the
             * front of the launch data, so this says why the title asked to
             * leave rather than merely that it did. */
            fprintf(stderr, "  [KERNEL]   launch data:");
            for (i = 0; i < 8; i++)
                fprintf(stderr, " %08X", BRIDGE_MEM32(page + 1024 + i * 4));
            fprintf(stderr, "\n");
            /* A dashboard page (account, network settings ...): there is no
             * dashboard, and ending the process here reads as a crash. The
             * call fails instead; XLaunchNewImage returns the error and the
             * title stays on its menu (kernel_launch.h). */
            if (xbox_launch_dashboard_refused(routine, page, BRIDGE_MEM32(page),
                                              BRIDGE_MEM32(page + 0x400))) {
                fprintf(stderr, "  [KERNEL] HalReturnToFirmware: the title asked for the"
                                " Xbox Dashboard (reason %u); there is none here,"
                                " so the call fails and the title goes on\n",
                        BRIDGE_MEM32(page + 0x400));
                fflush(stderr);
                g_eax = (uint32_t)STATUS_NOT_SUPPORTED;
                return;
            }
            /* A program on the disc this build cannot run (RECOMP_LAUNCH_RESTART):
             * Double-S.T.E.A.L 2's online score board is stats.xbe, Microsoft's
             * Xbox Live stats UI, which boots d:\default.xbe again when it is
             * done. With Live gone it could only fail and hand back, so the
             * title starts again rather than the window closing. */
            if (routine == 2 && launch_restarts(path)) {
                fprintf(stderr, "  [KERNEL] the title launched %s, which this build cannot"
                        " run: starting the title again\n", path);
                recomp_restart_request("the title launched a program on its disc");
            } else if (xbox_launch_is_title(routine, page, BRIDGE_MEM32(page), path)) {
                /* One of its own programs, or itself again (kernel_launch.h). */
                launch_title(page, BRIDGE_MEM32(page), path);
            }
        } else {
            fprintf(stderr, "  [KERNEL] no launch data page set\n");
        }
    }

    /* Who asked to quit.
     *
     * A title exiting looks identical whether it finished cleanly, hit an
     * error path, or was told to reboot -- and the routine number does not say
     * which. The guest call chain does. Same GS format tools/stackwalk.py
     * reads. */
    {
        const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
        uint32_t i;

        fprintf(stderr, "  [KERNEL] exit requested, guest esp=0x%08X:\n", g_esp);
        for (i = 0; i < 200; i++) {
            uint32_t a = g_esp + i * 4;
            if (a < 0x00010000u || a >= 0x04000000u) break;
            fprintf(stderr, "    GS %08X %08X\n", a,
                    *(const uint32_t *)(mem + a));
        }
        fflush(stderr);
    }

    xbox_PeekSample("exit peek");
    fprintf(stderr, "  [KERNEL] HalReturnToFirmware: routine=%u - title is exiting\n",
            routine);
    fflush(stderr);

    /* Write the indirect-branch targets before the process goes away. This
     * path ends in ExitProcess, which does not run atexit handlers, so the
     * host's registered dump never fires -- and a title that gives up during
     * boot is exactly the one whose targets are worth having. No-op unless
     * RECOMP_ICALL_FEEDBACK is on. */
    RECOMP_ICALL_FEEDBACK_DUMP();

    /* The missing-file summary, for the same reason. On POSIX ExitProcess is
     * exit() and atexit runs after all; the summary prints once either way. */
    xbox_missing_summary("firmware");

    /* Let a host-played FMV finish before the process goes away.
     *
     * The title is not the one presenting it, so it has no reason to wait --
     * it opens the file, carries on, and quits, which would kill the video
     * thread part-way through a five-second clip. Waiting here is what makes
     * the clip actually watchable, and it costs nothing when no video is
     * playing. Bounded, so a stuck player cannot stop the process exiting. */
    {
        extern int xbox_VideoIsPlaying(void);
        int waited = 0;

        while (xbox_VideoIsPlaying() && waited < 60000) {
            Sleep(50);
            waited += 50;
        }
        if (waited)
            fprintf(stderr, "  [KERNEL] waited %dms for the video to finish\n",
                    waited);
    }

    xbox_HalReturnToFirmware(routine);
}

static void bridge_ExAllocatePool(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t xbox_va = xbox_HeapAlloc(size, 16);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] ExAllocatePool: size=%u → Xbox VA 0x%08X\n",
                size, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

static void bridge_ExAllocatePoolWithTag(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t tag = STACK_ARG(1);
    uint32_t xbox_va = xbox_HeapAlloc(size, 16);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] ExAllocatePoolWithTag: size=%u tag='%c%c%c%c' → Xbox VA 0x%08X\n",
                size,
                (char)(tag & 0xFF), (char)((tag >> 8) & 0xFF),
                (char)((tag >> 16) & 0xFF), (char)((tag >> 24) & 0xFF),
                xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── KfRaiseIrql / KfLowerIrql (ordinals 160, 161) ────── */
static void bridge_KfRaiseIrql(void)
{
    uint32_t new_irql = g_ecx; /* fastcall: KIRQL is passed in CL */
    g_eax = (uint32_t)xbox_KfRaiseIrql((UCHAR)new_irql);
}

static void bridge_KfLowerIrql(void)
{
    uint32_t new_irql = g_ecx; /* fastcall: KIRQL is passed in CL */
    xbox_KfLowerIrql((UCHAR)new_irql);
    g_eax = 0;
}

/* ── KeRaiseIrqlToDpcLevel (ordinal 129) ─────────────────── */
static void bridge_KeRaiseIrqlToDpcLevel(void)
{
    g_eax = (uint32_t)xbox_KeRaiseIrqlToDpcLevel();
}

/* ── RtlInitializeCriticalSection / Enter / Leave (ordinals 291, 277, 294) ─ */
static void bridge_RtlInitializeCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlInitializeCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

static void bridge_RtlEnterCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlEnterCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

static void bridge_RtlLeaveCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlLeaveCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

/* ── KeQueryPerformanceCounter / Frequency (ordinals 126, 127) ─ */
static void bridge_KeQueryPerformanceCounter(void)
{
    LARGE_INTEGER li = xbox_KeQueryPerformanceCounter();
    g_eax = (uint32_t)li.LowPart;
    g_edx = (uint32_t)li.HighPart;
}

static void bridge_KeQueryPerformanceFrequency(void)
{
    LARGE_INTEGER li = xbox_KeQueryPerformanceFrequency();
    g_eax = (uint32_t)li.LowPart;
    g_edx = (uint32_t)li.HighPart;
}

/* ── KeQuerySystemTime (ordinal 128) ─────────────────────── */
static void bridge_KeQuerySystemTime(void)
{
    uint32_t time_ptr = STACK_ARG(0);
    xbox_KeQuerySystemTime(XBOX_TO_NATIVE(time_ptr));
    g_eax = 0;
}

/* ── MmQueryStatistics (ordinal 181) ─────────────────────── */
static void bridge_MmQueryStatistics(void)
{
    uint32_t stats_ptr = STACK_ARG(0);
    g_eax = (uint32_t)xbox_MmQueryStatistics(XBOX_TO_NATIVE(stats_ptr));
}

/* ── NtCreateEvent (ordinal 189) ─────────────────────────── */
static void bridge_NtCreateEvent(void)
{
    uint32_t handle_ptr = STACK_ARG(0);
    uint32_t obj_attr_ptr = STACK_ARG(1);
    uint32_t event_type = STACK_ARG(2);
    uint32_t initial_state = STACK_ARG(3);

    /* Use local HANDLE to avoid 8-byte write to 4-byte Xbox memory slot.
     * On x64, HANDLE is 8 bytes but Xbox expects 4-byte handles. */
    HANDLE local_handle = NULL;
    NTSTATUS status;
    uint32_t named = named_open_existing(obj_attr_ptr, NAMED_EVENT, handle_ptr, 1);

    if (named != 0xFFFFFFFFu) {          /* a name that exists (see above) */
        g_eax = named;
        return;
    }
    status = xbox_NtCreateEvent(
        &local_handle,
        XBOX_TO_NATIVE(obj_attr_ptr),
        event_type, initial_state);

    if (handle_ptr) {
        bridge_write_handle(handle_ptr, local_handle);
    }
    if (status >= 0)
        named_created(obj_attr_ptr, NAMED_EVENT, local_handle);

    /* The token the guest got, not the host HANDLE: cut to 32 bits, a host
     * pointer reads like a bad guest handle (MM3, 2026-11-24). */
    fprintf(stderr, "  [BRIDGE] NtCreateEvent: handle_ptr=0x%08X type=%u init=%u → status=0x%08X token=0x%08X\n",
            handle_ptr, event_type, initial_state, (uint32_t)status,
            handle_ptr ? BRIDGE_MEM32(handle_ptr) : 0u);

    g_eax = (uint32_t)status;
}

static HANDLE ke_shadow_lookup(uint32_t guest_va);
static void ke_shadow_insert(uint32_t guest_va, HANDLE host);
static HANDLE ke_event_shadow(uint32_t guest_va);
static HANDLE bridge_resolve_handle(uint32_t token);
static BOOL ke_event_store(uint32_t va, HANDLE h, int set);
static void ke_event_sync_for_wait(uint32_t va, HANDLE h);

/* DISPATCHER_HEADER.SignalState (+4) of a guest KEVENT, kept with the host
 * event behind it. It was written by KeInitializeEvent only, so XDK code
 * that reads it inline saw the initial state for ever. A mirror, not the
 * truth: the host event decides who wakes, and an auto-reset event taken
 * by a host wait reads 0 once that wait has returned (bridge_ke_waited). */
static int ke_is_event(uint32_t guest_va, HANDLE h)
{
    return h && h == ke_shadow_lookup(guest_va) && BRIDGE_MEM8(guest_va) <= 1;
}

static void ke_event_mirror(uint32_t guest_va, HANDLE h, uint32_t state)
{
    if (ke_is_event(guest_va, h))
        InterlockedExchange((volatile LONG *)XBOX_TO_NATIVE(guest_va + 4), (LONG)state);
}

/* ── KeSetEvent (ordinal 145) ────────────────────────────── */
static void bridge_KeSetEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    HANDLE h;
    HANDLE sh;

    (void)wait;

    h = sh = ke_event_shadow(guest_va);
    if (!h)
        h = bridge_resolve_handle(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h) {
        xbox_WakeSignalBegin(h);
        xbox_CpuSignalBegin(h);
        if (sh) {
            g_eax = (uint32_t)ke_event_store(guest_va, h, 1);   /* the header with it */
        } else {
            ke_event_mirror(guest_va, h, 1);
            g_eax = (uint32_t)SetEvent(h);
        }
        if (g_eax)
            xbox_WakeSignalled(h, g_xbox_kernel_caller);
        /* cpu=one: the waiters it woke come back before the call returns,
         * with the wake's increment (kernel_cpu.c). */
        xbox_CpuSignalled(h, 0, (int)(LONG)increment);
    } else
        g_eax = 0;
}

/* Guest APCs (defined below, with the I/O dispatcher). */
static int gapc_wait_enter(uint32_t wait_mode, uint32_t alertable);
static uint32_t gapc_wait_leave(uint32_t status, uint32_t wait_mode, uint32_t alertable);
static HANDLE gapc_alert_event(uint32_t wait_mode, uint32_t alertable,
                               uint32_t timeout_ptr, int all);
static uint32_t gapc_alertable_wait(const HANDLE *h, uint32_t n, HANDLE wake,
                                    uint32_t timeout_ptr);

/* ── KeWaitForSingleObject (ordinal 159) ─────────────────── */
static void bridge_KeWaitForSingleObject(void)
{
    uint32_t object = STACK_ARG(0);
    uint32_t wait_reason = STACK_ARG(1);
    uint32_t wait_mode = STACK_ARG(2);
    uint32_t alertable = STACK_ARG(3);
    uint32_t timeout_ptr = STACK_ARG(4);
    HANDLE h, wake = gapc_alert_event(wait_mode, alertable, timeout_ptr, 0);
    int apc, resolved = 1;

    if ((apc = gapc_wait_enter(wait_mode, alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    h = ke_event_shadow(object);
    ke_event_sync_for_wait(object, h);
    if (!h)
        h = bridge_resolve_handle(object);
    if (!h) {
        h = XBOX_TO_NATIVE(object);
        resolved = 0;
    }

    xbox_WakeWaitBegin(h, g_xbox_kernel_caller);
    if (wake && resolved)
        g_eax = gapc_alertable_wait(&h, 1, wake, timeout_ptr);
    else
        g_eax = (uint32_t)xbox_KeWaitForSingleObject(
            h, wait_reason, wait_mode,
            (BOOLEAN)alertable, XBOX_TO_NATIVE(timeout_ptr));
    xbox_WakeWaitEnd();
    g_eax = gapc_wait_leave(g_eax, wait_mode, alertable);
    /* A satisfied wait on a synchronization (auto-reset) event took it. */
    if (g_eax == 0 && ke_is_event(object, h) && BRIDGE_MEM8(object) == 1)
        ke_event_mirror(object, h, 0);
}

/* ── NtWaitForSingleObject (ordinal 233) ─────────────────── */
/*
 * The synchronous sibling of ...Ex. Halo's synchronous ReadFile issues the read
 * and then waits on its completion event through this; unbridged it fell to the
 * "return 0" default (STATUS_SUCCESS = "already signalled"), so the read handshake
 * completed before the data arrived and the UI-map precache never made progress.
 */
static void bridge_NtWaitForSingleObject(void)
{
    HANDLE   handle      = bridge_resolve_handle(STACK_ARG(0));
    uint32_t alertable   = STACK_ARG(1);
    uint32_t timeout_ptr = STACK_ARG(2);
    int apc;

    /* A kernel-mode wait (Cxbx-Reloaded's NtWaitForSingleObject passes
     * KernelMode on): kernel APCs and alerts, no user APCs. */
    if ((apc = gapc_wait_enter(KernelMode, alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    xbox_WakeWaitBegin(handle, g_xbox_kernel_caller);
    g_eax = (uint32_t)xbox_NtWaitForSingleObject(
        handle, (BOOLEAN)alertable, XBOX_TO_NATIVE(timeout_ptr));
    xbox_WakeWaitEnd();
}

/* ── NtClearEvent (ordinal 186) ──────────────────────────── */
/* Resets an event to non-signalled. Halo clears the read-completion event
 * before each async map read; a no-op here left the event stuck signalled. */
static void bridge_NtClearEvent(void)
{
    HANDLE handle = bridge_resolve_handle(STACK_ARG(0));
    g_eax = (uint32_t)xbox_NtClearEvent(handle);
}

/* ── NtSetEvent (ordinal 225) ────────────────────────────── */
/* Signals an event and optionally returns its previous state. Unbridged it
 * no-op'd, so a producer's "work ready" signal never landed -- Halo's map-copy
 * worker thread then slept forever in WaitForSingleObject on the decompress
 * context's go-event and only the first 14 KB of the map ever loaded. */
static void bridge_NtSetEvent(void)
{
    HANDLE   handle = bridge_resolve_handle(STACK_ARG(0));
    uint32_t prev   = STACK_ARG(1);
    xbox_WakeSignalBegin(handle);
    xbox_CpuSignalBegin(handle);
    g_eax = (uint32_t)xbox_NtSetEvent(handle, XBOX_TO_NATIVE(prev));
    /* A guest thread of higher priority that waited on it runs first. */
    if (g_eax == 0) {
        xbox_WakeSignalled(handle, g_xbox_kernel_caller);
        xbox_CpuSignalled(handle, 0, 1);    /* EVENT_INCREMENT (cpu=one) */
    }
}

/* ── NtPulseEvent (ordinal 205) ──────────────────────────── */
/* Signal-then-reset: releases threads currently waiting, then leaves the event
 * non-signalled. Same unbridged-no-op hazard as NtSetEvent in the map-load
 * handoff chain. PulseEvent carries the (deprecated, lossy) Xbox semantics
 * faithfully -- a waiter not yet blocked misses it, exactly as on hardware. */
static void bridge_NtPulseEvent(void)
{
    HANDLE handle = bridge_resolve_handle(STACK_ARG(0));
    if (handle) {
        xbox_CpuSignalBegin(handle);
        PulseEvent(handle);
        xbox_CpuSignalled(handle, 0, 1);    /* EVENT_INCREMENT (cpu=one) */
    }
    g_eax = 0;
}

/* ── NtWaitForSingleObjectEx (ordinal 234) ───────────────── */
/*
 * Unbridged, this fell through to the "no bridge, returning 0" default -- and 0
 * is STATUS_SUCCESS, so every wait returned instantly as though the object were
 * already signalled. Halo's main loop then spun: 91 million calls in 100
 * seconds, no blocking, no progress. A wait that always succeeds is worse than
 * one that always fails, because it looks like the game is running.
 */
static HANDLE bridge_resolve_handle(uint32_t token);

static void bridge_NtWaitForSingleObjectEx(void)
{
    HANDLE   handle      = bridge_resolve_handle(STACK_ARG(0));
    uint32_t wait_mode   = STACK_ARG(1);
    uint32_t alertable   = STACK_ARG(2);
    uint32_t timeout_ptr = STACK_ARG(3);

    static int logged = 0;
    if (logged++ < 20) {
        fprintf(stderr, "  [KERNEL] NtWaitForSingleObjectEx: token=0x%08X "
                "handle=%p timeout=%s\n",
                STACK_ARG(0), handle, timeout_ptr ? "finite" : "INFINITE");
        fflush(stderr);
    }

    HANDLE wake = gapc_alert_event(wait_mode, alertable, timeout_ptr, 0);
    {
        int apc = gapc_wait_enter(wait_mode, alertable);
        if (apc >= 0) {
            g_eax = (uint32_t)apc;
            return;
        }
    }
    xbox_WakeWaitBegin(handle, g_xbox_kernel_caller);
    if (wake && handle)
        g_eax = gapc_alertable_wait(&handle, 1, wake, timeout_ptr);
    else
        g_eax = (uint32_t)xbox_NtWaitForSingleObjectEx(
            handle, (KPROCESSOR_MODE)wait_mode, (BOOLEAN)alertable,
            XBOX_TO_NATIVE(timeout_ptr));
    xbox_WakeWaitEnd();
    g_eax = gapc_wait_leave(g_eax, wait_mode, alertable);
}

/* ── MmQueryAddressProtect (ordinal 179) ─────────────────── */
/* NtWaitForMultipleObjectsEx (ordinal 235, 6 args = 24 bytes)
 *
 * NTSTATUS NtWaitForMultipleObjectsEx(ULONG Count, HANDLE *Handles,
 *                                     WAIT_TYPE WaitType,
 *                                     KPROCESSOR_MODE WaitMode,
 *                                     BOOLEAN Alertable,
 *                                     PLARGE_INTEGER Timeout);
 *
 * Six, not five: WaitMode sits between WaitType and Alertable. Half-Life 2's
 * own call site settles it -- sub_0059BE0F pushes six dwords before the
 * thunk (esi, eax, ebx, 1, [ebp+0x18], edi) and the callee is expected to pop
 * them all.
 *
 * Getting it wrong cost 4 bytes of guest stack per call and shifted every
 * argument after WaitType, so the wait read Alertable as its timeout pointer
 * and reported INFINITE for every wait. The leak was invisible to the esp
 * invariant because sub_0059BE0F restores esp with `leave`: its own frame
 * came back correct while `pop edi; pop esi; pop ebx` took their values one
 * slot out, so the caller's `this` -- kept in ebx by sub_005ACDC0 -- came
 * back holding what esi had, and the next [ebx+0x94] read a string as a
 * pointer.
 *
 * xbox_NtWaitForMultipleObjectsEx has been in kernel_sync.c all along; only
 * the bridge wrapper was missing, so the thunk fell through to the fallback
 * and returned 0 -- STATUS_SUCCESS, meaning 'object 0 is signalled'. A wait
 * that always reports signalled turns a blocking wait into a busy loop, which
 * is exactly what Half-Life 2 does after spawning its first worker: the main
 * thread spins in a CUtlLinkedList walk making no indirect calls at all.
 *
 * Handles is a guest array of tokens, so each has to be resolved
 * individually -- the array cannot just be pointed at. Bounded because a
 * bogus Count would otherwise read arbitrary guest memory onto the stack;
 * MAXIMUM_WAIT_OBJECTS is the real kernel's own limit.
 */
static void bridge_NtWaitForMultipleObjectsEx(void)
{
    uint32_t count       = STACK_ARG(0);
    uint32_t handles_va  = STACK_ARG(1);
    uint32_t wait_type   = STACK_ARG(2);
    uint32_t wait_mode   = STACK_ARG(3);   /* KernelMode / UserMode */
    uint32_t alertable   = STACK_ARG(4);
    uint32_t timeout_ptr = STACK_ARG(5);

    HANDLE   handles[MAXIMUM_WAIT_OBJECTS];
    HANDLE   wake;
    uint32_t i;
    int apc;

    if (count == 0 || count > MAXIMUM_WAIT_OBJECTS || !handles_va) {
        g_eax = 0xC000000Du;             /* STATUS_INVALID_PARAMETER */
        return;
    }
    /* Room for the APC event beside them; WaitType 0 is WaitAll. */
    wake = count < MAXIMUM_WAIT_OBJECTS
         ? gapc_alert_event(wait_mode, alertable, timeout_ptr, wait_type == 0) : NULL;
    if ((apc = gapc_wait_enter(wait_mode, alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    for (i = 0; i < count; i++)
        handles[i] = bridge_resolve_handle(BRIDGE_MEM32(handles_va + i * 4));

    {
        static int logged;
        if (logged++ < 20) {
            fprintf(stderr, "  [KERNEL] NtWaitForMultipleObjectsEx: count=%u type=%u timeout=%s\n",
                    count, wait_type, timeout_ptr ? "finite" : "INFINITE");
            for (i = 0; i < count; i++)
                fprintf(stderr, "      [%u] token=0x%08X host=%p\n", i,
                        BRIDGE_MEM32(handles_va + i * 4), handles[i]);
            fflush(stderr);
        }
    }

    if (wake)
        g_eax = gapc_alertable_wait(handles, count, wake, timeout_ptr);
    else
        g_eax = (uint32_t)xbox_NtWaitForMultipleObjectsEx(
            count, handles, wait_type, (BOOLEAN)alertable,
            XBOX_TO_NATIVE(timeout_ptr));
    g_eax = gapc_wait_leave(g_eax, wait_mode, alertable);
}

/*
 * Takes an Xbox VA, so the native pointer has to be formed before the query --
 * an unbridged 0 return reads as PAGE_NOACCESS. Halo walks all 22 MB of its
 * physical memory map asserting every page is PAGE_READWRITE
 * (physical_memory_map.c:77), so a zero here stops startup on the first page.
 */
static void bridge_MmQueryAddressProtect(void)
{
    uint32_t address = STACK_ARG(0);

    g_eax = address ? (uint32_t)xbox_MmQueryAddressProtect(XBOX_TO_NATIVE(address))
                    : 0;
}

/* ── NtUserIoApcDispatcher (ordinal 232) ─────────────────── */
/*
 * The kernel side of XAPI's ReadFileEx/WriteFileEx. XAPI passes *this* as the
 * ApcRoutine to NtReadFile and puts the title's completion routine in
 * ApcContext, so the dispatcher's only job is to call it with Win32 argument
 * shape:
 *
 *   VOID CALLBACK Completion(DWORD dwErrorCode,
 *                            DWORD dwNumberOfBytesTransfered,
 *                            LPOVERLAPPED lpOverlapped)   // __stdcall, ret 12
 *
 * lpOverlapped is the IO_STATUS_BLOCK pointer: an NT OVERLAPPED begins with
 * Internal/InternalHigh, which is exactly a IO_STATUS_BLOCK, so the title's
 * OVERLAPPED and the block it handed to NtReadFile are the same address.
 * Halo's cache_files_windows completion relies on that -- it reads its own
 * field at lpOverlapped+0x10 and sets the flag the setup loop polls.
 */
/* Guest code a kernel call runs on the caller's own thread (an APC, an
 * inline DPC, a synchronize routine) writes the register globals the guest
 * function that made the call is still using. A callee that keeps the ABI
 * leaves ebx/esi/edi alone and pops its own arguments, but nothing checks
 * that, and the failure is intermittent: Darkwatch's loader resumed with an
 * APC's RDTSC value in esi and faulted (@ranzo312-cyber, #127). So each
 * such site puts them back, eax too unless the routine's result is the
 * call's own. */
/* ebp and g_seh_ebp too: generated code may skip republishing them after a
 * call, on the rule that a call leaves both as it found them (translator.py,
 * _narrow_ebp_publishes), and a callback's own return publishes its frame.
 * MM3's movie player came back from one with both 0 (--reg-verify,
 * 2026-11-24). */
typedef struct { uint32_t eax, ecx, edx, ebx, esi, edi, esp, ebp, seh_ebp; } CallbackRegs;

static void callback_regs_save(CallbackRegs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx;
    r->ebx = g_ebx; r->esi = g_esi; r->edi = g_edi; r->esp = g_esp;
    r->ebp = g_ebp; r->seh_ebp = g_seh_ebp;
}

static void callback_regs_restore(const CallbackRegs *r, int keep_eax)
{
    if (!keep_eax)
        g_eax = r->eax;
    g_ecx = r->ecx; g_edx = r->edx;
    g_ebx = r->ebx; g_esi = r->esi; g_edi = r->edi; g_esp = r->esp;
    g_ebp = r->ebp; g_seh_ebp = r->seh_ebp;
}

/* ── Guest APCs ─────────────────────────────────────────────────────────
 *
 * An APC runs on the thread it was queued to, and a user-mode one only when
 * that thread is in an alertable wait in user mode: KeDelayExecutionThread,
 * KeWaitFor*, NtWaitForSingleObjectEx, NtWaitForMultipleObjectsEx with
 * Alertable TRUE and WaitMode UserMode (XAPI's SleepEx, WaitFor*Ex and
 * the completion wait of ReadFileEx all ask for that). Every pending one
 * runs, in the order queued, and the wait returns STATUS_USER_APC without
 * waiting; XAPI's SleepEx turns that into WAIT_IO_COMPLETION and goes round
 * again on STATUS_ALERTED. A kernel-mode APC runs at once when queued to
 * the calling thread, else at that thread's next wait. [ReactOS
 * KiCheckAlertability / KiDeliverApc; Cxbx-Reloaded EmuKrnlKe.cpp
 * TestForAlertPending and EmuKrnlKi.cpp KiInsertQueueApc / KiExecuteApc,
 * ideas only (GPL); its NtQueueApcThread names Metal Slug 3 as the title
 * that needs it.]
 *
 * Before this: NtQueueApcThread and KeInsertQueueApc dropped the APC, and a
 * file request's completion routine ran inside NtReadFile, before the call
 * returned -- a title that marks a request pending after issuing it, then
 * waits alertably for the routine to clear the mark, waited for ever
 * (DR-147).
 *
 * Queues are per guest thread object (the KTHREAD stand-in, fs:[0x28]); a
 * thread that has none (a host thread calling in) is keyed by its host id
 * with the low bit set, which no object VA has. A thread blocked in an
 * alertable user-mode KeDelayExecutionThread (SleepEx(INFINITE, TRUE), the
 * usual APC worker) is woken by an APC queued from another thread through
 * an event of its own; an object wait sees such an APC when it next waits. */
#define GAPC_THREADS 64
#define GAPC_DEPTH   64
#define KAPC_APC_MODE   0x02u     /* nxdk xboxkrnl.h KAPC */
#define KAPC_INSERTED   0x03u
#define KAPC_THREAD     0x04u
#define KAPC_KERNEL_RT  0x10u
#define KAPC_RUNDOWN_RT 0x14u
#define KAPC_NORMAL_RT  0x18u
#define KAPC_NORMAL_CTX 0x1Cu
#define KAPC_SYSARG1    0x20u
#define KAPC_SYSARG2    0x24u
#ifndef STATUS_USER_APC
#define STATUS_USER_APC ((NTSTATUS)0x000000C0L)
#endif

recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

typedef struct { uint32_t routine, a1, a2, a3, kapc; } GuestApc;
typedef struct {
    uint32_t key;                     /* 0: free */
    uint32_t head[2], n[2];           /* [0] kernel mode, [1] user mode */
    GuestApc q[2][GAPC_DEPTH];
    HANDLE   wake;                    /* set at every insert */
} GapcThread;
static GapcThread s_gapc[GAPC_THREADS];
static volatile LONG s_gapc_lock, s_gapc_pending;

static void gapc_lock(void)
{
    while (InterlockedCompareExchange(&s_gapc_lock, 1, 0) != 0)
        SwitchToThread();
}

static void gapc_unlock(void) { InterlockedExchange(&s_gapc_lock, 0); }

static uint32_t gapc_self(void)
{
    return g_thread_obj_va ? g_thread_obj_va
                           : (((uint32_t)GetCurrentThreadId() << 1) | 1u);
}

/* A thread's queues, made on first use when create. Lock held. */
static GapcThread *gapc_find(uint32_t key, int create)
{
    GapcThread *fr = NULL;
    int i;

    for (i = 0; i < GAPC_THREADS; i++) {
        if (s_gapc[i].key == key)
            return &s_gapc[i];
        if (!s_gapc[i].key && !fr)
            fr = &s_gapc[i];
    }
    if (!create || !fr)
        return NULL;
    fr->key = key;
    fr->head[0] = fr->head[1] = fr->n[0] = fr->n[1] = 0;
    return fr;
}

/* The thread has ended: what was queued to it is dropped (an APC never
 * outlives its thread on the console either). */
static void gapc_forget(uint32_t key)
{
    GapcThread *t;

    if (!key)
        return;
    gapc_lock();
    t = gapc_find(key, 0);
    if (t) {
        InterlockedExchangeAdd(&s_gapc_pending, -(LONG)(t->n[0] + t->n[1]));
        t->key = 0;
        t->n[0] = t->n[1] = 0;
    }
    gapc_unlock();
}

static HANDLE gapc_wake_event(uint32_t key)
{
    GapcThread *t;
    HANDLE ev = NULL, made = NULL;

    gapc_lock();
    t = gapc_find(key, 1);
    if (t)
        ev = t->wake;
    gapc_unlock();
    if (ev || !t)
        return ev;
    made = CreateEventW(NULL, FALSE, FALSE, NULL);
    gapc_lock();
    t = gapc_find(key, 1);
    if (t && !t->wake) {
        t->wake = made;
        made = NULL;
    }
    ev = t ? t->wake : NULL;
    gapc_unlock();
    if (made)
        CloseHandle(made);
    return ev;
}

/* 1 when queued; 0 when that thread's queue is full or there is no room. */
static int gapc_insert(uint32_t key, int user, const GuestApc *a)
{
    GapcThread *t;
    HANDLE ev = NULL;
    int ok = 0;

    gapc_lock();
    t = gapc_find(key, 1);
    if (t && t->n[user] < GAPC_DEPTH) {
        t->q[user][(t->head[user] + t->n[user]) % GAPC_DEPTH] = *a;
        t->n[user]++;
        InterlockedIncrement(&s_gapc_pending);
        ev = t->wake;
        ok = 1;
    }
    gapc_unlock();
    if (ev)
        SetEvent(ev);
    if (!ok) {
        static int said;
        if (said++ < 4) {
            fprintf(stderr, "  [KERNEL] APC 0x%08X for thread 0x%08X dropped:"
                    " its queue is full\n", a->routine, key);
            fflush(stderr);
        }
    }
    return ok;
}

static int gapc_pop(uint32_t key, int user, GuestApc *out)
{
    GapcThread *t;
    int got = 0;

    if (InterlockedCompareExchange(&s_gapc_pending, 0, 0) == 0)
        return 0;
    gapc_lock();
    t = gapc_find(key, 0);
    if (t && t->n[user]) {
        *out = t->q[user][t->head[user]];
        t->head[user] = (t->head[user] + 1) % GAPC_DEPTH;
        t->n[user]--;
        InterlockedDecrement(&s_gapc_pending);
        got = 1;
        /* The KAPC leaves the queue before its routines run, so one may
         * insert it again from them. */
        if (out->kapc)
            BRIDGE_MEM8(out->kapc + KAPC_INSERTED) = 0;
    }
    gapc_unlock();
    return got;
}

/* A guest routine (or a kernel export's thunk, as XAPI's ReadFileEx passes
 * NtUserIoApcDispatcher) called stdcall with n arguments on this thread's
 * stack; the registers the caller's code holds are put back after. */
static void gapc_call(uint32_t routine, int n, const uint32_t *args)
{
    recomp_func_t fn = recomp_lookup(routine);
    CallbackRegs saved;
    int i;

    if (!fn) fn = recomp_lookup_manual(routine);
    if (!fn) fn = recomp_lookup_kernel(routine);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] APC routine 0x%08X not in dispatch\n", routine);
        fflush(stderr);
        return;
    }
    callback_regs_save(&saved);
    for (i = n; i-- > 0; ) {
        g_esp -= 4; BRIDGE_MEM32(g_esp) = args[i];
    }
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;    /* return address */
    fn();
    callback_regs_restore(&saved, 0);
}

static void gapc_run(const GuestApc *a)
{
    if (a->kapc) {
        /* KernelRoutine(Apc, &NormalRoutine, &NormalContext, &SystemArgument1,
         * &SystemArgument2), which may change any of them, then
         * NormalRoutine(NormalContext, SystemArgument1, SystemArgument2). */
        uint32_t k = a->kapc, kr = BRIDGE_MEM32(k + KAPC_KERNEL_RT), nr;
        if (kr) {
            uint32_t args[5] = { k, k + KAPC_NORMAL_RT, k + KAPC_NORMAL_CTX,
                                 k + KAPC_SYSARG1, k + KAPC_SYSARG2 };
            gapc_call(kr, 5, args);
        }
        nr = BRIDGE_MEM32(k + KAPC_NORMAL_RT);
        if (nr) {
            uint32_t args[3] = { BRIDGE_MEM32(k + KAPC_NORMAL_CTX),
                                 BRIDGE_MEM32(k + KAPC_SYSARG1),
                                 BRIDGE_MEM32(k + KAPC_SYSARG2) };
            gapc_call(nr, 3, args);
        }
    } else {
        uint32_t args[3] = { a->a1, a->a2, a->a3 };
        gapc_call(a->routine, 3, args);
    }
}

/* Every APC of that mode pending for this thread; how many ran. */
static int gapc_deliver(int user)
{
    uint32_t key = gapc_self();
    GuestApc a;
    int n = 0;

    while (gapc_pop(key, user, &a)) {
        gapc_run(&a);
        n++;
    }
    return n;
}

/* At a wait's start: kernel APCs, then, for an alertable user-mode wait,
 * the user ones. STATUS_USER_APC when any of those ran (the wait is not
 * made), else -1. */
static int gapc_wait_enter(uint32_t wait_mode, uint32_t alertable)
{
    if (InterlockedCompareExchange(&s_gapc_pending, 0, 0) == 0)
        return -1;
    gapc_deliver(0);
    if ((alertable & 0xFFu) && (wait_mode & 0xFFu) == UserMode && gapc_deliver(1))
        return (int)STATUS_USER_APC;
    return -1;
}

/* After a wait the host ended as alerted: an APC queued meanwhile. */
static uint32_t gapc_wait_leave(uint32_t status, uint32_t wait_mode, uint32_t alertable)
{
    if (status == (uint32_t)STATUS_ALERTED && (alertable & 0xFFu)
            && (wait_mode & 0xFFu) == UserMode && gapc_deliver(1))
        return (uint32_t)STATUS_USER_APC;
    return status;
}

/* An object wait that is alertable, in user mode and may block (L212 of the
 * 2026-12-13 sweep; Xrecomp f143e54f, MIT, the idea): the thread's APC
 * event, reset, for the wait to take beside its objects, so that an APC
 * queued from another thread ends it (STATUS_USER_APC) as on the console,
 * where KiInsertQueueApc unwaits an alertable user-mode waiter
 * [ReactOS KiInsertQueueApc / KiUnwaitThread, idea only]. Only
 * KeDelayExecutionThread had this; an object wait saw such an APC only at
 * its next wait. Reset before the caller looks at the queue: an APC
 * queued after the look sets it again. NULL -- no event -- for a wait for
 * all (it ends on no single signal), a zero timeout, and on the one guest
 * CPU or a time-warped clock, as for the delay. */
static HANDLE gapc_alert_event(uint32_t wait_mode, uint32_t alertable,
                               uint32_t timeout_ptr, int all)
{
    HANDLE wake;

    if (!(alertable & 0xFFu) || (wait_mode & 0xFFu) != UserMode || all)
        return NULL;
    if (timeout_ptr && !(BRIDGE_MEM32(timeout_ptr) | BRIDGE_MEM32(timeout_ptr + 4)))
        return NULL;
    if (xbox_CpuOne() || xbox_TimeWarpOn())
        return NULL;
    wake = gapc_wake_event(gapc_self());
    if (wake)
        ResetEvent(wake);
    return wake;
}

/* Wait for any of n host objects or the APC event. The objects' own result
 * (STATUS_WAIT_0 + i, abandoned, timeout); STATUS_USER_APC when the event
 * ended it and an APC ran. A wake with nothing queued (the APC was taken
 * by a wait between) waits again. */
static uint32_t gapc_alertable_wait(const HANDLE *h, uint32_t n, HANDLE wake,
                                    uint32_t timeout_ptr)
{
    HANDLE all[MAXIMUM_WAIT_OBJECTS];
    uint32_t st, i;

    for (i = 0; i < n; i++)
        all[i] = h[i];
    all[n] = wake;
    for (;;) {
        st = (uint32_t)xbox_NtWaitForMultipleObjectsEx(
            n + 1, all, 1 /* WaitAny */, TRUE, XBOX_TO_NATIVE(timeout_ptr));
        if (st != n)
            return gapc_wait_leave(st, UserMode, 1);
        if (gapc_deliver(1))
            return (uint32_t)STATUS_USER_APC;
        ResetEvent(wake);
        if (gapc_deliver(1))
            return (uint32_t)STATUS_USER_APC;
    }
}

/* A file request's ApcRoutine(ApcContext, IoStatusBlock, 0), queued to the
 * thread that made the request. */
static void gapc_queue_io(uint32_t routine, uint32_t context, uint32_t iostatus)
{
    GuestApc a = { routine, context, iostatus, 0, 0 };
    gapc_insert(gapc_self(), 1, &a);
}

static void bridge_NtUserIoApcDispatcher(void)
{
    uint32_t apc_context = STACK_ARG(0);
    uint32_t iostatus    = STACK_ARG(1);
    uint32_t status      = iostatus ? BRIDGE_MEM32(iostatus) : 0;
    uint32_t information = iostatus ? BRIDGE_MEM32(iostatus + 4) : 0;
    recomp_func_t fn;

    fn = recomp_lookup(apc_context);
    if (!fn) fn = recomp_lookup_manual(apc_context);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] NtUserIoApcDispatcher: completion routine "
                "0x%08X not in dispatch\n", apc_context);
        fflush(stderr);
        g_eax = 0;
        return;
    }

    /* __stdcall, right-to-left. The callee's `ret 12` consumes the dummy
     * return address and all three arguments, so g_esp needs no fixup here. */
    CallbackRegs saved;
    callback_regs_save(&saved);
    g_esp -= 4; BRIDGE_MEM32(g_esp) = iostatus;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = information;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = (status == 0) ? 0 : status;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    fn();
    callback_regs_restore(&saved, 0);

    g_eax = 0;
}

/* ── KeDelayExecutionThread (ordinal 99) ─────────────────── */
/* Unbridged this returned instantly, turning every "sleep and retry" in the
 * title into a hot spin. Halo's cache-partition setup retries this way. */
static void bridge_KeDelayExecutionThread(void)
{
    uint32_t wait_mode    = STACK_ARG(0);
    uint32_t alertable    = STACK_ARG(1);
    uint32_t interval_ptr = STACK_ARG(2);
    int user = (alertable & 0xFFu) && (wait_mode & 0xFFu) == UserMode;
    HANDLE wake = NULL;
    int apc;

    /* An alertable user-mode delay (SleepEx(ms, TRUE)) waits on its thread's
     * APC event, so an APC queued from another thread ends it early. Its
     * reset comes before the queue is looked at: an APC queued after the
     * look sets it again. Not on the one guest CPU or a time-warped clock,
     * whose delays the scheduler and the guest clock keep (kernel_cpu.c,
     * host_time.h); there an APC from elsewhere waits for the next wait. */
    if (user && interval_ptr && (BRIDGE_MEM32(interval_ptr) | BRIDGE_MEM32(interval_ptr + 4))
            && !xbox_CpuOne() && !xbox_TimeWarpOn()
            && (wake = gapc_wake_event(gapc_self())) != NULL)
        ResetEvent(wake);
    if ((apc = gapc_wait_enter(wait_mode, alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    if (wake) {
        uint32_t st = (uint32_t)xbox_NtWaitForSingleObjectEx(
            wake, UserMode, TRUE, XBOX_TO_NATIVE(interval_ptr));
        if (st == (uint32_t)STATUS_TIMEOUT)
            g_eax = 0;                       /* the delay ran its length */
        else if (st == 0)                    /* woken: an APC was queued */
            g_eax = gapc_deliver(1) ? (uint32_t)STATUS_USER_APC : 0;
        else
            g_eax = gapc_wait_leave(st, wait_mode, alertable);
        return;
    }
    g_eax = (uint32_t)xbox_KeDelayExecutionThread(
        (KPROCESSOR_MODE)wait_mode, (BOOLEAN)alertable,
        XBOX_TO_NATIVE(interval_ptr));
    g_eax = gapc_wait_leave(g_eax, wait_mode, alertable);
}

/* ── KeBugCheck (ordinal 95) / KeBugCheckEx (96) ─────────── */
/*
 * The title asking the kernel to die. Unbridged this returned 0 and execution
 * carried on into whatever the bug check was there to prevent, so the real
 * failure surfaced later somewhere unrelated. Report the code and stop
 * pretending the call succeeded.
 */
static void bridge_KeBugCheck(void)
{
    fprintf(stderr, "  [KERNEL] *** KeBugCheck: code=0x%08X ***\n",
            STACK_ARG(0));
    fflush(stderr);
    g_eax = 0;
}

static void bridge_KeBugCheckEx(void)
{
    fprintf(stderr, "  [KERNEL] *** KeBugCheckEx: code=0x%08X "
            "(0x%08X, 0x%08X, 0x%08X, 0x%08X) ***\n",
            STACK_ARG(0), STACK_ARG(1), STACK_ARG(2),
            STACK_ARG(3), STACK_ARG(4));
    fflush(stderr);
    g_eax = 0;
}

/* ── NtYieldExecution (ordinal 238) ──────────────────────── */
static void bridge_NtYieldExecution(void)
{
    g_eax = (uint32_t)xbox_NtYieldExecution();
}

/* ── MmGetPhysicalAddress (ordinal 173) ──────────────────── */
static void bridge_MmGetPhysicalAddress(void)
{
    uint32_t addr = STACK_ARG(0);
    /* Calls the same xbox_* the thunk table exposes, so there is one
     * implementation rather than two that have to be kept in agreement.
     * Note this bridge itself is not covered by any test: bridge functions
     * are static and driven by guest CPU state, and nothing in tests/ can
     * reach them. */
    g_eax = (uint32_t)xbox_MmGetPhysicalAddress((PVOID)(uintptr_t)addr);
}

/* ── MmSetAddressProtect (ordinal 182) ───────────────────── */
static void bridge_MmSetAddressProtect(void)
{
    uint32_t addr = STACK_ARG(0);
    uint32_t size = STACK_ARG(1);
    uint32_t prot = STACK_ARG(2);

    xbox_MmSetAddressProtect(XBOX_TO_NATIVE(addr), size, prot);
    xbox_HeapNoteProtect(addr, size, prot);
    g_eax = 0;
}

/* ── AvSetDisplayMode (ordinal 3) ────────────────────────── */
static void bridge_AvSetDisplayMode(void)
{
    uint32_t addr = STACK_ARG(0);
    uint32_t step = STACK_ARG(1);
    uint32_t mode = STACK_ARG(2);
    uint32_t format = STACK_ARG(3);
    uint32_t pitch = STACK_ARG(4);
    uint32_t fb = STACK_ARG(5);

    /* The framebuffer the display is meant to scan out, and the format it is
     * in. This is the only place the address is stated: the title never writes
     * PCRTC_START itself, so without this there is nothing that says where the
     * guest believes its picture is. */
    fprintf(stderr, "  [AV] SetDisplayMode mode=0x%08X format=0x%08X"
                    " pitch=%u fb=0x%08X\n", mode, format, pitch, fb);
    fflush(stderr);

    {
        /* Point the framebuffer window at whatever the title just set, and
         * start it on the first display mode -- before that there is nothing
         * to show and no pitch to interpret it with. */
        extern void xbox_FramebufferWindowSet(uint32_t, uint32_t);
        extern void xbox_FramebufferWindowStart(void);
        uint32_t fb_va = fb;

        /* AvSetDisplayMode reports the scanout address the way the CRTC wants
         * it -- a physical address. The window has to read it the way the CPU
         * sees it. Where the title allocated says which: a framebuffer from
         * MmAllocateContiguousMemory lives in the window at XBOX_CONTIG_BASE,
         * so physical P is visible at XBOX_CONTIG_BASE + P. Reading P
         * directly lands in the loaded image instead, which is why the window
         * showed black while the executor was clearing and rasterising
         * correctly a few megabytes away. */
        if (fb_va && fb_va < XBOX_CONTIG_SIZE)
            fb_va = XBOX_CONTIG_BASE + fb_va;

        xbox_FramebufferWindowSet(fb_va, pitch);
        xbox_FramebufferWindowStart();

        /* Record the resolved address, not the physical one the title passed.
         * Every reader of this wants to read guest memory with it, and the
         * physical form lands in the loaded image -- so the checksum probe
         * reported an unchanging zero while the title was drawing correctly a
         * few megabytes away, and so did every dump that asked for "the"
         * framebuffer. Resolving once here is the fix; resolving in each
         * caller is how there came to be two of them disagreeing. */
        xbox_SetDisplayFramebuffer(fb_va, pitch);
        /* After the address and pitch, so a walker that sees the new
         * generation also sees the new mode (present_pick, N8). */
        xbox_DisplayModeBump();
    }
    xbox_AvSetDisplayMode(XBOX_TO_NATIVE(addr), step, mode, format, pitch, fb);
    g_eax = 0;
}

/* ── PsTerminateSystemThread (ordinal 258) ───────────────
 * VOID PsTerminateSystemThread(NTSTATUS ExitStatus)
 *
 * On real Xbox, this terminates the calling thread (never returns).
 * In our recompiled version, threads run synchronously, so we just
 * return. The caller (sub_001D1818) handles this gracefully.
 */
static void bridge_PsTerminateSystemThread(void)
{
    uint32_t exit_status = STACK_ARG(0);

    fprintf(stderr, "  [KERNEL] PsTerminateSystemThread: status=0x%08X%s\n",
            exit_status, g_is_spawned_thread ? " (worker)" : " (main)");
    fflush(stderr);

    g_eax = exit_status;

    /*
     * This does not return on hardware. Returning was survivable while every
     * thread ran on the host's main thread, but a spawned worker that returns
     * here falls off the end of its start routine and into whatever bytes
     * follow -- Halo's input worker landed on an int 3, and the resulting
     * breakpoint took down the whole process while the main thread was still
     * inside input_initialize.
     *
     * The main thread still returns: it is the host's thread and unwinding
     * back to main() is how the process shuts down cleanly.
     */
    if (g_is_spawned_thread) {
        /* The normal exit for a worker, and therefore the one that has to
         * return the stack -- ExitThread never comes back to bridge_thread_main
         * to do it. */
        xbox_FreeThreadStack(g_thread_stack_top);
        g_thread_stack_top = 0;
        worker_end(exit_status);
        ExitThread(exit_status);
    }
}

/* ── HalReadSMCTrayState (ordinal 47) ─────────────────────
 * VOID HalReadSMCTrayState(PDWORD TrayState, PDWORD TrayStateChangeCount)
 *
 * Returns DVD tray state. 0x10 = no disc, 0x14 = tray closed with disc.
 */
static void bridge_HalReadSMCTrayState(void)
{
    uint32_t state_ptr = STACK_ARG(0);
    uint32_t count_ptr = STACK_ARG(1);

    if (state_ptr) BRIDGE_MEM32(state_ptr) = 0x10;  /* No disc */
    if (count_ptr) BRIDGE_MEM32(count_ptr) = 0;
    g_eax = 0;
}

/* -- KeInsertQueueDpc (ordinal 119) ------------------------
 * BOOLEAN KeInsertQueueDpc(PKDPC Dpc, PVOID SystemArgument1,
 *                          PVOID SystemArgument2)
 *
 * Unbridged this returned 0, which reads to a driver as "already queued" and
 * means the deferred routine never runs. That is not a small loss: an
 * interrupt service routine is expected to do almost nothing except mask the
 * source and queue a DPC, so with this missing every driver that follows the
 * normal pattern acknowledges its interrupt and then does none of the work.
 * Half-Life 2's USB stack does exactly that -- its ISR masks the master
 * interrupt enable and queues here, and the enumeration it should have started
 * lives entirely in the deferred routine.
 *
 * ponytail: runs the routine inline rather than queueing it. A real DPC runs
 * at DISPATCH_LEVEL shortly after the ISR returns, and this runs it before the
 * ISR returns, on whichever thread queued it. That ordering difference has not
 * mattered for anything here yet; when it does, the upgrade is a real queue
 * drained by the thread that lowered IRQL, not a second call site.
 */
static void kernel_ptimer_time_for_dpc(void);

/* Run a DPC's deferred routine on the calling thread.
 *
 * VOID DeferredRoutine(PKDPC, PVOID Context, PVOID Arg1, PVOID Arg2),
 * __stdcall: its `ret 16` consumes the dummy return address and all four
 * arguments, so g_esp needs no fixup afterwards. The caller must already have
 * a guest stack -- true on a guest thread, and true on a host thread that has
 * taken a worker slice.
 *
 * Returns 1 if the routine was found and called.
 */
static int kernel_run_dpc(uint32_t dpc_va, uint32_t arg1, uint32_t arg2,
                          int prof_kind)
{
    uint32_t routine, context;
    recomp_func_t fn;

    kernel_ptimer_time_for_dpc();

    if (!dpc_va)
        return 0;
    routine = BRIDGE_MEM32(dpc_va + 12);
    context = BRIDGE_MEM32(dpc_va + 16);
    if (!routine)
        return 0;

    fn = recomp_lookup(routine);
    if (!fn) fn = recomp_lookup_manual(routine);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] DPC routine 0x%08X not in dispatch\n",
                routine);
        fflush(stderr);
        return 0;
    }

    BRIDGE_MEM32(dpc_va + 20) = arg1;
    BRIDGE_MEM32(dpc_va + 24) = arg2;

    CallbackRegs saved;
    callback_regs_save(&saved);
    g_esp -= 4; BRIDGE_MEM32(g_esp) = arg2;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = arg1;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = dpc_va;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    /* KPRCB.DpcRoutineActive, fs:[0x58]: non-zero while the processor runs
     * a DPC. D3D and DirectSound branch on it (0x2F3FA9 and the
     * KeSaveFloatingPointState pairs in Burnout 3). Written on the running
     * thread's own TIB and put back after, so a DPC drained on a thread that
     * was already in one leaves it set. */
    {
        volatile uint8_t *active = g_fs_base
            ? (volatile uint8_t *)XBOX_TO_NATIVE(g_fs_base + XBOX_TIB_DPC_ACTIVE)
            : NULL;
        uint8_t was = active ? *active : 0;

        if (xbox_ProfOn()) {
            /* Begin before the raise: the gate wait inside it is the routine's. */
            void *prev = xbox_ProfBegin(prof_kind, routine);
            int _irql = xbox_IrqlEnterInterrupt(2);
            long long t0 = xbox_ProfNowUs();
            if (active) *active = 1;
            fn();
            if (active) *active = was;
            xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
            xbox_IrqlLeaveInterrupt(_irql);
            callback_regs_restore(&saved, 0);
            return 1;
        }
        {
            int _irql = xbox_IrqlEnterInterrupt(2);
            if (active) *active = 1;
            fn();
            if (active) *active = was;
            xbox_IrqlLeaveInterrupt(_irql);
        }
    }
    /* The caller gets its registers back, esp included: the routine is
     * stdcall and pops its own arguments, and what it leaves in eax, ecx and
     * edx is not the caller's (upstream 117a6498). */
    callback_regs_restore(&saved, 0);
    return 1;
}

/* ── D3D software methods ─────────────────────────────────────
 * NO_OPERATION with a nonzero parameter is a software method: the NV2A stops
 * and raises its PGRAPH interrupt, and XDK D3D's service routine passes the
 * parameter to its dispatcher (the method is param & 0x1F). The swap (1) is
 * the executor's own (flip pacing, nv2a_pb_exec.c). The others -- a callback
 * the title inserted (D3DDevice_InsertCallback), an event to set -- ran
 * nowhere. Double-S.T.E.A.L 2 re-points the exit jumps of its index blocks
 * from such a callback just before the GPU reaches their next use; without it
 * the walk took a stale exit back to the last use and looped.
 *
 * The title names its dispatcher and the object it is called on (thiscall,
 * the parameter on the stack); the executor calls it here, on its own thread
 * with a worker stack, at DISPATCH_LEVEL under the gate as the DPC would, and
 * the walk waits for it as the GPU waits for the interrupt to be serviced.
 *
 * XDK 4134 (Wreckless, 2002) encodes them differently: the parameter is the
 * method itself (1 an immediate swap, 2 a swap at the next vblank, 5 set an
 * event, 6 and 7 a callback, 8 and 9 register writes), its data was sent
 * just before as SET_ZSTENCIL_CLEAR_VALUE (PGRAPH 0x1A88) and a second word,
 * where there is one, as SET_COLOR_CLEAR_VALUE (0x186C). The dispatcher takes
 * (method, data) and reads the second word from the register itself, and its
 * swap is real work: it points the CRTC at the new front buffer and moves
 * the device's frame counts. Its object is in the device the title allocates,
 * so it is named as a pointer and an offset. */
static uint32_t s_swm_fn, s_swm_this, s_swm_this_ptr;
static int s_swm_abi;
static volatile LONG s_swm_count;
void xbox_Nv2aSoftwareMethodBegin(void);   /* xbox_memory_layout.c: the kick ack */
void xbox_Nv2aSoftwareMethodEnd(void);

void xbox_Nv2aSetSoftwareMethodHandler(uint32_t fn_va, uint32_t this_va)
{
    s_swm_fn = fn_va;
    s_swm_this = this_va;
    s_swm_this_ptr = 0;
    s_swm_abi = 0;
}

void xbox_Nv2aSetSoftwareMethodHandler4134(uint32_t fn_va, uint32_t this_ptr_va,
                                           uint32_t this_off)
{
    s_swm_fn = fn_va;
    s_swm_this_ptr = this_ptr_va;
    s_swm_this = this_off;
    s_swm_abi = 4134;
}

int xbox_Nv2aSoftwareMethodAbi(void)
{
    return s_swm_abi;
}

void xbox_Nv2aSoftwareMethod(uint32_t param)
{
    xbox_Nv2aSoftwareMethodData(param, 0, 0);
}

static void swm_run(uint32_t param, uint32_t data, uint32_t data2);

/* tools/nvr_replay: a software method's effect replayed from a frame
 * capture in place of the title's dispatcher (which a replay doesn't have). */
void (*xbox_Nv2aSoftwareMethodReplay)(uint32_t param);

void xbox_Nv2aSoftwareMethodData(uint32_t param, uint32_t data, uint32_t data2)
{
    if (xbox_Nv2aSoftwareMethodReplay) {
        xbox_Nv2aSoftwareMethodReplay(param);
        return;
    }
    swm_run(param, data, data2);
    /* RECOMP_NVR_CAPTURE: the memory the dispatcher wrote, which the rest of
     * the walk reads (Wreckless's method 3 patches the push buffer). */
    nvr_capture_swm(param);
}

static void swm_run(uint32_t param, uint32_t data, uint32_t data2)
{
    static XBOX_THREAD_LOCAL int slot = -2;
    recomp_func_t fn;
    uint32_t self = s_swm_this;
    LONG n;

    if (!s_swm_fn || !param)
        return;
    if (s_swm_abi == 4134) {
        uint32_t dev = BRIDGE_MEM32(s_swm_this_ptr);
        if (!dev)
            return;
        self = dev + s_swm_this;
        /* What the PGRAPH registers hold once the GPU took the two clear
         * values; the dispatcher reads the second word there. */
        BRIDGE_MEM32(0xFD401A88u) = data;
        BRIDGE_MEM32(0xFD40186Cu) = data2;
    } else if ((param & 0x1Fu) == 1u) {
        return;
    }
    fn = recomp_lookup(s_swm_fn);
    if (!fn) fn = recomp_lookup_manual(s_swm_fn);
    if (!fn)
        return;
    if (slot == -2) {
        uint32_t tib = 0;
        slot = xbox_worker_stack_alloc();
        if (slot >= 0)
            tib = xbox_AllocThreadTib();
        if (slot < 0 || !tib) {
            fprintf(stderr, "  [GPU] software methods: no worker stack or TIB for"
                            " the executor; not run\n");
            fflush(stderr);
            slot = -1;
            return;
        }
        g_fs_base = tib;
    }
    if (slot < 0)
        return;
    n = InterlockedIncrement(&s_swm_count);
    if (s_swm_abi == 4134) {
        /* The first few of each method: 9 (register writes) alone would
         * fill the first eight. */
        static volatile LONG per[32];
        if (InterlockedIncrement(&per[param & 31u]) <= 3)
            n = 1;
        else
            n = 9;
    }
    if (n <= 8) {
        if (s_swm_abi == 4134)
            fprintf(stderr, "  [GPU] software method %u (data 0x%08X 0x%08X) -> the"
                            " title's dispatcher 0x%08X\n", param, data, data2, s_swm_fn);
        else
            fprintf(stderr, "  [GPU] software method %u (0x%08X) -> the title's"
                            " dispatcher 0x%08X\n", param & 0x1Fu, param, s_swm_fn);
        fflush(stderr);
    }
    g_esp = XBOX_WORKER_STACK_TOP(slot);
    if (s_swm_abi == 4134) {
        g_esp -= 4; BRIDGE_MEM32(g_esp) = data;
    }
    g_esp -= 4; BRIDGE_MEM32(g_esp) = param;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;         /* return address */
    g_ecx = self;
    xbox_Nv2aSoftwareMethodBegin();
    { int _irql = xbox_IrqlEnterInterrupt(2); fn(); xbox_IrqlLeaveInterrupt(_irql); }
    xbox_Nv2aSoftwareMethodEnd();
}

/* -- KeSynchronizeExecution (ordinal 153) ------------------
 * BOOLEAN KeSynchronizeExecution(PKINTERRUPT Interrupt,
 *                                PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
 *                                PVOID SynchronizeContext)
 *
 * Runs a routine while holding the interrupt's spinlock at the ISR's IRQL,
 * which is how a driver touches its hardware from anywhere that is not the
 * ISR without racing the ISR. Unbridged it returned 0 and the routine never
 * ran -- the same failure as an unqueued DPC, and just as quiet: the driver
 * asks for exclusive access, is told it did not get it, and skips the work.
 *
 * The lock is the one-CPU gate the device models deliver ISRs under (one
 * for all interrupts, not the interrupt object's own).
 */
static void bridge_KeSynchronizeExecution(void)
{
    uint32_t kint    = STACK_ARG(0);
    uint32_t routine = STACK_ARG(1);
    uint32_t context = STACK_ARG(2);
    recomp_func_t fn;

    fn = routine ? recomp_lookup(routine) : NULL;
    if (!fn && routine) fn = recomp_lookup_manual(routine);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] KeSynchronizeExecution: routine 0x%08X "
                        "not in dispatch\n", routine);
        fflush(stderr);
        g_eax = 0;
        return;
    }

    /* BOOLEAN SynchronizeRoutine(PVOID Context), __stdcall. Its `ret 4` takes
     * the dummy return address and the argument, so g_esp needs no fixup. */
    CallbackRegs saved;
    callback_regs_save(&saved);
    g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    /* The ISR's exclusion: the APU and OHCI models and the vblank deliver
     * their ISRs holding the one-CPU gate when it is free and post them to
     * its holder when it is not (xbox_IrqPost), so holding it here keeps the
     * routine and those ISRs apart, as the interrupt's spinlock at DIRQL
     * does. The leave is a safe point: what was posted meanwhile runs there,
     * with the routine's result in g_eax saved around it. */
    if (xbox_ProfOn()) {
        void *prev = xbox_ProfBegin(XBOX_PROF_SYNC, routine);
        long long t0;
        xbox_DispatchGateEnter();
        t0 = xbox_ProfNowUs();
        fn();
        xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
        xbox_DispatchGateLeave();
        return;
    }
    xbox_DispatchGateEnter();
    if (xbox_CpuOne()) {
        /* At the routine's level, as the interrupt's spinlock raises it: on
         * the one CPU no line at or below it runs inside (rtaranu 626d08bb). */
        int irql = xbox_IrqlEnterInterrupt(xbox_InterruptIrql(kint));
        fn();
        xbox_IrqlLeaveInterrupt(irql);
    } else {
        fn();
    }
    xbox_DispatchGateLeave();
    /* g_eax is whatever the routine returned, which is this call's result. */
    callback_regs_restore(&saved, 1);
}

/* -- KeRemoveQueueDpc (ordinal 137) ------------------------
 * BOOLEAN KeRemoveQueueDpc(PKDPC Dpc)
 *
 * Cancels a queued DPC, returning whether it was still in the queue. DPCs run
 * inline here (see KeInsertQueueDpc), so by the time anyone can call this the
 * routine has already run and there is nothing to cancel. FALSE is both the
 * honest answer and the one that keeps a caller's bookkeeping right.
 */
static void bridge_KeRemoveQueueDpc(void);   /* defined with the queue */

/* The pending DPC queue.
 *
 * These used to run inline, on whichever thread queued them, before the caller
 * returned. That is not what a DPC is: an interrupt service routine masks its
 * source and queues, and the deferred routine runs afterwards at DISPATCH_LEVEL
 * -- after the ISR has returned. Running it inline inverts that, so a routine
 * that re-enables interrupts does it while the ISR that masked them is still on
 * the stack, and a driver's state machine re-enters itself from inside its own
 * interrupt.
 *
 * Queued properly now, and drained by the timer thread, which is the one thread
 * here that already has a guest stack and a TIB and runs nothing else urgent.
 *
 * ponytail: one queue, no IRQL, no per-processor list, and a DPC queued from a
 * DPC runs on the next drain rather than immediately. Nothing here depends on
 * DPC ordering beyond "after the ISR".
 */
#define XBOX_MAX_PENDING_DPC 64
typedef struct { uint32_t dpc, arg1, arg2; uint64_t t_ns; } PendingDpc;
static PendingDpc g_dpc_queue[XBOX_MAX_PENDING_DPC];
static volatile LONG g_dpc_head, g_dpc_tail;

/* RECOMP_DEBUG=dpc_stats: queue-to-run latency, and where DPCs ran. A
 * histogram, 1 us buckets to 1 ms, then 100 us to ~100 ms; read with the
 * [IRQ] summary and at exit. */
#define DPC_HIST_FINE 1000
#define DPC_HIST_N    (DPC_HIST_FINE + 990)
static int s_dpc_stats = -1;
static volatile LONG s_dpc_hist[DPC_HIST_N];
static volatile LONG s_dpc_max_us, s_dpc_kicks;
/* Set on the timer thread: it drains on its own pass, and its releases
 * (the vblank's delivery) wake nobody. */
static XBOX_THREAD_LOCAL int t_dpc_timer_thread;

static void kernel_dpc_report(void);

static int dpc_stats_on(void)
{
    if (s_dpc_stats < 0) {
        s_dpc_stats = recomp_env_on(RENV_DPC_STATS);
        if (s_dpc_stats)
            atexit(kernel_dpc_report);
    }
    return s_dpc_stats;
}

static void dpc_stats_ran(uint64_t t_ns)
{
    uint64_t us = (xbox_HostNowNs() - t_ns) / 1000u;
    LONG cur;
    long b = us < DPC_HIST_FINE ? (long)us
           : DPC_HIST_FINE + (long)((us - DPC_HIST_FINE) / 100u);

    if (b >= DPC_HIST_N)
        b = DPC_HIST_N - 1;
    InterlockedIncrement(&s_dpc_hist[b]);
    while ((LONG)us > (cur = s_dpc_max_us))
        if (InterlockedCompareExchange(&s_dpc_max_us, (LONG)us, cur) == cur)
            break;
}

static long dpc_hist_us(long b)
{
    return b < DPC_HIST_FINE ? b : DPC_HIST_FINE + (b - DPC_HIST_FINE) * 100;
}

/* Cumulative over the run. */
static void kernel_dpc_report(void)
{
    long long n = 0, acc = 0;
    long p50 = -1, p99 = -1, p999 = -1, b;

    if (s_dpc_stats <= 0)
        return;
    for (b = 0; b < DPC_HIST_N; b++)
        n += s_dpc_hist[b];
    if (!n)
        return;
    for (b = 0; b < DPC_HIST_N; b++) {
        acc += s_dpc_hist[b];
        if (p50 < 0 && acc * 2 >= n) p50 = dpc_hist_us(b);
        if (p99 < 0 && acc * 100 >= n * 99) p99 = dpc_hist_us(b);
        if (p999 < 0 && acc * 1000 >= n * 999) p999 = dpc_hist_us(b);
    }
    fprintf(stderr, "  [DPC] %lld run, queue to run p50 %ld us, p99 %ld us,"
            " p99.9 %ld us, max %ld us; timer-thread wakes %ld (%s)\n",
            n, p50, p99, p999,
            (long)s_dpc_max_us, (long)s_dpc_kicks,
            xbox_DpcPromptOn() ? "dpc_prompt" : "dpc_prompt=0");
    fflush(stderr);
}

/* The queue is fed from several host threads at once -- the USB and APU
 * controller threads raise interrupts whose ISRs queue DPCs, and the title
 * queues its own -- and was an unlocked ring: two inserts could take the same
 * slot and one DPC was lost. A lost USB DPC is a done queue the driver never
 * acknowledges; the controller then completes nothing more and the pad goes
 * dead mid-game, which is what it did.
 *
 * And a DPC already queued is not queued twice: the kernel keeps an Inserted
 * flag in the KDPC (+2) and KeInsertQueueDpc returns FALSE while it is set.
 * Running a driver's DPC twice for one interrupt makes it walk a done list it
 * has already consumed. */
static CRITICAL_SECTION g_dpc_lock;
static INIT_ONCE g_dpc_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK dpc_lock_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_dpc_lock);
    return TRUE;
}

static void dpc_lock(void)
{
    InitOnceExecuteOnce(&g_dpc_lock_once, dpc_lock_init, NULL, NULL);
    EnterCriticalSection(&g_dpc_lock);
}

static int kernel_dpc_pending(void);
static void kernel_dpc_kick(void);

/* The hang report's line: what waits in the queue, and for how long when
 * dpc_stats is on. A DPC that waits here with the gate free is one no point
 * reached. Read without the lock: the other threads may be stuck in it. */
static void kernel_dpc_note(void)
{
    LONG h = g_dpc_head, t = g_dpc_tail, i;
    uint64_t now = xbox_HostNowNs();

    xbox_crash_printf("  DPC queue: %ld waiting",
                      (long)((t - h + XBOX_MAX_PENDING_DPC) % XBOX_MAX_PENDING_DPC));
    for (i = h; i != t; i = (i + 1) % XBOX_MAX_PENDING_DPC) {
        uint32_t d = g_dpc_queue[i].dpc;
        xbox_crash_printf(" %08X", d ? BRIDGE_MEM32(d + 12) : 0);
        if (g_dpc_queue[i].t_ns)
            xbox_crash_printf("(%.1f ms)",
                              (double)(now - g_dpc_queue[i].t_ns) / 1e6);
    }
    xbox_crash_printf("; gate holder tid %lu\n", xbox_DispatchGateOwner());
}

static void kernel_dpc_hooks_once(void)
{
    static volatile LONG done;
    static const XboxDpcHooks hooks = {
        kernel_dpc_pending, kernel_dpc_kick
    };

    if (!done && !InterlockedExchange(&done, 1)) {
        xbox_DpcSetHooks(&hooks);
        xbox_crash_add_note(kernel_dpc_note);
    }
}

/* Put a DPC on the queue. 1 when it went on, 0 when it was there already
 * or the queue is full. */
static int kernel_dpc_insert(uint32_t dpc, uint32_t arg1, uint32_t arg2)
{
    LONG tail, next;

    kernel_dpc_hooks_once();
    dpc_lock();
    if (BRIDGE_MEM8(dpc + 2)) {                 /* already queued */
        LeaveCriticalSection(&g_dpc_lock);
        return 0;
    }
    tail = g_dpc_tail;
    next = (tail + 1) % XBOX_MAX_PENDING_DPC;
    if (next == g_dpc_head) {
        LeaveCriticalSection(&g_dpc_lock);
        fprintf(stderr, "  [KERNEL] DPC queue full, dropping 0x%08X\n", dpc);
        fflush(stderr);
        return 0;
    }
    g_dpc_queue[tail].dpc  = dpc;
    g_dpc_queue[tail].arg1 = arg1;
    g_dpc_queue[tail].arg2 = arg2;
    g_dpc_queue[tail].t_ns = dpc_stats_on() ? xbox_HostNowNs() : 0;
    BRIDGE_MEM8(dpc + 2) = 1;
    g_dpc_tail = next;
    LeaveCriticalSection(&g_dpc_lock);
    /* The console runs it once the processor is below DISPATCH: the timer
     * thread is woken now, or at the gate's release (kernel_hal.c). Under
     * cpu=one the CPU runs it where its level drops (kernel_cpu.c). */
    if (xbox_CpuOne())
        xbox_CpuDpcQueued();
    else
        xbox_DpcQueued();
    return 1;
}

/* KeInsertQueueDpc from host code (tests). */
int xbox_DpcQueue(uint32_t dpc, uint32_t arg1, uint32_t arg2)
{
    return dpc ? kernel_dpc_insert(dpc, arg1, arg2) : 0;
}

static void bridge_KeInsertQueueDpc(void)
{
    uint32_t dpc  = STACK_ARG(0);
    uint32_t arg1 = STACK_ARG(1);
    uint32_t arg2 = STACK_ARG(2);

    g_eax = dpc ? (uint32_t)kernel_dpc_insert(dpc, arg1, arg2) : 0;
}

/* The hooks kernel_hal.c wakes the timer thread with (xbox_DpcSetHooks). */
static int kernel_dpc_pending(void)
{
    return !t_dpc_timer_thread && g_dpc_head != g_dpc_tail;
}

static void kernel_dpc_kick(void)
{
    if (s_dpc_stats > 0)
        InterlockedIncrement(&s_dpc_kicks);
    xbox_HostSleepWake();
}

/* Cancel a queued DPC: take it out of the queue if it is still there. */
static void bridge_KeRemoveQueueDpc(void)
{
    uint32_t dpc = STACK_ARG(0);
    LONG i;

    g_eax = 0;
    if (!dpc)
        return;
    dpc_lock();
    if (BRIDGE_MEM8(dpc + 2)) {
        for (i = g_dpc_head; i != g_dpc_tail; i = (i + 1) % XBOX_MAX_PENDING_DPC)
            if (g_dpc_queue[i].dpc == dpc)
                g_dpc_queue[i].dpc = 0;         /* drained as a no-op */
        BRIDGE_MEM8(dpc + 2) = 0;
        g_eax = 1;
    }
    LeaveCriticalSection(&g_dpc_lock);
}

/* Call a connected interrupt service routine.
 *
 * BOOLEAN ServiceRoutine(PKINTERRUPT, PVOID ServiceContext), __stdcall: its
 * `ret 8` takes the dummy return address and both arguments, so g_esp needs no
 * fixup. The caller must already have a guest stack and a TIB, which the timer
 * thread has.
 *
 * Returns what the routine returned -- an ISR that does not recognise the
 * interrupt returns FALSE, and that is worth seeing rather than assuming.
 */
uint32_t xbox_GetConnectedInterrupt(uint32_t vector);   /* defined below */

static int kernel_call_isr(uint32_t vector)
{
    uint32_t kint = xbox_GetConnectedInterrupt(vector);
    uint32_t routine, context;
    recomp_func_t fn;

    if (!kint)
        return -1;
    routine = BRIDGE_MEM32(kint + 0);
    context = BRIDGE_MEM32(kint + 4);
    if (!routine)
        return -1;
    fn = recomp_lookup(routine);
    if (!fn) fn = recomp_lookup_manual(routine);
    if (!fn)
        return -1;

    g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = kint;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    {
        int _irql = xbox_IrqlEnterInterrupt(xbox_InterruptIrql(kint));
        if (xbox_ProfOn()) {
            void *prev = xbox_ProfBegin(XBOX_PROF_ISR_VBLANK, routine);
            long long t0 = xbox_ProfNowUs();
            fn();
            xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
        } else {
            fn();
        }
        xbox_IrqlLeaveInterrupt(_irql);
    }
    return (int)(g_eax & 1u);
}

/* The GPU's vertical blank, delivered rather than merely enabled.
 *
 * The D3D8 library linked into a title installs an ISR for this and then waits
 * on it. Nothing ever raised it, so a title whose frame loop waits for vblank
 * rather than polling stops after its first clear -- which is exactly where
 * Half-Life 2's loader stops, with its videos open, its 23 MB of UI textures
 * loaded, and no second frame.
 *
 * The ISR reads the NV2A's own interrupt status to decide whether the
 * interrupt is its business, so the registers have to say vblank before the
 * routine is called: PCRTC_INTR_0 bit 0 for the vblank itself, and PMC_INTR_0
 * bit 24 to say the PCRTC block is the source. Without those the handler looks,
 * finds nothing, and correctly declines.
 *
 * ponytail: a fixed 60 Hz off the timer tick rather than anything tied to the
 * display mode, and no field or interlace handling. A title that measures
 * refresh rate from this will read 60; a title that needs the real one wants
 * the mode AvSetDisplayMode was given, which is recorded a few files away.
 */
#define XBOX_NV2A_REG_BASE     0xFD000000u
#define NV2A_PMC_INTR_0        0x00000100u
#define NV2A_PMC_INTR_PCRTC    (1u << 24)
#define NV2A_PCRTC_INTR_0      0x00600100u
#define NV2A_PCRTC_INTR_VBLANK (1u << 0)
#define NV2A_PCRTC_INTR_EN_0   0x00600140u
#define NV2A_VECTOR            3u

/* Milliseconds on the performance counter, for the vblank schedule, the
 * kernel timers and the vblank ack wait. GetTickCount64 is not good enough
 * for those under Wine: it reads a tick the wineserver advances in steps of
 * up to ~16 ms, so a schedule run on it fires vblanks 4-33 ms apart while
 * still averaging 60 Hz, and a title that does its streaming work once per
 * vblank misses its deadlines on the long gaps. */
static long long kernel_host_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;

    if (!freq.QuadPart && !QueryPerformanceFrequency(&freq))
        return (long long)GetTickCount64();
    QueryPerformanceCounter(&now);
    return (long long)(now.QuadPart / freq.QuadPart) * 1000
           + (long long)(now.QuadPart % freq.QuadPart) * 1000 / freq.QuadPart;
}

/* The same on the guest's clock (host_time.h: the host's, plus what a run
 * that does not wait has skipped; the same clock without one): what the
 * kernel's timers are due on. The vblank ack's waits are the host's own
 * and stay on kernel_host_ms. */
static long long kernel_clock_ms(void)
{
    return kernel_host_ms() + (long long)(xbox_GuestSkewNs() / 1000000u);
}

/* The vblank acknowledgement, done when the guest gives it.
 *
 * PMC_INTR_0 and PCRTC_INTR_0 are write-1-to-clear. An XDK vblank DPC reads
 * PMC_INTR_0 to see what is pending, acks with PCRTC_INTR_0 = 1, and then
 * spins until PMC_INTR_0 shows PCRTC clear. Against plain RAM
 * only the nv2a-ack thread cleared that bit, once per pass. At Sleep(0) that
 * was immediate. At Sleep(1), with the push-buffer executor making each pass
 * take milliseconds, every vblank held the timer thread for the rest of a
 * pass: 35-43% of a core under Proton, 6.5% on macOS.
 *
 * So after the ISR, PCRTC_INTR_0's vblank bit is taken down (the ISR
 * has read it) and PMC's is left up for the DPC. This thread then waits for
 * the DPC's ack write, the bit coming back, and clears both. It blocks on an
 * event between vblanks.
 *
 * It used to give up after 2 ms. The DPC is queued, though, and the timer
 * thread runs it only once the one-CPU gate is free, so whenever a title
 * thread sat at DISPATCH across the vblank the DPC came late, acked into a
 * window nobody watched any more, and spun at DISPATCH until the nv2a-ack
 * pass came round. With a heavy push buffer a pass is hundreds of
 * milliseconds: the D3D vblank DPC then held the timer thread for a quarter
 * of the time, vblanks slowed to 45 Hz and audio streaming starved. So after
 * the first 2 ms of yielding the watch goes on at 1 ms waits, and past a
 * second at 16 ms ones, for as long as PMC_INTR_0's PCRTC bit is up: until
 * the ack comes, the next vblank re-arms it, or the bit goes down some other
 * way (the nv2a-ack backstop, xbox_VblankAckHeld).
 *
 * While the timer thread is between setting the two bits and the ISR's
 * return (tick_busy), PCRTC_INTR_0's bit is the new vblank, not an ack:
 * taking it then would ack the vblank before the ISR saw it. The bits are
 * changed with interlocked operations, since the guest and the nv2a-ack
 * thread write the same words. */
enum { VBL_ACK_FAST_MS = 2, VBL_ACK_LATE_MS = 1000, VBL_ACK_SLOW_STEP_MS = 16 };

int xbox_VblankAckWait(volatile uint32_t *pcrtc_intr, volatile uint32_t *pmc_intr,
                       volatile LONG *tick_busy, HANDLE rearm, long *late_ms)
{
    long long start = kernel_host_ms(), now = start;

    *late_ms = 0;
    for (;;) {
        DWORD step;

        if (!*tick_busy && (*pcrtc_intr & NV2A_PCRTC_INTR_VBLANK)) {
            InterlockedAnd((volatile LONG *)pcrtc_intr,
                           (LONG)~NV2A_PCRTC_INTR_VBLANK);
            InterlockedAnd((volatile LONG *)pmc_intr,
                           (LONG)~NV2A_PMC_INTR_PCRTC);
            if (now - start <= VBL_ACK_FAST_MS)
                return XBOX_VBL_ACK_ON_TIME;
            *late_ms = (long)(now - start);
            return XBOX_VBL_ACK_LATE;
        }
        if (!*tick_busy && !(*pmc_intr & NV2A_PMC_INTR_PCRTC))
            return XBOX_VBL_ACK_NONE;   /* nobody is waiting on it */
        if (now - start <= VBL_ACK_FAST_MS) {
            SwitchToThread();
            now = kernel_host_ms();
            continue;
        }
        step = now - start <= VBL_ACK_LATE_MS ? 1 : VBL_ACK_SLOW_STEP_MS;
        if (WaitForSingleObject(rearm, step) == WAIT_OBJECT_0) {
            /* The next vblank: it is that one's ack now. */
            return XBOX_VBL_ACK_REARMED;
        }
        now = kernel_host_ms();
    }
}

static HANDLE g_vbl_ack_event;
/* Vblanks whose ack never came: the bit was left for the next one. Acks
 * that came after the 2 ms yield, and the latest of them. Reported, and
 * reset, on the 600-vblank line. */
static volatile LONG g_vbl_ack_giveups;
static volatile LONG g_vbl_ack_late, g_vbl_ack_late_max;
/* Vblanks the ISR declined: with the XDK ISR, ones that came while its DPC
 * had the interrupt masked. */
static volatile LONG g_vbl_declined;
/* Set by the timer thread from just before it raises the vblank bits until
 * the ISR has returned and the watch is re-armed. */
static volatile LONG g_vbl_tick_busy;
/* When the vblank-ack thread last saw the PCRTC bit acked or down: the low
 * 32 bits of kernel_host_ms(), compared by unsigned difference. */
static volatile LONG g_vbl_ack_seen_ms;

static DWORD WINAPI kernel_vblank_ack_thread(LPVOID unused)
{
    int r = XBOX_VBL_ACK_ON_TIME;

    (void)unused;
    xbox_log_thread_role("vblank-ack", 0);
    for (;;) {
        long late_ms;

        if (r != XBOX_VBL_ACK_REARMED)
            WaitForSingleObject(g_vbl_ack_event, INFINITE);
        r = xbox_VblankAckWait(
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_0),
            &g_vbl_tick_busy, g_vbl_ack_event, &late_ms);
        if (r != XBOX_VBL_ACK_REARMED)
            InterlockedExchange(&g_vbl_ack_seen_ms, (LONG)(uint32_t)kernel_host_ms());
        if (r == XBOX_VBL_ACK_LATE) {
            InterlockedIncrement(&g_vbl_ack_late);
            if (late_ms > g_vbl_ack_late_max)
                InterlockedExchange(&g_vbl_ack_late_max, late_ms);
        } else if (r != XBOX_VBL_ACK_ON_TIME) {
            InterlockedIncrement(&g_vbl_ack_giveups);
        }
    }
    return 0;
}

static volatile LONG g_vbl_ack_owned;

/* The nv2a-ack thread's backstop. While the vblank-ack thread runs it owns
 * the two vblank bits, and nv2a-ack leaves them, unless no ack has come for
 * VBL_ACK_LATE_MS with no vblank being raised: then the guest is not acking
 * the XDK way (or its ack was lost), and nv2a-ack clears them each pass as it
 * did before the watch, so a DPC spinning on PMC_INTR_0 is let go. */
int xbox_VblankAckHeld(void)
{
    if (!g_vbl_ack_owned)
        return 0;
    if (g_vbl_tick_busy)
        return 1;
    return (uint32_t)kernel_host_ms() - (uint32_t)g_vbl_ack_seen_ms
           <= VBL_ACK_LATE_MS;
}

static void kernel_vblank_arm_ack(void)
{
    if (!g_vbl_ack_event) {
        HANDLE t;

        g_vbl_ack_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!g_vbl_ack_event) {
            InterlockedExchange(&g_vbl_tick_busy, 0);
            return;
        }
        InterlockedExchange(&g_vbl_ack_seen_ms, (LONG)(uint32_t)kernel_host_ms());
        t = CreateThread(NULL, 0, kernel_vblank_ack_thread, NULL, 0, NULL);
        if (!t) {
            CloseHandle(g_vbl_ack_event);
            g_vbl_ack_event = NULL;
            InterlockedExchange(&g_vbl_tick_busy, 0);
            return;
        }
        CloseHandle(t);
        InterlockedExchange(&g_vbl_ack_owned, 1);
    }
    InterlockedAnd((volatile LONG *)&BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
                   (LONG)~NV2A_PCRTC_INTR_VBLANK);
    InterlockedExchange(&g_vbl_tick_busy, 0);
    SetEvent(g_vbl_ack_event);
}

/* Vblanks raised since start, for the field pin (xbox_PortIn, port 0x80C0). */
static volatile LONG g_vblank_total;

uint32_t xbox_VblankCount(void)
{
    return (uint32_t)g_vblank_total;
}

/* RECOMP_DEBUG=vblank_clock=ms: the timer loop as it was before the
 * nanosecond schedule (millisecond grid, Sleep(ms), 10 ms re-poll after a
 * gate-busy drain), kept for A/B runs and bisecting. */
static int kernel_vblank_clock_ms(void)
{
    static int v = -1;

    if (v < 0) {
        const char *c = recomp_env(RENV_VBLANK_CLOCK);
        v = c && strcmp(c, "ms") == 0;
        if (v) {
            fprintf(stderr, "  [NV2A] vblank clock: millisecond schedule"
                            " (vblank_clock=ms)\n");
            fflush(stderr);
        }
    }
    return v;
}

static int kernel_vblank_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
        enabled = recomp_env(RENV_VBLANK) != NULL;
    return enabled;
}

/* Count one vblank, and once per 600 print the line bench and golden read:
 * should read ~10000 ms. Also the shortest and longest gap between two, by
 * the performance counter rather than the clock the schedule runs on. */
static void kernel_vblank_count(long long now)
{
    static unsigned long long total;
    static long long last_ms;
    static LARGE_INTEGER qf, qlast;
    static double gap_min = 1e9, gap_max;
    LARGE_INTEGER q;

    InterlockedIncrement(&g_vblank_total);
    xbox_VblankSignal();   /* a flip held for this vblank (nv2a_pb_exec.c) */
    if (!qf.QuadPart)
        QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q);
    if (qlast.QuadPart && qf.QuadPart) {
        double g = (double)(q.QuadPart - qlast.QuadPart) * 1000.0
                   / (double)qf.QuadPart;
        if (g < gap_min) gap_min = g;
        if (g > gap_max) gap_max = g;
    }
    qlast = q;
    if (++total % 600 == 0) {
        fprintf(stderr, "  [NV2A] vblank %llu: last 600 in %lld ms,"
                " gap %.1f-%.1f ms, ack give-ups %ld, late acks %ld"
                " (max %ld ms), declined %ld\n",
                total, last_ms ? now - last_ms : 0, gap_min, gap_max,
                (long)InterlockedExchange(&g_vbl_ack_giveups, 0),
                (long)InterlockedExchange(&g_vbl_ack_late, 0),
                (long)InterlockedExchange(&g_vbl_ack_late_max, 0),
                (long)InterlockedExchange(&g_vbl_declined, 0));
        fflush(stderr);
        xbox_IrqReport();
        if (xbox_CpuOne())
            xbox_CpuReport();
        kernel_dpc_report();
        if (xbox_ProfOn())
            xbox_ProfReport();
        gap_min = 1e9;
        gap_max = 0;
        last_ms = now;
    } else if (total == 1) {
        last_ms = now;
    }
}

/* PTIMER alarms whose ISR call the ISR declined (the DPC had the line
 * masked: the alarm stays latched in PMC_INTR_0 for it), reported with the
 * other PTIMER counts. */
static volatile LONG g_ptimer_declined;

/* The NV2A's ISR and what follows it, on whichever thread runs it: the
 * timer thread with the gate, or the gate holder at a safe point. One call
 * for whatever is latched on the line -- a vblank, the PTIMER alarm, or
 * both -- as for the console's one level-triggered NV2A line: the XDK ISR
 * masks the line and queues one DPC, which services every PMC_INTR_0 bit it
 * finds. The vblank's part runs only when a vblank is waiting for its ISR
 * (tick_busy); a PTIMER-only call leaves the vblank's ack watch alone. */
static void kernel_vblank_deliver(void)
{
    static unsigned n;
    const int vblank = g_vbl_tick_busy != 0;
    int claimed = kernel_call_isr(NV2A_VECTOR);

    if (!vblank) {
        if (claimed == 0)
            InterlockedIncrement(&g_ptimer_declined);
        return;
    }

    /* Armed for a declined vblank too. The XDK ISR masks PMC_INTR_EN_0
     * and queues its DPC, which unmasks when it is done; until then
     * every vblank finds the mask down and is declined, but its status
     * bit stays latched in PMC_INTR_0, as on hardware. The DPC, run late
     * behind the one-CPU gate, then sees it, acks it and spins on it --
     * and with the watch armed only on a claim, nothing cleared it
     * until the nv2a-ack pass, hundreds of milliseconds under a heavy
     * push buffer. */
    if (claimed >= 0)
        kernel_vblank_arm_ack();
    else
        InterlockedExchange(&g_vbl_tick_busy, 0);
    if (claimed == 0)
        InterlockedIncrement(&g_vbl_declined);
    if (n++ < 3) {
        fprintf(stderr, "  [NV2A] vblank -> ISR %s\n",
                claimed < 0 ? "not callable" :
                claimed ? "claimed it" : "declined it");
        fflush(stderr);
    }
}

/* The holder's run of a posted vblank: kernel_hal.c has put it on a worker
 * stack at the device IRQL. */
static void kernel_vblank_on_holder(void)
{
    kernel_vblank_deliver();
}

static void kernel_nv2a_assert(void);

/* Raise one vblank: the PCRTC and PMC bits, then the ISR, then the ack
 * watch. */
static void kernel_vblank_raise(void)
{
    if (!xbox_GetConnectedInterrupt(NV2A_VECTOR))
        return;
    xbox_IrqSetHandler(XBOX_IRQ_VBLANK, kernel_vblank_on_holder);

    /* PCRTC_INTR_EN_0: D3D enables the vblank interrupt once it has
     * connected its ISR. Until then the hardware raises nothing. */
    if (!(BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_EN_0)
          & NV2A_PCRTC_INTR_VBLANK)) {
        static int said;
        if (!said++)
            fprintf(stderr, "  [NV2A] vblank held: PCRTC_INTR_EN_0 off\n");
        return;
    }

    InterlockedExchange(&g_vbl_tick_busy, 1);
    InterlockedOr((volatile LONG *)&BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
                  (LONG)NV2A_PCRTC_INTR_VBLANK);
    InterlockedOr((volatile LONG *)&BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_0),
                  (LONG)NV2A_PMC_INTR_PCRTC);
    kernel_nv2a_assert();
}

/* The NV2A line, once a PMC_INTR_0 bit is up: the ISR now or on the holder.
 *
 * Under the one-CPU gate when it is free; never waits for it (this is the
 * frame clock). Held, the ISR is posted to the holder and runs at its next
 * safe point: tick_busy stays up until then, since until the ISR has run
 * PCRTC_INTR_0's bit is this vblank, not an ack. A later tick (or a PTIMER
 * alarm) while it is pending only advances the counter, as a latched line
 * coalesces: the one ISR call is for everything latched by then. */
static void kernel_nv2a_assert(void)
{
    switch (xbox_IrqSafePointsOn() ? xbox_IrqPost(XBOX_IRQ_VBLANK)
                                   : XBOX_IRQ_UNGATED) {
    case XBOX_IRQ_GATED:
        kernel_vblank_deliver();
        xbox_DispatchGateLeave();
        break;
    case XBOX_IRQ_UNGATED: {
        /* irq_safe_points=0 (today's model: beside a holder, if any), or
         * irq_safe_force past irq_safe_ms. */
        int gated = xbox_DispatchGateTryEnter();
        if (!gated)
            xbox_IrqNoteUngated(XBOX_IRQ_VBLANK);
        kernel_vblank_deliver();
        if (gated)
            xbox_DispatchGateLeave();
        break;
    }
    default:
        break;                          /* the holder runs it */
    }
}

/* ── The PTIMER alarm (nv2a_ptimer.h) ─────────────────────────────────────
 *
 * D3DDevice_SetTimerCallback's callback, and D3D's timer-driven vblank,
 * run from the NV2A's PTIMER alarm interrupt, not from the vblank. Nothing
 * raised it: a title whose game tick is a timer callback (RallySport
 * Challenge's, by crazyriddler/xbased's account) never got its first one.
 * The timer thread looks at the alarm each pass, on the guest clock that
 * TIME is published on, raises PMC_INTR_0's PTIMER bit and the line when it
 * is due, and takes the bit down when the DPC's ack lands. Only the timer
 * thread runs DPCs, so an ack seen after its drain is the ack of what it
 * raised before it. RECOMP_DEBUG=ptimer_alarm=0: neither TIME nor the
 * alarm, as before. */
static XboxPtimer g_ptimer;

int xbox_PtimerOn(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = recomp_env(RENV_PTIMER_ALARM);
        on = !(e && *e == '0');
    }
    return on;
}

int xbox_PtimerOwned(void)
{
    return g_ptimer.owned;
}

static volatile uint8_t *kernel_nv2a_regs(void)
{
    return &BRIDGE_MEM8(XBOX_NV2A_REG_BASE);
}

/* TIME, now. Two threads store it (ke-tick, and whichever runs a DPC); the
 * clock is read inside the lock, so it never goes back. Wait for the other one
 * rather than skip: it may have been held up before its store, and a DPC that
 * read the old TIME could write the alarm it already had, which is no news. */
void xbox_PtimerPublishNow(void)
{
    static volatile LONG busy;

    while (InterlockedCompareExchange(&busy, 1, 0))
        Sleep(0);
    xbox_PtimerPublish(kernel_nv2a_regs(), xbox_GuestNowNs());
    InterlockedExchange(&busy, 0);
}

/* Before a DPC, once a title uses the alarm: its callback places the next one
 * at TIME + delay, and from ke-tick's copy (a millisecond old, more on a busy
 * host) that came out early by the copy's age. */
static void kernel_ptimer_time_for_dpc(void)
{
    /* The published word: a DPC can run on any thread. */
    if (InterlockedCompareExchange(&g_ptimer.state, 0, 0) & 2)
        xbox_PtimerPublishNow();
}

/* The DPC's ack, after a drain. */
static void kernel_ptimer_ack(void)
{
    if (g_ptimer.owned)
        xbox_PtimerAck(&g_ptimer, kernel_nv2a_regs(), xbox_GuestNowNs());
}

/* RECOMP_TRACE=ptimer. Times are in ms on the guest clock. The alarm's own time
 * is D3D's TIME copy plus the delay asked for, so good to about 1 ms. */
static void kernel_ptimer_event(int ev, uint64_t now, const XboxPtimer *t)
{
    static const char *const name[] = { "armed", "raised", "serviced", "ended" };
    const uint64_t want = ev == XBOX_PTIMER_EV_END ? t->last_want_ns : t->want_ns;

    fprintf(stderr, "[PTIMER] %-8s at %.3f, for %.3f (%+.3f), chain %u, period %.3f\n",
            name[ev], (double)now / 1e6, (double)want / 1e6,
            ((double)now - (double)want) / 1e6, t->chain, (double)t->period_ns / 1e6);
}

/* A chain of timer callbacks that stopped because a callback came after its
 * own next time: D3D refuses that time, as on the console, and the title's
 * tick is over. Said once per cause. */
static void kernel_ptimer_refusal(uint64_t now)
{
    static const char *const cause[] = { NULL, NULL,
        "the alarm was seen late", "the timer thread woke late",
        "the interrupt was serviced late, or the callback ran long" };
    static int said[5];
    int why = xbox_PtimerEnded(&g_ptimer, kernel_nv2a_regs(), now);

    if (why < XBOX_PTIMER_END_SEEN || said[why]++)
        return;
    fprintf(stderr, "  [NV2A] D3D timer callback chain stopped: its last callback"
            " was over %.2f ms after its time, about a period (%.2f ms) or more, so"
            " SetTimerCallback most likely refused the next time as already"
            " past, as on the console. Mostly because %s (RECOMP_TRACE=ptimer)\n",
            (double)(g_ptimer.serviced_ns - g_ptimer.last_want_ns) / 1e6,
            (double)g_ptimer.period_ns / 1e6, cause[why]);
    fflush(stderr);
}

/* An alarm or an ack is a plain store to the guest: nothing wakes the timer
 * thread for it, and it can sleep up to the next vblank or 10 ms. An alarm
 * nearer than that was raised late for no reason but this. */
void xbox_PtimerWatch(void)
{
    if (xbox_GetConnectedInterrupt(NV2A_VECTOR)
            && xbox_PtimerNews(&g_ptimer, kernel_nv2a_regs()))
        xbox_HostSleepWake();
}

/* Whether to look at the PTIMER registers at all. Without a connected ISR
 * there is nobody to raise the alarm to, and the window may not be mapped. */
static int kernel_ptimer_live(void)
{
    return xbox_PtimerOn() && xbox_GetConnectedInterrupt(NV2A_VECTOR);
}

/* One look at the alarm; raises the line when it fired (returns 1).
 * *next_ns is when it is next due on the guest clock (0: none armed, or no
 * ISR to raise it to). */
static int kernel_ptimer_tick(uint64_t now_ns, uint64_t *next_ns)
{
    *next_ns = 0;
    if (!kernel_ptimer_live())
        return 0;
    if (!g_ptimer.on_event && recomp_env(RENV_PTIMER_TRACE))
        g_ptimer.on_event = kernel_ptimer_event;
    kernel_ptimer_ack();
    kernel_ptimer_refusal(now_ns);
    if (!xbox_PtimerStep(&g_ptimer, kernel_nv2a_regs(), now_ns, next_ns))
        return 0;
    if (g_ptimer.fired == 1 || g_ptimer.fired % 600 == 0) {
        fprintf(stderr, "  [NV2A] PTIMER alarm %llu raised (D3D timer callback"
                " or timer vblank): %llu acked, declined %ld\n",
                (unsigned long long)g_ptimer.fired,
                (unsigned long long)g_ptimer.acks,
                (long)InterlockedExchange(&g_ptimer_declined, 0));
        fflush(stderr);
    }
    xbox_IrqSetHandler(XBOX_IRQ_VBLANK, kernel_vblank_on_holder);
    kernel_nv2a_assert();
    return 1;
}

/* Vblank N is due at t0 + N * 1000 / 60 ms: an absolute schedule, so the
 * rate is 60 Hz however coarse the caller's tick. It used to be "now + 16"
 * checked on a 10 ms tick, which fired every 20 ms -- 50 Hz -- and the movie's
 * frame limiter counts these. A host that falls more than 100 ms behind
 * (a debugger stop, a stalled timer thread) restarts the schedule instead of
 * firing a burst.
 *
 * Returns the milliseconds until the next one is due (10 when disabled), so
 * the timer thread can sleep exactly that long. The vblank_clock=ms loop
 * only; the default loop runs kernel_vblank_tick_ns. */
static long kernel_vblank_tick(void)
{
    static long long t0;
    static unsigned long long count;
    long long now, due;
    long wait;

    if (!kernel_vblank_enabled())
        return 10;

    now = kernel_clock_ms();
    if (!t0)
        t0 = now;
    due = t0 + (long long)(count * 1000ull / 60ull);
    if (now < due)
        return (long)(due - now);
    if (now - due > 100) {
        t0 = now;
        count = 0;
        if (xbox_ProfOn())
            xbox_ProfCount(XBOX_PROF_SCHED_RESTART, now - due);
    }
    count++;
    kernel_vblank_count(now);
    xbox_PacingVblank(xbox_HostNowNs());
    wait = (long)(t0 + (long long)(count * 1000ull / 60ull) - now);
    if (wait < 1)
        wait = 1;
    kernel_vblank_raise();
    return wait;
}

/* The same schedule on the nanosecond grid (kernel_pacing.c). Whole
 * milliseconds put each vblank up to a millisecond off its edge, and the
 * title counts vblanks from the top of each frame, so that error went
 * straight into the flip interval (3D flips p5 26 / p95 41 ms around 33.3 on
 * Metal). Returns 1 when it raised one; *next_due_ns is the next edge, 0
 * when vblanks are off. */
static int kernel_vblank_tick_ns(uint64_t now_ns, uint64_t *next_due_ns)
{
    static XboxVblankSchedule sched;
    uint64_t late;

    *next_due_ns = 0;
    if (!kernel_vblank_enabled())
        return 0;
    if (!xbox_VblankSchedule(&sched, now_ns, next_due_ns, &late))
        return 0;
    if (late && xbox_ProfOn())
        xbox_ProfCount(XBOX_PROF_SCHED_RESTART, (long long)(late / 1000000u));
    xbox_VblankNextDue(*next_due_ns);   /* before the count a held flip reads */
    kernel_vblank_count(kernel_host_ms());
    xbox_PacingVblank(now_ns - xbox_GuestSkewNs());   /* the host's clock */
    if (xbox_LatOn())   /* RECOMP_TRACE=latency: B, the emulated vblank */
        xbox_LatRow('B', xbox_VblankCount(), now_ns, NULL);
    kernel_vblank_raise();
    return 1;
}

/* Run whatever is queued. Called from the timer thread, which has the guest
 * stack and TIB that a deferred routine needs. Returns 1 when it stopped on
 * a busy gate with DPCs still queued; *ran counts the DPCs it ran. */
/* How close before a vblank edge the timer thread starts no queued DPC
 * (RECOMP_DEBUG=dpc_vblank_guard_us). The DPC runs guest code on this thread,
 * the thread that raises the vblank: one begun just before the edge (the
 * audio's, about a millisecond) held the raise until it returned, and the
 * title's frame took 17.7 ms and the next 15.7 -- a yellow bar in the graph,
 * about thirty a minute on the Steam Deck. On the console the vblank's
 * interrupt preempts a DPC; here the DPC waits for the next pass instead, at
 * most this long, and runs right after the raise. */
static uint64_t dpc_vblank_guard_ns(void)
{
    static int64_t v = -1;
    if (v < 0) {
        const char *e = recomp_env(RENV_DPC_VBLANK_GUARD);
        v = e && *e ? (int64_t)strtoll(e, NULL, 10) * 1000 : 1200000;
        if (v < 0) v = 0;
        if (v > 4000000) v = 4000000;
    }
    return (uint64_t)v;
}

static int kernel_drain_dpcs_before(int *ran, uint64_t vbl_due);

static int kernel_drain_dpcs(int *ran)
{
    return kernel_drain_dpcs_before(ran, 0);
}

/* cpu=one: the CPU's holder drains the queue on its own thread, at
 * DISPATCH_LEVEL, where kernel_cpu.c's scheduler says (xbox_IrqRunDpcs).
 * No gate: the one CPU is the exclusion. */
void xbox_DpcDrainHere(void)
{
    for (;;) {
        PendingDpc d;

        dpc_lock();
        if (g_dpc_head == g_dpc_tail) {
            LeaveCriticalSection(&g_dpc_lock);
            return;
        }
        d = g_dpc_queue[g_dpc_head];
        g_dpc_head = (g_dpc_head + 1) % XBOX_MAX_PENDING_DPC;
        if (d.dpc)
            BRIDGE_MEM8(d.dpc + 2) = 0;     /* it may queue itself again */
        LeaveCriticalSection(&g_dpc_lock);
        if (d.dpc && d.t_ns)
            dpc_stats_ran(d.t_ns);
        if (d.dpc)
            kernel_run_dpc(d.dpc, d.arg1, d.arg2, XBOX_PROF_DPC_QUEUE);
    }
}

/* As kernel_drain_dpcs, but none is started within the guard of vbl_due (a
 * guest-clock time; 0: no edge to keep). Returns 1 when DPCs stay queued. */
static int kernel_drain_dpcs_before(int *ran, uint64_t vbl_due)
{
    const uint64_t guard = vbl_due ? dpc_vblank_guard_ns() : 0;
    /* RECOMP_DEBUG=dpc_lag=ms, a test: a DPC waits for the timer thread's
     * next pass here, where on the console it runs as soon as the ISR that
     * queued it returns. The wait is a window in which a thread can take
     * the gate and act on state the DPC has not processed yet (BO-173,
     * DirectSound's done list); the lag widens it so that shows in minutes. */
    static long lag_ms = -1;
    static uint64_t last_ns;
    *ran = 0;
    if (xbox_CpuOne()) {
        /* The CPU drains them; this thread only on an idle CPU. */
        xbox_CpuIdleDeliver();
        return 0;
    }
    if (lag_ms < 0)
        lag_ms = recomp_env(RENV_DPC_LAG) ? recomp_env_int(RENV_DPC_LAG, 0) : 0;
    if (lag_ms > 0) {
        uint64_t now = xbox_HostNowNs();
        if (now - last_ns < (uint64_t)lag_ms * 1000000ull)
            return g_dpc_head != g_dpc_tail;
        last_ns = now;
    }
    for (;;) {
        PendingDpc d;
        if (guard && g_dpc_head != g_dpc_tail) {
            uint64_t now = xbox_GuestNowNs();
            if (now < vbl_due && now + guard >= vbl_due)
                return 1;          /* after the raise (see dpc_vblank_guard_ns) */
        }
        /* A DPC runs only while the one-CPU gate is free (no thread at
         * DISPATCH_LEVEL, no ISR or KeSynchronizeExecution routine), and
         * never waits for it: this thread is also the vblank and timer
         * source, which a guest parked at DISPATCH must not stop. What is
         * queued stays queued for the next tick, as DPCs wait on hardware
         * until the processor drops below DISPATCH. */
        if (!xbox_DispatchGateTryEnter()) {
            if (xbox_ProfOn())
                xbox_ProfCount(XBOX_PROF_DRAIN_BUSY, 1);
            /* An unlocked look: a DPC queued just after is picked up by the
             * next pass anyway. */
            return g_dpc_head != g_dpc_tail;
        }
        dpc_lock();
        if (g_dpc_head == g_dpc_tail) {
            LeaveCriticalSection(&g_dpc_lock);
            xbox_DispatchGateLeave();
            return 0;
        }
        if (xbox_ProfOn())
            xbox_ProfCount(XBOX_PROF_DPCQ_DEPTH,
                           (g_dpc_tail - g_dpc_head + XBOX_MAX_PENDING_DPC)
                           % XBOX_MAX_PENDING_DPC);
        d = g_dpc_queue[g_dpc_head];
        g_dpc_head = (g_dpc_head + 1) % XBOX_MAX_PENDING_DPC;
        /* Cleared before the routine runs, as the kernel does: the routine
         * may queue itself again. */
        if (d.dpc)
            BRIDGE_MEM8(d.dpc + 2) = 0;
        LeaveCriticalSection(&g_dpc_lock);
        if (d.dpc && d.t_ns)
            dpc_stats_ran(d.t_ns);
        if (d.dpc && kernel_run_dpc(d.dpc, d.arg1, d.arg2, XBOX_PROF_DPC_QUEUE))
            (*ran)++;
        xbox_DispatchGateLeave();
        /* Here, not after the whole drain: the time D3D's DPC was done. */
        if (t_dpc_timer_thread)
            kernel_ptimer_ack();
    }
}

/* ── KeInitializeDpc (ordinal 107) ────────────────────────
 * VOID KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine,
 *                       PVOID DeferredContext)
 *
 * Initializes a DPC object. The Xbox KDPC structure is 32 bytes.
 * We zero it and set the routine and context pointers.
 */
static void bridge_KeInitializeDpc(void)
{
    uint32_t dpc_va = STACK_ARG(0);
    uint32_t routine = STACK_ARG(1);
    uint32_t context = STACK_ARG(2);

    /* XBOX_TO_NATIVE maps a guest 0 to NULL, so an unchecked object pointer
     * makes this memset write through NULL inside the bridge. The export
     * returns void, so refusing is doing nothing -- which is what the real
     * kernel does with an object it cannot write. */
    if (!bridge_buf_ok(dpc_va, 32, "KeInitializeDpc")) {
        g_eax = 0;
        return;
    }

    /* Zero the structure (32 bytes) */
    memset(XBOX_TO_NATIVE(dpc_va), 0, 32);

    /* Set Type (0x13 = DpcObject) and fields */
    BRIDGE_MEM16(dpc_va + 0) = 0x13;   /* Type */
    BRIDGE_MEM32(dpc_va + 12) = routine; /* DeferredRoutine */
    BRIDGE_MEM32(dpc_va + 16) = context; /* DeferredContext */
    g_eax = 0;
}

/* ── NV2A interrupt plumbing (ordinals 44, 98, 109) ───────
 *
 * The D3D8 library linked into a title installs an ISR for the GPU's vblank /
 * command-completion interrupt. There is no NV2A here and nothing ever raises
 * that interrupt, so these exist to let initialisation complete rather than to
 * deliver anything.
 *
 * KeConnectInterrupt reports success: reporting failure sends Halo's
 * rasterizer down an error path during preinitialize, and the goal is to get
 * past setup, not to pretend the hardware is broken.
 *
 * ponytail: no interrupt is ever delivered. Code that *waits* on the ISR
 * rather than polling will hang here, and the fix for that is to bridge the
 * D3D8 entry point that owns the wait, not to synthesise NV2A interrupts.
 */

/* ULONG HalGetInterruptVector(ULONG BusInterruptLevel, PKIRQL Irql) */
#define XBOX_VECTOR_BASE 0x30
static void timer_init(void);

static void bridge_HalGetInterruptVector(void)
{
    uint32_t level   = STACK_ARG(0);
    uint32_t irql_va = STACK_ARG(1);

    /* cpu=one: as the console answers (rtaranu 626d08bb). It gave bus level 3
     * vector 0x33 and IRQL 23; the same rule for every level, vector 0x30
     * plus the level and IRQL 26 minus it, is rtaranu's assumption [guess].
     * The levels decide which routine nests over which on the one CPU. */
    if (xbox_CpuOne()) {
        if (irql_va)
            BRIDGE_MEM8(irql_va) = (uint8_t)(level <= 26 ? 26 - level : 0);
        g_eax = XBOX_VECTOR_BASE + level;
        return;
    }
    if (irql_va) {
        /* IRQL is conventionally the vector for device interrupts. */
        BRIDGE_MEM8(irql_va) = (uint8_t)level;
    }
    g_eax = level;
}

/* VOID KeInitializeInterrupt(PKINTERRUPT, ServiceRoutine, ServiceContext,
 *                            Vector, Irql, InterruptMode, ShareVector) */
static void bridge_KeInitializeInterrupt(void)
{
    uint32_t interrupt_va = STACK_ARG(0);
    uint32_t routine      = STACK_ARG(1);
    uint32_t context      = STACK_ARG(2);
    uint32_t vector       = STACK_ARG(3);
    uint32_t irql         = STACK_ARG(4);

    if (!bridge_buf_ok(interrupt_va, 44, "KeInitializeInterrupt")) {
        g_eax = 0;
        return;
    }

    /* Xbox KINTERRUPT is 44 bytes. */
    memset(XBOX_TO_NATIVE(interrupt_va), 0, 44);
    BRIDGE_MEM32(interrupt_va + 0)  = routine;
    BRIDGE_MEM32(interrupt_va + 4)  = context;
    BRIDGE_MEM32(interrupt_va + 8)  = vector;
    /* cpu=one: the bus level (KINTERRUPT +8, BusInterruptLevel) from the
     * console's vector [guess: the kernel keeps the level there, as the
     * field's name says], and the IRQL (+12, Irql) its routine and
     * KeSynchronizeExecution run at (rtaranu 626d08bb). */
    if (xbox_CpuOne()) {
        if (vector >= XBOX_VECTOR_BASE)
            BRIDGE_MEM32(interrupt_va + 8) = vector - XBOX_VECTOR_BASE;
        BRIDGE_MEM32(interrupt_va + 12) = (uint8_t)irql;
    }
    g_eax = 0;
}

/* The interrupt objects a title has connected, by vector.
 *
 * KeInitializeInterrupt already writes the service routine, its context and
 * the vector into the guest KINTERRUPT; connecting is what says the title is
 * ready to be called on it. Recording that is what lets a device model raise
 * an interrupt at all -- without it the routine is written down in guest
 * memory and nothing on this side knows it is there.
 *
 * A small fixed table rather than a list: an Xbox has 26 interrupt vectors and
 * a title connects a handful, so the whole thing is smaller than the comment.
 */
#define XBOX_MAX_VECTORS 32
static uint32_t g_connected_isr[XBOX_MAX_VECTORS];   /* KINTERRUPT guest VA */

/* BOOLEAN KeConnectInterrupt(PKINTERRUPT Interrupt) */
static void bridge_KeConnectInterrupt(void)
{
    uint32_t interrupt_va = STACK_ARG(0);

    if (interrupt_va) {
        uint32_t vector = BRIDGE_MEM32(interrupt_va + 8);
        /* cpu=one: a console vector is kept by its bus level, which is
         * what the device models ask for; the timer thread, which raises
         * the vblank, starts here too (rtaranu 626d08bb). */
        if (xbox_CpuOne()) {
            if (vector >= XBOX_VECTOR_BASE)
                vector -= XBOX_VECTOR_BASE;
            timer_init();
        }
        if (vector < XBOX_MAX_VECTORS) {
            g_connected_isr[vector] = interrupt_va;
            fprintf(stderr, "  [KERNEL] KeConnectInterrupt: vector %u -> "
                            "routine 0x%08X context 0x%08X\n",
                    vector, BRIDGE_MEM32(interrupt_va + 0),
                    BRIDGE_MEM32(interrupt_va + 4));
            fflush(stderr);
        }
    }
    g_eax = 1;  /* connected -- see the note above */
}

/* The KINTERRUPT a title connected on this vector, or 0. Device models use it
 * to find the routine to call; the routine and its context are at +0 and +4. */
uint32_t xbox_GetConnectedInterrupt(uint32_t vector)
{
    return (vector < XBOX_MAX_VECTORS) ? g_connected_isr[vector] : 0;
}

/* The IRQL a connected routine runs at: the one KeInitializeInterrupt was
 * given (KINTERRUPT +12, written under cpu=one), or 16 for one at or below
 * DISPATCH_LEVEL (rtaranu 626d08bb). */
int xbox_InterruptIrql(uint32_t kint)
{
    int irql = kint ? BRIDGE_MEM8(kint + 12) : 0;

    return irql > 2 ? irql : 16;
}

/* ── MmClaimGpuInstanceMemory (ordinal 168) ───────────────
 * PVOID MmClaimGpuInstanceMemory(SIZE_T NumberOfBytes, SIZE_T *Padding)
 *
 * Reserves the GPU instance memory the NV2A keeps its object context in. On
 * hardware it sits at the very top of physical RAM, so the returned address is
 * the end of the contiguous window minus the request. D3D8 stores this and
 * indexes off it, so returning 0 (the unbridged default) had it building
 * pointers from a null base.
 *
 * MAXULONG_PTR means "claim everything left"; the console answers with the
 * default instance size rather than the whole of RAM.
 */
static void bridge_MmClaimGpuInstanceMemory(void)
{
    uint32_t bytes      = STACK_ARG(0);
    uint32_t padding_va = STACK_ARG(1);

    if (bytes == 0xFFFFFFFFu) {
        bytes = XBOX_GPU_INSTANCE_DEFAULT;
    }
    if (padding_va) {
        BRIDGE_MEM32(padding_va) = 0;
    }
    g_eax = XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - bytes;
}

/* VOID HalRegisterShutdownNotification(PHAL_SHUTDOWN_REGISTRATION, BOOLEAN)
 * Records a callback for console shutdown. Nothing here ever shuts down that
 * way, so registration is accepted and dropped. */
static void bridge_HalRegisterShutdownNotification(void)
{
    g_eax = 0;
}

/* ── Kernel timers (ordinals 113, 149, 150, 97) ───────────
 *
 * Timers are waitable: KeInitializeTimerEx backs every guest KTIMER with a
 * Win32 event in the shadow table (manual reset for notification timers, auto
 * reset for synchronization timers), so a KeWaitForSingleObject on a timer
 * sleeps on a real object. KeSetTimer/KeSetTimerEx arm the polling table below
 * whose thread fires DPCs and signals that event; KeCancelTimer clears both. */

/* ── KeInitializeTimerEx (ordinal 113) ────────────────────
 * VOID KeInitializeTimerEx(PKTIMER Timer, TIMER_TYPE Type)
 */
static void bridge_KeInitializeTimerEx(void)
{
    uint32_t timer_va = STACK_ARG(0);
    uint32_t type     = STACK_ARG(1);
    HANDLE   ev;

    if (!timer_va) {
        g_eax = 0;
        return;
    }

    memset(XBOX_TO_NATIVE(timer_va), 0, 40);

    /* Dispatcher header. 0x08 = notification timer, 0x09 = synchronization. */
    BRIDGE_MEM8(timer_va + 0)  = (uint8_t)(0x08 + (type & 1));
    BRIDGE_MEM8(timer_va + 2)  = 40;      /* Size */
    BRIDGE_MEM8(timer_va + 3)  = 0;       /* Inserted */
    BRIDGE_MEM32(timer_va + 4) = 0;       /* SignalState */
    BRIDGE_MEM32(timer_va + 8) = 0;       /* WaitListHead */
    BRIDGE_MEM32(timer_va + 12) = 0;

    ev = CreateEventW(NULL, (type == 0) ? TRUE : FALSE, FALSE, NULL);
    if (!ev) {
        fprintf(stderr, "  [KERNEL] KeInitializeTimerEx: CreateEventW failed "
                        "(error %u)\n", GetLastError());
        g_eax = 0;
        return;
    }
    ke_shadow_insert(timer_va, ev);
    g_eax = 0;
}

/* -- KeSetTimer / KeSetTimerEx (ordinal 149/150) ----------
 * BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PKDPC Dpc)
 * BOOLEAN KeSetTimerEx(PKTIMER Timer, LARGE_INTEGER DueTime, LONG Period,
 *                      PKDPC Dpc)
 *
 * These used to return FALSE and do nothing, on the grounds that timers were
 * not needed for basic execution. They are needed for more than that: a driver
 * that polls its hardware does it from a timer DPC, and one that never fires
 * is a state machine that never advances. Half-Life 2's USB stack sets one up
 * during XInitDevices and enumerates from it.
 *
 * A due time is in 100 ns units, negative for relative and positive for an
 * absolute time since 1601 on KeQuerySystemTime's clock; both are honoured
 * (kernel_set_timer).
 *
 * ponytail: one thread, a fixed table, and a 10 ms tick, so a due time is late
 * by up to a tick; a periodic timer keeps its period all the same (each
 * expiry is due one period after the last one's due time). Nothing here is
 * scheduling audio off a timer. A title that needs better wants the host's
 * timer queue, not a smaller sleep.
 */
#define XBOX_MAX_TIMERS 32
typedef struct {
    uint32_t timer_va;      /* the guest KTIMER, 0 for a free slot */
    uint32_t dpc_va;
    long long due_ms;       /* host tick when it fires */
    long      period_ms;    /* 0 for one-shot */
} XboxTimer;
static XboxTimer g_timers[XBOX_MAX_TIMERS];
static CRITICAL_SECTION g_timer_lock;
static INIT_ONCE g_timer_once = INIT_ONCE_STATIC_INIT;
static volatile LONG g_timer_started;   /* set once the lock exists */

/* Fire every kernel timer due at now_ms. Returns how many fired;
 * *next_due_ms is the earliest still armed, -1 when none. */
static int kernel_fire_timers(long long now, long long *next_due_ms)
{
    int i, fired = 0;

    *next_due_ms = -1;
    for (i = 0; i < XBOX_MAX_TIMERS; i++) {
        uint32_t dpc, fired_va;

        EnterCriticalSection(&g_timer_lock);
        if (!g_timers[i].timer_va || now < g_timers[i].due_ms) {
            if (g_timers[i].timer_va
                && (*next_due_ms < 0 || g_timers[i].due_ms < *next_due_ms))
                *next_due_ms = g_timers[i].due_ms;
            LeaveCriticalSection(&g_timer_lock);
            continue;
        }
        fired_va = g_timers[i].timer_va;
        dpc = g_timers[i].dpc_va;
        if (g_timers[i].period_ms > 0) {
            /* One period after the expiry it was due at, not after this
             * late look at it: from `now` every late wake-up (the sleep's
             * overshoot, a busy host) moved all later expiries back and
             * the rate drifted down. A timer a whole period or more behind
             * (a stall, a host sleep) starts again one period from now
             * instead of firing the missed ones in a burst
             * (MisterAlex95/Xrecomp a5362684, MIT). The console's clock
             * interrupt keeps an expiry within its 1 ms tick [guess: no
             * hardware measurement here]. */
            g_timers[i].due_ms += g_timers[i].period_ms;
            if (g_timers[i].due_ms <= now)
                g_timers[i].due_ms = now + g_timers[i].period_ms;
            if (*next_due_ms < 0 || g_timers[i].due_ms < *next_due_ms)
                *next_due_ms = g_timers[i].due_ms;
        } else {
            g_timers[i].timer_va = 0;      /* one-shot, done */
        }

        /* The timer is signalled first and its DPC runs after, as the
         * kernel's expiry does (it signals, then queues the DPC): a DPC that
         * looks at the timer, or wakes a thread that waits on it, finds it
         * signalled. Wakes anyone parked on the timer's shadow event; a
         * timer with no DPC is just a kernel sleep.
         *
         * Under the lock, so a KeSetTimer of the same timer comes wholly
         * before this expiry or wholly after it (and resets it). Signalled
         * after the unlock, a re-arm that ran in between -- reset, armed
         * for later -- was signalled at once by the old expiry, and a
         * waiter woke a whole period early. The order and the lock are
         * HP3-Recompiled's (Barthes-Recompiled/HP3-Recompiled ecd59ade,
         * src/kernel/kernel_bridge.c, MIT; docs/bringup.md "lost KTIMER
         * expiry"). xemu runs the console's own kernel, so it has no
         * timer code of its own to compare against. The shadow
         * table's own lock nests inside this one; nothing takes them the
         * other way round. */
        {
            HANDLE ev = ke_shadow_lookup(fired_va);
            if (ev) {
                BRIDGE_MEM32(fired_va + 4) = 1;   /* SignalState */
                SetEvent(ev);
            }
        }
        LeaveCriticalSection(&g_timer_lock);
        fired++;

        /* Outside the lock: the routine can set or cancel timers. A
         * one-shot timer's slot was cleared above under the lock, so a
         * KeCancelTimer from here on returns FALSE: it expired, and its
         * DPC runs, as on the console. */
        if (dpc) {
            if (xbox_CpuOne())
                kernel_dpc_insert(dpc, 0, 0);   /* the one CPU runs it */
            else
                kernel_run_dpc(dpc, 0, 0, XBOX_PROF_DPC_TIMER);
        }
    }
    return fired;
}

/* The loop before the nanosecond schedule (vblank_clock=ms), unchanged. */
static void kernel_timer_loop_ms(void)
{
    long wait = 10;

    for (;;) {
        long long now, next_due;
        int ran;

        /* Until the next vblank, at most the 10 ms timer tick. */
        if (xbox_ProfOn()) {
            long long t0 = xbox_ProfNowUs();
            Sleep((DWORD)(wait < 1 ? 1 : wait));
            xbox_ProfCount(XBOX_PROF_SLEEP_OVER, xbox_ProfNowUs() - t0
                           - (long long)(wait < 1 ? 1 : wait) * 1000);
            xbox_ProfCount(XBOX_PROF_N_LOOPS, 1);
        } else {
            Sleep((DWORD)(wait < 1 ? 1 : wait));
        }
        xbox_HostWakeTick();
        wait = kernel_vblank_tick();  /* the GPU's frame clock */
        if (wait > 10)
            wait = 10;
        {
            uint64_t pt_now = xbox_GuestNowNs(), pt_next;
            kernel_ptimer_tick(pt_now, &pt_next);   /* the PTIMER alarm */
            if (pt_next && (long long)((pt_next - pt_now) / 1000000u) < wait)
                wait = (long)((pt_next - pt_now) / 1000000u);
        }
        kernel_drain_dpcs(&ran);   /* deferred work, before due timers */
        kernel_ptimer_ack();
        now = kernel_clock_ms();
        kernel_fire_timers(now, &next_due);
        xbox_SpinWake();
    }
}

/* The timer thread's loop: sleep to the earliest of the next vblank edge,
 * the next kernel timer and a 10 ms cap, on the nanosecond clock, then
 * raise what is due, drain DPCs and fire timers.
 *
 * A drain that finds the one-CPU gate busy leaves its DPCs queued (it never
 * waits for the gate: this thread is the frame clock, and a guest parked at
 * DISPATCH must not stop it). It used to find them again only at the next
 * vblank or the 10 ms tick, and the title's vblank callback, which runs in
 * such a DPC, came up to 10 ms late -- the flip landed late with it. Now the
 * next pass comes within 1 ms while DPCs wait on the gate. */
/* The vblank edge's own lateness: the timer thread's sleep ends after the
 * edge by the scheduler's wake-up delay (up to a millisecond or more on a
 * busy 4-core machine), and the title's frame, its flip and the hold all
 * follow that raise: a 17.7 ms flip interval and a 15.7 one after it, a
 * yellow bar in the overlay's graph. The last stretch before a vblank edge
 * is spun (RECOMP_DEBUG=timer_spin_us; default 600 on Linux, 0 elsewhere:
 * sleep to the edge, as before), and RECOMP_TRACE=pacing prints how late
 * the raises were (Deck: 0 of 600 more than 0.5 ms late, max 0.38 ms). */
static uint64_t timer_spin_ns(void)
{
    static int64_t v = -1;
    if (v < 0) {
        const char *e = recomp_env(RENV_TIMER_SPIN);
        /* Default on Linux (the Steam Deck: no real-time policy for this
         * thread); macOS gives it a time-constraint policy, and Windows and
         * Android are unmeasured: as before there unless asked for. */
#if defined(__linux__) && !defined(__ANDROID__)
        const int64_t def = 600000;
#else
        const int64_t def = 0;
#endif
        v = e && *e ? (int64_t)strtoll(e, NULL, 10) * 1000 : def;
        if (v < 0) v = 0;
        if (v > 3000000) v = 3000000;
    }
    return (uint64_t)v;
}

static struct { uint64_t n, late250, late500, late1000, max_ns; } s_vbl_late;

static void kernel_timer_loop_ns(void)
{
    const uint64_t ms = 1000000u;
    uint64_t wait = 10 * ms, wake = 0;
    int wake_vbl = 0;           /* the wake is a vblank edge */
    /* A run that does not wait for the clock (host_time.h): the sleeps end
     * when the guest clock is moved to what they wait for. */
    const int warp = xbox_TimeWarpOn();
    const uint64_t spin = warp ? 0 : timer_spin_ns();
    const int trace = recomp_env(RENV_PACING_TRACE) != NULL;

    xbox_HostTimerThreadInit();
    for (;;) {
        uint64_t now, vbl_next, pt_next, target;
        long long now_ms, timer_due;
        int raised, ran, busy, fired, alarm;

        if (!warp && wake_vbl && spin && wait > 0) {
            /* Sleep to the spin's start, then spin to the edge. A DPC kick
             * (kernel_dpc_kick) ends either early: the sleep returns, the
             * spin sees the wake pending and takes it, and the loop goes
             * round to drain the DPC, as it does without the spin. */
            if (wait > spin)
                xbox_HostSleepWakeableNs(wait - spin);
            if (xbox_GuestNowNs() + spin >= wake)
                while (xbox_GuestNowNs() < wake) {
                    if (xbox_HostSleepWakePending()) {
                        xbox_HostSleepWakeableNs(0);
                        break;
                    }
                    xbox_CpuRelax();
                }
        } else if (warp) {
            if (wake)
                xbox_GuestSleepUntilNs(wake);
            else
                xbox_HostSleepNs(wait);
        } else if (xbox_ProfOn()) {
            long long t0 = xbox_ProfNowUs();
            xbox_HostSleepWakeableNs(wait);
            xbox_ProfCount(XBOX_PROF_SLEEP_OVER, xbox_ProfNowUs() - t0
                           - (long long)(wait / 1000u));
            xbox_ProfCount(XBOX_PROF_N_LOOPS, 1);
        } else {
            /* Ended early by a device model's DPC (kernel_dpc_kick). */
            xbox_HostSleepWakeableNs(wait);
        }
        xbox_HostWakeTick();              /* a sleep or a stop behind us? */
        now = xbox_GuestNowNs();
        raised = kernel_vblank_tick_ns(now, &vbl_next);
        if (raised && wake_vbl && !warp && now >= wake) {
            uint64_t l = now - wake;
            s_vbl_late.n++;
            if (l > 250000u) s_vbl_late.late250++;
            if (l > 500000u) s_vbl_late.late500++;
            if (l > 1000000u) s_vbl_late.late1000++;
            if (l > s_vbl_late.max_ns) s_vbl_late.max_ns = l;
            if (trace && s_vbl_late.n % 600u == 0) {
                fprintf(stderr, "[PACING] vblank raises (spin %llu us): of the last 600, "
                        "%llu more than 0.25 ms late, %llu more than 0.5 ms, %llu more than 1 ms;"
                        " max %.2f ms\n", (unsigned long long)(spin / 1000u),
                        (unsigned long long)s_vbl_late.late250, (unsigned long long)s_vbl_late.late500,
                        (unsigned long long)s_vbl_late.late1000, (double)s_vbl_late.max_ns / 1e6);
                memset(&s_vbl_late, 0, sizeof s_vbl_late);
            }
        }
        alarm = kernel_ptimer_tick(now, &pt_next);   /* the PTIMER alarm */
        /* Deferred work, before due timers; none started right before the
         * next vblank edge (not in a run that does not wait for the clock). */
        busy = kernel_drain_dpcs_before(&ran, warp ? 0 : vbl_next);
        if (ran)
            kernel_ptimer_ack();
        /* The alarm the callback just wrote, not the one before it. Also when
         * no DPC ran: the ISR or another thread may have written one. */
        if (kernel_ptimer_live())
            pt_next = xbox_PtimerPeek(&g_ptimer, kernel_nv2a_regs(),
                                      xbox_GuestNowNs());
        now_ms = kernel_clock_ms();
        fired = kernel_fire_timers(now_ms, &timer_due);
        /* A declined or not-callable vblank ran no DPC, but its PCRTC bits
         * changed all the same. */
        if (raised || alarm || ran || fired)
            xbox_SpinWake();

        now = xbox_GuestNowNs();
        target = now + 10 * ms;
        if (vbl_next) {
            /* Behind the grid (a late pass): catch up one vblank per
             * millisecond, as the millisecond loop did, not in a burst. */
            uint64_t v = vbl_next > now ? vbl_next : now + ms;
            if (v < target)
                target = v;
        }
        if (timer_due >= 0) {
            uint64_t t = now + (timer_due > now_ms
                                ? (uint64_t)(timer_due - now_ms) * ms : 0);
            if (t < target)
                target = t;
        }
        if (pt_next && pt_next < target)
            target = pt_next > now ? pt_next : now;
        if (busy && now + ms < target)
            target = now + ms;
        wait = target > now ? target - now : 0;
        wake = target;
        wake_vbl = vbl_next && target == vbl_next && vbl_next > now;
    }
}

static DWORD WINAPI kernel_timer_thread(LPVOID unused)
{
    int slot = xbox_worker_stack_alloc();

    (void)unused;
    xbox_log_thread_role("kernel-timer", 0);
    t_dpc_timer_thread = 1;
    xbox_CpuMarkDpcThread();    /* cpu=one: it runs DPCs on an idle CPU */
    if (slot < 0) {
        fprintf(stderr, "  [KERNEL] timer thread has no worker stack; "
                        "timer DPCs will not run\n");
        fflush(stderr);
        return 0;
    }
    g_esp = XBOX_WORKER_STACK_TOP(slot);
    {
        /* Its own TIB, for the same reason bridge_thread_main gives one to
         * every worker: a DPC routine with an SEH prologue reads fs:[0],
         * and a thread whose g_fs_base is zero faults inside the runtime
         * before the routine runs. */
        uint32_t tib = xbox_AllocThreadTib();
        if (!tib) {
            fprintf(stderr, "  [KERNEL] timer thread has no TIB; "
                            "timer DPCs will not run\n");
            fflush(stderr);
            return 0;
        }
        g_fs_base = tib;
    }

#ifdef _WIN32
    /* Sleep(1) is 15.6 ms on native Windows without this, which would make
     * the vblank_clock=ms schedule run at 32 Hz; the nanosecond loop sleeps
     * on a high-resolution waitable timer, and also wants it for the
     * fallback. Wine needs nothing. */
    {
        typedef unsigned (WINAPI *tbp_fn)(unsigned);
        HMODULE winmm = LoadLibraryA("winmm.dll");
        tbp_fn tbp = winmm ? (tbp_fn)(void *)GetProcAddress(winmm,
                                                           "timeBeginPeriod")
                           : NULL;
        if (tbp)
            tbp(1);
    }
#endif

    if (kernel_vblank_clock_ms())
        kernel_timer_loop_ms();
    else
        kernel_timer_loop_ns();
    return 0;
}

/* The lock and the timer thread, once: two guest threads can arm their first
 * timers at the same time, and the check-then-start this replaced let both
 * initialise the lock (one of them while the other held it) and start two
 * timer threads. InitOnceExecuteOnce, as g_dpc_lock does: Win32's on Windows,
 * the shim's (src/platform/win32_compat.c) elsewhere. After HP3-Recompiled
 * (Barthes-Recompiled/HP3-Recompiled ecd59ade, timer_init_once, MIT). */
static BOOL CALLBACK timer_init_once(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_timer_lock);
    InterlockedExchange(&g_timer_started, 1);
    CloseHandle(CreateThread(NULL, 0, kernel_timer_thread, NULL, 0, NULL));
    return TRUE;
}

static void timer_init(void)
{
    InitOnceExecuteOnce(&g_timer_once, timer_init_once, NULL, NULL);
}

/* One pass of the timer thread's: fire every timer due now. Returns how many
 * fired. The thread is the only caller in a title; tests/kernel_timer_race
 * calls it to play the timer thread, which a harness without a title's TLS
 * cannot run (kernel_timer_thread gives up without a TIB). */
int xbox_kernel_fire_due_timers(void)
{
    long long next_due;

    timer_init();
    return kernel_fire_timers(kernel_clock_ms(), &next_due);
}

/* Shared by KeSetTimer and KeSetTimerEx; period is 0 for the former. */
static void kernel_set_timer(uint32_t timer_va, long long due_100ns,
                             long period_ms, uint32_t dpc_va)
{
    long long delay_ms;
    int i, free_slot = -1;

    /* Negative: relative. Positive: an absolute system time (100 ns since
     * 1601), due when KeQuerySystemTime reaches it; one already past is due
     * at once. XACT arms its transition DPC this way, and treating that as
     * immediate fired it before anything was queued, so it never re-armed
     * and MA2's mission music stopped after its intro (LegendaryXP's MA2
     * port, MODLOG 2026-10-19). */
    if (due_100ns < 0) {
        delay_ms = (-due_100ns) / 10000;
    } else {
        LARGE_INTEGER now;
        xbox_KeQuerySystemTime(&now);
        delay_ms = due_100ns > now.QuadPart ? (due_100ns - now.QuadPart + 9999) / 10000 : 0;
    }
    uint32_t was_set = 0;
    HANDLE ev = ke_shadow_lookup(timer_va);

    timer_init();

    /* A freshly set timer starts unsignaled, like the real KeSetTimer --
     * its SignalState too, which a fire had left at 1 for good -- and is
     * reset in the same step that arms it, under the lock the expiry
     * signals under (kernel_fire_timers). Reset outside it, before the
     * arming, an expiry of the old arming that the timer thread had taken
     * but not yet signalled landed after the reset and signalled the new
     * arming at once. Reset after the arming, a timer due at once could
     * fire in between and the reset took the fire back (HP3-Recompiled's
     * lost expiry, which stopped Prisoner of Azkaban's game clock at its
     * first movie). */
    EnterCriticalSection(&g_timer_lock);
    if (ev) {
        ResetEvent(ev);
        BRIDGE_MEM32(timer_va + 4) = 0;
    }
    for (i = 0; i < XBOX_MAX_TIMERS; i++) {
        if (g_timers[i].timer_va == timer_va) { free_slot = i; was_set = 1; break; }
        if (!g_timers[i].timer_va && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) {
        g_timers[free_slot].timer_va  = timer_va;
        g_timers[free_slot].dpc_va    = dpc_va;
        g_timers[free_slot].due_ms    = kernel_clock_ms() + delay_ms;
        g_timers[free_slot].period_ms = period_ms;
    }
    LeaveCriticalSection(&g_timer_lock);

    g_eax = was_set;
}

static void bridge_KeSetTimer(void)
{
/* LARGE_INTEGER is two stack slots. */
    long long due = (long long)((uint64_t)STACK_ARG(1)
                              | ((uint64_t)STACK_ARG(2) << 32));
    kernel_set_timer(STACK_ARG(0), due, 0, STACK_ARG(3));
}

static void bridge_KeSetTimerEx(void)
{
    long long due = (long long)((uint64_t)STACK_ARG(1)
                              | ((uint64_t)STACK_ARG(2) << 32));
    kernel_set_timer(STACK_ARG(0), due, (long)STACK_ARG(3), STACK_ARG(4));
}

/* Drop a timer so it stops firing. Returns whether it was armed. */
int xbox_kernel_cancel_timer(uint32_t timer_va)
{
    int i, was_set = 0;

    /* Nothing armed before the first KeSetTimer, which creates the lock:
     * not worth starting the timer thread for. */
    if (!InterlockedCompareExchange(&g_timer_started, 0, 0))
        return 0;
    EnterCriticalSection(&g_timer_lock);
    for (i = 0; i < XBOX_MAX_TIMERS; i++)
        if (g_timers[i].timer_va == timer_va) {
            g_timers[i].timer_va = 0;
            was_set = 1;
        }
    LeaveCriticalSection(&g_timer_lock);
    return was_set;
}

/* ── ExQueryPoolBlockSize (ordinal 24) ────────────────────
 * ULONG ExQueryPoolBlockSize(PVOID PoolBlock)
 *
 * Returns the size of a pool memory block.
 * Since we use HeapAlloc, we can query the Windows heap.
 */
static void bridge_ExQueryPoolBlockSize(void)
{
    /* Pool blocks come from xbox_HeapAlloc, so the block table has the real
     * answer. It used to return a literal 0 on the theory that this is only
     * ever used for stats -- which is a guess about the caller, and a title
     * that sizes a copy from it copies nothing. */
    g_eax = xbox_HeapBlockSize(STACK_ARG(0));
}

/* ── RtlNtStatusToDosError (ordinal 301) ─────────────────
 * ULONG RtlNtStatusToDosError(NTSTATUS Status)
 *
 * Converts an NTSTATUS to a Win32 error code.
 */
static void bridge_RtlNtStatusToDosError(void)
{
    uint32_t status = STACK_ARG(0);

    /* Simple mapping of common status codes */
    switch (status) {
    case 0x00000000: g_eax = 0; break;          /* STATUS_SUCCESS → ERROR_SUCCESS */
    case 0xC0000034: g_eax = 2; break;          /* STATUS_OBJECT_NAME_NOT_FOUND → ERROR_FILE_NOT_FOUND */
    case 0xC000003A: g_eax = 3; break;          /* STATUS_OBJECT_PATH_NOT_FOUND → ERROR_PATH_NOT_FOUND */
    case 0xC0000022: g_eax = 5; break;          /* STATUS_ACCESS_DENIED → ERROR_ACCESS_DENIED */
    case 0xC0000008: g_eax = 6; break;          /* STATUS_INVALID_HANDLE → ERROR_INVALID_HANDLE */
    case 0xC0000017: g_eax = 8; break;          /* STATUS_NO_MEMORY → ERROR_NOT_ENOUGH_MEMORY */
    /* NtAllocateVirtualMemory at a base already in use: XAPI's VirtualAlloc
     * reports ERROR_INVALID_ADDRESS, as Win32's does (Xrecomp fc84381e). */
    case 0xC0000018: g_eax = 487; break;        /* STATUS_CONFLICTING_ADDRESSES → ERROR_INVALID_ADDRESS */
    case 0xC0000024: g_eax = 6; break;          /* STATUS_OBJECT_TYPE_MISMATCH → ERROR_INVALID_HANDLE */
    case 0xC000000D: g_eax = 87; break;         /* STATUS_INVALID_PARAMETER → ERROR_INVALID_PARAMETER */
    /* The informational and warning codes, which are not failures and must
     * not fall through to the generic answer.
     *
     * 317 is ERROR_MR_MID_NOT_FOUND -- "there is no message text for this
     * number" -- and as a default for a status nobody has mapped yet it is
     * honest. As an answer to "is this request still in flight?" it is not:
     * a caller comparing against ERROR_IO_PENDING gets "no" and takes the
     * branch for a request that never started.
     *
     * Shin Megami Tensei: Nine does exactly that. Its resource loader issues
     * a read, sees the call fail, asks for the error, and marks the object as
     * loading only when the answer is ERROR_IO_PENDING. With 317 the object
     * stayed idle, the poll that finishes the load returned "not started" on
     * every frame, and the title sat in its first boot state forever with
     * everything else working. */
    case 0x00000103: g_eax = 997; break;        /* STATUS_PENDING → ERROR_IO_PENDING */
    case 0x00000102: g_eax = 1460; break;       /* STATUS_TIMEOUT → ERROR_TIMEOUT */
    case 0x00000104: g_eax = 0; break;          /* STATUS_REPARSE → ERROR_SUCCESS */
    case 0x80000005: g_eax = 234; break;        /* STATUS_BUFFER_OVERFLOW → ERROR_MORE_DATA */
    case 0x80000006: g_eax = 18; break;         /* STATUS_NO_MORE_FILES → ERROR_NO_MORE_FILES */
    case 0xC0000011: g_eax = 38; break;         /* STATUS_END_OF_FILE → ERROR_HANDLE_EOF */
    case 0xC0000023: g_eax = 122; break;        /* STATUS_BUFFER_TOO_SMALL → ERROR_INSUFFICIENT_BUFFER */
    case 0xC0000035: g_eax = 183; break;        /* STATUS_OBJECT_NAME_COLLISION → ERROR_ALREADY_EXISTS */
    case 0xC00000BB: g_eax = 50; break;         /* STATUS_NOT_SUPPORTED → ERROR_NOT_SUPPORTED */

    default:         g_eax = 317; break;         /* ERROR_MR_MID_NOT_FOUND (generic) */
    }
}

/* ── File I/O bridge helpers ─────────────────────────────── */

/*
 * Xbox structures use 32-bit pointers. On Win64, the C structs
 * (XBOX_OBJECT_ATTRIBUTES, etc.) have 64-bit pointers, so we can't
 * cast Xbox memory to them directly. Instead, parse the 32-bit
 * Xbox layout manually:
 *
 * XBOX_OBJECT_ATTRIBUTES (12 bytes):
 *   offset 0: RootDirectory  (uint32_t)
 *   offset 4: ObjectName     (uint32_t, Xbox VA to ANSI_STRING)
 *   offset 8: Attributes     (uint32_t)
 *
 * XBOX_ANSI_STRING (8 bytes):
 *   offset 0: Length          (uint16_t)
 *   offset 2: MaximumLength   (uint16_t)
 *   offset 4: Buffer          (uint32_t, Xbox VA to char[])
 *
 * XBOX_IO_STATUS_BLOCK (8 bytes):
 *   offset 0: Status          (uint32_t)
 *   offset 4: Information     (uint32_t)
 */

/* Extract the ANSI path string from an Xbox OBJECT_ATTRIBUTES */
static const char* bridge_get_xbox_path(uint32_t obj_attrs_va)
{
    uint32_t ansi_str_va, buf_va;
    if (!obj_attrs_va) return NULL;
    ansi_str_va = BRIDGE_MEM32(obj_attrs_va + 4);
    if (!ansi_str_va) return NULL;
    buf_va = BRIDGE_MEM32(ansi_str_va + 4);
    if (!buf_va) return NULL;
    /* XDK directory searches pass a counted prefix of "directory\\*".
     * The byte after Length need not be NUL or part of the object name. */
    static RECOMP_TLS char path[65536];
    uint16_t length=BRIDGE_MEM16(ansi_str_va);
    if(length>BRIDGE_MEM16(ansi_str_va+2)) return NULL;
    /* Length <= MaximumLength says the string is self-consistent; it does not
     * say the buffer it names is inside the mapping. Without this, a string
     * near the top of guest memory reads up to 64 KB off the end. */
    if (length && !bridge_va_mapped(buf_va, length)) return NULL;
    memcpy(path,XBOX_TO_NATIVE(buf_va),length);
    path[length]='\0';
    return path;
}

/* Write NTSTATUS + Information into Xbox IO_STATUS_BLOCK */
static void bridge_write_iostatus(uint32_t ios_va, NTSTATUS status, uint32_t info)
{
    if (ios_va) {
        BRIDGE_MEM32(ios_va + 0) = (uint32_t)status;
        BRIDGE_MEM32(ios_va + 4) = info;
    }
}

/*
 * Handle table.
 *
 * Xbox memory only has 32-bit handle slots, but native HANDLEs are 64-bit
 * pointers (win32_compat objects, or real Win32 handles on Windows). Map
 * 32-bit tokens <-> native HANDLEs so a handle survives a round-trip through
 * Xbox memory. Tokens carry a tag in the high byte so they never collide
 * with the synthetic handles (0xDEAD0001 / 0xBEEF0010) used elsewhere.
 */
#define BRIDGE_HANDLE_TAG  0x48000000u
#define BRIDGE_HANDLE_MASK 0x00FFFFFFu
#define BRIDGE_HANDLE_MAX  16384
/* thobj_* above spell these out because it comes first. */
typedef char thobj_tag_matches[(BRIDGE_HANDLE_TAG == 0x48000000u &&
                                BRIDGE_HANDLE_MAX == 16384) ? 1 : -1];
static HANDLE s_handle_table[BRIDGE_HANDLE_MAX];

/* Every guest thread allocates and frees tokens. Without a lock, two threads
 * that ask at the same moment can both take the same free slot and get the
 * same token for different HANDLEs. A title hit that: one token named both a
 * new loader thread and a file a worker had open. When the worker closed its
 * file, the thread lost its guest object, and the main thread's
 * GetExitCodeThread poll never saw the thread end. */
static volatile LONG s_handle_lock;

static void handle_lock(void)
{
    while (InterlockedCompareExchange(&s_handle_lock, 1, 0) != 0)
        SwitchToThread();
}

static void handle_unlock(void) { InterlockedExchange(&s_handle_lock, 0); }

/* Where the search for a free slot starts: the slot after the last one
 * handed out. A slot that was just freed is the last one to be taken again.
 *
 * Taking the lowest free slot gave the next open the token of the handle
 * closed just before it. A title whose threads overlap on one handle -- one
 * closes it while another is still between two calls that name it (a seek
 * made of a position query and a position set, a read queued on a stream
 * whose close has run) -- then reached whatever file opened next, and on a
 * host whose threads really run at once that window is open. Burnout 3 on
 * the Steam Deck with a custom soundtrack (GitHub #17, BO-221): the loading
 * screen's sound bank, sound\single.awd, read its first sector and then hit
 * the end of the 706560-byte file at offset 2048; its header was parsed from
 * the sector that never came and the bank loader took a float for a table
 * index (SIGSEGV in sub_001F6B20). The same log has the race music's
 * stream hit the end of a 9 MB wave bank after 260 KB, right after a car
 * model was read to its end: the shape of one handle reaching another
 * file. The title's main thread seeks and closes handles that its file
 * thread opens and reads, and with a custom soundtrack it also opens the
 * soundtrack database on every song. With the slots
 * taken in turn, a stale token names no object for the next 16383 handles:
 * its call fails with STATUS_INVALID_HANDLE, as a closed handle does on the
 * console, and the file that opened since is left alone. */
static int s_handle_next = 1;

/* A token for h. The same HANDLE normally gets the same token. A duplicate
 * must not: on POSIX, DuplicateHandle returns its source pointer with one
 * more reference. If the duplicate shared the source's token, NtClose on
 * either one would clear the slot that both of them use. */
static uint32_t bridge_handle_token_ex(HANDLE h, int fresh)
{
    int i, n;
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    handle_lock();
    for (i = 1; !fresh && i < BRIDGE_HANDLE_MAX; i++)
        if (s_handle_table[i] == h) {
            handle_unlock();
            return BRIDGE_HANDLE_TAG | (uint32_t)i;
        }
    for (n = 1, i = s_handle_next; n < BRIDGE_HANDLE_MAX; n++) {
        if (s_handle_table[i] == NULL) {
            s_handle_table[i] = h;
            s_handle_next = i + 1 < BRIDGE_HANDLE_MAX ? i + 1 : 1;
            handle_unlock();
            return BRIDGE_HANDLE_TAG | (uint32_t)i;
        }
        i = i + 1 < BRIDGE_HANDLE_MAX ? i + 1 : 1;
    }
    handle_unlock();
    fprintf(stderr, "  [BRIDGE] handle table full\n");
    return 0;
}

static uint32_t bridge_handle_token(HANDLE h)
{
    return bridge_handle_token_ex(h, 0);
}

/* Store a native HANDLE into a 32-bit Xbox memory slot (as a token). */
static void bridge_write_handle(uint32_t handle_va, HANDLE h)
{
    if (handle_va)
        BRIDGE_MEM32(handle_va) = bridge_handle_token(h);
}

/* An untagged token as a native HANDLE. The guest's pseudo-handles,
 * NtCurrentProcess() (-1) and NtCurrentThread() (-2), are 32-bit negative
 * values; zero-extending them gives 0x00000000FFFFFFFF / ...FFFE, which no
 * 64-bit host treats as "the current process/thread". Windows fails
 * DuplicateHandle on it, and the POSIX shim dereferences it as an object.
 * Sign-extend those two so they reach the host as its own pseudo-handles.
 * Every other untagged value is a synthetic/dummy handle and passes through
 * unchanged. */
static HANDLE bridge_untagged_handle(uint32_t token)
{
    if (token == 0xFFFFFFFFu || token == 0xFFFFFFFEu)
        return (HANDLE)(intptr_t)(int32_t)token;
    return (HANDLE)(uintptr_t)token;
}

/* Resolve a 32-bit Xbox handle slot back to a native HANDLE. */
static HANDLE bridge_read_handle(uint32_t va)
{
    uint32_t token = BRIDGE_MEM32(va);
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        return (i > 0 && i < BRIDGE_HANDLE_MAX) ? s_handle_table[i] : NULL;
    }
    return bridge_untagged_handle(token);
}

/* Resolve a token to a HANDLE and release its table slot (for NtClose). */
/* Resolve a handle token passed BY VALUE, without consuming it.
 *
 * Three accessors, easily confused, and confusing two of them broke all file
 * I/O: bridge_read_handle(va) reads a token *from memory* and suits a PHANDLE
 * out-parameter; bridge_take_handle(token) resolves and CLEARS the table slot,
 * which is NtClose semantics; this one resolves and leaves the slot alone,
 * which is what every by-value HANDLE argument needs.
 *
 * NtSetInformationFile and friends take the handle by value, but were calling
 * bridge_read_handle on it -- dereferencing the token as if it were an address.
 * Halo created its save file successfully and then failed the very next call,
 * which surfaced as "couldn't open or create saved game file". */
static volatile LONG s_stale_uses;

/* The count of stale uses, once, at the end of the run (atexit, and the exit
 * hook for the ends that skip it). */
static void bridge_stale_report(void)
{
    static volatile LONG done;
    LONG n = s_stale_uses;
    if (n > 0 && InterlockedExchange(&done, 1) == 0)
        fprintf(stderr, "  [HANDLE] %ld stale handle use%s in this run\n",
                (long)n, n == 1 ? "" : "s");
}
static void bridge_stale_exit_hook(const char *why) { (void)why; bridge_stale_report(); }

static HANDLE bridge_resolve_handle(uint32_t token)
{
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        HANDLE h = (i > 0 && i < BRIDGE_HANDLE_MAX) ? s_handle_table[i] : NULL;
        if (!h) {
            /* A tagged token that names no object: a handle the guest closed
             * (or never opened) and still uses. With the slots handed out in
             * turn this is how a stale token shows (BO-221). A few lines and
             * a count at the end; the print is under the diagnostic gate,
             * like [READ] and [FILE]. */
            LONG n = InterlockedIncrement(&s_stale_uses);
            if (n == 1) {
                atexit(bridge_stale_report);
                recomp_exit_hook_add(bridge_stale_exit_hook);
            }
            if (n <= 8)
                fprintf(stderr, "  [HANDLE] stale handle 0x%08X used from 0x%06X"
                        " (closed or never opened) -> INVALID_HANDLE\n",
                        token, g_xbox_kernel_caller);
        }
        return h;
    }
    return bridge_untagged_handle(token);
}

static HANDLE bridge_take_handle(uint32_t token)
{
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        if (i > 0 && i < BRIDGE_HANDLE_MAX) {
            HANDLE h;
            handle_lock();
            h = s_handle_table[i];
            s_handle_table[i] = NULL;
            handle_unlock();
            return h;
        }
    }
    return NULL;   /* untagged -> not a table handle, do not close */
}

/* The table's host handle for a token, left in place (no stale-use note). */
static HANDLE bridge_peek_handle(uint32_t token)
{
    uint32_t i = token & BRIDGE_HANDLE_MASK;
    HANDLE h = NULL;

    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG && i > 0 && i < BRIDGE_HANDLE_MAX) {
        handle_lock();
        h = s_handle_table[i];
        handle_unlock();
    }
    return h;
}

/* ── Guest file objects (D4, 2026-12-21) ─────────────
 *
 * A title reaches IoQueryFileInformation (75) and IoQueryVolumeInformation
 * (76) with a FILE_OBJECT pointer it got from ObReferenceObjectByHandle on a
 * file handle (Galleon calls 76). File handles had no guest body, so the
 * reference wrote NULL and both calls failed.
 *
 * Handles and objects are kept apart, as NT keeps them:
 *
 *     guest handle tokens --+
 *                           +-- open file object (here) -- host file handle
 *     guest FILE_OBJECT ----+
 *
 * An open file object is made on the first reference of a file token, or
 * when a file token is duplicated (so the duplicate and the original lead to
 * the same object, and one pointer, as NtDuplicateObject's do on the
 * console). Independent opens of one name stay separate objects. Its guest
 * body, an OBJECT_HEADER and the FILE_OBJECT after it, is made lazily on the
 * first ObReferenceObjectByHandle and kept until the object goes. Counts are
 * separate: open handles, and pointer references (ObReferenceObjectByHandle,
 * ObfReferenceObject; ObfDereferenceObject drops one). The object, its body
 * and its host handle go when both are 0: a title may close the handle and
 * query through the pointer it still holds. The host handle the object
 * keeps is the one it was made from; when that token is closed while the
 * object is still needed, the close of the host handle waits for the
 * object's end.
 *
 * Layout (nxdk lib/xboxkrnl/xboxkrnl.h, CC0 [verified: the struct text,
 * 2026-12-21]; offsets are the 32-bit MSVC ones that struct gives, with
 * LARGE_INTEGER 8-aligned [guess: not measured on a console]):
 *   OBJECT_HEADER  +0 PointerCount, +4 HandleCount, +8 Type, +0xC Flags, +0x10 body
 *   FILE_OBJECT    +0 Type (CSHORT), +2 access/share bits, +3 Flags,
 *                  +4 DeviceObject, +8 FsContext, +0xC FsContext2,
 *                  +0x10 FinalStatus, +0x18 CurrentByteOffset,
 *                  +0x20 RelatedFileObject, +0x24 CompletionContext,
 *                  +0x28 LockCount, +0x2C Lock (KEVENT), +0x3C Event (KEVENT)
 * Filled: Type 5 (NT's IO_TYPE_FILE [guess: the Xbox value is not
 * checked]), Flags FO_SYNCHRONOUS_IO 0x02 for a synchronous handle (NT's
 * value [guess]), CurrentByteOffset (from the host at each reference and
 * query), the two events as empty KEVENTs, the header's counts and type
 * (&IoFileObjectType). DeviceObject, FsContext, the access bits and the
 * rest are 0: there is no guest device or file-system context to point at,
 * and never a host pointer.
 */
#define FOBJ_MAX        512
#define FOBJ_SLOT       0x80u     /* header 0x10 + FILE_OBJECT 0x4C, rounded */
#define FOBJ_HDR        0x10u
#define FOBJ_BODY_SIZE  0x4Cu
#define FO_TYPE         0x00u
#define FO_FLAGS        0x03u
#define FO_OFFSET       0x18u
#define FO_LOCKCOUNT    0x28u
#define FO_LOCK         0x2Cu
#define FO_EVENT        0x3Cu
#define FO_SYNCHRONOUS_IO 0x02u
#define IO_TYPE_FILE    5u

typedef struct {
    int      used;
    HANDLE   host;        /* the host handle the object answers through */
    int      host_owned;  /* its token closed: the object closes it at its end */
    LONG     handles;     /* guest tokens open on it */
    LONG     refs;        /* pointer references */
    int      sync;        /* opened for synchronous I/O */
    uint32_t va;          /* guest OBJECT_HEADER; 0 until first referenced */
} fobj_t;

static fobj_t   s_fobj[FOBJ_MAX];
static uint16_t s_token_fobj[BRIDGE_HANDLE_MAX];   /* token index -> slot + 1 */
static uint32_t s_fobj_spare[FOBJ_MAX];            /* bodies to reuse */
static int      s_fobj_spare_n;
static volatile LONG s_fobj_lock;
/* Every body lies in [lo, hi): a page of bodies is never freed, so the range
 * only grows, and it does before a body in the new part is handed out. */
static volatile LONG s_fobj_lo = -1, s_fobj_hi;   /* addresses, read as uint32_t */

/* Certainly not a file object's body, said without the lock or the table: a
 * title dereferences its threads and events far more often than its files
 * (Maximum Chase: 0.09 ms a frame of the Steam Deck in fobj_of_body's scan
 * [verified: frametime .pcs, 2026-12-22]). */
static int fobj_elsewhere(uint32_t body)
{
    return body < (uint32_t)InterlockedCompareExchange(&s_fobj_lo, 0, 0)
        || body >= (uint32_t)InterlockedCompareExchange(&s_fobj_hi, 0, 0);
}

static void fobj_lock(void)
{
    while (InterlockedCompareExchange(&s_fobj_lock, 1, 0) != 0)
        SwitchToThread();
}

static void fobj_unlock(void) { InterlockedExchange(&s_fobj_lock, 0); }

static uint32_t fobj_type_va(void)
{
    return XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE;
}

/* Slot of a token, or -1. Lock held. */
static int fobj_of_token(uint32_t token)
{
    uint32_t i = token & BRIDGE_HANDLE_MASK;

    if ((token & 0xFF000000u) != BRIDGE_HANDLE_TAG || !i || i >= BRIDGE_HANDLE_MAX)
        return -1;
    return (int)s_token_fobj[i] - 1;
}

static void fobj_map(uint32_t token, int slot)
{
    uint32_t i = token & BRIDGE_HANDLE_MASK;

    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG && i && i < BRIDGE_HANDLE_MAX)
        s_token_fobj[i] = (uint16_t)(slot + 1);
}

/* Slot of a body pointer (the FILE_OBJECT, not its header), or -1. Lock held. */
static int fobj_of_body(uint32_t body)
{
    int i;

    if (!body)
        return -1;
    for (i = 0; i < FOBJ_MAX; i++)
        if (s_fobj[i].used && s_fobj[i].va && s_fobj[i].va + FOBJ_HDR == body)
            return i;
    return -1;
}

/* The token's object, made for a file token that has none when `make`.
 * -1 for a token that is no file. */
static int fobj_for_token(uint32_t token, int make)
{
    HANDLE h = NULL;
    uint32_t i = token & BRIDGE_HANDLE_MASK;
    int slot, k;

    if ((token & 0xFF000000u) != BRIDGE_HANDLE_TAG || !i || i >= BRIDGE_HANDLE_MAX)
        return -1;
    fobj_lock();
    slot = fobj_of_token(token);
    fobj_unlock();
    if (slot >= 0 || !make)
        return slot;

    handle_lock();
    h = s_handle_table[i];
    handle_unlock();
    if (!xbox_FileHandleIsFile(h))
        return -1;

    fobj_lock();
    slot = fobj_of_token(token);        /* another thread may have made it */
    if (slot < 0) {
        for (k = 0; k < FOBJ_MAX && s_fobj[k].used; k++)
            ;
        if (k < FOBJ_MAX) {
            memset(&s_fobj[k], 0, sizeof s_fobj[k]);
            s_fobj[k].used = 1;
            s_fobj[k].host = h;
            s_fobj[k].handles = 1;
            s_fobj[k].sync = !bridge_handle_is_async(token);
            fobj_map(token, k);
            slot = k;
        }
    }
    fobj_unlock();
    if (slot < 0) {
        static volatile LONG said;
        if (InterlockedExchange(&said, 1) == 0)
            fprintf(stderr, "  [KERNEL] more than %d file objects referenced at once:"
                            " later ones get no guest body\n", FOBJ_MAX);
    }
    return slot;
}

/* The guest-visible counts and position. Lock held. */
static void fobj_publish(int slot)
{
    fobj_t *o = &s_fobj[slot];
    long long at;

    if (!o->va)
        return;
    BRIDGE_MEM32(o->va + 0) = (uint32_t)(o->refs + o->handles);   /* PointerCount */
    BRIDGE_MEM32(o->va + 4) = (uint32_t)o->handles;               /* HandleCount */
    at = xbox_FileHandleTell(o->host);
    if (at >= 0) {
        BRIDGE_MEM32(o->va + FOBJ_HDR + FO_OFFSET)     = (uint32_t)at;
        BRIDGE_MEM32(o->va + FOBJ_HDR + FO_OFFSET + 4) = (uint32_t)((unsigned long long)at >> 32);
    }
}

/* Lock held. */
static uint32_t fobj_body_alloc(void)
{
    uint32_t page, k;

    if (s_fobj_spare_n > 0)
        return s_fobj_spare[--s_fobj_spare_n];
    page = xbox_ContiguousAllocEx(0x1000, 0x1000, 0, 0xFFFFFFFFu);
    if (!page)
        return 0;
    if (page < (uint32_t)s_fobj_lo)
        InterlockedExchange(&s_fobj_lo, (LONG)page);
    if (page + 0x1000u > (uint32_t)s_fobj_hi)
        InterlockedExchange(&s_fobj_hi, (LONG)(page + 0x1000u));
    for (k = 1; k < 0x1000u / FOBJ_SLOT && s_fobj_spare_n < FOBJ_MAX; k++)
        s_fobj_spare[s_fobj_spare_n++] = page + k * FOBJ_SLOT;
    return page;
}

/* An empty KEVENT (DISPATCHER_HEADER: Type, Absolute, Size in dwords,
 * Inserted, SignalState, WaitListHead pointing at itself). */
static void fobj_kevent(uint32_t va, uint8_t type)
{
    BRIDGE_MEM8(va + 0)  = type;
    BRIDGE_MEM8(va + 2)  = 4;
    BRIDGE_MEM32(va + 4) = 0;
    BRIDGE_MEM32(va + 8)  = va + 8;
    BRIDGE_MEM32(va + 12) = va + 8;
}

/* One more pointer reference on the token's object (looked up again under
 * the lock, so a close that raced the lookup in fobj_for_token is seen);
 * the body, made if need be. Its FILE_OBJECT pointer, or 0 when the token
 * has no object any more or there is no guest memory for one. */
static uint32_t fobj_reference(uint32_t token)
{
    fobj_t *o;
    uint32_t va;
    int slot;

    fobj_lock();
    slot = fobj_of_token(token);
    if (slot < 0) {
        fobj_unlock();
        return 0;
    }
    o = &s_fobj[slot];
    if (!o->va) {
        va = fobj_body_alloc();
        if (!va) {
            fobj_unlock();
            return 0;
        }
        memset(XBOX_TO_NATIVE(va), 0, FOBJ_SLOT);
        BRIDGE_MEM32(va + 8) = fobj_type_va();                        /* header Type */
        BRIDGE_MEM16(va + FOBJ_HDR + FO_TYPE) = IO_TYPE_FILE;
        BRIDGE_MEM8(va + FOBJ_HDR + FO_FLAGS) = o->sync ? FO_SYNCHRONOUS_IO : 0;
        BRIDGE_MEM32(va + FOBJ_HDR + FO_LOCKCOUNT) = 0xFFFFFFFFu;     /* -1, no holder [guess: NT's] */
        fobj_kevent(va + FOBJ_HDR + FO_LOCK, 1);                      /* SynchronizationEvent */
        fobj_kevent(va + FOBJ_HDR + FO_EVENT, 0);                     /* NotificationEvent */
        o->va = va;
    }
    o->refs++;
    fobj_publish(slot);
    va = o->va + FOBJ_HDR;
    fobj_unlock();
    return va;
}

/* The object is gone when nothing holds it. Returns the host handle the
 * caller must close (outside the lock), or NULL. Lock held. */
static HANDLE fobj_settle(int slot)
{
    fobj_t *o = &s_fobj[slot];
    HANDLE close_it = NULL;

    if (o->handles > 0 || o->refs > 0) {
        fobj_publish(slot);
        return NULL;
    }
    if (o->host_owned)
        close_it = o->host;
    if (o->va) {
        BRIDGE_MEM32(o->va + 0) = 0;
        BRIDGE_MEM32(o->va + 4) = 0;
        if (s_fobj_spare_n < FOBJ_MAX)
            s_fobj_spare[s_fobj_spare_n++] = o->va;
    }
    memset(o, 0, sizeof *o);
    return close_it;
}

/* ObfDereferenceObject on a FILE_OBJECT pointer. 1 when it was one. */
static int fobj_dereference(uint32_t body)
{
    HANDLE close_it = NULL;
    int slot;

    if (fobj_elsewhere(body))
        return 0;
    fobj_lock();
    slot = fobj_of_body(body);
    if (slot >= 0) {
        if (s_fobj[slot].refs > 0)
            s_fobj[slot].refs--;
        close_it = fobj_settle(slot);
    }
    fobj_unlock();
    if (close_it)
        xbox_NtClose(close_it);
    return slot >= 0;
}

/* ObfReferenceObject on a FILE_OBJECT pointer. */
static void fobj_add_ref(uint32_t body)
{
    int slot;

    if (fobj_elsewhere(body))
        return;
    fobj_lock();
    slot = fobj_of_body(body);
    if (slot >= 0) {
        s_fobj[slot].refs++;
        fobj_publish(slot);
    }
    fobj_unlock();
}

/* NtClose of `token`, whose host handle is `h`: 1 when the object keeps h
 * open (the bridge must not close it now). */
static int fobj_token_closed(uint32_t token, HANDLE h)
{
    HANDLE close_it = NULL;
    int slot, keep = 0;

    fobj_lock();
    slot = fobj_of_token(token);
    if (slot >= 0) {
        fobj_t *o = &s_fobj[slot];
        s_token_fobj[token & BRIDGE_HANDLE_MASK] = 0;
        if (o->handles > 0)
            o->handles--;
        if (h == o->host && !o->host_owned && (o->handles > 0 || o->refs > 0)) {
            o->host_owned = 1;
            keep = 1;
        }
        close_it = fobj_settle(slot);
    }
    fobj_unlock();
    if (close_it)
        xbox_NtClose(close_it);
    return keep;
}

/* NtDuplicateObject made `dst` from `src`: a file's duplicate leads to the
 * same object. (DUPLICATE_CLOSE_SOURCE on a file is done by the bridge as a
 * plain duplicate and then an NtClose of the source, so the object's host
 * handle is never closed under it.) */
static void fobj_duplicated(uint32_t src, uint32_t dst)
{
    int slot;

    if (fobj_for_token(src, 1) < 0)
        return;
    fobj_lock();
    slot = fobj_of_token(src);
    if (slot >= 0) {
        fobj_map(dst, slot);
        s_fobj[slot].handles++;
        fobj_publish(slot);
    }
    fobj_unlock();
}

/* A file token: one the object table would give an object. */
static int fobj_is_file_token(uint32_t token)
{
    uint32_t i = token & BRIDGE_HANDLE_MASK;
    HANDLE h;

    if ((token & 0xFF000000u) != BRIDGE_HANDLE_TAG || !i || i >= BRIDGE_HANDLE_MAX)
        return 0;
    handle_lock();
    h = s_handle_table[i];
    handle_unlock();
    return xbox_FileHandleIsFile(h);
}

/* The host handle behind a FILE_OBJECT pointer, held by one more reference
 * for the length of a query (fobj_unpin drops it), or NULL. */
static HANDLE fobj_pin(uint32_t body)
{
    HANDLE h = NULL;
    int slot;

    fobj_lock();
    slot = fobj_of_body(body);
    if (slot >= 0) {
        s_fobj[slot].refs++;
        h = s_fobj[slot].host;
    }
    fobj_unlock();
    return h;
}

static void fobj_unpin(uint32_t body)
{
    fobj_dereference(body);
}

/* ── Named events, semaphores and mutants ────────────────────
 *
 * NtCreateEvent, NtCreateSemaphore and NtCreateMutant ignored their
 * ObjectAttributes, so two CreateEvent("x") calls made two events and the
 * second caller never saw the first's SetEvent; ObOpenObjectByName (XAPI's
 * OpenEvent / OpenSemaphore / OpenMutex) returned success and wrote no
 * handle. Now a name is kept, as the object manager keeps it in
 * \BaseNamedObjects (XAPI's ObWin32NamedObjectsDirectory(), handle -4):
 *   - a create of a name that exists, with OBJ_OPENIF (XAPI always passes
 *     it), opens the existing object and returns STATUS_OBJECT_NAME_EXISTS
 *     (XAPI then sets ERROR_ALREADY_EXISTS); without OBJ_OPENIF it fails
 *     with STATUS_OBJECT_NAME_COLLISION; of another type,
 *     STATUS_OBJECT_TYPE_MISMATCH;
 *   - ObOpenObjectByName finds it (STATUS_OBJECT_NAME_NOT_FOUND if not, a
 *     mismatch if the ObjectType asked for is another);
 *   - the name goes when the last handle to the object is closed.
 * Names compare case-insensitively (OBJ_CASE_INSENSITIVE is what XAPI's
 * callers get). [verified: nxdk lib/winapi/sync.c (MIT) CreateEventA /
 * CreateMutexA / CreateSemaphore pass OBJ_OPENIF and -4 and map
 * STATUS_OBJECT_NAME_EXISTS; nxdk xboxkrnl.h OBJ_OPENIF 0x80. The rest is
 * NT's object manager, ReactOS ObpCreateHandle / ObInsertObject read for
 * behaviour only. Lead: the 2026-12-13 sweep's L85 (xbased 377c1211, GPL,
 * idea only; Chicago Enforcer names its objects).] The root directory
 * token is part of the key; only names in one directory meet. */
#define NAMED_MAX      128
#define NAMED_HANDLES  1024
#define NAMED_LEN      96
#define XOBJ_OPENIF    0x80u
#define STATUS_OBJECT_NAME_EXISTS_   0x40000000u
#define STATUS_OBJECT_TYPE_MISMATCH_ 0xC0000024u

static struct {
    char     name[NAMED_LEN];   /* "" = free */
    uint32_t root;
    int      kind;
    HANDLE   host;               /* the first handle's object */
    int      handles;            /* open guest handles to it */
} s_named[NAMED_MAX];
static struct { HANDLE h; int idx; } s_named_h[NAMED_HANDLES];   /* h NULL: free */
static volatile LONG s_named_lock, s_named_n;   /* s_named_n: tracked handles */

static void named_lock(void)
{
    while (InterlockedCompareExchange(&s_named_lock, 1, 0) != 0)
        SwitchToThread();
}

static void named_unlock(void) { InterlockedExchange(&s_named_lock, 0); }

/* The name in a guest OBJECT_ATTRIBUTES (+0 RootDirectory, +4 ObjectName,
 * +8 Attributes; ANSI_STRING +0 Length, +4 Buffer). 0 when it has none. */
static int named_read(uint32_t oa_va, char *out, uint32_t *root, uint32_t *attrs)
{
    uint32_t str, buf, len, i;

    if (!oa_va || !(str = BRIDGE_MEM32(oa_va + 4)))
        return 0;
    len = BRIDGE_MEM16(str);
    buf = BRIDGE_MEM32(str + 4);
    if (!len || !buf || len >= NAMED_LEN)
        return 0;
    for (i = 0; i < len; i++) {
        char c = (char)BRIDGE_MEM8(buf + i);
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    out[len] = 0;
    *root = BRIDGE_MEM32(oa_va);
    *attrs = BRIDGE_MEM32(oa_va + 8);
    return 1;
}

static int named_find(const char *name, uint32_t root)   /* lock held */
{
    int i;
    for (i = 0; i < NAMED_MAX; i++)
        if (s_named[i].name[0] && s_named[i].root == root
                && strcmp(s_named[i].name, name) == 0)
            return i;
    return -1;
}

static void named_track(HANDLE h, int idx)   /* lock held */
{
    int i;
    for (i = 0; i < NAMED_HANDLES; i++)
        if (!s_named_h[i].h) {
            s_named_h[i].h = h;
            s_named_h[i].idx = idx;
            s_named[idx].handles++;
            InterlockedIncrement(&s_named_n);
            return;
        }
}

/* Before a create (create = 1) or for ObOpenObjectByName (0): a name that
 * exists is opened here -- a new handle to its object written to
 * handle_va -- and the status returned. 0xFFFFFFFF: no name, or (create)
 * a new name, and the caller creates. */
static uint32_t named_open_existing(uint32_t oa_va, int kind, uint32_t handle_va,
                                    int create)
{
    char name[NAMED_LEN];
    uint32_t root, attrs;
    HANDLE dup = NULL;
    int i;

    if (!named_read(oa_va, name, &root, &attrs))
        return 0xFFFFFFFFu;
    named_lock();
    i = named_find(name, root);
    if (i < 0) {
        named_unlock();
        return create ? 0xFFFFFFFFu : (uint32_t)STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (kind && s_named[i].kind != kind) {
        named_unlock();
        return STATUS_OBJECT_TYPE_MISMATCH_;
    }
    if (create && !(attrs & XOBJ_OPENIF)) {
        named_unlock();
        return (uint32_t)STATUS_OBJECT_NAME_COLLISION;
    }
    if (!DuplicateHandle(GetCurrentProcess(), s_named[i].host, GetCurrentProcess(),
                         &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) || !dup) {
        named_unlock();
        return (uint32_t)STATUS_INSUFFICIENT_RESOURCES;
    }
    named_track(dup, i);
    named_unlock();
    /* Its own token: on POSIX a duplicate is the same pointer, and a shared
     * token would be cleared by either handle's NtClose. */
    if (handle_va)
        BRIDGE_MEM32(handle_va) = bridge_handle_token_ex(dup, 1);
    return create ? STATUS_OBJECT_NAME_EXISTS_ : 0;
}

/* After a create that made a new object with a name. */
static void named_created(uint32_t oa_va, int kind, HANDLE h)
{
    char name[NAMED_LEN];
    uint32_t root, attrs;
    int i;

    if (!h || !named_read(oa_va, name, &root, &attrs))
        return;
    named_lock();
    for (i = 0; i < NAMED_MAX; i++)
        if (!s_named[i].name[0]) {
            memcpy(s_named[i].name, name, sizeof name);
            s_named[i].root = root;
            s_named[i].kind = kind;
            s_named[i].host = h;
            s_named[i].handles = 0;
            named_track(h, i);
            break;
        }
    named_unlock();
}

/* NtClose of a host handle: the name goes with the object's last handle. */
static void named_closed(HANDLE h)
{
    int i;

    if (!h || !InterlockedCompareExchange(&s_named_n, 0, 0))
        return;                          /* no named handle open: one load */
    named_lock();
    for (i = 0; i < NAMED_HANDLES; i++)
        if (s_named_h[i].h == h) {
            int k = s_named_h[i].idx;
            s_named_h[i].h = NULL;
            InterlockedDecrement(&s_named_n);
            if (--s_named[k].handles <= 0)
                s_named[k].name[0] = 0;
            else if (s_named[k].host == h) {
                /* Another handle keeps the object: name that one. */
                int j;
                for (j = 0; j < NAMED_HANDLES; j++)
                    if (s_named_h[j].h && s_named_h[j].idx == k) {
                        s_named[k].host = s_named_h[j].h;
                        break;
                    }
            }
            break;
        }
    named_unlock();
}

/* Build a native OBJECT_ATTRIBUTES wrapping the translated Xbox path. */
static void bridge_build_oa(uint32_t obj_attrs_va,
                            XBOX_OBJECT_ATTRIBUTES* oa, XBOX_ANSI_STRING* name)
{
    const char* path = bridge_get_xbox_path(obj_attrs_va);
    name->Buffer        = (PCHAR)path;
    name->Length        = path ? (USHORT)strlen(path) : 0;
    name->MaximumLength = (USHORT)(name->Length + 1);
    uint32_t root = obj_attrs_va ? BRIDGE_MEM32(obj_attrs_va) : 0;
    /* -3 is the XDK DOS-device namespace, not a file handle. */
    oa->RootDirectory = root && root != 0xFFFFFFFDu ? bridge_resolve_handle(root) : NULL;
    oa->ObjectName    = name;
    oa->Attributes    = 0;
}

/*
 * The DVD drive as a device, not as a directory.
 *
 * A title that checks its media opens "\\Device\\CdRom0" itself -- the bare
 * device, with nothing after it -- and then issues IOCTLs on the handle. The
 * path table in kernel_path.c only carries the "\\Device\\CdRom0\\" form with
 * the separator, which is the prefix for reading a *file* off the disc, so the
 * bare open matched no rule, was reported as "Unrecognized Xbox path", and came
 * back STATUS_OBJECT_PATH_NOT_FOUND. DDS9 reads that as "no disc" and exits
 * through HalReturnToFirmware before it draws a frame.
 *
 * There is nothing on the host to open here: the game directory is a
 * directory, and a directory handle would not answer the IOCTLs that follow.
 * So the open returns a synthetic handle, in the same style as the ones
 * NtCreateDirectoryObject and the partition devices already hand out. It is
 * deliberately untagged, which bridge_resolve_handle passes through unchanged,
 * and distinct so bridge_NtDeviceIoControlFile can recognise it by value.
 *
 * Accepts the "\??\" prefix, since titles reach the device both ways.
 */
#define BRIDGE_CDROM_HANDLE 0xDECD0001u

static int bridge_is_cdrom_device(const char *path)
{
    if (!path) return 0;
    if (_strnicmp(path, "\\??\\", 4) == 0) path += 4;
    return _stricmp(path, "\\Device\\CdRom0") == 0;
}

/* Open a file by delegating to the ported xbox_NtCreateFile kernel HLE.
 * bridge_create_file_impl, below, wraps this with the per-attempt log. */
static NTSTATUS bridge_create_file_open(
    uint32_t handle_va, ACCESS_MASK access, uint32_t obj_attrs_va,
    uint32_t iostatus_va, ULONG file_attrs, ULONG share,
    ULONG disposition, ULONG options, XBOX_ANSI_STRING *name_out)
{
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;
    XBOX_IO_STATUS_BLOCK   ios;
    HANDLE   h  = NULL;
    NTSTATUS st;

    bridge_build_oa(obj_attrs_va, &oa, &name);
    *name_out = name;
    if (!name.Buffer) {
        bridge_write_iostatus(iostatus_va, STATUS_OBJECT_PATH_NOT_FOUND, 0);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (bridge_is_cdrom_device(name.Buffer)) {
        fprintf(stderr, "  [FILE] %s -> synthetic DVD device handle\n",
                name.Buffer);
        if (handle_va)
            BRIDGE_MEM32(handle_va) = BRIDGE_CDROM_HANDLE;
        bridge_write_iostatus(iostatus_va, 0, 1 /* FILE_OPENED */);
        return 0;
    }

    memset(&ios, 0, sizeof(ios));

    st = xbox_NtCreateFile(&h, access, &oa, &ios, NULL,
                           file_attrs, share, disposition, options);

    if (NT_SUCCESS(st)) {
        bridge_write_handle(handle_va, h);
        bridge_write_iostatus(iostatus_va, ios.Status, (uint32_t)ios.Information);
    } else {
        bridge_write_iostatus(iostatus_va, st, 0);
    }
    return st;
}

void (*xbox_FileOpenHook)(const char *guest_path, uint32_t status);

/* Every guest open -- NtCreateFile, NtOpenFile, IoCreateFile -- comes through
 * here, so this is where each attempt is logged and where the missing-file
 * report (kernel_missing.c) sees it. NtOpenFile and IoCreateFile used to
 * print nothing at all. Their failures print now, since the report needs
 * them; their successes only under RECOMP_TRACE=missing=all, because a
 * title that streams through IoCreateFile (Burnout 3) would otherwise log
 * every open by default. ntcreate: the caller is NtCreateFile, whose
 * success line has always printed. */
static NTSTATUS bridge_create_file_impl(
    uint32_t handle_va, ACCESS_MASK access, uint32_t obj_attrs_va,
    uint32_t iostatus_va, ULONG file_attrs, ULONG share,
    ULONG disposition, ULONG options, int ntcreate)
{
    XBOX_ANSI_STRING name;
    NTSTATUS st = bridge_create_file_open(handle_va, access, obj_attrs_va,
                                          iostatus_va, file_attrs, share,
                                          disposition, options, &name);
    uint32_t status = (uint32_t)st;

    /* Paired with the [PATH] line the translation just printed: that says what
     * was asked for, this says whether it opened. A failed open is not itself
     * a bug -- a title probing the cache partition before the disc expects one
     * -- so the status is what separates a probe from a real miss. */
    {
        extern uint32_t xbox_LastFileError(void);
        uint32_t _e = status ? xbox_LastFileError() : 0u;
        /* The guest's own path, read from its OBJECT_ATTRIBUTES. The POSIX
         * path backend prints no [PATH] line, so without this a failed open
         * on macOS said that something was missing but not what. */
        char gpath[160] = "?";
        if (name.Buffer) {
            uint32_t len = name.Length, k;
            if (len >= sizeof gpath) len = sizeof gpath - 1;
            for (k = 0; k < len; k++)
                gpath[k] = name.Buffer[k];
            gpath[len] = 0;
        }
        if (status) {
            /* Once a path has its "[FILE] missing" line, its later attempts
             * are counted rather than printed: a looping stream re-opens a
             * missing file every loop (97 lines in 100 s on BLiNX 2). The
             * report decides; with it off, every attempt prints as before. */
            if (!xbox_missing_is_reported(gpath))
                fprintf(stderr, "  [FILE] %s (disp %u) -> 0x%08X FAILED (win32 err=%u%s)\n",
                        gpath, (unsigned)disposition, status, _e,
                        _e == 32u ? " ERROR_SHARING_VIOLATION"
                      : _e ==  2u ? " ERROR_FILE_NOT_FOUND"
                      : _e ==  3u ? " ERROR_PATH_NOT_FOUND" : "");
            if (name.Buffer)
                xbox_missing_note(gpath, status, (uint32_t)access,
                                  (uint32_t)disposition, (uint32_t)options, 0);
        } else if (ntcreate || xbox_missing_verbose())
            fprintf(stderr, "  [FILE] %s (disp %u opts 0x%X from 0x%08X) -> 0x%08X\n",
                    gpath, (unsigned)disposition, options,
                    g_xbox_kernel_caller, status);
        if (xbox_FileOpenHook)              /* e.g. a scripted pad waiting on a movie */
            xbox_FileOpenHook(gpath, status);
    }
    fflush(stderr);
    return st;
}

/* ── RtlInitAnsiString (ordinal 289) ──────────────────────
 * VOID RtlInitAnsiString(PANSI_STRING Destination, PCSZ Source)
 *
 * Fills an ANSI_STRING { USHORT Length; USHORT MaximumLength; PCHAR Buffer; }.
 * Unbridged this returned 0 and wrote nothing, so every path a title built
 * this way arrived at NtCreateFile as a null Buffer and failed with
 * STATUS_OBJECT_PATH_NOT_FOUND -- which looks like a missing file rather than
 * a missing bridge. Halo builds its map paths exactly this way.
 */
/* -- RtlEqualString (ordinal 279, 3 args) ----------------
 * BOOLEAN RtlEqualString(PSTRING String1, PSTRING String2, BOOLEAN CaseInSens)
 *
 * The fields are read out by hand rather than casting the guest struct. A
 * guest ANSI_STRING is {USHORT Length, USHORT MaximumLength, 32-bit Buffer},
 * eight bytes; the native one has a 64-bit PCHAR, so a cast would read
 * MaximumLength and Buffer from the wrong offsets and then dereference a guest
 * VA as a host address. RtlInitAnsiString stores a guest VA in that field --
 * see the bridge below -- so it has to be translated, not passed through.
 *
 * Stubbed, this returned 0: "never equal". Wreckless initialises a string and
 * compares it in a critical-section-protected lookup, so every comparison
 * missing turned that lookup into unbounded recursion and the process died of
 * a host stack overflow 200 kernel calls in.
 */
static void bridge_RtlEqualString(void)
{
    uint32_t s1_va  = STACK_ARG(0);
    uint32_t s2_va  = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    XBOX_ANSI_STRING a, b;

    if (!s1_va || !s2_va) {
        g_eax = 0;
        return;
    }
    a.Length        = BRIDGE_MEM16(s1_va + 0);
    a.MaximumLength = BRIDGE_MEM16(s1_va + 2);
    a.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    b.Length        = BRIDGE_MEM16(s2_va + 0);
    b.MaximumLength = BRIDGE_MEM16(s2_va + 2);
    b.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));

    if (!a.Buffer || !b.Buffer) {
        g_eax = 0;
        return;
    }
    g_eax = xbox_RtlEqualString(&a, &b, (BOOLEAN)nocase) ? 1 : 0;
}

static void bridge_RtlInitAnsiString(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);

    if (!dest_va) {
        g_eax = 0;
        return;
    }
    if (src_va) {
        const char *src = (const char *)XBOX_TO_NATIVE(src_va);
        size_t len = strlen(src);
        if (len > 0xFFFE) {
            len = 0xFFFE;
        }
        BRIDGE_MEM16(dest_va + 0) = (uint16_t)len;
        BRIDGE_MEM16(dest_va + 2) = (uint16_t)(len + 1);
        BRIDGE_MEM32(dest_va + 4) = src_va;
    } else {
        BRIDGE_MEM16(dest_va + 0) = 0;
        BRIDGE_MEM16(dest_va + 2) = 0;
        BRIDGE_MEM32(dest_va + 4) = 0;
    }
    g_eax = 0;
}

/* ── NtCreateFile (ordinal 190, 9 args = 36 bytes) ─────── */

static void bridge_NtCreateFile(void)
{
    uint32_t handle_va   = STACK_ARG(0);  /* PHANDLE */
    uint32_t access      = STACK_ARG(1);  /* ACCESS_MASK */
    uint32_t obj_attrs   = STACK_ARG(2);  /* POBJECT_ATTRIBUTES */
    uint32_t iostatus    = STACK_ARG(3);  /* PIO_STATUS_BLOCK */
    /* arg4: AllocationSize - ignored */
    uint32_t file_attrs  = STACK_ARG(5);  /* FileAttributes */
    uint32_t share       = STACK_ARG(6);  /* ShareAccess */
    uint32_t disposition = STACK_ARG(7);  /* CreateDisposition */
    uint32_t options     = STACK_ARG(8);  /* CreateOptions */

    /* The out-parameter addresses matter as much as the result: this bridge
     * hands them to a real Win32 call, so a bogus one has Windows itself write
     * into Xbox memory. That is how a wild write ends up with a stack inside
     * ntdll and no recompiled frame to blame. */
    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        file_attrs, share, disposition, options, 1);

    /* FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT. Neither set
     * means the caller wants asynchronous completion on this handle. */
    if (g_eax == 0 && handle_va && (options & 0x30u) == 0u)
        bridge_note_async_handle(BRIDGE_MEM32(handle_va));

    /* An FMV the host can decode itself.
     *
     * The title's own decoder is emulated like everything else, but it only
     * produces pixels once there is something to execute its GPU work -- so on
     * a bring-up where that does not exist yet, the video the game just asked
     * for can still be shown. The trigger is the title opening the file, so
     * this plays when the game decides to play it, not on a timer, and it
     * plays the file the game chose.
     *
     * Off unless RECOMP_FMV_HOST is set: it is a substitute for the title's
     * own output, and that should be a decision rather than a default. */
    if (g_eax == 0 && recomp_env(RENV_FMV_HOST)) {
        /* Declared here rather than included: the player lives in xbox_video,
         * which links xbox_d3d8, and having the kernel include its header
         * would make the dependency circular for no gain. Both land in the
         * same executable. */
        extern int xbox_VideoPlayFile(const char *host_path);
        extern int xbox_VideoIsPlaying(void);

        char host[MAX_PATH * 2];
        size_t n = 0;

        const wchar_t *w = xbox_LastHostPath();

        while (n < sizeof(host) - 1 && w[n]) {
            host[n] = (char)w[n];
            n++;
        }
        host[n] = 0;
        if (n > 4 && _stricmp(host + n - 4, ".wmv") == 0
                && !xbox_VideoIsPlaying())
            xbox_VideoPlayFile(host);
    }
}

/* ── NtOpenFile (ordinal 202, 6 args = 24 bytes) ──────── */
static void bridge_NtOpenFile(void)
{
    uint32_t handle_va = STACK_ARG(0);  /* PHANDLE */
    uint32_t access    = STACK_ARG(1);  /* ACCESS_MASK */
    uint32_t obj_attrs = STACK_ARG(2);  /* POBJECT_ATTRIBUTES */
    uint32_t iostatus  = STACK_ARG(3);  /* PIO_STATUS_BLOCK */
    uint32_t share     = STACK_ARG(4);  /* ShareAccess */
    uint32_t options   = STACK_ARG(5);  /* OpenOptions */

    /* NtOpenFile = NtCreateFile with FILE_OPEN disposition */
    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        0, share, 1 /* FILE_OPEN */, options, 0);
}

/*
 * Completion for a file request that carried an Event or an APC routine.
 *
 * Both bridges below do the I/O synchronously, and used to drop args 1-3
 * (Event, ApcRoutine, ApcContext) on the floor. A title that issues an async
 * request and waits alertably for the completion then waits forever: Halo's
 * cache-partition setup does exactly that, gives up after its 5-second SleepEx,
 * and asserts "setup for new cache file failed (#0)".
 *
 * The APC used to run inline here, before NtReadFile returned. It is queued
 * now, as the console (and the NT kernel, ReactOS IopCompleteRequest; the
 * host's own queue under Cxbx-Reloaded's NtReadFile) does: it runs at the
 * thread's next alertable user-mode wait, which then returns STATUS_USER_APC
 * (Guest APCs, above). The APC can be game code or a kernel export: Halo's
 * XAPI passes 0xFE0000FC, Mercenaries' 0xFE000098, our synthetic thunks for
 * NtUserIoApcDispatcher, which gapc_call finds through recomp_lookup_kernel.
 */
/* The request's status block written, its event set, its APC queued to the
 * thread that issued it.
 *
 * Not for a request that failed (NT_ERROR): the I/O manager completes a
 * request that failed before it was pended without writing the status
 * block, setting the event or queuing the APC -- the caller has the status
 * as the call's return value [ReactOS IopCompleteRequest's "failed
 * synchronous I/O" case, idea only; Xrecomp 4174c70c and dimitris-lagos
 * 3f83919e (MIT) make the same change]. Every request here is done before
 * the call returns, so every failure is that case. It used to write the
 * block and queue the APC whatever the status. */
static void bridge_complete_file_io(uint32_t event_token, uint32_t apc_routine,
                                    uint32_t apc_context, uint32_t iostatus,
                                    NTSTATUS status, uint32_t info)
{
    if (NT_ERROR(status))
        return;
    bridge_write_iostatus(iostatus, status, info);
    if (event_token) {
        HANDLE ev = bridge_resolve_handle(event_token);
        if (ev) SetEvent(ev);
    }
    /* The completion routine is a user APC to this thread: it runs at the
     * thread's next alertable wait, not here (Guest APCs above). */
    if (apc_routine)
        gapc_queue_io(apc_routine, apc_context, iostatus);
}

/* -- XeLoadSection / XeUnloadSection (ordinals 327/328, 1 arg = 4 bytes) --
 *
 * NTSTATUS XeLoadSection(PXBE_SECTION_HEADER Section);
 *
 * On hardware a section marked non-preload is paged in from disc on demand,
 * and a title that keeps its video decoder in one -- Wreckless keeps WMVDEC
 * there -- calls this before touching it. Every section is already resident
 * here, so the work is the bookkeeping: hand back success and keep the
 * reference count the title can read.
 *
 * Done against guest memory rather than the PXBE_SECTION_HEADER struct: the
 * on-disc header is nine 32-bit fields and a digest, and the native struct
 * declares some of them as pointers, so on x64 its layout is not the 56 bytes
 * actually there.
 *
 *   +0x14  section name address      +0x18  section reference count
 */
#define XBE_SECTION_REFCOUNT_OFFSET 0x18

static void bridge_XeSection(int load)
{
    uint32_t section = STACK_ARG(0);
    uint32_t count;

    if (!section) {
        g_eax = 0xC000000Du;              /* STATUS_INVALID_PARAMETER */
        return;
    }
    count = BRIDGE_MEM32(section + XBE_SECTION_REFCOUNT_OFFSET);
    if (load)
        count++;
    else if (count)
        count--;
    BRIDGE_MEM32(section + XBE_SECTION_REFCOUNT_OFFSET) = count;

    if (KERNEL_LOG_ON())
        fprintf(stderr, "  [XBE] Xe%sSection(0x%08X) refcount=%u\n",
                load ? "Load" : "Unload", section, count);
    g_eax = 0;
}

static void bridge_XeLoadSection(void)   { bridge_XeSection(1); }
static void bridge_XeUnloadSection(void) { bridge_XeSection(0); }

/* -- RtlUnwind (ordinal 312, 4 args = 16 bytes) -------------------------
 *
 * VOID RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
 *                PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue);
 *
 * Discards the SEH registration frames between the current one and
 * TargetFrame, letting each handler run its __finally blocks on the way past,
 * and leaves fs:[0] pointing at TargetFrame (xbox_seh.c).
 *
 * Left unbridged this returned 0 without touching anything, which is not a
 * harmless stub: MSVC's _global_unwind2 calls it and then carries on as if the
 * frames were gone, so the chain kept pointing into stack that had already
 * been reused and the next dispatch walked records built out of live locals.
 *
 * The walk used to accept only registrations inside the main thread's stack
 * range, so on every worker thread (stacks come from the heap) it stopped at
 * the first frame: no __finally ran and no C++ throw was caught there. It is
 * now bounded by the unwinding thread's own esp (xbox_seh.c, frame_ok).
 */
static void bridge_RtlUnwind(void)
{
    xbox_SehUnwind(STACK_ARG(0), STACK_ARG(2), BRIDGE_MEM32(g_esp - 4));
}


/* Which open file handles were asked for asynchronously.
 *
 * NtCreateFile takes FILE_SYNCHRONOUS_IO_ALERT (0x10) and
 * FILE_SYNCHRONOUS_IO_NONALERT (0x20) in CreateOptions. With neither, the
 * handle is asynchronous: NtReadFile on it returns STATUS_PENDING even with
 * no event, and the caller waits on the handle. Completing every read
 * synchronously answers a different question than the one that was asked.
 *
 * A flat array because a title has a handful of files open at once and a
 * linear scan of sixty-four entries costs less than a hash would.
 */
#define BRIDGE_ASYNC_MAX 64
static uint32_t g_async_handles[BRIDGE_ASYNC_MAX];

static void bridge_note_async_handle(uint32_t token)
{
    int i;
    if (!token)
        return;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token)
            return;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (!g_async_handles[i]) { g_async_handles[i] = token; return; }
}

static void bridge_forget_async_handle(uint32_t token)
{
    int i;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token) { g_async_handles[i] = 0; return; }
}

static int bridge_handle_is_async(uint32_t token)
{
    int i;
    if (!token)
        return 0;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token)
            return 1;
    return 0;
}

/* Off unless RECOMP_ASYNC_IO is set, so the two behaviours stay comparable
 * rather than one being swapped in blind. */
static int bridge_async_io_enabled(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_ASYNC_IO) ? 1 : 0;
    return on;
}

/* ── NtReadFile (ordinal 219, 8 args = 32 bytes) ──────── */
static void bridge_NtReadFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t buffer_va = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(buffer_va, length, "NtReadFile")) {
        bridge_write_iostatus(iostatus, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    /* The position before and after, for the [READ] line (BO-221): a read
     * that ends at the end of the file and one that started past it differ
     * only there. Two lseeks, so only with the line on. */
    long long pos_was = XR_DIAG_ON() ? xbox_FileHandleTell(handle) : -1;
    /* The kernel keeps a file's current byte offset only for a synchronous
     * file object; a read on an asynchronous one leaves it where it was. The
     * host read moves it to the end of the read, so a title that keeps its
     * own cursor and moves the pointer itself once the read completes
     * advanced twice and skipped every other chunk (Burnout 2's traffic.tra
     * under RECOMP_ASYNC_IO). Upstream rtaranu #393 (1e2fc3a10, c57f570b9,
     * MIT). */
    {
        int keep_pos = poff && bridge_async_io_enabled() &&
                       bridge_handle_is_async(STACK_ARG(0));
        XBOX_FILE_POSITION_INFORMATION pos;
        XBOX_IO_STATUS_BLOCK pios;
        if (keep_pos && xbox_NtQueryInformationFile(handle, &pios, &pos,
                sizeof pos, XboxFilePositionInformation) != STATUS_SUCCESS)
            keep_pos = 0;
        g_eax = (uint32_t)xbox_NtReadFile(handle, NULL, NULL, NULL, &ios,
                    XBOX_TO_NATIVE(buffer_va), length, poff);
        if (keep_pos)
            xbox_NtSetInformationFile(handle, &pios, &pos, sizeof pos,
                                      XboxFilePositionInformation);
    }

    /* What a read actually delivered. A decoder that rejects its input cannot
     * say whether the bytes were wrong or the read was, and the two look
     * identical from inside the title -- the first bytes settle it. */
    {
        const uint8_t *p = (const uint8_t *)XBOX_TO_NATIVE(buffer_va);
        uint32_t got = (uint32_t)ios.Information;
        /* The offset matters as much as the length. A title streaming a pack
         * file reads sector-aligned chunks, so the first bytes belong to
         * whatever precedes the file it actually wants, and a read that stops
         * early looks identical to one that never started -- until you can
         * see where each one landed. */
        const char *path = XR_DIAG_ON() ? xbox_FileHandlePath(handle) : NULL;
        const char *base = path ? path : "?";
        long long pos_now = XR_DIAG_ON() ? xbox_FileHandleTell(handle) : -1;
        if (poff)
            fprintf(stderr, "  [READ] from=0x%08X buf=0x%08X ev=%08X apc=%08X @%lld want=%u got=%u st=0x%08X  %02X %02X %02X %02X  %s pos %lld->%lld\n",
                    g_xbox_kernel_caller, buffer_va, STACK_ARG(1), STACK_ARG(2),
                    (long long)off.QuadPart, length, got,
                    (uint32_t)ios.Status,
                    got > 0 ? p[0] : 0, got > 1 ? p[1] : 0,
                    got > 2 ? p[2] : 0, got > 3 ? p[3] : 0, base, pos_was, pos_now);
        else
            fprintf(stderr, "  [READ] from=0x%08X buf=0x%08X @seq want=%u got=%u st=0x%08X  %02X %02X %02X %02X  %s pos %lld->%lld\n",
                    g_xbox_kernel_caller, buffer_va,
                    length, got, (uint32_t)ios.Status,
                    got > 0 ? p[0] : 0, got > 1 ? p[1] : 0,
                    got > 2 ? p[2] : 0, got > 3 ? p[3] : 0, base, pos_was, pos_now);
        fflush(stderr);
    }
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus, ios.Status, (uint32_t)ios.Information);

    /* An asynchronous request returns STATUS_PENDING, even when the data was
     * already there.
     *
     * A caller that asked to be told later is told later on Windows: the read
     * returns 0x00000103 and the status block carries the result once the
     * handle signals. Returning STATUS_SUCCESS instead is not a harmless
     * shortcut, it is a different contract, and code written against the real
     * one takes the branch that says nothing is in flight.
     *
     * The read itself stays synchronous here: the status block is already
     * written and the event already signalled, so a caller that waits is
     * satisfied immediately. Only the answer changes.
     *
     * An event or APC alone does not make a read asynchronous: on a
     * synchronous handle the kernel waits and returns the final status.
     * A failed read is not pended: it returns its error (see
     * bridge_complete_file_io). */
    if (!NT_ERROR(ios.Status)
            && bridge_async_io_enabled() && bridge_handle_is_async(STACK_ARG(0)))
        g_eax = STATUS_PENDING;
}

/* ── NtWriteFile (ordinal 236, 8 args = 32 bytes) ─────── */
static void bridge_NtWriteFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t buffer_va = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(buffer_va, length, "NtWriteFile")) {
        bridge_write_iostatus(iostatus, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    g_eax = (uint32_t)xbox_NtWriteFile(handle, NULL, NULL, NULL, &ios,
                XBOX_TO_NATIVE(buffer_va), length, poff);
    /* A FATX volume header written to the start of a cache partition is a
     * format (XAPI's XapiFormatFATVolume, behind XFormatUtilityDrive and
     * XMountUtilityDrive): the drive's files live in the save dir's Cache,
     * not in the image, so they go there. */
    if (g_eax == 0 && poff && off.QuadPart == 0 && length >= 4
            && !memcmp(XBOX_TO_NATIVE(buffer_va), "FATX", 4)) {
        const char *hp = xbox_FileHandlePath(handle);
        size_t n = hp ? strlen(hp) : 0;
        if (n >= 14 && !strncmp(hp + n - 14, "Partition", 9) && !strcmp(hp + n - 4, ".img")
                && hp[n - 5] >= '3' && hp[n - 5] <= '5')
            xbox_PathCacheFormatted(hp[n - 5] - '0');
    }
    /* The same record as [READ]: where the bytes came from and the first of
     * them. A cache copy that comes out all zeros is either a write from the
     * wrong buffer or a right buffer that was cleared, and this tells which. */
    /* The first 64: a cache install writes thousands of 128 KB chunks, and a
     * line each made a 9.8 M-line log of MechAssault 2's first start. */
    static int write_logged;
    if (length >= 4096 && write_logged < 64) {
        const uint8_t *p = (const uint8_t *)XBOX_TO_NATIVE(buffer_va);
        write_logged++;
        fprintf(stderr, "  [WRITE] from=0x%08X buf=0x%08X @%lld len=%u st=0x%08X  "
                "%02X %02X %02X %02X\n", g_xbox_kernel_caller, buffer_va,
                poff ? (long long)off.QuadPart : -1LL, length, g_eax,
                p[0], p[1], p[2], p[3]);
        fflush(stderr);
    }
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus, ios.Status, (uint32_t)ios.Information);

    /* Same contract as NtReadFile: an asynchronous request answers
     * STATUS_PENDING even though the write already happened and the status
     * block and event are already final.
     *
     * MechAssault 2's HDD cache copier (sub_0002C580) depends on it. It
     * issues an overlapped WriteFile for each 128 KB chunk and only clears
     * its "read in flight" flag when the write reports ERROR_IO_PENDING. An
     * immediate success returns without clearing it, so the next event
     * re-validates the same read and writes chunk 0 again, forever: the copy
     * never advances. From LegendaryXP's MechAssault2-recomp (MIT). */
    if (NT_SUCCESS((NTSTATUS)g_eax) &&
        bridge_async_io_enabled() && bridge_handle_is_async(STACK_ARG(0)))
        g_eax = STATUS_PENDING;
}

/* ── NtQueryInformationFile (ordinal 211, 5 args = 20 bytes) */
static void bridge_NtQueryInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtQueryInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    g_eax = (uint32_t)xbox_NtQueryInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FILE_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtSetInformationFile (ordinal 226, 5 args = 20 bytes) ─ */
static void bridge_NtSetInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtSetInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }

    /* FileRenameInformation (10) carries a pointer, so it is unpacked here,
     * where guest addresses mean something. Guest layout, 16 bytes:
     *     +0  BOOLEAN       ReplaceIfExists
     *     +4  HANDLE        RootDirectory
     *     +8  OBJECT_STRING FileName { u16 Length, u16 Max, char *Buffer }
     * A title that writes a cache file as .tmp and renames it to its final
     * name needs this; unhandled, every later open of the final name failed with 0xC0000034. */
    if (infoclass == 10u) {
        XBOX_OBJECT_ATTRIBUTES oa;
        XBOX_ANSI_STRING name;
        static RECOMP_TLS char path[1024];
        uint32_t root, buf;
        uint16_t len;

        if (length < 16u) {
            g_eax = 0xC0000004u;             /* STATUS_INFO_LENGTH_MISMATCH */
            bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
            return;
        }
        root = BRIDGE_MEM32(info_va + 4);
        len  = BRIDGE_MEM16(info_va + 8);
        buf  = BRIDGE_MEM32(info_va + 12);
        if (!len || len >= sizeof path || !bridge_va_mapped(buf, len)) {
            g_eax = (uint32_t)STATUS_OBJECT_NAME_INVALID;
            bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
            return;
        }
        memcpy(path, XBOX_TO_NATIVE(buf), len);
        path[len] = '\0';
        name.Buffer = path;
        name.Length = len;
        name.MaximumLength = (USHORT)(len + 1);
        /* -3 is the XDK DOS-device namespace, as in bridge_build_oa. */
        oa.RootDirectory = root && root != 0xFFFFFFFDu
                         ? bridge_resolve_handle(root) : NULL;
        oa.ObjectName = &name;
        oa.Attributes = 0;
        g_eax = (uint32_t)xbox_RenameFileByHandle(handle, &oa,
                    (BOOLEAN)(BRIDGE_MEM8(info_va) != 0));
        if (g_eax)
            fprintf(stderr, "  [FILE] rename to %s -> 0x%08X FAILED\n",
                    path, g_eax);
        bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
        return;
    }

    g_eax = (uint32_t)xbox_NtSetInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FILE_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtQueryVolumeInformationFile (ordinal 218, 5 args = 20 bytes) */
static void bridge_NtQueryVolumeInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtQueryVolumeInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    g_eax = (uint32_t)xbox_NtQueryVolumeInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FS_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtQueryFullAttributesFile (ordinal 210, 2 args = 8 bytes) */
static void bridge_NtQueryFullAttributesFile(void)
{
    uint32_t obj_attrs = STACK_ARG(0);
    uint32_t info_va   = STACK_ARG(1);
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;

    bridge_build_oa(obj_attrs, &oa, &name);
    if (!name.Buffer) { g_eax = STATUS_OBJECT_PATH_NOT_FOUND; return; }
    g_eax = (uint32_t)xbox_NtQueryFullAttributesFile(&oa,
                (PXBOX_FILE_NETWORK_OPEN_INFORMATION)XBOX_TO_NATIVE(info_va));
    /* Asking whether a file exists is not expecting it: a probe, listed only
     * under RECOMP_TRACE=missing=all. */
    if (g_eax)
        xbox_missing_note(name.Buffer, g_eax, 0, XBOX_FILE_OPEN, 0, 1);
}

/* ── NtFlushBuffersFile (ordinal 198, 2 args = 8 bytes) ─── */
static void bridge_NtFlushBuffersFile(void)
{
    HANDLE   handle = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va = STACK_ARG(1);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    g_eax = (uint32_t)xbox_NtFlushBuffersFile(handle, &ios);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtDeleteFile (ordinal 195, 1 arg = 4 bytes) ─────── */
static void bridge_NtDeleteFile(void)
{
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;

    bridge_build_oa(STACK_ARG(0), &oa, &name);
    if (!name.Buffer) { g_eax = STATUS_OBJECT_PATH_NOT_FOUND; return; }
    g_eax = (uint32_t)xbox_NtDeleteFile(&oa);
}

/* ── NtQueryDirectoryFile (ordinal 207, 10 args = 40 bytes) ─ */
static void bridge_NtQueryDirectoryFile(void)
{
    HANDLE   handle      = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va      = STACK_ARG(4);
    uint32_t info_va     = STACK_ARG(5);
    uint32_t length      = STACK_ARG(6);
    uint32_t info_class  = STACK_ARG(7);
    uint32_t filename_va = STACK_ARG(8);  /* PXBOX_ANSI_STRING */
    uint32_t restart     = STACK_ARG(9);  /* BOOLEAN */
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_ANSI_STRING     fn;
    PXBOX_ANSI_STRING    pfn = NULL;

    memset(&ios, 0, sizeof(ios));
    if (filename_va) {
        /* Xbox ANSI_STRING: 0=Length(u16), 2=MaximumLength(u16), 4=Buffer(u32) */
        uint32_t fn_buf  = BRIDGE_MEM32(filename_va + 4);
        fn.Length        = BRIDGE_MEM16(filename_va);
        fn.MaximumLength = BRIDGE_MEM16(filename_va + 2);
        fn.Buffer        = fn_buf ? (PCHAR)XBOX_TO_NATIVE(fn_buf) : NULL;
        if (fn.Buffer) pfn = &fn;
    }
    g_eax = (uint32_t)xbox_NtQueryDirectoryFile(handle, NULL, NULL, NULL, &ios,
                XBOX_TO_NATIVE(info_va), length, (XBOX_FILE_INFORMATION_CLASS)info_class,
                pfn, (BOOLEAN)restart);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtOpenSymbolicLinkObject (ordinal 203, 2 args = 8 bytes) */
/* Links the title opened, by synthetic handle (0xDEAD0100 + slot), with the
 * target each had when it was opened. */
#define BRIDGE_LINK_OPEN_MAX 16
static char s_link_open[BRIDGE_LINK_OPEN_MAX][128];
static unsigned s_link_open_next;

/* A link the title made (IoCreateSymbolicLink: XAPI's \??\Z: to the cache
 * partition it mounted) opens as itself, so NtQuerySymbolicLinkObject names
 * its target; any other (D:, the kernel's own) stays the DVD drive. Opening
 * every link as the DVD drive sent XFormatUtilityDrive to format \Device\
 * CdRom0 instead of the cache: Double-S.T.E.A.L 2's language switch, which
 * formats the cache to install the other language, never happened.
 * Written raw (untagged) so NtClose recognises it and skips it. */
static void bridge_NtOpenSymbolicLinkObject(void)
{
    uint32_t handle_va = STACK_ARG(0);
    const char *name = bridge_get_xbox_path(STACK_ARG(1));
    const char *target = name ? xbox_LookupSymbolicLink(name) : NULL;
    uint32_t h = 0xDEAD0001u;

    if (target && *target) {
        unsigned k = s_link_open_next++ % BRIDGE_LINK_OPEN_MAX;
        snprintf(s_link_open[k], sizeof s_link_open[k], "%s", target);
        h = 0xDEAD0100u + k;
    }
    if (handle_va) BRIDGE_MEM32(handle_va) = h;
    g_eax = STATUS_SUCCESS;
}

/* ── NtQuerySymbolicLinkObject (ordinal 215, 3 args = 12 bytes) */
static void bridge_NtQuerySymbolicLinkObject(void)
{
    uint32_t handle = STACK_ARG(0);
    uint32_t target_va = STACK_ARG(1);
    uint32_t retlen_va = STACK_ARG(2);
    const char* target = handle >= 0xDEAD0100u && handle < 0xDEAD0100u + BRIDGE_LINK_OPEN_MAX
                       ? s_link_open[handle - 0xDEAD0100u] : "\\Device\\CdRom0";
    USHORT len = (USHORT)strlen(target);

    if (retlen_va) BRIDGE_MEM32(retlen_va) = (uint32_t)len;

    /* Say so when the buffer could not be filled.
     *
     * Reporting STATUS_SUCCESS with an untouched output buffer is the same
     * defect that left ordinal 215 unrouted: the caller believes it has a
     * device path and parses whatever was already in that memory. Half-Life 2
     * does exactly that -- it walked uninitialised bytes and dereferenced
     * 0x68737572, the ASCII "rush", as a pointer. That only looked survivable
     * because the RAM mirrors happened to back the address; with a mapping
     * that does not alias, it faults immediately.
     *
     * STATUS_BUFFER_TOO_SMALL is the honest answer, and it is one the caller
     * already has to handle -- it is what a real kernel returns when the
     * ANSI_STRING it was handed has no room. */
    if (!target_va) {
        g_eax = 0xC0000023u;             /* STATUS_BUFFER_TOO_SMALL */
        return;
    }
    {
        uint16_t max_len = BRIDGE_MEM16(target_va + 2);
        uint32_t buf_va  = BRIDGE_MEM32(target_va + 4);

        if (!buf_va || len >= max_len) {
            static unsigned warned;
            if (warned++ < 4) {
                fprintf(stderr,
                        "  [KERNEL] NtQuerySymbolicLinkObject: buffer 0x%08X "
                        "max=%u cannot hold %u bytes; returning "
                        "STATUS_BUFFER_TOO_SMALL\n",
                        buf_va, (unsigned)max_len, (unsigned)len + 1);
                fflush(stderr);
            }
            g_eax = 0xC0000023u;         /* STATUS_BUFFER_TOO_SMALL */
            return;
        }
        memcpy(XBOX_TO_NATIVE(buf_va), target, len + 1);
        BRIDGE_MEM16(target_va) = len;
    }
    g_eax = STATUS_SUCCESS;
}

/* ── IoCreateFile (ordinal 67, 10 args = 40 bytes) ────── */
static void bridge_IoCreateFile(void)
{
    /* Same as NtCreateFile with an extra Options arg at the end */
    uint32_t handle_va   = STACK_ARG(0);
    uint32_t access      = STACK_ARG(1);
    uint32_t obj_attrs   = STACK_ARG(2);
    uint32_t iostatus    = STACK_ARG(3);
    uint32_t file_attrs  = STACK_ARG(5);
    uint32_t share       = STACK_ARG(6);
    uint32_t disposition = STACK_ARG(7);
    uint32_t options     = STACK_ARG(8);

    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        file_attrs, share, disposition, options, 0);
}

/* -- NtDeviceIoControlFile (ordinal 196, 10 args = 40 bytes) ----
 *
 * NTSTATUS NtDeviceIoControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
 *                                PIO_STATUS_BLOCK, ULONG IoControlCode,
 *                                PVOID In, ULONG InLen,
 *                                PVOID Out, ULONG OutLen);
 */
#define IOCTL_DISK_GET_DRIVE_GEOMETRY 0x00070000u
#define IOCTL_DISK_GET_PARTITION_INFO 0x00074004u

/* The retail hard disk, in the units DISK_GEOMETRY reports. Deliberately the
 * same geometry kernel_path.c writes into the partition table it synthesises,
 * so a title that reads both sees one disk rather than two. */
#define XBOX_DISK_BYTES_PER_SECTOR   512u
#define XBOX_DISK_SECTORS_PER_TRACK  63u
#define XBOX_DISK_TRACKS_PER_CYL     255u
#define XBOX_DISK_CYLINDERS          1216u    /* ~10 GB, a retail 8 GB drive */

static void bridge_NtDeviceIoControlFile(void)
{
    uint32_t handle  = STACK_ARG(0);
    uint32_t ios_va  = STACK_ARG(4);
    uint32_t ioctl   = STACK_ARG(5);
    uint32_t out_va  = STACK_ARG(8);
    uint32_t out_len = STACK_ARG(9);

    /* IOCTLs aimed at the DVD device (see bridge_is_cdrom_device).
     *
     * These are the media check: the title asks the drive to confirm a disc is
     * present and that it is the one it expects. There is no drive here and no
     * disc to describe, so the honest answer is the one that lets the title
     * proceed -- the alternative is STATUS_NOT_SUPPORTED, which it reads as a
     * failed check and answers with HalReturnToFirmware.
     *
     * Reported rather than silent: which codes a title sends is the useful
     * fact when the check still fails, and guessing at them from documentation
     * is how this layer accumulates handlers for IOCTLs nothing ever sends. The
     * output buffer is zeroed, so a title that reads a result field back sees a
     * defined value instead of whatever was on its heap. */
    if (handle == BRIDGE_CDROM_HANDLE) {
        uint32_t in_va  = STACK_ARG(6);
        uint32_t in_len = STACK_ARG(7);

        /* The media check arrives as a SCSI pass-through, so the answer the
         * title reads is not the IOCTL's output buffer -- that is NULL here,
         * with length zero -- but the DataBuffer the request points at.
         * Returning STATUS_SUCCESS alone leaves that buffer as the title
         * zeroed it, which it reads as a failed check; DDS9 retries five
         * times and then exits through HalReturnToFirmware.
         *
         * SCSI_PASS_THROUGH_DIRECT, 32-bit layout, 44 bytes:
         *   0 Length(USHORT)  2 ScsiStatus  3 PathId  4 TargetId  5 Lun
         *   6 CdbLength  7 SenseInfoLength  8 DataIn
         *   12 DataTransferLength  16 TimeOutValue  20 DataBuffer
         *   24 SenseInfoOffset  28 Cdb[16] */
        if (in_va && in_len >= 44 && BRIDGE_MEM8(in_va + 28) == 0x5A) {
            uint32_t data_va  = BRIDGE_MEM32(in_va + 20);
            uint32_t data_len = BRIDGE_MEM32(in_va + 12);
            uint32_t page     = BRIDGE_MEM8(in_va + 30) & 0x3F;

            fprintf(stderr, "  [FILE] DVD MODE SENSE(10) page 0x%02X, "
                            "%u bytes -> authentication page\n", page, data_len);

            if (data_va && data_len) {
                uint32_t i;
                for (i = 0; i < data_len; i++)
                    BRIDGE_MEM8(data_va + i) = 0;

                /* An 8-byte MODE SENSE(10) parameter header, then the page.
                 * The three bytes that matter are named by the title's own
                 * validation at guest 0x0021EA56-0x0021EA6D, which is the only
                 * specification of this page there is: byte 11 must be exactly
                 * 1, and bytes 10 and 12 must both be non-zero. Anything else
                 * is read as "not the expected disc". */
                if (data_len >= 2) {
                    BRIDGE_MEM8(data_va + 0) = 0;
                    BRIDGE_MEM8(data_va + 1) = 26;   /* mode data length */
                }
                if (data_len >= 10) {
                    BRIDGE_MEM8(data_va + 8) = 0x3E; /* page code */
                    BRIDGE_MEM8(data_va + 9) = 18;   /* page length */
                }
                if (data_len >= 13) {
                    BRIDGE_MEM8(data_va + 10) = 1;   /* non-zero */
                    BRIDGE_MEM8(data_va + 11) = 1;   /* exactly 1 */
                    BRIDGE_MEM8(data_va + 12) = 1;   /* non-zero */
                }
            }

            BRIDGE_MEM8(in_va + 2) = 0;              /* ScsiStatus = GOOD */
            bridge_write_iostatus(ios_va, 0, in_len);
            g_eax = 0;
            return;
        }

        /* READ DVD STRUCTURE (0xAD) of the Xbox security sector, address
         * 0xFFFD02FF: XAPI's media check in XDK 5558 titles (Maximum Chase,
         * sub_00107C1C, after the MODE SENSE above, 0x664 bytes, five tries),
         * when the certificate asks for DVD-X2 media. A disc image has no
         * security sector, and zeros fail the check: the title boots the
         * dashboard (HalReturnToFirmware) before its first frame.
         *
         * What the check reads is the specification, from the title's own
         * code (Maximum Chase sub_00107B65 [verified: disassembly]), with
         * offsets from the start of the data buffer:
         *   +0x4AB  must equal the certificate's TimeDate (cert+4)
         *   +0x4CF  20 bytes: SHA-1 of the dword 0x4CB, then bytes +4..+0x4CF
         *   +0x4E3  a signature over that hash, checked by
         *           XcVerifyPKCS1Signature, which this runtime accepts
         * So the answer is built to pass exactly that: the header's length,
         * the title's own TimeDate, and the matching hash. */
        if (in_va && in_len >= 44 && BRIDGE_MEM8(in_va + 28) == 0xAD &&
            BRIDGE_MEM8(in_va + 30) == 0xFF && BRIDGE_MEM8(in_va + 31) == 0x02 &&
            BRIDGE_MEM8(in_va + 32) == 0xFD && BRIDGE_MEM8(in_va + 33) == 0xFF) {
            uint32_t data_va  = BRIDGE_MEM32(in_va + 20);
            uint32_t data_len = BRIDGE_MEM32(in_va + 12);
            uint32_t cert = 0, i;

            if (BRIDGE_MEM32(XBOX_BASE_ADDRESS) == 0x48454258u /* "XBEH" */)
                cert = BRIDGE_MEM32(XBOX_BASE_ADDRESS + 0x118);
            fprintf(stderr, "  [FILE] DVD READ DVD STRUCTURE (security sector), "
                            "%u bytes -> synthesised for the title's media check\n",
                    data_len);
            if (data_va && data_len) {
                for (i = 0; i < data_len; i++)
                    BRIDGE_MEM8(data_va + i) = 0;
                if (data_len >= 2) {                 /* DVD structure header */
                    BRIDGE_MEM8(data_va + 0) = (uint8_t)((data_len - 2) >> 8);
                    BRIDGE_MEM8(data_va + 1) = (uint8_t)(data_len - 2);
                }
                if (data_len >= 0x4CFu + 20u &&
                    cert >= XBOX_BASE_ADDRESS && cert < 0x00800000u) {
                    XBOX_SHA_CONTEXT sha;
                    uint32_t n = 0x4CBu;
                    BRIDGE_MEM32(data_va + 0x4ABu) = BRIDGE_MEM32(cert + 4u);
                    xbox_XcSHAInit(&sha);
                    xbox_XcSHAUpdate(&sha, (const UCHAR *)&n, 4);
                    xbox_XcSHAUpdate(&sha,
                        (const UCHAR *)((uintptr_t)(data_va + 4u) + g_xbox_mem_offset), n);
                    xbox_XcSHAFinal(&sha,
                        (UCHAR *)((uintptr_t)(data_va + 0x4CFu) + g_xbox_mem_offset));
                }
            }
            BRIDGE_MEM8(in_va + 2) = 0;              /* ScsiStatus = GOOD */
            bridge_write_iostatus(ios_va, 0, in_len);
            g_eax = 0;
            return;
        }

        fprintf(stderr, "  [FILE] DVD device IOCTL 0x%X (in=%u out=%u) "
                        "-> STATUS_SUCCESS\n", ioctl, in_len, out_len);
        if (out_va && out_len) {
            uint32_t i;
            for (i = 0; i < out_len; i++)
                BRIDGE_MEM8(out_va + i) = 0;
        }
        bridge_write_iostatus(ios_va, 0, out_len);
        g_eax = 0;
        return;
    }

    if (ioctl == IOCTL_DISK_GET_DRIVE_GEOMETRY) {
        /* DISK_GEOMETRY: Cylinders (LARGE_INTEGER), MediaType,
         * TracksPerCylinder, SectorsPerTrack, BytesPerSector -- 24 bytes. */
        if (!out_va || out_len < 24) {
            bridge_write_iostatus(ios_va, 0xC0000023u, 0); /* BUFFER_TOO_SMALL */
            g_eax = 0xC0000023u;
            return;
        }
        BRIDGE_MEM32(out_va +  0) = XBOX_DISK_CYLINDERS;
        BRIDGE_MEM32(out_va +  4) = 0;
        BRIDGE_MEM32(out_va +  8) = 0x0B;      /* FixedMedia */
        BRIDGE_MEM32(out_va + 12) = XBOX_DISK_TRACKS_PER_CYL;
        BRIDGE_MEM32(out_va + 16) = XBOX_DISK_SECTORS_PER_TRACK;
        BRIDGE_MEM32(out_va + 20) = XBOX_DISK_BYTES_PER_SECTOR;
        bridge_write_iostatus(ios_va, 0, 24);
        g_eax = 0;
        return;
    }

    if (ioctl == IOCTL_DISK_GET_PARTITION_INFO) {
        /* PARTITION_INFORMATION: StartingOffset and PartitionLength as
         * LARGE_INTEGERs, then HiddenSectors, PartitionNumber, and three
         * bytes of type/flags -- 32 bytes. For a partition image the length
         * is the partition's size from the table kernel_path.c writes: the
         * image itself holds only what has been written to it. Any other
         * device answers with its file's size. */
        HANDLE h = bridge_resolve_handle(STACK_ARG(0));
        LARGE_INTEGER size;

        if (!out_va || out_len < 32) {
            bridge_write_iostatus(ios_va, 0xC0000023u, 0);
            g_eax = 0xC0000023u;
            return;
        }
        size.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(h);
        if (!size.QuadPart && h && h != INVALID_HANDLE_VALUE)
            GetFileSizeEx(h, &size);
        BRIDGE_MEM32(out_va +  0) = 0;                       /* StartingOffset */
        BRIDGE_MEM32(out_va +  4) = 0;
        BRIDGE_MEM32(out_va +  8) = (uint32_t)size.LowPart;  /* PartitionLength */
        BRIDGE_MEM32(out_va + 12) = (uint32_t)size.HighPart;
        BRIDGE_MEM32(out_va + 16) = 0;                       /* HiddenSectors  */
        BRIDGE_MEM32(out_va + 20) = 1;                       /* PartitionNumber*/
        BRIDGE_MEM32(out_va + 24) = 0x00010106u;             /* type/boot/recog */
        BRIDGE_MEM32(out_va + 28) = 0;
        bridge_write_iostatus(ios_va, 0, 32);
        g_eax = 0;
        return;
    }

    fprintf(stderr, "  [FILE] NtDeviceIoControlFile(0x%X) - unhandled\n", ioctl);
    bridge_write_iostatus(ios_va, 0xC00000BBu, 0);
    g_eax = 0xC00000BBu; /* STATUS_NOT_SUPPORTED */
}

/* ── NtFsControlFile (ordinal 200, 10 args = 40 bytes) ──── */
static void bridge_NtFsControlFile(void)
{
    uint32_t fsctl = STACK_ARG(5);
    uint32_t ios_va = STACK_ARG(4);
    fprintf(stderr, "  [FILE] NtFsControlFile(0x%X) - stub\n", fsctl);
    bridge_write_iostatus(ios_va, 0xC00000BBu, 0);
    g_eax = 0xC00000BBu;
}

/* ── NtCreateDirectoryObject (ordinal 188) ──────────────── */
static void bridge_NtCreateDirectoryObject(void)
{
    /* Return STATUS_SUCCESS with a fake handle */
    uint32_t handle_ptr = STACK_ARG(0);
    if (handle_ptr) BRIDGE_MEM32(handle_ptr) = 0xBEEF0010;
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* IoCreateSymbolicLink (ordinal 67, 2 args)
 *
 * Was a bare "return STATUS_SUCCESS": the title was told its link existed and
 * nothing recorded it. Titles mount their own drive letters this way --
 * Wreckless links \??\Z: to \Device\Harddisk0\Partition1\ and then loads
 * every asset through z:\ -- so dropping the link left xbox_translate_path
 * applying the generic "Z: is the cache partition" rule, and every asset open
 * failed with ERROR_FILE_NOT_FOUND a whole boot later.
 *
 * Both arguments are guest ANSI_STRINGs whose Buffer field holds a guest VA,
 * so passing the structs straight through would have xbox_copy_ansi read a
 * 32-bit guest address as a 64-bit host pointer. Rebuild them by hand, the way
 * bridge_RtlEqualString does.
 */
static void bridge_IoCreateSymbolicLink(void)
{
    uint32_t link_va   = STACK_ARG(0);
    uint32_t target_va = STACK_ARG(1);
    XBOX_ANSI_STRING link, target;

    if (!link_va) {
        g_eax = 0xC000000Du;  /* STATUS_INVALID_PARAMETER */
        return;
    }
    link.Length        = BRIDGE_MEM16(link_va + 0);
    link.MaximumLength = BRIDGE_MEM16(link_va + 2);
    link.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(link_va + 4));

    if (target_va) {
        target.Length        = BRIDGE_MEM16(target_va + 0);
        target.MaximumLength = BRIDGE_MEM16(target_va + 2);
        target.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(target_va + 4));
    } else {
        target.Length = target.MaximumLength = 0;
        target.Buffer = NULL;
    }

    g_eax = (uint32_t)xbox_IoCreateSymbolicLink(&link,
                                                target_va ? &target : NULL);
}

/* ── ObReferenceObjectByHandle (ordinal 246) ─────────────── */
static void bridge_ObReferenceObjectByHandle(void)
{
    /* Xbox: NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, PVOID ObjectType, PVOID* Object)
     * 3 args (not 6 like Windows NT) */
    uint32_t handle = STACK_ARG(0);
    uint32_t obj_type = STACK_ARG(1);
    uint32_t object_ptr = STACK_ARG(2);
    /* Threads have a guest object (see thobj_alloc); -2 is NtCurrentThread. */
    uint32_t thread = handle == 0xFFFFFFFEu ? thobj_current()
                                            : thobj_from_token(handle);

    if (thread && obj_type && obj_type == fobj_type_va()) {
        if (object_ptr) BRIDGE_MEM32(object_ptr) = 0;
        g_eax = 0xC0000024u;                     /* STATUS_OBJECT_TYPE_MISMATCH */
        return;
    }
    if (thread) {
        thobj_ref(thread);
        if (object_ptr) BRIDGE_MEM32(object_ptr) = thread;
        g_eax = 0;
        return;
    }
    /* Files have a guest FILE_OBJECT (Guest file objects). Asked for as
     * another type, or a file type asked of something else, the console
     * answers STATUS_OBJECT_TYPE_MISMATCH (NT's ObReferenceObjectByHandle;
     * nxdk passes &IoFileObjectType). */
    {
        int slot = fobj_for_token(handle, 1);
        if (slot >= 0) {
            uint32_t body;
            if (obj_type && obj_type != fobj_type_va()) {
                if (object_ptr) BRIDGE_MEM32(object_ptr) = 0;
                g_eax = 0xC0000024u;             /* STATUS_OBJECT_TYPE_MISMATCH */
                return;
            }
            if (!object_ptr) {                   /* no way to give the reference back */
                g_eax = 0xC000000Du;             /* STATUS_INVALID_PARAMETER */
                return;
            }
            body = fobj_reference(handle);
            BRIDGE_MEM32(object_ptr) = body;
            g_eax = body ? 0 : 0xC000009Au;      /* STATUS_INSUFFICIENT_RESOURCES (or closed meanwhile) */
            return;
        }
        if (obj_type && obj_type == fobj_type_va()) {
            if (object_ptr) BRIDGE_MEM32(object_ptr) = 0;
            g_eax = 0xC0000024u;                 /* not a file */
            return;
        }
    }
    /* Other objects still have no guest body: success with NULL, as before
     * (said once, so a title that needs one shows up). */
    {
        static volatile LONG said;
        if (InterlockedExchange(&said, 1) == 0)
            fprintf(stderr, "  [KERNEL] ObReferenceObjectByHandle(0x%08X, type 0x%08X): no guest"
                            " body for this kind of object, NULL returned (said once)\n",
                    handle, obj_type);
    }
    if (object_ptr) BRIDGE_MEM32(object_ptr) = 0;
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* ── RtlRaiseException (ordinal 302) ─────────────────────
 * VOID RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord)
 *
 * Called by CRT / SEH code to raise structured exceptions. On the console
 * the kernel dispatches it through the thread's SEH chain (xbox_seh.c).
 *
 * C++ throws (0xE06D7363) are dispatched by default, so the title's catch
 * blocks run (MarkPremier/xboxrecomp 3f45f572, MIT): __CxxFrameHandler
 * unwinds through RtlUnwind, runs the catch funclet and leaves through
 * _JumpToContinuation, which the lifter turns into a native longjmp
 * (recomp_eh_continue, tools/recomp/cxx_eh.py). RECOMP_EH_DISPATCH=0 turns
 * that off. Every other code is dispatched only with RECOMP_SEH=1 (opt-in):
 * __except filters run, an __except block is resumed by longjmp
 * (tools/recomp/seh3.py), __finally blocks run on the unwind. Otherwise, and
 * when nothing handles it, the raise is logged and returns, as it always did.
 */
static void bridge_RtlRaiseException(void)
{
    uint32_t record_ptr = STACK_ARG(0);
    uint32_t code = record_ptr ? BRIDGE_MEM32(record_ptr) : 0;

    static int raise_count = 0;
    raise_count++;
    if (raise_count <= 10) {
        fprintf(stderr, "  [KERNEL] RtlRaiseException: record=0x%08X code=0x%08X (#%d)\n",
                record_ptr, code, raise_count);
        fflush(stderr);
    }

    /* Float exceptions (0xC0000090-0xC0000096) with nothing dispatching
     * them: the CRT handler that would clear the x87/SSE status never
     * runs, the caller re-checks the status, sees the exception still
     * pending and re-raises forever. Clear it here instead. */
    if (code >= 0xC0000090u && code <= 0xC0000096u && !xbox_SehWantsDispatch(code)) {
        _clearfp();
    }

    if (record_ptr && xbox_SehWantsDispatch(code)) {
        /* stdcall, one argument: the caller's esp after the call is
         * g_esp + 4 (kernel_thunk_dispatch popped the return address,
         * which is still at g_esp - 4). */
        if (!xbox_SehRaise(record_ptr, BRIDGE_MEM32(g_esp - 4), g_esp + 4)
                && code == 0xE06D7363u) {
            fprintf(stderr, "  [EH] C++ exception record 0x%08X not caught by the title\n",
                    record_ptr);
            fflush(stderr);
        }
    }

    g_eax = 0;
}

/* ── MmMapIoSpace (ordinal 177) ──────────────────────────
 * PVOID MmMapIoSpace(ULONG_PTR PhysicalAddress, ULONG NumberOfBytes, ULONG Protect)
 *
 * Maps physical memory into virtual address space. It handed back a fresh
 * heap block, detached from what the title asked to map: a driver reading
 * NV2A registers through it read zeros, and its writes went nowhere.
 * Now the address that already maps that physical memory here:
 *   - the device space, 0xFD000000 and up (NV2A, the MCPX's APU, ACI, USB,
 *     NIC, flash), which the memory layout maps at its own address, as the
 *     console's kernel does [guess: the Xbox memory map's identity-mapped
 *     device window; not checked on hardware];
 *   - RAM, through the contiguous window (0x80000000 | physical), which is
 *     the console's own mapping of all of RAM;
 *   - anything else (nothing the console has) keeps the old heap block.
 * Lead: the 2026-12-13 sweep's L310 (Xermu ae0fe1e7, GPL, idea only). */
static int mmio_mapped_va(uint32_t va)
{
    return va >= 0xFD000000u
        || (va >= XBOX_CONTIG_BASE && va - XBOX_CONTIG_BASE < g_xbox_total_ram);
}

static void bridge_MmMapIoSpace(void)
{
    uint32_t phys_addr = STACK_ARG(0);
    uint32_t num_bytes = STACK_ARG(1);
    uint32_t protect = STACK_ARG(2);
    uint32_t xbox_va;

    if (phys_addr >= 0xFD000000u)
        xbox_va = phys_addr;
    else if (g_xbox_total_ram && phys_addr < g_xbox_total_ram
             && num_bytes <= g_xbox_total_ram - phys_addr)
        xbox_va = XBOX_CONTIG_BASE | phys_addr;
    else
        xbox_va = xbox_HeapAlloc(num_bytes, 4096);

    fprintf(stderr, "  [KERNEL] MmMapIoSpace: phys=0x%08X size=%u → Xbox VA 0x%08X\n",
            phys_addr, num_bytes, xbox_va);
    fflush(stderr);

    g_eax = xbox_va;
}

/* ── MmPersistContiguousMemory (ordinal 178) ─────────────
 * VOID MmPersistContiguousMemory(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN Persist)
 *
 * Marks contiguous memory as persistent across reboots (for save data).
 * No-op for recompilation.
 */
static void bridge_MmPersistContiguousMemory(void)
{
    /* No-op stub */
    g_eax = 0;
}

/* ── Generic fallback for simple value-only functions ────── */
static void bridge_generic_stub(void)
{
    /* Success-returning stub for functions whose callers only check for 0.
     * Deliberately silent: the caller (kernel_thunk_dispatch) warns for
     * ordinals with no bridge at all, which is the case worth hearing about. */
    g_eax = 0;
}


/* ══════════════════════════════════════════════════════════════════════════
 * Wrappers for the ordinals Halo 2276's thunk table binds but the bridge did
 * not route. Every one of these already had a working xbox_* implementation in
 * src/kernel/*.c; only the wrapper that moves arguments off the simulated stack
 * was missing, so each call was silently a no-op returning 0.
 *
 * Guest pointers go through XBOX_TO_NATIVE, which maps NULL to NULL. Scalars
 * pass straight through. Handles are tokens, not host HANDLEs, so they go
 * through bridge_resolve_handle / bridge_write_handle.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── AvGetSavedDataAddress (ordinal 1, void) */
static void bridge_AvGetSavedDataAddress(void)
{
    g_eax = (uint32_t)xbox_AvGetSavedDataAddress();
}

/* ── AvSendTVEncoderOption (ordinal 2, 4 args) */
static void bridge_AvSendTVEncoderOption(void)
{
    xbox_AvSendTVEncoderOption(XBOX_TO_NATIVE(STACK_ARG(0)),
                               STACK_ARG(1), STACK_ARG(2),
                               (PULONG)XBOX_TO_NATIVE(STACK_ARG(3)));
    g_eax = 0;
}

/* ── ExFreePool (ordinal 17, 1 arg)
 * Was resolving to a DATA address before the kernel_data_va_for_ordinal fix,
 * so the title was calling into kernel data. Even after that it was an
 * unbridged no-op, which leaks every pool block the title ever frees.
 *
 * Deliberately does NOT call xbox_ExFreePool: that one HeapFrees its argument
 * on the host heap, but every pool block reaches the title as a guest VA from
 * xbox_HeapAlloc, so only the guest heap can release it. xbox_HeapFree answers
 * through the block table and takes the raw 32-bit guest VA. */
static void bridge_ExFreePool(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── IoCreateDevice (ordinal 65, 6 args) ────────────────
 *
 * NTSTATUS IoCreateDevice(PDRIVER_OBJECT DriverObject,
 *                         ULONG DeviceExtensionSize,
 *                         PANSI_STRING DeviceName,
 *                         DEVICE_TYPE DeviceType,
 *                         BOOLEAN Exclusive,
 *                         PDEVICE_OBJECT *DeviceObject);
 *
 * Deliberately does NOT call xbox_IoCreateDevice. That one allocates from the
 * host heap and writes a 64-bit native pointer through this 4-byte guest
 * out-parameter -- the memory-model mismatch the NOT ROUTED note below
 * describes. The object has to live in guest memory because the caller
 * immediately walks it, so allocate it there.
 *
 * Leaving the ordinal unbridged was not the safe option it looked like: the
 * unresolved thunk returns 0, which is STATUS_SUCCESS, so the title proceeds
 * with a NULL device. Wreckless reads DeviceExtension from it and `rep stosd`s
 * DeviceExtensionSize bytes through the NULL, erasing the fake TIB at guest
 * VA 0. The crash surfaced in SetLastError, thousands of calls later.
 *
 * Layout is the Xbox DEVICE_OBJECT: Flags at 0x14, DeviceExtension at 0x18,
 * DeviceType at 0x1C, StackSize at 0x1D, header 0x38 bytes. Only the fields a
 * title actually reads are filled; the rest is zero, which is what a freshly
 * created device object holds anyway.
 */
#define XBOX_DEVICE_OBJECT_SIZE 0x38u

static void bridge_IoCreateDevice(void)
{
    uint32_t extension_size = STACK_ARG(1);
    uint32_t device_type    = STACK_ARG(3);
    uint32_t out_va         = STACK_ARG(5);
    uint32_t object_va;

    if (!out_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }

    object_va = xbox_HeapAlloc(XBOX_DEVICE_OBJECT_SIZE + extension_size, 16);
    if (!object_va) {
        g_eax = 0xC000009Au;   /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }

    memset(XBOX_TO_NATIVE(object_va), 0,
           XBOX_DEVICE_OBJECT_SIZE + extension_size);
    BRIDGE_MEM16(object_va + 0x02) = (uint16_t)XBOX_DEVICE_OBJECT_SIZE;
    BRIDGE_MEM32(object_va + 0x04) = 1;                 /* ReferenceCount   */
    BRIDGE_MEM32(object_va + 0x08) = STACK_ARG(0);      /* DriverObject     */
    BRIDGE_MEM32(object_va + 0x18) =                    /* DeviceExtension  */
        extension_size ? object_va + XBOX_DEVICE_OBJECT_SIZE : 0;
    BRIDGE_MEM8(object_va + 0x1C)  = (uint8_t)device_type;
    BRIDGE_MEM8(object_va + 0x1D)  = 1;                 /* StackSize        */

    BRIDGE_MEM32(out_va) = object_va;
    g_eax = 0;                                          /* STATUS_SUCCESS   */
}

/* ── KeCancelTimer (ordinal 97, 1 arg)
 * BOOLEAN KeCancelTimer(PKTIMER Timer) -- returns whether it was set. */
static void bridge_KeCancelTimer(void)
{
/* Both halves: the shadow object this runtime keeps, and the firing
     * table above, or a cancelled timer keeps calling its DPC. */
    uint32_t timer_va = STACK_ARG(0);

    /* Only the firing table: bridged timers never reach the host-layout
     * timer code in kernel_sync.c. xbox_KeCancelTimer was also called on
     * the guest KTIMER, but its XBOX_KTIMER is a host struct (three
     * pointers, then Inserted at +24): over guest memory it read the
     * header bytes as a timer-queue handle and TimerListEntry's first byte
     * as Inserted, and with that byte non-zero it returned TRUE for a timer
     * that was not armed and passed the header to DeleteTimerQueueTimer. */
    g_eax = (uint32_t)xbox_kernel_cancel_timer(timer_va);
}

/* ── KeDisconnectInterrupt (ordinal 100, 1 arg) */
static void bridge_KeDisconnectInterrupt(void)
{
    g_eax = (uint32_t)xbox_KeDisconnectInterrupt(
        (PXBOX_KINTERRUPT)XBOX_TO_NATIVE(STACK_ARG(0)));
}

/* ── KeSetBasePriorityThread (ordinal 143, 2 args)
 *    KeQueryBasePriorityThread (ordinal 124, 1 arg)
 *
 * The thread argument is a guest KTHREAD (thobj_alloc's object, which XAPI's
 * SetThreadPriority gets from ObReferenceObjectByHandle), not a host handle.
 * Passed on as one, Windows failed the call and the POSIX shim read the
 * guest object's bytes as its own thread record, so no guest thread's
 * priority ever reached its host thread (SSX 3's sound threads lost the one
 * guest core to its main thread: apexJCL/xboxrecomp dd73dd7, MIT). Its host
 * thread is the caller's own, the KE shadow's handle (workers, from spawn)
 * or the one thobj_current kept. guest_priority=0 leaves host priorities
 * alone, for A/B. */
static HANDLE bridge_thread_host(uint32_t thread_va)
{
    static int s_on = -1;
    HANDLE h;

    if (s_on < 0)
        s_on = recomp_env_int(RENV_GUEST_PRIORITY, 1) != 0;
    if (!s_on || !thread_va)
        return NULL;
    if (thread_va == g_thread_obj_va)
        return GetCurrentThread();
    h = ke_shadow_lookup(thread_va);
    return h ? h : thobj_host_of(thread_va);
}

/* cpu=one: the thread's host handle as the scheduler knows it, whatever
 * RECOMP_DEBUG=guest_priority says (that switch is about host priorities). */
static HANDLE bridge_cpu_thread(uint32_t thread_va)
{
    HANDLE h;

    if (!thread_va || !xbox_CpuOne())
        return NULL;
    if (thread_va == g_thread_obj_va)
        return GetCurrentThread();
    h = ke_shadow_lookup(thread_va);
    return h ? h : thobj_host_of(thread_va);
}

static void bridge_KeQueryBasePriorityThread(void)
{
    HANDLE host = bridge_thread_host(STACK_ARG(0)), ch;
    int rel;

    /* On the one guest CPU the priority is the scheduler's. */
    if ((ch = bridge_cpu_thread(STACK_ARG(0))) && xbox_CpuGetPriority(ch, &rel)) {
        g_eax = (uint32_t)rel;
        return;
    }
    g_eax = host ? (uint32_t)xbox_KeQueryBasePriorityThread(host) : 0;
}

static void bridge_KeSetBasePriorityThread(void)
{
    HANDLE host = bridge_thread_host(STACK_ARG(0)), ch;
    int prev;

    /* The guest priority, for the wake hand-off (kernel_wake.h). */
    xbox_WakeSetPriority(STACK_ARG(0), (int32_t)STACK_ARG(1));
    /* On the one guest CPU the priority is the scheduler's. */
    if ((ch = bridge_cpu_thread(STACK_ARG(0)))
            && xbox_CpuSetPriority(ch, (int)(LONG)STACK_ARG(1), &prev)) {
        g_eax = (uint32_t)prev;
        return;
    }
    g_eax = host ? (uint32_t)xbox_KeSetBasePriorityThread(
                       host, (LONG)STACK_ARG(1))
                 : 0;
}

/* ── KeStallExecutionProcessor (ordinal 151, 1 arg) */
static void bridge_KeStallExecutionProcessor(void)
{
    xbox_KeStallExecutionProcessor(STACK_ARG(0));
    g_eax = 0;
}

/* ── MmLockUnlockBufferPages (ordinal 175, 3 args) */
static void bridge_MmLockUnlockBufferPages(void)
{
    xbox_MmLockUnlockBufferPages(XBOX_TO_NATIVE(STACK_ARG(0)),
                                 STACK_ARG(1), (BOOLEAN)STACK_ARG(2));
    g_eax = 0;
}

/* ── MmQueryAllocationSize (ordinal 180, 1 arg)
 *
 * Answered from the guest heap's block table, NOT from xbox_MmQueryAllocationSize.
 * That one calls VirtualQuery, which on a translated guest address reports the
 * size of the whole 64 MB guest mapping -- a confidently wrong answer where the
 * title expects the size of the block it allocated. This is the memory-model
 * check the parked-bridge list below asks for, done: the question is about
 * guest memory, so only the guest allocator can answer it.
 */
static void bridge_MmQueryAllocationSize(void)
{
    /* Contiguous blocks live in their own arena now; ask it first. */
    uint32_t va = STACK_ARG(0);
    uint32_t n = xbox_ContiguousBlockSize(va);

    g_eax = n ? n : xbox_HeapBlockSize(va);
}

/* ── NtCreateMutant (ordinal 192, 3 args) */
static void bridge_NtCreateMutant(void)
{
    uint32_t handle_va = STACK_ARG(0);
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING name;
    HANDLE h = NULL;
    NTSTATUS st;

    uint32_t named = named_open_existing(STACK_ARG(1), NAMED_MUTANT, handle_va, 1);

    if (named != 0xFFFFFFFFu) {          /* a name that exists */
        g_eax = named;
        return;
    }
    bridge_build_oa(STACK_ARG(1), &oa, &name);
    st = xbox_NtCreateMutant(&h, STACK_ARG(1) ? &oa : NULL,
                             (BOOLEAN)STACK_ARG(2));
    if (st >= 0 && handle_va) bridge_write_handle(handle_va, h);
    if (st >= 0)
        named_created(STACK_ARG(1), NAMED_MUTANT, h);
    g_eax = (uint32_t)st;
}

/* ── NtReleaseMutant (ordinal 221, 2 args)
 *
 * NTSTATUS NtReleaseMutant(HANDLE MutantHandle, PLONG PreviousCount);
 *
 * The partner of NtCreateMutant above, and routing one without the other is a
 * deadlock generator: the create succeeds, the release silently does nothing,
 * and the mutex stays held forever by a thread that has already exited.
 *
 * That is what the Xbox Dashboard's audio streaming did. Each ambient WAV gets
 * five events, a worker thread and a mutant; the worker finished, failed to
 * release, and terminated. The next attempt could not take the mutex, so the
 * dashboard reopened the same file and spawned another worker with another
 * 512 KB stack, forever -- visible only as a heap that climbed and a tick that
 * never returned.
 *
 * Memory model: a handle token in, an optional 4-byte LONG out through a guest
 * address. Nothing allocates, frees, or hands back a host pointer.
 */
static void bridge_NtReleaseMutant(void)
{
    uint32_t count_va = STACK_ARG(1);

    HANDLE h = bridge_resolve_handle(STACK_ARG(0));

    xbox_CpuSignalBegin(h);
    g_eax = (uint32_t)xbox_NtReleaseMutant(
        h, count_va ? (PLONG)XBOX_TO_NATIVE(count_va) : NULL);
    if (g_eax == 0)
        xbox_CpuSignalled(h, 1, 1);         /* MUTANT_INCREMENT, assumed (cpu=one) */
}

/* -- NtSuspendThread (ordinal 231, 2 args) --------------------------------
 *
 * NTSTATUS NtSuspendThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount);
 *
 * The implementation was already here and only the dispatch entry was missing,
 * which is worse than an outright stub: the call returned 0, so a thread that
 * parked itself believed it had stopped and carried straight on. Wreckless
 * does that on a worker, and the "suspended" thread spun through 289 million
 * kernel calls while the title thought it was idle.
 */
static void bridge_NtSuspendThread(void)
{
    uint32_t count_va = STACK_ARG(1);

    g_eax = (uint32_t)xbox_NtSuspendThread(
        bridge_resolve_handle(STACK_ARG(0)),
        count_va ? (PULONG)XBOX_TO_NATIVE(count_va) : NULL);
}

/* ── NtResumeThread (ordinal 224, 2 args) */
static void bridge_NtResumeThread(void)
{
    uint32_t token = STACK_ARG(0), prev_va = STACK_ARG(1);
    HANDLE h = bridge_resolve_handle(token);

    g_eax = (uint32_t)xbox_NtResumeThread(h, (PULONG)XBOX_TO_NATIVE(prev_va));
    /* Said so a worker created suspended that never starts is not silent,
     * whether nobody resumed it or the resume failed (TD2002, 2026-11-24).
     * Every failure is said; a success only the first 8 times, then at each
     * power of two: Maximum Chase suspends and resumes two workers in a loop,
     * 1.4 million lines a run when every one was said (2026-12-07). */
    static volatile LONG s_resumes;
    LONG n = InterlockedIncrement(&s_resumes);
    if (g_eax != 0 || !h || n <= 8 || (n & (n - 1)) == 0) {
        fprintf(stderr, "  [KERNEL] NtResumeThread: token=0x%08X%s -> status=0x%08X"
                " previous=%d (resume %ld)\n", token, h ? "" : " (no host handle)", g_eax,
                prev_va ? (int)BRIDGE_MEM32(prev_va) : -1, (long)n);
        fflush(stderr);
    }
}

/* ── ObfDereferenceObject (ordinal 250, fastcall: object in ecx)
 * Not STACK_ARG(0). Xbox uses __fastcall here, so the argument never reaches
 * the stack and the arg-size entry is 0. Reading it off the stack would
 * dereference whatever the caller happened to leave there. */
static void bridge_ObfDereferenceObject(void)
{
    thobj_unref(g_ecx);   /* no-op unless ecx is a thread object */
    fobj_dereference(g_ecx);   /* likewise for a file object */
    xbox_ObfDereferenceObject(XBOX_TO_NATIVE(g_ecx));
    g_eax = 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * More wrappers for xbox_* implementations that had no route. Same rule as
 * the block above: each one was checked against the memory-model bar --
 * reads/writes only happen at caller-supplied guest addresses, XBOX_TO_NATIVE
 * maps guest NULL to host NULL, and none of them allocates, frees, or hands
 * back a host pointer. Any exception is noted in place.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── ObfReferenceObject (ordinal 251, fastcall: object in ecx)
 * Mirror of 250. Xbox uses __fastcall here too, so the argument never reaches
 * the stack and the arg-size entry is 0; reading it off the stack would
 * dereference whatever the caller happened to leave there. */
static void bridge_ObfReferenceObject(void)
{
    thobj_ref(g_ecx);     /* no-op unless ecx is a thread object */
    fobj_add_ref(g_ecx);  /* likewise for a file object */
    xbox_ObfReferenceObject(XBOX_TO_NATIVE(g_ecx));
    g_eax = 0;
}

/* ── HalReadSMBusValue / HalWriteSMBusValue (ordinals 45 / 50, 4 args)
 *
 * The SMC side of the AV-pack / temperature queries titles make at init.
 * Unrouted they read 0 -- "no AV pack connected" -- which made D3D pick the
 * lowest common denominator display mode and 40C sensors read as 0C.
 *
 * HalReadSMBusValue writes one ULONG through a caller-supplied DataValue and
 * nothing else; HalWriteSMBusValue is all scalars. Both are the safe kind the
 * note below names.
 */
static void bridge_HalReadSMBusValue(void)
{
    uint32_t data_va = STACK_ARG(3);

    g_eax = (uint32_t)xbox_HalReadSMBusValue(
        (UCHAR)STACK_ARG(0), (UCHAR)STACK_ARG(1),
        (BOOLEAN)STACK_ARG(2), (PULONG)XBOX_TO_NATIVE(data_va));
}

static void bridge_HalWriteSMBusValue(void)
{
    g_eax = (uint32_t)xbox_HalWriteSMBusValue(
        (UCHAR)STACK_ARG(0), (UCHAR)STACK_ARG(1),
        (BOOLEAN)STACK_ARG(2), STACK_ARG(3));
}

/* ── HalReadWritePCISpace (ordinal 46, 6 args)
 *
 * PCI config space for the NV2A/southbridge; on reads the kernel serves a
 * zeroed buffer, so only a memset at a caller-supplied address happens. */
static void bridge_HalReadWritePCISpace(void)
{
    xbox_HalReadWritePCISpace(
        STACK_ARG(0), STACK_ARG(1), STACK_ARG(2),
        XBOX_TO_NATIVE(STACK_ARG(3)), STACK_ARG(4), (BOOLEAN)STACK_ARG(5));
    g_eax = 0;
}

/* ── HalRequestSoftwareInterrupt / HalClearSoftwareInterrupt (48 / 38)
 * FASTCALL, the level in cl, as KfRaiseIrql's (Cxbx-Reloaded's
 * EmuKrnlHal.cpp declares both FASTCALL, after the NT HAL). Read from the
 * stack and popped as one stdcall argument, a call took 4 bytes its caller
 * never pushed and left esp off by 4 (spriteice/xboxrecomp 49cb1df, MIT).
 * DPC/APC delivery hooks with no interrupt-driven machinery behind them
 * here; both xbox_* versions are documented no-ops. */
static void bridge_HalRequestSoftwareInterrupt(void)
{
    xbox_HalRequestSoftwareInterrupt((KIRQL)g_ecx);
    g_eax = 0;
}

static void bridge_HalClearSoftwareInterrupt(void)
{
    xbox_HalClearSoftwareInterrupt((KIRQL)g_ecx);
    g_eax = 0;
}

/* ── ExSaveNonVolatileSetting (ordinal 29, 4 args)
 *
 * The write half of the EEPROM pair whose read side is already routed.
 * xbox_ExSaveNonVolatileSetting logs and returns success without ever reading
 * the Value buffer, so marshalling it across is cosmetic but keeps the write
 * path out of the unknowable-stub category. */
static void bridge_ExSaveNonVolatileSetting(void)
{
    g_eax = (uint32_t)xbox_ExSaveNonVolatileSetting(
        STACK_ARG(0), STACK_ARG(1), XBOX_TO_NATIVE(STACK_ARG(2)),
        STACK_ARG(3));
}

/* ── MmUnmapIoSpace (ordinal 183, 2 args)
 *
 * Deliberately does NOT call xbox_MmUnmapIoSpace: that one VirtualFrees its
 * argument, but the mapping coming back out of bridge_MmMapIoSpace was carved
 * from the guest heap, so only the guest heap can release it. xbox_HeapFree
 * matches against the block table and takes the raw 32-bit guest VA. */
static void bridge_MmUnmapIoSpace(void)
{
    /* Only a heap block MmMapIoSpace made; a device or RAM address is the
     * memory itself (see MmMapIoSpace). */
    if (!mmio_mapped_va(STACK_ARG(0)))
        xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── IoDeleteDevice (ordinal 68, 1 arg)
 *
 * Same memory model as MmUnmapIoSpace: bridge_IoCreateDevice allocates the
 * device object on the guest heap, so deletion has to answer there too --
 * HeapFree (what xbox_IoDeleteDevice calls) would free a pointer that heap
 * never saw. */
static void bridge_IoDeleteDevice(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── KeQueryInterruptTime (ordinal 125, void)
 * Returns a 64-bit tick count; the caller reads it as edx:eax, so the high
 * half goes to g_edx exactly like the performance-counter bridges. */
static void bridge_KeQueryInterruptTime(void)
{
    uint64_t t = xbox_KeQueryInterruptTime();

    g_eax = (uint32_t)t;
    g_edx = (uint32_t)(t >> 32);
}

/* ── KeSaveFloatingPointState / KeRestoreFloatingPointState (142 / 139, 1 arg)
 *
 * D3D brackets its fixed-function transform code with these on hardware. The
 * xbox_* side keeps the guest's x87 control word and MXCSR in the
 * KFLOATING_SAVE and hands out the console's clean state (kernel_hal.c), so
 * marshalling is a pass-through of one address. */
static void bridge_KeSaveFloatingPointState(void)
{
    g_eax = (uint32_t)xbox_KeSaveFloatingPointState(
        XBOX_TO_NATIVE(STACK_ARG(0)));
}

static void bridge_KeRestoreFloatingPointState(void)
{
    g_eax = (uint32_t)xbox_KeRestoreFloatingPointState(
        XBOX_TO_NATIVE(STACK_ARG(0)));
}

/* ── NtCreateSemaphore (ordinal 193, 4 args)
 *
 * Handle-shaped twin of NtCreateEvent/NtCreateMutant. The native HANDLE is
 * 8 bytes and the guest slot is 4, so the create goes through a local and the
 * result lands via bridge_write_handle. */
static void bridge_NtCreateSemaphore(void)
{
    uint32_t handle_va = STACK_ARG(0);
    HANDLE h = NULL;
    NTSTATUS st;
    uint32_t named = named_open_existing(STACK_ARG(1), NAMED_SEMAPHORE, handle_va, 1);

    if (named != 0xFFFFFFFFu) {          /* a name that exists */
        g_eax = named;
        return;
    }
    st = xbox_NtCreateSemaphore(
        &h, XBOX_TO_NATIVE(STACK_ARG(1)),
        (LONG)STACK_ARG(2), (LONG)STACK_ARG(3));
    if (st >= 0 && handle_va)
        bridge_write_handle(handle_va, h);
    if (st >= 0)
        named_created(STACK_ARG(1), NAMED_SEMAPHORE, h);
    g_eax = (uint32_t)st;
}

/* ── NtReleaseSemaphore (ordinal 222, 3 args)
 * Handle token in, LONG by value, optional 4-byte PLONG out. */
static void bridge_NtReleaseSemaphore(void)
{
    uint32_t count_va = STACK_ARG(2);
    HANDLE h = bridge_resolve_handle(STACK_ARG(0));
    LONG n = (LONG)STACK_ARG(1);

    xbox_CpuSignalBegin(h);
    g_eax = (uint32_t)xbox_NtReleaseSemaphore(
        h, n, count_va ? (PLONG)XBOX_TO_NATIVE(count_va) : NULL);
    if (g_eax == 0)                         /* SEMAPHORE_INCREMENT, assumed (cpu=one) */
        xbox_CpuSignalled(h, n > 0 ? (int)n : 1, 1);
}

/* ── KeAlertThread (ordinal 93, 2 args)
 * Thread passed as an object; resolves through the handle table the way the
 * Nt* thread calls do, degrading to a pass-through for synthetic handles. */
static void bridge_KeAlertThread(void)
{
    g_eax = (uint32_t)xbox_KeAlertThread(
        bridge_resolve_handle(STACK_ARG(0)), (KPROCESSOR_MODE)STACK_ARG(1));
}

/* ── KeWaitForMultipleObjects (ordinal 158, 8 args)
 *
 * KeWaitForSingleObject is routed; the multiple-object sibling was not. Like
 * NtWaitForMultipleObjectsEx, the Objects[] array in guest memory holds 32-bit
 * handle tokens, so each is resolved before the native wait sees it. */
#define BRIDGE_MAXIMUM_WAIT_OBJECTS 64

static void bridge_KeWaitForMultipleObjects(void)
{
    uint32_t count      = STACK_ARG(0);
    uint32_t objects_va = STACK_ARG(1);
    uint32_t wait_type  = STACK_ARG(2);
    uint32_t alertable  = STACK_ARG(5);   /* 3=WaitReason, 4=WaitMode */
    uint32_t timeout_va = STACK_ARG(6);
    HANDLE handles[BRIDGE_MAXIMUM_WAIT_OBJECTS], wake;
    uint32_t i;
    int apc;

    if (count == 0) {
        g_eax = (uint32_t)STATUS_INVALID_PARAMETER;
        return;
    }
    wake = count < BRIDGE_MAXIMUM_WAIT_OBJECTS
         ? gapc_alert_event(STACK_ARG(4), alertable, timeout_va, wait_type == 0) : NULL;
    if ((apc = gapc_wait_enter(STACK_ARG(4), alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    if (count > BRIDGE_MAXIMUM_WAIT_OBJECTS)
        count = BRIDGE_MAXIMUM_WAIT_OBJECTS;
    /* Object pointers, as in KeWaitForSingleObject: a shadowed object (an
     * event, or a thread) waits on its host twin. */
    for (i = 0; i < count; i++) {
        uint32_t obj = objects_va ? BRIDGE_MEM32(objects_va + i * 4) : 0;

        handles[i] = ke_event_shadow(obj);
        ke_event_sync_for_wait(obj, handles[i]);
        if (!handles[i])
            handles[i] = bridge_resolve_handle(obj);
    }

    for (i = 0; wake && i < count; i++)
        if (!handles[i])
            wake = NULL;                 /* an object with no host twin */
    if (wake)
        g_eax = gapc_alertable_wait(handles, count, wake, timeout_va);
    else
        g_eax = (uint32_t)xbox_KeWaitForMultipleObjects(
            count, (PVOID *)handles, wait_type,
            STACK_ARG(3), (KPROCESSOR_MODE)STACK_ARG(4),
            (BOOLEAN)alertable, XBOX_TO_NATIVE(timeout_va),
            XBOX_TO_NATIVE(STACK_ARG(7)));
    g_eax = gapc_wait_leave(g_eax, STACK_ARG(4), alertable);
}

#undef BRIDGE_MAXIMUM_WAIT_OBJECTS

/* ── NtSetSystemTime (ordinal 228, 2 args)
 * Accepts the new time, ignores it, reports the old one through the optional
 * PreviousTime out-parameter (8-byte FILETIME at a guest address). */
static void bridge_NtSetSystemTime(void)
{
    uint32_t prev_va = STACK_ARG(1);

    g_eax = (uint32_t)xbox_NtSetSystemTime(
        XBOX_TO_NATIVE(STACK_ARG(0)),
        prev_va ? (PLARGE_INTEGER)XBOX_TO_NATIVE(prev_va) : NULL);
}

/* ── ObReferenceObjectByName (ordinal 247, 5 args)
 *
 * The ANSI_STRING is rebuilt by hand (native struct has a 64-bit Buffer at
 * offset 8, the guest one a 32-bit Buffer at offset 4) and the Object
 * out-parameter is filled through a local so the 8-byte NULL store lands in a
 * local instead of spilling past a 4-byte guest slot. */
static void bridge_ObReferenceObjectByName(void)
{
    uint32_t name_va   = STACK_ARG(0);
    uint32_t object_va = STACK_ARG(4);
    XBOX_ANSI_STRING name;
    PVOID object_local = NULL;

    if (!name_va) {
        g_eax = (uint32_t)STATUS_INVALID_PARAMETER;
        return;
    }
    name.Length        = BRIDGE_MEM16(name_va);
    name.MaximumLength = BRIDGE_MEM16(name_va + 2);
    name.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(name_va + 4));

    g_eax = (uint32_t)xbox_ObReferenceObjectByName(
        &name, STACK_ARG(1), XBOX_TO_NATIVE(STACK_ARG(2)),
        XBOX_TO_NATIVE(STACK_ARG(3)), &object_local);
    if (object_va)
        BRIDGE_MEM32(object_va) = (uint32_t)(uintptr_t)object_local;
}

/* ── RtlInitUnicodeString (ordinal 290, 2 args)
 *
 * Mirror of the RtlInitAnsiString bridge: the guest UNICODE_STRING is
 * { USHORT Length; USHORT MaximumLength; 32-bit Buffer; } and the Buffer field
 * must carry the guest VA of the source, so the fields are written by hand
 * rather than letting the native xbox_* write a 64-bit host pointer into a
 * 4-byte guest slot. Lengths are in bytes (wide chars x2). */
static void bridge_RtlInitUnicodeString(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);

    if (!dest_va) {
        g_eax = 0;
        return;
    }
    if (src_va) {
        const uint16_t *wp = (const uint16_t *)XBOX_TO_NATIVE(src_va);
        size_t bytes = 0;

        while (wp[bytes / 2])
            bytes += sizeof(uint16_t);
        if (bytes > 0xFFFE)
            bytes = 0xFFFE;
        BRIDGE_MEM16(dest_va + 0) = (uint16_t)bytes;
        BRIDGE_MEM16(dest_va + 2) = (uint16_t)(bytes + sizeof(uint16_t));
        BRIDGE_MEM32(dest_va + 4) = src_va;
    } else {
        BRIDGE_MEM16(dest_va + 0) = 0;
        BRIDGE_MEM16(dest_va + 2) = 0;
        BRIDGE_MEM32(dest_va + 4) = 0;
    }
    g_eax = 0;
}

/* ── RtlTimeFieldsToTime (ordinal 304, 2 args)
 * Counterpart of the routed RtlTimeToTimeFields: reads a XBOX_TIME_FIELDS and
 * writes a LARGE_INTEGER, both at caller-supplied guest addresses. */
static void bridge_RtlTimeFieldsToTime(void)
{
    g_eax = (uint32_t)xbox_RtlTimeFieldsToTime(
        (PXBOX_TIME_FIELDS)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PLARGE_INTEGER)XBOX_TO_NATIVE(STACK_ARG(1)));
}

/* ── PhyGetLinkState (ordinal 252, 1 arg) */
static void bridge_PhyGetLinkState(void)
{
    g_eax = (uint32_t)xbox_PhyGetLinkState((BOOLEAN)STACK_ARG(0));
}

/* ── PhyInitialize (ordinal 253, 2 args) */
static void bridge_PhyInitialize(void)
{
    g_eax = (uint32_t)xbox_PhyInitialize((BOOLEAN)STACK_ARG(0),
                                         XBOX_TO_NATIVE(STACK_ARG(1)));
}

/* ── RtlTimeToTimeFields (ordinal 305, 2 args) */
static void bridge_RtlTimeToTimeFields(void)
{
    xbox_RtlTimeToTimeFields(
        (PLARGE_INTEGER)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PXBOX_TIME_FIELDS)XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── XcSHAInit / XcSHAUpdate / XcSHAFinal (ordinals 335-337) */
static void bridge_XcSHAInit(void)
{
    xbox_XcSHAInit((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

static void bridge_XcSHAUpdate(void)
{
    xbox_XcSHAUpdate((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                     (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(1)),
                     STACK_ARG(2));
    g_eax = 0;
}

static void bridge_XcSHAFinal(void)
{
    xbox_XcSHAFinal((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                    (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── XcRC4Key / XcRC4Crypt (ordinals 338-339) */
static void bridge_XcRC4Key(void)
{
    xbox_XcRC4Key((PXBOX_RC4_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                  STACK_ARG(1),
                  (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

static void bridge_XcRC4Crypt(void)
{
    xbox_XcRC4Crypt((PXBOX_RC4_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                    STACK_ARG(1),
                    (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

/* ── XcHMAC (ordinal 340, 7 args) */
static void bridge_XcHMAC(void)
{
    xbox_XcHMAC((const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(0)), STACK_ARG(1),
                (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
                (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
                (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(6)));
    g_eax = 0;
}

/* ── XcDESKeyParity (ordinal 346, 2 args) */
static void bridge_XcDESKeyParity(void)
{
    xbox_XcDESKeyParity((PUCHAR)XBOX_TO_NATIVE(STACK_ARG(0)), STACK_ARG(1));
    g_eax = 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * The rest of the xbox_* implementations that had no route. Each was checked
 * against the memory-model bar: reads or writes only happen at
 * caller-supplied guest addresses, XBOX_TO_NATIVE maps guest NULL to host
 * NULL, and nothing allocates, frees, or hands back a host pointer unless the
 * exception is stated in place. I/O Manager and HAL entries are mostly
 * documented stubs whose whole contract is a return value; the Xc* crypto
 * entries are stubs and guest-buffer operations.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── DbgBreakPoint (ordinal 5, void) */
static void bridge_DbgBreakPoint(void)
{
    xbox_DbgBreakPoint();
    g_eax = 0;
}

/* ── AvSetSavedDataAddress (ordinal 4, 1 arg) */
static void bridge_AvSetSavedDataAddress(void)
{
    xbox_AvSetSavedDataAddress(STACK_ARG(0));
    g_eax = 0;
}

/* ── HalDisableSystemInterrupt (ordinal 39, 2 args) */
static void bridge_HalDisableSystemInterrupt(void)
{
    xbox_HalDisableSystemInterrupt(STACK_ARG(0), (KIRQL)STACK_ARG(1));
    g_eax = 0;
}

/* ── HalInitiateShutdown (ordinal 360, void)
 * The implementation calls ExitProcess, so this never actually returns. */
static void bridge_HalInitiateShutdown(void)
{
    xbox_HalInitiateShutdown();
    g_eax = 0;
}

/* ── HalIsResetOrShutdownPending (ordinal 358, void) */
static void bridge_HalIsResetOrShutdownPending(void)
{
    g_eax = (uint32_t)xbox_HalIsResetOrShutdownPending();
}

/* ── WRITE_PORT_BUFFER_ULONG / WRITE_PORT_BUFFER_USHORT (334 / 333, 3 args)
 * Port I/O stubs that ignore every argument, so pointers pass through without
 * translation -- nothing dereferences them. */
static void bridge_WRITE_PORT_BUFFER_ULONG(void)
{
    xbox_WRITE_PORT_BUFFER_ULONG((PULONG)(uintptr_t)STACK_ARG(0),
        (PULONG)(uintptr_t)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

static void bridge_WRITE_PORT_BUFFER_USHORT(void)
{
    xbox_WRITE_PORT_BUFFER_USHORT((PUSHORT)(uintptr_t)STACK_ARG(0),
        (PUSHORT)(uintptr_t)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

/* ── I/O Manager stubs (ordinals 61, 62, 69, 73, 74, 79, 81-87, 359)
 *
 * The Xbox I/O manager is used internally by the XDK libraries we replace, so
 * these are all stubs whose contract is a return value plus occasional writes
 * to caller-supplied guest structures (IRP, IO_STATUS_BLOCK, symlink table).
 * None of them hands back a pointer the title dereferences.
 *
 * IofCallDriver / IofCompleteRequest are __fastcall on Xbox, so their
 * arguments live in ecx/edx, never on the stack -- the arg-size entries are 0
 * and reading STACK_ARG would dereference whatever the caller left there.
 */
static void bridge_IoBuildDeviceIoControlRequest(void)
{
    g_eax = (uint32_t)xbox_IoBuildDeviceIoControlRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        (BOOLEAN)STACK_ARG(6), bridge_resolve_handle(STACK_ARG(7)),
        (PXBOX_IO_STATUS_BLOCK)XBOX_TO_NATIVE(STACK_ARG(8)));
}

static void bridge_IoBuildSynchronousFsdRequest(void)
{
    g_eax = (uint32_t)(uintptr_t)xbox_IoBuildSynchronousFsdRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), bridge_resolve_handle(STACK_ARG(5)),
        (PXBOX_IO_STATUS_BLOCK)XBOX_TO_NATIVE(STACK_ARG(6)));
}

static void bridge_IoDeleteSymbolicLink(void)
{
    uint32_t name_va = STACK_ARG(0);
    XBOX_ANSI_STRING name;

    if (!name_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    name.Length        = BRIDGE_MEM16(name_va + 0);
    name.MaximumLength = BRIDGE_MEM16(name_va + 2);
    name.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(name_va + 4));

    g_eax = (uint32_t)xbox_IoDeleteSymbolicLink(&name);
}

static void bridge_IoInitializeIrp(void)
{
    xbox_IoInitializeIrp(XBOX_TO_NATIVE(STACK_ARG(0)),
        (USHORT)STACK_ARG(1), (CCHAR)STACK_ARG(2));
    g_eax = 0;
}

static void bridge_IoInvalidDeviceRequest(void)
{
    g_eax = (uint32_t)xbox_IoInvalidDeviceRequest(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)));
}

static void bridge_IoMarkIrpMustComplete(void)
{
    xbox_IoMarkIrpMustComplete(XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

static void bridge_IoSetIoCompletion(void)
{
    g_eax = (uint32_t)xbox_IoSetIoCompletion(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), (NTSTATUS)STACK_ARG(3),
        (ULONG_PTR)STACK_ARG(4));
}

static void bridge_IoStartNextPacket(void)
{
    xbox_IoStartNextPacket(XBOX_TO_NATIVE(STACK_ARG(0)),
        (BOOLEAN)STACK_ARG(1));
    g_eax = 0;
}

static void bridge_IoStartNextPacketByKey(void)
{
    xbox_IoStartNextPacketByKey(XBOX_TO_NATIVE(STACK_ARG(0)),
        (BOOLEAN)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

static void bridge_IoStartPacket(void)
{
    xbox_IoStartPacket(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), (PULONG)XBOX_TO_NATIVE(STACK_ARG(2)),
        XBOX_TO_NATIVE(STACK_ARG(3)));
    g_eax = 0;
}

static void bridge_IoSynchronousDeviceIoControlRequest(void)
{
    g_eax = (uint32_t)xbox_IoSynchronousDeviceIoControlRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(6)), (BOOLEAN)STACK_ARG(7));
}

static void bridge_IoSynchronousFsdRequest(void)
{
    g_eax = (uint32_t)xbox_IoSynchronousFsdRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)));
}

static void bridge_IofCallDriver(void)
{
    g_eax = (uint32_t)xbox_IofCallDriver(XBOX_TO_NATIVE(g_ecx),
                                        XBOX_TO_NATIVE(g_edx));
}

static void bridge_IofCompleteRequest(void)
{
    xbox_IofCompleteRequest(XBOX_TO_NATIVE(g_ecx), (CCHAR)g_edx);
    g_eax = 0;
}

/* ── MmLockUnlockPhysicalPage (ordinal 176, 2 args)
 * Page locking is a no-op in user mode; the physical address is a value,
 * never dereferenced. */
static void bridge_MmLockUnlockPhysicalPage(void)
{
    xbox_MmLockUnlockPhysicalPage(STACK_ARG(0), (BOOLEAN)STACK_ARG(1));
    g_eax = 0;
}

/* ── MmFreeSystemMemory (ordinal 172, 2 args)
 * Guest-heap twin of the allocator above; nothing on the host heap has ever
 * seen this address. */
static void bridge_MmFreeSystemMemory(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── MmCreateKernelStack / MmDeleteKernelStack (169 / 170, 2 args)
 *
 * Same memory model as the pair above. The Xbox convention is that
 * MmCreateKernelStack returns the TOP of the stack and the delete call
 * receives (StackBase=top, StackLimit=base). Both halves of that come from the
 * guest heap here: create returns base+size, delete frees the base (arg 1). */
static void bridge_MmCreateKernelStack(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t base_va = xbox_HeapAlloc(size, 16);

    g_eax = base_va ? base_va + size : 0;
}

static void bridge_MmDeleteKernelStack(void)
{
    xbox_HeapFree(STACK_ARG(1));
    g_eax = 0;
}

/* ── Xc* remaining crypto (ordinals 341-345, 347-351)
 *
 * Split into two kinds, both of which clear the memory-model bar:
 *  - the public-key / DES / ModExp entries are documented stubs that ignore
 *    their arguments (no Xbox Live, no on-console key derivation), so the
 *    pointers pass through without being dereferenced;
 *  - XcBlockCrypt/XcKeyTable/XcCryptService/XcUpdateCrypto are the same shape.
 * XcVerifyPKCS1Signature is worth singling out: it returns TRUE so that
 * signature checks succeed instead of rebooting the dashboard. */
static void bridge_XcPKGetKeyLen(void)
{
    g_eax = (uint32_t)xbox_XcPKGetKeyLen(XBOX_TO_NATIVE(STACK_ARG(0)));
}

static void bridge_XcPKDecPrivate(void)
{
    g_eax = (uint32_t)xbox_XcPKDecPrivate(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcPKEncPublic(void)
{
    g_eax = (uint32_t)xbox_XcPKEncPublic(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcVerifyPKCS1Signature(void)
{
    g_eax = (uint32_t)xbox_XcVerifyPKCS1Signature(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcModExp(void)
{
    g_eax = (uint32_t)xbox_XcModExp((PULONG)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(1)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(2)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(3)), STACK_ARG(4));
}

static void bridge_XcKeyTable(void)
{
    xbox_XcKeyTable(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

static void bridge_XcBlockCrypt(void)
{
    xbox_XcBlockCrypt(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), XBOX_TO_NATIVE(STACK_ARG(3)),
        STACK_ARG(4));
    g_eax = 0;
}

static void bridge_XcBlockCryptCBC(void)
{
    xbox_XcBlockCryptCBC(STACK_ARG(0), STACK_ARG(1),
        XBOX_TO_NATIVE(STACK_ARG(2)), XBOX_TO_NATIVE(STACK_ARG(3)),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        XBOX_TO_NATIVE(STACK_ARG(6)));
    g_eax = 0;
}

static void bridge_XcCryptService(void)
{
    xbox_XcCryptService(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

static void bridge_XcUpdateCrypto(void)
{
    xbox_XcUpdateCrypto(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── RtlRip (ordinal 352, 3 args)
 * The CRT rip/assert path. All three pointers are guest C strings, so each is
 * translated; nothing is written. */
static void bridge_RtlRip(void)
{
    xbox_RtlRip((PCHAR)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PCHAR)XBOX_TO_NATIVE(STACK_ARG(1)),
        (PCHAR)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

/* ── RtlAnsiStringToUnicodeString (ordinal 260, 3 args) ──────────────────
 *
 * NOT a call into xbox_RtlAnsiStringToUnicodeString. That one HeapAllocs on
 * the host heap and stores the resulting 64-bit host pointer into the guest
 * string's 4-byte Buffer field -- the memory-model mismatch. This bridge does
 * the whole conversion by hand:
 *
 *  - Source fields are read from the guest struct (Buffer at offset 4);
 *  - the destination stays wherever the title put it (non-allocating), or is
 *    carved from the guest heap (allocating) and its guest VA stored at
 *    offset 4;
 *  - conversion writes only at guest addresses.
 */
static void bridge_RtlAnsiStringToUnicodeString(void)
{
    uint32_t dst_va  = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint32_t s_len, s_buf_va, d_max, d_buf_va = 0;
    uint32_t unicode_bytes;
    int result;

    if (!dst_va || !src_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    s_len   = BRIDGE_MEM16(src_va + 0);
    s_buf_va = BRIDGE_MEM32(src_va + 4);
    /* An empty string may have no buffer (RtlInitAnsiString(NULL)). */
    if (!s_buf_va && s_len) {
        g_eax = 0xC000000Du;
        return;
    }
    unicode_bytes = (uint32_t)(s_len + 1) * sizeof(WCHAR);

    d_max = BRIDGE_MEM16(dst_va + 2);
    if (do_alloc) {
        d_buf_va = xbox_HeapAlloc(unicode_bytes, 16);
        if (!d_buf_va) {
            g_eax = 0xC0000017u;   /* STATUS_NO_MEMORY */
            return;
        }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)unicode_bytes;
        BRIDGE_MEM32(dst_va + 4) = d_buf_va;
    } else {
        if (d_max < unicode_bytes) {
            g_eax = 0x80000005u;   /* STATUS_BUFFER_OVERFLOW (was 0xC0000205) */
            return;
        }
        d_buf_va = BRIDGE_MEM32(dst_va + 4);
        if (!d_buf_va) {
            g_eax = 0xC000000Du;
            return;
        }
    }

    /* An empty source converts to an empty string (MultiByteToWideChar of
     * nothing returns 0, which read as a failure: Length left unset and an
     * allocated block leaked; Xrecomp ae9c7ab3). */
    result = s_len ? MultiByteToWideChar(XBOX_GUEST_CP, 0,
        (const char*)XBOX_TO_NATIVE(s_buf_va), (int)s_len,
        (WCHAR*)XBOX_TO_NATIVE(d_buf_va), (int)(unicode_bytes / sizeof(WCHAR))) : 0;
    if (result > 0 || !s_len) {
        BRIDGE_MEM16(dst_va + 0) = (uint16_t)(result * sizeof(WCHAR));
        ((WCHAR*)XBOX_TO_NATIVE(d_buf_va))[result] = 0;
        g_eax = 0;
    } else {
        if (do_alloc) {                /* nothing of it is the caller's */
            xbox_HeapFree(d_buf_va);
            BRIDGE_MEM16(dst_va + 2) = 0;
            BRIDGE_MEM32(dst_va + 4) = 0;
        }
        g_eax = 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
    }
}

/* ── RtlUnicodeStringToAnsiString (ordinal 308, 3 args)
 * Mirror of the ANSI→Unicode bridge above. */
static void bridge_RtlUnicodeStringToAnsiString(void)
{
    uint32_t dst_va  = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint32_t s_len, s_buf_va, d_max, d_buf_va = 0;
    uint32_t ansi_bytes;
    int result;

    if (!dst_va || !src_va) {
        g_eax = 0xC000000Du;
        return;
    }
    s_len   = BRIDGE_MEM16(src_va + 0);
    s_buf_va = BRIDGE_MEM32(src_va + 4);
    if (!s_buf_va && s_len) {
        g_eax = 0xC000000Du;
        return;
    }
    ansi_bytes = s_len / sizeof(WCHAR) + 1;

    d_max = BRIDGE_MEM16(dst_va + 2);
    if (do_alloc) {
        d_buf_va = xbox_HeapAlloc(ansi_bytes, 16);
        if (!d_buf_va) {
            g_eax = 0xC0000017u;
            return;
        }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)ansi_bytes;
        BRIDGE_MEM32(dst_va + 4) = d_buf_va;
    } else {
        if (d_max < ansi_bytes) {
            g_eax = 0x80000005u;   /* STATUS_BUFFER_OVERFLOW */
            return;
        }
        d_buf_va = BRIDGE_MEM32(dst_va + 4);
        if (!d_buf_va) {
            g_eax = 0xC000000Du;
            return;
        }
    }

    result = s_len >= sizeof(WCHAR) ? WideCharToMultiByte(XBOX_GUEST_CP, 0,
        (const WCHAR*)XBOX_TO_NATIVE(s_buf_va), (int)(s_len / sizeof(WCHAR)),
        (char*)XBOX_TO_NATIVE(d_buf_va), (int)ansi_bytes, NULL, NULL) : 0;
    if (result > 0 || s_len < sizeof(WCHAR)) {
        BRIDGE_MEM16(dst_va + 0) = (uint16_t)result;
        if (do_alloc || (uint32_t)result < d_max)
            ((char*)XBOX_TO_NATIVE(d_buf_va))[result] = 0;
        g_eax = 0;
    } else {
        if (do_alloc) {
            xbox_HeapFree(d_buf_va);
            BRIDGE_MEM16(dst_va + 2) = 0;
            BRIDGE_MEM32(dst_va + 4) = 0;
        }
        g_eax = 0xC0000001u;
    }
}

/* ── NtDuplicateObject (ordinal 197, 3 args)
 *
 * Xbox NtDuplicateObject has one process, and the handle table is ours: a
 * by-value source token in, a 4-byte guest slot for the duplicated target.
 * The source resolves through the table, DuplicateHandle produces a real
 * native handle, and the target lands via bridge_write_handle as a fresh
 * token -- same shape as NtCreateEvent. DUPLICATE_CLOSE_SOURCE also closes
 * the native handle behind the source token, so the source token is taken
 * out of the table too (it was left there, and a later NtClose of it closed
 * that handle a second time: on POSIX, where the duplicate is the same
 * object, that dropped the duplicate's reference). */
static void bridge_NtDuplicateObject(void)
{
    uint32_t target_va = STACK_ARG(1);
    HANDLE src = bridge_resolve_handle(STACK_ARG(0));
    HANDLE dup = NULL;
    DWORD opts = 0;

    if (!target_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    if (STACK_ARG(2) & 0x1) opts |= DUPLICATE_CLOSE_SOURCE;
    if (STACK_ARG(2) & 0x2) opts |= DUPLICATE_SAME_ACCESS;
    /* A file's source is closed below, by the same path as NtClose, so its
     * file object keeps a host handle that is still open. */
    int close_file_source = (opts & DUPLICATE_CLOSE_SOURCE) && fobj_is_file_token(STACK_ARG(0));
    if (close_file_source)
        opts &= ~(DWORD)DUPLICATE_CLOSE_SOURCE;

    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(),
                         &dup, 0, FALSE, opts)) {
        g_eax = 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
        return;
    }
    /* A host may hand back the current-process pseudo-handle itself as the
     * duplicate (the POSIX shim does). It is not a table handle -- the token
     * allocator would read it as INVALID_HANDLE_VALUE -- so give the guest
     * its own NtCurrentProcess() value, which resolves back to it. */
    if (dup == (HANDLE)(intptr_t)-1) {
        BRIDGE_MEM32(target_va) = 0xFFFFFFFFu;
        g_eax = 0;
        return;
    }
    BRIDGE_MEM32(target_va) = bridge_handle_token_ex(dup, 1);
    thobj_attach_token(BRIDGE_MEM32(target_va), thobj_from_token(STACK_ARG(0)));
    fobj_duplicated(STACK_ARG(0), BRIDGE_MEM32(target_va));
    if (close_file_source) {
        bridge_close_token(STACK_ARG(0));
    } else if (opts & DUPLICATE_CLOSE_SOURCE) {
        thobj_detach_token(STACK_ARG(0));
        /* The source handle is closed (NT's DUPLICATE_CLOSE_SOURCE): its
         * token goes too, or a later NtClose of it would close the host
         * handle DuplicateHandle already closed (and, for a file object,
         * count a handle that is gone). */
        (void)bridge_take_handle(STACK_ARG(0));
    }
    g_eax = 0;
}

/* ── Dispatch table: ordinal → bridge function + stack arg bytes ── */

typedef void (*bridge_func_t)(void);

/**
 * stdcall arg byte count for each kernel ordinal.
 * On x86 stdcall, the callee cleans (ret N). Our bridges must do the same
 * via g_esp += N after execution so the simulated stack stays balanced.
 *
 * Special cases:
 *   - KfRaiseIrql/KfLowerIrql: fastcall (arg in ecx), 0 stack bytes
 *   - KeSetTimer: DueTime is LARGE_INTEGER (8 bytes on stack) + Timer + Dpc
 */
/* ---- Section B: Rtl* bridge functions (ordinals 261-321) ----
 * Drawn from bridges_Rtl.c and spliced here at byte level. Macro and status
 * definitions inside remain #ifndef-guarded so the block still compiles
 * standalone. Routing lives in the two dispatch tables below. */
/* NTSTATUS values kernel.h does not define. */
#ifndef STATUS_BUFFER_TOO_SMALL
#define STATUS_BUFFER_TOO_SMALL    ((NTSTATUS)0xC0000023L)
#endif
#ifndef STATUS_INTEGER_OVERFLOW
#define STATUS_INTEGER_OVERFLOW    ((NTSTATUS)0xC0000095L)
#endif

/* ── Guest string helpers ─────────────────────────────────── */

/* Byte length (in UTF-16 bytes) of the guest C string at src_va, capped so the
 * caller can always add a terminator without overflowing USHORT Length. */
static uint32_t bridge_guest_wcslen_bytes(uint32_t src_va)
{
    const uint16_t *wp = (const uint16_t *)XBOX_TO_NATIVE(src_va);
    uint32_t bytes = 0;

    while (wp[bytes / 2]) {
        bytes += sizeof(uint16_t);
        if (bytes > 0xFFFE)
            return 0xFFFE;
    }
    return bytes;
}

/* ── Rtl Append (ordinals 261, 262, 263) ────────────────────
 * Each appends a source to a destination XBOX_*_STRING, honouring the
 * destination MaximumLength; the source bump and the destination length both
 * live in guest memory. Returns STATUS_SUCCESS or STATUS_BUFFER_TOO_SMALL. */

/* 261: NTSTATUS RtlAppendStringToString(PXBOX_ANSI_STRING, PXBOX_ANSI_STRING) */
static void bridge_RtlAppendStringToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (!d_buf || !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if ((uint32_t)d_len + s_len > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(s_buf), s_len);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + s_len);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 262: NTSTATUS RtlAppendUnicodeStringToString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING) */
static void bridge_RtlAppendUnicodeStringToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (!d_buf || !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if ((uint32_t)d_len + s_len > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(s_buf), s_len);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + s_len);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 263: NTSTATUS RtlAppendUnicodeToString(PXBOX_UNICODE_STRING, PCWSTR) */
static void bridge_RtlAppendUnicodeToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0;
    uint32_t d_buf = 0, add_bytes;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    if (!d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    add_bytes = bridge_guest_wcslen_bytes(src_va);
    if ((uint32_t)d_len + add_bytes > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(src_va), add_bytes);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + add_bytes);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Compare (ordinals 270, 271, 280) ───────────────────
 * <0 / 0 / >0 against the string bodies (not just the prefix), matching the
 * NT RtlCompare* contract: compare up to the common length, then lengths. */

/* 270: LONG RtlCompareString(PXBOX_ANSI_STRING, PXBOX_ANSI_STRING, BOOLEAN) */
static void bridge_RtlCompareString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t l1, l2, common, i;
    const uint8_t *p1, *p2;
    int diff;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    l1 = BRIDGE_MEM16(s1_va + 0);
    l2 = BRIDGE_MEM16(s2_va + 0);
    p1 = (const uint8_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint8_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if (!p1 || !p2) { g_eax = 0; return; }

    common = l1 < l2 ? l1 : l2;
    diff = 0;
    for (i = 0; i < common; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) { a = tolower(a); b = tolower(b); }
        if (a != b) { diff = a - b; break; }
    }
    if (!diff)
        diff = (int)l1 - (int)l2;
    g_eax = (uint32_t)(int32_t)diff;
}

/* 271: LONG RtlCompareUnicodeString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING, BOOLEAN) */
static void bridge_RtlCompareUnicodeString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t b1, b2, common, i;
    const uint16_t *p1, *p2;
    int diff;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    b1 = BRIDGE_MEM16(s1_va + 0);
    b2 = BRIDGE_MEM16(s2_va + 0);
    p1 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if (!p1 || !p2) { g_eax = 0; return; }

    common = b1 < b2 ? b1 : b2;
    diff = 0;
    for (i = 0; i < common / 2; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) { a = towlower((wint_t)a); b = towlower((wint_t)b); }
        if (a != b) { diff = a - b; break; }
    }
    if (!diff)
        diff = (int)b1 - (int)b2;
    g_eax = (uint32_t)(int32_t)diff;
}

/* 280: BOOLEAN RtlEqualUnicodeString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING, BOOLEAN) */
static void bridge_RtlEqualUnicodeString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t b1, b2, i;
    const uint16_t *p1, *p2;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    b1 = BRIDGE_MEM16(s1_va + 0);
    b2 = BRIDGE_MEM16(s2_va + 0);
    if (b1 != b2) { g_eax = 0; return; }
    p1 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if ((!p1 || !p2) && b1) { g_eax = 0; return; }

    for (i = 0; i < b1 / 2; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) {
            a = towlower((wint_t)a);
            b = towlower((wint_t)b);
        }
        if (a != b) { g_eax = 0; return; }
    }
    g_eax = 1;
}

/* ── Rtl Copy (ordinals 272, 273, 317) ────────────────────── */

/* 272: VOID RtlCopyString(PXBOX_ANSI_STRING Dest, PXBOX_ANSI_STRING Src) */
static void bridge_RtlCopyString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf)
        memcpy(XBOX_TO_NATIVE(d_buf), XBOX_TO_NATIVE(s_buf), copy);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* 273: VOID RtlCopyUnicodeString(PXBOX_UNICODE_STRING Dest, PXBOX_UNICODE_STRING Src) */
static void bridge_RtlCopyUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf)
        memcpy(XBOX_TO_NATIVE(d_buf), XBOX_TO_NATIVE(s_buf), copy);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* 317: VOID RtlUpperString(PXBOX_ANSI_STRING Dest, PXBOX_ANSI_STRING Src) */
static void bridge_RtlUpperString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy, i;
    const uint8_t *sp;
    uint8_t *dp;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf) {
        sp = (const uint8_t *)XBOX_TO_NATIVE(s_buf);
        dp = (uint8_t *)XBOX_TO_NATIVE(d_buf);
        for (i = 0; i < copy; i++)
            dp[i] = (uint8_t)toupper(sp[i]);
    }
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* ── Rtl Create / Free string (ordinals 274, 287) ─────────── */

/* 274: BOOLEAN RtlCreateUnicodeString(PXBOX_UNICODE_STRING Dest, PCWSTR Src)
 * The buffer is carved from the guest heap so the Buffer field stays a guest
 * VA the title can dereference.  Returns TRUE on success. */
static void bridge_RtlCreateUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t bytes, buf_va;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    bytes = bridge_guest_wcslen_bytes(src_va);
    buf_va = xbox_HeapAlloc(bytes + sizeof(uint16_t), 16);
    if (!buf_va) { g_eax = 0; return; }
    memcpy(XBOX_TO_NATIVE(buf_va), XBOX_TO_NATIVE(src_va), bytes);
    ((uint16_t *)XBOX_TO_NATIVE(buf_va))[bytes / 2] = 0;
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)bytes;
    BRIDGE_MEM16(dst_va + 2) = (uint16_t)(bytes + sizeof(uint16_t));
    BRIDGE_MEM32(dst_va + 4) = buf_va;
    g_eax = 1;
}

/* 287: VOID RtlFreeUnicodeString(PXBOX_UNICODE_STRING Str) */
static void bridge_RtlFreeUnicodeString(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t buf_va;

    if (!str_va) { g_eax = 0; return; }
    buf_va = BRIDGE_MEM32(str_va + 4);
    if (buf_va)
        xbox_HeapFree(buf_va);
    BRIDGE_MEM16(str_va + 0) = 0;
    BRIDGE_MEM16(str_va + 2) = 0;
    BRIDGE_MEM32(str_va + 4) = 0;
    g_eax = 0;
}

/* ── Rtl Control characters (ordinals 275, 296, 313, 316) ── */

/* 275: WCHAR RtlDowncaseUnicodeChar(WCHAR Ch) */
static void bridge_RtlDowncaseUnicodeChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)towlower((wint_t)(uint16_t)ch);
}

/* 296: CHAR RtlLowerChar(CHAR Ch) */
static void bridge_RtlLowerChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint8_t)tolower((int)(uint8_t)ch);
}

/* 313: WCHAR RtlUpcaseUnicodeChar(WCHAR Ch) */
static void bridge_RtlUpcaseUnicodeChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)towupper((wint_t)(uint16_t)ch);
}

/* 316: CHAR RtlUpperChar(CHAR Ch) */
static void bridge_RtlUpperChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint8_t)toupper((int)(uint8_t)ch);
}

/* ── Rtl Upcase/Downcase string (ordinals 276, 314) ─────────
 * NT name suggests (2 args) but the real signature takes a third
 * BOOLEAN AllocateDestString (12 stack bytes).  If AllocateDest is set the
 * destination buffer is carved from the guest heap and its guest VA stored in
 * Dest->Buffer; otherwise the caller's existing buffer must fit. */

/* 276: NTSTATUS RtlDowncaseUnicodeString(Dest, Src, AllocDest) */
static void bridge_RtlDowncaseUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint16_t s_len, d_max = 0;
    uint32_t s_buf, d_buf = 0, i;
    const uint16_t *sp;
    uint16_t *dp;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (s_len && !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (do_alloc) {
        d_buf = xbox_HeapAlloc((uint32_t)s_len + sizeof(uint16_t), 16);
        if (!d_buf) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)(s_len + sizeof(uint16_t));
        BRIDGE_MEM32(dst_va + 4) = d_buf;
    } else {
        d_max = BRIDGE_MEM16(dst_va + 2);
        d_buf = BRIDGE_MEM32(dst_va + 4);
        if (d_max < s_len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
        if (s_len && !d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    }

    sp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    dp = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    for (i = 0; i < (uint32_t)(s_len / 2); i++)
        dp[i] = (uint16_t)towlower((wint_t)sp[i]);
    /* A NUL only where the buffer has room for one: NT's version writes
     * none, and an in-place call (Dest == Source, MaximumLength == Length)
     * had the word after the string overwritten (Xrecomp 47ceca36). */
    if (d_buf && (do_alloc || (uint32_t)d_max >= (uint32_t)s_len + 2u))
        dp[(uint32_t)(s_len / 2)] = 0;
    BRIDGE_MEM16(dst_va + 0) = s_len;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 314: NTSTATUS RtlUpcaseUnicodeString(Dest, Src, AllocDest) */
static void bridge_RtlUpcaseUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint16_t s_len, d_max = 0;
    uint32_t s_buf, d_buf = 0, i;
    const uint16_t *sp;
    uint16_t *dp;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (s_len && !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (do_alloc) {
        d_buf = xbox_HeapAlloc((uint32_t)s_len + sizeof(uint16_t), 16);
        if (!d_buf) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)(s_len + sizeof(uint16_t));
        BRIDGE_MEM32(dst_va + 4) = d_buf;
    } else {
        d_max = BRIDGE_MEM16(dst_va + 2);
        d_buf = BRIDGE_MEM32(dst_va + 4);
        if (d_max < s_len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
        if (s_len && !d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    }

    sp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    dp = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    for (i = 0; i < (uint32_t)(s_len / 2); i++)
        dp[i] = (uint16_t)towupper((wint_t)sp[i]);
    /* A NUL only where the buffer has room for one: NT's version writes
     * none, and an in-place call (Dest == Source, MaximumLength == Length)
     * had the word after the string overwritten (Xrecomp 47ceca36). */
    if (d_buf && (do_alloc || (uint32_t)d_max >= (uint32_t)s_len + 2u))
        dp[(uint32_t)(s_len / 2)] = 0;
    BRIDGE_MEM16(dst_va + 0) = s_len;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Integer conversion (ordinals 292, 293) ─────────────
 * NT pads RtlIntegerToChar's output to Length with leading zeros and expects
 * Length+1 bytes of buffer (the NUL goes at [Length]). */

/* 292: NTSTATUS RtlIntegerToChar(ULONG Value, ULONG Base, ULONG Length, PCHAR String) */
static void bridge_RtlIntegerToChar(void)
{
    static const char digs[] = "0123456789ABCDEF";
    uint32_t value = STACK_ARG(0);
    uint32_t base  = STACK_ARG(1);
    uint32_t len   = STACK_ARG(2);
    uint32_t str_va = STACK_ARG(3);
    char tmp[40];
    uint32_t i, n;

    if (!str_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base < 2 || base > 16) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    n = 0;
    {
        uint32_t v = value;
        if (v == 0)
            tmp[n++] = '0';
        while (v) {
            tmp[n++] = digs[v % base];
            v /= base;
        }
        for (i = 0; i < n / 2; i++) {
            char t = tmp[i];
            tmp[i] = tmp[n - 1 - i];
            tmp[n - 1 - i] = t;
        }
    }
    if (n > len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }

    for (i = 0; i < len - n; i++)
        BRIDGE_MEM8(str_va + i) = (uint8_t)'0';
    for (i = 0; i < n; i++)
        BRIDGE_MEM8(str_va + (len - n + i)) = (uint8_t)tmp[i];
    BRIDGE_MEM8(str_va + len) = 0;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 293: NTSTATUS RtlIntegerToUnicodeString(ULONG Value, ULONG Base, PXBOX_UNICODE_STRING String) */
static void bridge_RtlIntegerToUnicodeString(void)
{
    static const uint16_t digs[] = { '0','1','2','3','4','5','6','7','8','9',
                                     'A','B','C','D','E','F' };
    uint32_t value = STACK_ARG(0);
    uint32_t base  = STACK_ARG(1);
    uint32_t str_va = STACK_ARG(2);
    uint16_t body[32], d_max;
    uint32_t d_buf, i, n_body = 0, total;
    uint32_t v;
    int neg = 0;
    uint16_t *dst;

    if (!str_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base < 2 || base > 16) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_max = BRIDGE_MEM16(str_va + 2);
    d_buf = BRIDGE_MEM32(str_va + 4);
    if (!d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (base == 10 && (LONG)value < 0) {
        neg = 1;
        v = (uint32_t)(0u - value);
    } else {
        v = value;
    }
    if (v == 0)
        body[n_body++] = digs[0];
    while (v) {
        body[n_body++] = digs[v % base];
        v /= base;
    }
    for (i = 0; i < n_body / 2; i++) {
        uint16_t t = body[i];
        body[i] = body[n_body - 1 - i];
        body[n_body - 1 - i] = t;
    }

    total = n_body + (uint32_t)neg;
    if (total * 2 > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }

    dst = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    {
        uint32_t k = 0;
        if (neg)
            dst[k++] = (uint16_t)L'-';
        for (i = 0; i < n_body; i++)
            dst[k++] = body[i];
        dst[k] = 0;
    }
    BRIDGE_MEM16(str_va + 0) = (uint16_t)(total * 2);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Memory (ordinals 284, 298, 320) ──────────────────── */

/* 284: VOID RtlFillMemory(PVOID Dest, SIZE_T Len, UCHAR Fill) */
static void bridge_RtlFillMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t len     = STACK_ARG(1);
    uint32_t fill    = STACK_ARG(2);

    if (dest_va && len)
        memset(XBOX_TO_NATIVE(dest_va), (int)(UCHAR)fill, (size_t)len);
    g_eax = 0;
}

/* 298: VOID RtlMoveMemory(PVOID Dest, PVOID Src, SIZE_T Len) */
static void bridge_RtlMoveMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t len     = STACK_ARG(2);

    if (dest_va && src_va && len)
        memmove(XBOX_TO_NATIVE(dest_va), XBOX_TO_NATIVE(src_va), (size_t)len);
    g_eax = 0;
}

/* 320: VOID RtlZeroMemory(PVOID Dest, SIZE_T Len) */
static void bridge_RtlZeroMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t len     = STACK_ARG(1);

    if (dest_va && len)
        memset(XBOX_TO_NATIVE(dest_va), 0, (size_t)len);
    g_eax = 0;
}

/* ── Rtl MultiByte <-> Unicode (ordinals 299, 300, 310, 311, 315) ──
 * All buffers are guest VAs.  MultiByteToWideChar / WideCharToMultiByte are
 * available on both host platforms.  UNICODE_STRING lengths are byte counts. */

/* 299: NTSTATUS RtlMultiByteToUnicodeN(PWCH UnicodeString, ULONG MaxBytesInUnicodeString,
 *       PULONG BytesInUnicodeString, PCCH MultiByteString, ULONG BytesInMultiByteString) */
static void bridge_RtlMultiByteToUnicodeN(void)
{
    uint32_t uni_va    = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va  = STACK_ARG(2);
    uint32_t mb_va     = STACK_ARG(3);
    uint32_t mb_bytes  = STACK_ARG(4);
    int chars, result;

    if (!uni_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    chars = (int)(max_bytes / sizeof(WCHAR));
    result = MultiByteToWideChar(XBOX_GUEST_CP, 0,
        (const char *)XBOX_TO_NATIVE(mb_va), (int)mb_bytes,
        uni_va ? (WCHAR *)XBOX_TO_NATIVE(uni_va) : NULL, chars);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)(result * sizeof(WCHAR)) : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 300: NTSTATUS RtlMultiByteToUnicodeSize(PULONG BytesInUnicodeString,
 *       PCCH MultiByteString, ULONG BytesInMultiByteString) */
static void bridge_RtlMultiByteToUnicodeSize(void)
{
    uint32_t bytes_va = STACK_ARG(0);
    uint32_t mb_va    = STACK_ARG(1);
    uint32_t mb_bytes = STACK_ARG(2);
    int result;

    result = MultiByteToWideChar(XBOX_GUEST_CP, 0,
        (const char *)XBOX_TO_NATIVE(mb_va), (int)mb_bytes, NULL, 0);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)(result * sizeof(WCHAR)) : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 310: NTSTATUS RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
 *       PULONG BytesInMultiByteString, PCWCH UnicodeString, ULONG BytesInUnicodeString) */
static void bridge_RtlUnicodeToMultiByteN(void)
{
    uint32_t mb_va    = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va = STACK_ARG(2);
    uint32_t uni_va   = STACK_ARG(3);
    uint32_t uni_bytes = STACK_ARG(4);
    int result;

    if (!mb_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    result = WideCharToMultiByte(XBOX_GUEST_CP, 0,
        (const WCHAR *)XBOX_TO_NATIVE(uni_va), (int)(uni_bytes / sizeof(WCHAR)),
        mb_va ? (char *)XBOX_TO_NATIVE(mb_va) : NULL, (int)max_bytes,
        NULL, NULL);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 311: NTSTATUS RtlUnicodeToMultiByteSize(PULONG BytesInMultiByteString,
 *       PCWCH UnicodeString, ULONG BytesInUnicodeString) */
static void bridge_RtlUnicodeToMultiByteSize(void)
{
    uint32_t bytes_va = STACK_ARG(0);
    uint32_t uni_va   = STACK_ARG(1);
    uint32_t uni_bytes = STACK_ARG(2);
    int result;

    result = WideCharToMultiByte(XBOX_GUEST_CP, 0,
        (const WCHAR *)XBOX_TO_NATIVE(uni_va), (int)(uni_bytes / sizeof(WCHAR)),
        NULL, 0, NULL, NULL);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 315: NTSTATUS RtlUpcaseUnicodeToMultiByteN(PCHAR MultiByteString,
 *       ULONG MaxBytesInUnicodeString, PULONG BytesInMultiByteString,
 *       PCWCH UnicodeString, ULONG BytesInUnicodeString)
 * WideCharToMultiByte has no case flag, so the source is upcased into a
 * temporary host buffer first. */
static void bridge_RtlUpcaseUnicodeToMultiByteN(void)
{
    uint32_t mb_va     = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va  = STACK_ARG(2);
    uint32_t uni_va    = STACK_ARG(3);
    uint32_t uni_bytes = STACK_ARG(4);
    uint32_t wc = uni_bytes / sizeof(WCHAR);
    uint16_t *tmp = NULL;
    int result;
    uint32_t i;

    if (!mb_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (wc) {
        tmp = (uint16_t *)malloc(((size_t)wc + 1) * sizeof(uint16_t));
        if (!tmp) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        {
            const uint16_t *sp = (const uint16_t *)XBOX_TO_NATIVE(uni_va);
            for (i = 0; i < wc; i++)
                tmp[i] = (uint16_t)towupper((wint_t)sp[i]);
            tmp[wc] = 0;
        }
    }
    result = WideCharToMultiByte(XBOX_GUEST_CP, 0,
        tmp, (int)wc,
        mb_va ? (char *)XBOX_TO_NATIVE(mb_va) : NULL, (int)max_bytes,
        NULL, NULL);
    free(tmp);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* ── Rtl String -> Integer (ordinals 267, 309) ────────────── */

/* 267: NTSTATUS RtlCharToInteger(PCSTR Str, ULONG Base, PULONG Value)
 * Base 0 autodetects (0x -> 16, 0 -> 8, else 10), mirroring strtoul. */
static void bridge_RtlCharToInteger(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t base   = STACK_ARG(1);
    uint32_t val_va = STACK_ARG(2);
    const char *p;
    unsigned long long acc = 0;
    uint32_t base_ = base;
    int neg = 0;
    uint32_t st = 0;   /* STATUS_SUCCESS */

    if (!val_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base_ != 0 && (base_ < 2 || base_ > 16)) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (!str_va) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    p = (const char *)XBOX_TO_NATIVE(str_va);

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
           *p == '\f' || *p == '\v')
        p++;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') p++;

    if (base_ == 0) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base_ = 16; p += 2; }
        else if (p[0] == '0') { base_ = 8; }
        else base_ = 10;
    }

    for (; *p; p++) {
        int d, c = (unsigned char)*p;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (d >= (int)base_) break;
        if (acc > (0xFFFFFFFFULL - (unsigned)d) / base_) {
            st = (uint32_t)STATUS_INTEGER_OVERFLOW;
            acc = 0xFFFFFFFFULL;
            break;
        }
        acc = acc * base_ + (unsigned)d;
    }
    if (neg)
        acc = (unsigned long long)(uint32_t)(0u - (uint32_t)acc);
    BRIDGE_MEM32(val_va) = (uint32_t)acc;
    g_eax = st;
}

/* 309: NTSTATUS RtlUnicodeStringToInteger(PXBOX_UNICODE_STRING Str, ULONG Base, PULONG Value) */
static void bridge_RtlUnicodeStringToInteger(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t base   = STACK_ARG(1);
    uint32_t val_va = STACK_ARG(2);
    uint16_t s_len;
    uint32_t s_buf;
    const uint16_t *wp;
    unsigned long long acc = 0;
    uint32_t base_ = base;
    int neg = 0, i, nch;
    uint32_t st = 0;   /* STATUS_SUCCESS */

    if (!val_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base_ != 0 && (base_ < 2 || base_ > 16)) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (!str_va) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    s_len = BRIDGE_MEM16(str_va + 0);
    s_buf = BRIDGE_MEM32(str_va + 4);
    if (!s_buf) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    wp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    nch = s_len / 2;

    i = 0;
    while (i < nch && (wp[i] == (uint16_t)' ' || wp[i] == (uint16_t)'\t' ||
                       wp[i] == (uint16_t)'\n' || wp[i] == (uint16_t)'\r'))
        i++;
    if (i < nch && wp[i] == (uint16_t)'-') { neg = 1; i++; }
    else if (i < nch && wp[i] == (uint16_t)'+') i++;

    if (base_ == 0) {
        if (i + 1 < nch && wp[i] == (uint16_t)'0' &&
            (wp[i + 1] == (uint16_t)'x' || wp[i + 1] == (uint16_t)'X')) {
            base_ = 16;
            i += 2;
        } else if (i < nch && wp[i] == (uint16_t)'0') {
            base_ = 8;
        } else {
            base_ = 10;
        }
    }

    for (; i < nch; i++) {
        uint16_t c = wp[i];
        int d;
        if (c >= (uint16_t)'0' && c <= (uint16_t)'9') d = c - (uint16_t)'0';
        else if (c >= (uint16_t)'a' && c <= (uint16_t)'f') d = c - (uint16_t)'a' + 10;
        else if (c >= (uint16_t)'A' && c <= (uint16_t)'F') d = c - (uint16_t)'A' + 10;
        else break;
        if (d >= (int)base_) break;
        if (acc > (0xFFFFFFFFULL - (unsigned)d) / base_) {
            st = (uint32_t)STATUS_INTEGER_OVERFLOW;
            acc = 0xFFFFFFFFULL;
            break;
        }
        acc = acc * base_ + (unsigned)d;
    }
    if (neg)
        acc = (unsigned long long)(uint32_t)(0u - (uint32_t)acc);
    BRIDGE_MEM32(val_va) = (uint32_t)acc;
    g_eax = st;
}

/* ── Rtl Byte swaps (ordinals 307, 318) ─────────────────────
 * Hand-rolled rather than MSVC _byteswap_* so the file stays portable. */

/* 307: ULONG RtlUlongByteSwap(ULONG Value) */
static void bridge_RtlUlongByteSwap(void)
{
    uint32_t v = STACK_ARG(0);
    g_eax = ((v & 0x000000FFu) << 24) |
            ((v & 0x0000FF00u) << 8)  |
            ((v & 0x00FF0000u) >> 8)  |
            ((v & 0xFF000000u) >> 24);
}

/* 318: USHORT RtlUshortByteSwap(USHORT Value) */
static void bridge_RtlUshortByteSwap(void)
{
    uint32_t v = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)(((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu));
}

/* ── Rtl Critical sections (ordinals 278, 295, 306) ─────────
 * 277/294 (plain Enter/Leave) are routed via the xbox_Rtl* wrappers already;
 * these share their shadow locks, so any mix of the forms pairs up. */

/* 278: VOID RtlEnterCriticalSectionAndRegion(PRTL_CRITICAL_SECTION) */
static void bridge_RtlEnterCriticalSectionAndRegion(void)
{
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

/* 295: VOID RtlLeaveCriticalSectionAndRegion(PRTL_CRITICAL_SECTION) */
static void bridge_RtlLeaveCriticalSectionAndRegion(void)
{
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

/* 306: BOOLEAN RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION) */
static void bridge_RtlTryEnterCriticalSection(void)
{
    g_eax = xbox_RtlTryEnterCriticalSection(
        (PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0))) ? 1 : 0;
}

/* ── Rtl Misc stubs (ordinals 288, 297, 319, 321) ─────────── */

/* 288: VOID RtlGetCallersAddress(PVOID *CallersAddress, PVOID *CallersCaller) */
static void bridge_RtlGetCallersAddress(void)
{
    uint32_t a_va = STACK_ARG(0);
    uint32_t c_va = STACK_ARG(1);

    if (a_va) BRIDGE_MEM32(a_va) = 0;
    if (c_va) BRIDGE_MEM32(c_va) = 0;
    g_eax = 0;
}

/* 297: VOID RtlMapGenericMask(PACCESS_MASK AccessMask, PRTL_GENERIC_MAPPING) */
static void bridge_RtlMapGenericMask(void)
{
    g_eax = 0;
}

/* 319: ULONG RtlWalkFrameChain(PVOID *Callers, ULONG Count, ULONG Flags) */
static void bridge_RtlWalkFrameChain(void)
{
    g_eax = 0;
}

/* 321: XboxEEPROMKey (data export, 0 args)
 * Not in the kernel_data_va_for_ordinal table, so it needs a bridge that hands
 * the caller a guest-addressable 16-byte key.  Carved from the guest heap once. */
static void bridge_XboxEEPROMKey(void)
{
    static uint32_t eeprom_va = 0;

    if (!eeprom_va) {
        eeprom_va = xbox_HeapAlloc(16, 16);
        if (eeprom_va)
            memset(XBOX_TO_NATIVE(eeprom_va), 0, 16);
    }
    g_eax = eeprom_va;
}

/* ── Rtl Exception (ordinals 264, 265, 266, 303) ──────────── */

/* 264: VOID RtlAssert(PVOID FailedAssertion, PVOID FileName, ULONG LineNumber) */
static void bridge_RtlAssert(void)
{
    uint32_t assert_va = STACK_ARG(0);
    uint32_t file_va   = STACK_ARG(1);
    uint32_t line      = STACK_ARG(2);
    const char *a = assert_va ? (const char *)XBOX_TO_NATIVE(assert_va) : NULL;
    const char *f = file_va   ? (const char *)XBOX_TO_NATIVE(file_va) : NULL;

    xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL, "RtlAssert: %s:%u %s",
             f ? f : "?", line, a ? a : "?");
#ifdef _DEBUG
    DebugBreak();
#endif
    g_eax = 0;
}

/* 265: VOID RtlCaptureContext(PCONTEXT Context) - stub: zero the x86 CONTEXT. */
static void bridge_RtlCaptureContext(void)
{
    uint32_t ctx_va = STACK_ARG(0);

    if (ctx_va)
        memset(XBOX_TO_NATIVE(ctx_va), 0, 0x2CC);
    g_eax = 0;
}

/* 266: ULONG RtlCaptureStackBackTrace(FramesToSkip, FramesToCapture,
 *       BackTrace, BackTraceHash) - stub, returns 0 frames. Stack is cleaned
 *       up per stdcall_args_for_ordinal (20 bytes in kernel_bridge.c). */
static void bridge_RtlCaptureStackBackTrace(void)
{
    g_eax = 0;
}


/* --- Ke Object Shadow Table --- */
#define KE_SHADOW_SIZE 4096
typedef struct { uint32_t guest_va; HANDLE host_handle; uint32_t in_use; } KE_SHADOW_SLOT;
static KE_SHADOW_SLOT g_ke_shadow[KE_SHADOW_SIZE];
static CRITICAL_SECTION g_ke_shadow_cs;
static CRITICAL_SECTION g_ke_ev_cs;     /* an event's twin and header together (ke_event_store) */
static int g_ke_shadow_init;

static void ke_shadow_init(void)
{
    if (g_ke_shadow_init)
        return;
    InitializeCriticalSection(&g_ke_shadow_cs);
    InitializeCriticalSection(&g_ke_ev_cs);
    /* Wipe any stale pointers from a prior lifecycle (defensive). */
    memset(g_ke_shadow, 0, sizeof(g_ke_shadow));
    g_ke_shadow_init = 1;
}

/* Insert a mapping guest_va -> host HANDLE. Replaces any prior mapping for
 * the same guest_va (closing the old handle and inserting the new one). */
/* A host handle replaced by a re-initialisation of its guest object
 * (KeInitializeEvent or KeInitializeTimerEx again on the same address).
 *
 * It used to be closed there and then. A thread still waiting on it was
 * then waiting on a closed handle: undefined on Windows, and on POSIX the
 * compat layer frees the object's mutex and condition variable under the
 * waiter (waits hold no reference). The console's re-init orphans such a
 * waiter -- it waits on, unsignalled -- so the handle is kept open, and
 * closed only once KE_RETIRED_MAX later ones have been retired after it. */
#define KE_RETIRED_MAX 256
static HANDLE s_ke_retired[KE_RETIRED_MAX];
static uint32_t s_ke_retired_next, s_ke_retired_total;

static void ke_shadow_retire(HANDLE old)    /* g_ke_shadow_cs held */
{
    HANDLE oldest = s_ke_retired[s_ke_retired_next];

    s_ke_retired[s_ke_retired_next] = old;
    s_ke_retired_next = (s_ke_retired_next + 1) % KE_RETIRED_MAX;
    if (oldest)
        CloseHandle(oldest);
    if (++s_ke_retired_total == 1) {
        fprintf(stderr, "  [KERNEL] a kernel object was initialised again while it"
                        " had a host object; the old one stays open for its waiters\n");
        fflush(stderr);
    }
}

static void ke_shadow_insert(uint32_t guest_va, HANDLE host)
{
    uint32_t i;

    if (!guest_va || !host)
        return;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);

    /* Reuse an existing slot for this VA, if present. */
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            if (g_ke_shadow[i].host_handle && g_ke_shadow[i].host_handle != host)
                ke_shadow_retire(g_ke_shadow[i].host_handle);
            g_ke_shadow[i].host_handle = host;
            LeaveCriticalSection(&g_ke_shadow_cs);
            return;
        }
    }

    /* Otherwise find a free slot. */
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (!g_ke_shadow[i].in_use) {
            g_ke_shadow[i].in_use      = 1;
            g_ke_shadow[i].guest_va    = guest_va;
            g_ke_shadow[i].host_handle = host;
            LeaveCriticalSection(&g_ke_shadow_cs);
            return;
        }
    }

    /* Table full -- log and drop the new object. The caller's subsequent
     * waits will fall back to XBOX_TO_NATIVE and fail gracefully. */
    fprintf(stderr, "  [KERNEL] Ke shadow table full; dropping VA 0x%08X\n",
            guest_va);
    LeaveCriticalSection(&g_ke_shadow_cs);
    CloseHandle(host);
}

/* Look up the host HANDLE for a guest object VA. Returns NULL if not found. */
static HANDLE ke_shadow_lookup(uint32_t guest_va)
{
    uint32_t i;
    HANDLE h = NULL;

    if (!guest_va)
        return NULL;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            h = g_ke_shadow[i].host_handle;
            break;
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
    return h;
}

/* Remove (and close) the mapping for a guest object VA. */
static void ke_shadow_remove(uint32_t guest_va)
{
    uint32_t i;

    if (!guest_va)
        return;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            if (g_ke_shadow[i].host_handle)
                CloseHandle(g_ke_shadow[i].host_handle);
            g_ke_shadow[i].in_use      = 0;
            g_ke_shadow[i].guest_va    = 0;
            g_ke_shadow[i].host_handle = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
}

/* The host event for a guest KEVENT, shadowing it on first use.
 *
 * KeInitializeEvent is where a shadow is normally made, but nothing obliges
 * a title to call it: a KEVENT is a 16-byte DISPATCHER_HEADER, and the XDK D3D8
 * library builds the one its vblank DPC signals (in .bss) inline. Every Ke* event export then missed the table and fell
 * back to XBOX_TO_NATIVE, handing the host a guest pointer as an event handle:
 * on POSIX SetEvent dereferences it and the DPC faults.
 *
 * The header says everything a shadow needs -- Type 0 is a notification
 * (manual-reset) event, Type 1 a synchronization (auto-reset) one, and
 * SignalState at +4 is the current state -- so the shadow is created from it.
 * Anything else (a mutant, semaphore, timer, thread, or unmapped memory) is
 * not an event and gets NULL, leaving the caller's existing fallback alone.
 * Lookup and insert happen under one lock so two threads meeting the same
 * event at once share one host object. */
static HANDLE ke_event_shadow(uint32_t guest_va)
{
    HANDLE h = ke_shadow_lookup(guest_va);
    uint8_t type;
    uint32_t i, free_slot = KE_SHADOW_SIZE;

    if (h || !bridge_va_mapped(guest_va, 16))
        return h;
    type = BRIDGE_MEM8(guest_va);
    if (type > 1)
        return NULL;

    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            h = g_ke_shadow[i].host_handle;
            break;
        }
        if (!g_ke_shadow[i].in_use && free_slot == KE_SHADOW_SIZE)
            free_slot = i;
    }
    if (!h && free_slot < KE_SHADOW_SIZE) {
        h = CreateEventW(NULL, type == 0, BRIDGE_MEM32(guest_va + 4) != 0,
                         NULL);
        if (h) {
            g_ke_shadow[free_slot].in_use      = 1;
            g_ke_shadow[free_slot].guest_va    = guest_va;
            g_ke_shadow[free_slot].host_handle = h;
            fprintf(stderr, "  [KERNEL] KEVENT 0x%08X shadowed on first use "
                    "(%s, %s)\n", guest_va,
                    type ? "synchronization" : "notification",
                    BRIDGE_MEM32(guest_va + 4) ? "signalled" : "clear");
            fflush(stderr);
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
    return h;
}

/* A shadowed event's SignalState, kept in its header as the console keeps it.
 *
 * On the console the header is the event: KeSetEvent and KeResetEvent write
 * SignalState, and a title may read it or rebuild the header in place
 * without calling the kernel. XAPI's synchronous USB requests do the
 * latter: each request initialises a notification KEVENT in its stack frame
 * inline (SignalState 0) and waits on it, so the same address is a fresh
 * event for every request. The host twin outlived the frame still signalled
 * from the previous request, the next wait returned at once, and the request
 * completed later into a frame that was gone: Double-S.T.E.A.L 2's
 * XInputGetCapabilities pair left its URB's completion routine pointing at
 * stack garbage, called from the USB interrupt.
 *
 * So every set and reset here writes the header as well, the set before the
 * host twin so a waiter never reads a clear header over a signalled twin it
 * signalled, and a wait first lets a header that reads clear clear its twin.
 * Types 0 and 1 only: the table also shadows threads, timers, mutants and
 * semaphores, whose headers mean other things. */
static int ke_event_header(uint32_t va)
{
    return va && bridge_va_mapped(va, 16) && BRIDGE_MEM8(va) <= 1;
}

static void ke_ev_lock(void)
{
    ke_shadow_init();
    EnterCriticalSection(&g_ke_ev_cs);
}

/* SetEvent or ResetEvent on the twin with the header to match; SetEvent's
 * result. */
static BOOL ke_event_store(uint32_t va, HANDLE h, int set)
{
    int ev = ke_event_header(va);
    BOOL r;
    ke_ev_lock();
    if (set) {
        if (ev)
            BRIDGE_MEM32(va + 4) = 1;
        r = SetEvent(h);
    } else {
        r = ResetEvent(h);
        if (ev)
            BRIDGE_MEM32(va + 4) = 0;
    }
    LeaveCriticalSection(&g_ke_ev_cs);
    return r;
}

/* Before a wait on a shadowed event: a header that reads clear over a
 * signalled twin was rebuilt in place, and the twin follows it. */
static void ke_event_sync_for_wait(uint32_t va, HANDLE h)
{
    static int said;
    if (!h || !ke_event_header(va) || BRIDGE_MEM32(va + 4) != 0)
        return;
    ke_ev_lock();
    if (BRIDGE_MEM32(va + 4) == 0 && WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
        ResetEvent(h);              /* (a synchronization twin: the probe took it) */
        if (said++ < 8) {
            fprintf(stderr, "  [KERNEL] KEVENT 0x%08X rebuilt clear in guest memory"
                    " over a signalled twin: cleared before the wait\n", va);
            fflush(stderr);
        }
    }
    LeaveCriticalSection(&g_ke_ev_cs);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Data Exports (102, 240, 245, 249; 120 and 154 are real data now)
 *
 * These ordinals are DATA exports, not functions. The bridge returns a guest
 * VA inside the kernel data page (its KDATA_ slots: xbox_memory_layout.h) so
 * the title can dereference it.
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- MmGlobalData (ordinal 102, 0 args) --- */
static void bridge_MmGlobalData(void)
{
    /* Titles rarely dereference this; give it a stable, mapped address that
     * reads back the address itself (self-referential placeholder). */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL) =
        XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL;
}

/* KeInterruptTime (120) and KeSystemTime (154): data exports now
 * (kernel_data_va_for_ordinal). */

/* --- ObDirectoryObjectType (ordinal 240, 0 args) --- */
static void bridge_ObDirectoryObjectType(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE;
}

/* --- ObpObjectHandleTable (ordinal 245, 0 args) --- */
static void bridge_ObpObjectHandleTable(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE;
}

/* --- ObSymbolicLinkObjectType (ordinal 249, 0 args) --- */
static void bridge_ObSymbolicLinkObjectType(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Dbg (6, 7, 8, 10, 11)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- DbgBreakPointWithStatus (ordinal 6, 1 arg = 4 bytes) --- */
static void bridge_DbgBreakPointWithStatus(void)
{
    (void)STACK_ARG(0);
    DebugBreak();
    g_eax = 0;
}

/* --- DbgLoadImageSymbols (ordinal 7, 3 args = 12 bytes) --- */
static void bridge_DbgLoadImageSymbols(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- DbgPrint (ordinal 8, __cdecl varargs, 0 fixed args) --- */
static void bridge_DbgPrint(void)
{
    /* First vararg is a guest format string. Log it verbatim (never treat it
     * as a format, it is guest-owned); caller cleans the stack (__cdecl). */
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(0));
    if (fmt && KERNEL_LOG_ON()) {
        size_t i, n = 0;
        for (i = 0; i < 512 && fmt[i]; i++)
            n++;
        fwrite(fmt, 1, n, stderr);
        fputc('\n', stderr);
        fflush(stderr);
    }
    g_eax = 0;
}

/* --- DbgPrompt (ordinal 10, 2 args = 8 bytes) --- */
static void bridge_DbgPrompt(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- DbgUnLoadImageSymbols (ordinal 11, 3 args = 12 bytes) --- */
static void bridge_DbgUnLoadImageSymbols(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ex (12, 13, 18, 19, 20, 21, 25, 26, 27, 28)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ExAcquireReadWriteLockExclusive (ordinal 12, 1 arg = 4 bytes) --- */
static void bridge_ExAcquireReadWriteLockExclusive(void)
{
    xbox_RwLockAcquireExclusive(STACK_ARG(0));   /* kernel_ksync.c */
    g_eax = 0;
}

/* --- ExAcquireReadWriteLockShared (ordinal 13, 1 arg = 4 bytes) --- */
static void bridge_ExAcquireReadWriteLockShared(void)
{
    xbox_RwLockAcquireShared(STACK_ARG(0));
    g_eax = 0;
}

/* --- ExInitializeReadWriteLock (ordinal 18, 1 arg = 4 bytes) --- */
static void bridge_ExInitializeReadWriteLock(void)
{
    /* The 0x34-byte ERWLOCK, LockCount -1 (it zeroed 24 bytes, which
     * reads as held once). */
    xbox_RwLockInit(STACK_ARG(0));
    g_eax = 0;
}

/* --- ExInterlockedAddLargeInteger (ordinal 19, 4 args = 16 bytes)
 * LARGE_INTEGER ExInterlockedAddLargeInteger(PLARGE_INTEGER Addend,
 *                                            LARGE_INTEGER Increment,
 *                                            PKSPIN_LOCK Lock);
 * Addend (4) + Increment.Low (4) + Increment.High (4) + Lock (4): the
 * kernel's return pops 16 bytes [verified: nxdk lib/xboxkrnl/xboxkrnl.h, and
 * nxdk PR #782, whose author checked the pop on hardware]. It popped 12 here
 * and left 4 bytes on the caller's stack at every call. The lock is not
 * taken: the add is one interlocked operation. Returns the PREVIOUS value of
 * Addend in edx:eax. */
static void bridge_ExInterlockedAddLargeInteger(void)
{
    uint32_t addend_va = STACK_ARG(0);
    LONGLONG increment = ((LONGLONG)(uint32_t)STACK_ARG(2) << 32)
                       | (LONGLONG)(uint32_t)STACK_ARG(1);
    volatile LONG *p = (volatile LONG *)XBOX_TO_NATIVE(addend_va);
    LONGLONG old = 0;

    if (p) {
        if (((uintptr_t)p & 7) == 0) {
            volatile LONGLONG *qp = (volatile LONGLONG *)p;
            LONGLONG cmp = *qp;
            for (;;) {
                LONGLONG desired = cmp + increment;
                LONGLONG actual = InterlockedCompareExchange64(qp, desired, cmp);
                if (actual == cmp)
                    break;
                cmp = actual;
            }
            old = cmp;
        } else {
            /* Unaligned: single-threaded guest, plain RMW is good enough. */
            old = ((LONGLONG)(uint32_t)p[1] << 32) | (uint32_t)p[0];
            {
                LONGLONG newv = old + increment;
                p[0] = (LONG)(uint32_t)newv;
                p[1] = (LONG)(uint32_t)((uint64_t)newv >> 32);
            }
        }
    }

    g_eax = (uint32_t)old;
    g_edx = (uint32_t)((uint64_t)old >> 32);
}

/* --- ExInterlockedAddLargeStatistic (ordinal 20, 2 args = 8 bytes)
 * LARGE_INTEGER ExInterlockedAddLargeStatistic(PLARGE_INTEGER Addend,
 *                                              ULONG Increment);
 * Addend (4) + Increment (4). Atomic add; per task spec, returns 0. */
static void bridge_ExInterlockedAddLargeStatistic(void)
{
    uint32_t addend_va = STACK_ARG(0);
    LONG increment = (LONG)STACK_ARG(1);
    volatile LONG *p = (volatile LONG *)XBOX_TO_NATIVE(addend_va);

    if (p) {
        if (((uintptr_t)p & 7) == 0) {
            volatile LONGLONG *qp = (volatile LONGLONG *)p;
            LONGLONG cmp = *qp;
            for (;;) {
                LONGLONG desired = cmp + (LONGLONG)increment;
                LONGLONG actual = InterlockedCompareExchange64(qp, desired, cmp);
                if (actual == cmp)
                    break;
                cmp = actual;
            }
        } else {
            LONGLONG val = ((LONGLONG)(uint32_t)p[1] << 32) | (uint32_t)p[0];
            LONGLONG newv = val + (LONGLONG)increment;
            p[0] = (LONG)(uint32_t)newv;
            p[1] = (LONG)(uint32_t)((uint64_t)newv >> 32);
        }
    }
    g_eax = 0;
}

/* --- ExInterlockedCompareExchange64 (ordinal 21, 4 args = 16 bytes)
 * LONGLONG ExInterlockedCompareExchange64(PLONGLONG Destination,
 *                                         LONGLONG Exchange,
 *                                         PLONGLONG Comparand);
 * Arg layout on a 32-bit stack is Destination (4) + Exchange (8) +
 * Comparand.Low (4) -- the Comparand high dword is not passed, so the
 * comparison is against a zero-extended 32-bit value. Returns the old value
 * in edx:eax. */
static void bridge_ExInterlockedCompareExchange64(void)
{
    LONGLONG old = 0;
    volatile LONGLONG *qp;
    LONGLONG exchange;
    LONGLONG comparand;

    exchange  = ((LONGLONG)(uint32_t)STACK_ARG(2) << 32)
              | (LONGLONG)(uint32_t)STACK_ARG(1);
    comparand = (LONGLONG)(uint32_t)STACK_ARG(3);
    qp = (volatile LONGLONG *)XBOX_TO_NATIVE(STACK_ARG(0));

    if (qp)
        old = InterlockedCompareExchange64(qp, exchange, comparand);

    g_eax = (uint32_t)old;
    g_edx = (uint32_t)((uint64_t)old >> 32);
}

/* --- ExReadWriteRefurbInfo (ordinal 25, 3 args = 12 bytes) --- */
static void bridge_ExReadWriteRefurbInfo(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- ExRaiseException (ordinal 26, 1 arg = 4 bytes) --- */
static void bridge_ExRaiseException(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExRaiseStatus (ordinal 27, 1 arg = 4 bytes) --- */
static void bridge_ExRaiseStatus(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExReleaseReadWriteLock (ordinal 28, 1 arg = 4 bytes) --- */
static void bridge_ExReleaseReadWriteLock(void)
{
    xbox_RwLockRelease(STACK_ARG(0));
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ExfInterlocked linked-list operations (32, 33, 34)
 *
 * The Xbox ABI keeps a spin-lock around these; with a single-threaded guest
 * the two-pointer fix-up after the atomic head swap is sufficient.
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ExfInterlockedInsertHeadList (ordinal 32, 2 args = 8 bytes)
 * PLIST_ENTRY ExfInterlockedInsertHeadList(ListHead, Entry);
 * Returns the entry's old Flink (the previous first entry, or ListHead
 * itself for an empty list). */
static void bridge_ExfInterlockedInsertHeadList(void)
{
    uint32_t entry_va = STACK_ARG(0);
    uint32_t head_va  = STACK_ARG(1);
    volatile LONG *h_flink = (volatile LONG *)XBOX_TO_NATIVE(head_va);
    uint32_t old_flink = 0;

    if (h_flink) {
        /* Atomically seat the new head; remember what used to be first. */
        old_flink = (uint32_t)InterlockedExchange(h_flink, (LONG)entry_va);
        BRIDGE_MEM32(entry_va + 0) = old_flink;  /* Entry->Flink = old first */
        BRIDGE_MEM32(entry_va + 4) = head_va;    /* Entry->Blink = head       */
        if (old_flink)
            BRIDGE_MEM32(old_flink + 4) = entry_va; /* old first->Blink = Entry */
    }
    g_eax = old_flink;
}

/* --- ExfInterlockedInsertTailList (ordinal 33, 2 args = 8 bytes)
 * PLIST_ENTRY ExfInterlockedInsertTailList(ListHead, Entry);
 * Returns the previous tail. NT semantics return the old Blink (the entry
 * that was last, or ListHead for an empty list); note the task brief said
 * "old Flink" but the canonical Xbox/NT behaviour is the old Blink. */
static void bridge_ExfInterlockedInsertTailList(void)
{
    uint32_t entry_va = STACK_ARG(0);
    uint32_t head_va  = STACK_ARG(1);
    volatile LONG *h_blink = (volatile LONG *)XBOX_TO_NATIVE(head_va + 4);
    uint32_t old_blink = 0;

    if (h_blink) {
        /* Atomically seat the new tail; remember what used to be last. */
        old_blink = (uint32_t)InterlockedExchange(h_blink, (LONG)entry_va);
        BRIDGE_MEM32(entry_va + 0) = head_va;     /* Entry->Flink = head      */
        BRIDGE_MEM32(entry_va + 4) = old_blink;   /* Entry->Blink = old last  */
        if (old_blink)
            BRIDGE_MEM32(old_blink + 0) = entry_va; /* old last->Flink = Entry */
    }
    g_eax = old_blink;
}

/* --- ExfInterlockedRemoveHeadList (ordinal 34, 1 arg = 4 bytes)
 * PLIST_ENTRY ExfInterlockedRemoveHeadList(ListHead);
 * Returns the removed first entry, or 0 when the list is empty. */
static void bridge_ExfInterlockedRemoveHeadList(void)
{
    uint32_t head_va = STACK_ARG(0);
    volatile LONG *h_flink = (volatile LONG *)XBOX_TO_NATIVE(head_va);
    uint32_t removed = 0;

    if (h_flink) {
        for (;;) {
            uint32_t first = (uint32_t)*h_flink;
            if (first == head_va) {   /* empty list */
                removed = 0;
                break;
            }
            /* Pull Entry = first; Entry's Flink becomes the new head, but only
             * if the head still points at first (single-threaded: it does). */
            {
                uint32_t entry_flink = BRIDGE_MEM32(first + 0);
                if (InterlockedCompareExchange(h_flink,
                                              (LONG)entry_flink,
                                              (LONG)first) == (LONG)first) {
                    if (entry_flink)
                        BRIDGE_MEM32(entry_flink + 4) = head_va;
                    removed = first;
                    break;
                }
            }
        }
    }
    g_eax = removed;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Fsc (36)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- FscInvalidateIdleBlocks (ordinal 36, 0 args = 0 bytes) --- */
static void bridge_FscInvalidateIdleBlocks(void)
{
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Hal (43, 365, 366)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- HalEnableSystemInterrupt (ordinal 43, 2 args = 8 bytes) --- */
static void bridge_HalEnableSystemInterrupt(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- HalEnableSecureTrayEject (ordinal 365, 0 args = 0 bytes) --- */
static void bridge_HalEnableSecureTrayEject(void)
{
    g_eax = 0;
}

/* --- HalWriteSMCScratchRegister (ordinal 366, 1 arg = 4 bytes) --- */
static void bridge_HalWriteSMCScratchRegister(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Interlocked (51-58) -- __fastcall: args travel in ecx/edx/eax, never on
 * the guest stack, so the arg-size entries are all 0 for these. The guest VA
 * in ecx/edx must go through XBOX_TO_NATIVE, exactly like the existing
 * bridge_ObfDereferenceObject.
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- InterlockedCompareExchange (ordinal 51)
 * LONG InterlockedCompareExchange(PLONG Destination, LONG Exchange,
 *                                 LONG Comparand);
 * fastcall: ecx=Destination, edx=Exchange, eax=Comparand-in/old-out. */
static void bridge_InterlockedCompareExchange(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedCompareExchange(dst, (LONG)g_edx, (LONG)g_eax);
}

/* --- InterlockedDecrement (ordinal 52)
 * fastcall: ecx=Destination. */
static void bridge_InterlockedDecrement(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedDecrement(dst);
}

/* --- InterlockedIncrement (ordinal 53)
 * fastcall: ecx=Destination. */
static void bridge_InterlockedIncrement(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedIncrement(dst);
}

/* --- InterlockedExchange (ordinal 54)
 * fastcall: ecx=Destination, edx=Value. */
static void bridge_InterlockedExchange(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedExchange(dst, (LONG)g_edx);
}

/* --- InterlockedExchangeAdd (ordinal 55)
 * fastcall: ecx=Destination, edx=Value. */
static void bridge_InterlockedExchangeAdd(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedExchangeAdd(dst, (LONG)g_edx);
}

/* --- InterlockedFlushSList (ordinal 56, fastcall: ecx = ListHead) ---
 * The SLists live in guest memory (kernel_ksync.c). Push used to drop the
 * node and Pop to return NULL. */
static void bridge_InterlockedFlushSList(void)
{
    g_eax = xbox_SListFlush(g_ecx);
}

/* --- InterlockedPopEntrySList (ordinal 57, fastcall: ecx = ListHead) --- */
static void bridge_InterlockedPopEntrySList(void)
{
    g_eax = xbox_SListPop(g_ecx);
}

/* --- InterlockedPushEntrySList (ordinal 58, fastcall: ecx = ListHead,
 * edx = ListEntry); returns the old first entry --- */
static void bridge_InterlockedPushEntrySList(void)
{
    g_eax = xbox_SListPush(g_ecx, g_edx);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Io (59, 60, 63, 72, 75, 76, 77, 78, 80, 90, 91)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- IoAllocateIrp (ordinal 59, 2 args = 8 bytes)
 * PIRP IoAllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota);
 * Allocates an IRP header plus StackSize IO_STACK_LOCATIONs from the guest
 * heap. Pair with IoFreeIrp (ordinal 72), which frees through the same heap. */
static void bridge_IoAllocateIrp(void)
{
    uint32_t stack_size = STACK_ARG(0);
    uint32_t charge_quota = STACK_ARG(1);
    uint32_t total = 0x28 + stack_size * 0x20;  /* header + stack locations */
    uint32_t va;

    (void)charge_quota;
    va = xbox_HeapAlloc(total, 16);
    if (va)
        memset((void *)((uintptr_t)va + g_xbox_mem_offset), 0, total);
    else
        fprintf(stderr, "  [KERNEL] IoAllocateIrp: %u bytes REFUSED\n", total);
    g_eax = va;
}

/* --- IoBuildAsynchronousFsdRequest (ordinal 60, 7 args = 28 bytes) --- */
static void bridge_IoBuildAsynchronousFsdRequest(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- IoCheckShareAccess (ordinal 63, 5 args = 20 bytes) --- */
static void bridge_IoCheckShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- IoFreeIrp (ordinal 72, 1 arg = 4 bytes) --- */
static void bridge_IoFreeIrp(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* --- IoQueryFileInformation (ordinal 75) / IoQueryVolumeInformation (76),
 * 5 args = 20 bytes: (PFILE_OBJECT FileObject, class, ULONG Length,
 * PVOID Information, PULONG ReturnedLength) [verified: nxdk xboxkrnl.h's
 * declarations, by way of a fetched summary]. The object is a guest
 * FILE_OBJECT ObReferenceObjectByHandle gave (Guest file objects); the
 * query is NtQuery*InformationFile's own, on the host handle the object
 * keeps, so a closed handle's object still answers while referenced.
 * ReturnedLength gets the IO_STATUS_BLOCK's Information. A pointer that is
 * no file object is STATUS_INVALID_PARAMETER, as before. */
static void bridge_io_query(int volume)
{
    uint32_t fo      = STACK_ARG(0);
    uint32_t cls     = STACK_ARG(1);
    uint32_t length  = STACK_ARG(2);
    uint32_t info_va = STACK_ARG(3);
    uint32_t ret_va  = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = fobj_pin(fo);

    if (!h) {
        g_eax = 0xC000000Du;                     /* STATUS_INVALID_PARAMETER */
        return;
    }
    memset(&ios, 0, sizeof ios);
    if (!bridge_buf_ok(info_va, length, volume ? "IoQueryVolumeInformation"
                                               : "IoQueryFileInformation")) {
        g_eax = 0xC0000005u;                     /* STATUS_ACCESS_VIOLATION */
    } else if (volume) {
        g_eax = (uint32_t)xbox_NtQueryVolumeInformationFile(h, &ios,
                    XBOX_TO_NATIVE(info_va), length, (XBOX_FS_INFORMATION_CLASS)cls);
    } else {
        g_eax = (uint32_t)xbox_NtQueryInformationFile(h, &ios,
                    XBOX_TO_NATIVE(info_va), length, (XBOX_FILE_INFORMATION_CLASS)cls);
    }
    if (ret_va && bridge_va_mapped(ret_va, 4))
        BRIDGE_MEM32(ret_va) = g_eax == 0xC0000005u ? 0 : (uint32_t)ios.Information;
    fobj_unpin(fo);
}

static void bridge_IoQueryFileInformation(void)   { bridge_io_query(0); }
static void bridge_IoQueryVolumeInformation(void) { bridge_io_query(1); }

/* --- IoQueueThreadIrp (ordinal 77, 1 arg = 4 bytes) --- */
static void bridge_IoQueueThreadIrp(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- IoRemoveShareAccess (ordinal 78, 2 args = 8 bytes) --- */
static void bridge_IoRemoveShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
}

/* --- IoSetShareAccess (ordinal 80, 5 args = 20 bytes) --- */
static void bridge_IoSetShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
}

/* --- IoDismountVolume (ordinal 90, 1 arg = 4 bytes) --- */
static void bridge_IoDismountVolume(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- IoDismountVolumeByName (ordinal 91, 1 arg = 4 bytes) --- */
static void bridge_IoDismountVolumeByName(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Kd (88, 89)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- KdDebuggerEnabled (ordinal 88, 0 args = 0 bytes) --- */
static void bridge_KdDebuggerEnabled(void)
{
    g_eax = 0;  /* not connected */
}

/* --- KdDebuggerNotPresent (ordinal 89, 0 args = 0 bytes) --- */
static void bridge_KdDebuggerNotPresent(void)
{
    g_eax = 1;  /* true: no debugger present */
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ke -- shadow-table object bridges (92-163)
 *
 * The KeInitialize* family creates a real Win32 object, records guest-VA ->
 * host-HANDLE in the shadow table, and zeroes/initialises the guest dispatcher
 * header. The KePulse/Release/Reset/Set family resolves back through the
 * shadow table (with XBOX_TO_NATIVE as a fallback for legacy callers).
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- KeInitializeEvent (ordinal 108, 3 args = 12 bytes) --- */
static void bridge_KeInitializeEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t event_type = STACK_ARG(1); /* 0=Notification(manual-reset), 1=Synchronization(auto-reset) */
    uint32_t initial_state = STACK_ARG(2);

    BOOL manual_reset = (event_type == 0) ? TRUE : FALSE;
    HANDLE h = CreateEventW(NULL, manual_reset, initial_state ? TRUE : FALSE, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeEvent: CreateEventW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    /* Also zero the guest KEVENT struct (16 bytes) and set SignalState.
     * KEVENT layout: +0x00 Type(UCHAR), +0x01 Absolute(UCHAR),
     *                +0x02 Size(UCHAR), +0x03 Inserted(UCHAR)
     *                +0x04 SignalState(LONG), +0x08 WaitListHead.Flink,
     *                +0x0C WaitListHead.Blink */
    BRIDGE_MEM8(guest_va + 0)  = (uint8_t)(event_type ? 1 : 0);
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = initial_state ? 1 : 0; /* SignalState */
    BRIDGE_MEM32(guest_va + 8) = 0;  /* WaitListHead.Flink (self/empty) */
    BRIDGE_MEM32(guest_va + 12) = 0; /* WaitListHead.Blink (self/empty) */

    g_eax = 0;
}

/* --- KeInitializeMutant (ordinal 110, 2 args = 8 bytes) --- */
static void bridge_KeInitializeMutant(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t initial_owner = STACK_ARG(1);

    HANDLE h = CreateMutexW(NULL, initial_owner ? TRUE : FALSE, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeMutant: CreateMutexW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    /* Mutant dispatcher header. SignalState semantics differ from events:
     * a mutant is SIGNALLED (owned count 0) when its SignalState is 0.
     * Win32 CreateMutex(initialOwner=TRUE) is owned, so SignalState=1. */
    BRIDGE_MEM8(guest_va + 0)  = 19;   /* DispatcherObjectType */
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = initial_owner ? 1 : 0; /* SignalState */
    BRIDGE_MEM32(guest_va + 8) = 0;   /* WaitListHead */
    BRIDGE_MEM32(guest_va + 12) = 0;

    g_eax = 0;
}

/* --- KeInitializeSemaphore (ordinal 112, 3 args = 12 bytes) --- */
static void bridge_KeInitializeSemaphore(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t count = STACK_ARG(1);
    uint32_t limit = STACK_ARG(2);

    HANDLE h = CreateSemaphoreW(NULL, (LONG)count, (LONG)limit, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeSemaphore: CreateSemaphoreW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    BRIDGE_MEM8(guest_va + 0)  = 18;   /* DispatcherObjectType */
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = (LONG)count; /* SignalState = count */
    BRIDGE_MEM32(guest_va + 8) = 0;   /* WaitListHead */
    BRIDGE_MEM32(guest_va + 12) = 0;

    g_eax = 0;
}

/* --- KePulseEvent (ordinal 123, 3 args = 12 bytes) --- */
static void bridge_KePulseEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    HANDLE h;

    (void)wait;

    h = ke_event_shadow(guest_va);
    if (h) {
        xbox_CpuSignalBegin(h);
        PulseEvent(h);
        ke_event_store(guest_va, h, 0);     /* the header reads clear after */
    } else if ((h = XBOX_TO_NATIVE(guest_va)) != NULL) {
        xbox_CpuSignalBegin(h);
        PulseEvent(h);
    }
    ke_event_mirror(guest_va, h, 0);    /* a pulse leaves it not signalled */
    if (h)
        xbox_CpuSignalled(h, 0, (int)(LONG)increment);   /* cpu=one */

    g_eax = 0; /* previous state unknown */
}

/* --- KeReleaseMutant (ordinal 131, 4 args = 16 bytes) --- */
static void bridge_KeReleaseMutant(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    uint32_t abandoned = STACK_ARG(3);
    HANDLE h;

    (void)wait;
    (void)abandoned;

    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        xbox_CpuSignalBegin(h);
    if (h && ReleaseMutex(h))
        xbox_CpuSignalled(h, 1, (int)(LONG)increment);   /* cpu=one */

    g_eax = 0;
}

/* --- KeReleaseSemaphore (ordinal 132, 4 args = 16 bytes) --- */
static void bridge_KeReleaseSemaphore(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t adjustment = STACK_ARG(2);  /* LONG */
    uint32_t wait = STACK_ARG(3);
    HANDLE h;

    (void)wait;

    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        xbox_CpuSignalBegin(h);
    if (h && ReleaseSemaphore(h, (LONG)adjustment, NULL))   /* cpu=one: */
        xbox_CpuSignalled(h, (LONG)adjustment > 0 ? (int)adjustment : 1,
                          (int)(LONG)increment);

    g_eax = 0;
}

/* --- KeResetEvent (ordinal 138, 1 arg = 4 bytes) --- */
static void bridge_KeResetEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    HANDLE h;

    h = ke_event_shadow(guest_va);
    if (h)
        ke_event_store(guest_va, h, 0);
    else if ((h = XBOX_TO_NATIVE(guest_va)) != NULL)
        ResetEvent(h);
    ke_event_mirror(guest_va, h, 0);

    g_eax = 0;
}

/* --- KeResumeThread (ordinal 140, 1 arg = 4 bytes) --- */
static void bridge_KeResumeThread(void)
{
    HANDLE hThread = bridge_resolve_handle(STACK_ARG(0)), ch;
    unsigned long prev;

    if (!hThread)
        hThread = XBOX_TO_NATIVE(STACK_ARG(0));
    /* On the one guest CPU a suspend is a count in its scheduler. */
    if ((hThread && xbox_CpuResume(hThread, &prev))
            || ((ch = bridge_cpu_thread(STACK_ARG(0))) && xbox_CpuResume(ch, &prev)))
        g_eax = (uint32_t)prev;
    else if (hThread)
        g_eax = (uint32_t)ResumeThread(hThread);
    else
        g_eax = 0;
}

/* --- KeSuspendThread (ordinal 152, 1 arg = 4 bytes) --- */
static void bridge_KeSuspendThread(void)
{
    HANDLE hThread = bridge_resolve_handle(STACK_ARG(0)), ch;
    unsigned long prev;

    if (!hThread)
        hThread = XBOX_TO_NATIVE(STACK_ARG(0));
    if ((hThread && xbox_CpuSuspend(hThread, &prev))
            || ((ch = bridge_cpu_thread(STACK_ARG(0))) && xbox_CpuSuspend(ch, &prev)))
        g_eax = (uint32_t)prev;
    else if (hThread)
        g_eax = (uint32_t)SuspendThread(hThread);
    else
        g_eax = 0;
}

/* --- KeAlertResumeThread (ordinal 92, 1 arg = 4 bytes) --- */
static void bridge_KeAlertResumeThread(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeBoostPriorityThread (ordinal 94, 2 args = 8 bytes) --- */
static void bridge_KeBoostPriorityThread(void)
{
    HANDLE h = bridge_cpu_thread(STACK_ARG(0));

    /* Only the one guest CPU (cpu=one) keeps priorities. */
    if (h)
        xbox_CpuBoost(h, (int)(LONG)STACK_ARG(1));
    g_eax = 0;
}

/* --- KeEnterCriticalRegion (ordinal 101, 0 args = 0 bytes) --- */
static void bridge_KeEnterCriticalRegion(void)
{
    g_eax = 0;
}

/* --- KeInitializeApc (ordinal 105, 7 args = 28 bytes) ---
 * VOID KeInitializeApc(PRKAPC Apc, PRKTHREAD Thread, PKKERNEL_ROUTINE
 *     KernelRoutine, PKRUNDOWN_ROUTINE RundownRoutine, PKNORMAL_ROUTINE
 *     NormalRoutine, KPROCESSOR_MODE ApcMode, PVOID NormalContext)
 * Seven (nxdk xboxkrnl.h; NT's eight less ApcStateIndex): it was popped as
 * six, 4 bytes of the caller's stack left behind, and the KAPC zeroed
 * instead of filled. No NormalRoutine makes it a kernel APC with no
 * context (ReactOS KeInitializeApc). */
static void bridge_KeInitializeApc(void)
{
    uint32_t apc_va = STACK_ARG(0);

    if (apc_va) {
        uint32_t normal = STACK_ARG(4);
        memset(XBOX_TO_NATIVE(apc_va), 0, 0x28);
        BRIDGE_MEM8(apc_va + 0) = 18;                       /* ApcObject */
        BRIDGE_MEM8(apc_va + KAPC_APC_MODE) = normal ? (uint8_t)STACK_ARG(5) : 0;
        BRIDGE_MEM32(apc_va + KAPC_THREAD) = STACK_ARG(1);
        BRIDGE_MEM32(apc_va + KAPC_KERNEL_RT) = STACK_ARG(2);
        BRIDGE_MEM32(apc_va + KAPC_RUNDOWN_RT) = STACK_ARG(3);
        BRIDGE_MEM32(apc_va + KAPC_NORMAL_RT) = normal;
        BRIDGE_MEM32(apc_va + KAPC_NORMAL_CTX) = normal ? STACK_ARG(6) : 0;
    }
    g_eax = 0;
}

/* --- KeInitializeDeviceQueue (ordinal 106, 1 arg = 4 bytes) --- */
static void bridge_KeInitializeDeviceQueue(void)
{
    xbox_DevQueueInit(STACK_ARG(0));   /* kernel_ksync.c */
    g_eax = 0;
}

/* --- KeInitializeQueue (ordinal 111, 2 args = 8 bytes) --- */
static void bridge_KeInitializeQueue(void)
{
    /* nxdk's KQUEUE (kernel_ksync.c); this wrote its own layout, with no
     * list heads. */
    xbox_KQueueInit(STACK_ARG(0), STACK_ARG(1));
    g_eax = 0;
}

/* --- KeInsertByKeyDeviceQueue (ordinal 114, 3 args = 12 bytes) --- */
static void bridge_KeInsertByKeyDeviceQueue(void)
{
    g_eax = (uint32_t)xbox_DevQueueInsertByKey(STACK_ARG(0), STACK_ARG(1),
                                               STACK_ARG(2));
}

/* --- KeInsertDeviceQueue (ordinal 115, 2 args = 8 bytes) --- */
static void bridge_KeInsertDeviceQueue(void)
{
    g_eax = (uint32_t)xbox_DevQueueInsert(STACK_ARG(0), STACK_ARG(1));
}

/* --- KeInsertHeadQueue (ordinal 116, 2 args = 8 bytes) --- */
static void bridge_KeInsertHeadQueue(void)
{
    g_eax = (uint32_t)xbox_KQueueInsert(STACK_ARG(0), STACK_ARG(1), 1);
}

/* --- KeInsertQueue (ordinal 117, 2 args = 8 bytes) --- */
static void bridge_KeInsertQueue(void)
{
    g_eax = (uint32_t)xbox_KQueueInsert(STACK_ARG(0), STACK_ARG(1), 0);
}

/* --- KeInsertQueueApc (ordinal 118, 4 args = 16 bytes) ---
 * BOOLEAN KeInsertQueueApc(PRKAPC Apc, PVOID SystemArgument1,
 *                          PVOID SystemArgument2, KPRIORITY Increment)
 * FALSE when it is queued already. Onto its thread's kernel or user queue
 * (Guest APCs); a kernel APC for the calling thread runs at once, at
 * PASSIVE_LEVEL, as on the console (Cxbx-Reloaded KiInsertQueueApc). It used
 * to return TRUE and drop the APC. */
static void bridge_KeInsertQueueApc(void)
{
    uint32_t apc_va = STACK_ARG(0);
    uint32_t thread, key;
    GuestApc a;
    int user;

    if (!apc_va || BRIDGE_MEM8(apc_va + KAPC_INSERTED)) {
        g_eax = 0;
        return;
    }
    BRIDGE_MEM32(apc_va + KAPC_SYSARG1) = STACK_ARG(1);
    BRIDGE_MEM32(apc_va + KAPC_SYSARG2) = STACK_ARG(2);
    thread = BRIDGE_MEM32(apc_va + KAPC_THREAD);
    key = (!thread || thread == g_thread_obj_va) ? gapc_self() : thread;
    user = BRIDGE_MEM8(apc_va + KAPC_APC_MODE) == UserMode;
    memset(&a, 0, sizeof a);
    a.routine = BRIDGE_MEM32(apc_va + KAPC_NORMAL_RT);
    a.kapc = apc_va;
    BRIDGE_MEM8(apc_va + KAPC_INSERTED) = 1;
    if (!gapc_insert(key, user, &a)) {
        BRIDGE_MEM8(apc_va + KAPC_INSERTED) = 0;
        g_eax = 0;
        return;
    }
    g_eax = 1;
    if (!user && key == gapc_self() && xbox_IrqlCurrent() == 0) {
        CallbackRegs saved;
        callback_regs_save(&saved);
        gapc_deliver(0);
        callback_regs_restore(&saved, 1);
    }
}

/* --- KeInsertQueueDpc (ordinal 119) ---
 * BOOLEAN KeInsertQueueDpc(PKDPC Dpc, PVOID SystemArgument1,
 *                          PVOID SystemArgument2)
 *
 * Enqueues a DPC for the timer thread to drain. See the queue above. */

/* --- KeIsExecutingDpc (ordinal 121, 0 args = 0 bytes) --- */
static void bridge_KeIsExecutingDpc(void)
{
    g_eax = 0;
}

/* --- KeLeaveCriticalRegion (ordinal 122, 0 args = 0 bytes) --- */
static void bridge_KeLeaveCriticalRegion(void)
{
    g_eax = 0;
}

/* --- KeRaiseIrqlToSynchLevel (ordinal 130, 0 args = 0 bytes) --- */
static void bridge_KeRaiseIrqlToSynchLevel(void)
{
    g_eax = (uint32_t)xbox_KeRaiseIrqlToSynchLevel();
}

/* --- KeRemoveByKeyDeviceQueue (ordinal 133, 2 args = 8 bytes) --- */
static void bridge_KeRemoveByKeyDeviceQueue(void)
{
    g_eax = xbox_DevQueueRemoveByKey(STACK_ARG(0), STACK_ARG(1));
}

/* --- KeRemoveDeviceQueue (ordinal 134, 1 arg = 4 bytes) --- */
static void bridge_KeRemoveDeviceQueue(void)
{
    g_eax = xbox_DevQueueRemove(STACK_ARG(0));
}

/* --- KeRemoveEntryDeviceQueue (ordinal 135, 2 args = 8 bytes) --- */
static void bridge_KeRemoveEntryDeviceQueue(void)
{
    g_eax = (uint32_t)xbox_DevQueueRemoveEntry(STACK_ARG(0), STACK_ARG(1));
}

/* --- KeRemoveQueue (ordinal 136, 3 args = 12 bytes) [verified: nxdk
 * xboxkrnl.h: Queue, WaitMode, Timeout] --- */
static void bridge_KeRemoveQueue(void)
{
    /* (Queue, WaitMode, Timeout): the entry, or STATUS_TIMEOUT. */
    g_eax = xbox_KQueueRemove(STACK_ARG(0), STACK_ARG(2));
}

/* --- KeRemoveQueueDpc (ordinal 137, 1 arg = 4 bytes) ---
 * BOOLEAN KeRemoveQueueDpc(PKDPC Dpc)
 *
 * Removes a queued DPC. See the queue above. */

/* --- KeRundownQueue (ordinal 141, 1 arg = 4 bytes) --- */
static void bridge_KeRundownQueue(void)
{
    g_eax = xbox_KQueueRundown(STACK_ARG(0));
}

/* --- KeSetEventBoostPriority (ordinal 146, 2 args = 8 bytes) --- */
static void bridge_KeSetEventBoostPriority(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    HANDLE h;

    /* The second argument is NT's PRKTHREAD *Thread, not an increment. */
    (void)increment;

    h = ke_event_shadow(guest_va);
    if (h) {
        xbox_CpuSignalBegin(h);
        ke_event_store(guest_va, h, 1);
    } else if ((h = XBOX_TO_NATIVE(guest_va)) != NULL) {
        xbox_CpuSignalBegin(h);
        SetEvent(h);
    }
    if (h)
        xbox_CpuSignalled(h, 0, 1);         /* cpu=one; increment assumed */

    g_eax = 0;
}

/* --- KeSetPriorityProcess (ordinal 147, 2 args = 8 bytes) --- */
static void bridge_KeSetPriorityProcess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeSetPriorityThread (ordinal 148, 2 args = 8 bytes) --- */
static void bridge_KeSetPriorityThread(void)
{
    HANDLE h = bridge_cpu_thread(STACK_ARG(0));
    int prev = 0;

    /* The priority itself, the base kept; only the one guest CPU (cpu=one)
     * has any to set. Returns the old priority. */
    if (h && xbox_CpuSetCurrentPriority(h, (int)(LONG)STACK_ARG(1), &prev))
        g_eax = (uint32_t)prev;
    else
        g_eax = 0;
}

/* --- KeTestAlertThread (ordinal 155, 1 arg = 4 bytes) --- */
static void bridge_KeTestAlertThread(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KiBugCheckData (ordinal 162, 0 args = 0 bytes) --- */
static void bridge_KiBugCheckData(void)
{
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_BUGCHECK_DATA;
}

/* --- KiUnlockDispatcherDatabase (ordinal 163, 1 arg = 4 bytes) --- */
static void bridge_KiUnlockDispatcherDatabase(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeGetCurrentIrql (ordinal 103, 0 args = 0 bytes)
 * Stack-based with 0 args (not the Kf* fastcall form). The level the raise
 * and lower calls have left this thread at (kernel_hal.c); it answered
 * PASSIVE_LEVEL always, so a DPC or a raised section that asked was told it
 * may block. */
static void bridge_KeGetCurrentIrql(void)
{
    g_eax = (uint32_t)xbox_IrqlCurrent();
}

/* --- KeGetCurrentThread (ordinal 104, 0 args = 0 bytes) --- */
static void bridge_KeGetCurrentThread(void)
{
    /* The KTHREAD the guest itself reads at fs:[0x28] (XAPI's
     * GetCurrentThreadId reads [fs:[0x28]+0x12C]); it returned 0. A thread
     * with no TIB of its own yet gets its thread object. */
    uint32_t kt = g_fs_base ? BRIDGE_MEM32(g_fs_base + 0x28) : 0;
    g_eax = kt ? kt : thobj_current();
}

/* --- KeSetDisableBoostThread (ordinal 144, 2 args = 8 bytes) --- */
static void bridge_KeSetDisableBoostThread(void)
{
    HANDLE h = bridge_cpu_thread(STACK_ARG(0));
    int prev = 0;

    /* Returns whether boosts were disabled before; only the one guest CPU
     * (cpu=one) keeps the flag. */
    if (h && xbox_CpuSetNoBoost(h, STACK_ARG(1) != 0, &prev))
        g_eax = (uint32_t)prev;
    else
        g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Mm (174, 374, 375, 376, 377, 378)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- MmIsAddressValid (ordinal 174, 1 arg = 4 bytes) --- */
static void bridge_MmIsAddressValid(void)
{
    (void)STACK_ARG(0);
    g_eax = 1;  /* assume every guest address is valid */
}

/* --- MmDbgAllocateMemory (ordinal 374, 2 args = 8 bytes)
 * PVOID MmDbgAllocateMemory(ULONG Size, ULONG AllocationTag);
 * Allocates zeroed guest memory. */
static void bridge_MmDbgAllocateMemory(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t tag = STACK_ARG(1);
    uint32_t va;

    (void)tag;
    if (!size) {
        g_eax = 0;
        return;
    }
    va = xbox_HeapAlloc(size, 16);
    if (va)
        memset((void *)((uintptr_t)va + g_xbox_mem_offset), 0, size);
    g_eax = va;
}

/* --- MmDbgFreeMemory (ordinal 375, 2 args = 8 bytes)
 * VOID MmDbgFreeMemory(PVOID BaseAddress, ULONG Size); */
static void bridge_MmDbgFreeMemory(void)
{
    (void)STACK_ARG(1);
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* --- MmDbgQueryAvailablePages (ordinal 376, 0 args = 0 bytes) --- */
static void bridge_MmDbgQueryAvailablePages(void)
{
    g_eax = 0x10000;  /* large made-up free-page count */
}

/* --- MmDbgReleaseAddress (ordinal 377, 2 args = 8 bytes) --- */
static void bridge_MmDbgReleaseAddress(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- MmDbgWriteCheck (ordinal 378, 2 args = 8 bytes)
 * Passthrough: returns the first argument (the guest VA). */
static void bridge_MmDbgWriteCheck(void)
{
    (void)STACK_ARG(1);
    g_eax = STACK_ARG(0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Nt (185, 191, 194, 201, 204, 206, 208, 209, 212, 213, 214, 216, 220, 223,
 *      227, 229, 230, 237)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- NtCancelTimer (ordinal 185, 2 args = 8 bytes)
 * NTSTATUS NtCancelTimer(HANDLE TimerHandle);
 * Resolves the handle token (the pair created by NtCreateTimer) and cancels
 * the waitable timer. (No xbox_NtCancelTimer() exists in kernel.h; done
 * inline with the Win32 API.) */
static void bridge_NtCancelTimer(void)
{
    HANDLE h = bridge_resolve_handle(STACK_ARG(0));
    (void)STACK_ARG(1);

    if (h)
        CancelWaitableTimer(h);
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- NtCreateIoCompletion (ordinal 191, 4 args = 16 bytes) --- */
static void bridge_NtCreateIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 0;
}

/* --- NtCreateTimer (ordinal 194, 3 args = 12 bytes)
 * NTSTATUS NtCreateTimer(PHANDLE TimerHandle, POBJECT_ATTRIBUTES
 *                        ObjectAttributes, TIMER_TYPE TimerType);
 * Creates a waitable timer and hands its token out through the handle table,
 * matching the NtCreateEvent/NtCreateMutant pattern. TimerType is NT's: 0
 * NotificationTimer (manual reset), 1 SynchronizationTimer (auto reset, what
 * XAPI's CreateWaitableTimer(bManualReset=FALSE) asks for). Every timer was
 * made manual-reset, so a periodic one stayed signalled after its first tick
 * and every later wait on it returned at once (ElKev118/xboxrecomp
 * d68ca4a36, MIT). */
static void bridge_NtCreateTimer(void)
{
    HANDLE h;

    (void)STACK_ARG(1);

    h = CreateWaitableTimerW(NULL, STACK_ARG(2) == 0, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] NtCreateTimer: CreateWaitableTimerW failed (error %u)\n",
                GetLastError());
        g_eax = 0xC000009Au;  /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }
    if (STACK_ARG(0))
        bridge_write_handle(STACK_ARG(0), h);
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- NtOpenDirectoryObject (ordinal 201, 3 args = 12 bytes) --- */
static void bridge_NtOpenDirectoryObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- NtProtectVirtualMemory (ordinal 204, 4 args = 16 bytes)
 * NTSTATUS NtProtectVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize,
 *                                 ULONG NewProtect, PULONG OldProtect);
 * Both pointers live in guest memory; translate and let VirtualProtect do the
 * work. (No xbox_NtProtectVirtualMemory() exists in kernel.h; done inline.) */
static void bridge_NtProtectVirtualMemory(void)
{
    uint32_t base_ptr = STACK_ARG(0);
    uint32_t size_ptr = STACK_ARG(1);
    uint32_t new_prot = STACK_ARG(2);
    uint32_t old_ptr  = STACK_ARG(3);
    uint32_t base_va = base_ptr ? BRIDGE_MEM32(base_ptr) : 0;
    uint32_t size    = size_ptr ? BRIDGE_MEM32(size_ptr) : 0;
    DWORD old = 0;

    if (VirtualProtect(XBOX_TO_NATIVE(base_va), size, (DWORD)new_prot, &old)) {
        if (old_ptr)
            BRIDGE_MEM32(old_ptr) = (uint32_t)old;
        xbox_HeapNoteProtect(base_va, size, new_prot);
        g_eax = 0;  /* STATUS_SUCCESS */
    } else {
        g_eax = 0xC0000005u;  /* STATUS_ACCESS_VIOLATION */
    }
}

/* --- NtQueueApcThread (ordinal 206, 5 args = 20 bytes) ---
 * NTSTATUS NtQueueApcThread(HANDLE Thread, PPS_APC_ROUTINE ApcRoutine,
 *     PVOID ApcArgument1, PVOID ApcArgument2, PVOID ApcArgument3)
 * A user APC, ApcRoutine(Argument1, 2, 3) at the thread's next alertable
 * user-mode wait (Guest APCs). Returned success and dropped it before. */
static void bridge_NtQueueApcThread(void)
{
    uint32_t token = STACK_ARG(0), key;
    GuestApc a;

    if (token == 0xFFFFFFFEu)                  /* NtCurrentThread() */
        key = gapc_self();
    else if ((key = thobj_from_token(token)) == 0) {
        g_eax = 0xC0000008u;                   /* STATUS_INVALID_HANDLE */
        return;
    } else if (key == g_thread_obj_va)
        key = gapc_self();
    a.routine = STACK_ARG(1);
    a.a1 = STACK_ARG(2);
    a.a2 = STACK_ARG(3);
    a.a3 = STACK_ARG(4);
    a.kapc = 0;
    g_eax = gapc_insert(key, 1, &a) ? 0 : 0xC000009Au;   /* INSUFFICIENT_RESOURCES */
}

/* --- NtQueryDirectoryObject (ordinal 208, 7 args = 28 bytes) --- */
static void bridge_NtQueryDirectoryObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- NtQueryEvent (ordinal 209, 4 args = 16 bytes) --- */
static void bridge_NtQueryEvent(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 0;
}

/* --- NtQueryIoCompletion (ordinal 212, 5 args = 20 bytes) --- */
static void bridge_NtQueryIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQueryMutant (ordinal 213, 5 args = 20 bytes) --- */
static void bridge_NtQueryMutant(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQuerySemaphore (ordinal 214, 5 args = 20 bytes) --- */
static void bridge_NtQuerySemaphore(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQueryTimer (ordinal 216, 5 args = 20 bytes) --- */
static void bridge_NtQueryTimer(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtReadFileScatter (ordinal 220, 8 args = 32 bytes) --- */
/* ReadFileScatter: the bytes land page by page in the buffers the segment
 * array names, one 4-byte page address per 4 KB page (FILE_SEGMENT_ELEMENT
 * is a PVOID on the Xbox). XAPI marks the OVERLAPPED's status block
 * STATUS_PENDING before the call; the stub this replaces returned success
 * without reading or touching it, so the request stayed pending forever and
 * Double-S.T.E.A.L 2's streaming queue (0x000E8180) took that for a damaged
 * disc. Read in one piece, then scatter; completion as NtReadFile's. */
static void bridge_NtReadFileScatter(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t segs_va   = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    uint32_t pages     = (length + 4095u) / 4096u, i, got;
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;
    uint8_t *tmp;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(segs_va, pages * 4u, "NtReadFileScatter")) {
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    for (i = 0; i < pages; i++) {
        uint32_t n = length - i * 4096u < 4096u ? length - i * 4096u : 4096u;
        if (!bridge_buf_ok(BRIDGE_MEM32(segs_va + i * 4u), n, "NtReadFileScatter")) {
            g_eax = 0xC0000005u;
            return;
        }
    }
    tmp = (uint8_t *)malloc(length ? length : 1);
    if (!tmp) {
        g_eax = 0xC000009Au;                 /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    g_eax = (uint32_t)xbox_NtReadFile(handle, NULL, NULL, NULL, &ios,
                tmp, length, poff);
    got = (uint32_t)ios.Information;
    if (got > length)
        got = length;
    for (i = 0; i * 4096u < got; i++) {
        uint32_t n = got - i * 4096u < 4096u ? got - i * 4096u : 4096u;
        memcpy(XBOX_TO_NATIVE(BRIDGE_MEM32(segs_va + i * 4u)), tmp + i * 4096u, n);
    }
    if (XR_DIAG_ON()) {
        const char *path = xbox_FileHandlePath(handle);
        fprintf(stderr, "  [READ] scatter from=0x%08X @%lld want=%u got=%u in %u pages st=0x%08X  %s\n",
                g_xbox_kernel_caller, poff ? (long long)off.QuadPart : -1LL,
                length, got, pages, (uint32_t)ios.Status, path ? path : "?");
        fflush(stderr);
    }
    free(tmp);
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus, ios.Status, got);
    if (!NT_ERROR(ios.Status)
            && bridge_async_io_enabled() && bridge_handle_is_async(STACK_ARG(0)))
        g_eax = STATUS_PENDING;
}

/* --- NtRemoveIoCompletion (ordinal 223, 5 args = 20 bytes) --- */
static void bridge_NtRemoveIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtSetIoCompletion (ordinal 227, 5 args = 20 bytes) --- */
static void bridge_NtSetIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtSetTimerEx (ordinal 229, 8 args = 32 bytes)
 * NTSTATUS NtSetTimerEx(HANDLE TimerHandle, PLARGE_INTEGER DueTime,
 *     PTIMER_APC_ROUTINE TimerApcRoutine, KPROCESSOR_MODE ApcMode,
 *     PVOID TimerContext, BOOLEAN WakeTimer, LONG Period,
 *     PBOOLEAN PreviousState);
 *
 * Was a stub that returned success and armed nothing, so a waitable timer
 * never fired. Ghost Recon 2's sound engine services its streams when a 50 ms
 * periodic timer fires, and had no music at all (ElKev118/xboxrecomp
 * d68ca4a36, MIT).
 *
 * DueTime is negative for relative (100 ns units) and positive for an
 * absolute system time; the absolute case is made relative against the
 * title's own clock (xbox_KeQuerySystemTime), which the host timer does not
 * share. Period is in milliseconds. An APC routine is not run (logged once):
 * guest APCs are not delivered on host timer threads. */
static void bridge_NtSetTimerEx(void)
{
    HANDLE   h        = bridge_resolve_handle(STACK_ARG(0));
    uint32_t due_va   = STACK_ARG(1);
    uint32_t apc      = STACK_ARG(2);
    LONG     period   = (LONG)STACK_ARG(6);
    uint32_t prev_va  = STACK_ARG(7);
    LARGE_INTEGER due;

    if (!h || !due_va) {
        g_eax = 0xC0000008u;              /* STATUS_INVALID_HANDLE */
        return;
    }
    due.LowPart  = BRIDGE_MEM32(due_va);
    due.HighPart = (LONG)BRIDGE_MEM32(due_va + 4);
    if (due.QuadPart > 0) {
        LARGE_INTEGER now;
        xbox_KeQuerySystemTime(&now);
        due.QuadPart = now.QuadPart - due.QuadPart;   /* negative: from now */
        if (due.QuadPart > 0)
            due.QuadPart = 0;                         /* already past: fire */
    }
    if (apc) {
        static int warned;
        if (!warned++) {
            fprintf(stderr, "  [KERNEL] NtSetTimerEx: APC routine 0x%08X not run\n", apc);
            fflush(stderr);
        }
    }
    /* Not signalled, as far as anyone can tell without waiting -- and a
     * zero-timeout wait would consume an auto-reset timer's signal. */
    if (prev_va)
        BRIDGE_MEM8(prev_va) = 0;
    g_eax = SetWaitableTimer(h, &due, period > 0 ? period : 0, NULL, NULL, FALSE)
          ? 0 : 0xC0000008u;
}

/* --- NtSignalAndWaitForSingleObjectEx (ordinal 230, 5 args = 20 bytes)
 * NTSTATUS NtSignalAndWaitForSingleObjectEx(HANDLE SignalHandle,
 *     HANDLE WaitHandle, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable,
 *     PLARGE_INTEGER Timeout);
 *
 * XAPI's SignalObjectAndWait. Signals the first object the way its own
 * release call would (an event set, a semaphore released by one, a mutant
 * released by its owner), then waits on the second as
 * NtWaitForSingleObjectEx does. A mutant the caller does not own gives
 * STATUS_MUTANT_NOT_OWNED and anything else STATUS_OBJECT_TYPE_MISMATCH,
 * and then there is no wait (SignalObjectAndWait's documented objects; the
 * statuses are NT's). It was a stub that returned STATUS_SUCCESS: nothing
 * was signalled, so a thread handing work over this way and waiting for the
 * answer stalled the one it handed to, and itself read "done"
 * (MisterAlex95/Xrecomp 88eea057, MIT; Xermu c46eae24, idea only). Not one
 * atomic step as on the console: a waiter woken by the signal may run
 * before this thread waits, which the console's dispatcher lock prevents
 * [guess: no title seen to depend on that]. */
static uint32_t bridge_signal_object(HANDLE h)
{
    if (!h)
        return 0xC0000008u;                 /* STATUS_INVALID_HANDLE */
    xbox_WakeSignalBegin(h);
    xbox_CpuSignalBegin(h);                 /* one object: whichever kind it is */
    if (SetEvent(h)) {
        xbox_WakeSignalled(h, g_xbox_kernel_caller);
        xbox_CpuSignalled(h, 0, 1);         /* EVENT_INCREMENT (cpu=one) */
        return 0;
    }
    if (ReleaseSemaphore(h, 1, NULL)) {
        xbox_CpuSignalled(h, 1, 1);         /* SEMAPHORE_INCREMENT, assumed */
        return 0;
    }
#if defined(_WIN32)
    if (GetLastError() == ERROR_TOO_MANY_POSTS)
        return 0xC0000047u;                 /* STATUS_SEMAPHORE_LIMIT_EXCEEDED */
#endif
    if (ReleaseMutex(h)) {
        xbox_CpuSignalled(h, 1, 1);         /* MUTANT_INCREMENT, assumed */
        return 0;
    }
    if (GetLastError() == ERROR_NOT_OWNER)
        return (uint32_t)STATUS_MUTANT_NOT_OWNED;
    return 0xC0000024u;                     /* STATUS_OBJECT_TYPE_MISMATCH */
}

static void bridge_NtSignalAndWaitForSingleObjectEx(void)
{
    HANDLE   signal      = bridge_resolve_handle(STACK_ARG(0));
    HANDLE   handle      = bridge_resolve_handle(STACK_ARG(1));
    uint32_t wait_mode   = STACK_ARG(2);
    uint32_t alertable   = STACK_ARG(3);
    uint32_t timeout_ptr = STACK_ARG(4);
    uint32_t st = bridge_signal_object(signal);
    HANDLE wake;
    int apc;

    if (st) {
        g_eax = st;
        return;
    }
    wake = gapc_alert_event(wait_mode, alertable, timeout_ptr, 0);
    if ((apc = gapc_wait_enter(wait_mode, alertable)) >= 0) {
        g_eax = (uint32_t)apc;
        return;
    }
    xbox_WakeWaitBegin(handle, g_xbox_kernel_caller);
    if (wake && handle)
        g_eax = gapc_alertable_wait(&handle, 1, wake, timeout_ptr);
    else
        g_eax = (uint32_t)xbox_NtWaitForSingleObjectEx(
            handle, (KPROCESSOR_MODE)wait_mode, (BOOLEAN)alertable,
            XBOX_TO_NATIVE(timeout_ptr));
    xbox_WakeWaitEnd();
    g_eax = gapc_wait_leave(g_eax, wait_mode, alertable);
}

/* --- NtWriteFileGather (ordinal 237, 8 args = 32 bytes) ---
 * WriteFileGather, NtReadFileScatter's mirror: the bytes come page by page
 * from the buffers the segment array names (one 4-byte page address per
 * 4 KB page), gathered and written in one piece; completion as NtWriteFile's.
 * It returned STATUS_SUCCESS and wrote nothing, with the status block left
 * as XAPI set it (STATUS_PENDING), so an overlapped gather never finished
 * (Xrecomp 3a665651, MIT). */
static void bridge_NtWriteFileGather(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t segs_va   = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    uint32_t pages     = (length + 4095u) / 4096u, i;
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;
    uint8_t *tmp;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(segs_va, pages * 4u, "NtWriteFileGather")) {
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    for (i = 0; i < pages; i++) {
        uint32_t n = length - i * 4096u < 4096u ? length - i * 4096u : 4096u;
        if (!bridge_buf_ok(BRIDGE_MEM32(segs_va + i * 4u), n, "NtWriteFileGather")) {
            g_eax = 0xC0000005u;
            return;
        }
    }
    tmp = (uint8_t *)malloc(length ? length : 1);
    if (!tmp) {
        g_eax = 0xC000009Au;                 /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }
    for (i = 0; i < pages; i++) {
        uint32_t n = length - i * 4096u < 4096u ? length - i * 4096u : 4096u;
        memcpy(tmp + i * 4096u, XBOX_TO_NATIVE(BRIDGE_MEM32(segs_va + i * 4u)), n);
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    g_eax = (uint32_t)xbox_NtWriteFile(handle, NULL, NULL, NULL, &ios,
                tmp, length, poff);
    free(tmp);
    if (XR_DIAG_ON()) {
        const char *path = xbox_FileHandlePath(handle);
        fprintf(stderr, "  [WRITE] gather from=0x%08X @%lld len=%u in %u pages st=0x%08X  %s\n",
                g_xbox_kernel_caller, poff ? (long long)off.QuadPart : -1LL,
                length, pages, (uint32_t)ios.Status, path ? path : "?");
        fflush(stderr);
    }
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus, ios.Status, (uint32_t)ios.Information);
    if (NT_SUCCESS((NTSTATUS)g_eax) &&
        bridge_async_io_enabled() && bridge_handle_is_async(STACK_ARG(0)))
        g_eax = STATUS_PENDING;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ob (239, 241, 242, 243, 244, 248)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ObCreateObject (ordinal 239, 7 args = 28 bytes) --- */
static void bridge_ObCreateObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- ObInsertObject (ordinal 241, 6 args = 24 bytes) --- */
static void bridge_ObInsertObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    g_eax = 0;
}

/* --- ObMakeTemporaryObject (ordinal 242, 1 arg = 4 bytes) --- */
static void bridge_ObMakeTemporaryObject(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ObOpenObjectByName (ordinal 243, 4 args = 16 bytes) ---
 * NTSTATUS ObOpenObjectByName(POBJECT_ATTRIBUTES ObjectAttributes,
 *     POBJECT_TYPE ObjectType, PVOID ParseContext, PHANDLE Handle)
 * [verified: nxdk xboxkrnl.h]. The named events, semaphores and mutants
 * (named_open_existing); ObjectType is one of the Ex*ObjectType exports, or
 * NULL for any. It returned success and wrote no handle. Other names (a
 * device, a directory) are not looked up: not found. */
static void bridge_ObOpenObjectByName(void)
{
    uint32_t type = STACK_ARG(1), handle_va = STACK_ARG(3);
    int kind = 0;
    uint32_t st;

    if (type == XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE)
        kind = NAMED_EVENT;
    else if (type == XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE)
        kind = NAMED_SEMAPHORE;
    else if (type == XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE)
        kind = NAMED_MUTANT;
    else if (type)
        kind = -1;                       /* a type no name here has */
    if (handle_va)
        BRIDGE_MEM32(handle_va) = 0;
    st = kind < 0 ? (uint32_t)STATUS_OBJECT_NAME_NOT_FOUND
                  : named_open_existing(STACK_ARG(0), kind, handle_va, 0);
    if (st == 0xFFFFFFFFu)               /* no name at all */
        st = (uint32_t)STATUS_OBJECT_NAME_INVALID;
    g_eax = st;
}

/* --- ObOpenObjectByPointer (ordinal 244, 5 args = 20 bytes) --- */
static void bridge_ObOpenObjectByPointer(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- ObReferenceObjectByPointer (ordinal 248, 1 arg = 4 bytes) --- */
static void bridge_ObReferenceObjectByPointer(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ps (254, 256, 257)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- PsCreateSystemThread (ordinal 254, 7 args = 28 bytes)
 * NTSTATUS PsCreateSystemThread(PHANDLE ThreadHandle, ULONG KernelStackSize,
 *                               ULONG TlsDataSize, PULONG ThreadId,
 *                               PVOID StartContext1, PVOID StartContext2,
 *                               PXBOX_SYSTEM_ROUTINE StartRoutine);
 * Mirror of PsCreateSystemThreadEx (ordinal 255) with the ThreadExtraSize
 * argument dropped: same first-call-inline / worker-spawn behaviour.
 * Requires bridge_spawn_thread/bridge_run_thread_inline/g_thread_mode from
 * Section A of kernel_bridge.c. */
static void bridge_PsCreateSystemThread(void)
{
    uint32_t xbox_handle_ptr = STACK_ARG(0);
    uint32_t start_context1  = STACK_ARG(4);
    uint32_t start_context2  = STACK_ARG(5);
    uint32_t start_routine   = STACK_ARG(6);
    int is_first_call = (g_thread_mode == XBOX_THREAD_MODE_INLINE)
                        && (g_thread_call_count == 0);

    g_thread_call_count++;

    /* Fake handle until the worker path can write a real one. */
    if (xbox_handle_ptr)
        BRIDGE_MEM32(xbox_handle_ptr) = 0xBEEF0002;

    if (start_routine) {
        recomp_func_t fn = recomp_lookup(start_routine);
        if (!fn)
            fn = recomp_lookup_manual(start_routine);
        if (fn) {
            if (is_first_call) {
                xbox_log_thread_role("guest-main", start_routine);
                xbox_GuestThreadPin("guest-main");
                xbox_WakeGuestThread(thobj_current());
                xbox_CpuJoin();                     /* cpu=one */
                xbox_CpuThreadObjectSelf(thobj_current());
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context2;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context1;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                fn();
                g_esp += 12;
            } else {
                const char *inline_workers = recomp_env(RENV_WORKERS);
                uint32_t stack_top;

                if (inline_workers && !strcmp(inline_workers, "inline")) {
                    bridge_run_thread_inline(fn, start_context1, start_context2);
                    g_eax = 0;
                    return;
                }
                stack_top = xbox_AllocThreadStack(STACK_ARG(1));  /* KernelStackSize */
                if (!stack_top) {
                    /* As PsCreateSystemThreadEx: the create fails. */
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThread: no guest "
                            "memory for worker 0x%08X's stack: "
                            "STATUS_INSUFFICIENT_RESOURCES\n", start_routine);
                    fflush(stderr);
                    if (xbox_handle_ptr)
                        BRIDGE_MEM32(xbox_handle_ptr) = 0;
                    g_eax = 0xC000009Au;        /* STATUS_INSUFFICIENT_RESOURCES */
                    return;
                } else {
                    bridge_spawn_guest_thread(fn, start_context1, start_context2,
                                              stack_top, start_routine,
                                              xbox_handle_ptr, 0, 0,
                                              STACK_ARG(3));   /* ThreadId */
                }
            }
        } else {
            XR_ERROR( "  [KERNEL] PsCreateSystemThread: start routine 0x%08X not found in dispatch!\n",
                    start_routine);
        }
    }
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- PsQueryStatistics (ordinal 256, 1 arg = 4 bytes)
 * Zeroes the caller's statistics structure. */
static void bridge_PsQueryStatistics(void)
{
    uint32_t stats_va = STACK_ARG(0);
    if (stats_va)
        memset(XBOX_TO_NATIVE(stats_va), 0, 0x80);
    g_eax = 0;
}

/* --- PsSetCreateThreadNotifyRoutine (ordinal 257, 2 args = 8 bytes) --- */
static void bridge_PsSetCreateThreadNotifyRoutine(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rtl (281, 282, 283, 285, 286, 303, 361, 362, 363, 364)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- RtlExtendedIntegerMultiply (ordinal 281, 3 args = 12 bytes)
 * LARGE_INTEGER RtlExtendedIntegerMultiply(LARGE_INTEGER Multiplicand,
 *                                          LONG Multiplier);
 * Multiplicand.Low (4) + Multiplicand.High (4) + Multiplier (4). C's int64
 * multiply wraps mod 2^64, which is exactly what the x86 imul pair produces
 * for the low 64 bits the API returns. */
static void bridge_RtlExtendedIntegerMultiply(void)
{
    int32_t mult = (int32_t)STACK_ARG(2);
    int64_t multi = ((int64_t)(int32_t)STACK_ARG(1) << 32)
                  | (uint32_t)STACK_ARG(0);
    int64_t result = multi * (int64_t)mult;

    g_eax = (uint32_t)result;
    g_edx = (uint32_t)((uint64_t)result >> 32);
}

/* --- RtlExtendedLargeIntegerDivide (ordinal 282, 4 args = 16 bytes)
 * LARGE_INTEGER RtlExtendedLargeIntegerDivide(LARGE_INTEGER Dividend,
 *                                             ULONG Divisor,
 *                                             PULONG Remainder);
 * Dividend.Low (4) + Dividend.High (4) + Divisor (4) + Remainder-ptr (4). */
static void bridge_RtlExtendedLargeIntegerDivide(void)
{
    uint64_t dividend = ((uint64_t)(uint32_t)STACK_ARG(1) << 32)
                      | (uint32_t)STACK_ARG(0);
    uint32_t divisor = STACK_ARG(2);
    uint32_t rem_ptr = STACK_ARG(3);
    uint32_t remainder;
    uint64_t quotient;

    if (divisor == 0) {
        /* Division by zero: report 0/*; Real hardware faults here. */
        if (rem_ptr)
            BRIDGE_MEM32(rem_ptr) = 0;
        g_eax = 0;
        g_edx = 0;
        return;
    }

    quotient  = dividend / divisor;
    remainder = (uint32_t)(dividend % divisor);

    if (rem_ptr)
        BRIDGE_MEM32(rem_ptr) = remainder;
    g_eax = (uint32_t)quotient;
    g_edx = (uint32_t)(quotient >> 32);
}

/* --- RtlExtendedMagicDivide (ordinal 283, 4 args = 16 bytes)
 * RtlExtendedMagicDivide(Dividend.Low, Dividend.High, Divisor, Remainder-ptr)
 * per the 16-byte stack layout. The precomputed magic multiplier is not
 * available, so a real division produces the identical quotient. */
static void bridge_RtlExtendedMagicDivide(void)
{
    uint64_t dividend = ((uint64_t)(uint32_t)STACK_ARG(1) << 32)
                      | (uint32_t)STACK_ARG(0);
    uint32_t divisor = STACK_ARG(2);
    uint32_t rem_ptr = STACK_ARG(3);
    uint32_t remainder;
    uint64_t quotient;

    if (divisor == 0) {
        if (rem_ptr)
            BRIDGE_MEM32(rem_ptr) = 0;
        g_eax = 0;
        g_edx = 0;
        return;
    }

    quotient  = dividend / divisor;
    remainder = (uint32_t)(dividend % divisor);

    if (rem_ptr)
        BRIDGE_MEM32(rem_ptr) = remainder;
    g_eax = (uint32_t)quotient;
    g_edx = (uint32_t)(quotient >> 32);
}

/* --- RtlFillMemoryUlong (ordinal 285, 3 args = 12 bytes)
 * VOID RtlFillMemoryUlong(PVOID Destination, ULONG Length, ULONG Pattern);
 * Length is multiples of 4 by contract. */
static void bridge_RtlFillMemoryUlong(void)
{
    volatile uint32_t *dst = (volatile uint32_t *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t length = STACK_ARG(1);
    uint32_t pattern = STACK_ARG(2);
    uint32_t i;

    if (!dst)
        return;
    for (i = 0; i < length / 4; i++)
        dst[i] = pattern;
    g_eax = 0;
}

/* --- RtlFreeAnsiString (ordinal 286, 1 arg = 4 bytes)
 * VOID RtlFreeAnsiString(PANSI_STRING AnsiString);
 * Frees AnsiString->Buffer (a guest-heap allocation) and clears the struct.
 * ANSI_STRING layout: +0 Length(USHORT), +2 MaximumLength(USHORT), +4 Buffer. */
static void bridge_RtlFreeAnsiString(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t buf;

    if (!str_va) {
        g_eax = 0;
        return;
    }
    buf = BRIDGE_MEM32(str_va + 4);
    if (buf)
        xbox_HeapFree(buf);
    BRIDGE_MEM16(str_va + 0) = 0;
    BRIDGE_MEM16(str_va + 2) = 0;
    BRIDGE_MEM32(str_va + 4) = 0;
    g_eax = 0;
}

/* --- RtlRaiseStatus (ordinal 303, 1 arg = 4 bytes) --- */
/* VOID RtlRaiseStatus(NTSTATUS): a non-continuable exception of that code.
 * Dispatched with RECOMP_SEH=1 (xbox_seh.c); swallowed otherwise, as before. */
static void bridge_RtlRaiseStatus(void)
{
    uint32_t status = STACK_ARG(0);
    if (xbox_SehWantsDispatch(status)) {
        xbox_SehRaiseCode(status, XBOX_EXCEPTION_NONCONTINUABLE,
                          BRIDGE_MEM32(g_esp - 4), 0, NULL, g_esp + 4);
        g_eax = 0;
        return;
    }
    fprintf(stderr, "  [KERNEL] RtlRaiseStatus: 0x%08X (swallowed)\n", status);
    g_eax = 0;
}

/* --- Rtl* printf family (ordinals 361-364) ---
 *
 * int RtlSnprintf(char*, size_t count, const char* fmt, ...)
 * int RtlSprintf(char*, const char* fmt, ...)
 * int RtlVsnprintf(char*, size_t count, const char* fmt, va_list)
 * int RtlVsprintf(char*, const char* fmt, va_list)
 *
 * All four are __cdecl on the console, so the stdcall table pops nothing
 * ("caller cleans", like DbgPrint) and the varargs stay readable on the guest
 * stack while the bridge runs. The V* variants take an x86 va_list, which is
 * just a guest pointer to where the argument slots begin.
 *
 * The x64 CRT's vsnprintf cannot consume an x86 va_list, so these bridges used
 * to copy the format string verbatim ("%d" came out as the literal text) and
 * read the wrong fixed arguments for the two non-counted variants: RtlSprintf's
 * "count" was the format pointer, and the vararg list started one slot early.
 * This walks the format itself and formats each conversion with the host CRT,
 * reading 32-bit argument slots from guest memory (64-bit args 8-aligned, as
 * on x86).
 */

/* Guest cursor over the variadic argument slots. */
static uint32_t bridge_va_next32(uint32_t *pos)
{
    uint32_t v = BRIDGE_MEM32(*pos);
    *pos += 4;
    return v;
}

static uint64_t bridge_va_next64(uint32_t *pos)
{
    uint32_t p = (*pos + 7) & ~7u;
    uint32_t lo = BRIDGE_MEM32(p);
    uint32_t hi = BRIDGE_MEM32(p + 4);
    *pos = p + 8;
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/* Format fmt, pulling varargs from guest memory at `pos`, into out (at most
 * cap-1 chars, NUL-terminated). Returns the number of characters written. */
static int bridge_format_printf(char *out, size_t cap, const char *fmt,
                                uint32_t pos)
{
    size_t used = 0;
    size_t i = 0;

    if (!out || cap == 0)
        return 0;

    while (fmt[i] && used + 1 < cap) {
        if (fmt[i] != '%') {
            out[used++] = fmt[i++];
            continue;
        }
        i++;
        if (fmt[i] == '%') {
            out[used++] = '%';
            i++;
            continue;
        }

        {
            char flags[8];
            int  nflags = 0;
            char conv[32];
            char *cp = conv;
            int  width = 0, have_width = 0, width_star = 0;
            int  prec  = 0, have_prec  = 0, prec_star  = 0;
            char len = 0;          /* 0 none, 1 h, 2 hh, 3 l, 4 ll */
            char spec;
            char tmp[512];
            size_t tlen;

            while (fmt[i] && strchr("-+ 0#", fmt[i]) && nflags < 7)
                flags[nflags++] = fmt[i++];
            flags[nflags] = 0;

            if (fmt[i] == '*') { width_star = 1; have_width = 1; i++; }
            else if (fmt[i] >= '0' && fmt[i] <= '9') {
                have_width = 1;
                while (fmt[i] >= '0' && fmt[i] <= '9') {
                    width = width * 10 + (fmt[i] - '0');
                    i++;
                }
            }

            if (fmt[i] == '.') {
                i++;
                have_prec = 1;
                if (fmt[i] == '*') { prec_star = 1; i++; }
                else while (fmt[i] >= '0' && fmt[i] <= '9') {
                    prec = prec * 10 + (fmt[i] - '0');
                    i++;
                }
            }

            if (fmt[i] == 'h') { len = 1; i++; if (fmt[i] == 'h') { len = 2; i++; } }
            else if (fmt[i] == 'l') { len = 3; i++; if (fmt[i] == 'l') { len = 4; i++; } }
            else if (fmt[i] == 'q') { len = 4; i++; }
            else if (fmt[i] == 'I' && fmt[i+1] == '6' && fmt[i+2] == '4') {
                len = 4; i += 3;
            }

            spec = fmt[i];
            if (!spec)
                break;
            i++;

            *cp++ = '%';
            if (nflags) { memcpy(cp, flags, (size_t)nflags); cp += nflags; }

            if (width_star) {
                int w = (int32_t)bridge_va_next32(&pos);
                if (w < 0) { *cp++ = '-'; w = -w; }
                cp += sprintf(cp, "%d", w);
            } else if (have_width) {
                cp += sprintf(cp, "%d", width);
            }
            if (have_prec) {
                *cp++ = '.';
                if (prec_star) {
                    int p = (int32_t)bridge_va_next32(&pos);
                    if (p < 0) p = 0;
                    cp += sprintf(cp, "%d", p);
                } else {
                    cp += sprintf(cp, "%d", prec);
                }
            }
            /* Single 'l' is a 32-bit long on the console; the host long is 32
             * bits too, so 'l' is passed through for the d/i/u/o/x/X paths. */
            if (len == 2) { *cp++ = 'h'; *cp++ = 'h'; }
            else if (len == 1) { *cp++ = 'h'; }
            else if (len == 4) { *cp++ = 'l'; *cp++ = 'l'; }

            switch (spec) {
            case 'd': case 'i': {
                if (len == 4) {
                    long long v = (long long)bridge_va_next64(&pos);
                    *cp++ = 'd'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    int v = (int)(int32_t)bridge_va_next32(&pos);
                    *cp++ = 'd'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'u': {
                if (len == 4) {
                    unsigned long long v = bridge_va_next64(&pos);
                    *cp++ = 'u'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    unsigned int v = bridge_va_next32(&pos);
                    *cp++ = 'u'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'o': case 'x': case 'X': {
                if (len == 4) {
                    unsigned long long v = bridge_va_next64(&pos);
                    *cp++ = spec; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    unsigned int v = bridge_va_next32(&pos);
                    *cp++ = spec; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'c': {
                int v = (int)bridge_va_next32(&pos);
                *cp++ = 'c'; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, v);
                break;
            }
            case 's': {
                uint32_t sva = bridge_va_next32(&pos);
                const char *gs = sva ? (const char *)XBOX_TO_NATIVE(sva)
                                     : "(null)";
                *cp++ = 's'; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, gs);
                break;
            }
            case 'p': {
                /* 32-bit pointer as padded lower-case hex, like the x86 CRT */
                unsigned int v = bridge_va_next32(&pos);
                const char *pfx = strchr(flags, '#') ? "%#08x" : "%08x";
                snprintf(tmp, sizeof tmp, pfx, v);
                break;
            }
            case 'n': {
                uint32_t tva = bridge_va_next32(&pos);
                if (tva)
                    BRIDGE_MEM32(tva) = (uint32_t)used;   /* int written */
                tlen = 0;
                break;
            }
            case 'f': case 'e': case 'g': case 'E': case 'G': {
                double v = (double)bridge_va_next64(&pos);
                *cp++ = spec; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, v);
                break;
            }
            default:
                /* Unsupported conversion: keep '%' and the specifier */
                out[used++] = '%';
                out[used++] = spec;
                continue;
            }

            tlen = (spec == 'n') ? 0 : strlen(tmp);
            {
                size_t k;
                for (k = 0; k < tlen && used + 1 < cap; k++)
                    out[used++] = tmp[k];
            }
        }
    }

    if (used + 1 >= cap)
        used = cap - 1;
    out[used] = 0;
    return (int)used;
}

/* --- RtlSnprintf (ordinal 361, __cdecl, caller cleans) --- */
static void bridge_RtlSnprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t  count = STACK_ARG(1);
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(2));

    if (!dst || !fmt) {
        g_eax = 0;
        return;
    }
    /* Varargs start after buffer/count/format on the guest stack. */
    g_eax = bridge_format_printf(dst, count, fmt, g_esp + 12);
}

/* --- RtlSprintf (ordinal 362, __cdecl, caller cleans) --- */
static void bridge_RtlSprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(1));

    if (!dst || !fmt) {
        g_eax = 0;
        return;
    }
    /* Unbounded like the CRT's vsprintf; a wide cap prevents a wild write. */
    g_eax = bridge_format_printf(dst, 65536, fmt, g_esp + 8);
}

/* --- RtlVsnprintf (ordinal 363, __cdecl, caller cleans) --- */
static void bridge_RtlVsnprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t  count = STACK_ARG(1);
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(2));
    uint32_t  list = STACK_ARG(3);   /* x86 va_list = guest pointer to args */

    if (!dst || !fmt || !list) {
        g_eax = 0;
        return;
    }
    g_eax = bridge_format_printf(dst, count, fmt, list);
}

/* --- RtlVsprintf (ordinal 364, __cdecl, caller cleans) --- */
static void bridge_RtlVsprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t  list = STACK_ARG(2);   /* x86 va_list = guest pointer to args */

    if (!dst || !fmt || !list) {
        g_eax = 0;
        return;
    }
    g_eax = bridge_format_printf(dst, 65536, fmt, list);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Port I/O (329, 330, 331, 332)
 *
 * The port argument is an I/O window the title mapped with MmMapIoSpace, so
 * it is an ordinary guest VA in the memory model. The READ variants copy the
 * requested element count from the mapped window into the caller's buffer;
 * the WRITE variants are no-ops (mirroring the existing 333/334 bridges).
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- READ_PORT_BUFFER_UCHAR (ordinal 329, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_UCHAR(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count);
    g_eax = 0;
}

/* --- READ_PORT_BUFFER_USHORT (ordinal 330, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_USHORT(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count * sizeof(uint16_t));
    g_eax = 0;
}

/* --- READ_PORT_BUFFER_ULONG (ordinal 331, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_ULONG(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count * sizeof(uint32_t));
    g_eax = 0;
}

/* --- WRITE_PORT_BUFFER_UCHAR (ordinal 332, 3 args = 12 bytes) --- */
static void bridge_WRITE_PORT_BUFFER_UCHAR(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

static int stdcall_args_for_ordinal(ULONG ordinal)
{
    switch (ordinal) {
    /* ── Display / AV ── */
    case   1: return  0;  /* AvGetSavedDataAddress (void) */
    case   2: return 16;  /* AvSendTVEncoderOption (4) */
    case   3: return 24;  /* AvSetDisplayMode (6) */
    case   4: return  4;  /* AvSetSavedDataAddress (1) */
    case   5: return  0;  /* DbgBreakPoint (void) */
    case   8: return  0;  /* DbgPrint - __cdecl varargs, caller cleans */
    case   9: return  8;  /* HalReadSMCTrayState (2) */
    case  14: return  4;  /* ExAllocatePool (1) */
    case  15: return  8;  /* ExAllocatePoolWithTag (2) */
    case  17: return  4;  /* ExFreePool (1) */
    case  23: return  4;  /* ExQueryPoolBlockSize (1) */
    case  24: return 20;  /* ExQueryNonVolatileSetting (5) */
    case  29: return 16;  /* ExSaveNonVolatileSetting (4) */
    case  35: return  0;  /* FscGetCacheSize (void) */
    case  37: return  4;  /* FscSetCacheSize (1) */
    case  38: return  0;  /* HalClearSoftwareInterrupt (fastcall: arg in ecx) */
    case  39: return  8;  /* HalDisableSystemInterrupt (2) */
    case  42: return  0;  /* HalDiskSerialNumber - data export */
    case  44: return  8;  /* HalGetInterruptVector (2) */
    case  47: return  8;  /* HalRegisterShutdownNotification (2) */
    case  46: return 24;  /* HalReadWritePCISpace (6) */
    case  45: return 16;  /* HalReadSMBusValue (4) */
    case  50: return 16;  /* HalWriteSMBusValue (4) */
    case  48: return  0;  /* HalRequestSoftwareInterrupt (fastcall: arg in ecx) */
    case  49: return  4;  /* HalReturnToFirmware (1) */
    case  61: return 36;  /* IoBuildDeviceIoControlRequest (9) */
    case  62: return 28;  /* IoBuildSynchronousFsdRequest (7) */
    case  65: return 24;  /* IoCreateDevice (6) */
    case  66: return 40;  /* IoCreateFile (10) */
    case  67: return  8;  /* IoCreateSymbolicLink (2) */
    case  68: return  4;  /* IoDeleteDevice (1) */
    case  69: return  4;  /* IoDeleteSymbolicLink (1) */
    case  73: return 12;  /* IoInitializeIrp (3) */
    case  74: return  8;  /* IoInvalidDeviceRequest (2) */
    case  79: return 20;  /* IoSetIoCompletion (5) */
    case  81: return  8;  /* IoStartNextPacket (2) */
    case  82: return 12;  /* IoStartNextPacketByKey (3) */
    case  83: return 16;  /* IoStartPacket (4) */
    case  84: return 32;  /* IoSynchronousDeviceIoControlRequest (8) */
    case  85: return 20;  /* IoSynchronousFsdRequest (5) */
    case  86: return  0;  /* IofCallDriver (fastcall: args in ecx/edx) */
    case  87: return  0;  /* IofCompleteRequest (fastcall: args in ecx/edx) */
    /* Missing this entry cost the Xbox Dashboard its whole boot. Ordinal 91 has
     * no bridge, so the generic stub ran -- and with no arg count it left the
     * one pushed argument on the guest stack. The caller (sub_00032859) then
     * ran `pop edi; pop esi; pop ebx` four bytes low and came back with its
     * registers rotated, which destroyed the XApp `this` pointer two frames up.
     * Its scene manager was never created, its scene never loaded, and it
     * returned to firmware -- reported as nothing more than "returning 0". */
    case  90: return  4;  /* IoDismountVolume (1) */
    case  91: return  4;  /* IoDismountVolumeByName (1) */
    case  93: return  8;  /* KeAlertThread (2) */
    case  95: return  4;  /* KeBugCheck (1) */
    case  96: return 20;  /* KeBugCheckEx (5) */
    case  97: return  4;  /* KeCancelTimer (1) */
    case  98: return  4;  /* KeConnectInterrupt (1) */
    case  99: return 12;  /* KeDelayExecutionThread (3) */
    case 100: return  4;  /* KeDisconnectInterrupt (1) */
    case 107: return 12;  /* KeInitializeDpc (3) */
    case 109: return 28;  /* KeInitializeInterrupt (7) */
    case 113: return  8;  /* KeInitializeTimerEx (2) */
    case 119: return 12;  /* KeInsertQueueDpc (3) */
    case 124: return  4;  /* KeQueryBasePriorityThread (1) */
    case 125: return  0;  /* KeQueryInterruptTime (void) */
    case 126: return  0;  /* KeQueryPerformanceCounter (void) */
    case 127: return  0;  /* KeQueryPerformanceFrequency (void) */
    case 128: return  4;  /* KeQuerySystemTime (1) */
    case 129: return  0;  /* KeRaiseIrqlToDpcLevel (void) */
    case 137: return  4;  /* KeRemoveQueueDpc (1) */
    case 139: return  4;  /* KeRestoreFloatingPointState (1) */
    case 142: return  4;  /* KeSaveFloatingPointState (1) */
    case 143: return  8;  /* KeSetBasePriorityThread (2) */
    case 144: return  8;  /* KeSetDisableBoostThread (2) */
    case 145: return 12;  /* KeSetEvent (3) */
    case 149: return 16;  /* KeSetTimer (Timer+DueTime[8]+Dpc) */
    case 150: return 20;  /* KeSetTimerEx (Timer+DueTime[8]+Period+Dpc) */
    case 151: return  4;  /* KeStallExecutionProcessor (1) */
    case 153: return 12;  /* KeSynchronizeExecution (3) */
    case 158: return 32;  /* KeWaitForMultipleObjects (8) */
    case 159: return 20;  /* KeWaitForSingleObject (5) */
    case 160: return  0;  /* KfRaiseIrql (fastcall: arg in ecx) */
    case 161: return  0;  /* KfLowerIrql (fastcall: arg in ecx) */
    case 165: return  4;  /* MmAllocateContiguousMemory (1) */
    case 166: return 20;  /* MmAllocateContiguousMemoryEx (5) */
    case 167: return  8;  /* MmAllocateSystemMemory (2) */
    case 168: return  8;  /* MmClaimGpuInstanceMemory (2) */
    case 169: return  8;  /* MmCreateKernelStack (2) */
    case 170: return  8;  /* MmDeleteKernelStack (2) */
    case 171: return  4;  /* MmFreeContiguousMemory (1) */
    case 172: return  8;  /* MmFreeSystemMemory (2) */
    case 173: return  4;  /* MmGetPhysicalAddress (1) */
    case 175: return 12;  /* MmLockUnlockBufferPages (3) */
    case 176: return  8;  /* MmLockUnlockPhysicalPage (2) */
    case 177: return 12;  /* MmMapIoSpace (3) */
    case 178: return 12;  /* MmPersistContiguousMemory (3) */
    case 179: return  4;  /* MmQueryAddressProtect (1) */
    case 180: return  4;  /* MmQueryAllocationSize (1) */
    case 181: return  4;  /* MmQueryStatistics (1) */
    case 182: return 12;  /* MmSetAddressProtect (3) */
    case 183: return  8;  /* MmUnmapIoSpace (2) */
    case 184: return 20;  /* NtAllocateVirtualMemory (5) */
    case 185: return  8;  /* NtCancelTimer (2) */
    case 186: return  4;  /* NtClearEvent (1) */
    case 187: return  4;  /* NtClose (1) */
    case 188: return  8;  /* NtCreateDirectoryObject (2) */
    case 189: return 16;  /* NtCreateEvent (4) */
    case 190: return 36;  /* NtCreateFile (9) */
    case 191: return 16;  /* NtCreateIoCompletion (4) */
    case 192: return 12;  /* NtCreateMutant (3) */
    case 193: return 16;  /* NtCreateSemaphore (4) */
    case 194: return 12;  /* NtCreateTimer (3) */
    case 195: return  4;  /* NtDeleteFile (1) */
    case 196: return 40;  /* NtDeviceIoControlFile (10) */
    case 197: return 12;  /* NtDuplicateObject (3) */
    case 198: return  8;  /* NtFlushBuffersFile (2) */
    case 199: return 12;  /* NtFreeVirtualMemory (3) */
    case 200: return 40;  /* NtFsControlFile (10) */
    case 202: return 24;  /* NtOpenFile (6) */
    case 203: return  8;  /* NtOpenSymbolicLinkObject (2) */
    case 204: return 16;  /* NtProtectVirtualMemory (4) */
    case 205: return  8;  /* NtPulseEvent (2) */
    case 206: return 20;  /* NtQueueApcThread (5) */
    case 207: return 40;  /* NtQueryDirectoryFile (10) */
    case 210: return  8;  /* NtQueryFullAttributesFile (2) */
    case 211: return 20;  /* NtQueryInformationFile (5) */
    case 215: return 12;  /* NtQuerySymbolicLinkObject (3) */
    case 217: return 8;   /* NtQueryVirtualMemory (2) -- Xbox takes
                             BaseAddress and Info only, not NT's four */
    case 218: return 20;  /* NtQueryVolumeInformationFile (5) */
    case 219: return 32;  /* NtReadFile (8) */
    case 220: return 32;  /* NtReadFileScatter (8) */
    case 221: return  8;  /* NtReleaseMutant (2) */
    case 222: return 12;  /* NtReleaseSemaphore (3) */
    case 223: return 20;  /* NtRemoveIoCompletion (5) */
    case 224: return  8;  /* NtResumeThread (2) */
    case 225: return  8;  /* NtSetEvent (2) */
    case 226: return 20;  /* NtSetInformationFile (5) */
    case 227: return 20;  /* NtSetIoCompletion (5) */
    case 228: return  8;  /* NtSetSystemTime (2) */
    case 229: return 32;  /* NtSetTimerEx (8) */
    case 230: return 20;  /* NtSignalAndWaitForSingleObjectEx (5) */
    case 231: return  8;  /* NtSuspendThread (2) */
    case 232: return 12;  /* NtUserIoApcDispatcher (3) */
    case 233: return 12;  /* NtWaitForSingleObject (3) */
    case 234: return 16;  /* NtWaitForSingleObjectEx (4) */
    case 235: return 24;  /* NtWaitForMultipleObjectsEx (6) */
    case 236: return 32;  /* NtWriteFile (8) */
    case 237: return 32;  /* NtWriteFileGather (8) */
    case 238: return  0;  /* NtYieldExecution (void) */
    case 243: return 16;  /* ObOpenObjectByName (4) */
    case 247: return 20;  /* ObReferenceObjectByName (5) */
    case 250: return  0;  /* ObfDereferenceObject (fastcall: arg in ecx) */
    case 251: return  0;  /* ObfReferenceObject (fastcall: arg in ecx) */
    case 252: return  4;  /* PhyGetLinkState (1) */
    case 253: return  8;  /* PhyInitialize (2) */
    case 255: return 40;  /* PsCreateSystemThreadEx (10) */
    case 258: return  4;  /* PsTerminateSystemThread (1) */
    case 260: return 12;  /* RtlAnsiStringToUnicodeString (3) */
    case 268: return 12;  /* RtlCompareMemory (3) */
    case 269: return 12;  /* RtlCompareMemoryUlong (3) */
    case 270: return 12;  /* RtlCompareString (3) */
    case 261: return  8;  /* RtlAppendStringToString (2) */
    case 262: return  8;  /* RtlAppendUnicodeStringToString (2) */
    case 263: return  8;  /* RtlAppendUnicodeToString (2) */
    case 264: return 12;  /* RtlAssert (3) */
    case 265: return  4;  /* RtlCaptureContext (1) */
    case 266: return 20;  /* RtlCaptureStackBackTrace (5) */
    case 267: return 12;  /* RtlCharToInteger (3) */
    case 271: return 12;  /* RtlCompareUnicodeString (3) */
    case 272: return  8;  /* RtlCopyString (2) */
    case 273: return  8;  /* RtlCopyUnicodeString (2) */
    case 274: return  8;  /* RtlCreateUnicodeString (2) */
    case 275: return  4;  /* RtlDowncaseUnicodeChar (1) */
    case 276: return 12;  /* RtlDowncaseUnicodeString (3) */
    case 278: return  4;  /* RtlEnterCriticalSectionAndRegion (1) */
    case 280: return 12;  /* RtlEqualUnicodeString (3) */
    case 284: return 12;  /* RtlFillMemory (3) */
    case 287: return  4;  /* RtlFreeUnicodeString (1) */
    case 288: return  8;  /* RtlGetCallersAddress (2) */
    case 292: return 16;  /* RtlIntegerToChar (4) */
    case 293: return 12;  /* RtlIntegerToUnicodeString (3) */
    case 295: return  4;  /* RtlLeaveCriticalSectionAndRegion (1) */
    case 296: return  4;  /* RtlLowerChar (1) */
    case 297: return  8;  /* RtlMapGenericMask (2) */
    case 298: return 12;  /* RtlMoveMemory (3) */
    case 299: return 20;  /* RtlMultiByteToUnicodeN (5) */
    case 300: return 12;  /* RtlMultiByteToUnicodeSize (3) */
    case 306: return  4;  /* RtlTryEnterCriticalSection (1) */
    case 307: return  4;  /* RtlUlongByteSwap (1) */
    case 309: return 12;  /* RtlUnicodeStringToInteger (3) */
    case 310: return 20;  /* RtlUnicodeToMultiByteN (5) */
    case 311: return 12;  /* RtlUnicodeToMultiByteSize (3) */
    case 313: return  4;  /* RtlUpcaseUnicodeChar (1) */
    case 314: return 12;  /* RtlUpcaseUnicodeString (3) */
    case 315: return 20;  /* RtlUpcaseUnicodeToMultiByteN (5) */
    case 316: return  4;  /* RtlUpperChar (1) */
    case 317: return  8;  /* RtlUpperString (2) */
    case 318: return  4;  /* RtlUshortByteSwap (1) */
    case 319: return 12;  /* RtlWalkFrameChain (3) */
    case 320: return  8;  /* RtlZeroMemory (2) */
    case 321: return  0;  /* XboxEEPROMKey (void) */
    case 277: return  4;  /* RtlEnterCriticalSection (1) */
    case 279: return 12;  /* RtlEqualString (3) */
    case 285: return 12;  /* RtlFillMemoryUlong (3) */
    case 286: return  4;  /* RtlFreeAnsiString (1) */
    case 289: return  8;  /* RtlInitAnsiString (2) */
    case 290: return  8;  /* RtlInitUnicodeString (2) */
    case 291: return  4;  /* RtlInitializeCriticalSection (1) */
    case 294: return  4;  /* RtlLeaveCriticalSection (1) */
    case 301: return  4;  /* RtlNtStatusToDosError (1) */
    case 302: return  4;  /* RtlRaiseException (1) */
    case 304: return  8;  /* RtlTimeFieldsToTime (2) */
    case 305: return  8;  /* RtlTimeToTimeFields (2) */
    case 308: return 12;  /* RtlUnicodeStringToAnsiString (3) */
    case 312: return 16;  /* RtlUnwind (4) */
    case 327: return  4;  /* XeLoadSection (1) */
    case 328: return  4;  /* XeUnloadSection (1) */
    case 333: return 12;  /* WRITE_PORT_BUFFER_USHORT (3) */
    case 334: return 12;  /* WRITE_PORT_BUFFER_ULONG (3) */
    case 335: return  4;  /* XcSHAInit (1) */
    case 336: return 12;  /* XcSHAUpdate (3) */
    case 337: return  8;  /* XcSHAFinal (2) */
    case 338: return 12;  /* XcRC4Key (3) */
    case 339: return 12;  /* XcRC4Crypt (3) */
    case 340: return 28;  /* XcHMAC (7) */
    case 341: return 12;  /* XcPKEncPublic (3) */
    case 342: return 12;  /* XcPKDecPrivate (3) */
    case 343: return  4;  /* XcPKGetKeyLen (1) */
    case 344: return 12;  /* XcVerifyPKCS1Signature (3) */
    case 345: return 20;  /* XcModExp (5) */
    case 346: return  8;  /* XcDESKeyParity (2) */
    case 347: return 12;  /* XcKeyTable (3) */
    case 348: return 20;  /* XcBlockCrypt (5) */
    case 349: return 28;  /* XcBlockCryptCBC (7) */
    case 350: return  8;  /* XcCryptService (2) */
    case 351: return  8;  /* XcUpdateCrypto (2) */
    case 352: return 12;  /* RtlRip (3) */
    case 358: return  0;  /* HalIsResetOrShutdownPending (void) */
    case 359: return  4;  /* IoMarkIrpMustComplete (1) */

    /* ── Unknown stubs ── */

    /* ── Pool Allocator ── */
    /* ordinal 16 is the ExEventObjectType data export; see
     * kernel_thunks.c, which points its thunk at kernel data.
     * 17 is ExFreePool and is a real function. */

    /* ── HAL ── */

    /* ── I/O Manager ── */
    /* ordinal 64 is the IoCompletionObjectType data export; see
     * kernel_thunks.c. 65 is IoCreateDevice, a real function. */
    /* case  71: DATA export - IoDeviceObjectType */

    /* ── Kernel Synchronization ── */
    /* case 156: DATA export - KeTickCount */

    /* ── Launch Data ── */
    /* case 164: DATA export - LaunchDataPage */

    /* ── Memory Management ── */

    /* ── NT Virtual Memory ── */

    /* ── NT File I/O & Handle ── */

    /* ── Object Manager ── */
    case 246: return 12;  /* ObReferenceObjectByHandle(3) - Xbox: Handle,Type,Object* */
    case 360: return  0;  /* HalInitiateShutdown (void) */

    /* ── Network / PHY ── */

    /* ── Threading ── */
    /* case 259: DATA export - PsThreadObjectType */

    /* ── Runtime Library ── */

    /* ── Xbox Identity (data exports) ── */
    /* cases 322-328, 355-357: DATA exports */

    /* ── Port I/O ── */

    /* ── Crypto ── */

    /* Data exports */
    case 102: return 0;  /* MmGlobalData (void/data) */
    case 240: return 0;  /* ObDirectoryObjectType (void/data) */
    case 245: return 0;  /* ObpObjectHandleTable (void/data) */
    case 249: return 0;  /* ObSymbolicLinkObjectType (void/data) */

    /* Dbg */
    case   6: return  4;  /* DbgBreakPointWithStatus (1) */
    case   7: return 12;  /* DbgLoadImageSymbols (3) */
    case  10: return  8;  /* DbgPrompt (2) */
    case  11: return 12;  /* DbgUnLoadImageSymbols (3) */

    /* Ex */
    case  12: return  4;  /* ExAcquireReadWriteLockExclusive (1) */
    case  13: return  4;  /* ExAcquireReadWriteLockShared (1) */
    case  18: return  4;  /* ExInitializeReadWriteLock (1) */
    case  19: return 16;  /* ExInterlockedAddLargeInteger (4: Addend, Increment[8], Lock) */
    case  20: return  8;  /* ExInterlockedAddLargeStatistic (2) */
    case  21: return 16;  /* ExInterlockedCompareExchange64 (4) */
    case  25: return 12;  /* ExReadWriteRefurbInfo (3) */
    case  26: return  4;  /* ExRaiseException (1) */
    case  27: return  4;  /* ExRaiseStatus (1) */
    case  28: return  4;  /* ExReleaseReadWriteLock (1) */

    /* ExfInterlocked */
    case  32: return  8;  /* ExfInterlockedInsertHeadList (2) */
    case  33: return  8;  /* ExfInterlockedInsertTailList (2) */
    case  34: return  4;  /* ExfInterlockedRemoveHeadList (1) */

    /* Fsc */
    case  36: return  0;  /* FscInvalidateIdleBlocks (void) */

    /* Hal */
    case  43: return  8;  /* HalEnableSystemInterrupt (2) */
    case 365: return  0;  /* HalEnableSecureTrayEject (void) */
    case 366: return  4;  /* HalWriteSMCScratchRegister (1) */

    /* Interlocked (fastcall, args in ecx/edx) */
    case  51: return  0;  /* InterlockedCompareExchange (fastcall) */
    case  52: return  0;  /* InterlockedDecrement (fastcall) */
    case  53: return  0;  /* InterlockedIncrement (fastcall) */
    case  54: return  0;  /* InterlockedExchange (fastcall) */
    case  55: return  0;  /* InterlockedExchangeAdd (fastcall) */
    case  56: return  0;  /* InterlockedFlushSList (fastcall) */
    case  57: return  0;  /* InterlockedPopEntrySList (fastcall) */
    case  58: return  0;  /* InterlockedPushEntrySList (fastcall) */

    /* Io */
    case  59: return  8;  /* IoAllocateIrp (2) */
    case  60: return 28;  /* IoBuildAsynchronousFsdRequest (7) */
    case  63: return 20;  /* IoCheckShareAccess (5) */
    case  72: return  4;  /* IoFreeIrp (1) */
    case  75: return 20;  /* IoQueryFileInformation (5) */
    case  76: return 20;  /* IoQueryVolumeInformation (5) */
    case  77: return  4;  /* IoQueueThreadIrp (1) */
    case  78: return  8;  /* IoRemoveShareAccess (2) */
    case  80: return 20;  /* IoSetShareAccess (5) */

    /* Kd */
    case  88: return  0;  /* KdDebuggerEnabled (void) */
    case  89: return  0;  /* KdDebuggerNotPresent (void) */

    /* Ke (new) */
    case  92: return  4;  /* KeAlertResumeThread (1) */
    case  94: return  8;  /* KeBoostPriorityThread (2) */
    case 101: return  0;  /* KeEnterCriticalRegion (void) */
    case 103: return  0;  /* KeGetCurrentIrql (void) */
    case 104: return  0;  /* KeGetCurrentThread (void) */
    case 105: return 28;  /* KeInitializeApc (7) */
    case 106: return  4;  /* KeInitializeDeviceQueue (1) */
    case 108: return 12;  /* KeInitializeEvent (3) */
    case 110: return  8;  /* KeInitializeMutant (2) */
    case 111: return  8;  /* KeInitializeQueue (2) */
    case 112: return 12;  /* KeInitializeSemaphore (3) */
    case 114: return 12;  /* KeInsertByKeyDeviceQueue (3) */
    case 115: return  8;  /* KeInsertDeviceQueue (2) */
    case 116: return  8;  /* KeInsertHeadQueue (2) */
    case 117: return  8;  /* KeInsertQueue (2) */
    case 118: return 16;  /* KeInsertQueueApc (4) */
    case 121: return  0;  /* KeIsExecutingDpc (void) */
    case 122: return  0;  /* KeLeaveCriticalRegion (void) */
    case 123: return 12;  /* KePulseEvent (3) */
    case 130: return  0;  /* KeRaiseIrqlToSynchLevel (void) */
    case 131: return 16;  /* KeReleaseMutant (4) */
    case 132: return 16;  /* KeReleaseSemaphore (4) */
    case 133: return  8;  /* KeRemoveByKeyDeviceQueue (2) */
    case 134: return  4;  /* KeRemoveDeviceQueue (1) */
    case 135: return  8;  /* KeRemoveEntryDeviceQueue (2) */
    case 136: return 12;  /* KeRemoveQueue (3) */
    case 138: return  4;  /* KeResetEvent (1) */
    case 140: return  4;  /* KeResumeThread (1) */
    case 141: return  4;  /* KeRundownQueue (1) */
    case 146: return  8;  /* KeSetEventBoostPriority (2) */
    case 147: return  8;  /* KeSetPriorityProcess (2) */
    case 148: return  8;  /* KeSetPriorityThread (2) */
    case 152: return  4;  /* KeSuspendThread (1) */
    case 155: return  4;  /* KeTestAlertThread (1) */
    case 162: return  0;  /* KiBugCheckData (void/data) */
    case 163: return  4;  /* KiUnlockDispatcherDatabase (1) */

    /* Mm */
    case 174: return  4;  /* MmIsAddressValid (1) */
    case 374: return  8;  /* MmDbgAllocateMemory (2) */
    case 375: return  8;  /* MmDbgFreeMemory (2) */
    case 376: return  0;  /* MmDbgQueryAvailablePages (void) */
    case 377: return  8;  /* MmDbgReleaseAddress (2) */
    case 378: return  8;  /* MmDbgWriteCheck (2) */

    /* Nt */
    case 201: return 12;  /* NtOpenDirectoryObject (3) */
    case 208: return 28;  /* NtQueryDirectoryObject (7) */
    case 209: return 16;  /* NtQueryEvent (4) */
    case 212: return 20;  /* NtQueryIoCompletion (5) */
    case 213: return 20;  /* NtQueryMutant (5) */
    case 214: return 20;  /* NtQuerySemaphore (5) */
    case 216: return 20;  /* NtQueryTimer (5) */

    /* Ob */
    case 239: return 28;  /* ObCreateObject (7) */
    case 241: return 24;  /* ObInsertObject (6) */
    case 242: return  4;  /* ObMakeTemporaryObject (1) */
    case 244: return 20;  /* ObOpenObjectByPointer (5) */
    case 248: return  4;  /* ObReferenceObjectByPointer (1) */

    /* Ps */
    case 254: return 28;  /* PsCreateSystemThread (7) */
    case 256: return  4;  /* PsQueryStatistics (1) */
    case 257: return  8;  /* PsSetCreateThreadNotifyRoutine (2) */

    /* Rtl */
    case 281: return 12;  /* RtlExtendedIntegerMultiply (3) */
    case 282: return 16;  /* RtlExtendedLargeIntegerDivide (4) */
    case 283: return 16;  /* RtlExtendedMagicDivide (4) */
    case 303: return  4;  /* RtlRaiseStatus (1) */
    case 361: return  0;  /* RtlSnprintf - __cdecl, caller cleans */
    case 362: return  0;  /* RtlSprintf - __cdecl, caller cleans */
    case 363: return  0;  /* RtlVsnprintf - __cdecl, caller cleans */
    case 364: return  0;  /* RtlVsprintf - __cdecl, caller cleans */

    /* Port I/O */
    case 329: return 12;  /* READ_PORT_BUFFER_UCHAR (3) */
    case 330: return 12;  /* READ_PORT_BUFFER_USHORT (3) */
    case 331: return 12;  /* READ_PORT_BUFFER_ULONG (3) */
    case 332: return 12;  /* WRITE_PORT_BUFFER_UCHAR (3) */

    /* Not 0: a genuine zero-argument function and an ordinal nobody has
     * written down are both "pop nothing", but only one of them is a
     * problem, and the warning below could not tell them apart -- it
     * accused FscGetCacheSize, which really does take no arguments. */
    default:  return -1;  /* DATA exports or truly unknown */
    }
}

static bridge_func_t bridge_for_ordinal(ULONG ordinal)
{
    switch (ordinal) {
    /* Threading */
    case 255: return bridge_PsCreateSystemThreadEx;
    case 258: return bridge_PsTerminateSystemThread;

    /* File/Handle */
    case 187: return bridge_NtClose;
    case 190: return bridge_NtCreateFile;
    case 279: return bridge_RtlEqualString;
    case 289: return bridge_RtlInitAnsiString;
    case 195: return bridge_NtDeleteFile;
    case 196: return bridge_NtDeviceIoControlFile;
    case 198: return bridge_NtFlushBuffersFile;
    case 200: return bridge_NtFsControlFile;
    case 202: return bridge_NtOpenFile;
    case 203: return bridge_NtOpenSymbolicLinkObject;
    case 207: return bridge_NtQueryDirectoryFile;
    case 210: return bridge_NtQueryFullAttributesFile;
    case 211: return bridge_NtQueryInformationFile;
    case 218: return bridge_NtQueryVolumeInformationFile;
    case 219: return bridge_NtReadFile;
    case 312: return bridge_RtlUnwind;
    case 327: return bridge_XeLoadSection;
    case 328: return bridge_XeUnloadSection;
    case 226: return bridge_NtSetInformationFile;
    case 236: return bridge_NtWriteFile;

    /* Memory - contiguous */
    case 165: return bridge_MmAllocateContiguousMemory;
    case 166: return bridge_MmAllocateContiguousMemoryEx;
    case 171: return bridge_MmFreeContiguousMemory;
    case 173: return bridge_MmGetPhysicalAddress;
    case 182: return bridge_MmSetAddressProtect;
    case 181: return bridge_MmQueryStatistics;

    /* Memory - virtual */
    case 184: return bridge_NtAllocateVirtualMemory;
    case 199: return bridge_NtFreeVirtualMemory;
    case 215: return bridge_NtQuerySymbolicLinkObject;
    case 217: return bridge_NtQueryVirtualMemory;

    /* Pool */
    case  14: return bridge_ExAllocatePool;
    case  15: return bridge_ExAllocatePoolWithTag;
    case  23: return bridge_ExQueryPoolBlockSize;
    case 268: return bridge_RtlCompareMemory;
    case 269: return bridge_RtlCompareMemoryUlong;
    case  35: return bridge_FscGetCacheSize;
    case  37: return bridge_FscSetCacheSize;
    case  24: return bridge_ExQueryNonVolatileSetting;

    /* IRQL */
    case 160: return bridge_KfRaiseIrql;
    case 161: return bridge_KfLowerIrql;
    case 129: return bridge_KeRaiseIrqlToDpcLevel;

    /* Critical sections */
    case 291: return bridge_RtlInitializeCriticalSection;
    /* Wreckless asks for the AV pack during D3D device creation; unbridged it
     * read 0, which is "no pack connected". Writes one ULONG through a guest
     * pointer it is given and nothing else, and XBOX_TO_NATIVE turns a guest
     * NULL into a host NULL so xbox_AvSendTVEncoderOption's own !Result guard
     * still fires. */
    case   2: return bridge_AvSendTVEncoderOption;
    /* Reads a LARGE_INTEGER and fills a TIME_FIELDS, both at caller-supplied
     * guest addresses -- the case the NOT ROUTED note below names as fine. */
    case 305: return bridge_RtlTimeToTimeFields;
    case 277: return bridge_RtlEnterCriticalSection;
    case 294: return bridge_RtlLeaveCriticalSection;

    /* Timing */
    case 126: return bridge_KeQueryPerformanceCounter;
    case 127: return bridge_KeQueryPerformanceFrequency;
    case 128: return bridge_KeQuerySystemTime;
    case 149: return bridge_KeSetTimer;
    case 150: return bridge_KeSetTimerEx;

    /* DPC / Timer init */
    case 107: return bridge_KeInitializeDpc;
    case 119: return bridge_KeInsertQueueDpc;
    case 137: return bridge_KeRemoveQueueDpc;
    case 153: return bridge_KeSynchronizeExecution;
    case 113: return bridge_KeInitializeTimerEx;

    /* NV2A interrupt plumbing */
    case  44: return bridge_HalGetInterruptVector;
    case  98: return bridge_KeConnectInterrupt;
    case 109: return bridge_KeInitializeInterrupt;
    case  47: return bridge_HalRegisterShutdownNotification;
    case 168: return bridge_MmClaimGpuInstanceMemory;

    /* Synchronization */
    case 189: return bridge_NtCreateEvent;
    case 145: return bridge_KeSetEvent;
    case 159: return bridge_KeWaitForSingleObject;
    case  99: return bridge_KeDelayExecutionThread;
    case 179: return bridge_MmQueryAddressProtect;
    case 232: return bridge_NtUserIoApcDispatcher;
    case  95: return bridge_KeBugCheck;
    case  96: return bridge_KeBugCheckEx;
    case 186: return bridge_NtClearEvent;
    case 205: return bridge_NtPulseEvent;
    case 225: return bridge_NtSetEvent;
    case 233: return bridge_NtWaitForSingleObject;
    case 234: return bridge_NtWaitForSingleObjectEx;
    case 235: return bridge_NtWaitForMultipleObjectsEx;
    case 238: return bridge_NtYieldExecution;

    /* Hardware */
    case   9: return bridge_HalReadSMCTrayState;
    case  49: return bridge_HalReturnToFirmware;

    /* Display */
    case   3: return bridge_AvSetDisplayMode;

    /* I/O */
    case  66: return bridge_IoCreateFile;
    case  65: return bridge_IoCreateDevice;
    case  67: return bridge_IoCreateSymbolicLink;
    case 188: return bridge_NtCreateDirectoryObject;
    case 246: return bridge_ObReferenceObjectByHandle;

    /* Memory - I/O mapping */
    case 177: return bridge_MmMapIoSpace;
    case 178: return bridge_MmPersistContiguousMemory;

    /* RTL */
    case 301: return bridge_RtlNtStatusToDosError;
    case 302: return bridge_RtlRaiseException;

    /* Section B: per-ordinal bridges (261-321), defined in the splice above. */
    case 261: return bridge_RtlAppendStringToString;
    case 262: return bridge_RtlAppendUnicodeStringToString;
    case 263: return bridge_RtlAppendUnicodeToString;
    case 264: return bridge_RtlAssert;
    case 265: return bridge_RtlCaptureContext;
    case 266: return bridge_RtlCaptureStackBackTrace;
    case 267: return bridge_RtlCharToInteger;
    case 270: return bridge_RtlCompareString;
    case 271: return bridge_RtlCompareUnicodeString;
    case 272: return bridge_RtlCopyString;
    case 273: return bridge_RtlCopyUnicodeString;
    case 274: return bridge_RtlCreateUnicodeString;
    case 275: return bridge_RtlDowncaseUnicodeChar;
    case 276: return bridge_RtlDowncaseUnicodeString;
    case 278: return bridge_RtlEnterCriticalSectionAndRegion;
    case 280: return bridge_RtlEqualUnicodeString;
    case 284: return bridge_RtlFillMemory;
    case 287: return bridge_RtlFreeUnicodeString;
    case 288: return bridge_RtlGetCallersAddress;
    case 292: return bridge_RtlIntegerToChar;
    case 293: return bridge_RtlIntegerToUnicodeString;
    case 295: return bridge_RtlLeaveCriticalSectionAndRegion;
    case 296: return bridge_RtlLowerChar;
    case 297: return bridge_RtlMapGenericMask;
    case 298: return bridge_RtlMoveMemory;
    case 299: return bridge_RtlMultiByteToUnicodeN;
    case 300: return bridge_RtlMultiByteToUnicodeSize;
    case 306: return bridge_RtlTryEnterCriticalSection;
    case 307: return bridge_RtlUlongByteSwap;
    case 309: return bridge_RtlUnicodeStringToInteger;
    case 310: return bridge_RtlUnicodeToMultiByteN;
    case 311: return bridge_RtlUnicodeToMultiByteSize;
    case 313: return bridge_RtlUpcaseUnicodeChar;
    case 314: return bridge_RtlUpcaseUnicodeString;
    case 315: return bridge_RtlUpcaseUnicodeToMultiByteN;
    case 316: return bridge_RtlUpperChar;
    case 317: return bridge_RtlUpperString;
    case 318: return bridge_RtlUshortByteSwap;
    case 319: return bridge_RtlWalkFrameChain;
    case 320: return bridge_RtlZeroMemory;
    case 321: return bridge_XboxEEPROMKey;


    /* Routed. The XcRC4 pair was turned OFF mid-bisect and never turned back
     * on. Both pass the memory-model bar: a guest RC4_CONTEXT and a guest data
     * buffer, every access translated through XBOX_TO_NATIVE, no allocation
     * and no host pointer returned. Unrouted, savegame/EEPROM code that used
     * RC4 silently did nothing. */
    case 338: return bridge_XcRC4Key;
    case 339: return bridge_XcRC4Crypt;

    /* Routed. The lesson of the block that used to sit here was that an
     * xbox_* existence does not make a wrapper mechanical: each candidate has
     * to be checked for which side owns the allocation and whether an
     * out-pointer must carry a guest VA. IoCreateDevice was fixed by
     * allocating the device object in guest memory; ExFreePool below answers
     * through the guest heap; MmUnmapIoSpace/IoDeleteDevice do the same.
     *
     * The three beside them were parked, never broken: AvGetSavedDataAddress
     * returns a ULONG value, KeCancelTimer takes a guest KTIMER through
     * XBOX_TO_NATIVE, KeDisconnectInterrupt takes a guest KINTERRUPT the same
     * way. None of them allocates, frees, or hands back a host pointer. */
    case   1: return bridge_AvGetSavedDataAddress;
    case  17: return bridge_ExFreePool;
    case  97: return bridge_KeCancelTimer;
    case 100: return bridge_KeDisconnectInterrupt;
    /* Routed: thread base priority, queried and set. Neither allocates,
     * frees, nor returns a pointer -- each takes a thread handle and a
     * LONG. Half-Life 2 calls both while starting its worker threads,
     * and unbridged they returned 0, so every thread read its own base
     * priority as 0 and any priority the title set was discarded. */
    case 124: return bridge_KeQueryBasePriorityThread;
    case 143: return bridge_KeSetBasePriorityThread;
    /* Routed. Both clear the memory-model bar above: neither allocates,
     * frees, nor hands back a host pointer. KeStallExecutionProcessor takes a
     * microsecond count and busy-waits -- no pointers at all.
     * MmLockUnlockBufferPages takes (BaseAddress, Length, UnlockPages) and
     * pins physical pages, which is a no-op on the host; XBOX_TO_NATIVE is the
     * correct marshalling for its one address argument, and it writes nothing
     * through it.
     *
     * Half-Life 2 calls both during C++ static initialisation. Unbridged they
     * returned 0 without stalling or locking anything -- harmless in isolation,
     * but they are exactly the kind of silent no-op that makes a later failure
     * unattributable. */
    case 151: return bridge_KeStallExecutionProcessor;
    case 175: return bridge_MmLockUnlockBufferPages;
    /* Routed, both checked against the memory-model bar above.
     *
     * MmQueryAllocationSize now answers from the guest heap's block table
     * instead of the host's VirtualQuery, so nothing crosses the two worlds.
     *
     * NtCreateMutant creates a host mutex and hands it back through
     * bridge_write_handle, which is a guest token -- the same shape as
     * NtCreateEvent, which has been routed all along. It allocates no guest
     * memory and returns no host pointer.
     *
     * The Xbox Dashboard needs the mutant: its audio thread creates one during
     * the first tick, and unbridged the call returned STATUS_SUCCESS without
     * writing a handle, so the main thread waited on five events that nothing
     * would ever signal. */
    case 180: return bridge_MmQueryAllocationSize;
    case 192: return bridge_NtCreateMutant;
    case 221: return bridge_NtReleaseMutant;
    /* Routed. Checked against the memory-model warning above rather than
     * assumed mechanical: NtResumeThread takes a handle token and writes a
     * 4-byte suspend count through an optional out-parameter. Guest ULONG and
     * host ULONG are both 4 bytes, XBOX_TO_NATIVE already maps NULL to NULL,
     * and xbox_NtResumeThread checks the pointer before writing. Nothing
     * allocates, frees, or hands back a host pointer -- which is what
     * disqualified IoCreateDevice and ExFreePool.
     *
     * Halo 2276 calls this immediately before its first camera frustum build;
     * unbridged it returned 0 (STATUS_SUCCESS) without resuming anything, so a
     * thread the title had created suspended never started. */
    case 224: return bridge_NtResumeThread;
    case 231: return bridge_NtSuspendThread;
    /* Routed. ObfDereferenceObject is the fastcall partner of 251 (see its
     * wrapper) and only touches the object's reference count; PhyGetLinkState
     * reports link-up and PhyInitialize is a successful no-op. None of the
     * three allocates, frees, or hands back a host pointer; PhyGetLinkState is
     * what titles poll for Ethernet presence before selecting their network
     * path. */
    case 250: return bridge_ObfDereferenceObject;
    case 252: return bridge_PhyGetLinkState;
    case 253: return bridge_PhyInitialize;
    /* Routed. The memory-model note above already names this group as the
     * safe kind: each one reads or writes bytes at an address the caller
     * supplied, and none allocates, frees, or hands back a host pointer.
     *
     * Unbridged they returned 0 without hashing anything, which is invisible
     * until something checks a digest. The Xbox Dashboard verifies each XIP
     * archive it loads against a 20-byte digest in its own table
     * (sub_00034924) and calls HalReturnToFirmware(4) when the compare fails
     * -- so a no-op SHA does not corrupt anything, it reboots the console. */
    case 335: return bridge_XcSHAInit;
    case 336: return bridge_XcSHAUpdate;
    case 337: return bridge_XcSHAFinal;
    case 340: return bridge_XcHMAC;
    case 346: return bridge_XcDESKeyParity;

    /* Routed. Each of these was checked against the memory-model bar
     * described above before being added: reads or writes only happen at
     * caller-supplied guest addresses, and nothing allocates, frees, or hands
     * back a host pointer. Two of them (MmUnmapIoSpace, IoDeleteDevice) free
     * guest memory, so they deliberately answer through the guest heap rather
     * than calling the xbox_* host-heap version -- see the wrappers. */
    case  29: return bridge_ExSaveNonVolatileSetting;
    case  38: return bridge_HalClearSoftwareInterrupt;
    case  45: return bridge_HalReadSMBusValue;
    case  46: return bridge_HalReadWritePCISpace;
    case  48: return bridge_HalRequestSoftwareInterrupt;
    case  50: return bridge_HalWriteSMBusValue;
    case  68: return bridge_IoDeleteDevice;
    case  93: return bridge_KeAlertThread;
    case 125: return bridge_KeQueryInterruptTime;
    case 139: return bridge_KeRestoreFloatingPointState;
    case 142: return bridge_KeSaveFloatingPointState;
    case 158: return bridge_KeWaitForMultipleObjects;
    case 183: return bridge_MmUnmapIoSpace;
    case 193: return bridge_NtCreateSemaphore;
    case 222: return bridge_NtReleaseSemaphore;
    case 228: return bridge_NtSetSystemTime;
    case 247: return bridge_ObReferenceObjectByName;
    case 251: return bridge_ObfReferenceObject;
    case 290: return bridge_RtlInitUnicodeString;
    case 304: return bridge_RtlTimeFieldsToTime;

    /* Routed. The next batch is every remaining xbox_* implementation that
     * clears the memory-model bar, split by category:
     *
     *  - HAL/AV/port-I/O and the I/O Manager stubs all take or produce value
     *    arguments and caller-supplied guest structures; none of them returns
     *    a pointer the title dereferences. IofCallDriver/IofCompleteRequest
     *    are __fastcall (ns in ecx/edx).
     *  - The Xc* entries are documented stubs (no Xbox Live, no on-console key
     *    derivation); pointers are translated but never dereferenced.
     *  - MmAllocateSystemMemory/MmCreateKernelStack answer through the guest
     *    heap rather than VirtualAlloc so the title sees a 32-bit guest VA;
     *    their frees pair with them.
     *  - NtDuplicateObject dups a real native handle and hands it back as a
     *    fresh guest token; RtlRip logs guest strings; the ANSI<->Unicode
     *    conversion bridges do the whole conversion in guest memory (their
     *    xbox_* versions write host pointers into 4-byte guest slots).
     */
    case   4: return bridge_AvSetSavedDataAddress;
    case   5: return bridge_DbgBreakPoint;
    case  39: return bridge_HalDisableSystemInterrupt;
    case 360: return bridge_HalInitiateShutdown;
    case 358: return bridge_HalIsResetOrShutdownPending;
    case 333: return bridge_WRITE_PORT_BUFFER_USHORT;
    case 334: return bridge_WRITE_PORT_BUFFER_ULONG;

    case  61: return bridge_IoBuildDeviceIoControlRequest;
    case  62: return bridge_IoBuildSynchronousFsdRequest;
    case  69: return bridge_IoDeleteSymbolicLink;
    case  73: return bridge_IoInitializeIrp;
    case  74: return bridge_IoInvalidDeviceRequest;
    case  79: return bridge_IoSetIoCompletion;
    case  81: return bridge_IoStartNextPacket;
    case  82: return bridge_IoStartNextPacketByKey;
    case  83: return bridge_IoStartPacket;
    case  84: return bridge_IoSynchronousDeviceIoControlRequest;
    case  85: return bridge_IoSynchronousFsdRequest;
    case  86: return bridge_IofCallDriver;
    case  87: return bridge_IofCompleteRequest;
    case 359: return bridge_IoMarkIrpMustComplete;

    case 176: return bridge_MmLockUnlockPhysicalPage;
    /* Allocator and free together: both answer from the guest heap, and the
     * allocator page-aligns and zeroes because that is what the console's
     * page allocator returns and callers assume it. */
    case 167: return bridge_MmAllocateSystemMemory;
    case 172: return bridge_MmFreeSystemMemory;
    case 169: return bridge_MmCreateKernelStack;
    case 170: return bridge_MmDeleteKernelStack;

    case 341: return bridge_XcPKEncPublic;
    case 342: return bridge_XcPKDecPrivate;
    case 343: return bridge_XcPKGetKeyLen;
    case 344: return bridge_XcVerifyPKCS1Signature;
    case 345: return bridge_XcModExp;
    case 347: return bridge_XcKeyTable;
    case 348: return bridge_XcBlockCrypt;
    case 349: return bridge_XcBlockCryptCBC;
    case 350: return bridge_XcCryptService;
    case 351: return bridge_XcUpdateCrypto;

    case 352: return bridge_RtlRip;
    case 260: return bridge_RtlAnsiStringToUnicodeString;
    case 308: return bridge_RtlUnicodeStringToAnsiString;
    case 197: return bridge_NtDuplicateObject;

    /* Data exports */
    case 102: return bridge_MmGlobalData;
    case 240: return bridge_ObDirectoryObjectType;
    case 245: return bridge_ObpObjectHandleTable;
    case 249: return bridge_ObSymbolicLinkObjectType;

    /* Dbg */
    case   6: return bridge_DbgBreakPointWithStatus;
    case   7: return bridge_DbgLoadImageSymbols;
    case   8: return bridge_DbgPrint;
    case  10: return bridge_DbgPrompt;
    case  11: return bridge_DbgUnLoadImageSymbols;

    /* Ex */
    case  12: return bridge_ExAcquireReadWriteLockExclusive;
    case  13: return bridge_ExAcquireReadWriteLockShared;
    case  18: return bridge_ExInitializeReadWriteLock;
    case  19: return bridge_ExInterlockedAddLargeInteger;
    case  20: return bridge_ExInterlockedAddLargeStatistic;
    case  21: return bridge_ExInterlockedCompareExchange64;
    case  25: return bridge_ExReadWriteRefurbInfo;
    case  26: return bridge_ExRaiseException;
    case  27: return bridge_ExRaiseStatus;
    case  28: return bridge_ExReleaseReadWriteLock;

    /* ExfInterlocked */
    case  32: return bridge_ExfInterlockedInsertHeadList;
    case  33: return bridge_ExfInterlockedInsertTailList;
    case  34: return bridge_ExfInterlockedRemoveHeadList;

    /* Fsc */
    case  36: return bridge_FscInvalidateIdleBlocks;

    /* Hal */
    case  43: return bridge_HalEnableSystemInterrupt;
    case 365: return bridge_HalEnableSecureTrayEject;
    case 366: return bridge_HalWriteSMCScratchRegister;

    /* Interlocked */
    case  51: return bridge_InterlockedCompareExchange;
    case  52: return bridge_InterlockedDecrement;
    case  53: return bridge_InterlockedIncrement;
    case  54: return bridge_InterlockedExchange;
    case  55: return bridge_InterlockedExchangeAdd;
    case  56: return bridge_InterlockedFlushSList;
    case  57: return bridge_InterlockedPopEntrySList;
    case  58: return bridge_InterlockedPushEntrySList;

    /* Io */
    case  59: return bridge_IoAllocateIrp;
    case  60: return bridge_IoBuildAsynchronousFsdRequest;
    case  63: return bridge_IoCheckShareAccess;
    case  72: return bridge_IoFreeIrp;
    case  75: return bridge_IoQueryFileInformation;
    case  76: return bridge_IoQueryVolumeInformation;
    case  77: return bridge_IoQueueThreadIrp;
    case  78: return bridge_IoRemoveShareAccess;
    case  80: return bridge_IoSetShareAccess;
    case  90: return bridge_IoDismountVolume;
    case  91: return bridge_IoDismountVolumeByName;

    /* Kd */
    case  88: return bridge_KdDebuggerEnabled;
    case  89: return bridge_KdDebuggerNotPresent;

    /* Ke (new) */
    case  92: return bridge_KeAlertResumeThread;
    case  94: return bridge_KeBoostPriorityThread;
    case 101: return bridge_KeEnterCriticalRegion;
    case 103: return bridge_KeGetCurrentIrql;
    case 104: return bridge_KeGetCurrentThread;
    case 105: return bridge_KeInitializeApc;
    case 106: return bridge_KeInitializeDeviceQueue;
    case 108: return bridge_KeInitializeEvent;
    case 110: return bridge_KeInitializeMutant;
    case 111: return bridge_KeInitializeQueue;
    case 112: return bridge_KeInitializeSemaphore;
    case 114: return bridge_KeInsertByKeyDeviceQueue;
    case 115: return bridge_KeInsertDeviceQueue;
    case 116: return bridge_KeInsertHeadQueue;
    case 117: return bridge_KeInsertQueue;
    case 118: return bridge_KeInsertQueueApc;
    case 121: return bridge_KeIsExecutingDpc;
    case 122: return bridge_KeLeaveCriticalRegion;
    case 123: return bridge_KePulseEvent;
    case 130: return bridge_KeRaiseIrqlToSynchLevel;
    case 131: return bridge_KeReleaseMutant;
    case 132: return bridge_KeReleaseSemaphore;
    case 133: return bridge_KeRemoveByKeyDeviceQueue;
    case 134: return bridge_KeRemoveDeviceQueue;
    case 135: return bridge_KeRemoveEntryDeviceQueue;
    case 136: return bridge_KeRemoveQueue;
    case 138: return bridge_KeResetEvent;
    case 140: return bridge_KeResumeThread;
    case 141: return bridge_KeRundownQueue;
    case 144: return bridge_KeSetDisableBoostThread;
    case 146: return bridge_KeSetEventBoostPriority;
    case 147: return bridge_KeSetPriorityProcess;
    case 148: return bridge_KeSetPriorityThread;
    case 152: return bridge_KeSuspendThread;
    case 155: return bridge_KeTestAlertThread;
    case 162: return bridge_KiBugCheckData;
    case 163: return bridge_KiUnlockDispatcherDatabase;

    /* Mm */
    case 174: return bridge_MmIsAddressValid;
    case 374: return bridge_MmDbgAllocateMemory;
    case 375: return bridge_MmDbgFreeMemory;
    case 376: return bridge_MmDbgQueryAvailablePages;
    case 377: return bridge_MmDbgReleaseAddress;
    case 378: return bridge_MmDbgWriteCheck;

    /* Nt */
    case 185: return bridge_NtCancelTimer;
    case 191: return bridge_NtCreateIoCompletion;
    case 194: return bridge_NtCreateTimer;
    case 201: return bridge_NtOpenDirectoryObject;
    case 204: return bridge_NtProtectVirtualMemory;
    case 206: return bridge_NtQueueApcThread;
    case 208: return bridge_NtQueryDirectoryObject;
    case 209: return bridge_NtQueryEvent;
    case 212: return bridge_NtQueryIoCompletion;
    case 213: return bridge_NtQueryMutant;
    case 214: return bridge_NtQuerySemaphore;
    case 216: return bridge_NtQueryTimer;
    case 220: return bridge_NtReadFileScatter;
    case 223: return bridge_NtRemoveIoCompletion;
    case 227: return bridge_NtSetIoCompletion;
    case 229: return bridge_NtSetTimerEx;
    case 230: return bridge_NtSignalAndWaitForSingleObjectEx;
    case 237: return bridge_NtWriteFileGather;

    /* Ob */
    case 239: return bridge_ObCreateObject;
    case 241: return bridge_ObInsertObject;
    case 242: return bridge_ObMakeTemporaryObject;
    case 243: return bridge_ObOpenObjectByName;
    case 244: return bridge_ObOpenObjectByPointer;
    case 248: return bridge_ObReferenceObjectByPointer;

    /* Ps */
    case 254: return bridge_PsCreateSystemThread;
    case 256: return bridge_PsQueryStatistics;
    case 257: return bridge_PsSetCreateThreadNotifyRoutine;

    /* Rtl */
    case 281: return bridge_RtlExtendedIntegerMultiply;
    case 282: return bridge_RtlExtendedLargeIntegerDivide;
    case 283: return bridge_RtlExtendedMagicDivide;
    case 285: return bridge_RtlFillMemoryUlong;
    case 286: return bridge_RtlFreeAnsiString;
    case 303: return bridge_RtlRaiseStatus;
    case 361: return bridge_RtlSnprintf;
    case 362: return bridge_RtlSprintf;
    case 363: return bridge_RtlVsnprintf;
    case 364: return bridge_RtlVsprintf;

    /* Port I/O */
    case 329: return bridge_READ_PORT_BUFFER_UCHAR;
    case 330: return bridge_READ_PORT_BUFFER_USHORT;
    case 331: return bridge_READ_PORT_BUFFER_ULONG;
    case 332: return bridge_WRITE_PORT_BUFFER_UCHAR;

    default:  return NULL;
    }
}

/* ── Per-slot bridge functions (resolved at init) ────────── */

static bridge_func_t g_slot_bridges[XBOX_KERNEL_THUNK_TABLE_SIZE];
static int g_slot_arg_bytes[XBOX_KERNEL_THUNK_TABLE_SIZE];
static uint8_t g_slot_arg_unknown[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* Xbox VA to sample around each bridge call; 0 = off. See dispatch. */
uint32_t g_kernel_watch_va = 0;

/* Arm the watch from the environment.
 *
 * The facility existed but nothing set it, so it was unreachable.
 * RECOMP_KERNEL_WATCH=<guest addr> samples that dword either side of every
 * bridge call and names the ordinal that changed it -- which is the one fact
 * a hardware watchpoint cannot give, because a bridge corrupting Xbox memory
 * faults inside ntdll with no recompiled frame to blame.
 *
 * A change seen between the previous call's "after" and this call's "before"
 * is guest code, not a bridge, which is just as useful to know. */
static void kernel_watch_arm_once(void)
{
    static int done;
    const char *env;
    if (done)
        return;
    done = 1;
    env = recomp_env(RENV_KERNEL_WATCH);
    if (env)
        g_kernel_watch_va = (uint32_t)strtoul(env, NULL, 0);
}

/* RECOMP_TRACE=kwait=<file>: where the title's threads sit in the kernel.
 *
 * The frametime sampler says a thread is blocked, not on what. This times
 * every bridge call on the wall clock and sums it by thread, ordinal and
 * guest call site; once a second the sites that took a millisecond or more
 * are written out as a block ("K <t_ms>" then one row each), so a load or
 * any other stretch of the run can be cut out by time and ranked. A call of
 * KW_LONG_MS or more also gets a line of its own with its first five stack
 * arguments: a wait's object and timeout pointer, a delay's interval. */
#define KW_SITES   512
#define KW_THREADS 16
#define KW_LONG_MS 20
typedef struct {
    uint32_t caller;
    uint16_t ordinal;
    uint8_t  thread;
    uint8_t  used;
    uint32_t n;
    uint64_t tot_ns, max_ns;
} KwSite;
static int s_kw_on = -1;
static FILE *s_kw_out;
static CRITICAL_SECTION s_kw_lock;
static KwSite s_kw[KW_SITES];
static DWORD s_kw_tid[KW_THREADS];
static uint64_t s_kw_t0, s_kw_last, s_kw_all_from, s_kw_all_to;
static RECOMP_TLS int t_kw_thread = -1;

static int kw_on(void)
{
    if (s_kw_on < 0) {
        const char *f = recomp_env(RENV_KWAIT_TRACE);
        if (f && *f && strcmp(f, "0")) {
            InitializeCriticalSection(&s_kw_lock);
            s_kw_out = fopen(strcmp(f, "1") ? f : "kwait.txt", "w");
            s_kw_t0 = s_kw_last = xbox_HostNowNs();
            f = recomp_env(RENV_KWAIT_ALL);
            if (f) {
                char *e;
                s_kw_all_from = strtoull(f, &e, 10) * 1000000ull;
                s_kw_all_to = (*e == '-' ? strtoull(e + 1, NULL, 10) : 0) * 1000000ull;
            }
        }
        s_kw_on = s_kw_out != NULL;
    }
    return s_kw_on;
}

static void kw_flush(uint64_t now)
{
    int i;
    fprintf(s_kw_out, "K %.0f\n", (now - s_kw_t0) / 1e6);
    for (i = 0; i < KW_SITES; i++) {
        KwSite *k = &s_kw[i];
        if (k->used && k->tot_ns >= 1000000ull)
            fprintf(s_kw_out, "  t%u ord %3u site 0x%08X n %u tot %.1f max %.1f\n",
                    k->thread, k->ordinal, k->caller, k->n,
                    k->tot_ns / 1e6, k->max_ns / 1e6);
        k->n = 0;
        k->tot_ns = k->max_ns = 0;
    }
    fflush(s_kw_out);
    s_kw_last = now;
}

static void kw_record(unsigned ordinal, uint32_t caller, const uint32_t *args,
                      uint64_t t0, uint64_t t1)
{
    uint64_t d = t1 - t0;
    unsigned h;
    int i, th = t_kw_thread;

    EnterCriticalSection(&s_kw_lock);
    if (th < 0) {
        DWORD me = GetCurrentThreadId();
        for (i = 0; i < KW_THREADS && s_kw_tid[i] && s_kw_tid[i] != me; i++)
            ;
        th = i < KW_THREADS ? i : KW_THREADS - 1;
        if (!s_kw_tid[th]) {
            s_kw_tid[th] = me;
            fprintf(s_kw_out, "T t%d tid %lu first ordinal %u site 0x%08X\n",
                    th, (unsigned long)me, ordinal, caller);
        }
        t_kw_thread = th;
    }
    if (t0 - s_kw_t0 >= s_kw_all_from && t0 - s_kw_t0 < s_kw_all_to)
        fprintf(s_kw_out, "C %.3f t%d ord %u site 0x%08X %.3f ms args"
                " %08X %08X %08X %08X %08X ret %08X\n", (t0 - s_kw_t0) / 1e6, th,
                ordinal, caller, d / 1e6, args[0], args[1], args[2], args[3],
                args[4], g_eax);
    else if (d >= KW_LONG_MS * 1000000ull)
        fprintf(s_kw_out, "L %.1f t%d ord %u site 0x%08X %.1f ms args"
                " %08X %08X %08X %08X %08X\n", (t0 - s_kw_t0) / 1e6, th,
                ordinal, caller, d / 1e6, args[0], args[1], args[2], args[3],
                args[4]);
    h = (caller * 2654435761u ^ ordinal * 40503u ^ (unsigned)th * 97u) % KW_SITES;
    for (i = 0; i < KW_SITES; i++, h = (h + 1) % KW_SITES) {
        KwSite *k = &s_kw[h];
        if (!k->used) {
            k->used = 1; k->caller = caller;
            k->ordinal = (uint16_t)ordinal; k->thread = (uint8_t)th;
        }
        if (k->caller == caller && k->ordinal == ordinal && k->thread == th) {
            k->n++;
            k->tot_ns += d;
            if (d > k->max_ns)
                k->max_ns = d;
            break;
        }
    }
    if (t1 - s_kw_last >= 1000000000ull)
        kw_flush(t1);
    LeaveCriticalSection(&s_kw_lock);
}

/* The timeline's name for a blocking ordinal (xbox_WakeOrdinalBlocks). */
static const char *tl_wait_name(unsigned ordinal)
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
    default:  return "kernel call";
    }
}

/* Current dispatching slot */
static RECOMP_TLS int g_kernel_dispatch_slot = -1;

static void kernel_thunk_dispatch_body(int slot);

/* cpu=one (kernel_cpu.c): the call's entry and return are the owner's safe
 * points, and a call that may block gives the CPU up for its length. The
 * slot is read once, before the release: the release may run interrupt
 * routines and DPCs here, and their own kernel calls set it again
 * (rtaranu 847b2963; tests/kernel_thunk_reentry). Off, the body alone. */
static void kernel_thunk_dispatch(void)
{
    int slot = g_kernel_dispatch_slot;
    int held;

    if (!xbox_CpuOne()) {
        kernel_thunk_dispatch_body(slot);
        return;
    }
    held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL,
                           slot >= 0 && slot < XBOX_KERNEL_THUNK_TABLE_SIZE
                           ? g_slot_ordinals[slot] : 0);
    kernel_thunk_dispatch_body(slot);
    if (held)
        xbox_CpuAcquire();
}

static void kernel_thunk_dispatch_body(int slot)
{
    bridge_func_t bridge;
    ULONG ordinal;

    /* A kernel call is the gate holder's safe point: an interrupt posted
     * while it held the gate runs here, before the bridge reads its
     * arguments or takes any lock (xbox_IrqPost). After the slot is read,
     * since a kernel call in the routine sets it again. */
    xbox_IrqSafePoint();
    /* RECOMP_DEBUG=crash_test, once armed: fault or hang here. */
    if (g_xbox_crash_test)
        xbox_crash_test_fire();

    if (slot < 0 || slot >= XBOX_KERNEL_THUNK_TABLE_SIZE) {
        fprintf(stderr, "  [KERNEL] bad slot %d\n", slot);
        g_eax = 0;
        g_esp += 4;  /* pop dummy return address */
        return;
    }

    ordinal = g_slot_ordinals[slot];
    bridge = g_slot_bridges[slot];

    g_kernel_call_count++;
    if (ordinal < XBOX_KERNEL_THUNK_TABLE_SIZE)
        g_ordinal_calls[ordinal]++;
    /* Where the console could switch threads (kernel_wake.h). */
    if (xbox_WakeOrdinalBlocks(ordinal))
        xbox_WakeBlockingCall();
    if (xbox_ProfOn())
        xbox_ProfKernelCall(ordinal);

    if (KERNEL_LOG_ON()) {
        /* The guest return address sits at the top of the guest stack: the
         * caller pushed it before dispatching here. Logging it turns "some
         * function is calling this" into "this call site is", which is the
         * difference between guessing and knowing when a title recurses. */
        fprintf(stderr,
                "  [KERNEL] #%llu: ordinal %u (slot %d) esp=0x%08X ret=0x%08X\n",
                (unsigned long long)g_kernel_call_count, ordinal, slot, g_esp,
                g_esp ? BRIDGE_MEM32(g_esp) : 0);
        fflush(stderr);
    }

    {
        static DWORD last_summary_tick = 0;
        DWORD now = GetTickCount();
        if (last_summary_tick == 0) last_summary_tick = now;
        if (now - last_summary_tick >= 2000 && g_kernel_call_count > 200) {
            fprintf(stderr, "  [KERNEL] summary: %llu total calls, latest ordinal %u (slot %d) esp=0x%08X\n",
                    (unsigned long long)g_kernel_call_count, ordinal, slot, g_esp);
#if !defined(_WIN32)
            /* guest_cpus=token (kernel_thread.c): how often the holder was
             * made to hand over, and how long a thread that should have run
             * at once waited (vyanhursky/xboxrecomp dc00f70). */
            if (guest_turn_joined()) {
                uint64_t handoffs, kicks;
                guest_turn_counts(&handoffs, &kicks);
                fprintf(stderr, "  [KERNEL] guest CPU: %llu preemptions, %llu requests,"
                                " longest wait %ld ms\n",
                        (unsigned long long)handoffs, (unsigned long long)kicks,
                        guest_turn_longest_wait_ms());
            }
#endif
            /* And which ones, ranked. "Latest" names whatever the sample
             * happened to land on; the question behind this line is what a
             * title sitting still is actually asking the kernel for, and
             * that wants counting rather than sampling. */
            {
                static unsigned char shown_ord[XBOX_KERNEL_THUNK_TABLE_SIZE];
                int r, shown;

                memset(shown_ord, 0, sizeof shown_ord);
                for (shown = 0; shown < 6; shown++) {
                    int best = -1;
                    for (r = 0; r < XBOX_KERNEL_THUNK_TABLE_SIZE; r++)
                        if (g_ordinal_calls[r] && !shown_ord[r]
                            && (best < 0 || g_ordinal_calls[r] > g_ordinal_calls[best]))
                            best = r;
                    if (best < 0)
                        break;
                    shown_ord[best] = 1;
                    fprintf(stderr, "  [KERNEL]   ordinal %3d x%llu\n", best,
                            (unsigned long long)g_ordinal_calls[best]);
                }
            }
            fflush(stderr);
            last_summary_tick = now;
        }
    }

    /* Pop the dummy return address that PUSH32(esp, 0) pushed before RECOMP_ICALL.
     * On real x86, "call [thunk]" pushes a real return address and "ret" pops it.
     * In our model, the bridge is called directly (not via the simulated stack),
     * so we must manually consume the dummy return address. */
    /* Keep the caller before popping it. A bridge that blocks -- a critical
     * section above all -- can then say which guest call site is holding the
     * lock, which is the one fact a deadlock report otherwise lacks. */
    g_xbox_kernel_caller = g_esp ? BRIDGE_MEM32(g_esp) : 0;
    g_esp += 4;

    /* Name the bridge that corrupts a watched dword.
     *
     * A bridge hands Xbox pointers to real Win32 calls, so a bad one has
     * Windows write into Xbox memory -- the resulting wild write has a stack
     * inside ntdll with no recompiled frame to blame, and a watchpoint just
     * says "something changed". Sampling either side of the call names the
     * ordinal directly, which is the one fact those tools cannot give.
     *
     * Set g_kernel_watch_va to arm; zero (the default) costs one compare. */
    uint32_t _watch_before = 0;
    kernel_watch_arm_once();
    if (g_kernel_watch_va) {
        _watch_before = BRIDGE_MEM32(g_kernel_watch_va);
        /* Reporting only on change misses the case that matters most: a value
         * that was already wrong before the first call sampled it. Printing
         * every sample under RECOMP_KERNEL_WATCH_ALL shows when it changed
         * even if no single bridge did it. */
        if (recomp_env(RENV_KERNEL_WATCH_ALL)) {
            static uint32_t seen = 0xDEADBEEFu;
            if (_watch_before != seen) {
                seen = _watch_before;
                fprintf(stderr, "  [KWATCH] 0x%08X = %08X before ordinal %u"
                                " (call #%llu)\n",
                        g_kernel_watch_va, _watch_before, ordinal,
                        (unsigned long long)g_kernel_call_count);
                fflush(stderr);
            }
        }
    }

    /* RECOMP_TRACE=wait_prof (kernel_wait_prof.h): a blocking call's wall
     * time by guest call site, kept for the table written at exit. */
    const int wprof = bridge && xbox_WaitProfOn() && xbox_WakeOrdinalBlocks(ordinal);
    const uint32_t wprof_caller = g_xbox_kernel_caller;
    const uint32_t wprof_stack = g_esp + g_slot_arg_bytes[slot];
    const uint64_t wprof_t0 = wprof ? xbox_HostNowNs() : 0;

    if (bridge && xbox_TlOn() && xbox_WakeOrdinalBlocks(ordinal)) {
        /* RECOMP_TRACE=timeline: where a guest thread blocked, and for how
         * long, on its own row. Not kwait's every call: only those that can
         * block, and only 50 us or more, so the ring holds seconds of them. */
        uint64_t t0 = xbox_HostNowNs(), t1;
        uint32_t caller = g_xbox_kernel_caller;
        if (kw_on()) {
            uint32_t a[5];
            int i;
            for (i = 0; i < 5; i++)
                a[i] = STACK_ARG(i);
            bridge();
            t1 = xbox_HostNowNs();
            kw_record(ordinal, caller, a, t0, t1);
        } else {
            bridge();
            t1 = xbox_HostNowNs();
        }
        if (t1 - t0 >= 50000u)
            xbox_TlSpan(tl_wait_name(ordinal), t0, t1, caller);
    } else if (bridge && kw_on()) {
        uint32_t a[5];
        uint64_t t0;
        int i;
        for (i = 0; i < 5; i++)
            a[i] = STACK_ARG(i);
        t0 = xbox_HostNowNs();
        bridge();
        kw_record(ordinal, g_xbox_kernel_caller, a, t0, xbox_HostNowNs());
    } else if (bridge) {
        bridge();
    } else {
        /* No specific bridge - return 0. Warn once per ordinal rather than
         * gating on g_kernel_call_count: a missing bridge is rare and is
         * usually the reason a game misbehaves, so it must not be swallowed
         * by the general call-trace throttle. Bounded to one line per slot. */
        static uint8_t warned[XBOX_KERNEL_THUNK_TABLE_SIZE];
        if (!warned[slot]) {
            warned[slot] = 1;
            fprintf(stderr, "  [KERNEL] WARNING: no bridge for ordinal %u (slot %d), returning 0\n",
                    ordinal, slot);
            /* "Returning 0" is the harmless half. The damaging half is the
             * stack: the Xbox kernel is stdcall, so the callee owes the caller
             * its arguments back, and an ordinal missing from
             * stdcall_args_for_ordinal() returns 0 bytes and leaves them
             * there. The caller's own `pop`s then run low by that much and it
             * returns with its callee-saved registers rotated -- silently,
             * frames away from here. Say so, because a title that dies of this
             * looks nothing like a title that is missing a kernel function. */
            if (g_slot_arg_unknown[slot])
                fprintf(stderr, "  [KERNEL]   ordinal %u has no entry in "
                        "stdcall_args_for_ordinal(). If it takes arguments, "
                        "this call is corrupting the caller's stack -- add its "
                        "argument size there before anything else.\n", ordinal);
            fflush(stderr);
        }
        g_eax = 0;
    }
    if (wprof)
        xbox_WaitProfCall(ordinal, wprof_caller, wprof_stack,
                          xbox_HostNowNs() - wprof_t0, g_eax);

    /* Clean stdcall args from the simulated stack.
     * On real x86, stdcall callee does "ret N" to pop the return address
     * and N bytes of arguments. We already popped the dummy return address
     * above; now pop the args. */
    g_esp += g_slot_arg_bytes[slot];

    if (g_kernel_watch_va) {
        uint32_t _after = BRIDGE_MEM32(g_kernel_watch_va);
        if (_after != _watch_before) {
            fprintf(stderr,
                    "  [KWATCH] ordinal %u changed Xbox VA 0x%08X: "
                    "%08X -> %08X\n",
                    ordinal, g_kernel_watch_va, _watch_before, _after);
            fflush(stderr);
        }
    }

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] → returned 0x%08X\n", g_eax);
        fflush(stderr);
    }
#if !defined(_WIN32)
    /* Back to the title: a thread asked for the guest CPU while this one was
     * in host code gets it here (guest_cpus=token; dc00f70). */
    guest_turn_checkpoint();
#endif
}

/* ── Dispatch lookup ────────────────────────────────────── */

/**
 * Look up a kernel thunk by synthetic VA.
 * Called as a fallback when recomp_lookup() returns NULL.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va)
{
    if (xbox_va >= KERNEL_VA_BASE && xbox_va < KERNEL_VA_END) {
        int slot = (xbox_va - KERNEL_VA_BASE) / 4;
        if (slot >= 0 && slot < XBOX_KERNEL_THUNK_TABLE_SIZE) {
            g_kernel_dispatch_slot = slot;
            return kernel_thunk_dispatch;
        }
    }
    return NULL;
}

/* ── Initialization ─────────────────────────────────────── */

/*
 * Where this title's kernel thunk table lives. Defaults to the compile-time
 * constant, but every XBE puts it somewhere different (it comes from the
 * header's KernelImageThunkAddress), so xbox_MemoryLayoutInit() parses the
 * real address out of the binary and overrides it here.
 *
 * Halo build 2276 puts it at 0x00253090 against the default's 0x0036B7C0 --
 * without the override the bridge patches ordinals into whatever happens to
 * live at the wrong address and every kernel call goes somewhere arbitrary.
 */
static uint32_t g_thunk_table_base  = XBOX_KERNEL_THUNK_TABLE_BASE;
static uint32_t g_thunk_table_count = XBOX_KERNEL_THUNK_TABLE_SIZE;

/**
 * Return the kernel thunk table address and entry count currently in effect.
 * The address is parsed from the XBE header during memory layout init, so the
 * values are per-title, not hardcoded. *base/*count are set to 0 if unavailable.
 */
void xbox_kernel_get_thunk_address(uint32_t *xbox_va, uint32_t *count)
{
    if (xbox_va) *xbox_va = g_thunk_table_base;
    if (count)  *count  = g_thunk_table_count;
}

void xbox_kernel_set_thunk_address(uint32_t xbox_va, uint32_t count)
{
    if (!xbox_va) {
        return;
    }

    g_thunk_table_base = xbox_va;

    /* count indexes g_slot_* arrays, which are sized by the macro. A title
     * importing more slots than the real kernel exports would run off them. */
    if (count && count <= XBOX_KERNEL_THUNK_TABLE_SIZE) {
        g_thunk_table_count = count;
    } else if (count > XBOX_KERNEL_THUNK_TABLE_SIZE) {
        fprintf(stderr,
                "  Kernel thunk bridge: XBE declares %u thunk slots, clamping to %d\n",
                count, XBOX_KERNEL_THUNK_TABLE_SIZE);
        g_thunk_table_count = XBOX_KERNEL_THUNK_TABLE_SIZE;
    }
}

/**
 * Resolve the kernel thunk table in Xbox memory.
 *
 * Must be called AFTER xbox_MemoryLayoutInit() so Xbox memory is mapped.
 *
 * Reads the actual ordinals from the XBE memory thunk table (0x80000000|ordinal),
 * resolves each to a per-ordinal bridge function, and replaces the entry
 * with a synthetic VA for dispatch.
 */
/* Per-title ordinal remap; NULL = identity (the kernel's own XDK). Set by
 * xbox_kernel_set_ordinal_remap before init. See kernel.h. */
static const unsigned short *g_ordinal_remap = NULL;
static int g_ordinal_remap_count = 0;

void xbox_kernel_set_ordinal_remap(const unsigned short *map, int count)
{
    g_ordinal_remap = map;
    g_ordinal_remap_count = count;
}

void xbox_kernel_bridge_init(void)
{
    int i;
    int resolved = 0;
    int bridged = 0;
    int unbridged = 0;
    DWORD old_protect;

    fprintf(stderr, "  Kernel thunk bridge: resolving %d entries at 0x%08X\n",
            g_thunk_table_count, g_thunk_table_base);

    /* The thunk table lives in .rdata which is marked PAGE_READONLY.
     * Temporarily make it writable so we can patch the ordinals. */
    VirtualProtect(
        (LPVOID)((uintptr_t)g_thunk_table_base + g_xbox_mem_offset),
        g_thunk_table_count * 4,
        PAGE_READWRITE,
        &old_protect
    );

    /* Initialize kernel data export values first */
    kernel_data_init();

    for (i = 0; i < g_thunk_table_count; i++) {
        uint32_t va = g_thunk_table_base + i * 4;
        uint32_t current = BRIDGE_MEM32(va);

        if (current & 0x80000000) {
            /* Read the actual ordinal from Xbox memory, then translate it into
             * the kernel's canonical ordinal space. Identity unless the title
             * set a remap (a different XDK). Every routing decision below --
             * data export, bridge, arg size -- keys off the canonical ordinal,
             * so one translation here covers all three. */
            ULONG ordinal = current & 0x7FFFFFFF;
            if (g_ordinal_remap && ordinal < (ULONG)g_ordinal_remap_count
                && g_ordinal_remap[ordinal]) {
                ordinal = g_ordinal_remap[ordinal];
            }
            g_slot_ordinals[i] = ordinal;

            /* Check if this is a data export */
            uint32_t data_va = kernel_data_va_for_ordinal(ordinal);
            if (data_va) {
                /* DATA export: point thunk to actual data in mapped memory.
                 * This allows the game to dereference the thunk entry. */
                BRIDGE_MEM32(va) = data_va;
                resolved++;
                bridged++;
                continue;
            }

            /* FUNCTION export: use synthetic VA for dispatch */
            g_slot_bridges[i] = bridge_for_ordinal(ordinal);
            { int _n = stdcall_args_for_ordinal(ordinal);
              g_slot_arg_unknown[i] = (uint8_t)(_n < 0);
              g_slot_arg_bytes[i] = (_n < 0) ? 0 : _n; }
            if (g_slot_bridges[i]) {
                bridged++;
            } else {
                unbridged++;
                fprintf(stderr, "  [KERNEL] unbridged function thunk: ordinal %lu"
                        " (slot %u, VA 0x%08X)\n",
                        (unsigned long)ordinal, i, KERNEL_VA_BASE + i * 4);
            }

            /* Replace Xbox memory entry with synthetic VA */
            uint32_t synthetic = KERNEL_VA_BASE + i * 4;
            BRIDGE_MEM32(va) = synthetic;
            resolved++;
        }
    }

    /*
     * Thunk entries below the header-declared base.
     *
     * KernelImageThunkAddress points at the main import run, but the linker can
     * emit further runs just before it, separated by a NULL. Halo has three at
     * base-0x10 (ordinals 52, 51 and 5). Those stay unpatched, so game code
     * doing "mov ebx,[thunk]; call ebx" jumps to the raw 0x8000xxxx marker
     * instead of a kernel function. The indirect call cannot resolve it, yields
     * 0, and a caller looping until it sees an error code never sees one - in
     * Halo that hung main() in a file-enumeration loop before it reached any
     * initialisation.
     *
     * Only entries still carrying the ordinal marker are touched, so scanning
     * back over unrelated .rdata is harmless.
     */
    {
        const int LOOKBEHIND = 16;   /* entries, i.e. 64 bytes */
        DWORD scan_protect;
        uint32_t low = g_thunk_table_base - LOOKBEHIND * 4;

        VirtualProtect((LPVOID)((uintptr_t)low + g_xbox_mem_offset),
                       LOOKBEHIND * 4, PAGE_READWRITE, &scan_protect);

        for (i = 1; i <= LOOKBEHIND; i++) {
            uint32_t va = g_thunk_table_base - i * 4;
            uint32_t current = BRIDGE_MEM32(va);
            int slot;

            if (!(current & 0x80000000)) {
                continue;            /* NULL separator or ordinary data */
            }
            slot = g_thunk_table_count + i;   /* park these above the main run */
            if (slot >= XBOX_KERNEL_THUNK_TABLE_SIZE) {
                break;
            }

            g_slot_ordinals[slot] = current & 0x7FFFFFFF;
            g_slot_bridges[slot] = bridge_for_ordinal(g_slot_ordinals[slot]);
            { int _n = stdcall_args_for_ordinal(g_slot_ordinals[slot]);
              g_slot_arg_unknown[slot] = (uint8_t)(_n < 0);
              g_slot_arg_bytes[slot] = (_n < 0) ? 0 : _n; }
            BRIDGE_MEM32(va) = KERNEL_VA_BASE + slot * 4;
            resolved++;
            if (g_slot_bridges[slot]) bridged++; else unbridged++;

            fprintf(stderr, "  [KERNEL] extra thunk at 0x%08X: ordinal %u (slot %d)\n",
                    va, g_slot_ordinals[slot], slot);
        }

        VirtualProtect((LPVOID)((uintptr_t)low + g_xbox_mem_offset),
                       LOOKBEHIND * 4, scan_protect, &scan_protect);
    }

    /* Restore original protection */
    VirtualProtect(
        (LPVOID)((uintptr_t)g_thunk_table_base + g_xbox_mem_offset),
        g_thunk_table_count * 4,
        old_protect,
        &old_protect
    );

    fprintf(stderr, "  Kernel thunk bridge: %d/%d resolved (%d bridged, %d stub)\n",
            resolved, g_thunk_table_count, bridged, unbridged);
    fprintf(stderr, "  Synthetic VA range: 0x%08X-0x%08X\n",
            KERNEL_VA_BASE, KERNEL_VA_BASE + (resolved - 1) * 4);

}
