/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#include "xbox_memory_layout.h"
#include "xbox_pvideo.h"
#include "recomp_env.h"
#include "kernel.h"
#include "kernel_missing.h"
#include "kernel_pacing.h"
#include "nv2a_ptimer.h"
#include "memscan.h"          /* RECOMP_DEBUG=memscan */
#include "apu/apu_wav.h"  /* the watchdog finalises the WAV dump */
#include "xbox_crash.h"
#include "xbox_seh.h"
#include "nvr/nvr_capture.h"
#include "nv2a_backend_common.h"   /* nv2a_mem_alias_map */
#include "platform/host_time.h"
#include "platform/lockstep.h"
#include "platform/timeline_trace.h"   /* RECOMP_TRACE=timeline */
#if !defined(_WIN32)
#include <dlfcn.h>    /* dladdr, RECOMP_TRACE=mmio */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <time.h>     /* nanosleep, for the KickOff thread */
#if !defined(_WIN32)
#include <unistd.h>   /* _exit */
#endif

#include "xbe_image.h"

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* The lockstep trace's default state: the title's globals (lockstep.h).
 * Nothing without RECOMP_DEBUG=lockstep. */
static void layout_section_loaded(void *ctx, const char *name, uint32_t va, uint32_t vsize)
{
    (void)ctx;
    if (!strcmp(name, ".data") || !strcmp(name, ".bss"))
        xbox_LockstepDefaultRange(va, vsize, name);
}

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
static void *g_mirror_views[XBOX_NUM_MIRRORS] = {0};

/* The base view and its 28 mirrors occupy one contiguous span. Reserving that
 * span up front is what makes the mirrors placeable at all: each one sits at
 * base + N * 64 MB, and on a host that chose the base for us, those addresses
 * run through whatever the loader already owns. Placing them one at a time
 * means ~3 of 28 collide, and *which* three changes with ASLR. Claiming the
 * whole range first, then carving views out of ground we hold, removes the
 * question. */
static void *g_span_base = NULL;
static void rsv_reset(void);
static size_t g_span_size = 0;
static void *g_tiled_view = NULL;

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;

/* RECOMP_ORACLE_CAP (apu_oracle_cap.c): the MCPX window, to dump the DSP
 * memory the title writes (plain RAM here). NULL before the layout is up. */
void *xbox_McpxWindow(void) { return g_mcpx_memory; }

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
static HANDLE g_contig_mapping = NULL;

/* RECOMP_DEBUG=mem_alias=1: the contiguous window and the tiled aperture show
 * RAM's own pages, as on the console, wherever this runtime does not keep
 * something of its own at that RAM address.
 *
 * On the console physical page P is one page whichever way it is reached:
 * 0x80000000 + P (MmAllocateContiguousMemory's window), 0xF0000000 + P (the
 * tiled aperture) and the NV2A's DMA offset P [verified: xemu nv_dma_map
 * masks a DMA address to 27 bits and reads guest RAM there; the kernel's
 * window is a mapping of that same RAM]. This runtime keeps the window as
 * separate storage (below: the XBE image is loaded at its VAs in RAM, which
 * are physical numbers here, so a window over all of RAM would put pinned
 * pools on the image). The renderers meanwhile read a zeta, and compare
 * render targets, through the low 27 bits of the resolved address, in RAM:
 * a colour target drawn in the window and bound as zeta at the same offset
 * (Wreckless's mission, draw 751 then 752 at 0x009B8000) tested against RAM's
 * bytes, zeros, where the console tests against the colour's pixels.
 *
 * So the window is laid out in 64 KB pieces (Windows maps views at that
 * granularity), each either a view of RAM at the same offset (aliased) or of
 * the window's own section (kept apart):
 *   kept apart  [0, image end)         page 0, the TIB, the XBE image: the
 *                                       kernel's own low pages on the console
 *   aliased     [image end, region)     RAM nothing here uses (ALIAS_GAP)
 *   kept apart  [region, heap base)     the toolkit region and main stack
 *   aliased     [heap base, 64 MB)      shared with the heap (ALIAS_SHARED)
 * The contiguous arena places blocks in aliased pages first (from the top,
 * as the console's kernel does, so the heap below and the arena above meet
 * in the middle: g_alias_floor), and only then in pages kept apart. A heap
 * page is then its own physical number (MmGetPhysicalAddress identity), the
 * window shows the same bytes, and a GPU offset reaches them through RAM or
 * the window alike. Off by default (ANTBOX.md, "Memory aliasing"). */
#define ALIAS_UNIT   0x10000u
#define ALIAS_UNITS  (XBOX_CONTIG_SIZE / ALIAS_UNIT)
enum { ALIAS_APART = 0, ALIAS_GAP = 1, ALIAS_SHARED = 2 };
static int      g_mem_alias;                /* the layout is aliased */
static uint8_t  g_alias_cls[ALIAS_UNITS];   /* per 64 KB of the window */
static void    *g_alias_views[16];          /* the pieces, for teardown */
static int      g_alias_nviews;
/* The shared area's split: the heap's bump pointer stays below this, the
 * arena's aliased blocks at or above it (bytes; set under both locks). */
static volatile uint32_t g_alias_floor;

int xbox_MemAliasOn(void)
{
    return g_mem_alias;
}

/* 1 when physical page pa (below 64 MB) is the same bytes through RAM and the
 * window; 0 when the window keeps its own there, or aliasing is off. */
int xbox_MemAliasPage(uint32_t pa)
{
    return g_mem_alias && pa < XBOX_CONTIG_SIZE
        && g_alias_cls[pa / ALIAS_UNIT] != ALIAS_APART;
}

/* Decide the pieces (see above). Called once RAM's own layout is known: the
 * image end, the toolkit region and the heap base. 0 when aliasing is off or
 * cannot be laid out (RAM smaller than the window, or no heap below 64 MB). */
static int alias_plan(void)
{
    const char *e = recomp_env(RENV_MEM_ALIAS);
    uint32_t img, region, heap, u;

    if (!e || e[0] != '1' || e[1])
        return 0;
    img = (g_xbox_image_hi + ALIAS_UNIT - 1) & ~(ALIAS_UNIT - 1);
    if (img < ALIAS_UNIT)
        img = ALIAS_UNIT;
    region = g_xbox_region_base & ~(ALIAS_UNIT - 1);
    heap = (XBOX_HEAP_BASE + ALIAS_UNIT - 1) & ~(ALIAS_UNIT - 1);
    if (g_memory_size < XBOX_CONTIG_SIZE
            || heap >= XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT) {
        fprintf(stderr, "  mem_alias: not laid out (RAM %zu MB, heap base"
                " 0x%08X); the window stays separate\n",
                g_memory_size >> 20, heap);
        return 0;
    }
    for (u = 0; u < ALIAS_UNITS; u++) {
        uint32_t p = u * ALIAS_UNIT;
        g_alias_cls[u] = p < img ? ALIAS_APART
                       : p < region ? ALIAS_GAP
                       : p < heap ? ALIAS_APART : ALIAS_SHARED;
    }
    /* The GPU instance memory at the top of the window (MmClaimGpuInstance-
     * Memory) is the arena's from the start: the heap stays below it. */
    g_alias_floor = XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT;
    fprintf(stderr, "  mem_alias: window aliases RAM at 0x%08X-0x%08X and"
            " 0x%08X-0x%08X; kept apart below 0x%08X and at 0x%08X-0x%08X\n",
            img, region, heap, XBOX_CONTIG_SIZE, img, region, heap);
    return 1;
}

static void *layout_map_view_at(HANDLE mapping, uint64_t offset, size_t size,
                                void *addr);

/* Map [native, native + size) as the window's pieces: RAM where aliased, the
 * window's own section where not. The host address, or NULL with nothing
 * left mapped. */
static void *alias_map_pieces(uintptr_t native, size_t size)
{
    int first = g_alias_nviews;
    uint32_t u0 = 0, units = (uint32_t)(size / ALIAS_UNIT);

    while (u0 < units) {
        int ali = g_alias_cls[u0] != ALIAS_APART;
        uint32_t u1 = u0 + 1;
        void *v;
        while (u1 < units && (g_alias_cls[u1] != ALIAS_APART) == ali)
            u1++;
        v = g_alias_nviews < (int)(sizeof g_alias_views / sizeof g_alias_views[0])
          ? layout_map_view_at(ali ? g_mapping_handle : g_contig_mapping,
                               (uint64_t)u0 * ALIAS_UNIT,
                               (size_t)(u1 - u0) * ALIAS_UNIT,
                               (void *)(native + (uintptr_t)u0 * ALIAS_UNIT))
          : NULL;
        if (v != (void *)(native + (uintptr_t)u0 * ALIAS_UNIT)) {
            fprintf(stderr, "  mem_alias: piece 0x%08X+0x%X at %p failed"
                    " (error %lu)\n", u0 * ALIAS_UNIT, (u1 - u0) * ALIAS_UNIT,
                    (void *)(native + (uintptr_t)u0 * ALIAS_UNIT),
                    (unsigned long)GetLastError());
            if (v)
                UnmapViewOfFile(v);
            while (g_alias_nviews > first)
                UnmapViewOfFile(g_alias_views[--g_alias_nviews]);
            return NULL;
        }
        g_alias_views[g_alias_nviews++] = v;
        u0 = u1;
    }
    return (void *)native;
}

/* Windows: one reservation for the whole guest address space.
 *
 * Every guest window lives at host g_memory_offset + guest VA: RAM at 0, its
 * mirrors, the contiguous window at 0x80000000, the tiled aperture at
 * 0xF0000000, and the NV2A, MCPX and flash apertures near the top. Reserving
 * only RAM and its mirrors, and letting the OS pick the base, leaves the rest
 * to luck. Under Wine the base landed at host 0x7FFF0000, so the contiguous
 * window fell on host 0xFFFF0000, which was taken (error 487). The kernel page
 * inside it went with it, and the title faulted reading guest 0x8000FFF0.
 *
 * So reserve 4 GB (or base + mirrors, if that is more) as one placeholder
 * (VirtualAlloc2 + MEM_RESERVE_PLACEHOLDER). Each window is then carved out of
 * it: split the placeholder (VirtualFree MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)
 * and replace that piece with a view (MapViewOfFile3) or with private memory
 * (VirtualAlloc2), both with MEM_REPLACE_PLACEHOLDER. Nothing else in the
 * process can be placed inside the window in between.
 *
 * Both functions are resolved at run time from kernelbase.dll: they need
 * Windows 10 1803 or later, and Wine has them too. Without them, the fallback
 * looks for a free 4 GB hole and maps into it without holding it (see
 * win_reserve_guest_window).
 *
 * POSIX hosts do not use any of this. They keep the base + mirrors span in
 * xbox_MemoryLayoutInit, which works there because munmap can release part of
 * a mapping. */
#if defined(_WIN32)
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#define WIN_GUEST_WINDOW 0x100000000ULL   /* the guest's 32-bit address space */

/* Our own prototypes, so this does not depend on how a given SDK gates the
 * declarations (_WIN32_WINNT, API families). The extended-parameter argument is
 * always NULL here. */
typedef PVOID (WINAPI *pfn_VirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                          void *, ULONG);
typedef PVOID (WINAPI *pfn_MapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64,
                                           SIZE_T, ULONG, ULONG, void *, ULONG);
static pfn_VirtualAlloc2  s_VirtualAlloc2;
static pfn_MapViewOfFile3 s_MapViewOfFile3;

/* Non-zero while the window is held as placeholders. */
static uintptr_t g_win_window_base;
static size_t    g_win_window_size;
static const char *g_win_reserve_method = "none (fixed base list, nothing held)";

static int win_in_window(uintptr_t addr, size_t size)
{
    return g_win_window_size && addr >= g_win_window_base
        && addr + size <= g_win_window_base + g_win_window_size;
}

/* Make [addr, addr + size) a placeholder of its own. This fails when the range
 * already is exactly one placeholder, which is fine. The replace call that
 * follows reports any real problem. */
static void win_split_placeholder(uintptr_t addr, size_t size)
{
    VirtualFree((LPVOID)addr, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

/* Release every region still inside the window: placeholders, and the
 * reservations they were turned into. Views and committed apertures must be
 * released before this is called. */
static void win_release_window(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            VirtualFree((LPVOID)a, 0, MEM_RELEASE);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    g_win_window_base = 0;
    g_win_window_size = 0;
}

/* Turn the placeholders left over after init into ordinary reservations.
 *
 * Unmapped guest ranges still fault, as before. But code that later commits
 * memory at a fixed guest address with plain VirtualAlloc(MEM_COMMIT) works
 * again; the NV2A VRAM fault hook does this. A placeholder accepts only
 * MEM_REPLACE_PLACEHOLDER calls. Best effort: a failure leaves a placeholder,
 * which is still ours and still faults. */
static void win_settle_placeholders(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            s_VirtualAlloc2(GetCurrentProcess(), (PVOID)a, mbi.RegionSize,
                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                            PAGE_NOACCESS, NULL, 0);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
}
#endif /* _WIN32 */

/* Map a view of `mapping` at a fixed host address. On Windows, inside the
 * reserved window, the view replaces the placeholder there. Elsewhere this is
 * the MapViewOfFileEx call it always was. */
static void *layout_map_view_at(HANDLE mapping, uint64_t offset, size_t size,
                                void *addr)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        return s_MapViewOfFile3(mapping, GetCurrentProcess(), addr, offset, size,
                                MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                NULL, 0);
    }
#endif
    return MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, (DWORD)(offset >> 32),
                           (DWORD)offset, size, addr);
}

static void *layout_map_view(HANDLE mapping, size_t size, void *addr)
{
    return layout_map_view_at(mapping, 0, size, addr);
}

/* Commit zeroed read-write memory at a fixed host address. Same split as
 * layout_map_view. Replace the placeholder with a reservation, then commit it.
 * Two steps, because MEM_COMMIT together with MEM_REPLACE_PLACEHOLDER is not
 * documented to work. */
static void *layout_commit_at(void *addr, size_t size)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        if (!s_VirtualAlloc2(GetCurrentProcess(), addr, size,
                             MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                             PAGE_NOACCESS, NULL, 0))
            return NULL;
        return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE);
    }
#endif
    return VirtualAlloc(addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

#if defined(_WIN32)
/* Reserve the guest window and map RAM at its base. Returns the RAM view, or
 * NULL. On NULL the caller falls back to the fixed try_bases list.
 *
 * 1. Placeholders (see above): the whole window is ours before anything is
 *    mapped into it.
 * 2. No placeholder API, or it failed: reserve a window to find a free hole,
 *    release it, and map RAM at its base. The later windows are mapped at
 *    fixed addresses without a reservation. That is racy, but at init nothing
 *    else is likely to allocate 4 GB of address space in between. */
static void *win_reserve_guest_window(HANDLE mapping, size_t ram_size)
{
    size_t span = ram_size * (size_t)(1 + XBOX_NUM_MIRRORS);
    size_t window = span > WIN_GUEST_WINDOW ? span : (size_t)WIN_GUEST_WINDOW;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    void *ram;

    window = (window + 0xFFFF) & ~(size_t)0xFFFF;
    if (kb) {
        s_VirtualAlloc2 = (pfn_VirtualAlloc2)(void (*)(void))
            GetProcAddress(kb, "VirtualAlloc2");
        s_MapViewOfFile3 = (pfn_MapViewOfFile3)(void (*)(void))
            GetProcAddress(kb, "MapViewOfFile3");
    }

    if (s_VirtualAlloc2 && s_MapViewOfFile3) {
        void *base = s_VirtualAlloc2(GetCurrentProcess(), NULL, window,
                                     MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                     PAGE_NOACCESS, NULL, 0);
        if (base) {
            g_win_window_base = (uintptr_t)base;
            g_win_window_size = window;
            ram = layout_map_view(mapping, ram_size, base);
            if (ram == base) {
                g_win_reserve_method = "placeholder (VirtualAlloc2 + MapViewOfFile3)";
                return ram;
            }
            fprintf(stderr, "xbox_MemoryLayoutInit: placeholder reservation at %p"
                    " could not take the RAM view (error %lu); falling back\n",
                    base, GetLastError());
            if (ram)
                UnmapViewOfFile(ram);
            win_release_window();
        } else {
            fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2 placeholder"
                    " reservation of %zu MB failed (error %lu); falling back\n",
                    window >> 20, GetLastError());
        }
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2/MapViewOfFile3 not"
                " found in kernelbase.dll; falling back to an unreserved"
                " 4 GB window\n");
    }

    {
        void *probe = VirtualAlloc(NULL, window, MEM_RESERVE, PAGE_NOACCESS);
        if (probe) {
            VirtualFree(probe, 0, MEM_RELEASE);
            ram = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                  ram_size, probe);
            if (ram) {
                g_win_reserve_method = "probed free window (not held; racy)";
                return ram;
            }
        }
    }
    return NULL;
}
#endif /* _WIN32 */
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */

    /* PVIDEO_BUFFER: the overlay's buffer-in-use bits. D3D's UpdateOverlay
     * sets one to show a frame and the GPU clears it once the overlay has
     * taken the buffer; the overlay stop (PVIDEO_STOP = 1) spins until both
     * are clear. Double-S.T.E.A.L 2's XMV intro hung there (D3D 5849,
     * 0x00131F81). Nothing scans the overlay out here, so "taken" at once
     * is what a display would say. */
    { 0x008700, 0x00000011u },  /* PVIDEO_BUFFER */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Not acknowledged here, only reported. DDS9 reads the USER pair and never
 * reaches the fallback, so every value in this block is zero for the one
 * title that was traced -- mirroring PUT to GET would be a guess dressed as
 * a handshake. The watchdog prints them so the next title to spin here is
 * diagnosed from data instead.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
#if defined(_WIN32)
static RECOMP_TLS int s_ac97_stepping = 0;   /* the VEH's single-step state */
#endif

static void ac97_clear_reset_bits(void)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)g_ac97_page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits();
        VirtualProtect(g_ac97_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_ac97_page
                && fault < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            if (!VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. */
    (void)ep;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
#include "../platform/mmio_decode.h"
#if defined(MMIO_POSIX_TRAP)
#include "../platform/mmio_decode_a64.h"
#include <unistd.h>
#include <sys/mman.h>
static size_t g_ac97_hsize;    /* host page: 16 KB on arm64 Darwin */

static uint64_t ac97_posix_rd(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;
    memcpy(&v, (char *)dev + off, size > 8 ? 8 : size);
    return v;
}

static void ac97_posix_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    memcpy((char *)dev + off, &v, size > 8 ? 8 : size);
}

/* POSIX arm64 half of the AC'97 write trap: the page is PROT_READ, so a
 * write arrives as SIGBUS; the game target's handler calls this before
 * reporting. The store is emulated onto the page (open for the moment),
 * the controller's reaction applied, and the page closed again. Returns 1
 * when the fault was this trap and the access was serviced. */
static volatile int g_ac97_posix_lock;

int xbox_Ac97PosixFault(void *ucv, uintptr_t fault)
{
    int ok;

    if (!g_ac97_page || fault < (uintptr_t)g_ac97_page
            || fault >= (uintptr_t)g_ac97_page + g_ac97_hsize)
        return 0;
    /* One trap at a time. The page is open process-wide while the store is
     * emulated, so a second thread trapping in that window would have its
     * page closed under it by the first thread's mprotect and fault inside
     * the emulation. Spin: the window is a few hundred instructions, and a
     * plain store from another thread while the page is open is still
     * caught by the sweep below if it lands before it; one landing between
     * the sweep and the close keeps its RR bit until the next trap. That
     * residual needs two threads resetting channels at once, which
     * DirectSound's single-threaded init never does. */
    while (__atomic_exchange_n(&g_ac97_posix_lock, 1, __ATOMIC_ACQUIRE))
        ;
    mprotect(g_ac97_page, g_ac97_hsize, PROT_READ | PROT_WRITE);
    ok = mmio_emulate_host(ucv, (uint32_t)(fault - (uintptr_t)g_ac97_page),
                          g_ac97_page, ac97_posix_rd, ac97_posix_wr);
    if (ok)
        ac97_clear_reset_bits();
    mprotect(g_ac97_page, g_ac97_hsize, PROT_READ);
    __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
    return ok;
}
#endif

static void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
#if defined(MMIO_POSIX_TRAP)
    (void)old;
    g_ac97_hsize = (size_t)sysconf(_SC_PAGESIZE);
    if (g_ac97_hsize < AC97_TRAP_BYTES)
        g_ac97_hsize = AC97_TRAP_BYTES;
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ) != 0) {
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (POSIX; channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
    return;
#endif
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

/*
 * Trapped-MMIO dispatch: one call for a title's fault handler.
 *
 * Three models answer hardware registers by faulting on them -- the APU, the
 * AC'97 bus-master page and the USB OHCI controllers -- and each has its own
 * handler. A title's fault handler used to call them one by one, and a title
 * whose handler missed one (OHCI, on POSIX) died at that device's first
 * register access. These route the fault to whichever model owns the address
 * and return 1 when it was serviced, so the caller resumes the thread instead
 * of reporting a crash. They only re-route: each model's own handler does the
 * work, unchanged.
 */
#include "apu/apu.h"
#include "usb/ohci.h"

#define MMIO_APU_BASE 0xFE800000u   /* what MemoryLayoutInit unmaps for the APU */
#define MMIO_APU_END  0xFE880000u
#define MMIO_APU_TRAPPED 0x00030000u /* the part of it that faults (see below) */

static int g_apu_mmio_trapped;      /* defined with its comment further down */

/*
 * RECOMP_TRACE=mmio: where the register traffic goes (BO-72).
 *
 * Every trapped access (fault + decoder + model) and every direct one (a
 * lifted load/store of a constant device address, xbox_MmioLoad/Store) is
 * counted by device; APU accesses also per dword register, split trap/direct;
 * traps also by host PC, so a hot site the recompiler did not lower can be
 * found (sub_XXXXXXXX via dladdr, or the module offset for nm). On POSIX the
 * time inside the trap handler is summed as well -- the kernel's signal
 * delivery around it is not visible from here; compare the guest thread's CPU
 * time with RECOMP_MMIO_DIRECT=0 for the whole cost. One [MMIO] block every
 * 10 s, printed by whichever access crosses the boundary (from the trap
 * handler too: diagnostic only, as RECOMP_APU_TRACE's table).
 */
enum { MS_APU, MS_AC97, MS_OHCI, MS_N };
static int s_mmio_stats = -1;
static volatile uint64_t s_ms_trap[MS_N], s_ms_direct[MS_N], s_ms_trap_ns;
static volatile uint32_t s_ms_reg_trap[MMIO_APU_TRAPPED / 4];
static volatile uint32_t s_ms_reg_direct[MMIO_APU_TRAPPED / 4];
#define MS_PCS 128
static volatile uintptr_t s_ms_pc[MS_PCS];
static volatile uint32_t s_ms_pc_n[MS_PCS], s_ms_pc_va[MS_PCS];
static volatile uint64_t s_ms_next_ns, s_ms_t0_ns;
static volatile int s_ms_busy;

static int mmio_stats_on(void)
{
    if (s_mmio_stats < 0)
        s_mmio_stats = recomp_env_on(RENV_MMIO_TRACE);
    return s_mmio_stats;
}

static void mmio_stats_report(uint64_t now)
{
    static uint64_t p_trap[MS_N], p_direct[MS_N], p_ns, p_t;
    static const char *const names[MS_N] = { "apu", "ac97", "ohci" };
    double dt = p_t ? (now - p_t) / 1e9 : (now - s_ms_t0_ns) / 1e9;
    uint64_t traps = 0, ns = s_ms_trap_ns;
    int d, k;

    if (dt <= 0)
        dt = 1;
    fprintf(stderr, "[MMIO] t=%.1fs", (now - s_ms_t0_ns) / 1e9);
    for (d = 0; d < MS_N; d++) {
        uint64_t t = s_ms_trap[d], x = s_ms_direct[d];
        fprintf(stderr, " %s trap %.0f/s direct %.0f/s;", names[d],
                (t - p_trap[d]) / dt, (x - p_direct[d]) / dt);
        traps += t - p_trap[d];
        p_trap[d] = t; p_direct[d] = x;
    }
    fprintf(stderr, " handler %.2f us/trap (POSIX, excl. signal delivery)\n",
            traps ? (ns - p_ns) / 1e3 / (double)traps : 0.0);
    p_ns = ns; p_t = now;
    /* Top host PCs that trapped (cumulative) and top APU registers. */
    for (k = 0; k < 8; k++) {
        int best = -1;
        uint32_t bn = 0;
        for (d = 0; d < MS_PCS; d++)
            if (s_ms_pc_n[d] > bn) {
                bn = s_ms_pc_n[d];
                best = d;
            }
        if (best < 0)
            break;
        {
            const char *sym = NULL;
            uintptr_t pc = s_ms_pc[best], base = 0, sa = 0;
#if !defined(_WIN32)
            Dl_info info;
            if (dladdr((void *)pc, &info)) {
                sym = info.dli_sname;
                base = (uintptr_t)info.dli_fbase;
                sa = (uintptr_t)info.dli_saddr;
            }
#endif
            fprintf(stderr, "[MMIO-PC] %u traps at guest 0x%08X, host pc"
                    " 0x%llX (module +0x%llX) %s+0x%llX\n", bn, s_ms_pc_va[best],
                    (unsigned long long)pc, (unsigned long long)(pc - base),
                    sym ? sym : "?", (unsigned long long)(sym ? pc - sa : 0));
        }
        s_ms_pc_n[best] = 0;   /* reported: the table counts afresh */
    }
    for (k = 0; k < 12; k++) {
        uint32_t i, best = 0, bn = 0;
        for (i = 0; i < MMIO_APU_TRAPPED / 4; i++) {
            uint32_t n = s_ms_reg_trap[i] + s_ms_reg_direct[i];
            if (n > bn) { bn = n; best = i; }
        }
        if (!bn)
            break;
        fprintf(stderr, "[MMIO-REG] apu +0x%05X trap %u direct %u\n", best * 4,
                s_ms_reg_trap[best], s_ms_reg_direct[best]);
        s_ms_reg_trap[best] = s_ms_reg_direct[best] = 0;
    }
    fflush(stderr);
}

static void mmio_stats_tick(void)
{
    uint64_t now = xbox_HostNowNs();

    if (!s_ms_t0_ns) {
        s_ms_t0_ns = now;
        s_ms_next_ns = now + 10000000000ull;
        return;
    }
    if (now < s_ms_next_ns || __atomic_exchange_n(&s_ms_busy, 1, __ATOMIC_ACQUIRE))
        return;
    s_ms_next_ns = now + 10000000000ull;
    mmio_stats_report(now);
    __atomic_store_n(&s_ms_busy, 0, __ATOMIC_RELEASE);
}

static void mmio_stats_trap(int dev, uint32_t va, uintptr_t pc, uint64_t ns)
{
    uint32_t h = (uint32_t)((pc >> 2) * 2654435761u) % MS_PCS, i;

    s_ms_trap[dev]++;
    s_ms_trap_ns += ns;
    if (dev == MS_APU && va - MMIO_APU_BASE < MMIO_APU_TRAPPED)
        s_ms_reg_trap[(va - MMIO_APU_BASE) >> 2]++;
    for (i = 0; i < 8; i++, h = (h + 1) % MS_PCS) {
        if (s_ms_pc[h] == pc || !s_ms_pc[h]) {
            s_ms_pc[h] = pc;
            s_ms_pc_va[h] = va;
            s_ms_pc_n[h]++;
            break;
        }
    }
    if ((s_ms_trap[dev] & 255) == 0)
        mmio_stats_tick();
}

extern MCPXAPUState *g_apu_state;   /* apu_mmio_hook.c; NULL until audio is up */

/* The guest VA a host fault address names. Only an address inside the 4 GB
 * guest window names one: truncating the offset to 32 bits would let a host
 * address far above it alias into a device range. */
static int mmio_fault_va(uintptr_t fault, uint32_t *va)
{
    uintptr_t base = (uintptr_t)xbox_GetMemoryOffset();
    uint64_t rel = (uint64_t)fault - (uint64_t)base;

    if (fault < base || rel >= 0x100000000ull)
        return 0;
    *va = (uint32_t)rel;
    return 1;
}

#if defined(_WIN32)
extern bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);

/* Win32: call from the title's VEH for an access violation; on 1, return
 * EXCEPTION_CONTINUE_EXECUTION. APU, then OHCI. The AC'97 page needs no call
 * here: its trap is a VEH of its own, installed first, because it single-steps
 * the write and so has to see the EXCEPTION_SINGLE_STEP that follows. */
static int veh_mmio_fault(void *exception_pointers)
{
    PEXCEPTION_POINTERS ep = (PEXCEPTION_POINTERS)exception_pointers;
    uintptr_t fault;
    uint32_t va;

    if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return 0;
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (!mmio_fault_va(fault, &va))
        return 0;
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END) {
        if (mmio_stats_on())
            mmio_stats_trap(MS_APU, va, (uintptr_t)ep->ContextRecord->Rip, 0);
        return g_apu_state
            && apu_hook_handle_mmio(ep->ContextRecord, fault, va,
                   ep->ExceptionRecord->ExceptionInformation[0] ? 1 : 0);
    }
    if (xbox_OhciOwnsAddress(va)) {
        if (mmio_stats_on())
            mmio_stats_trap(MS_OHCI, va, (uintptr_t)ep->ContextRecord->Rip, 0);
        return xbox_OhciHandleMmio(ep->ContextRecord, va);
    }
    return 0;
}

/* A fault no device takes is about to be the title's crash report, and that
 * report prints the indirect-call ring: publish the faulting thread's. */
int xbox_VehMmioFault(void *exception_pointers)
{
    int r = veh_mmio_fault(exception_pointers);
    if (!r)
        recomp_icall_trace_publish();
    return r;
}
#else
#if defined(MMIO_POSIX_TRAP)
extern bool apu_hook_handle_mmio_posix(void *ucv, uintptr_t fault_addr,
                                       uint32_t fault_xbox_va, int is_write);
#endif

/* POSIX: call from the title's SIGBUS/SIGSEGV handler (SA_SIGINFO) with its
 * ucontext_t * and si_addr; on 1, return from the handler and the thread
 * resumes after the emulated instruction. APU, then AC'97, then OHCI. Only
 * arm64 hosts have a decoder; elsewhere nothing is trapped and this returns
 * 0. */
static int posix_mmio_fault(void *ucv, uintptr_t fault)
{
#if defined(MMIO_POSIX_TRAP)
    uint32_t va;
    uintptr_t pc;
    uint64_t t0;
    int dev, ok;

    if (!mmio_fault_va(fault, &va))
        return 0;
    if (!mmio_stats_on()) {
        /* The APU decodes the direction from the opcode; is_write is
         * advisory. */
        if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
            return g_apu_state
                && apu_hook_handle_mmio_posix(ucv, fault, va, 0);
        if (xbox_Ac97PosixFault(ucv, fault))
            return 1;
        if (xbox_OhciOwnsAddress(va))
            return xbox_OhciHandleMmio(ucv, va);
        return 0;
    }
    /* RECOMP_TRACE=mmio: the same calls, counted and timed. */
    pc = (uintptr_t)MMIO_HOST_PC((ucontext_t *)ucv);
    t0 = xbox_HostNowNs();
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END) {
        dev = MS_APU;
        ok = g_apu_state && apu_hook_handle_mmio_posix(ucv, fault, va, 0);
    } else if (xbox_Ac97PosixFault(ucv, fault)) {
        dev = MS_AC97;
        ok = 1;
    } else if (xbox_OhciOwnsAddress(va)) {
        dev = MS_OHCI;
        ok = xbox_OhciHandleMmio(ucv, va);
    } else {
        return 0;
    }
    if (ok)
        mmio_stats_trap(dev, va, pc, xbox_HostNowNs() - t0);
    return ok;
#else
    (void)ucv; (void)fault;
#endif
    return 0;
}

/* As xbox_VehMmioFault: an unclaimed fault publishes this thread's ring. */
int xbox_PosixMmioFault(void *ucv, uintptr_t fault)
{
    int r = posix_mmio_fault(ucv, fault);
    /* RECOMP_SEH=2: a fault of lifted code on a guest address no device
     * claimed becomes a guest exception (xbox_seh.c). Every title's handler
     * already calls this first, so none needs changing; off by default. */
    if (!r)
        r = xbox_SehPosixFaultAt(ucv, fault);
    if (!r)
        recomp_icall_trace_publish();
    return r;
}
#endif

/*
 * Direct register access for lifted code (BO-72).
 *
 * The recompiler lowers a load or store whose address is a constant inside a
 * trapped device window (MMIO_RD32(0xFE820010u), MMIO_WR32(0xFE8202F8u, eax),
 * templates/runtime/recomp_types.h) to these calls, so the hot DirectSound
 * PIO traffic -- PIO_FREE polls and voice-method writes, ~57,000 a second in
 * a Burnout 3 race on the Steam Deck, each a SIGSEGV -- reaches the device
 * model without a fault. The same approach as xemu's memory API, where a
 * device region's accesses are calls into its MemoryRegionOps rather than
 * page faults; here the lifter knows the address at translation time.
 *
 * Each call goes to exactly the handler the trap path would reach, with the
 * same offset and size (mcpx_apu_mmio_read/write for the APU's trapped
 * registers, the OHCI register model), on the same thread, at the same point
 * in program order. Anything else -- a device not up yet, the APU's DSP
 * memories above MMIO_APU_TRAPPED (plain RAM), a host without a trap, an
 * address no model owns -- is the plain guest-memory access the lifted code
 * made before, which faults into the trap path exactly as it did.
 *
 * RECOMP_MMIO_DIRECT=0 makes every call the plain access (all traps again),
 * for A/B measurement and bisecting.
 */
static int s_mmio_direct = -1;

static int mmio_direct_on(void)
{
    if (s_mmio_direct < 0) {
        const char *v = recomp_env(RENV_MMIO_DIRECT);
        s_mmio_direct = !(v && *v == '0');
    }
    return s_mmio_direct;
}

static uint32_t mmio_plain_load(uint32_t va, int size)
{
    volatile void *p = (volatile void *)((uintptr_t)va
                                         + (uintptr_t)xbox_GetMemoryOffset());
    switch (size) {
    case 1:  return *(volatile uint8_t *)p;
    case 2:  return *(volatile uint16_t *)p;
    default: return *(volatile uint32_t *)p;
    }
}

static void mmio_plain_store(uint32_t va, uint32_t v, int size)
{
    volatile void *p = (volatile void *)((uintptr_t)va
                                         + (uintptr_t)xbox_GetMemoryOffset());
    switch (size) {
    case 1:  *(volatile uint8_t *)p = (uint8_t)v; break;
    case 2:  *(volatile uint16_t *)p = (uint16_t)v; break;
    default: *(volatile uint32_t *)p = v; break;
    }
}

uint32_t xbox_MmioLoad(uint32_t va, int size)
{
    uint32_t off = va - MMIO_APU_BASE, v;

    if (mmio_direct_on()) {
        if (off < MMIO_APU_TRAPPED && g_apu_mmio_trapped && g_apu_state) {
            if (mmio_stats_on()) {
                s_ms_direct[MS_APU]++;
                s_ms_reg_direct[off >> 2]++;
                mmio_stats_tick();
            }
            return (uint32_t)mcpx_apu_mmio_read(g_apu_state, off,
                                                (unsigned)size);
        }
        if (xbox_OhciDirect(va, size, 0, &v)) {
            if (mmio_stats_on()) {
                s_ms_direct[MS_OHCI]++;
                mmio_stats_tick();
            }
            return v;
        }
    }
    return mmio_plain_load(va, size);
}

void xbox_MmioStore(uint32_t va, uint32_t v, int size)
{
    uint32_t off = va - MMIO_APU_BASE;

    if (mmio_direct_on()) {
        if (off < MMIO_APU_TRAPPED && g_apu_mmio_trapped && g_apu_state) {
            if (mmio_stats_on()) {
                s_ms_direct[MS_APU]++;
                s_ms_reg_direct[off >> 2]++;
                mmio_stats_tick();
            }
            mcpx_apu_mmio_write(g_apu_state, off, v, (unsigned)size);
            return;
        }
        if (xbox_OhciDirect(va, size, 1, &v)) {
            if (mmio_stats_on()) {
                s_ms_direct[MS_OHCI]++;
                mmio_stats_tick();
            }
            return;
        }
    }
    mmio_plain_store(va, v, size);
}

/*
 * Command words the DSP stub completes instantly. A bring-up probe, not a
 * model.
 *
 * The GP and EP DSPs in src/apu are stubs -- effects bypass, encode
 * passthrough -- and a stub that never completes is worse for a title than
 * one that completes at once, because the title cannot get past it at all.
 * DDS9 posts a command and waits for the DSP to clear it:
 *
 *     mov  [ebx], 3            ; ebx = scratch + 0x810
 *   L: cmp  dword [ebx], 0
 *     jne  L
 *
 * Unlike the AC'97 reset bit, this one re-reads every iteration, so clearing
 * it from here is a race this side wins rather than loses.
 *
 * Why an environment variable rather than a registration API: the word's
 * address is reached as *(*(*(this+8)+0x10)) + 0x810 from an object with no
 * global anchor, and the APU never sees that address directly -- it reaches
 * the block through the scatter-gather descriptors the title programmed. So
 * the honest fix is for the GP stub to follow those descriptors, which is DSP
 * work. This exists to answer, in one run and without that work, whether
 * completing the command is in fact all the title is waiting for.
 *
 * RECOMP_DSP_ACK=0x804A8810[,...] -- up to 8 words, zeroed whenever non-zero.
 */
#define XBOX_MAX_DSP_ACK 8
static uint32_t g_dsp_ack[XBOX_MAX_DSP_ACK];
static int g_dsp_ack_count = 0;

static void dsp_ack_init(void)
{
    const char *spec = recomp_env(RENV_DSP_ACK);
    char buf[128], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_dsp_ack_count < XBOX_MAX_DSP_ACK; ) {
        unsigned long va = strtoul(q, &end, 0);
        if (end == q)
            break;
        g_dsp_ack[g_dsp_ack_count++] = (uint32_t)va;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_dsp_ack_count)
        fprintf(stderr, "  DSP ack: %d command word(s) will be completed"
                        " immediately\n", g_dsp_ack_count);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe, like the DSP ack.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = recomp_env(RENV_POKE);
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static void dsp_ack_tick(void)
{
    int i;

    for (i = 0; i < g_dsp_ack_count; i++) {
        /* fence_readable rather than a bare bounds test: these land in the
         * contiguous window, which a plain size check against the main map
         * rejects. */
        if (!fence_readable(g_dsp_ack[i], 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_dsp_ack[i] + g_memory_offset);
            if (*w)
                *w = 0;
        }
    }
}

static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. See xbox_Nv2aMirrorFence in the header for why this is the same
 * acknowledgement the NV2A_ACK table makes, and why the address has to be
 * followed through the device struct instead of being a constant.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}
/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick.
     *
     * The first page is the main thread's TIB, XBOX_TIB_MAIN: a constant.
     * XBOX_FS_BASE was that constant once and is now the calling thread's
     * TIB, and the ack thread gets one of its own when it runs a title's
     * software method (xbox_Nv2aSoftwareMethod) -- higher up, above a
     * title's D3D device. From then on every fence check failed, PGRAPH
     * 0x400B10 froze, and D3D's wait for idle passed only when the fence
     * happened to land on the frozen five bits: Double-S.T.E.A.L 2 hung at
     * random going from car select into a mission. */
    if (g_memory_base == NULL || va < XBOX_TIB_MAIN)
        return 0;
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/*
 * Two counters inside the device, one of which the GPU owns.
 *
 * D3D's swap throttle is a pair: the title bumps "frames submitted" itself and
 * waits for "frames completed", which on hardware only the GPU moves. The Xbox
 * dashboard's is exactly that, at guest 0x000AF121 --
 *
 *     eax = [esi+0x2518]        ; completed
 *     ecx = [esi+0x2B60]        ; submitted
 *     ecx = ecx - eax
 *     if (ecx < 2) proceed      ; else spin on a 400-iteration delay loop
 *
 * -- and with nothing moving completed it spins there forever once two frames
 * are outstanding. That delay loop was 99.8 million of the dashboard's calls,
 * against 35 thousand for the next function down.
 *
 * This differs from xbox_Nv2aFrameCounter, which advances a counter on a 60 Hz
 * clock, in the way that matters for this pair: a free-running counter can
 * pass submitted, and then submitted - completed underflows to about four
 * billion, which is >= 2, and the spin never ends again. Mirroring cannot do
 * that, because completed is only ever whatever submitted already is.
 *
 * It is also simply true here. The pushbuffer is executed at submit, so by the
 * time the title asks whether the frame is finished, it is.
 */
#define XBOX_MAX_COUNTER_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t src_off, dst_off;
} g_counter_mirrors[XBOX_MAX_COUNTER_MIRRORS];
static int g_counter_mirror_count = 0;

int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off)
{
    if (g_counter_mirror_count >= XBOX_MAX_COUNTER_MIRRORS)
        return -1;
    g_counter_mirrors[g_counter_mirror_count].device_ptr_va = device_ptr_va;
    g_counter_mirrors[g_counter_mirror_count].src_off = src_off;
    g_counter_mirrors[g_counter_mirror_count].dst_off = dst_off;
    g_counter_mirror_count++;
    fprintf(stderr, "  NV2A counter mirror: device at 0x%08X,"
            " +0x%X -> +0x%X\n", device_ptr_va, src_off, dst_off);
    return 0;
}

static void counter_mirrors_tick(void)
{
    for (int i = 0; i < g_counter_mirror_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_counter_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_counter_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_counter_mirrors[i].src_off, 4)
                || !fence_readable(dev + g_counter_mirrors[i].dst_off, 4))
            continue;
        {
            volatile uint32_t *dst =
                (volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].dst_off)
                                      + g_memory_offset);
            uint32_t src =
                *(volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].src_off)
                                       + g_memory_offset);
            if (*dst != src)
                *dst = src;
        }
    }
}

/*
 * Frame counters the title polls to pace itself.
 *
 * D3D keeps a swap count inside the device and bumps it once per presented
 * frame; a title that wants to wait a frame reads it and spins until it moves.
 * Wreckless does exactly that at guest 0x000DC5E0 -- "loop while the counter
 * has advanced by less than 2" -- so a counter that never moves is not a
 * dropped frame, it is a hang with a full asset load behind it.
 *
 * Nothing here presents, so nothing would ever move it. Advancing it on a
 * clock is what makes the wait terminate, and 60 Hz is the rate the title
 * expects the display to run at. Followed through the device pointer for the
 * same reason the fence is: the device is allocated at runtime.
 */
#define XBOX_MAX_FRAME_COUNTERS 4
#define XBOX_FRAME_PERIOD_MS    16      /* ~60 Hz */

static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
    uint32_t last;      /* the value this file left there */
    int      have_last;
    int      title;     /* the title moves it itself: hands off */
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];

/* Advance counter i by one, unless the title moves it itself.
 *
 * Where the title's own vblank interrupt runs, its handler moves the count
 * (Wreckless: D3D's sub_001013D0, [miniport+0x1F4]), and a second +1 at each
 * flip doubled it: the game's frame wait (0x000DC5E0, "until it has moved
 * by two") then let a frame through every vblank, 60 frames a second of
 * logic stepped for 30 -- missions at double speed [verified: wreckless-
 * recomp run swm1, the mission clock 28 s for 14 s of wall time]. So the
 * first time the count is not what this file left there, somebody else is
 * moving it, and this file stops for good. */
static void frame_counter_bump(int i)
{
    uint32_t dev, va, cur;

    if (g_frame_counters[i].title
            || !fence_readable(g_frame_counters[i].device_ptr_va, 4))
        return;
    dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                 + g_memory_offset);
    va = dev + g_frame_counters[i].counter_off;
    if (!fence_readable(va, 4))
        return;
    cur = *(volatile uint32_t *)((uintptr_t)va + g_memory_offset);
    if (g_frame_counters[i].have_last && cur != g_frame_counters[i].last) {
        g_frame_counters[i].title = 1;
        fprintf(stderr, "  Frame counter: device +0x%X moved by the title"
                " (0x%08X, left 0x%08X): the runtime stops advancing it\n",
                g_frame_counters[i].counter_off, cur, g_frame_counters[i].last);
        return;
    }
    *(volatile uint32_t *)((uintptr_t)va + g_memory_offset) = cur + 1;
    g_frame_counters[i].last = cur + 1;
    g_frame_counters[i].have_last = 1;
}
static int   g_frame_counter_count = 0;
static DWORD g_frame_counter_last_ms = 0;

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counters[g_frame_counter_count].have_last     = 0;
    g_frame_counters[g_frame_counter_count].title         = 0;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X @ %d Hz\n",
            device_ptr_va, counter_off, 1000 / XBOX_FRAME_PERIOD_MS);
    return 0;
}

/* A real swap happened: advance every registered counter, and remember when.
 *
 * The timer below exists for a title nothing presents for. Once the
 * pushbuffer executor is actually running flips, the timer is the wrong
 * clock and an actively harmful one: Half-Life 2's loader paces its intro on
 * this count, so a 62 Hz timer against an executor managing a fraction of a
 * frame per second ran the video forward in virtual time far faster than it
 * could be drawn. Only every few hundredth frame was ever presented, each one
 * sampled part way through its own decode -- which looks exactly like a
 * stalling, blocky video rather than a clock running away.
 */
static DWORD g_frame_counter_flip_ms;

void xbox_Nv2aFrameCounterFlip(void)
{
    int i;

    g_frame_counter_flip_ms = GetTickCount();
    if (!g_frame_counter_flip_ms)
        g_frame_counter_flip_ms = 1;          /* 0 means "never" */
    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

static void frame_counters_tick(void)
{
    DWORD now = GetTickCount();
    int i;

    if (!g_frame_counter_count)
        return;
    if (g_frame_counter_last_ms
            && (now - g_frame_counter_last_ms) < XBOX_FRAME_PERIOD_MS)
        return;
    /* Something is presenting: let it drive the count instead. Two seconds,
     * because the executor's flips are not evenly spaced and a title that
     * genuinely stops presenting still has to be got moving again. */
    if (g_frame_counter_flip_ms && (now - g_frame_counter_flip_ms) < 2000) {
        g_frame_counter_last_ms = now;
        return;
    }
    g_frame_counter_last_ms = now;

    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

/* Set with RECOMP_PB_EXEC: the executor is consuming the pushbuffer, so it
 * can write the fence itself when it reaches the release (nv2a_pb_exec.c). */
static int s_pb_exec = 0;

extern uint32_t nv2a_pb_exec_semaphore_releases(void);
extern uint32_t nv2a_pb_scan_catchups(void);
extern uint32_t nv2a_pb_exec_semaphore_last_va(void);

/* Mirror "submitted" into "completed" -- now only the fallback.
 *
 * With the executor running, the title's fence word is written by
 * NV097_BACK_END_WRITE_SEMAPHORE_RELEASE at the point the executor consumes
 * it, which is the only honest moment. This tick runs at the top of the ack
 * loop, before the scan, so mirroring here as well would report work as done
 * before it had been read -- the same race the DMA_GET comment below
 * describes. So a mirror steps aside once the executor has released a
 * semaphore onto that same word, and keeps going otherwise: with RECOMP_PB_EXEC
 * off, before the first release, or if the title's semaphore points somewhere
 * else (said once, because that means the DMA-object base is not what the
 * executor assumes). */
static void fence_mirrors_tick(void)
{
    uint32_t releases = s_pb_exec ? nv2a_pb_exec_semaphore_releases() : 0;
    /* A walk that stopped short of PUT never runs the rest of its segment,
     * and a semaphore release there would leave the title's next fence wait
     * spinning for ever. The walker runs the release itself when it can find
     * it; when it cannot (the rest wraps or is unreadable) it asks for a
     * catch-up, and the mirror then does its write once even where the
     * executor owns the fence: everything submitted counts as done, and the
     * title goes on. */
    static uint32_t last_catchups, missed;
    uint32_t catchups = nv2a_pb_scan_catchups();
    int caught_up = catchups != last_catchups, wrote = 0;
    last_catchups = catchups;

    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)
                || !fence_readable(dev + g_fence_mirrors[i].put_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        if (releases) {
            static int said[XBOX_MAX_FENCE_MIRRORS];
            uint32_t sema = nv2a_pb_exec_semaphore_last_va();
            int same = sema == get_ptr
                    || sema == (XBOX_CONTIG_BASE | (get_ptr & 0x0FFFFFFFu));
            if (!said[i]) {
                said[i] = 1;
                fprintf(stderr, "  NV2A fence mirror: device 0x%08X fence word "
                        "0x%08X %s (semaphore releases land at 0x%08X)\n",
                        g_fence_mirrors[i].device_ptr_va, get_ptr,
                        same ? "now written by the executor; mirror off"
                             : "NOT the semaphore target; mirror stays on",
                        sema);
                fflush(stderr);
            }
            if (same && !caught_up)
                continue;
            if (same)
                wrote = 1;
        }
        {
            volatile uint32_t *fence =
                (volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
            uint32_t put =
                *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].put_off)
                                       + g_memory_offset);
            if (*fence != put)
                *fence = put;
            if (wrote == 1) {
                static unsigned said;
                wrote = 2;
                if (said++ < 8)
                    fprintf(stderr, "  NV2A fence caught up to 0x%08X\n", put);
            }
        }
    }
    if (caught_up && wrote != 2) {
        static unsigned said;
        missed++;
        if (said++ < 8)
            fprintf(stderr, "  NV2A fence catch-up missed (%u so far): no fence"
                    " mirror the executor owns\n", missed);
    }
}

/* PGRAPH 0x400B10 follows the completed fence.
 *
 * XDK D3D's wait-for-idle (reached from the Swap path
 * after a PFB flush) spins until bits 2..6 of this register equal the low five
 * bits of the fence word:
 *
 *   L: mov eax, [regs+0x400B10]
 *      mov ecx, [fence]       ; re-read each pass
 *      shl ecx, 2
 *      xor ecx, eax
 *      test cl, 0x7c
 *      jne L
 *
 * That reads as "the GPU's own copy of the last semaphore value has reached
 * memory". The fence word is written only when the release is consumed (by the
 * executor, or the mirror above), so tracking it here, after the work has been
 * done, gives the same answer the hardware would. Against plain RAM the
 * register stays 0 and the wait only passes when the fence happens to be a
 * multiple of 32. The register is PGRAPH PATT_COLOR0 (xemu nv2a_regs.h),
 * which NV044's SET_MONOCHROME_COLOR0 latches: XDK D3D sends that method at
 * the end of each kick with the fence in bits 2..6, and the executor now
 * latches it whole as the GPU would (nv2a_pb_exec.c pattern_marker). This
 * tick stays for a title that waits on the fence without that marker. */
#define NV2A_PGRAPH_FENCE_MIRROR 0x400B10u

/* The completed-fence word of the first fence-mirror device: what the title
 * reads as "the GPU has finished through here". 0 when there is none yet. */
static int fence_completed(uint32_t *out)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        *out = *(volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
        return 1;   /* one device drives the GPU */
    }
    return 0;
}

static void pgraph_fence_tick(volatile uint32_t *regs)
{
    uint32_t v;
    volatile uint32_t *r =
        (volatile uint32_t *)((char *)regs + NV2A_PGRAPH_FENCE_MIRROR);

    if (!fence_completed(&v))
        return;
    if (((*r ^ (v << 2)) & 0x7Cu) != 0) {
        *r = (*r & ~0x7Cu) | ((v << 2) & 0x7Cu);
        xbox_SpinWake();   /* the wait-for-idle above may be sleeping */
    }
}

static int s_nv2a_trace = 0;
/* The per-segment DMA_PUT/GET line and its flush (RECOMP_NV2A_TRACE only).
 * They rode on s_nv2a_trace, which RECOMP_PB_EXEC (every run) turns on, so
 * with diagnostic_log the walker printed and flushed ~16 times a frame
 * (BO-277, WPR: ~0.3-0.45 ms a frame of the render thread on Windows). */
static int s_nv2a_put_trace = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch, s_fb_height = 480;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static uint32_t s_display_mode_gen;

void xbox_DisplayModeBump(void)
{
    __atomic_fetch_add(&s_display_mode_gen, 1, __ATOMIC_RELEASE);
}

uint32_t xbox_DisplayModeGeneration(void)
{
    return __atomic_load_n(&s_display_mode_gen, __ATOMIC_ACQUIRE);
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n;
    const uint32_t *p;

    if (!s_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if ((size_t)s_fb_va + s_fb_pitch * s_fb_height > g_memory_size)
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (s_fb_pitch * s_fb_height) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            s_fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}


/*
 * The KickOff flush, and how long the title waits on it.
 *
 * D3D's KickOff sets PFB 0x100410 bit 16 (flush the write-combine buffers),
 * spins until it clears, and only then writes DMA_PUT. The ack loop below
 * clears it at the top of each tick, and a tick was the scan of the last
 * segment plus a Sleep(1). A title can kick ~16 times a frame, so on macOS it
 * spent ~19 ms of every 33 ms frame in that spin with nothing drawn -- and
 * whatever the walker's draws cost was added on top (a simulated 9.5 ms of
 * draw per frame made it 28.6 ms).
 *
 * Acknowledging the flush on another thread at once does not work: the
 * title then runs a segment or more ahead, its MakeSpace finds
 * more than 8 KB outstanding, puts a NOP-with-notify in the pushbuffer and
 * blocks on the GPU interrupt that would answer it -- which nothing here
 * raises, so it waits forever. The flush wait is what keeps the title within
 * one segment of the walker.
 *
 * So the ack loop keeps the job, but polls every ~50 us between ticks while
 * the title is kicking (RECOMP_FAST_KICK, default on; =0 is the old
 * Sleep(1)). A kick then waits for the walker to finish the segment before
 * it, not for a timer, and the walker starts on a new PUT within ~50 us.
 *
 * With RECOMP_FLIP_LOG an observer thread watches the bit, so the [PB-PERF]
 * line can say how many kicks a frame made and how long they waited.
 */
#define NV2A_KICK_REG  0x100410u
#define NV2A_KICK_BIT  0x00010000u
static HANDLE g_nv2a_kick_thread;

/* Device polls the NV2A model answers more slowly than the console's GPU
 * (cpu=one device waits at RECOMP_POLL_EDGE; rtaranu 8cd1aa24). The PFB
 * flush bit: the console clears it within microseconds (rtaranu's stress
 * title); here the ack loop does, after the walker's segment. DMA_GET:
 * rtaranu lists it while a flip is held; this model has no such state, so
 * it counts while GET is behind PUT, the walker still busy [guess]. NULL:
 * not a register on the list. */
const char *xbox_DevicePollName(uint32_t addr)
{
    if (addr == XBOX_NV2A_BASE + NV2A_KICK_REG)
        return "NV2A PFB flush";
    if (addr == XBOX_NV2A_BASE + NV2A_USER_DMA_GET)
        return "NV2A DMA_GET";
    return NULL;
}

/* Whether a poll of `addr` (on the list) waits on this model now. */
int xbox_DevicePollSlowNow(uint32_t addr)
{
    if (addr == XBOX_NV2A_BASE + NV2A_KICK_REG)
        return 1;
    if (addr == XBOX_NV2A_BASE + NV2A_USER_DMA_GET && g_nv2a_memory)
        return *(volatile uint32_t *)((char *)g_nv2a_memory + NV2A_USER_DMA_GET)
               != *(volatile uint32_t *)((char *)g_nv2a_memory + NV2A_USER_DMA_PUT);
    return 0;
}
static int g_kick_fast;                      /* RECOMP_FAST_KICK */
static uint64_t g_kick_seen_ns;              /* first seen set, 0 = not set */
static uint32_t g_kick_count;
static uint32_t g_scanned_put;   /* DMA_PUT the walker has executed up to */
static uint64_t g_kick_wait_ns;

uint64_t nv2a_pb_now_ns(void);
int nv2a_pb_idle_spin(void);

static void kick_nap_us(unsigned us)
{
#if defined(_WIN32)
    /* Sleep() is whole milliseconds; NtDelayExecution takes 100 ns units,
     * which Wine honours (select with a timeval) and native Windows rounds
     * to its timer resolution. */
    typedef LONG (WINAPI *delay_fn)(BOOLEAN, PLARGE_INTEGER);
    static delay_fn delay;
    static int looked;
    if (!looked) {
        HMODULE nt = GetModuleHandleA("ntdll.dll");
        looked = 1;
        if (nt)
            delay = (delay_fn)(void *)GetProcAddress(nt, "NtDelayExecution");
    }
    if (delay) {
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)us * 10;
        delay(FALSE, &t);
    } else {
        Sleep(1);
    }
#else
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = (long)us * 1000L;
    nanosleep(&ts, NULL);
#endif
}

/* The bit was seen clear by whoever cleared it: account the wait. */
static void kick_cleared(uint64_t now)
{
    xbox_CpuDeviceEvent();      /* cpu=one: a device wait on the flush bit */
    uint64_t seen = __atomic_exchange_n(&g_kick_seen_ns, 0, __ATOMIC_ACQ_REL);
    /* A lowered KickOff wait (the title polling the busy bit, tools.recomp
     * --spin-waits) may be sleeping on it: the ack is its wake-up. */
    xbox_SpinWake();
    __atomic_fetch_add(&g_kick_count, 1, __ATOMIC_RELAXED);
    if (seen && now > seen)
        __atomic_fetch_add(&g_kick_wait_ns, now - seen, __ATOMIC_RELAXED);
}

uint32_t xbox_Nv2aKickStats(uint64_t *wait_ns)
{
    if (wait_ns)
        *wait_ns = __atomic_exchange_n(&g_kick_wait_ns, 0, __ATOMIC_RELAXED);
    return __atomic_exchange_n(&g_kick_count, 0, __ATOMIC_RELAXED);
}

/*
 * RECOMP_DEBUG=pb_wake=1: the ack loop sleeps until the guest has work for
 * it, instead of polling the flush bit and PUT every ~50 us (off by default
 * until the farm has measured it; RECOMP_TRACE=pb_cpu is the measurement).
 *
 * The guest's KickOff stores the flush bit and spins until it clears, then
 * stores DMA_PUT; both are plain memory writes nothing traps. What it does
 * that the runtime sees is the spin: lowered by tools.recomp --spin-waits,
 * each pass is a RECOMP_SPIN_WAIT, which calls xbox_SpinWait while the loop
 * here is asleep (g_xbox_pb_armed), at any pacing. So three things end the
 * sleep:
 *
 *   - a pass of any lowered loop while work is pending (the flush bit set,
 *     or PUT past what was executed): xbox_Nv2aPoke. The KickOff's own
 *     spin, D3D's wait for GET, a wait for a fence;
 *   - the PUT store right after an acknowledged kick, which no pass
 *     follows (the guest leaves its spin and stores): after clearing the
 *     bit and waking the guest, the loop spins up to pb_wake_watch us
 *     (default 30) for PUT to move. When it does not (the guest thread was
 *     preempted between its spin and the store), it polls at ~50 us, as
 *     without pb_wake, until PUT moves or 16 ms pass;
 *   - the loop's own 1 ms tick, which bounds any wake that never comes.
 *
 * Never an early ack from the guest's side: acknowledging a flush before
 * the walker has executed what precedes it lets the title run a segment
 * ahead into MakeSpace's NOP-with-notify, which deadlocks (the comment at
 * NV2A_KICK_REG). The ack stays here, after the walk.
 *
 * No wake is lost between the loop's last look and its sleep: it raises
 * g_xbox_pb_armed and then reads the guest's words, the guest stores its
 * word and then reads the flag (xbox_Nv2aPoke has a seq_cst fence before
 * its look; RECOMP_SPIN_WAIT reads it again on every pass), so one of the
 * two sees the other. A wake that lands before the sleep is kept by the
 * auto-reset event.
 *
 * A title whose KickOff spin is not lowered never pokes, and its kicks are
 * found only by the 1 ms timeout. Three timeouts in a row that find work
 * pending turn the wake off for the rest of the run (a [PB-WAKE] line says
 * so) and the loop polls as before.
 *
 * Design after apexJCL/xboxrecomp 498397e, 80c8946, a26c06d (MIT,
 * nv2a_kick_wake.c: the armed flag and its Dekker pairing, the PUT watch,
 * the missed-watch carry, giving up after three misses) and
 * almost-drowned-rat/xboxrecomp-option-c (MIT, a 1 ms backstop on a wake
 * from the title's poll loops); the code is this file's own.
 */
#define PB_WAKE_CARRY_NS   16000000ull
#define PB_WAKE_MISS_LIMIT 3
volatile int g_xbox_pb_armed;           /* RECOMP_SPIN_WAIT reads it */
static int g_pb_wake;                   /* on and not given up */
static uint64_t g_pb_watch_ns = 30000u;
static HANDLE g_pb_wake_ev;             /* auto-reset */
static unsigned g_pb_misses_in_row;
static volatile long g_pbw_pokes, g_pbw_sleeps, g_pbw_poked, g_pbw_timeouts,
                     g_pbw_misses, g_pbw_watch_hits, g_pbw_watch_misses;

static void pb_wake_init(void)
{
    const char *e = recomp_env(RENV_PB_WAKE);
    if (!(e && *e && *e != '0'))
        return;
    if (!g_pb_wake_ev)
        g_pb_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_pb_wake_ev)
        return;
    g_pb_watch_ns = (uint64_t)recomp_env_int(RENV_PB_WAKE_WATCH, 30) * 1000u;
    g_pb_wake = 1;
    g_pb_misses_in_row = 0;
    fprintf(stderr, "  NV2A ack loop: sleeps until a kick or PUT wakes it, 1 ms at most"
            " (RECOMP_DEBUG=pb_wake=1; PUT watched %llu us after an ack)\n",
            (unsigned long long)(g_pb_watch_ns / 1000u));
}

/* Work the loop has not taken: the flush bit set, or PUT past what the
 * walker executed. */
static int pb_work_pending(void)
{
    const volatile uint32_t *regs = (const volatile uint32_t *)g_nv2a_memory;
    if (!regs)
        return 0;
    if (*(const volatile uint32_t *)((const char *)regs + NV2A_USER_DMA_PUT)
            != __atomic_load_n(&g_scanned_put, __ATOMIC_RELAXED))
        return 1;
    return (*(const volatile uint32_t *)((const char *)regs + NV2A_KICK_REG)
            & NV2A_KICK_BIT) != 0;
}

/* kernel_pacing.h: from xbox_SpinWait, while the flag is up. */
void xbox_Nv2aPoke(void)
{
    int armed = 1;
    /* The guest's store is before this, the loop's arm before its look. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_xbox_pb_armed, __ATOMIC_RELAXED) != 1 || !pb_work_pending())
        return;
    if (__atomic_compare_exchange_n(&g_xbox_pb_armed, &armed, 0, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_pbw_pokes, 1, __ATOMIC_RELAXED);
        SetEvent(g_pb_wake_ev);
    }
}

/* The loop: sleep until a poke, at most ms. 1 when a poke (or work already
 * pending) ended it, 0 on the timeout. */
static int pb_wake_sleep(DWORD ms)
{
    int armed = 1;
    __atomic_fetch_add(&g_pbw_sleeps, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_xbox_pb_armed, 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (pb_work_pending()) {
        if (!__atomic_compare_exchange_n(&g_xbox_pb_armed, &armed, 0, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            WaitForSingleObject(g_pb_wake_ev, 1);   /* its SetEvent is on its way */
        return 1;
    }
    if (WaitForSingleObject(g_pb_wake_ev, ms) == WAIT_OBJECT_0) {
        if (!__atomic_compare_exchange_n(&g_xbox_pb_armed, &armed, 0, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&g_pbw_poked, 1, __ATOMIC_RELAXED);
            return 1;
        }
        /* A poke from an earlier sleep, left set: nobody poked this one. */
        armed = 1;
    } else if (!__atomic_compare_exchange_n(&g_xbox_pb_armed, &armed, 0, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* A poke took the flag as the wait timed out: take its SetEvent
         * now rather than let it end the next sleep for nothing. */
        WaitForSingleObject(g_pb_wake_ev, 1);
        __atomic_fetch_add(&g_pbw_poked, 1, __ATOMIC_RELAXED);
        return 1;
    }
    __atomic_fetch_add(&g_pbw_timeouts, 1, __ATOMIC_RELAXED);
    return 0;
}

/* After an ack: spin up to the watch for PUT to leave `put`. */
static int pb_watch_put(const volatile uint32_t *put_reg, uint32_t put)
{
    uint64_t t0 = nv2a_pb_now_ns(), now = t0;
    unsigned n = 0;
    for (;;) {
        if (*put_reg != put) {
            __atomic_fetch_add(&g_pbw_watch_hits, 1, __ATOMIC_RELAXED);
            return 1;
        }
        if (now - t0 >= g_pb_watch_ns)
            break;
        xbox_CpuRelax();
        if ((++n & 15u) == 0)
            now = nv2a_pb_now_ns();
    }
    __atomic_fetch_add(&g_pbw_watch_misses, 1, __ATOMIC_RELAXED);
    return 0;
}

/* RECOMP_TRACE=pb_cpu's line: the wake's counters since the last call. 0
 * when pb_wake is off (or was given up and nothing happened since). */
int xbox_Nv2aWakeStats(char *buf, size_t n)
{
    long pokes = __atomic_exchange_n(&g_pbw_pokes, 0, __ATOMIC_RELAXED);
    long sleeps = __atomic_exchange_n(&g_pbw_sleeps, 0, __ATOMIC_RELAXED);
    long poked = __atomic_exchange_n(&g_pbw_poked, 0, __ATOMIC_RELAXED);
    long tmo = __atomic_exchange_n(&g_pbw_timeouts, 0, __ATOMIC_RELAXED);
    long miss = __atomic_exchange_n(&g_pbw_misses, 0, __ATOMIC_RELAXED);
    long wh = __atomic_exchange_n(&g_pbw_watch_hits, 0, __ATOMIC_RELAXED);
    long wm = __atomic_exchange_n(&g_pbw_watch_misses, 0, __ATOMIC_RELAXED);
    if (!g_pb_wake && !sleeps)
        return 0;
    snprintf(buf, n, "wake: sleeps %ld poked %ld (pokes %ld) timeouts %ld misses %ld"
             " watch %ld/%ld%s", sleeps, poked, pokes, tmo, miss, wh, wh + wm,
             g_pb_wake ? "" : " (given up)");
    return 1;
}

/* While the executor runs a title's software-method dispatcher (on its own
 * thread: xbox_Nv2aSoftwareMethod, kernel_bridge.c), the ack loop that answers
 * a KickOff is that same thread, busy. D3D's dispatcher kicks and spins on the
 * bit (Double-S.T.E.A.L 2's method 13, sub_0012FA10, after applying its
 * pushbuffer fixups), so this thread answers in its place, and only then.
 *
 * It answers at once. XDK 4134 titles run every recorded pushbuffer through
 * software methods 3 and 4 (copy the fixups, write the jump back, kick and
 * spin): Wreckless sends one for each mesh, a hundred and more a frame in a
 * mission. Napping 1 ms between methods and 20 us (some 70 on Linux) while
 * in one made every such kick wait out a nap: 75% of the executor's time,
 * the mission at 20 fps and slower the more there was to draw [verified:
 * gdb samples of the executor]. So it
 * polls without sleeping while a method runs, keeps polling a little while
 * after one ends (they come in runs), and otherwise sleeps on an event that
 * the next method's start sets. */
#define SWM_GRACE_NS 200000u
static volatile LONG g_swm_active;
static HANDLE g_swm_kick_thread, g_swm_wake;
static DWORD WINAPI swm_kick_thread(LPVOID param)
{
    volatile uint32_t *r = (volatile uint32_t *)((char *)param + NV2A_KICK_REG);
    uint64_t idle_since = 0;
    xbox_log_thread_role("nv2a-swm-kick", 0);
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        if (*r & NV2A_KICK_BIT) {
            if (InterlockedCompareExchange(&g_swm_active, 0, 0)) {
                InterlockedAnd((volatile LONG *)r, (LONG)~NV2A_KICK_BIT);
                kick_cleared(nv2a_pb_now_ns());
            }
        }
        if (InterlockedCompareExchange(&g_swm_active, 0, 0)) {
            idle_since = 0;
            xbox_CpuRelax();
            continue;
        }
        if (!idle_since)
            idle_since = nv2a_pb_now_ns();
        if (nv2a_pb_now_ns() - idle_since < SWM_GRACE_NS) {
            SwitchToThread();
            continue;
        }
        WaitForSingleObject(g_swm_wake, 1000);
        idle_since = 0;
    }
    return 0;
}
void xbox_Nv2aSoftwareMethodBegin(void)
{
    if (!g_swm_kick_thread && g_nv2a_memory) {
        g_swm_wake = CreateEventW(NULL, FALSE, FALSE, NULL);   /* auto-reset */
        g_swm_kick_thread = CreateThread(NULL, 0, swm_kick_thread, g_nv2a_memory, 0, NULL);
    }
    InterlockedExchange(&g_swm_active, 1);
    if (g_swm_wake)
        SetEvent(g_swm_wake);
}
void xbox_Nv2aSoftwareMethodEnd(void)
{
    InterlockedExchange(&g_swm_active, 0);
}

static DWORD WINAPI nv2a_kick_thread(LPVOID param)
{
    volatile uint32_t *r = (volatile uint32_t *)((char *)param + NV2A_KICK_REG);
    uint64_t last_kick = 0;
    xbox_log_thread_role("nv2a-kick", 0);
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        uint64_t now = nv2a_pb_now_ns();
        if (*r & NV2A_KICK_BIT) {
            uint64_t zero = 0;
            __atomic_compare_exchange_n(&g_kick_seen_ns, &zero, now, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            last_kick = now;
        }
        /* Fine-grained while the title is kicking, 1 ms when it is not. */
        kick_nap_us(now - last_kick < 200000000ull ? 50 : 1000);
    }
    return 0;
}

static void xbox_Nv2aKickStart(void *regs)
{
    const char *e = recomp_env(RENV_FAST_KICK);
    g_kick_fast = !(e && *e == '0');
    fprintf(stderr, "  NV2A KickOff flush: %s\n", g_kick_fast
            ? "ack loop polls at ~50 us while kicking (RECOMP_DEBUG=fast_kick=0: Sleep(1))"
            : "ack loop ticks at Sleep(1) (RECOMP_DEBUG=fast_kick=0)");
    if (recomp_env(RENV_FLIP_LOG))
        g_nv2a_kick_thread = CreateThread(NULL, 0, nv2a_kick_thread, regs, 0, NULL);
}

/* The vblank's two status bits, which the vblank-ack thread owns. */
#define NV2A_ACK_PMC_INTR_0         0x000100u
#define NV2A_ACK_PMC_INTR_PCRTC     (1u << 24)
#define NV2A_ACK_PCRTC_INTR_0       0x600100u
#define NV2A_ACK_PCRTC_INTR_VBLANK  (1u << 0)

/* The overlay's registers at each buffer flip (xbox_pvideo.h), under a
 * sequence count: odd while being written. The display latches a buffer's
 * registers when it takes the buffer, so the frame shown is what they were
 * at its flip; whether it is still up is read from the registers now
 * (xbox_pvideo_shown: STOP, or the buffer's SIZE_IN reset by D3D's
 * EnableOverlay). It stays up without new flips, as the display holds the
 * last buffer: a paused film is still on screen. (It was taken down 250 ms
 * after its last flip, which stood in for EnableOverlay's stop: with the
 * in-use bits cleared at once here, that stop writes no PVIDEO_STOP.) */
static struct xbox_pvideo_frame s_pv;
static volatile uint32_t s_pv_lock;

static void pvideo_note(volatile uint32_t *regs, uint32_t bits)
{
    struct xbox_pvideo_frame f;
    xbox_pvideo_decode((const volatile uint32_t *)((volatile uint8_t *)regs + 0x8000),
                       (bits & 0x01u) ? 0u : 1u, &f);
    __atomic_add_fetch(&s_pv_lock, 1, __ATOMIC_ACQ_REL);   /* odd: writing */
    f.seq = s_pv.seq + 1;
    s_pv = f;
    __atomic_add_fetch(&s_pv_lock, 1, __ATOMIC_ACQ_REL);
}

int xbox_PvideoFrame(struct xbox_pvideo_frame *f)
{
    uint32_t a, b;
    int tries = 0;

    do {
        a = __atomic_load_n(&s_pv_lock, __ATOMIC_ACQUIRE);
        *f = s_pv;
        b = __atomic_load_n(&s_pv_lock, __ATOMIC_ACQUIRE);
    } while ((a != b || (a & 1u)) && ++tries < 100);
    if (!g_nv2a_memory
            || !xbox_pvideo_shown((const volatile uint32_t *)((const uint8_t *)g_nv2a_memory
                                                              + 0x8000), f))
        return 0;
    /* D3D's overlay surfaces are contiguous memory: the physical address
     * reads through that window when it is mapped (it is its own storage,
     * not a view of the low addresses). */
    {
        uint64_t end = (uint64_t)(f->addr & 0x03FFFFFFu) + (uint64_t)f->pitch * f->in_h;
        f->host = NULL;
        if (g_contig_memory && end <= XBOX_CONTIG_SIZE)
            f->host = (const uint8_t *)g_contig_memory + (f->addr & 0x03FFFFFFu);
        else if (end <= g_memory_size)
            f->host = (const uint8_t *)((uintptr_t)(f->addr & 0x03FFFFFFu) + g_memory_offset);
    }
    return f->host != NULL;
}

/* KeTickCount, on a clock thread of its own.
 *
 * It was written once at init and left frozen, which silently breaks every
 * timeout that polls it: Halo's DHCP setup waits on a tick deadline that
 * never arrives and spins forever bringing up XNet. Then the ack loop below
 * advanced it once a tick -- but a tick is also the walker's scan of a
 * segment, and a heavy segment (a frame's draws, a held flip) froze the
 * count for its whole length: a title timing a wait by KeTickCount saw time
 * stand still and then jump. On the console the count is moved by the 1 ms
 * clock interrupt whatever the GPU is doing (KeTickCount, the kernel's
 * KiClockIsr; xemu raises it from its own timer, not from the PGRAPH
 * thread), so it gets a thread that does nothing else: every millisecond
 * of guest time, the host's millisecond count plus the guest clock's skew
 * (host_time.h), the same value the ack loop wrote. The sleep is on the
 * guest clock (xbox_GuestSleepNs), so with a time warp the count follows a
 * jump at once (TimeWarpTo wakes the sleepers) instead of a millisecond
 * later. One writer only: two threads computing the count could store an
 * older value over a newer one. As in spriteice/xboxrecomp 6f822b0 and
 * Heromachine/xboxrecomp 4e90527 (MIT), which move it off the ack loop the
 * same way. */
static HANDLE g_ke_tick_thread;

/* A KSYSTEM_TIME as the console's clock interrupt writes it: High2Time,
 * LowPart, then High1Time, so a reader that loops "High1, Low, until High1 ==
 * High2" never takes a torn value [NT KeQueryInterruptTime / KiUpdateSystemTime
 * order; ReactOS, idea only]. */
extern ptrdiff_t g_xbox_mem_offset;   /* defined below */

static void ksystem_time_store(uint32_t va, uint64_t t)
{
    volatile uint32_t *p = (volatile uint32_t *)((uintptr_t)va + g_xbox_mem_offset);
    p[2] = (uint32_t)(t >> 32);
#if defined(_MSC_VER) && !defined(__clang__)
    _ReadWriteBarrier();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    p[0] = (uint32_t)t;
#if defined(_MSC_VER) && !defined(__clang__)
    _ReadWriteBarrier();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    p[1] = (uint32_t)(t >> 32);
}

void xbox_KeTimeDataUpdate(void)
{
    /* One reading for the tick and the interrupt time (kernel_hal.c: the
     * count already carries the guest clock's skew, or lockstep's clock). */
    uint64_t ms = xbox_GuestClockMs();
    LARGE_INTEGER st;

    ksystem_time_store(XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME, ms * 10000u);
    xbox_KeQuerySystemTime(&st);
    ksystem_time_store(XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME, (uint64_t)st.QuadPart);
    *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                           + g_xbox_mem_offset) = (uint32_t)ms;
}

static void ke_tick_store(void)
{
    xbox_KeTimeDataUpdate();
}

static DWORD WINAPI ke_tick_thread(LPVOID param)
{
    (void)param;
    xbox_log_thread_role("ke-tick", 0);
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        uint64_t tl0;
        ke_tick_store();
        /* PTIMER's TIME, on the clock the alarm is checked on: D3D reads it
         * to place its alarms (nv2a_ptimer.h). Here for KeTickCount's
         * reason: every millisecond, whatever the GPU is doing. */
        if (g_nv2a_memory && xbox_PtimerOn()) {
            xbox_PtimerPublishNow();
            xbox_PtimerWatch();
        }
        tl0 = xbox_TlNow();
        xbox_GuestSleepNs(1000000u);
        /* RECOMP_TRACE=timeline: each wake, arg how late past its
         * millisecond (us): a late tick is a KeTickCount that stood still. */
        if (tl0) {
            uint64_t t = xbox_HostNowNs(), d = t - tl0;
            xbox_TlInstant("tick", t, d > 1000000u ? (uint32_t)((d - 1000000u) / 1000u) : 0);
        }
    }
    return 0;
}

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    xbox_log_thread_role("nv2a-ack", 0);
    volatile uint32_t *regs = (volatile uint32_t *)param;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
            uint32_t mask = NV2A_ACK[i].busy_mask;
            if (NV2A_ACK[i].offset == NV2A_KICK_REG && g_kick_fast)
                continue;               /* kick_ack, below */
            /* Once the vblank is delivered its two bits belong to the
             * vblank-ack thread (kernel_bridge.c), which clears them on the
             * DPC's ack. Cleared here too, a pass that landed between the
             * vblank and the DPC's read of PMC_INTR_0 took the vblank away
             * from the DPC: no ack, no count, and the title's present at
             * vblank slipped a frame. */
            if (xbox_VblankAckHeld()) {
                if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                    mask &= ~NV2A_ACK_PMC_INTR_PCRTC;
                else if (NV2A_ACK[i].offset == NV2A_ACK_PCRTC_INTR_0)
                    mask &= ~NV2A_ACK_PCRTC_INTR_VBLANK;
            }
            /* The PTIMER alarm's bit, likewise, once the alarm model has
             * raised it (kernel_bridge.c, nv2a_ptimer.h): latched until the
             * DPC's ack, as on hardware. Cleared by a pass, the DPC would
             * find no timer interrupt and D3D's timer callback would not be
             * called: a title that schedules its next tick from the callback
             * stops. */
            if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0 && xbox_PtimerOwned())
                mask &= ~NV2A_PMC_INTR_PTIMER;
            /* Interlocked: the vblank-ack thread and the guest change other
             * bits of the same word meanwhile. */
            if (*r & mask) {
                if (NV2A_ACK[i].offset == 0x008700u)
                    pvideo_note(regs, *r & mask);
                InterlockedAnd((volatile LONG *)r, (LONG)~mask);
                if (NV2A_ACK[i].offset == NV2A_KICK_REG)
                    kick_cleared(nv2a_pb_now_ns());
            }
        }
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        /* DMA_GET used to be set to DMA_PUT here, at the top of the tick,
         * before the scan below had executed anything.
         *
         * GET is what tells the title how far the GPU has consumed, and D3D
         * waits on it before reusing the ring. Reporting "all consumed"
         * while the commands were still unread gave the title permission to
         * overwrite them, and it took it: the executor then read whatever
         * part of the segment had survived, so each pass drew a different
         * subset of the frame. It looks like unstable geometry and is a
         * lost-command race.
         *
         * The advance now happens after the scan, further down, which is
         * also the only ordering that gives the title real back-pressure. */
        fence_mirrors_tick();
        dsp_ack_tick();
        poke_tick();
        counter_mirrors_tick();
        frame_counters_tick();
        framebuffer_probe_tick();
        {
            extern void nv2a_pb_poll(void);
            nv2a_pb_poll();                /* deferred GPU reports */
        }

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        /* Not gated on the trace flag: nv2a_pb_scan is what drives the
         * executor, and it already returns unless RECOMP_PB_SCAN or
         * RECOMP_PB_EXEC asked for it. Gating the call as well meant
         * RECOMP_PB_EXEC on its own did nothing at all, and the executor
         * only ran when someone happened to also be tracing. */
        {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            DWORD now_ms = GetTickCount();
            uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            /* The title wrote its commands before PUT: acquire, so the walk
             * reads them and not older data (arm64 reorders loads). */
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (put != g_scanned_put || (now_ms - last_put_ms) > 2000) {
                /* Survey the segment the title just submitted, once. */
                {
                    extern void nv2a_pb_scan(uint32_t, uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    /* The pushbuffer is a ring, so PUT coming back below
                     * where it was is a wrap, not a rewind. The walk follows
                     * the title's own jump back to the start (nv2a_pb_scan
                     * goes from GET to PUT through jumps), so one call covers
                     * a wrap too.
                     *
                     * It used to scan to the highest PUT seen and then from
                     * the lowest, guessing the ring's bounds. Each lap ends
                     * at a different place, so that dropped the tail of a
                     * lap that ended past the guess, and ran old words from
                     * an earlier lap when it ended short of it. In one
                     * title those old words wrote -9999 into c26, which the title
                     * never leaves there; whether it happened went with
                     * timing. */
                    if (g_scanned_put && put != g_scanned_put) {
                        /* RECOMP_NVR_CAPTURE: the memory the title changed
                         * and this segment, for tools/nvr_replay. */
                        nvr_capture_kick(XBOX_CONTIG_BASE | (g_scanned_put & 0x0FFFFFFFu),
                                         XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                        nv2a_pb_scan(XBOX_CONTIG_BASE | (g_scanned_put & 0x0FFFFFFFu),
                                     XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                        if (put < g_scanned_put && recomp_env(RENV_PB_WRAP_TRACE)) {
                            static unsigned wraps;
                            if (wraps++ < 8)
                                fprintf(stderr, "  [NV2A] pushbuffer wrapped "
                                        "(0x%08X -> 0x%08X)\n", g_scanned_put, put);
                        }
                    }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    /* RECOMP_PB_REPORT_MS shortens it: the report is also
                     * when RECOMP_FB_DUMP writes a frame, and stepping a
                     * scripted pad through a menu needs a picture per
                     * press rather than one every ten seconds. */
                    static long report_ms = -1;
                    if (report_ms < 0) {
                        const char *e = recomp_env(RENV_PB_REPORT_MS);
                        report_ms = e ? atol(e) : 10000;
                        if (report_ms < 100) report_ms = 100;
                    }
                    if (s_nv2a_trace && now_ms - last_report > (uint64_t)report_ms) {
                        last_report = now_ms;
                        nv2a_pb_scan_report();
                    }
                }
                /* Consumed, now that it has actually been executed. */
                {
                    volatile uint32_t *get =
                        (volatile uint32_t *)((char *)regs
                                              + NV2A_USER_DMA_GET);
                    /* Release: the title may reuse the buffer once it sees
                     * GET, so every read of it must be done first. */
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    if (*get != put) {
                        *get = put;
                        /* A lowered wait for GET to reach PUT (D3D's
                         * wait-for-idle) may be sleeping on it. */
                        xbox_SpinWake();
                        xbox_CpuDeviceEvent();  /* cpu=one: GET moved */
                    }
                }
                pgraph_fence_tick(regs);
                g_scanned_put = put; last_put_ms = now_ms;
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves. */
                /* Prefixed with ms since the first such line (GetTickCount, monotonic) and suffixed
                 * with the completed fence, so two hosts' logs can be lined up
                 * by time and by GPU progress (Proton's fence was seen
                 * advancing ~100x slower than macOS's). */
                if (s_nv2a_put_trace) {
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    uint32_t fv = 0;
                    int have_fence = fence_completed(&fv);
                    fprintf(stderr, "  [NV2A] %8lu ms  DMA_PUT = 0x%08X  DMA_GET = "
                            "0x%08X  fence ", xbox_log_ms(),
                            put, g);
                    if (have_fence)
                        fprintf(stderr, "0x%08X", fv);
                    else
                        fprintf(stderr, "-");
                    fprintf(stderr, "%s\n", g == put ? "" : "  (GPU behind)");
                    fflush(stderr);
                }
            }
        }
        if (s_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* KeTickCount: its own thread keeps it (ke_tick_thread); here
         * only if that thread could not be started. */
        if (!g_ke_tick_thread)
            ke_tick_store();
        {
            extern void nv2a_pb_cpu_tick(void);
            nv2a_pb_cpu_tick();         /* RECOMP_TRACE=pb_cpu */
        }

        /* Sleep, don't yield. Sleep(0) is sched_yield on macOS and under
         * Wine, and it returns at once when a core is free, so this loop
         * held a whole core (99% in top on both). A 1 ms tick bounds how
         * long a guest poller waits for an ack. On macOS it also doubled the
         * executor's flip rate (20 -> 41 per s, RECOMP_PB_EXEC=1), with the
         * thread at ~14%. A native Windows host needs timeBeginPeriod(1)
         * for this, as the kernel timer's Sleep(10) already does. */
        if (!g_kick_fast) {
            Sleep(1);
            continue;
        }
        /* RECOMP_FAST_KICK: until the next tick is due (1 ms), poll the
         * KickOff flush and PUT every ~50 us, so a kick is acknowledged as
         * soon as the walker is idle and a new PUT is scanned at once. The
         * rest of the tick keeps its ~1 ms rate or slower. Idle for 200 ms,
         * it is a plain Sleep(1) again. */
        {
            static uint64_t last_active;
            uint64_t t0 = nv2a_pb_now_ns(), now = t0;
            volatile uint32_t *kr =
                (volatile uint32_t *)((char *)regs + NV2A_KICK_REG);
            uint32_t put0 = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            /* BO-282.7: with the frame-time trace on, this wait's time split
             * by whether a guest thread sat in xbox_SpinWait meanwhile. */
            const int idle_split = xbox_FrametimeOn();
            uint64_t idle_prev = t0;
            /* pb_wake: a PUT watch that ran out polls until this (or PUT
             * moves), across ticks: a store landing in a later tick's sleep
             * would wake nobody. */
            static uint64_t carry_until;
            static uint32_t carry_put;
            (void)put0;
            for (;;) {
                uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* as at the scan */
                if (put != g_scanned_put) {
                    last_active = now;
                    break;              /* new work: tick now */
                }
                /* Everything submitted has been executed: the next kick may
                 * go. Never earlier -- see the comment at NV2A_KICK_REG. */
                if (*kr & NV2A_KICK_BIT) {
                    *kr &= ~NV2A_KICK_BIT;
                    kick_cleared(now);
                    last_active = now;
                    /* pb_wake: the guest stores PUT next, and no pass of
                     * a lowered loop follows that store to wake us. */
                    if (g_pb_wake) {
                        if (!pb_watch_put((const volatile uint32_t *)
                                          ((char *)regs + NV2A_USER_DMA_PUT), put)) {
                            carry_put = put;
                            carry_until = nv2a_pb_now_ns() + PB_WAKE_CARRY_NS;
                        }
                        now = nv2a_pb_now_ns();
                        continue;
                    }
                }
                /* BO-282.7: whose turn the wait is (the frame-time trace's
                 * idle split; a few loads and an add). */
                if (idle_split) {
                    if (now > idle_prev)
                        xbox_IdleSplitAdd(now - idle_prev, g_xbox_spin_waiters > 0,
                                          g_xbox_spin_wait_va);
                    idle_prev = now;
                }
                if (now - t0 >= 1000000ull)
                    break;
                /* pb_wake: sleep until poked, to the tick's end at most.
                 * Not while hr_spin (below) holds the CPU clock up, and not
                 * while a missed PUT watch is carried (poll instead). */
                if (g_pb_wake && !nv2a_pb_idle_spin()
                        && !(carry_until && put == carry_put && now < carry_until)) {
                    uint64_t left = 1000000ull - (now - t0);
                    carry_until = 0;
                    if (pb_wake_sleep((DWORD)((left + 999999u) / 1000000u))) {
                        g_pb_misses_in_row = 0;     /* a poke: the loops are lowered */
                    } else if (pb_work_pending()) {
                        /* The timeout found work: stored without a poke. */
                        __atomic_fetch_add(&g_pbw_misses, 1, __ATOMIC_RELAXED);
                        if (++g_pb_misses_in_row >= PB_WAKE_MISS_LIMIT) {
                            g_pb_wake = 0;
                            fprintf(stderr, "[PB-WAKE] %d kicks in a row found only by the"
                                    " 1 ms timeout: the title's KickOff spin is not"
                                    " lowered (tools.recomp --spin-waits); polling as"
                                    " without pb_wake\n", PB_WAKE_MISS_LIMIT);
                        }
                    }
                    now = nv2a_pb_now_ns();
                    continue;
                }
                if (now - last_active > 200000000ull) {
                    Sleep(1);
                    break;
                }
                /* hr_spin (default on, the host grid only): poll without
                 * sleeping (nv2a_pb_exec.c, hr_spin_asked). */
                if (nv2a_pb_idle_spin())
                    xbox_CpuRelax();
                else
                    kick_nap_us(50);
                now = nv2a_pb_now_ns();
            }
        }
    }
    return 0;
}

static void xbox_Nv2aAckStart(void)
{
    dsp_ack_init();
    poke_init();
    g_nv2a_ack_stop = 0;
    pb_wake_init();
    ke_tick_store();
    g_ke_tick_thread = CreateThread(NULL, 0, ke_tick_thread, NULL, 0, NULL);
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    xbox_Nv2aKickStart(g_nv2a_memory);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;

/* Toolkit region placement (xbox_memory_layout.h). The initial values are the
 * small-image layout; xbox_MemoryLayoutInit recomputes them from the image. */
uint32_t g_xbox_region_base = XBOX_REGION_MIN;
uint32_t g_xbox_stack_base  = XBOX_REGION_MIN + XBOX_REGION_STACK_OFF;
uint32_t g_xbox_stack_size  = 8u * 1024 * 1024;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            recomp_icall_trace_publish();   /* this thread's, the caller's */
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status, as the Xbox kernel starts every thread: CW 0x027F
 * (every exception masked, round to nearest, 53-bit precision) and MXCSR
 * 0x1F80, written into the new thread's FXSAVE area whatever the creating
 * thread runs with (the retail kernel: two sites store exactly that
 * pair). Not 0x037F, FNINIT's value: the CRT's maths routines compare the
 * control word against 0x027F to take their fast path, and _controlfp
 * reports 53 bits. The double-backed stack computes the same under either
 * (RECOMP_FP_PC narrows only for PC=24). Thread-local with an initialiser,
 * so each host thread starts here, as each guest thread does. */
RECOMP_TLS uint16_t g_fp_control_word = 0x027Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

/* The SEH half of the CRT's longjmp, which the native jump skips (the
 * guest's own longjmp body never runs when a native slot answers). Without
 * it a longjmp out of a __try left fs:[0] on a dead frame and never ran the
 * __finally blocks between. As MSVC's longjmp does [guess: the x86 CRT's
 * longjmp, as Xrecomp reads it; not checked against an Xbox title]:
 *   - global: if the buffer's registration (+0x18) is not the chain head,
 *     RtlUnwind to it -- every frame above runs its unwind handler;
 *   - local: in the setjmp caller's own frame, the try levels entered after
 *     the setjmp: a _setjmp3 buffer ('VC20' cookie at +0x20) names an
 *     unwind function (+0x24) called with the buffer; otherwise EH3's
 *     _local_unwind2 down to the saved try level (+0x1C).
 * A registration that is not on the chain is a buffer whose frame is gone:
 * nothing is unwound. Ported from MisterAlex95/Xrecomp 2127f534
 * src/kernel/xbox_seh.c xbox_SehLongjmpUnwind (MIT, sweep L208, 176bb805). */
#define JB_EBP          0x00u
#define JB_EIP          0x14u
#define JB_REGISTRATION 0x18u
#define JB_TRYLEVEL     0x1Cu
#define JB_COOKIE       0x20u
#define JB_UNWINDFUNC   0x24u
#define JB_VC20         0x56433230u
#define JB_MAX_FRAMES   256

typedef void (*jb_guest_fn)(void);
jb_guest_fn recomp_lookup(uint32_t xbox_va);
jb_guest_fn recomp_lookup_manual(uint32_t xbox_va);

#define JB32(va) (*(uint32_t *)((uintptr_t)(uint32_t)(va) + g_memory_offset))

static int jb_on_chain(uint32_t reg)
{
    uint32_t r = JB32(g_fs_base);
    int n;
    for (n = 0; n < JB_MAX_FRAMES && r && r != XBOX_SEH_END_OF_CHAIN; n++) {
        if (r == reg)
            return 1;
        r = JB32(r);
    }
    return 0;
}

/* Guest code at va, cdecl, nargs dwords, with the frame's ebp. */
static int jb_call_guest(uint32_t va, const uint32_t *args, int nargs, uint32_t ebp)
{
    jb_guest_fn fn = va ? recomp_lookup_manual(va) : NULL;
    uint32_t esp0 = g_esp, ebp0 = g_ebp, seh_ebp0 = g_seh_ebp;
    int i;

    if (!fn && va)
        fn = recomp_lookup(va);
    if (!fn)
        return 0;
    for (i = nargs - 1; i >= 0; i--) {
        g_esp -= 4;
        JB32(g_esp) = args[i];
    }
    g_esp -= 4;
    JB32(g_esp) = 0;                        /* return address */
    g_ebp = g_seh_ebp = ebp;
    fn();
    g_esp = esp0;
    g_ebp = ebp0;
    g_seh_ebp = seh_ebp0;
    return 1;
}

static void jb_local_unwind2(uint32_t reg, uint32_t stop)
{
    uint32_t scope = JB32(reg + 8);
    int guard;

    for (guard = 0; guard < JB_MAX_FRAMES; guard++) {
        uint32_t tl = JB32(reg + 0xC), ent;

        if (tl == 0xFFFFFFFFu || tl == stop || tl > 0xFFFFu)
            break;
        ent = scope + tl * 12u;
        JB32(reg + 0xC) = JB32(ent);        /* the enclosing level first */
        if (JB32(ent + 4))
            continue;                       /* an __except: nothing to run */
        if (!jb_call_guest(JB32(ent + 8), NULL, 0, reg + 0x10)) {
            fprintf(stderr, "  [SEH] longjmp: __finally 0x%08X of frame 0x%08X"
                            " is not lifted; skipped\n", JB32(ent + 8), reg);
            fflush(stderr);
        }
    }
}

void recomp_longjmp_unwind(uint32_t buf)
{
    uint32_t reg, head;

    if (!g_fs_base)
        return;
    reg  = JB32(buf + JB_REGISTRATION);
    head = JB32(g_fs_base);
    if (reg != head) {
        if (reg != XBOX_SEH_END_OF_CHAIN && !jb_on_chain(reg))
            return;
        xbox_SehUnwind(reg == XBOX_SEH_END_OF_CHAIN ? 0 : reg, 0, JB32(buf + JB_EIP));
        JB32(g_fs_base) = reg;
    }
    if (reg == 0 || reg == XBOX_SEH_END_OF_CHAIN)
        return;
    if (JB32(buf + JB_COOKIE) == JB_VC20) {
        uint32_t fn = JB32(buf + JB_UNWINDFUNC);
        if (fn && !jb_call_guest(fn, &buf, 1, JB32(buf + JB_EBP))) {
            fprintf(stderr, "  [SEH] longjmp: unwind function 0x%08X is not lifted;"
                            " the setjmp caller's try levels are not unwound\n", fn);
            fflush(stderr);
        }
        return;
    }
    jb_local_unwind2(reg, JB32(buf + JB_TRYLEVEL));
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The SEH frames the jump abandons, before the registers move. */
        recomp_longjmp_unwind(buf_va);

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* ---- C++ catch continuations -------------------------------------------
 *
 * MarkPremier/xboxrecomp 3f45f572 (MIT). The same problem as longjmp,
 * reached through MSVC's C++ exception handling. Once a catch funclet has
 * run, the CRT's _JumpToContinuation reloads esp and ebp for the function
 * that owns the try and jumps into the middle of it. The recompiled frames
 * between the throw and that function are still on the native stack, and
 * the continuation is not a function entry at all.
 *
 * So every function with a try block takes a native anchor right where it
 * links its EH registration into fs:[0] (tools/recomp/cxx_eh.py), keyed by
 * that registration's guest address, and the continuation becomes a longjmp
 * back to it. The resumed function then branches to g_eh_target.
 *
 * Registrations live in guest stack frames, which nest. A new one at address
 * A means every anchor below A belongs to a frame that has already returned.
 */
#define RECOMP_EH_ANCHORS 64

typedef struct {
    uint32_t        frame_va;
    const uint32_t *targets;   /* __except blocks (EH3), 0-terminated; NULL: C++ */
    int             fault_depth;
    jmp_buf         native;
} recomp_eh_anchor_slot;

static RECOMP_TLS recomp_eh_anchor_slot s_eh[RECOMP_EH_ANCHORS];
static RECOMP_TLS int                   s_eh_used;
RECOMP_TLS uint32_t g_eh_target;
/* Host-fault trampolines this thread is inside (xbox_seh.c, RECOMP_SEH=2).
 * A resume out of one leaves its saved context behind, so each anchor
 * records the depth it was taken at and a resume puts it back. */
RECOMP_TLS int g_seh_fault_depth;

jmp_buf *recomp_seh_anchor(uint32_t frame_va, const uint32_t *targets)
{
    while (s_eh_used > 0 && s_eh[s_eh_used - 1].frame_va <= frame_va)
        s_eh_used--;                      /* dead frames, or this one re-armed */
    if (s_eh_used >= RECOMP_EH_ANCHORS) {
        /* Deeper than any real try nesting: drop the outermost. */
        memmove(&s_eh[0], &s_eh[1], sizeof(s_eh[0]) * (RECOMP_EH_ANCHORS - 1));
        s_eh_used = RECOMP_EH_ANCHORS - 1;
    }
    s_eh[s_eh_used].frame_va    = frame_va;
    s_eh[s_eh_used].targets     = targets;
    s_eh[s_eh_used].fault_depth = g_seh_fault_depth;
    return &s_eh[s_eh_used++].native;
}

jmp_buf *recomp_eh_anchor(uint32_t frame_va)
{
    return recomp_seh_anchor(frame_va, NULL);
}

/* An EH3 anchor resumes only at one of its own __except blocks. Anchors are
 * never disarmed when their function returns -- the next one at or above the
 * same address replaces them -- so a jump that names a frame whose function
 * took no anchor (or another function's frame at the same address) must not
 * reach a dead jmp_buf. */
static int eh_anchor_takes(const recomp_eh_anchor_slot *a, uint32_t target)
{
    const uint32_t *t;

    if (!a->targets)
        return 1;
    for (t = a->targets; *t; t++)
        if (*t == target)
            return 1;
    return 0;
}

int (recomp_eh_continue)(uint32_t target, uint32_t frame_va)
{
    int i;

    for (i = s_eh_used - 1; i >= 0; i--) {
        if (s_eh[i].frame_va != frame_va)
            continue;
        if (!eh_anchor_takes(&s_eh[i], target))
            break;
        /* g_esp was already reloaded from the frame by the lifted
         * _JumpToContinuation (and written back); ebp is a C local, so hand
         * it over too. */
        g_seh_ebp   = g_ebp;
        g_eh_target = target;
        s_eh_used   = i + 1;
        g_seh_fault_depth = s_eh[i].fault_depth;
        longjmp(s_eh[i].native, 1);
    }
    fprintf(stderr, "  [EH] no anchor for frame 0x%08X (continuation 0x%08X)\n",
            frame_va, target);
    fflush(stderr);
    return 0;
}

void recomp_eh_lost(uint32_t target)
{
    fprintf(stderr, "  [EH] continuation 0x%08X is not a label in its function\n",
            target);
    fflush(stderr);
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

static uint32_t *s_watchdog_esp;
/* The other guest registers are thread-local too, so the watchdog has to be
 * handed the guest thread's copies rather than reading its own -- which are
 * always zero, and read as "every register is null" at exactly the moment the
 * registers are the thing being asked about. */
static uint32_t *s_watchdog_regs[6];
/* The indirect-call ring is per thread as well (recomp_types.h): the guest
 * thread's, for the same reason. */
static uint32_t *s_watchdog_icall_ring;
static uint64_t *s_watchdog_icall_count;
static unsigned  s_watchdog_secs;

/* Can RECOMP_PEEK dereference this guest address?
 *
 * It used to accept only the first 64 MB, which reads as "RAM" but is not the
 * question -- every window this file maps is mapped at va + g_memory_offset,
 * so the register apertures are just as dereferenceable as RAM is. Rejecting
 * them silently printed nothing for an address that was perfectly readable,
 * and a hang spinning on a GPU register is exactly the case where the value
 * that matters lives at 0xFD......  Peeking one is how the busy-wait in
 * DDS9's pushbuffer reserve was pinned to a DMA pointer rather than a flag.
 *
 * Every window is checked against its own pointer, because they are mapped
 * independently and any of them can be absent for this run. The 4 is the
 * width of the read below: an address one or two bytes short of the end is
 * inside the window and still faults. */
static int peek_readable(uint32_t va)
{
    struct { const void *mapped; uint32_t base; uint64_t size; } win[] = {
        { g_memory_base,   XBOX_BASE_ADDRESS, (uint64_t)g_memory_size },
        { g_contig_memory, XBOX_CONTIG_BASE,  XBOX_CONTIG_SIZE },
        /* The tiled aperture is the contiguous window again, and the view
         * D3D hands out for vertex buffers and surfaces: a watch on a
         * 0xF... address is the only one that sees those writes, since a
         * protection on one view does not trap writes through another. */
        { g_tiled_view,    XBOX_TILED_BASE,
          xbox_TiledApertureSize() < XBOX_CONTIG_SIZE
              ? (uint64_t)xbox_TiledApertureSize() : XBOX_CONTIG_SIZE },
        { g_nv2a_memory,   XBOX_NV2A_BASE,    XBOX_NV2A_SIZE },
        { g_mcpx_memory,   XBOX_MCPX_BASE,    XBOX_MCPX_SIZE },
        { g_flash_memory,  XBOX_FLASH_BASE,   XBOX_FLASH_SIZE },
    };
    size_t i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        if (!win[i].mapped || !win[i].size)
            continue;
        if (va >= win[i].base
                && (uint64_t)va + 4 <= (uint64_t)win[i].base + win[i].size)
            return 1;
    }
    return 0;
}

/* ---- RECOMP_WATCH: name the guest code that changes a guest dword -------
 *
 * A peek says a value changed between two samples. It does not say who
 * changed it, and for a value produced deep inside a middleware layer that
 * is the only question that matters -- reading the lifted C outwards from
 * the write is guesswork, and reading it inwards from the caller is worse.
 *
 * Same mechanism as the AC'97 trap above: make the page read-only, catch the
 * write, single-step it, then report. What it adds is the guest call chain,
 * scanned off the guest stack the way the watchdog does, which turns "the
 * mask became 4" into a list of addresses to go and read.
 *
 * Off unless RECOMP_WATCH is set. Costs a page fault per write to that page,
 * so it is a bring-up tool and says so.
 */
static uint32_t g_watch_va;
static void    *g_watch_page;
static uint32_t g_watch_last;
static void    *g_watch_veh;
static RECOMP_TLS int s_watch_stepping;
/* The contiguous window and the tiled aperture are two views of one set of
 * pages, and a title writes a vertex buffer through whichever pointer D3D
 * gave it. A protection sits on one view only, so the dword's page in the
 * other view is protected too (Win32). */
#if defined(_WIN32)
static void    *g_watch_alias;
/* Threads between the fault and its single-step, when the pages are open:
 * the re-arm thread leaves them alone then. */
static volatile LONG s_watch_open;
#endif

/* A plausible guest code address: inside the image's executable sections,
 * as recorded from the section headers at load. */
static int watch_is_code(uint32_t va)
{
    return va >= g_xbox_code_lo && va < g_xbox_code_hi;
}

static void watch_report(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t now = *(const uint32_t *)(mem + g_watch_va);
    uint32_t esp = g_esp, i, shown = 0;

    if (now == g_watch_last)
        return;
    fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (esp=%08X)\n",
            g_watch_va, g_watch_last, now, esp);
    g_watch_last = now;

    /* Return addresses the recompiled code pushed, innermost first. Values
     * that merely look like code get printed too -- the chain is a lead, not
     * a proof, and saying so is cheaper than a stack walk that cannot be
     * done without frame information the lift does not keep. */
    for (i = 0; esp && i < 256u && shown < 12u; i++) {
        uint32_t slot = esp + i * 4u;
        uint32_t v;
        if (!peek_readable(slot))
            break;
        v = *(const uint32_t *)(mem + slot);
        if (watch_is_code(v)) {
            fprintf(stderr, "         [esp+%-4u] %08X\n", i * 4u, v);
            shown++;
        }
    }

    /* RECOMP_WATCH_RAW also prints the frame unfiltered. The filtered chain
     * answers "who wrote this"; the raw frame answers "to what object", which
     * is the next question every time -- saved registers and pointer
     * arguments live there and look nothing like code. */
    if (recomp_env(RENV_WATCH_RAW)) {
        for (i = 0; esp && i < 24u; i++) {
            uint32_t slot = esp + i * 4u;
            if (!peek_readable(slot))
                break;
            fprintf(stderr, "         raw[esp+%-4u] %08X\n", i * 4u,
                    *(const uint32_t *)(mem + slot));
        }
    }
    /* The RECOMP_PEEK globals, sampled at the write: a writer that stores a
     * value computed from shared state (a vertex light baked from the light
     * list) is only explained by what that state held at the moment, and the
     * chain alone cannot say. */
    xbox_PeekSample("watch");
    fflush(stderr);
}

#if defined(_WIN32)
static int watch_protect_pages(DWORD prot)
{
    DWORD old;
    int ok = VirtualProtect(g_watch_page, 4096, prot, &old) != 0;
    if (g_watch_alias && !VirtualProtect(g_watch_alias, 4096, prot, &old))
        ok = 0;
    return ok;
}

/* MmSetAddressProtect (D3D sets write-combining on a new vertex buffer) and
 * a title's own NtProtectVirtualMemory go through VirtualProtect and take
 * the trap off the page, silently: a watch armed at init then saw none of
 * the writes that mattered. Put it back every 20 ms, and say so, since a
 * write in the window went unreported. */
static DWORD WINAPI watch_rearm_thread(LPVOID unused)
{
    static int said, stuck;
    (void)unused;
    while (g_watch_page) {
        void *pages[2];
        int i, reset = 0;
        uint32_t now;
        Sleep(20);
        /* A write that reached the dword with no trap: through a view the
         * watch does not cover, or while a faulting thread held the pages
         * open. Reported without a chain, so it is at least not silent. */
        now = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                  + g_watch_va);
        if (now != g_watch_last) {
            fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (untrapped, seen"
                            " by the re-arm thread; pages %s)\n",
                    g_watch_va, g_watch_last, now,
                    s_watch_open ? "open" : "closed");
            fflush(stderr);
            g_watch_last = now;
        }
        /* A thread between its fault and its step keeps the pages open; one
         * that never steps (its trap flag lost to a context switch or a
         * nested exception) would keep them open for good. Close them. */
        if (s_watch_open) {
            if (++stuck == 50) {
                fprintf(stderr, "  WATCH: the pages have been open for 1 s"
                                " (%ld threads mid-step); closing them\n",
                        (long)s_watch_open);
                fflush(stderr);
                InterlockedExchange(&s_watch_open, 0);
                stuck = 0;
            }
        } else {
            stuck = 0;
        }
        pages[0] = g_watch_page;
        pages[1] = g_watch_alias;
        for (i = 0; i < 2; i++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!pages[i] || s_watch_open)
                continue;
            if (VirtualQuery(pages[i], &mbi, sizeof mbi)
                    && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY
                                       | PAGE_EXECUTE_READWRITE
                                       | PAGE_EXECUTE_WRITECOPY))) {
                DWORD old;
                if (VirtualProtect(pages[i], 4096, PAGE_READONLY, &old))
                    reset++;
            }
        }
        if (reset && said++ < 8) {
            fprintf(stderr, "  WATCH: the page protection was taken off"
                            " (%d view%s); re-armed, value now %08X\n",
                    reset, reset > 1 ? "s" : "",
                    *(const uint32_t *)((const uint8_t *)g_memory_offset
                                        + g_watch_va));
            fflush(stderr);
        }
    }
    return 0;
}
#endif

static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_watch_page)
        return EXCEPTION_CONTINUE_SEARCH;

    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        s_watch_stepping = 0;
        watch_report();
        watch_protect_pages(PAGE_READONLY);
        InterlockedDecrement(&s_watch_open);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if ((fault >= (uintptr_t)g_watch_page
                && fault < (uintptr_t)g_watch_page + 4096)
            || (g_watch_alias && fault >= (uintptr_t)g_watch_alias
                && fault < (uintptr_t)g_watch_alias + 4096)) {
            InterlockedIncrement(&s_watch_open);
            if (!watch_protect_pages(PAGE_READWRITE)) {
                InterlockedDecrement(&s_watch_open);
                return EXCEPTION_CONTINUE_SEARCH;
            }
            s_watch_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. POSIX arms its own
     * signal handler below and reports from it. */
    (void)ep;
    (void)watch_report;
    (void)s_watch_stepping;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32)
/* POSIX: no single-step from a signal handler on arm64, so the trap is
 * "fault, unprotect, re-protect later". The fault names the writer: lifted
 * calls are native calls, so the host stack at the fault is the guest call
 * chain (sub_XXXXXXXX frames). A helper thread re-protects the page a moment
 * later and prints which watched dwords changed in that window. A write by
 * another thread inside the window is seen in the diff but not attributed.
 *
 * RECOMP_WATCH_LEN=<bytes> (default 4, clamped to the host page) widens the range,
 * so the fields of one heap object can be watched at once. Writes through
 * the contiguous-window alias go to a different host mapping and are not
 * trapped. */
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include "../platform/xr_log.h"   /* the print gate (also force-included) */

static uint32_t g_watch_len = 4;
static uintptr_t g_watch_hpage, g_watch_hsize;   /* host page (16 KB on arm64 Darwin) */
static uint32_t g_watch_snap[4096];
static volatile int g_watch_open;     /* page is RW, re-protect pending */
static struct sigaction g_watch_prev_bus, g_watch_prev_segv;

static void watch_sym(void *pc, const char *tag, int n)
{
    Dl_info di;
    if (pc && dladdr(pc, &di) && di.dli_sname)
        fprintf(stderr, "         %s%-2d %s+0x%lX\n", tag, n, di.dli_sname,
                (unsigned long)((uintptr_t)pc - (uintptr_t)di.dli_saddr));
    else
        fprintf(stderr, "         %s%-2d %p\n", tag, n, pc);
}

static void watch_posix_stack(void *ucv)
{
#if defined(__APPLE__) && defined(__aarch64__)
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
    uintptr_t prev = 0;
    int n = 0, reps = 0, depth = 0;
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__pc, "#", n++);
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__lr, "#", n++);
    /* RECOMP_WATCH_DEPTH frames (default 14); identical consecutive return
     * addresses (recursion) are folded into one line with a count. */
    {
        const char *dv = recomp_env(RENV_WATCH_DEPTH);
        depth = dv && *dv ? atoi(dv) : 14;
    }
    while (n < depth && fp && (fp & 7) == 0) {
        uintptr_t next = ((const uintptr_t *)fp)[0];
        uintptr_t ret = ((const uintptr_t *)fp)[1];
        if (ret && ret == prev) {
            reps++;
        } else if (ret) {
            if (reps)
                fprintf(stderr, "            (previous frame x%d more)\n",
                        reps);
            reps = 0;
            watch_sym((void *)ret, "#", n++);
            prev = ret;
        }
        if (next <= fp)
            break;
        fp = next;
    }
    if (reps)
        fprintf(stderr, "            (previous frame x%d more)\n", reps);
#else
    (void)ucv;
    fprintf(stderr, "         (host stack not available on this host)\n");
#endif
}

static void watch_posix_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;
    uintptr_t page = g_watch_hpage;
    struct sigaction *prev;

    if (g_watch_page && fault >= page && fault < page + g_watch_hsize) {
        uintptr_t lo = (uintptr_t)g_memory_offset + g_watch_va;
        if (fault >= lo && fault < lo + g_watch_len) {
            fprintf(stderr, "[WATCH] write to %08X (+0x%X) esp=%08X\n",
                    (uint32_t)(fault - (uintptr_t)g_memory_offset),
                    (unsigned)(fault - lo), g_esp);
            watch_posix_stack(ucv);
            fflush(stderr);
        }
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ | PROT_WRITE);
        g_watch_open = 1;
        return;   /* re-executes the store, now allowed */
    }

    prev = sig == SIGBUS ? &g_watch_prev_bus : &g_watch_prev_segv;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucv);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);   /* returning re-faults and dies by the signal */
}

static void watch_posix_diff(void)
{
    const uint32_t *cur = (const uint32_t *)((const uint8_t *)g_memory_offset
                                             + g_watch_va);
    uint32_t i, n = (g_watch_len + 3) / 4;
    for (i = 0; i < n; i++) {
        if (cur[i] != g_watch_snap[i]) {
            fprintf(stderr, "[WATCH] [%08X] %08X -> %08X\n",
                    g_watch_va + i * 4, g_watch_snap[i], cur[i]);
            g_watch_snap[i] = cur[i];
        }
    }
    fflush(stderr);
}

static void *watch_posix_reprotect(void *unused)
{
    struct timespec ts = { 0, 200 * 1000 };   /* 200 us window */
    (void)unused;
    for (;;) {
        nanosleep(&ts, NULL);
        if (!g_watch_open)
            continue;
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ);
        g_watch_open = 0;
        watch_posix_diff();
    }
    return NULL;
}

static int watch_posix_arm(void)
{
    struct sigaction sa;
    pthread_t th;
    const char *len = recomp_env(RENV_WATCH_LEN);
    uint32_t room;

    g_watch_hsize = (uintptr_t)sysconf(_SC_PAGESIZE);
    g_watch_hpage = ((uintptr_t)g_memory_offset + g_watch_va)
                    & ~(g_watch_hsize - 1);
    room = (uint32_t)(g_watch_hpage + g_watch_hsize
                      - ((uintptr_t)g_memory_offset + g_watch_va));
    if (room > sizeof g_watch_snap)
        room = sizeof g_watch_snap;
    if (len && *len)
        g_watch_len = (uint32_t)strtoul(len, NULL, 0);
    if (!g_watch_len)
        g_watch_len = 4;
    if (g_watch_len > room)
        g_watch_len = room;
    memcpy(g_watch_snap, (const uint8_t *)g_memory_offset + g_watch_va,
           (g_watch_len + 3) & ~3u);

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = watch_posix_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGBUS, &sa, &g_watch_prev_bus) != 0
            || sigaction(SIGSEGV, &sa, &g_watch_prev_segv) != 0)
        return 0;
    if (pthread_create(&th, NULL, watch_posix_reprotect, NULL) != 0)
        return 0;
    pthread_detach(th);
    if (mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ) != 0)
        return 0;
    fprintf(stderr, "  WATCH: writes to %u bytes at 0x%08X are trapped "
                    "(POSIX, current %08X)\n", g_watch_len, g_watch_va,
            g_watch_last);
    fflush(stderr);
    return 1;
}
#endif /* !_WIN32 */

/* The target, which may be reached through pointers that do not exist yet.
 *
 * "[[0x006DF414]]+0x14" is two dereferences and an offset: the interesting
 * field of a heap object whose address changes run to run, but which is
 * always reachable from a static one. Without this the only way to watch such
 * a field is to learn its address from one run and hope the allocator repeats
 * it, which it does not. */
static unsigned g_watch_derefs;
static uint32_t g_watch_root;
static uint32_t g_watch_off;

static int watch_resolve(uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t a = g_watch_root;
    unsigned k;

    for (k = 0; k < g_watch_derefs; k++) {
        if (!peek_readable(a))
            return 0;
        a = *(const uint32_t *)(mem + a);
        if (!a)
            return 0;
    }
    a += g_watch_off;
    if (!peek_readable(a))
        return 0;
    *out = a;
    return 1;
}

static int watch_arm(uint32_t va);

/* Poll until the chain resolves, then arm. Twenty milliseconds, because the
 * object appears once during bring-up and never again -- this thread exists
 * for a few seconds and then does nothing for the rest of the run. */
static DWORD WINAPI watch_resolver(LPVOID unused)
{
    unsigned tries;

    (void)unused;
    for (tries = 0; tries < 15000u && !g_watch_page; tries++) {
        uint32_t va;
        if (watch_resolve(&va) && watch_arm(va))
            return 0;
        Sleep(20);
    }
    if (!g_watch_page)
        fprintf(stderr, "  WATCH: %u-deep chain from 0x%08X never resolved\n",
                g_watch_derefs, g_watch_root);
    return 0;
}

/* Arm the write watch on an address found at run time (a title's own
 * diagnostics); RECOMP_WATCH_LEN still sets the length. 0 if one is already
 * armed or the address is not mapped. */
int xbox_WatchArm(uint32_t va)
{
    if (g_memory_base == NULL || g_watch_page)
        return 0;
    return watch_arm(va);
}

void xbox_WatchInit(void)
{
    const char *spec = recomp_env(RENV_WATCH);
    const char *q;
    char *endp;

    if (!spec || !*spec || g_memory_base == NULL || g_watch_page)
        return;

    for (q = spec; *q == '['; q++)
        g_watch_derefs++;
    g_watch_root = (uint32_t)strtoul(q, &endp, 0);
    while (*endp == ']')
        endp++;
    if (*endp == '+')
        g_watch_off = (uint32_t)strtoul(endp + 1, NULL, 0);

    if (g_watch_derefs) {
        fprintf(stderr, "  WATCH: resolving %u-deep chain from 0x%08X "
                        "+0x%X\n", g_watch_derefs, g_watch_root, g_watch_off);
        CloseHandle(CreateThread(NULL, 0, watch_resolver, NULL, 0, NULL));
        return;
    }
    watch_arm(g_watch_root + g_watch_off);
}

static int watch_arm(uint32_t va)
{
    DWORD old;

    g_watch_va = va;
    if (!peek_readable(g_watch_va)) {
        fprintf(stderr, "  WATCH: 0x%08X is not in a mapped window; "
                        "not armed\n", g_watch_va);
        return 0;
    }
    g_watch_last = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                       + g_watch_va);
    /* The page holding the guest dword, in host terms. */
    g_watch_page = (void *)(((uintptr_t)((const uint8_t *)g_memory_offset
                                         + g_watch_va)) & ~(uintptr_t)4095);
#if !defined(_WIN32)
    (void)old;
    if (!watch_posix_arm()) {
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    return 1;
#else
    /* The same page in the other view of the contiguous pages. */
    g_watch_alias = NULL;
    if (g_tiled_view && g_contig_memory) {
        uint32_t tiled_size = xbox_TiledApertureSize() < XBOX_CONTIG_SIZE
                            ? (uint32_t)xbox_TiledApertureSize()
                            : (uint32_t)XBOX_CONTIG_SIZE;
        if (va >= XBOX_CONTIG_BASE && va - XBOX_CONTIG_BASE < tiled_size)
            g_watch_alias = (uint8_t *)g_tiled_view + (va - XBOX_CONTIG_BASE);
        else if (va >= XBOX_TILED_BASE && va - XBOX_TILED_BASE < tiled_size)
            g_watch_alias = (uint8_t *)g_contig_memory + (va - XBOX_TILED_BASE);
        g_watch_alias = (void *)((uintptr_t)g_watch_alias & ~(uintptr_t)4095);
    }
    g_watch_veh = AddVectoredExceptionHandler(1, watch_veh);
    if (!g_watch_veh || !watch_protect_pages(PAGE_READONLY)) {
        if (g_watch_veh) {
            RemoveVectoredExceptionHandler(g_watch_veh);
            g_watch_veh = NULL;
        }
        g_watch_page = NULL;
        g_watch_alias = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    (void)old;
    fprintf(stderr, "  WATCH: writes to the page of 0x%08X are trapped "
                    "(current %08X%s)\n", g_watch_va, g_watch_last,
            g_watch_alias ? ", both views of the contiguous pages" : "");
    fflush(stderr);
    CloseHandle(CreateThread(NULL, 0, watch_rearm_thread, NULL, 0, NULL));
    return 1;
#endif
}

/* Print the RECOMP_PEEK globals. Shared, because the two moments worth
 * sampling are a hang and an early exit, and only the first had it: a title
 * whose main() returns during init never reaches the watchdog, so the one
 * question that mattered -- which of its init calls failed -- was the one the
 * tooling could not answer. Silent unless RECOMP_PEEK is set. */
void xbox_PeekSample(const char *label)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    const char *spec = recomp_env(RENV_PEEK);
    char buf[256], *q, *end;

    if (!spec || !*spec || g_memory_base == NULL)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    fprintf(stderr, "  %s:", label ? label : "peek");
    for (q = buf; *q; ) {
        /* "[[0x006DF414]]+0x14" follows two pointers and adds an offset.
         * The fields worth watching during bring-up are usually inside heap
         * objects whose addresses change run to run but which are always
         * reachable from a static one, and a peek that cannot follow a
         * pointer cannot see them at all. */
        unsigned derefs = 0, k;
        unsigned long va;
        uint32_t a;
        int ok = 1;

        while (*q == '[') { derefs++; q++; }
        va = strtoul(q, &end, 0);
        if (end == q)
            break;
        while (*end == ']')
            end++;
        a = (uint32_t)va;
        for (k = 0; k < derefs && ok; k++) {
            if (!peek_readable(a) || !(a = *(const uint32_t *)(mem + a)))
                ok = 0;
        }
        if (*end == '+')
            a += (uint32_t)strtoul(end + 1, &end, 0);
        if (ok && peek_readable(a))
            fprintf(stderr, " [%08X]=%08X", a, *(const uint32_t *)(mem + a));
        else
            fprintf(stderr, " [%08X]=??", a);
        q = (*end == ',') ? end + 1 : end;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    xbox_log_thread_role("watchdog", 0);
    const uint8_t *mem;
    uint32_t esp, i;

    (void)unused;
    Sleep(s_watchdog_secs * 1000u);

    mem = (const uint8_t *)g_memory_offset;
    esp = s_watchdog_esp ? *s_watchdog_esp : 0;
    fprintf(stderr, "[WATCHDOG] no exit after %us; guest esp=0x%08X\n"
            "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            s_watchdog_secs, esp,
            s_watchdog_regs[0] ? *s_watchdog_regs[0] : 0,
            s_watchdog_regs[1] ? *s_watchdog_regs[1] : 0,
            s_watchdog_regs[2] ? *s_watchdog_regs[2] : 0,
            s_watchdog_regs[3] ? *s_watchdog_regs[3] : 0,
            s_watchdog_regs[4] ? *s_watchdog_regs[4] : 0,
            s_watchdog_regs[5] ? *s_watchdog_regs[5] : 0);
    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        /* The guest thread's own ring and count when the run uses the
         * per-thread trace; the shared one when its generated code was built
         * with RECOMP_ICALL_TRACE_SHARED (the per-thread count stays 0). */
        uint64_t n = s_watchdog_icall_count ? *s_watchdog_icall_count : 0;
        if (n) {
            fprintf(stderr, "  icalls so far (guest thread): %llu\n",
                    (unsigned long long)n);
            fprintf(stderr, "  recent ICALL targets:");
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X",
                        s_watchdog_icall_ring[((uint32_t)n + k) & 15]);
        } else {
            fprintf(stderr, "  icalls so far: %llu\n",
                    (unsigned long long)g_icall_count);
            fprintf(stderr, "  recent ICALL targets:");
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx + k) & 15]);
        }
        fprintf(stderr, "\n");
    }
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    xbox_PeekSample("peek");
    /* The pushbuffer pointers, unconditionally.
     *
     * "Extend the table as more handshakes turn up -- run the title and the
     * watchdog sample will name the register" is only true if the sample
     * actually shows them. It did not: a title spinning on a DMA pointer made
     * no kernel calls and no indirect calls, so every other line the watchdog
     * prints was identical between two samples taken 40 seconds apart, and the
     * register that was stuck did not appear at all.
     *
     * Both sides of the channel, because which one the title consults is a
     * property of its D3D and not of the hardware: Halo waits on the USER
     * pair, DDS9 reads USER first and falls back to PFIFO's DMA_SUBROUTINE.
     * Printing only the pair that some other title used is how this stayed
     * invisible. */
    if (g_nv2a_memory) {
        const char *r = (const char *)g_nv2a_memory;
#define WD_NV2A(off) (*(const volatile uint32_t *)(r + (off)))
        fprintf(stderr, "  NV2A USER  PUT=%08X GET=%08X\n"
                        "  NV2A PFIFO PUT=%08X GET=%08X REF=%08X SUBR=%08X\n",
                WD_NV2A(NV2A_USER_DMA_PUT), WD_NV2A(NV2A_USER_DMA_GET),
                WD_NV2A(NV2A_PFIFO_DMA_PUT), WD_NV2A(NV2A_PFIFO_DMA_GET),
                WD_NV2A(NV2A_PFIFO_REF), WD_NV2A(NV2A_PFIFO_DMA_SUBROUTINE));
#undef WD_NV2A
    }

    for (i = 0; i < 400 && esp; i++) {
        uint32_t a = esp + i * 4;
        if (a < XBOX_STACK_BASE || a >= XBOX_STACK_TOP) break;
        fprintf(stderr, "    GS %08X %08X\n", a,
                *(const uint32_t *)(mem + a));
    }
    fflush(stderr);
    /* _exit skips atexit: finalise a RECOMP_AUDIO_WAV dump here, or up to
     * its last second is past the header. Bounded, in case the frame
     * thread is wedged inside a write. */
    apu_wav_close_nowait(500);
    nvr_capture_close_nowait();      /* and a RECOMP_NVR_CAPTURE file's end */
    /* Counts only, without the report's lock: the thread being reported
     * on may be wedged anywhere, inside that lock included. */
    {
        uint32_t hi, lo;
        xbox_missing_counts(&hi, &lo, NULL);
        if (hi + lo)
            fprintf(stderr, "  [FILE] missing at watchdog: %u high, %u low\n",
                    (unsigned)hi, (unsigned)lo);
        fflush(stderr);
    }
    xbox_crash_log_flush(500);      /* _exit: the tee's pipe would be lost */
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = recomp_env(RENV_WATCHDOG_SECS);
    HANDLE h;

    if (!secs || !*secs)
        return;
    s_watchdog_secs = (unsigned)atoi(secs);
    if (!s_watchdog_secs)
        return;

    /* Taken on the guest thread: g_esp is thread-local, so the watchdog has to
     * be handed the address of the one that matters rather than reading its
     * own, which is always zero. */
    s_watchdog_esp = &g_esp;
    s_watchdog_regs[0] = &g_eax; s_watchdog_regs[1] = &g_ecx;
    s_watchdog_regs[2] = &g_edx; s_watchdog_regs[3] = &g_ebx;
    s_watchdog_regs[4] = &g_esi; s_watchdog_regs[5] = &g_edi;
    s_watchdog_icall_ring = g_icall_ring;
    s_watchdog_icall_count = &g_icall_ring_count;
    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;

/* The last EFLAGS image popfd loaded (see recomp_types.h). Bit 1 is always
 * set and IF is on, as in any guest thread the kernel schedules. */
RECOMP_TLS uint32_t g_eflags = 0x00000202u;

/* ICALL trace: each thread's own ring and count, written by every indirect
 * call (RECOMP_ICALL_RECORD, recomp_types.h), and the process-wide copy the
 * crash readers and the games' own handlers read. Per thread so that the
 * hottest store in generated code never shares a cache line between cores. */
RECOMP_TLS uint32_t g_icall_ring[16];
RECOMP_TLS uint64_t g_icall_ring_count;
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

/* The calling thread's ring into the published copy. A thread that never
 * made an indirect call -- or generated code built with
 * RECOMP_ICALL_TRACE_SHARED, which writes the published copy directly --
 * leaves it alone rather than blanking it. Called from fault paths, so no
 * locks and nothing that can fault. */
void recomp_icall_trace_publish(void)
{
    uint64_t n = g_icall_ring_count;
    uint32_t k;

    if (!n)
        return;
    for (k = 0; k < 16; k++)
        g_icall_trace[k] = g_icall_ring[k];
    g_icall_trace_idx = (uint32_t)n;
    g_icall_count = n;
}

static void xbox_heap_reset_base(void);

int xbox_MemoryViews(xbox_mem_view *out, int max)
{
    int n = 0, m;
#define VIEW(h, sz, sp, g) do { if ((h) && n < max) { \
        out[n].host = (h); out[n].size = (sz); out[n].space = (sp); \
        out[n].guest = (uint32_t)(g); n++; } } while (0)
    VIEW(g_memory_base, g_memory_size, 0, XBOX_BASE_ADDRESS);
    for (m = 0; m < XBOX_NUM_MIRRORS; m++)
        VIEW(g_mirror_views[m], g_memory_size, 0,
             (uintptr_t)g_mirror_views[m] - (uintptr_t)g_memory_offset);
    VIEW(g_contig_memory, XBOX_CONTIG_SIZE, 1, XBOX_CONTIG_BASE);
    VIEW(g_tiled_view, xbox_TiledApertureSize() < XBOX_CONTIG_SIZE
                       ? (size_t)xbox_TiledApertureSize() : (size_t)XBOX_CONTIG_SIZE,
         1, XBOX_TILED_BASE);
    VIEW(g_nv2a_memory, XBOX_NV2A_SIZE, 2, XBOX_NV2A_BASE);
#undef VIEW
    return n;
}

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    g_force_return = recomp_env(RENV_FORCE_RETURN) != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Mirrors are placed
     * at multiples of this, so growing it is what stops a title's
     * above-RAM allocations from aliasing low memory. */
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        XR_ERROR( "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0,                      /* sentinel - let OS choose */
        };

        /* Iterate the whole array, sentinel included. The old condition
         * (try_bases[i] != 0 || i == 0) stopped *at* the zero rather than
         * using it, so the "let the OS choose" fallback never ran: the loop
         * tried the fixed addresses and gave up. Invisible on Windows, where
         * one of the low bases succeeds -- fatal on arm64 macOS, where all of
         * them sit inside the 4 GB __PAGEZERO segment and none can. */
#if defined(_WIN32)
        /* Windows reserves the whole guest window instead; see
         * win_reserve_guest_window. The span below depends on releasing part
         * of a reservation, which VirtualFree(MEM_RELEASE) refuses on Windows
         * and on Wine: a non-zero size fails with ERROR_INVALID_PARAMETER. */
        g_memory_base = win_reserve_guest_window(g_mapping_handle,
                                                 g_memory_size);
#else
        /* Reserve base + mirrors as one range, and map the base at its head.
         * VirtualFree releases just the slice about to be used, so each view
         * replaces our own reservation rather than racing for free space.
         *
         * POSIX only. Win32 VirtualFree cannot release part of a reservation:
         * MEM_RELEASE with a nonzero size is ERROR_INVALID_PARAMETER, so both
         * frees below fail, the base view never maps, and the whole span stays
         * reserved. At a 64 MB map that is 1.8 GB the OS tends to place at
         * 0x80000000 -- exactly the host range the contiguous window (guest
         * 0x80000000) needs, which then fails with error 487 and the first
         * touch of the kernel page faults. Larger map sizes push the span
         * above 4 GB, which is why Half-Life 2 (768 MB) never saw it. Doing
         * this on Windows needs placeholder reservations (VirtualAlloc2).
         * (Upstream 9547d39 guards this with #ifndef _WIN32; here the whole
         * branch is already the non-Windows side of the #if above, and
         * Windows reserves through win_reserve_guest_window.) */
        g_span_size = g_memory_size * (size_t)(1 + XBOX_NUM_MIRRORS);
        /* Stop below the contiguous window: at 128 MB the span would
         * otherwise run to 0xE8000000 and hold 0x80000000 against it. */
        if (g_span_size > XBOX_CONTIG_BASE)
            g_span_size = XBOX_CONTIG_BASE;
#if defined(__linux__) || defined(__APPLE__)
        {
            /* The whole 4 GB guest window, held as a placeholder that the
             * fixed views replace (win32_compat.c, xbox_compat_guest_window):
             * a Vulkan device made before this (a windowed native build) had
             * mapped at base + 2 GB, where the contiguous window goes; on
             * macOS the Metal presenter's fullscreen 4K drawables once sat at
             * base + 0xFD000000, where the NV2A aperture goes (BO-236). */
            extern void xbox_compat_guest_window(void *lo, size_t size);
            const size_t win = (size_t)1 << 32;
            /* Twice that: the 4 GB past the window stay reserved and
             * inaccessible for good. Lifted code forms base + a 32-bit
             * address + a displacement in 64 bits, so an access near the
             * top of the guest space (a dword at 0xFFFFFFFE, a negative
             * index the guest's wrap would have caught) lands past the
             * window -- on whatever the host mapped there, silently. Now
             * it faults (CaiusCodes 393ebe20, Unlicense/MIT; sweep L394).
             * Address space only: nothing is committed. Windows reserves
             * through win_reserve_guest_window and has no guard yet. */
            g_span_base = VirtualAlloc(NULL, 2 * win, MEM_RESERVE, PAGE_NOACCESS);
            if (g_span_base)
                xbox_compat_guest_window(g_span_base, win);
        }
#else
        g_span_base = VirtualAlloc(NULL, g_span_size, MEM_RESERVE, PAGE_NOACCESS);
#endif
        if (g_span_base) {
            VirtualFree(g_span_base, g_memory_size, MEM_RELEASE);
            g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                            FILE_MAP_ALL_ACCESS, 0, 0,
                                            g_memory_size, g_span_base);
            if (!g_memory_base) {
                VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
                g_span_base = NULL;
                g_span_size = 0;
            }
        }
#endif

        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        XR_ERROR( "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;
#if defined(_WIN32)
    fprintf(stderr, "xbox_MemoryLayoutInit: guest window reservation: %s,"
            " base %p", g_win_reserve_method, g_memory_base);
    if (g_win_window_size)
        fprintf(stderr, ", %zu MB held\n", g_win_window_size >> 20);
    else
        fprintf(stderr, "\n");
#endif

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && recomp_env(RENV_TRAP_NULL)) {
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            fprintf(stderr, "  trap_null: not available -- the host page "
                    "is %ld bytes, so trapping guest page zero would also trap "
                    "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                                " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        xbe_load_info hi = { 0 };
        hi.verbose = 1;
        xbe_load_header(xbe, xbe_size, (uintptr_t)g_memory_offset, &hi);
        /* The utility drive's cluster size lives in the init flags; the
         * file layer reports it for the cache partitions. */
        if (hi.have_init_flags)
            xbox_file_set_init_flags(hi.init_flags);
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        xbe_load_info li = { 0 };
        li.verbose = 1;
        li.image_lo = g_xbox_image_lo;
        li.image_hi = g_xbox_image_hi;
        li.code_lo = g_xbox_code_lo;
        li.code_hi = g_xbox_code_hi;
        xbe_load_sections(xbe, xbe_size, (uintptr_t)g_memory_offset, XBOX_TOTAL_RAM, &li,
                          layout_section_loaded, NULL);
        g_xbox_image_lo = li.image_lo;
        g_xbox_image_hi = li.image_hi;
        g_xbox_code_lo = li.code_lo;
        g_xbox_code_hi = li.code_hi;
        if (li.title) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(li.title, 40);
        }
        xbox_LockstepSetMemory((uintptr_t)g_memory_offset);
        if (li.sections_short) {
            fprintf(stderr,
                    "  ERROR: %d section(s) had no data in the image -- the XBE "
                    "is truncated or was read short; the title will not run\n",
                    li.sections_short);
        }
    }

    /*
     * Place the toolkit region above the image (xbox_memory_layout.h). Has to
     * come after the section loop -- that is what sets g_xbox_image_hi -- and
     * before anything below writes the scratch structures, the stack or the
     * heap.
     */
    {
        const uint32_t MB = 1024u * 1024u;
        uint32_t image_end = (g_xbox_image_hi + 0xFFFFu) & ~0xFFFFu;
        uint32_t region = image_end > XBOX_REGION_MIN ? image_end : XBOX_REGION_MIN;
        uint32_t stack_base = region + XBOX_REGION_STACK_OFF;
        uint32_t top = XBOX_HEAP_TOP;
        uint32_t avail = top > stack_base ? top - stack_base : 0;
        uint32_t stack_size = 8 * MB;

        if (avail < 2 * MB) {
            fprintf(stderr,
                    "  ERROR: the title image ends at 0x%08X; with the toolkit "
                    "region at 0x%08X that leaves %u KB below the end of RAM "
                    "(0x%08X), less than the 1 MB stack + 1 MB heap minimum\n",
                    g_xbox_image_hi, region, avail / 1024, top);
            return FALSE;
        }
        if (avail - stack_size < 16 * MB) {
            stack_size = avail > 17 * MB ? (avail - 16 * MB) & ~0xFFFFu : 1 * MB;
            if (stack_size < 1 * MB) stack_size = 1 * MB;
        }

        g_xbox_region_base = region;
        g_xbox_stack_base  = stack_base;
        g_xbox_stack_size  = stack_size;
        xbox_heap_reset_base();

        fprintf(stderr, "  Toolkit region: 0x%08X (image ends 0x%08X)%s\n",
                region, g_xbox_image_hi,
                region != XBOX_REGION_MIN ? " -- moved above the image" : "");
        if (stack_size != 8 * MB)
            fprintf(stderr, "  Stack shrunk to %u KB so the heap keeps %u MB\n",
                    stack_size / 1024, (avail - stack_size) / MB);
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    {
        uint32_t thunk_va = 0, thunk_count = 0, thunk_raw = 0;
        int r = xbe_kernel_thunks(xbe, xbe_size, (uintptr_t)g_memory_offset, XBOX_TOTAL_RAM,
                                  XBOX_KERNEL_THUNK_TABLE_SIZE, &thunk_va, &thunk_count,
                                  &thunk_raw);
        /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
         * slots, and kernel.h notes 366 is short by 12. A title importing
         * a high ordinal would have had its table truncated here. */
        if (r > 0) {
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else if (r == 0) {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * We use free space in the BSS area for the fake structures.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        /* RECOMP_SEH is read here, not for the first time inside the
         * SIGSEGV handler (xbox_PosixMmioFault asks it). */
        (void)xbox_SehMode();
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        #define FAKE_PRCB_VA (g_xbox_region_base + XBOX_REGION_PRCB_OFF)  /* zeroed KPCR Prcb stand-in */
        memset(XBOX_VA(FAKE_PRCB_VA), 0, 0x400);
        MEM32_INIT(XBOX_FS_BASE + 0x20, FAKE_PRCB_VA);
        #undef FAKE_PRCB_VA

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure at region+0x60000
         * and a data buffer at the region base (0x00760000 / 0x00700000 for
         * small images).
         */
        #define FAKE_TLS_VA     (g_xbox_region_base + XBOX_REGION_TLS_OFF)  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  (g_xbox_region_base)  /* RW engine data area (in BSS) */

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        #define FAKE_TLS_BLOCK_VA  (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF)  /* image TLS data          */
        #define FAKE_TLS_THREAD_VA (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF + 0x200)  /* what slot 0 points at   */
        {
            uint32_t data_start, init_size, total;

            if (xbe_tls_plan(xbe, xbe_size, (uintptr_t)g_memory_offset, XBOX_TOTAL_RAM,
                             &data_start, &init_size, &total)) {

                memset(XBOX_VA(FAKE_TLS_BLOCK_VA), 0, total);
                memset(XBOX_VA(FAKE_TLS_THREAD_VA), 0, 64);
                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                fprintf(stderr, "  TLS: %u-byte block at 0x%08X,"
                        " fs:[4] = 0x%08X (index will be %d)\n",
                        total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                        -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        fprintf(stderr, "  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping by default. On hardware
     * this window aliases physical RAM, but we load the XBE image into the low
     * addresses of that same region, so aliasing it whole would put a title's
     * pinned pools on top of its own code. Separate storage costs an extra
     * mapping. RECOMP_DEBUG=mem_alias=1 aliases the parts of RAM this runtime
     * does not use itself (alias_plan, above).
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
        g_contig_memory = NULL;
        if (g_contig_mapping && alias_plan()) {
            g_contig_memory = alias_map_pieces(contig_native, XBOX_CONTIG_SIZE);
            g_mem_alias = g_contig_memory != NULL;
            if (!g_mem_alias)
                fprintf(stderr, "  mem_alias: the window could not be laid out;"
                        " it stays separate\n");
        }
        if (!g_contig_memory)
            g_contig_memory = g_contig_mapping
                ? layout_map_view(g_contig_mapping, XBOX_CONTIG_SIZE,
                                  (LPVOID)contig_native)
                : NULL;
        if (!g_contig_memory)
            g_contig_memory = layout_commit_at((LPVOID)contig_native,
                                               XBOX_CONTIG_SIZE);
        if (g_contig_memory && g_mem_alias) {
            /* Prove it: a word written through RAM reads back through the
             * window, at the heap's first aliased page. */
            uint32_t pa = (uint32_t)((XBOX_HEAP_BASE + ALIAS_UNIT - 1)
                                     & ~(ALIAS_UNIT - 1));
            volatile uint32_t *ram = (volatile uint32_t *)
                ((uintptr_t)pa + g_memory_offset);
            volatile uint32_t *win = (volatile uint32_t *)
                ((uintptr_t)(XBOX_CONTIG_BASE + pa) + g_memory_offset);
            uint32_t saved = *ram;
            *ram = 0x5EA1A5EDu;
            if (*win != 0x5EA1A5EDu) {
                XR_ERROR("  WARNING: mem_alias: RAM 0x%08X does NOT show in"
                         " the window (read %08X)\n", pa, *win);
            }
            *ram = saved;
            nv2a_mem_alias_map = g_alias_cls;
        }
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X%s\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE,
                    g_mem_alias ? " (aliases RAM in part: mem_alias)" : "");
        } else {
            /* Say what is in the way. Under Wine the base view lands wherever
             * the loader left room, and 0x80000000 + offset can be taken. */
            DWORD err = GetLastError();
            MEMORY_BASIC_INFORMATION mbi;
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X (native %p) "
                    "failed (error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, (void *)contig_native, err);
            if (VirtualQuery((LPCVOID)contig_native, &mbi, sizeof(mbi)))
                fprintf(stderr, "    occupant: base %p alloc-base %p size 0x%zx "
                        "state 0x%lx type 0x%lx\n",
                        mbi.BaseAddress, mbi.AllocationBase, mbi.RegionSize,
                        (unsigned long)mbi.State, (unsigned long)mbi.Type);
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        g_nv2a_memory = layout_commit_at((LPVOID)nv2a_native, XBOX_NV2A_SIZE);
        /* The pushbuffer survey rides on the same poll, so either
         * variable arms it. */
        s_pb_exec = recomp_env(RENV_PB_EXEC) != NULL;
        s_nv2a_put_trace = recomp_env(RENV_NV2A_TRACE) != NULL;
        s_nv2a_trace = recomp_env(RENV_NV2A_TRACE) != NULL
                    || recomp_env(RENV_PB_SCAN) != NULL
                    || recomp_env(RENV_PB_EXEC) != NULL;
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            XR_ERROR( "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, GetLastError());
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = layout_commit_at((LPVOID)mcpx_native, XBOX_MCPX_SIZE);
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (recomp_env(RENV_AC97_READY)) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Registers and the VP only (0x00000-0x2FFFF). The GP and EP
                 * windows above them (0x30000-0x7FFFF) are the DSPs' own
                 * X/Y/P memories, which behave as RAM on hardware and which
                 * the APU model does not implement -- it drops writes there
                 * and reads back 0. Trapping them bought nothing, and cost a
                 * fault on any access the MMIO decoder cannot emulate:
                 * Burnout 3's DirectSound bulk-copies DSP memory with
                 * rep movsd, which the lifter lowers to a host memcpy, and
                 * that faulted at 0xFE830B78 with no way to resume. Plain
                 * memory keeps what the title writes.
                 *
                 * Shared with the POSIX hosts: VirtualProtect is the compat
                 * mprotect there, and the arm64 SIGBUS path
                 * (apu_hook_handle_mmio_posix) sees only this range. 0x30000
                 * is a multiple of 16 KB, so macOS arm64 pages split at the
                 * same place. */
                enum { APU_TRAP_BYTES = 0x00030000 };
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO"
                                    " (GP/EP DSP memory left as RAM)\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            XR_ERROR( "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, GetLastError());
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;

        g_flash_memory = layout_commit_at((LPVOID)flash_native,
                                          XBOX_FLASH_SIZE);
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            XR_ERROR( "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault\n",
                    XBOX_FLASH_BASE, GetLastError());
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        /* Windows reserves at 64 KB granularity, and a placeholder piece is
         * carved at the same granularity, so ask for what the OS gives. */
#if defined(_WIN32)
        #define KERNEL_ALLOC_SIZE 0x10000
#else
        #define KERNEL_ALLOC_SIZE KERNEL_PAGE_SIZE
#endif
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : layout_commit_at((LPVOID)kernel_native, KERNEL_ALLOC_SIZE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            XR_ERROR( "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
        #undef KERNEL_ALLOC_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);
    xbox_MemScanStart();            /* RECOMP_DEBUG=memscan (memscan.h) */

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0;
        /* The tiled aperture is a specific architectural alias -- physical RAM
         * a second time at 0xF0000000, which is where titles render -- while
         * these mirrors are a generic emulation of the address wrap. When the
         * mapped size is large enough that a mirror would cover 0xF0000000,
         * the mirror wins the address and the tiled mapping fails with
         * ERROR_INVALID_ADDRESS; Half-Life 2 then faults on its first surface
         * write. The specific alias is worth more than one wrap mirror, so
         * skip any that would overlap it.
         *
         * Guest addresses, not host: mirror m covers guest
         * (m + 1) * g_memory_size. */
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            /* The same goes for the contiguous window and the device
             * apertures, which are mapped above, before the mirrors. With
             * 128 MB (devkit) the 16th mirror lands on 0x80000000 exactly. */
            if (guest_lo < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE
                    && XBOX_CONTIG_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the contiguous"
                                " window at 0x%08X\n",
                        m + 1, (unsigned)XBOX_CONTIG_BASE);
                continue;
            }
            if (guest_lo < (uint64_t)XBOX_FLASH_BASE + XBOX_FLASH_SIZE
                    && XBOX_NV2A_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the device"
                                " apertures at 0x%08X\n",
                        m + 1, (unsigned)XBOX_NV2A_BASE);
                continue;
            }
            /* Inside the reservation this hands back the slice we are about
             * to use; outside it (no reservation) this is a no-op on an
             * address we never held. */
            if (g_span_base)
                VirtualFree((LPVOID)mirror_base, g_memory_size, MEM_RELEASE);
            g_mirror_views[m] = layout_map_view(g_mapping_handle,
                                                g_memory_size,
                                                (LPVOID)mirror_base);
            if (g_mirror_views[m]) {
                mirrors_ok++;
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base, GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)\n",
                mirrors_ok, XBOX_NUM_MIRRORS,
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)));
    }

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();
        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        if (tiled_size > XBOX_CONTIG_SIZE)
            tiled_size = XBOX_CONTIG_SIZE;
        /* With mem_alias, the same pieces as the window: physical P is one
         * page through either. */
        if (g_mem_alias)
            g_tiled_view = alias_map_pieces(tiled_native,
                                            tiled_size & ~(size_t)(ALIAS_UNIT - 1));
        else
        g_tiled_view = g_contig_mapping
            ? layout_map_view(g_contig_mapping, tiled_size,
                              (LPVOID)tiled_native)
            : NULL;
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. Only when the contiguous window is where it
             * should be: if it fell back or failed, reading it would fault. */
            if (g_contig_memory !=
                    (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset)) {
                XR_ERROR( "  WARNING: tiled aperture alias not checked:"
                        " contiguous window is not mapped\n");
            } else {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_contig =
                    (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                          + g_memory_offset);
                uint32_t saved = *via_contig;

                *via_tiled = 0xA5C30F17u;
                if (*via_contig != 0xA5C30F17u)
                    XR_ERROR( "  WARNING: tiled aperture does NOT alias"
                            " the contiguous window (wrote A5C30F17, read"
                            " %08X) -- the GPU will sample empty textures\n",
                            *via_contig);
                else
                    fprintf(stderr, "  Tiled aperture alias verified"
                            " (tiled 0x%08X == contiguous 0x%08X)\n",
                            XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                *via_contig = saved;
            }
            fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                    " (aliases the contiguous window)\n",
                    (unsigned)(g_memory_size / (1024 * 1024)),
                    XBOX_TILED_BASE);
        } else {
            XR_ERROR( "  WARNING: tiled aperture at 0x%08X failed"
                    " (error %lu); rendering writes will fault\n",
                    XBOX_TILED_BASE, GetLastError());
        }
    }

#if defined(_WIN32)
    if (g_win_window_size)
        win_settle_placeholders();
#endif
    xbox_WatchInit();
    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

/* Stops the GPU thread (nv2a-ack) and leaves the rest of guest memory up:
 * a tool that walks push buffers itself (tools/nvr_replay) must not have
 * this thread walk them too when the register window it restores moves
 * DMA_PUT. */
void xbox_Nv2aAckStop(void)
{
    if (!g_nv2a_ack_thread)
        return;
    InterlockedExchange(&g_nv2a_ack_stop, 1);
    WaitForSingleObject(g_nv2a_ack_thread, 1000);
    if (g_nv2a_kick_thread) {
        WaitForSingleObject(g_nv2a_kick_thread, 1000);
        CloseHandle(g_nv2a_kick_thread);
        g_nv2a_kick_thread = NULL;
    }
    if (g_ke_tick_thread) {
        WaitForSingleObject(g_ke_tick_thread, 1000);
        CloseHandle(g_ke_tick_thread);
        g_ke_tick_thread = NULL;
    }
    CloseHandle(g_nv2a_ack_thread);
    g_nv2a_ack_thread = NULL;
}

void xbox_MemoryLayoutShutdown(void)
{
    rsv_reset();
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        if (g_nv2a_kick_thread) {
            WaitForSingleObject(g_nv2a_kick_thread, 1000);
            CloseHandle(g_nv2a_kick_thread);
            g_nv2a_kick_thread = NULL;
        }
        if (g_ke_tick_thread) {
            WaitForSingleObject(g_ke_tick_thread, 1000);
            CloseHandle(g_ke_tick_thread);
            g_ke_tick_thread = NULL;
        }
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* The apertures. Left mapped, a second init cannot place them: the first
     * run still owns 0x80000000, 0xFD000000, 0xFE800000, 0xFF000000 and the
     * tiled alias, and every one of those comes back as "failed" while init
     * still returns TRUE because they are best-effort. The result is a layout
     * that looks initialised and has no device apertures at all. */
    if (g_alias_nviews) {
        /* mem_alias: the window and the tiled aperture are these pieces. */
        while (g_alias_nviews > 0)
            UnmapViewOfFile(g_alias_views[--g_alias_nviews]);
        g_tiled_view = NULL;
        g_contig_memory = NULL;
        g_mem_alias = 0;
        nv2a_mem_alias_map = NULL;
    }
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
#if defined(_WIN32)
        /* Usually a view of g_contig_mapping, which VirtualFree cannot
         * release. Committed memory only when that view failed. */
        if (!UnmapViewOfFile(g_contig_memory))
#endif
        VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
#if defined(_WIN32)
    if (g_contig_mapping) {
        CloseHandle(g_contig_mapping);
        g_contig_mapping = NULL;
    }
#endif
    if (g_mcpx_memory) {
        VirtualFree(g_mcpx_memory, 0, MEM_RELEASE);
        g_mcpx_memory = NULL;
    }
    if (g_flash_memory) {
        VirtualFree(g_flash_memory, 0, MEM_RELEASE);
        g_flash_memory = NULL;
    }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    /* Whatever is left of the base+mirrors reservation. The views carved out
     * of it are already unmapped above; this releases the range itself. */
    if (g_span_base) {
        VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
        g_span_base = NULL;
        g_span_size = 0;
    }
#if defined(_WIN32)
    /* The rest of the Windows guest window: the leftover placeholders and
     * reservations between the windows released above. */
    if (g_win_window_size)
        win_release_window();
#endif
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory through the mirrors.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, nothing else hands them out, and a commit
 * inside one is a no-op because it is real memory already.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base;

    if (g_memory_size <= g_xbox_total_ram || size == 0)
        return 0;
    if (!align)
        align = 4096;
    if (xbox_ReservationTableOn()) {
        base = 0;
        return align <= 0x10000u && xbox_ReservePlace(&base, &size, 0, 0x04) == 0 ? base : 0;
    }
    if (!g_reserve_next)
        g_reserve_next = (uint32_t)g_xbox_total_ram;

    base = (g_reserve_next + align - 1) & ~(align - 1);
    if ((size_t)base + size > g_memory_size)
        return 0;
    g_reserve_next = base + size;
    return base;
}

/* ── The reservation table (xbox_SetReservationTable) ─────────────────────
 *
 * Live reservations only, in address order. Free space is whatever lies
 * between them, so a released range joins its neighbours by being gone and
 * there is no list of free ranges to keep in step. Placing at an exact
 * address, reuse by smallest fit and free runs in the query are the ideas of
 * MisterAlex95/Xrecomp's lazy reservations (4a5e26b9, e52d7d39, MIT); this
 * is a different structure, written here.
 *
 * It shares the map above RAM with the heap, which keeps growing up from
 * below (XBOX_HEAP_TOP says why the heap serves the whole map): a
 * reservation is never placed below the heap's end, and the heap stops at
 * the lowest reservation. Both run under the heap lock. A reservation the
 * table places itself goes to the top of the run next to the heap, to leave
 * the heap its room.
 *
 * Every page of the map is host memory already. s_rsv_page (a word a page: its
 * PAGE_ protection, 0 while only reserved) is what the title was told: it is
 * what a query reports, and a page is zeroed when it goes from reserved to
 * committed. The protection is not enforced. */
#define RSV_MAX      1024
#define RSV_GRANULE  0x10000u
#define RSV_USER_TOP 0x7FFE0000u      /* the end of the title's address space */
#define RSV_OK             0u
#define RSV_INVALID        0xC000000Du   /* STATUS_INVALID_PARAMETER */
#define RSV_NO_MEMORY      0xC0000017u
#define RSV_CONFLICT       0xC0000018u   /* STATUS_CONFLICTING_ADDRESSES */
#define RSV_UNABLE_TO_FREE 0xC000001Au   /* STATUS_UNABLE_TO_FREE_VM */
#define RSV_NOT_AT_BASE    0xC000009Fu   /* STATUS_FREE_VM_NOT_AT_BASE */
#define RSV_NOT_ALLOCATED  0xC00000A0u   /* STATUS_MEMORY_NOT_ALLOCATED */

static int g_rsv_asked;
static struct { uint32_t base, end, protect; } s_rsv[RSV_MAX];
static int s_rsv_n;
static uint16_t *s_rsv_page;
static uint32_t g_heap_next;            /* with the heap, below */

static void heap_lock(void);
static void heap_unlock(void);

void xbox_SetReservationTable(int on)
{
    g_rsv_asked = on;
}

int xbox_ReservationTableOn(void)
{
    return g_rsv_asked && g_memory_size > g_xbox_total_ram;
}

static void rsv_reset(void)
{
    s_rsv_n = 0;
    free(s_rsv_page);
    s_rsv_page = NULL;
}

/* The rest: caller holds the heap lock. */

/* The end of the table's part: the map's, or the title's address space's when
 * the map runs past it (a 2 GB one). */
static uint32_t rsv_top(void)
{
    return g_memory_size < RSV_USER_TOP ? (uint32_t)g_memory_size : RSV_USER_TOP;
}

/* Where the heap's part of the map ends (page-rounded), at least RAM's end. */
static uint32_t rsv_floor(void)
{
    uint32_t e = (g_heap_next + 0xFFFu) & ~0xFFFu;

    return e > (uint32_t)g_xbox_total_ram ? e : (uint32_t)g_xbox_total_ram;
}

static uint16_t *rsv_page(uint32_t va)
{
    return &s_rsv_page[(va - (uint32_t)g_xbox_total_ram) >> 12];
}

/* Heap pages a title took write access from (NtProtectVirtualMemory,
 * MmSetAddressProtect), a bit each. The protection is the host page's, not the
 * block's: without this the next owner of a freed block got it too, and the
 * zeroing of a reused or decommitted page faulted in the runtime. (The
 * contiguous arena resets its own: xbox_ContiguousAllocEx.) */
static volatile LONG s_prot_page[(1u << 20) / 32];
static volatile LONG s_prot_any;        /* 0 for a title that never does this */

static int heap_page_range(uint32_t va, uint32_t size, uint32_t *lo, uint32_t *hi)
{
    uint64_t end = (uint64_t)va + size;

    if (va < XBOX_HEAP_BASE)
        va = XBOX_HEAP_BASE;
    if (end > g_memory_size)
        end = g_memory_size;
    if (!size || va >= end)
        return 0;
    *lo = va >> 12;
    *hi = (uint32_t)((end + 0xFFFu) >> 12);
    return 1;
}

void xbox_HeapNoteProtect(uint32_t va, uint32_t size, uint32_t protect)
{
    int writable = (protect & 0xCCu) && !(protect & 0x100u);   /* not a guard page */
    uint32_t p, hi;

    if ((writable && !s_prot_any) || !heap_page_range(va, size, &p, &hi))
        return;
    if (!writable)
        InterlockedExchange(&s_prot_any, 1);
    for (; p < hi; p++) {
        LONG bit = (LONG)(1u << (p & 31));
        if (writable)
            InterlockedAnd(&s_prot_page[p >> 5], ~bit);
        else
            InterlockedOr(&s_prot_page[p >> 5], bit);
    }
}

void xbox_HeapReprotect(uint32_t va, uint32_t size, uint32_t protect)
{
    uint32_t p, q, hi;
    DWORD host, old;

    if (!s_prot_any || !heap_page_range(va, size, &p, &hi))
        return;
    /* Guest code is not run from these pages, so execute is read. */
    switch (protect & 0xFFu) {
    case 0x01:                       host = PAGE_NOACCESS;  break;
    case 0x02: case 0x10: case 0x20: host = PAGE_READONLY;  break;
    default:                         host = PAGE_READWRITE; break;
    }
    for (; p < hi; p = q) {
        q = p + 1;
        if (!((uint32_t)s_prot_page[p >> 5] >> (p & 31) & 1u))
            continue;
        while (q < hi && ((uint32_t)s_prot_page[q >> 5] >> (q & 31) & 1u))
            q++;
        if (VirtualProtect((void *)((uintptr_t)(p << 12) + g_memory_offset),
                           (SIZE_T)(q - p) << 12, host, &old))
            xbox_HeapNoteProtect(p << 12, (q - p) << 12, host);
    }
}

/* Commits [lo, hi) with this protection; 0 decommits. */
static void rsv_commit(uint32_t lo, uint32_t hi, uint32_t protect)
{
    xbox_HeapReprotect(lo, hi - lo, 0x04u);
    for (; lo < hi; lo += 0x1000u) {
        uint16_t *p = rsv_page(lo);

        if (protect && !*p)
            memset((void *)((uintptr_t)lo + g_memory_offset), 0, 0x1000);
        *p = (uint16_t)protect;
    }
}

/* The live heap block a page above RAM belongs to, when the block starts on a
 * page (NtAllocateVirtualMemory's do): its base and page-rounded end. Else
 * *end comes down to the next live block. */
static void rsv_heap_block(uint32_t page, uint32_t *base, uint32_t *end);

/* The first reservation that ends above va; s_rsv_n when none does. */
static int rsv_at(uint32_t va)
{
    int i = 0;

    while (i < s_rsv_n && s_rsv[i].end <= va)
        i++;
    return i;
}

/* The smallest free run that holds `size` on a 64 KB granule, 0 for none. */
static uint32_t rsv_pick(uint32_t size)
{
    uint32_t best = 0, best_run = 0, lo = rsv_floor();
    int i;

    for (i = 0; i <= s_rsv_n; i++) {
        uint32_t hi = i < s_rsv_n ? s_rsv[i].base : rsv_top();
        uint32_t at = (lo + RSV_GRANULE - 1) & ~(RSV_GRANULE - 1);

        if (at < hi && hi - at >= size && (!best || hi - at < best_run)) {
            best_run = hi - at;
            /* Next to the heap: from the top, the heap grows from below. */
            best = i ? at : (hi - size) & ~(RSV_GRANULE - 1);
        }
        if (i < s_rsv_n)
            lo = s_rsv[i].end;
    }
    return best;
}

uint32_t xbox_ReservePlace(uint32_t *base, uint32_t *size, int commit,
                           uint32_t protect)
{
    uint64_t end64;
    uint32_t lo = 0, st = RSV_OK;
    int i;

    if (!*size)
        return RSV_INVALID;
    if (*base)
        lo = *base & ~(RSV_GRANULE - 1);
    end64 = ((uint64_t)*base + *size + 0xFFFu) & ~(uint64_t)0xFFFu;
    heap_lock();
    protect = protect & 0xFFFFu ? protect & 0xFFFFu : 0x04u;
    if (!s_rsv_page)
        s_rsv_page = calloc((rsv_top() - (uint32_t)g_xbox_total_ram) >> 12, sizeof *s_rsv_page);
    if (!s_rsv_page || s_rsv_n >= RSV_MAX || end64 > 0xFFFFFFFFull) {
        st = RSV_NO_MEMORY;
    } else if (!*base) {
        lo = rsv_pick((uint32_t)end64);
        end64 += lo;
        if (!lo)
            st = RSV_NO_MEMORY;
    } else if (lo < rsv_floor() || end64 > rsv_top()) {
        /* The heap's, or past the map: nothing distinct is mapped there. */
        st = RSV_CONFLICT;
    }
    if (st == RSV_OK) {
        i = rsv_at(lo);
        if (i < s_rsv_n && s_rsv[i].base < end64) {
            st = RSV_CONFLICT;
        } else {
            memmove(&s_rsv[i + 1], &s_rsv[i], (size_t)(s_rsv_n - i) * sizeof s_rsv[0]);
            s_rsv[i].base = lo;
            s_rsv[i].end = (uint32_t)end64;
            s_rsv[i].protect = protect;
            s_rsv_n++;
            if (commit)              /* all of it, from the granule */
                rsv_commit(lo, (uint32_t)end64, protect);
            *base = lo;
            *size = (uint32_t)end64 - lo;
        }
    }
    heap_unlock();
    return st;
}

uint32_t xbox_ReserveCommit(uint32_t *base, uint32_t *size, uint32_t protect)
{
    uint32_t lo = *base & ~0xFFFu, st = RSV_CONFLICT;
    uint64_t end = ((uint64_t)*base + *size + 0xFFFu) & ~(uint64_t)0xFFFu;
    int i;

    if (!*size)
        return RSV_INVALID;
    heap_lock();
    i = rsv_at(lo);
    if (i < s_rsv_n && s_rsv[i].base <= lo && end <= s_rsv[i].end) {
        rsv_commit(lo, (uint32_t)end, protect & 0xFFFFu ? protect & 0xFFFFu : 0x04u);
        *base = lo;
        *size = (uint32_t)end - lo;
        st = RSV_OK;
    }
    heap_unlock();
    return st;
}

uint32_t xbox_ReserveFree(uint32_t *base, uint32_t *size, int release)
{
    uint32_t lo = *base & ~0xFFFu, st = RSV_OK;
    uint64_t end = ((uint64_t)*base + *size + 0xFFFu) & ~(uint64_t)0xFFFu;
    int i;

    heap_lock();
    i = rsv_at(lo);
    if (i >= s_rsv_n || s_rsv[i].base > lo) {
        st = RSV_NOT_ALLOCATED;
    } else if ((release || !*size) && lo != s_rsv[i].base) {
        st = RSV_NOT_AT_BASE;
    } else {
        if (release || !*size)
            end = s_rsv[i].end;
        if (end > s_rsv[i].end) {
            st = RSV_UNABLE_TO_FREE;
        } else {
            rsv_commit(lo, (uint32_t)end, 0);
            if (release) {
                s_rsv_n--;
                memmove(&s_rsv[i], &s_rsv[i + 1],
                        (size_t)(s_rsv_n - i) * sizeof s_rsv[0]);
            }
            *base = lo;
            *size = (uint32_t)end - lo;
        }
    }
    heap_unlock();
    return st;
}

uint32_t xbox_ReserveQuery(uint32_t va, uint32_t info[7])
{
    uint32_t page = va & ~0xFFFu, end;
    int i;

    if (va >= RSV_USER_TOP)
        return RSV_INVALID;
    memset(info, 0, 7 * sizeof info[0]);
    info[0] = page;
    heap_lock();
    i = rsv_at(page);
    if (page < rsv_floor()) {               /* the heap's: as RAM reads */
        end = rsv_floor();
        info[1] = page;
        rsv_heap_block(page, &info[1], &end);
        info[2] = info[5] = 0x04;                      /* PAGE_READWRITE */
        info[3] = end - page;
        info[4] = 0x1000;                              /* MEM_COMMIT */
        info[6] = 0x20000;                             /* MEM_PRIVATE */
    } else if (page >= rsv_top()) {
        /* Past the map: not free, since no reserve there can be granted. */
        info[1] = rsv_top();
        info[2] = 0x01;                                /* PAGE_NOACCESS */
        info[3] = RSV_USER_TOP - page;
        info[4] = 0x2000;                              /* MEM_RESERVE */
        info[6] = 0x20000;
    } else if (i < s_rsv_n && s_rsv[i].base <= page) {
        uint32_t c = *rsv_page(page);

        for (end = page + 0x1000u; end < s_rsv[i].end && *rsv_page(end) == c;)
            end += 0x1000u;
        info[1] = s_rsv[i].base;
        info[2] = s_rsv[i].protect;
        info[3] = end - page;
        info[4] = c ? 0x1000 : 0x2000;                 /* MEM_COMMIT / RESERVE */
        info[5] = c;
        info[6] = 0x20000;
    } else {
        end = i < s_rsv_n ? s_rsv[i].base : rsv_top();
        info[3] = end - page;
        info[4] = 0x10000;                             /* MEM_FREE */
        info[5] = 0x01;
    }
    heap_unlock();
    return RSV_OK;
}

int xbox_ReserveOwns(uint32_t va)
{
    int r;

    if (!xbox_ReservationTableOn() || va < g_xbox_total_ram)
        return 0;
    heap_lock();
    r = va >= rsv_floor();
    heap_unlock();
    return r;
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
/* Not a static initializer: the heap base is only known once the image is
 * loaded (xbox_heap_reset_base, from xbox_MemoryLayoutInit). */
static uint32_t g_heap_next = 0;

static void xbox_heap_reset_base(void)
{
    g_heap_next = XBOX_HEAP_BASE;
}

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
/* The smallest slice a worker gets when the heap has no room for the usual
 * one (see xbox_AllocThreadStack). */
#define XBOX_THREAD_STACK_MIN   (64 * 1024)

/* Live worker stacks: the top handed out and the heap block behind it, so
 * xbox_FreeThreadStack gives back a slice of any size. Slots are claimed by
 * compare-exchange on top; the creator and the ending worker are different
 * host threads. */
#define XBOX_THREAD_STACK_SLOTS 1024
static struct { volatile LONG top; uint32_t base; } g_thread_stacks[XBOX_THREAD_STACK_SLOTS];

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = XBOX_TIB_SIZE;
    uint32_t tib, block, thread_data, total, obj;

    /* An image with no TLS still gets a TIB of its own: the SEH chain head
     * (fs:[0]), the KTHREAD (fs:[0x28]) and the IRQL byte (fs:[0x24]) are
     * per thread whether or not there is thread-local data. It returned 0
     * here, and every thread -- workers, the DPC and device threads --
     * shared the main thread's TIB: one SEH chain for all of them, one
     * GetCurrentThreadId, one IRQL (Xrecomp b96d636a, MIT). fs:[4] stays
     * the main thread's (there is no block to point it at). */
    if (!g_memory_base)
        return 0;                    /* no guest memory laid out (a unit test) */
    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + (total ? g_tls_thread_size : 0), 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;
    if (!total) {
        memset(TIB_VA(tib), 0, tib_size);
        memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), 0x40);
        *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain */
        *(uint32_t *)TIB_VA(tib + 0x18) = tib;           /* NtTib.Self    */
        *(uint8_t  *)TIB_VA(tib + 0x24) = 0;             /* PASSIVE       */
        obj = xbox_ThreadObjectForTib();
        if (obj)
            *(uint32_t *)TIB_VA(tib + 0x28) = obj;
        else {
            fprintf(stderr, "  [KERNEL] no thread object for a new TIB: this"
                            " thread shares the main thread's identity\n");
            fflush(stderr);
        }
        return tib;
    }

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the ones that must not be. Only the first 0x40
     * bytes: the KPRCB fields past them -- DpcRoutineActive at fs:[0x58] --
     * start at zero. At 0x40 bytes the TLS template began right there, and
     * fs:[0x58] on every thread but the main one read template bytes: D3D
     * and DirectSound branch on it. */
    memset(TIB_VA(tib), 0, tib_size);
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), 0x40);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/
    *(uint32_t *)TIB_VA(tib + 0x18) = tib;           /* NtTib.Self       */
    /* KPCR.Irql: the new thread is at PASSIVE (g_current_irql starts at 0),
     * not at whatever the main thread was raised to when this was copied;
     * the byte is otherwise only written at this thread's first change. */
    *(uint8_t  *)TIB_VA(tib + 0x24) = 0;

    /* fs:[0x28] names the calling thread's own KTHREAD stand-in: a spawned
     * guest thread's object, or a fresh one for a host thread that runs
     * guest code (the timer/DPC thread, the APU frame thread, the OHCI
     * thread). Copying the main thread's made every DPC and ISR "the main
     * thread" to XAPI's GetCurrentThreadId ([fs:[0x28]+0x12C]) and to any
     * owner check a title's own lock makes, and aliased the main thread's
     * TLS through KTHREAD.TlsData ([fs:[0x28]+0x28]). TlsData is this
     * thread's own block, the dword [fs:[4] + index*4] also reaches; a
     * spawned thread's startup may move it (bridge_layout_tls). */
    obj = xbox_ThreadObjectForTib();
    if (obj) {
        *(uint32_t *)TIB_VA(tib + 0x28) = obj;
        if (!*(uint32_t *)TIB_VA(obj + 0x28))
            *(uint32_t *)TIB_VA(obj + 0x28) = block;
    } else {
        fprintf(stderr, "  [KERNEL] no thread object for a new TIB: this"
                        " thread shares the main thread's identity\n");
        fflush(stderr);
    }

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(uint32_t want)
{
    uint32_t base = 0, size, top;
    int i;

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     *
     * No count limit. There was one, eight live stacks, and past it
     * PsCreateSystemThreadEx ran the worker inline on its creator, which
     * deadlocks a creator that then waits on it (MisterAlex95/Xrecomp
     * 000d640a and 6a043021, Fable's front end; GenryTheFox0/OGlue 3d3d9aec,
     * Shadow's loader; MIT). On the console a thread's stack is RAM like any
     * other, so the limit is the heap: 512 KB (more than the console's
     * kernel stacks, which XAPI sizes from the XBE's stack commit), or the
     * title's own KernelStackSize when that is larger (512 KB again if
     * that does not fit: what every worker got before); with no room for
     * that, twice the request (OGlue's rule) but at least 64 KB; with no
     * room for even that, 0, and the create fails. */
    want = (want + 0xFFFFu) & ~0xFFFFu;
    size = want > XBOX_THREAD_STACK_SIZE ? want : XBOX_THREAD_STACK_SIZE;
    base = xbox_HeapAlloc(size, 4096);
    if (!base && size > XBOX_THREAD_STACK_SIZE) {
        size = XBOX_THREAD_STACK_SIZE;
        base = xbox_HeapAlloc(size, 4096);
    }
    if (!base && want < XBOX_THREAD_STACK_SIZE / 2) {
        size = want * 2 > XBOX_THREAD_STACK_MIN ? want * 2 : XBOX_THREAD_STACK_MIN;
        base = xbox_HeapAlloc(size, 4096);
        if (base)
            fprintf(stderr, "  [KERNEL] guest heap short: a %u KB worker stack\n",
                    size / 1024);
    }
    if (!base)
        return 0;

    /* Top of the slice, 16-byte aligned, growing down. */
    top = base + size - 16;
    for (i = 0; i < XBOX_THREAD_STACK_SLOTS; i++)
        if (InterlockedCompareExchange(&g_thread_stacks[i].top, (LONG)top, 0) == 0) {
            g_thread_stacks[i].base = base;
            return top;
        }
    xbox_HeapFree(base);                 /* a thousand live threads */
    return 0;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after eight files the pool (then eight stacks) was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    int i;

    if (!stack_top)
        return;
    for (i = 0; i < XBOX_THREAD_STACK_SLOTS; i++)
        if ((uint32_t)g_thread_stacks[i].top == stack_top) {
            uint32_t base = g_thread_stacks[i].base;
            if (InterlockedCompareExchange(&g_thread_stacks[i].top, 0,
                                           (LONG)stack_top) == (LONG)stack_top) {
                xbox_HeapFree(base);
            }
            return;
        }
}

/* Page allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * This was a bump allocator on the theory that contiguous blocks are
 * framebuffers and pushbuffers, allocated once. They are also every texture
 * and vertex buffer a D3D title creates, and those come and go with the scene:
 * a title may free and reallocate them as each texture pack loads, and with
 * nothing reclaimed the 64 MB window ran out at about 119 s into one
 * title's run. MmFreeContiguousMemory meanwhile passed the address to
 * xbox_HeapFree, which never matched it.
 *
 * Now a first-fit page allocator: one byte of state per 4 KB page, plus the
 * length of each allocation at its first page. 16,384 pages, so a linear scan
 * is cheap next to the memset every allocation already does. Honours the
 * alignment and the physical [lowest, highest] range of
 * MmAllocateContiguousMemoryEx. XBOX_GPU_INSTANCE_DEFAULT stays carved off the
 * top for the GPU-instance bridge.
 *
 * Locked: textures are created from loader threads as well as the main one. */
#define CONTIG_PAGE       4096u
#define CONTIG_PAGES      (XBOX_CONTIG_SIZE / CONTIG_PAGE)
#define CONTIG_USABLE     ((XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT) / CONTIG_PAGE)

/* The last megabyte below 16 MB is kept for requests that must sit there.
 *
 * Some buffers have to be below 16 MB because the GPU addresses them with a
 * 24-bit offset. XDK D3D's EndVisibilityTest allocates its report pages with
 * MmAllocateContiguousMemoryEx(0x1000, 0, 0xFFFFFF, ...), the first time each
 * page of 256 tests is used. The console kernel fills contiguous memory from
 * the top, so low memory is still free when that call comes. This arena fills
 * it from the bottom, so a few minutes into one title the low 16 MB was full (26 MB
 * in use, all of it starting at 0). Every report-page call failed, 700 to 1,900
 * times a run, EndVisibilityTest returned E_OUTOFMEMORY, and
 * GetVisibilityTestResult read its results through a NULL page.
 *
 * Allocating from the top would match the console, but it would move every
 * surface and buffer this toolkit's logs and tools name by address (a title's
 * back buffers, for one). Keeping one megabyte back
 * changes nothing that is placed below 15 MB. A request whose range ends
 * below 16 MB can use the reserve; any other request skips it. */
#define CONTIG_LOW_RESERVE_START ((15u << 20) / CONTIG_PAGE)
#define CONTIG_LOW_RESERVE_END   ((16u << 20) / CONTIG_PAGE)

/* Physical page 0 is never handed out. The real kernel keeps it, and the
 * XDK's USB stack relies on that: XPP carves its host controller structures
 * from a private 0xFE0-byte arena ending at 0x80001000 (sub_00365454 in
 * Burnout 3), with no allocation call at all. Handing that page to the
 * title's first MmAllocateContiguousMemory -- XAPI's launch data page --
 * let whichever wrote last win, and the pad enumerated or not depending on
 * timing. Page 0 starts marked CONTIG_RESERVED: no allocation, claim or
 * range request (lowest=0 included) gets it, and the page map still reports
 * it as window memory, which is what a device resolving XPP's physical
 * addresses needs. Upstream 423263b; there the bump allocator starts one
 * page in. */
#define CONTIG_RESERVED   2u

static uint8_t  g_contig_used[CONTIG_PAGES] = { CONTIG_RESERVED };
                                               /* 1 = page belongs to a block */
static uint32_t g_contig_len[CONTIG_PAGES];    /* pages, at a block's first page */
static uint32_t g_contig_pages_in_use;
static uint32_t g_contig_high = CONTIG_PAGE;   /* high-water mark, bytes */
static uint32_t g_contig_first_free = 1;       /* no free page below this */
static uint32_t g_contig_allocs, g_contig_frees;
static uint32_t g_contig_peak_pages;
static DWORD    g_contig_t0;
static volatile LONG g_contig_lock;

static void contig_lock(void)
{
    while (InterlockedCompareExchange(&g_contig_lock, 1, 0) != 0)
        SwitchToThread();
}

static void contig_unlock(void)
{
    InterlockedExchange(&g_contig_lock, 0);
}

/* Usage over time, at most a line per 2 MB of movement or per 1024 calls --
 * enough to see the arena breathe without a line per texture. Lock held. */
static void contig_report(const char *what, uint32_t va, uint32_t pages)
{
    static uint32_t last_pages, ops;
    uint32_t delta = g_contig_pages_in_use > last_pages
                   ? g_contig_pages_in_use - last_pages
                   : last_pages - g_contig_pages_in_use;

    if (!g_contig_t0)
        g_contig_t0 = GetTickCount();
    if (++ops > 16 && delta < 512 && (ops & 1023) != 0)
        return;
    last_pages = g_contig_pages_in_use;
    fprintf(stderr, "  [CONTIG] t=%.1fs %s 0x%08X %u KB: in use %u KB, "
            "peak %u KB, high-water %u KB (allocs=%u frees=%u)\n",
            (GetTickCount() - g_contig_t0) / 1000.0, what, va,
            pages * (CONTIG_PAGE / 1024),
            g_contig_pages_in_use * (CONTIG_PAGE / 1024),
            g_contig_peak_pages * (CONTIG_PAGE / 1024),
            g_contig_high / 1024, g_contig_allocs, g_contig_frees);
    fflush(stderr);
}

static void contig_take(uint32_t first, uint32_t n)
{
    uint32_t end = (first + n) * CONTIG_PAGE;

    memset(&g_contig_used[first], 1, n);
    g_contig_len[first] = n;
    g_contig_pages_in_use += n;
    if (g_contig_pages_in_use > g_contig_peak_pages)
        g_contig_peak_pages = g_contig_pages_in_use;
    if (end > g_contig_high)
        g_contig_high = end;
    while (g_contig_first_free < CONTIG_PAGES
           && g_contig_used[g_contig_first_free])
        g_contig_first_free++;
}

static void heap_lock(void);
static void heap_unlock(void);

/* mem_alias: a free run of n pages of class cls, as high as it fits in
 * [lo, limit) at the alignment; above shared_lo for the shared class, and
 * clear of the low reserve when skip_reserve. CONTIG_PAGES when none. */
static uint32_t alias_find(uint32_t n, uint32_t align_pages, uint32_t lo,
                           uint32_t limit, int cls, uint32_t shared_lo,
                           int skip_reserve)
{
    uint32_t p, q;

    if (cls == ALIAS_SHARED && lo < shared_lo)
        lo = shared_lo;
    if (limit < n || limit - n < lo)
        return CONTIG_PAGES;
    p = (limit - n) & ~(align_pages - 1);
    while (p >= lo) {
        for (q = p; q < p + n; q++) {
            if (g_contig_used[q] || g_alias_cls[q / (ALIAS_UNIT / CONTIG_PAGE)] != cls)
                break;
            if (skip_reserve && q >= CONTIG_LOW_RESERVE_START
                    && q < CONTIG_LOW_RESERVE_END)
                break;
        }
        if (q == p + n)
            return p;
        /* Unusable at q: the block has to end at or below it. */
        if (q < n)
            break;
        p = (q - n) & ~(align_pages - 1);
    }
    return CONTIG_PAGES;
}

/* mem_alias placement, contig lock held: pages that alias RAM first -- the
 * part shared with the heap from the top down (the console's kernel fills
 * contiguous memory from the top), then the gap below the toolkit region --
 * then pages the window keeps apart. A request free to go above 16 MB stays
 * off the low reserve until nothing else fits. The heap lock is held while a
 * shared block is chosen, so the heap cannot grow into it meanwhile. */
static uint32_t alias_place(uint32_t n, uint32_t align_pages, uint32_t lo,
                            uint32_t limit)
{
    static const int order[3] = { ALIAS_SHARED, ALIAS_GAP, ALIAS_APART };
    int skip, k;

    for (skip = limit > CONTIG_LOW_RESERVE_END; skip >= 0; skip--) {
        for (k = 0; k < 3; k++) {
            uint32_t p, shared_lo = 0;
            if (order[k] == ALIAS_SHARED) {
                heap_lock();
                if (!g_heap_next) xbox_heap_reset_base();
                shared_lo = (g_heap_next + CONTIG_PAGE - 1) / CONTIG_PAGE;
            }
            p = alias_find(n, align_pages, lo, limit, order[k], shared_lo, skip);
            if (order[k] == ALIAS_SHARED) {
                if (p < CONTIG_PAGES && p * CONTIG_PAGE < g_alias_floor)
                    g_alias_floor = p * CONTIG_PAGE;
                heap_unlock();
            }
            if (p < CONTIG_PAGES) {
                contig_take(p, n);
                return XBOX_CONTIG_BASE + p * CONTIG_PAGE;
            }
        }
        if (!skip)
            break;
    }
    return 0;
}

uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi)
{
    uint32_t n, align_pages, lo_page, limit, p, q, result = 0;
    int pass;

    if (alignment < CONTIG_PAGE) alignment = CONTIG_PAGE;
    if (alignment & (alignment - 1)) {            /* round up to a power of 2 */
        uint32_t a = CONTIG_PAGE;
        while (a && a < alignment) a <<= 1;
        alignment = a ? a : 0x80000000u;
    }
    if (size == 0) size = 1;
    n = (uint32_t)(((uint64_t)size + CONTIG_PAGE - 1) / CONTIG_PAGE);
    align_pages = alignment / CONTIG_PAGE;

    /* Physical range -> page range. Highest is inclusive. */
    lo_page = (uint32_t)(((uint64_t)phys_lo + CONTIG_PAGE - 1) / CONTIG_PAGE);
    limit = (uint32_t)(((uint64_t)phys_hi + 1) / CONTIG_PAGE);
    if (limit > CONTIG_USABLE) limit = CONTIG_USABLE;

    contig_lock();
    if (lo_page < g_contig_first_free) lo_page = g_contig_first_free;
    if (g_mem_alias) {
        result = alias_place(n, align_pages, lo_page, limit);
        pass = 2;                              /* not the passes below */
    }
    /* Two passes. The first steps over the low reserve as below; the second,
     * only when the first found nothing, may use it. A block too big to fit
     * on either side of the reserve has nowhere else to go: Test Drive: Eve
     * of Destruction takes 50 MB of the 64 MB in one call for its own heap
     * (0x0016FC4E, phys 0..0xFFFFFFFF), which crosses 15-16 MB wherever it
     * goes, and panicked "Can't alloc 51200K" when it was refused. Requests
     * that fit beside the reserve are placed exactly as before. */
    for (pass = g_mem_alias ? 2 : 0; pass < 2 && !result; pass++) {
    p = (lo_page + align_pages - 1) & ~(align_pages - 1);
    while ((uint64_t)p + n <= limit) {
        /* A request free to go above 16 MB steps over the low reserve. */
        if (pass == 0 && limit > CONTIG_LOW_RESERVE_END && p < CONTIG_LOW_RESERVE_END
                && p + n > CONTIG_LOW_RESERVE_START) {
            p = (CONTIG_LOW_RESERVE_END + align_pages - 1) & ~(align_pages - 1);
            continue;
        }
        for (q = p; q < p + n && !g_contig_used[q]; q++)
            ;
        if (q == p + n) {
            contig_take(p, n);
            result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
            break;
        }
        /* Skip the used run that stopped us, then realign. */
        while (q < limit && g_contig_used[q]) q++;
        p = (q + align_pages - 1) & ~(align_pages - 1);
    }
    /* The second pass, which may cross the reserve, places the block as high
     * as it fits, as the console's kernel fills from the top: the low 16 MB
     * then stays free for the requests that need it (EndVisibilityTest's
     * report pages, above). From the bottom, EOD's 50 MB block took the low
     * memory with it. */
    if (pass == 0 && !result && limit >= n) {
        uint32_t top = (limit - n) & ~(align_pages - 1);
        for (p = top; ; ) {
            if (p < lo_page)
                break;
            for (q = p; q < p + n && !g_contig_used[q]; q++)
                ;
            if (q == p + n) {
                contig_take(p, n);
                result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
                break;
            }
            /* Used at q: the block has to end at or below it. */
            if (q < n)
                break;
            p = (q - n) & ~(align_pages - 1);
        }
        pass = 2;                              /* no bottom-up second pass */
    }
    }
    if (result) {
        g_contig_allocs++;
        contig_report("alloc", result, n);
    } else {
        uint32_t best = 0, run = 0;
        for (q = 0; q < CONTIG_USABLE; q++) {
            run = g_contig_used[q] ? 0 : run + 1;
            if (run > best) best = run;
        }
        fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, align %u, "
                "phys 0x%08X..0x%08X; %u of %u KB in use, largest free run "
                "%u KB)\n", size, alignment, phys_lo, phys_hi,
                g_contig_pages_in_use * (CONTIG_PAGE / 1024),
                (unsigned)(CONTIG_USABLE * (CONTIG_PAGE / 1024)),
                best * (CONTIG_PAGE / 1024));
        fflush(stderr);
    }
    contig_unlock();

    if (result) {
        /* Back to read/write first. A title protects some of its blocks
         * (MmSetAddressProtect, XPhysicalProtect) and the protection is the
         * page's, not the block's: a later allocation over those pages got
         * it too. MechAssault 2 faulted in the zeroing below when its
         * briefing loaded (and, upstream, reading its cache file into a
         * buffer that had been read-only in its previous life). From
         * LegendaryXP's MechAssault2-recomp (MIT), moved to allocation. */
        DWORD old;
        VirtualProtect((void *)((uintptr_t)result + g_memory_offset),
                       (SIZE_T)n * CONTIG_PAGE, PAGE_READWRITE, &old);
        memset((void *)((uintptr_t)result + g_memory_offset), 0,
               (size_t)n * CONTIG_PAGE);
    }
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocEx(size, alignment, 0, 0xFFFFFFFFu);
}

/* A block the caller placed itself (MmAllocateContiguousMemoryEx with a range
 * exactly one allocation wide). Recorded so nothing else is handed the same
 * pages and so the matching free releases them. Returns 1 when the caller may
 * have them, 0 when a live block owns one or they run past the window: the
 * console returns NULL there, and handing them out zeroed the owner's data.
 * RECOMP_DEBUG=contig_pin_shared=1 hands out owned pages as before (this arena
 * fills from the bottom, the console's from the top, so a title's fixed low
 * address may be taken here and free there). */
int xbox_ContiguousClaim(uint32_t va, uint32_t size)
{
    uint32_t first, n, q;

    if (va < XBOX_CONTIG_BASE || size == 0)
        return 0;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    n = (uint32_t)(((uint64_t)(va & (CONTIG_PAGE - 1)) + size + CONTIG_PAGE - 1)
                   / CONTIG_PAGE);
    if ((uint64_t)first + n > CONTIG_PAGES)
        return 0;
    contig_lock();
    for (q = first; q < first + n && !g_contig_used[q]; q++)
        ;
    if (q < first + n && g_contig_used[q] != CONTIG_RESERVED) {
        static int said;
        int shared = recomp_env_on(RENV_CONTIG_PIN_SHARED);
        if (!said++) {
            fprintf(stderr, "  [CONTIG] pinned 0x%08X+%u: page 0x%08X is a live"
                    " block's, %s (said once)\n", va, size,
                    XBOX_CONTIG_BASE + q * CONTIG_PAGE,
                    shared ? "handed out all the same (contig_pin_shared)"
                           : "refused (RECOMP_DEBUG=contig_pin_shared=1 shares it)");
            fflush(stderr);
        }
        if (!shared) {
            contig_unlock();
            return 0;
        }
    }
    if (g_mem_alias) {
        /* A pinned block over RAM the heap shares: keep the heap below it,
         * and say so if the heap is there already (the two would share). */
        uint32_t u;
        for (u = first; u < first + n; u++)
            if (g_alias_cls[u / (ALIAS_UNIT / CONTIG_PAGE)] == ALIAS_SHARED)
                break;
        if (u < first + n) {
            heap_lock();
            if (u * CONTIG_PAGE < g_alias_floor)
                g_alias_floor = u * CONTIG_PAGE;
            if (g_heap_next > u * CONTIG_PAGE)
                fprintf(stderr, "  [CONTIG] mem_alias: pinned 0x%08X+%u overlaps"
                        " heap memory (heap at 0x%08X): the two share pages\n",
                        va, size, g_heap_next);
            heap_unlock();
        }
    }
    if (q == first + n) {
        contig_take(first, n);
        g_contig_allocs++;
        contig_report("claim", XBOX_CONTIG_BASE + first * CONTIG_PAGE, n);
    }
    contig_unlock();
    return 1;
}

/* Release a block. Returns 1 if va is the start of one, 0 if this arena never
 * handed it out -- the caller decides whether that is someone else's. */
int xbox_ContiguousFree(uint32_t va)
{
    static int warned;
    uint32_t first, n;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;

    contig_lock();
    n = (va & (CONTIG_PAGE - 1)) ? 0 : g_contig_len[first];
    if (!n) {
        contig_unlock();
        if (warned++ < 8) {
            fprintf(stderr, "  [CONTIG] free of 0x%08X: not the start of a "
                    "block, ignored\n", va);
            fflush(stderr);
        }
        return 0;
    }
    memset(&g_contig_used[first], 0, n);
    g_contig_len[first] = 0;
    g_contig_pages_in_use -= n;
    if (first < g_contig_first_free)
        g_contig_first_free = first;
    g_contig_frees++;
    contig_report("free", va, n);
    contig_unlock();
    return 1;
}

/* Bytes from va to the end of the block containing it, or 0 if va is not in
 * an allocated block -- the same convention as xbox_HeapBlockSize, and for
 * the same caller, MmQueryAllocationSize. */
uint32_t xbox_ContiguousBlockSize(uint32_t va)
{
    uint32_t page, first, result = 0;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    page = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    contig_lock();
    if (g_contig_used[page] == 1) {             /* not the reserved page 0 */
        first = page;
        while (first > 0 && !g_contig_len[first])
            first--;
        result = XBOX_CONTIG_BASE + (first + g_contig_len[first]) * CONTIG_PAGE
               - va;
    }
    contig_unlock();
    return result;
}

/* High-water mark of the window: everything below it was, at some point,
 * memory a MmAllocateContiguousMemory call returned.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable.
 * Never decreases, so a freed-and-reused texture stays addressable. */
/* A heap page's physical number in the first RAM mirror (upstream 80d40d9).
 *
 * MmGetPhysicalAddress used to return the identity for RAM, and the
 * contiguous window hands out the same numbers below 64 MB, so one physical
 * number could mean two pages. The per-page record (kernel_memory.c,
 * g_phys_owner) answers for whichever form was translated last, which a
 * device then reads; when a heap block and a live window buffer sit on the
 * same numbers, one of them reads the other's bytes. Upstream's Def Jam: Fight
 * for NY crackled that way (a music stream in the window, a named heap page
 * over its numbers); MA2's logs carry the same collision ("[MM] physical page
 * 0x018xxxxx translated from 0x818xxxxx, earlier from 0x018xxxxx").
 *
 * So a heap page below 64 MB is named va + the RAM size, where the first
 * mirror shows the same bytes and the console's memory controller wraps such
 * an address back onto the page. The window keeps every number below 64 MB to
 * itself. Each device reads the right copy: the APU and the OHCI fold the
 * alias back (mcpx_apu_phys, bus_resolve), and the NV2A executor, finding it
 * above the window's high-water mark, reads it as a guest address in the
 * mirror, which is mapped there. With no first mirror (a map too large for
 * one) or RECOMP_PHYS_RAM_ALIAS=0 the name is the identity, as before. */
uint32_t xbox_PhysRamAlias(void)
{
    static int alias = -1;
    if (alias < 0) {
        const char *e = recomp_env(RENV_PHYS_RAM_ALIAS);
        alias = (e && e[0] == '0' && !e[1]) ? 0 : 1;
        if (alias)
            fprintf(stderr, "  Physical names: heap pages below 64 MB alias"
                            " into the first RAM mirror\n");
    }
    /* mem_alias: a heap page's own number is RAM through the window too. */
    return alias && !g_mem_alias && g_mirror_views[0] && g_memory_size >= XBOX_CONTIG_SIZE &&
           g_memory_size <= 2u * XBOX_CONTIG_SIZE ? (uint32_t)g_memory_size : 0;
}

uint32_t xbox_PhysRamName(uint32_t va)
{
    if (va >= XBOX_HEAP_BASE && va < XBOX_HEAP_TOP && va < XBOX_CONTIG_SIZE) {
        uint32_t alias = xbox_PhysRamAlias();
        if (alias)
            return va + alias;
    }
    return va;
}

uint32_t xbox_ContiguousAllocatedBytes(void)
{
    return g_contig_high;
}

/* The mark as a capture recorded it (tools/nvr_replay): the executor reads
 * it to resolve offsets, and a replay allocates nothing. */
void xbox_ContiguousSetAllocatedBytes(uint32_t bytes)
{
    g_contig_high = bytes;
}

/* The in-use map, one byte per 4 KB page of the window: for a device model
 * (the APU) deciding whether a physical address names the window or RAM. */
const volatile uint8_t *xbox_ContiguousPageMap(void)
{
    return g_contig_used;
}

/* Bytes in use right now. */
uint32_t xbox_ContiguousInUseBytes(void)
{
    return g_contig_pages_in_use * CONTIG_PAGE;
}


/* Shrink block i to `keep` bytes and record what follows it as a free block
 * of its own, in the next slot: an empty slot there (a neighbour merged away)
 * is reused, else the table above moves up one. The remainder merges with a
 * free block right after it. Index order stays address order, which the
 * coalescing in heap_free_unlocked relies on. A full table leaves block i
 * whole. Caller holds the heap lock. */
static void heap_split_after(int i, uint32_t keep)
{
    uint32_t rest_addr = g_heap_blocks[i].addr + keep;
    uint32_t rest = g_heap_blocks[i].size - keep;
    int j = i + 1;

    if (keep >= g_heap_blocks[i].size) {             /* nothing to split off: a caller bug */
        static int said;
        if (said++ < 4)
            fprintf(stderr, "  [HEAP] split refused: block 0x%08X of %u bytes, keep %u\n",
                    g_heap_blocks[i].addr, g_heap_blocks[i].size, keep);
        return;
    }

    if (j < g_heap_block_count && g_heap_blocks[j].free && g_heap_blocks[j].size
            && g_heap_blocks[j].addr == rest_addr + rest) {
        g_heap_blocks[j].addr = rest_addr;           /* grow the free neighbour down */
        g_heap_blocks[j].size += rest;
        g_heap_blocks[i].size = keep;
        return;
    }
    if (!(j < g_heap_block_count && g_heap_blocks[j].free && !g_heap_blocks[j].size)) {
        if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS)
            return;
        memmove(&g_heap_blocks[j + 1], &g_heap_blocks[j],
                (size_t)(g_heap_block_count - j) * sizeof g_heap_blocks[0]);
        g_heap_block_count++;
    }
    g_heap_blocks[j].addr = rest_addr;
    g_heap_blocks[j].size = rest;
    g_heap_blocks[j].free = 1;
    g_heap_blocks[i].size = keep;
}

static void rsv_heap_block(uint32_t page, uint32_t *base, uint32_t *end)
{
    int i;

    for (i = 0; i < g_heap_block_count; i++) {
        uint32_t a = g_heap_blocks[i].addr, n = g_heap_blocks[i].size;

        if (g_heap_blocks[i].free || !n)
            continue;
        if ((a & ~0xFFFu) > page) {
            if ((a & ~0xFFFu) < *end)
                *end = a & ~0xFFFu;
        } else if (!(a & 0xFFFu) && page - a < n) {
            *base = a;
            *end = (a + n + 0xFFFu) & ~0xFFFu;
            return;
        }
    }
}

static uint32_t heap_alloc_unlocked(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    for (int i = 0; i < g_heap_block_count; i++) {
        if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
            continue;
        }
        if (g_heap_blocks[i].addr & (alignment - 1)) {
            continue;   /* wrong alignment for this request */
        }
        g_heap_blocks[i].free = 0;
        result = g_heap_blocks[i].addr;
        /* A freed block far bigger than the request is split, not handed out
         * whole (upstream 9d65200). Kung Fu Chaos frees a level's 6.8 MB
         * buffers when it leaves a match load with B; the next small requests
         * each took one of them whole, and reloading the menu then found no
         * room for its own 6.8 MB buffer: malloc returned 0 and the game
         * crashed. Small slack keeps the old behaviour, so most reuse is
         * unchanged.
         *
         * Opt-in here (RECOMP_HEAP_SPLIT=1), unlike upstream: with it on,
         * Wreckless's attract demo dies at flip ~880 on a divide by zero in
         * DSOUND (sub_0012C86C, `div esi` with esi = [this+0x64], 0), just
         * after loading data/car01/car.mps, every run; off, it plays on
         * (2026-11-23). That was this split's own bug (fixed below): a
         * request rounding up past a reused block underflowed the size test
         * and the "remainder" was the next live block, so a 224-byte DSOUND
         * object was laid over a live 284-byte one (Wreckless's heap trace).
         * Still opt-in: no title of ours needs it. */
        {
            static int split = -1;
            uint32_t want = (size + 15u) & ~15u;
            if (split < 0) {
                const char *e = recomp_env(RENV_HEAP_SPLIT);
                split = e && e[0] == '1';
            }
            /* Compared without the subtraction: a block reused by a request
             * that rounds up past it (292 bytes for 289-292) made
             * `size - want` underflow, passed the test, and split off a
             * "free" remainder that was the next live block -- handed out
             * again to the next small request (Wreckless's DSOUND crash). */
            if (split && g_heap_blocks[i].size >= want
                    && g_heap_blocks[i].size - want >= 0x10000u)
                heap_split_after(i, want);
        }
        memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
        return result;
    }

    /* Align the next pointer */
    if (!g_heap_next) xbox_heap_reset_base();
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    /* mem_alias: the contiguous arena fills the same RAM from the top; the
     * heap stops where it starts (g_alias_floor), or goes on above the
     * window's 64 MB in a larger map. */
    if (g_mem_alias && result < XBOX_CONTIG_SIZE
            && (uint64_t)result + size > g_alias_floor) {
        static int said;
        if (XBOX_HEAP_TOP > XBOX_CONTIG_SIZE) {
            result = (XBOX_CONTIG_SIZE + alignment - 1) & ~(alignment - 1);
        } else if (said++ < 4) {
            XR_ERROR("xbox_HeapAlloc: mem_alias: %u bytes at 0x%08X would"
                     " reach the contiguous arena at 0x%08X\n",
                     size, result, g_alias_floor);
        }
    }
    if (g_mem_alias && result < XBOX_CONTIG_SIZE
            && (uint64_t)result + size > g_alias_floor)
        result = XBOX_HEAP_TOP;              /* out of memory, below */

    /* The reservation table's lowest range (or its end), when it is on, is the
     * heap's end. */
    if (result + size > XBOX_HEAP_TOP
            || (xbox_ReservationTableOn()
                && (uint64_t)result + size > (s_rsv_n ? s_rsv[0].base : rsv_top()))) {
        XR_ERROR( "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
static uint32_t heap_block_size_unlocked(uint32_t xbox_va)
{
    int i;

    if (!xbox_va)
        return 0;
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size)
            return g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
    }
    return 0;
}

static void heap_free_unlocked(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        xbox_HeapReprotect(xbox_va, g_heap_blocks[i].size, 0x04u);
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. */
        if (i + 1 < g_heap_block_count && g_heap_blocks[i + 1].free &&
            g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[i + 1].addr) {
            g_heap_blocks[i].size += g_heap_blocks[i + 1].size;
            g_heap_blocks[i + 1].size = 0;
            g_heap_blocks[i + 1].addr = 0;
        }
        if (i > 0 && g_heap_blocks[i - 1].free &&
            g_heap_blocks[i - 1].addr + g_heap_blocks[i - 1].size == g_heap_blocks[i].addr) {
            g_heap_blocks[i - 1].size += g_heap_blocks[i].size;
            g_heap_blocks[i].size = 0;
            g_heap_blocks[i].addr = 0;
        }
        return;
    }
}

/* The heap is shared by every guest thread, and nothing serialised it. Two
 * threads allocating at once could both take the same free block (both see
 * free, both clear it, both return its address), and a free racing an alloc
 * could coalesce a block out from under it. Worker threads take their stacks
 * and TIBs from here (xbox_AllocThreadStack, xbox_AllocThreadTib) while the
 * title's other threads allocate, so the window is real even where no crash
 * has yet been traced to it. */
static volatile LONG s_heap_lock;

static void heap_lock(void)
{
    while (InterlockedCompareExchange(&s_heap_lock, 1, 0) != 0)
        SwitchToThread();
}

static void heap_unlock(void)
{
    InterlockedExchange(&s_heap_lock, 0);
}

/* RECOMP_HEAP_TRACE=<va>: log every allocation and free of the block that
 * holds that guest address, with the guest return address of the caller.
 * For "who else owns this memory" questions; off unless set. */
static uint32_t heap_trace_va(void)
{
    static int init;
    static uint32_t va;
    if (!init) {
        const char *e = recomp_env(RENV_HEAP_TRACE);
        va = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
        init = 1;
    }
    return va;
}

static uint32_t heap_trace_caller(void)
{
    if (g_esp < 0x1000)
        return 0;
    return *(uint32_t *)((uintptr_t)g_esp + g_memory_offset);
}

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t r, t = heap_trace_va();
    heap_lock();
    r = heap_alloc_unlocked(size, alignment);
    heap_unlock();
    if (t && r && t >= r && t < r + (size < 16 ? 16 : size)) {
        fprintf(stderr, "  [HEAP-TRACE] alloc 0x%08X size %u align %u"
                " (caller 0x%08X, esp 0x%08X)\n",
                r, size, alignment, heap_trace_caller(), g_esp);
        fflush(stderr);
    }
    return r;
}

uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    uint32_t r;
    heap_lock();
    r = heap_block_size_unlocked(xbox_va);
    heap_unlock();
    return r;
}

uint32_t xbox_HeapEnd(void)
{
    return *(volatile uint32_t *)&g_heap_next;
}

/* Heap space no live block holds: a block the heap took back, or above
 * everything it has handed out. Space below the bump pointer that is in no
 * block is not known to be free (the table was full when it went out), and
 * the reservations above RAM (xbox_ReserveAlloc) are not heap space.
 * (spriteice/xboxrecomp 8fb950e, MIT.) */
int xbox_HeapIsFreeSpace(uint32_t xbox_va)
{
    int i, live = 0, freed = 0, free_space;

    if (xbox_va < XBOX_HEAP_BASE || xbox_va >= XBOX_HEAP_TOP)
        return 0;
    if (xbox_va >= g_xbox_total_ram && xbox_va < g_reserve_next)
        return 0;
    heap_lock();
    for (i = 0; i < g_heap_block_count; i++) {
        uint32_t a = g_heap_blocks[i].addr;
        if (!g_heap_blocks[i].size || xbox_va < a
                || xbox_va - a >= g_heap_blocks[i].size)
            continue;
        if (g_heap_blocks[i].free) freed = 1; else live = 1;
        break;
    }
    free_space = !live && (freed || (g_heap_next && xbox_va >= g_heap_next));
    heap_unlock();
    return free_space;
}

/* Bytes in live heap blocks: what MmQueryStatistics subtracts from the
 * console's 64 MB along with the contiguous arena (MechAssault 2). */
uint32_t xbox_HeapInUseBytes(void)
{
    uint64_t sum = 0;

    heap_lock();
    for (int i = 0; i < g_heap_block_count; i++)
        if (!g_heap_blocks[i].free)
            sum += g_heap_blocks[i].size;
    heap_unlock();
    return sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)sum;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    uint32_t t = heap_trace_va(), sz = 0;
    heap_lock();
    if (t)
        sz = heap_block_size_unlocked(xbox_va);
    heap_free_unlocked(xbox_va);
    heap_unlock();
    if (t && xbox_va && t >= xbox_va && t < xbox_va + sz) {
        fprintf(stderr, "  [HEAP-TRACE] free 0x%08X size %u"
                " (caller 0x%08X, esp 0x%08X)\n",
                xbox_va, sz, heap_trace_caller(), g_esp);
        fflush(stderr);
    }
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}

/* Per-fiber copies of the two native jump stacks (s_jmp, s_eh; xapi_fiber.c). A
 * fiber runs on its own host stack, so the entries another fiber of this
 * thread armed are not its frames: each switch stores the outgoing fiber's
 * entries and loads the incoming one's (a new fiber starts with none). Only
 * the used entries are copied; a jmp_buf moved out and back on the same
 * thread is the same jmp_buf. */
struct xbox_jmp_state {
    int jmp_used, eh_used;
    recomp_jmp_slot jmp[RECOMP_JMPBUF_SLOTS];
    recomp_eh_anchor_slot eh[RECOMP_EH_ANCHORS];
};

struct xbox_jmp_state *xbox_jmp_state_new(void)
{
    return (struct xbox_jmp_state *)calloc(1, sizeof(struct xbox_jmp_state));
}

void xbox_jmp_state_free(struct xbox_jmp_state *st)
{
    free(st);
}

void xbox_jmp_state_store(struct xbox_jmp_state *st)
{
    st->jmp_used = s_jmp_used;
    st->eh_used = s_eh_used;
    memcpy(st->jmp, s_jmp, sizeof(s_jmp[0]) * (size_t)s_jmp_used);
    memcpy(st->eh, s_eh, sizeof(s_eh[0]) * (size_t)s_eh_used);
}

void xbox_jmp_state_load(const struct xbox_jmp_state *st)
{
    s_jmp_used = st->jmp_used;
    s_eh_used = st->eh_used;
    memcpy(s_jmp, st->jmp, sizeof(s_jmp[0]) * (size_t)s_jmp_used);
    memcpy(s_eh, st->eh, sizeof(s_eh[0]) * (size_t)s_eh_used);
}
