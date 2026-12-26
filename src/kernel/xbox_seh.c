/*
 * xbox_seh.c - guest structured exception dispatch and unwind. See
 * xbox_seh.h for what lives here and why; ANTBOX.md "Guest SEH" for the
 * design and the evidence.
 *
 * The algorithm is the documented x86 one (Microsoft: EXCEPTION_RECORD,
 * EXCEPTION_DISPOSITION, RtlUnwind; Matt Pietrek, "A Crash Course on the
 * Depths of Win32 Structured Exception Handling", MSJ January 1997):
 *
 *   dispatch  for each registration from fs:[0]: check it lies on the stack
 *             above the raise, aligned and climbing; call its handler with
 *             (record, registration, context, &dispatcher context) under a
 *             registration of the dispatcher's own, so a raise inside the
 *             handler is a nested exception; continue execution, continue
 *             the search, or note the nested frame (EXCEPTION_NESTED_CALL
 *             until it is passed). Any other answer is
 *             STATUS_INVALID_DISPOSITION, a continue on a non-continuable
 *             record STATUS_NONCONTINUABLE_EXCEPTION.
 *   unwind    for each registration above the target: unlink it, call its
 *             handler with EXCEPTION_UNWINDING (and EXCEPTION_EXIT_UNWIND
 *             without a target) under the dispatcher's unwind registration;
 *             a collided unwind (an unwind that reaches another unwind's
 *             registration) continues past the frame that unwind was at.
 *
 * The dispatcher's own registrations have a null handler, which an unwind
 * steps over (the C++ runtime's _UnwindNestedFrames relinks one and
 * _JumpToContinuation pops it, cxx_eh.py), and a tag after the two
 * standard fields that says which kind they are and for which frame.
 *
 * Shape from MisterAlex95/Xrecomp src/kernel/xbox_seh.c (MIT); the code is
 * AntBox's, on AntBox's register globals and lookups.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE          /* REG_RIP, Dl_info (the host-fault half) */
#endif
#include "xbox_seh.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#  define SEH_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define SEH_TLS __thread
#else
#  define SEH_TLS _Thread_local
#endif

extern SEH_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern SEH_TLS uint32_t g_ebx, g_esi, g_edi;
extern SEH_TLS uint32_t g_ebp, g_seh_ebp;
extern SEH_TLS uint32_t g_fs_base;
extern ptrdiff_t g_xbox_mem_offset;

typedef void (*seh_guest_fn)(void);
seh_guest_fn recomp_lookup(uint32_t xbox_va);
seh_guest_fn recomp_lookup_manual(uint32_t xbox_va);
seh_guest_fn recomp_lookup_kernel(uint32_t xbox_va);

#ifndef XBOX_SEH_STANDALONE
#include "kernel.h"          /* xbox_CpuOne / xbox_CpuAcquire */
#include "recomp_env.h"
#endif

#define MEM32(va) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))

/* A chain longer than this is corrupt, not deep. */
#define SEH_MAX_FRAMES 512
/* Registrations must lie between the raising esp and this far above it: a
 * sanity bound, not a stack size (worker stacks live in the heap, not in
 * the main stack's range, so the main stack's bounds do not apply). */
#define SEH_STACK_SPAN 0x01000000u

/* The dispatcher's own registrations: next, handler 0, tag, frame. */
#define SEH_TAG_DISPATCH 0x48455344u   /* 'DSEH' */
#define SEH_TAG_UNWIND   0x48455355u   /* 'USEH' */
#define SEH_OWN_SIZE     16u

/* ---- settings ----------------------------------------------------------- */

static int s_mode = -1;      /* RECOMP_SEH */
static int s_cxx  = -1;      /* RECOMP_EH_DISPATCH */

int xbox_SehMode(void)
{
    if (s_mode < 0) {
#ifndef XBOX_SEH_STANDALONE
        const char *v = recomp_env(RENV_SEH);
#else
        const char *v = getenv("RECOMP_SEH");
#endif
        s_mode = (v && *v) ? atoi(v) : 0;
        if (s_mode < 0 || s_mode > 2)
            s_mode = 0;
        if (s_mode) {
            fprintf(stderr, "  [SEH] RECOMP_SEH=%d: every raise dispatches through the"
                            " guest's handlers%s\n", s_mode,
                    s_mode == 2 ? ", host faults in lifted code too" : "");
            fflush(stderr);
        }
    }
    return s_mode;
}

static int cxx_dispatch(void)
{
    if (s_cxx < 0) {
        const char *v = getenv("RECOMP_EH_DISPATCH");
        s_cxx = !(v && v[0] == '0');
    }
    return s_cxx;
}

void xbox_SehConfigure(int mode, int cxx)
{
    s_mode = mode;
    s_cxx = cxx;
}

int xbox_SehWantsDispatch(uint32_t code)
{
    if (code == XBOX_STATUS_CXX_EXCEPTION)
        return cxx_dispatch() || xbox_SehMode() > 0;
    return xbox_SehMode() > 0;
}

/* ---- counters ----------------------------------------------------------- */

static XboxSehStats s_stats;

void xbox_SehStats(XboxSehStats *out, int reset)
{
    if (out)
        *out = s_stats;
    if (reset)
        memset(&s_stats, 0, sizeof s_stats);
}

/* ---- calling guest handlers -------------------------------------------- */

static void push32(uint32_t v)
{
    g_esp -= 4;
    MEM32(g_esp) = v;
}

static seh_guest_fn lookup(uint32_t va)
{
    seh_guest_fn fn = recomp_lookup_manual(va);
    if (!fn) fn = recomp_lookup(va);
    if (!fn) fn = recomp_lookup_kernel(va);
    return fn;
}

/* Guest code is about to run inside a kernel call: under cpu=one it runs
 * holding the CPU, as any guest code does (the call's own release is undone
 * here; the call's return finds the CPU already held). A resume longjmps
 * past the call's return, so this also keeps a resumed thread from running
 * without the CPU. */
static void guest_enter(void)
{
#ifndef XBOX_SEH_STANDALONE
    if (xbox_CpuOne())
        xbox_CpuAcquire();
#endif
}

/* EXCEPTION_DISPOSITION handler(record, frame, context, dispatcher context),
 * cdecl, under the dispatcher's own registration {tag, frame}. The callee-
 * saved registers and the frame globals come back as they were: the handler
 * runs on the dispatcher's behalf, and the generated code's ebp narrowing
 * assumes a call leaves g_ebp and g_seh_ebp alone (see CallbackRegs in
 * kernel_bridge.c). */
static uint32_t call_handler(uint32_t handler, uint32_t record, uint32_t frame,
                             uint32_t context, uint32_t *dispatcher_ctx,
                             uint32_t tag)
{
    seh_guest_fn fn = handler ? lookup(handler) : NULL;
    uint32_t esp_was = g_esp, ebx = g_ebx, esi = g_esi, edi = g_edi;
    uint32_t ebp = g_ebp, seh = g_seh_ebp, own, dctx, disp;

    if (!fn) {
        static int said;
        if (said++ < 8) {
            fprintf(stderr, "  [SEH] handler 0x%08X of frame 0x%08X is not lifted"
                            " code: skipped\n", handler, frame);
            fflush(stderr);
        }
        return XBOX_DISP_CONTINUE_SEARCH;
    }

    s_stats.handlers++;
    g_esp = (g_esp - 4) & ~3u;
    dctx = g_esp;                          /* the dispatcher-context slot */
    MEM32(dctx) = 0;
    g_esp -= SEH_OWN_SIZE;
    own = g_esp;
    MEM32(own + 0)  = MEM32(g_fs_base);
    MEM32(own + 4)  = 0;
    MEM32(own + 8)  = tag;
    MEM32(own + 12) = frame;
    MEM32(g_fs_base) = own;

    push32(dctx);
    push32(context);
    push32(frame);
    push32(record);
    push32(0);                             /* return address */
    g_ebp = g_seh_ebp = ebp;
    fn();
    disp = g_eax;
    *dispatcher_ctx = MEM32(dctx);

    /* Unlink ours: whatever the handler linked above it is gone with it. */
    MEM32(g_fs_base) = MEM32(own + 0);
    g_esp = esp_was;
    g_ebx = ebx; g_esi = esi; g_edi = edi;
    g_ebp = ebp; g_seh_ebp = seh;
    return disp;
}

/* A registration a walk may follow: aligned, above the walk's start and
 * within SEH_STACK_SPAN of it, and above the one before (a chain only
 * climbs; anything else is a cycle or corruption). */
static int frame_ok(uint32_t reg, uint32_t lo, uint32_t prev)
{
    if (reg & 3u)
        return 0;
    if (reg < lo || reg - lo >= SEH_STACK_SPAN)
        return 0;
    if (prev && reg <= prev)
        return 0;
    return 1;
}

/* The dispatcher's own registration, by its tag; 0 if `reg` is not one. */
static uint32_t own_tag(uint32_t reg)
{
    uint32_t tag;
    if (MEM32(reg + 4) != 0)
        return 0;
    tag = MEM32(reg + 8);
    return (tag == SEH_TAG_DISPATCH || tag == SEH_TAG_UNWIND) ? tag : 0;
}

/* ---- dispatch ----------------------------------------------------------- */

static int dispatch_depth;

static void raise_nested(uint32_t status, uint32_t record_va, uint32_t context_va);

int xbox_SehDispatch(uint32_t record_va, uint32_t context_va)
{
    uint32_t lo = g_esp, reg, prev = 0, nested = 0;
    int guard;

    s_stats.raises++;
    guest_enter();
    for (guard = 0; guard < SEH_MAX_FRAMES; guard++) {
        uint32_t disp, dctx = 0, tag;

        reg = prev ? MEM32(prev) : MEM32(g_fs_base);
        if (reg == XBOX_SEH_END_OF_CHAIN || reg == 0)
            break;
        if (!frame_ok(reg, lo, prev)) {
            MEM32(record_va + XBOX_EXCREC_FLAGS) |= XBOX_EXCEPTION_STACK_INVALID;
            fprintf(stderr, "  [SEH] registration 0x%08X is not on the stack above"
                            " 0x%08X: chain ends there\n", reg, lo);
            fflush(stderr);
            break;
        }

        tag = own_tag(reg);
        if (tag == SEH_TAG_DISPATCH) {
            /* An outer dispatch is running this frame's handler: the raise
             * came from inside it. Nested until that frame is passed. */
            disp = XBOX_DISP_NESTED_EXCEPTION;
            dctx = MEM32(reg + 12);
        } else if (tag) {
            disp = XBOX_DISP_CONTINUE_SEARCH;
        } else {
            disp = call_handler(MEM32(reg + 4), record_va, reg, context_va, &dctx,
                                SEH_TAG_DISPATCH);
        }

        if (nested && reg == nested) {
            MEM32(record_va + XBOX_EXCREC_FLAGS) &= ~XBOX_EXCEPTION_NESTED_CALL;
            nested = 0;
        }

        switch (disp) {
        case XBOX_DISP_CONTINUE_EXECUTION:
            if (MEM32(record_va + XBOX_EXCREC_FLAGS) & XBOX_EXCEPTION_NONCONTINUABLE) {
                raise_nested(XBOX_STATUS_NONCONTINUABLE, record_va, context_va);
                return 0;
            }
            s_stats.handled++;
            return 1;
        case XBOX_DISP_CONTINUE_SEARCH:
            break;
        case XBOX_DISP_NESTED_EXCEPTION:
            MEM32(record_va + XBOX_EXCREC_FLAGS) |= XBOX_EXCEPTION_NESTED_CALL;
            if (dctx > nested)
                nested = dctx;
            break;
        default:
            raise_nested(XBOX_STATUS_INVALID_DISPOSITION, record_va, context_va);
            return 0;
        }
        prev = reg;
    }
    s_stats.unhandled++;
    return 0;
}

/* STATUS_NONCONTINUABLE_EXCEPTION / STATUS_INVALID_DISPOSITION: a new,
 * non-continuable record chained to the one that went wrong, raised from
 * here. Bounded: a handler that keeps answering wrongly ends the chain. */
static void raise_nested(uint32_t status, uint32_t record_va, uint32_t context_va)
{
    uint32_t esp_was = g_esp, rec;

    fprintf(stderr, "  [SEH] 0x%08X raised over record 0x%08X\n", status, record_va);
    fflush(stderr);
    if (dispatch_depth >= 4)
        return;
    dispatch_depth++;
    g_esp = (g_esp - XBOX_EXCREC_SIZE) & ~3u;
    rec = g_esp;
    memset((void *)((uintptr_t)rec + g_xbox_mem_offset), 0, XBOX_EXCREC_SIZE);
    MEM32(rec + XBOX_EXCREC_CODE)    = status;
    MEM32(rec + XBOX_EXCREC_FLAGS)   = XBOX_EXCEPTION_NONCONTINUABLE;
    MEM32(rec + XBOX_EXCREC_RECORD)  = record_va;
    MEM32(rec + XBOX_EXCREC_ADDRESS) = MEM32(record_va + XBOX_EXCREC_ADDRESS);
    xbox_SehDispatch(rec, context_va);
    g_esp = esp_was;
    dispatch_depth--;
}

/* ---- raise -------------------------------------------------------------- */

static void capture_context(uint32_t ctx, uint32_t eip, uint32_t esp_after)
{
    memset((void *)((uintptr_t)ctx + g_xbox_mem_offset), 0, XBOX_CTX_SIZE);
    MEM32(ctx + XBOX_CTX_FLAGS)  = XBOX_CONTEXT_FULL;
    MEM32(ctx + XBOX_CTX_EDI)    = g_edi;
    MEM32(ctx + XBOX_CTX_ESI)    = g_esi;
    MEM32(ctx + XBOX_CTX_EBX)    = g_ebx;
    MEM32(ctx + XBOX_CTX_EDX)    = g_edx;
    MEM32(ctx + XBOX_CTX_ECX)    = g_ecx;
    MEM32(ctx + XBOX_CTX_EAX)    = g_eax;
    MEM32(ctx + XBOX_CTX_EBP)    = g_ebp;
    MEM32(ctx + XBOX_CTX_EIP)    = eip;
    MEM32(ctx + XBOX_CTX_SEGCS)  = 0x08;
    MEM32(ctx + XBOX_CTX_EFLAGS) = 0x00000202u;
    MEM32(ctx + XBOX_CTX_ESP)    = esp_after;
    MEM32(ctx + XBOX_CTX_SEGSS)  = 0x10;
}

int xbox_SehRaise(uint32_t record_va, uint32_t eip, uint32_t esp_after)
{
    uint32_t esp_was = g_esp, ctx, code;
    int handled;

    code = MEM32(record_va + XBOX_EXCREC_CODE);
    /* RtlRaiseException names its caller as the exception's address. */
    MEM32(record_va + XBOX_EXCREC_ADDRESS) = eip;

    g_esp = (g_esp - XBOX_CTX_SIZE) & ~15u;
    ctx = g_esp;
    capture_context(ctx, eip, esp_after);

    handled = xbox_SehDispatch(record_va, ctx);
    if (handled) {
        /* NtContinue with the CONTEXT the handler leaves: the integer
         * registers. eip, esp and ebp cannot move -- the caller is lifted
         * C, and its ebp is a local -- so a handler that changed them is
         * reported, not obeyed. */
        if (MEM32(ctx + XBOX_CTX_EIP) != eip || MEM32(ctx + XBOX_CTX_ESP) != esp_after) {
            static int said;
            if (said++ < 4) {
                fprintf(stderr, "  [SEH] a handler moved eip/esp of the context for"
                                " 0x%08X (eip 0x%08X -> 0x%08X): not applied\n",
                        code, eip, MEM32(ctx + XBOX_CTX_EIP));
                fflush(stderr);
            }
        }
        g_eax = MEM32(ctx + XBOX_CTX_EAX);
        g_ecx = MEM32(ctx + XBOX_CTX_ECX);
        g_edx = MEM32(ctx + XBOX_CTX_EDX);
        g_ebx = MEM32(ctx + XBOX_CTX_EBX);
        g_esi = MEM32(ctx + XBOX_CTX_ESI);
        g_edi = MEM32(ctx + XBOX_CTX_EDI);
    } else {
        static int said;
        if (said++ < 16) {
            fprintf(stderr, "  [SEH] exception 0x%08X at 0x%08X (record 0x%08X) not"
                            " handled by the title: the raise returns\n",
                    code, eip, record_va);
            fflush(stderr);
        }
    }
    g_esp = esp_was;
    return handled;
}

int xbox_SehRaiseCode(uint32_t code, uint32_t flags, uint32_t address,
                      uint32_t nparams, const uint32_t *params,
                      uint32_t esp_after)
{
    uint32_t esp_was = g_esp, rec, i;
    int handled;

    if (nparams > 15)
        nparams = 15;
    g_esp = (g_esp - XBOX_EXCREC_SIZE) & ~3u;
    rec = g_esp;
    memset((void *)((uintptr_t)rec + g_xbox_mem_offset), 0, XBOX_EXCREC_SIZE);
    MEM32(rec + XBOX_EXCREC_CODE)    = code;
    MEM32(rec + XBOX_EXCREC_FLAGS)   = flags;
    MEM32(rec + XBOX_EXCREC_NPARAMS) = nparams;
    for (i = 0; i < nparams; i++)
        MEM32(rec + XBOX_EXCREC_PARAMS + 4 * i) = params[i];
    handled = xbox_SehRaise(rec, address, esp_after);
    g_esp = esp_was;
    return handled;
}

/* ---- unwind ------------------------------------------------------------- */

void xbox_SehUnwind(uint32_t target_frame, uint32_t exc_record, uint32_t eip)
{
    uint32_t esp_was = g_esp, lo = g_esp, reg, prev = 0, ctx;
    int guard;

    s_stats.unwinds++;
    guest_enter();

    /* An unwind with no record of its own still tells the handlers it is
     * one (STATUS_UNWIND). */
    if (!exc_record) {
        g_esp = (g_esp - XBOX_EXCREC_SIZE) & ~3u;
        exc_record = g_esp;
        memset((void *)((uintptr_t)exc_record + g_xbox_mem_offset), 0, XBOX_EXCREC_SIZE);
        MEM32(exc_record + XBOX_EXCREC_CODE)    = XBOX_STATUS_UNWIND;
        MEM32(exc_record + XBOX_EXCREC_ADDRESS) = eip;
    }
    MEM32(exc_record + XBOX_EXCREC_FLAGS) |= XBOX_EXCEPTION_UNWINDING
        | (target_frame ? 0u : XBOX_EXCEPTION_EXIT_UNWIND);

    g_esp = (g_esp - XBOX_CTX_SIZE) & ~15u;
    ctx = g_esp;
    capture_context(ctx, eip, esp_was);

    for (guard = 0; guard < SEH_MAX_FRAMES; guard++) {
        uint32_t next, disp, dctx = 0;

        reg = MEM32(g_fs_base);
        if (reg == XBOX_SEH_END_OF_CHAIN || reg == 0 || reg == target_frame)
            break;
        if (target_frame && target_frame < reg) {
            fprintf(stderr, "  [SEH] unwind target 0x%08X is below registration"
                            " 0x%08X: STATUS_INVALID_UNWIND_TARGET\n",
                    target_frame, reg);
            fflush(stderr);
            break;
        }
        if (!frame_ok(reg, lo, prev)) {
            fprintf(stderr, "  [SEH] unwind: registration 0x%08X is not on the stack"
                            " above 0x%08X: STATUS_BAD_STACK\n", reg, lo);
            fflush(stderr);
            break;
        }

        next = MEM32(reg);
        /* Unlinked before its handler runs, which must not see its own
         * frame on the chain if it raises. */
        MEM32(g_fs_base) = next;
        if (own_tag(reg) == SEH_TAG_UNWIND) {
            /* Another unwind is running this frame's handler, and this one
             * has reached it: carry on past the frame it was at. */
            disp = XBOX_DISP_COLLIDED_UNWIND;
            dctx = MEM32(reg + 12);
        } else if (own_tag(reg)) {
            disp = XBOX_DISP_CONTINUE_SEARCH;
        } else {
            disp = call_handler(MEM32(reg + 4), exc_record, reg, ctx, &dctx,
                                SEH_TAG_UNWIND);
        }
        if (disp == XBOX_DISP_COLLIDED_UNWIND && dctx && dctx != XBOX_SEH_END_OF_CHAIN
                && frame_ok(dctx, lo, 0)) {
            /* dctx is the frame the other unwind was unwinding: it is done
             * with everything up to it, and it was unlinked already. */
            MEM32(g_fs_base) = MEM32(dctx);
            reg = dctx;
        } else if (disp != XBOX_DISP_CONTINUE_SEARCH && disp != XBOX_DISP_COLLIDED_UNWIND) {
            static int said;
            if (said++ < 4) {
                fprintf(stderr, "  [SEH] unwind handler of 0x%08X answered %u:"
                                " STATUS_INVALID_DISPOSITION (ignored)\n", reg, disp);
                fflush(stderr);
            }
        }
        prev = reg;
    }

    /* Land on the target even if the walk stopped early: leaving fs:[0] on
     * a discarded frame is worse than losing a __finally. */
    if (target_frame && target_frame != XBOX_SEH_END_OF_CHAIN)
        MEM32(g_fs_base) = target_frame;
    g_esp = esp_was;
}

/* ---- host faults ---------------------------------------------------------- *
 *
 * RECOMP_SEH=2, Linux x86-64. A load or store of lifted code that faults on
 * a guest address becomes a guest STATUS_ACCESS_VIOLATION (a SIGFPE from an
 * integer divide, STATUS_INTEGER_DIVIDE_BY_ZERO), dispatched through the
 * thread's chain as on the console: a __try around a pointer the title does
 * not trust, a probe. MisterAlex95/Xrecomp's xbox_seh_fault.c (MIT) is the
 * model: the signal handler does not dispatch. It saves the faulting host
 * context, points the thread at a trampoline on the thread's own stack and
 * returns. The trampoline raises; then
 *   - a handler that resumes (an __except block, a catch) longjmps to its
 *     anchor, as for any raise;
 *   - a handler that continues execution gets the faulting context back
 *     exactly, by a second fault on a page kept inaccessible for the
 *     purpose (s_restore_page): the access runs again;
 *   - nothing handled it: the same, with the next fault at that host pc
 *     marked to go down the chain, so the access faults again and ends as
 *     it did before this existed (the title's crash report).
 *
 * Which faults: the address is in the guest window (SIGSEGV/SIGBUS), and the
 * host pc is in a lifted function when dladdr can name it (sub_XXXXXXXX; a
 * title linked without exported symbols names nothing, and then every
 * guest-window fault is taken). The guest registers the record and CONTEXT
 * carry are the globals as last written back: under register locals the
 * faulting function may hold newer values in host registers, and the
 * dispatch runs SEH_FAULT_GAP below the last written-back esp so it cannot
 * overwrite what that function pushed since. A handler's changes to the
 * CONTEXT are not applied to a host fault (the host context is put back
 * exactly).
 */
/* How many fault trampolines this thread is inside. Kept beside the anchors
 * (xbox_memory_layout.c): an anchor records it and a resume puts it back,
 * since a longjmp out of a trampoline leaves its slot behind. */
extern SEH_TLS int g_seh_fault_depth;
#define s_fault_depth g_seh_fault_depth

#if defined(__linux__) && defined(__x86_64__) && !defined(XBOX_SEH_NO_FAULTS)
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/mman.h>

#define SEH_FAULT_NEST 4
#define SEH_FAULT_GAP  0x2000u

typedef struct {
    mcontext_t           mc;
    struct _libc_fpstate fp;
    int                  have_fp;
} seh_fault_slot;

static SEH_TLS seh_fault_slot s_fault[SEH_FAULT_NEST];
static SEH_TLS uintptr_t      s_pass_pc;
static void *volatile         s_restore_page;

/* Lifted code: sub_XXXXXXXX, a project's renamed name__sub_XXXXXXXX, or a
 * wrapped body sub_XXXXXXXX_gen. Returns the guest VA, 0 if not lifted. */
static uint32_t lifted_function(const char *name)
{
    const char *p = name ? strstr(name, "sub_") : NULL;
    uint32_t va = 0;
    int i;

    if (!p)
        return 0;
    p += 4;
    for (i = 0; i < 8; i++) {
        char c = p[i];
        int d = (c >= '0' && c <= '9') ? c - '0'
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0)
            return 0;
        va = (va << 4) | (uint32_t)d;
    }
    return va ? va : 1;
}

static void seh_restore(void)
{
    /* Faults into xbox_SehPosixFault, which puts the saved context back. */
    (void)*(volatile char *)s_restore_page;
}

static void __attribute__((noinline, used))
seh_fault_trampoline(uint64_t va, uint64_t access, uint64_t code_and_func)
{
    uint32_t code = (uint32_t)code_and_func, func = (uint32_t)(code_and_func >> 32);
    uint32_t params[2], esp_was = g_esp;
    int handled;

    params[0] = (uint32_t)access;
    params[1] = (uint32_t)va;
    s_stats.host_faults++;
    {
        static int said;
        if (said++ < 8) {
            fprintf(stderr, "  [SEH] host fault in 0x%08X: guest exception 0x%08X"
                            " (address 0x%08X)\n", func, code, (uint32_t)va);
            fflush(stderr);
        }
    }
    g_esp = (g_esp - SEH_FAULT_GAP) & ~15u;
    handled = xbox_SehRaiseCode(code, 0, func,
                                code == XBOX_STATUS_ACCESS_VIOLATION ? 2u : 0u,
                                params, esp_was);
    g_esp = esp_was;
    if (!handled)
        s_pass_pc = (uintptr_t)s_fault[s_fault_depth - 1].mc.gregs[REG_RIP];
    seh_restore();
    abort();                                /* not reached */
}

static int seh_fault(int sig, uintptr_t fault, int si_code, ucontext_t *uc)
{
    uintptr_t pc, base, rsp;
    seh_fault_slot *slot;
    uint32_t va = 0, access = 0, code, func;
    Dl_info di;

    if (xbox_SehMode() < 2)
        return 0;

    /* The trampoline asking for its context back. */
    if (s_restore_page && sig == SIGSEGV && fault >= (uintptr_t)s_restore_page
            && fault < (uintptr_t)s_restore_page + 4096) {
        if (s_fault_depth <= 0)
            return 0;
        slot = &s_fault[--s_fault_depth];
        {
            fpregset_t fpregs = uc->uc_mcontext.fpregs;
            memcpy(uc->uc_mcontext.gregs, slot->mc.gregs, sizeof slot->mc.gregs);
            if (slot->have_fp && fpregs)
                memcpy(fpregs, &slot->fp, sizeof slot->fp);
        }
        return 1;
    }

    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    if (s_pass_pc && pc == s_pass_pc) {
        s_pass_pc = 0;                      /* nothing handled it last time */
        return 0;
    }
    if (s_fault_depth >= SEH_FAULT_NEST)
        return 0;

    if (sig == SIGSEGV || sig == SIGBUS) {
        base = (uintptr_t)g_xbox_mem_offset;
        if (!base || fault < base || fault - base > 0xFFFFFFFFull)
            return 0;
        va = (uint32_t)(fault - base);
        code = XBOX_STATUS_ACCESS_VIOLATION;
        /* Page-fault error code bit 1: the access was a write. */
        access = (uc->uc_mcontext.gregs[REG_ERR] & 2) ? 1u : 0u;
    } else if (sig == SIGFPE && (si_code == FPE_INTDIV || si_code == FPE_INTOVF)) {
        code = XBOX_STATUS_INTEGER_DIVIDE_BY_ZERO;
    } else {
        return 0;
    }

    func = 0;
    if (dladdr((void *)pc, &di) && di.dli_sname) {
        func = lifted_function(di.dli_sname);
        if (!func)
            return 0;                       /* the runtime's own code */
    }

    if (!s_restore_page) {
        void *p = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return 0;
        s_restore_page = p;
    }

    slot = &s_fault[s_fault_depth++];
    slot->mc = uc->uc_mcontext;
    slot->have_fp = uc->uc_mcontext.fpregs != NULL;
    if (slot->have_fp)
        memcpy(&slot->fp, uc->uc_mcontext.fpregs, sizeof slot->fp);

    /* A call to the trampoline on the faulting thread's own stack, below
     * the red zone, as if the faulting instruction had made it. */
    rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    rsp = ((rsp - 128) & ~(uintptr_t)15) - 8;
    *(uintptr_t *)rsp = 0;
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)rsp;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)seh_fault_trampoline;
    uc->uc_mcontext.gregs[REG_RDI] = (greg_t)va;
    uc->uc_mcontext.gregs[REG_RSI] = (greg_t)access;
    uc->uc_mcontext.gregs[REG_RDX] = (greg_t)(((uint64_t)func << 32) | code);
    return 1;
}

int xbox_SehPosixFault(int sig, void *siginfo, void *ucontext)
{
    siginfo_t *si = (siginfo_t *)siginfo;
    return seh_fault(sig, (uintptr_t)si->si_addr, si->si_code, (ucontext_t *)ucontext);
}

int xbox_SehPosixFaultAt(void *ucontext, uintptr_t fault)
{
    return seh_fault(SIGSEGV, fault, 0, (ucontext_t *)ucontext);
}
#else
int xbox_SehPosixFault(int sig, void *siginfo, void *ucontext)
{
    (void)sig; (void)siginfo; (void)ucontext;
    return 0;
}

int xbox_SehPosixFaultAt(void *ucontext, uintptr_t fault)
{
    (void)ucontext; (void)fault;
    return 0;
}
#endif
