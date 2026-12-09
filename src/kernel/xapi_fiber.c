/*
 * xapi_fiber.c - XAPI fibers on host coroutines.
 *
 * XAPI's SwitchToFiber saves the callee-saved registers and fs:[0] on the
 * current fiber's stack, stores the stack pointer in the current fiber's
 * record (+0xC), loads the other fiber's, records it as the thread's current
 * fiber (a TLS variable) and pops the same five values off the new stack
 * before its `ret 4`. Recompiled code cannot follow that: its return
 * addresses and locals live on the host stack, so the C function that called
 * SwitchToFiber would return into the other fiber's guest frames. So each
 * fiber gets a host stack of its own (ucontext; Windows fibers), and its own
 * copy of the thread-local guest registers, and a switch moves the host
 * thread between them.
 *
 * The idea follows hk21x/XboxXBERecomp 36d1beb5 and jbond2003/XboxXBERecomp
 * 4770352a (both MIT); written here for AntBox's runtime: the registers are
 * AntBox's RECOMP_TLS globals (the set kernel_hal.c's IRQ path saves), the
 * two native jump stacks travel with the fiber (xbox_jmp_state_*), and the
 * XAPI offsets come from the guest's own SwitchToFiber code
 * (xdk/host_overrides.toml reads them out of it at recompile time).
 *
 * What XAPI's own code does is kept: CreateFiber and ConvertThreadToFiber
 * still run recompiled (they only build records), and the guest-visible
 * bookkeeping of a switch (the five saved values, +0xC, the current fiber in
 * TLS, fs:[0]) is written as XAPI writes it [verified: XDK 5849 library
 * code; record +0 FiberData, +4 StackBase, +8 StackLimit, +0xC saved esp,
 * and CreateFiber's first frame: fs:[0] = -1, four zero registers, then
 * XapiFiberStartup as the return address with the start routine above it].
 * A fiber never switched to by this code starts from that frame: its saved
 * values are popped and the return address is called, so XapiFiberStartup
 * runs recompiled and calls the start routine.
 *
 * Entry points are the handlers of tools/recomp --host-overrides:
 *   xapi_fiber_switch(tls_index_va, current_fiber_tls_offset) for
 *     SwitchToFiber; returns 1 (it does the whole call) or 0 when it cannot
 *     (no fiber; no coroutines on this host), and the recompiled body runs.
 *   xapi_fiber_delete() for DeleteFiber: frees the fiber's host stack and
 *     returns 0, so the recompiled body frees the guest stack.
 *
 * Fibers belong to the host thread that first switched to them (as on the
 * console, where a fiber runs on the thread that switches to it; switching
 * one thread to another thread's fiber is not supported there either).
 */
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 600         /* ucontext on macOS */
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS, g_fs_base, RecompXmm/Mmx */

#if defined(_WIN32)
#define XAPI_FIBER_WIN 1
#elif defined(__ANDROID__)
#define XAPI_FIBER_NONE 1         /* bionic has no makecontext */
#else
#define XAPI_FIBER_UCONTEXT 1
#include <sys/mman.h>
#include <ucontext.h>
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);

struct xbox_jmp_state;
struct xbox_jmp_state *xbox_jmp_state_new(void);
void xbox_jmp_state_free(struct xbox_jmp_state *st);
void xbox_jmp_state_store(struct xbox_jmp_state *st);
void xbox_jmp_state_load(const struct xbox_jmp_state *st);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_ebp, g_esp;
extern RECOMP_TLS uint32_t g_seh_ebp, g_eflags;
extern RECOMP_TLS int g_df, g_fp_top, g_fp_cmp;
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS uint16_t g_fp_control_word, g_fp_cc;
extern RECOMP_TLS uint32_t g_mxcsr;
extern RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
extern RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
extern RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
extern RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;

/* Reserved, committed as touched: recompiled code nests host frames as deep
 * as the guest's calls, as AntBox's threads (win32_compat.c, 16 MiB). */
#define XAPI_FIBER_HOST_STACK ((size_t)16 << 20)

typedef struct {
    uint32_t eax, ecx, edx, ebx, esi, edi, ebp, esp, seh_ebp, eflags;
    int df, fp_top, fp_cmp;
    double fp[8];
    uint16_t fp_cw, fp_cc;
    uint32_t mxcsr;
    RecompXmm xmm[8];
    RecompMmx mm[8];
} FiberRegs;

typedef struct HostFiber {
    struct HostFiber *next;
    uint32_t record;              /* the guest fiber record's address */
    int is_thread;                /* the thread's own stack, not ours */
    int running;                  /* some host thread is on it now */
    int started;                  /* has run (a thread's own fiber has) */
    DWORD owner;                  /* the host thread it runs on, once started */
    FiberRegs regs;               /* while switched out */
    uint32_t exception_list;      /* fs:[0] while switched out */
    struct xbox_jmp_state *jmp;   /* the native jump stacks while out */
#if defined(XAPI_FIBER_WIN)
    void *handle;
#elif defined(XAPI_FIBER_UCONTEXT)
    ucontext_t uc;
    void *stack;
#endif
} HostFiber;

static HostFiber *s_fibers;       /* every fiber with host state */
static volatile LONG s_lock;

static void fibers_lock(void)
{
    while (InterlockedCompareExchange(&s_lock, 1, 0) != 0)
        ;
}

static void fibers_unlock(void)
{
    InterlockedExchange(&s_lock, 0);
}

/* Guest memory as the generated code reaches it. */
extern ptrdiff_t g_xbox_mem_offset;

static inline uint8_t *gp(uint32_t va)
{
    return (uint8_t *)g_xbox_mem_offset + va;
}
static inline uint32_t rd32(uint32_t va) { uint32_t v; memcpy(&v, gp(va), 4); return v; }
static inline void wr32(uint32_t va, uint32_t v) { memcpy(gp(va), &v, 4); }

static void regs_save(FiberRegs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esi = g_esi; r->edi = g_edi; r->ebp = g_ebp; r->esp = g_esp;
    r->seh_ebp = g_seh_ebp; r->eflags = g_eflags; r->df = g_df;
    r->fp_top = g_fp_top; r->fp_cmp = g_fp_cmp;
    memcpy(r->fp, g_fp_stack, sizeof r->fp);
    r->fp_cw = g_fp_control_word; r->fp_cc = g_fp_cc; r->mxcsr = g_mxcsr;
    r->xmm[0] = g_xmm0; r->xmm[1] = g_xmm1; r->xmm[2] = g_xmm2; r->xmm[3] = g_xmm3;
    r->xmm[4] = g_xmm4; r->xmm[5] = g_xmm5; r->xmm[6] = g_xmm6; r->xmm[7] = g_xmm7;
    r->mm[0] = g_mm0; r->mm[1] = g_mm1; r->mm[2] = g_mm2; r->mm[3] = g_mm3;
    r->mm[4] = g_mm4; r->mm[5] = g_mm5; r->mm[6] = g_mm6; r->mm[7] = g_mm7;
}

static void regs_restore(const FiberRegs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esi = r->esi; g_edi = r->edi; g_ebp = r->ebp; g_esp = r->esp;
    g_seh_ebp = r->seh_ebp; g_eflags = r->eflags; g_df = r->df;
    g_fp_top = r->fp_top; g_fp_cmp = r->fp_cmp;
    memcpy(g_fp_stack, r->fp, sizeof r->fp);
    g_fp_control_word = r->fp_cw; g_fp_cc = r->fp_cc; g_mxcsr = r->mxcsr;
    g_xmm0 = r->xmm[0]; g_xmm1 = r->xmm[1]; g_xmm2 = r->xmm[2]; g_xmm3 = r->xmm[3];
    g_xmm4 = r->xmm[4]; g_xmm5 = r->xmm[5]; g_xmm6 = r->xmm[6]; g_xmm7 = r->xmm[7];
    g_mm0 = r->mm[0]; g_mm1 = r->mm[1]; g_mm2 = r->mm[2]; g_mm3 = r->mm[3];
    g_mm4 = r->mm[4]; g_mm5 = r->mm[5]; g_mm6 = r->mm[6]; g_mm7 = r->mm[7];
}

static HostFiber *find_locked(uint32_t record)
{
    HostFiber *f;
    for (f = s_fibers; f; f = f->next)
        if (f->record == record)
            return f;
    return NULL;
}

/* The thread's TLS block as XAPI finds it: the image's TLS index (negative
 * on the Xbox) counts dwords from the TIB's StackBase (fs:[4]). */
static uint32_t tls_block(uint32_t tls_index_va)
{
    int32_t index = (int32_t)rd32(tls_index_va);
    return rd32(rd32(g_fs_base + 4) + (uint32_t)(index * 4));
}

static void host_fiber_release(HostFiber *f)
{
#if defined(XAPI_FIBER_WIN)
    if (f->handle && !f->is_thread)
        DeleteFiber(f->handle);
#elif defined(XAPI_FIBER_UCONTEXT)
    if (f->stack)
        munmap(f->stack, XAPI_FIBER_HOST_STACK);
#endif
    xbox_jmp_state_free(f->jmp);
    free(f);
}

/* A fiber's first host frame: pop what CreateFiber left on its guest stack,
 * as SwitchToFiber's epilogue would, and run the return address
 * (XapiFiberStartup, recompiled), which calls the start routine. */
static void fiber_run(HostFiber *f)
{
    uint32_t esp, ret;
    recomp_func_t fn;

    regs_restore(&f->regs);
    xbox_jmp_state_load(f->jmp);             /* none armed yet */
    esp = rd32(f->record + 0x0Cu);
    wr32(g_fs_base + 0, rd32(esp));          /* fs:[0] */
    g_ebx = rd32(esp + 4);
    g_edi = rd32(esp + 8);
    g_esi = rd32(esp + 12);
    g_ebp = rd32(esp + 16);
    ret = rd32(esp + 20);
    g_esp = esp + 24 + 4;                    /* ret 4 */
    g_seh_ebp = g_ebp;
    fn = recomp_lookup(ret);
    if (!fn)
        fn = recomp_lookup_manual(ret);
    if (!fn) {
        fprintf(stderr, "  [XAPI] fiber 0x%08X starts at 0x%08X, which is not a"
                " recompiled function\n", f->record, ret);
        abort();
    }
    fn();
    /* XapiFiberStartup ends in KeBugCheck when the routine returns. */
    fprintf(stderr, "  [XAPI] fiber 0x%08X returned from 0x%08X\n", f->record, ret);
    abort();
}

#if defined(XAPI_FIBER_WIN)
static void WINAPI fiber_entry(void *p) { fiber_run((HostFiber *)p); }
#elif defined(XAPI_FIBER_UCONTEXT)
/* makecontext passes ints: the pointer in two halves. */
static void fiber_entry(unsigned lo, unsigned hi)
{
    fiber_run((HostFiber *)(uintptr_t)((uint64_t)lo | ((uint64_t)hi << 32)));
}
#endif

static HostFiber *fiber_new(uint32_t record, int is_thread)
{
    HostFiber *f = (HostFiber *)calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->record = record;
    f->is_thread = is_thread;
    f->started = is_thread;
    f->owner = is_thread ? GetCurrentThreadId() : 0;
    f->jmp = xbox_jmp_state_new();
    if (!f->jmp) {
        free(f);
        return NULL;
    }
#if defined(XAPI_FIBER_WIN)
    if (is_thread) {
        f->handle = IsThreadAFiber() ? GetCurrentFiber()
                                     : ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
    } else {
        f->handle = CreateFiberEx(64u << 10, XAPI_FIBER_HOST_STACK, FIBER_FLAG_FLOAT_SWITCH,
                                  fiber_entry, f);
    }
    if (!f->handle) {
        host_fiber_release(f);
        return NULL;
    }
#elif defined(XAPI_FIBER_UCONTEXT)
    if (!is_thread) {
        uintptr_t p = (uintptr_t)f;
        f->stack = mmap(NULL, XAPI_FIBER_HOST_STACK, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (f->stack == MAP_FAILED) {
            f->stack = NULL;
            host_fiber_release(f);
            return NULL;
        }
        getcontext(&f->uc);
        f->uc.uc_stack.ss_sp = f->stack;
        f->uc.uc_stack.ss_size = XAPI_FIBER_HOST_STACK;
        f->uc.uc_link = NULL;
        makecontext(&f->uc, (void (*)(void))fiber_entry, 2,
                    (unsigned)p, (unsigned)((uint64_t)p >> 32));
    }
#endif
    return f;
}

int xapi_fiber_switch(uint32_t tls_index_va, uint32_t current_offset)
{
#if defined(XAPI_FIBER_NONE)
    static int said;
    (void)tls_index_va; (void)current_offset;
    if (!said) {
        said = 1;
        fprintf(stderr, "  [XAPI] SwitchToFiber: no host coroutines on this"
                " platform; the recompiled body runs\n");
    }
    return 0;
#else
    uint32_t esp = g_esp, to = rd32(esp + 4), tls, from, sp;
    HostFiber *out, *in;

    if (!to)
        return 0;
    tls = tls_block(tls_index_va);
    from = rd32(tls + current_offset);
    if (to == from) {                        /* saves and loads the same */
        g_esp = esp + 8;
        return 1;
    }

    fibers_lock();
    out = find_locked(from);
    if (!out) {                              /* the thread's own fiber */
        out = fiber_new(from, 1);
        if (out) {
            out->next = s_fibers;
            s_fibers = out;
        }
    }
    in = find_locked(to);
    if (!in && out) {
        in = fiber_new(to, 0);
        if (in) {
            in->next = s_fibers;
            s_fibers = in;
        }
    }
    if (!out || !in || in->running
        || (in->started && in->owner != GetCurrentThreadId())) {
        fibers_unlock();
        fprintf(stderr, "  [XAPI] SwitchToFiber 0x%08X -> 0x%08X: %s\n", from, to,
                !out || !in ? "no memory for a host fiber"
                : in->running ? "the fiber is running"
                : "the fiber belongs to another thread");
        return 0;
    }
    if (!in->started)
        in->owner = GetCurrentThreadId();
    out->running = 0;
    in->running = 1;
    fibers_unlock();

    /* The guest bookkeeping, as XAPI's own code leaves it: the five values on
     * the outgoing stack, its record's +0xC, the current fiber in TLS. */
    sp = esp - 20;
    wr32(sp + 16, g_ebp);
    wr32(sp + 12, g_esi);
    wr32(sp + 8, g_edi);
    wr32(sp + 4, g_ebx);
    wr32(sp + 0, rd32(g_fs_base + 0));
    wr32(from + 0x0Cu, sp);
    wr32(tls + current_offset, to);

    /* This fiber's state for when it is switched back to: the call returned
     * (esp past the return address and the argument). */
    g_esp = esp + 8;
    regs_save(&out->regs);
    out->exception_list = rd32(g_fs_base + 0);
    xbox_jmp_state_store(out->jmp);
    if (!in->started) {                      /* new: fiber_run starts it */
        in->started = 1;
        in->regs = out->regs;
    }
    /* A fiber switched out here puts its own state back below, after its
     * own switch returns. */

#if defined(XAPI_FIBER_WIN)
    SwitchToFiber(in->handle);
#else
    swapcontext(&out->uc, &in->uc);
#endif

    /* Switched back to: whoever switched here saved its own state; put ours
     * back. */
    regs_restore(&out->regs);
    wr32(g_fs_base + 0, out->exception_list);
    xbox_jmp_state_load(out->jmp);
    return 1;
#endif
}

int xapi_fiber_delete(void)
{
    uint32_t record = rd32(g_esp + 4);
    HostFiber **pp, *f = NULL;

    fibers_lock();
    for (pp = &s_fibers; *pp; pp = &(*pp)->next) {
        if ((*pp)->record == record) {
            f = *pp;
            if (f->running || f->is_thread) {
                f = NULL;                    /* its stack is in use */
                break;
            }
            *pp = f->next;
            break;
        }
    }
    fibers_unlock();
    if (f)
        host_fiber_release(f);
    return 0;                                /* the body frees the guest stack */
}
