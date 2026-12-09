/*
 * Host helpers the APU code is written against: atomics on registers, a
 * monotonic clock, threads, and access to the guest's physical memory.
 * The names follow the QEMU style the APU code has always used, so that code
 * reads the same; each is a thin wrapper over the host layer (win32_compat
 * on POSIX hosts, Win32 itself on Windows) through src/nv2a/qemu_shim.h.
 *
 * AntBox's own file (MIT, see LICENSE), 2026-12-09. It replaced a larger
 * shim released under the LGPL whose other stubs (SDL audio, libsamplerate,
 * VM state, the QEMU object model, PCI) nothing used any more.
 */
#ifndef APU_SHIM_H
#define APU_SHIM_H

#include "../nv2a/qemu_shim.h"
#include <math.h>
#include <stdarg.h>

/* ---- Atomic read-modify-write on a 32-bit register word ---------------- */
#ifndef qatomic_or
#ifdef _MSC_VER
#define qatomic_or(p, v)  _InterlockedOr((long volatile *)(p), (long)(v))
#define qatomic_and(p, v) _InterlockedAnd((long volatile *)(p), (long)(v))
#else
#define qatomic_or(p, v)  __sync_fetch_and_or((p), (v))
#define qatomic_and(p, v) __sync_fetch_and_and((p), (v))
#endif
#endif

/* ---- Monotonic clock --------------------------------------------------- */
#define QEMU_CLOCK_REALTIME 1

/* Microseconds from the host's performance counter. Whole seconds and the
 * remainder are scaled apart: count * 1e6 overflows int64 after about 2.5
 * hours when the counter runs in nanoseconds (POSIX hosts). */
static inline int64_t qemu_clock_get_us(int clock)
{
    LARGE_INTEGER hz, now;
    (void)clock;
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&now);
    return (int64_t)(now.QuadPart / hz.QuadPart) * 1000000LL
         + (int64_t)(now.QuadPart % hz.QuadPart) * 1000000LL / hz.QuadPart;
}

static inline int64_t qemu_clock_get_ms(int clock)
{
    return qemu_clock_get_us(clock) / 1000;
}

/* ---- Threads ----------------------------------------------------------- */
#define QEMU_THREAD_JOINABLE 0

/* Wait on c (m held) for at most ms milliseconds. */
static inline void qemu_cond_timedwait(QemuCond *c, QemuMutex *m, int ms)
{
    SleepConditionVariableCS(&c->cv, &m->cs, (DWORD)ms);
}

static inline void qemu_thread_create(QemuThread *t, const char *name,
                                      void *(*fn)(void *), void *arg, int mode)
{
    (void)name;
    (void)mode;
    t->thread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)fn, arg, 0, NULL);
}

static inline void qemu_thread_join(QemuThread *t)
{
    WaitForSingleObject(t->thread, INFINITE);
    CloseHandle(t->thread);
}

/* ---- Guest physical memory ---------------------------------------------
 * Every access goes through mcpx_apu_phys (apu_core.c), which maps a
 * physical address the title gave the APU to host memory. The address-space
 * argument is kept for the call shape and ignored. Accesses are native
 * (little-endian on every host AntBox supports). */
extern uint8_t *g_apu_ram_ptr;            /* the guest's RAM, set at init */
uint8_t *mcpx_apu_phys(uint64_t addr);
const char *mcpx_apu_phys_class(uint64_t addr);

static int apu_shim_address_space;
#define address_space_memory (&apu_shim_address_space)

#define TARGET_PAGE_SIZE 4096

static inline uint32_t ldl_le_phys(void *as, hwaddr a) { (void)as; return *(uint32_t *)mcpx_apu_phys(a); }
static inline uint16_t lduw_le_phys(void *as, hwaddr a) { (void)as; return *(uint16_t *)mcpx_apu_phys(a); }
static inline uint8_t  ldub_phys(void *as, hwaddr a)    { (void)as; return *(uint8_t *)mcpx_apu_phys(a); }
static inline void stl_le_phys(void *as, hwaddr a, uint32_t v) { (void)as; *(uint32_t *)mcpx_apu_phys(a) = v; }
static inline void stw_le_phys(void *as, hwaddr a, uint16_t v) { (void)as; *(uint16_t *)mcpx_apu_phys(a) = v; }
static inline void stb_phys(void *as, hwaddr a, uint8_t v)     { (void)as; *(uint8_t *)mcpx_apu_phys(a) = v; }

/* ---- Odds and ends the core uses ---------------------------------------- */
#define MCPX_APU_DEVICE(p) ((MCPXAPUState *)(p))

/* Report a set-up error the core recovered from, then free it. */
static inline void warn_reportf_err(Error *err, const char *prefix, ...)
{
    if (!err)
        return;
    fprintf(stderr, "[APU-WARN] %s%s\n", prefix ? prefix : "", err->msg);
    error_free(err);
}

#endif /* APU_SHIM_H */
