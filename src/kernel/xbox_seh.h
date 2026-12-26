/*
 * xbox_seh.h - the kernel's half of guest structured exception handling.
 *
 * The title's exception machinery is guest code and is lifted with it:
 * __SEH_prolog, the scope tables, _except_handler3, _local_unwind2,
 * __CxxFrameHandler and the funclets they call. What the console's kernel
 * adds is small and lives here:
 *
 *   dispatch  RtlRaiseException (and RtlRaiseStatus, and a host fault turned
 *             into a guest exception) walks the registration chain at fs:[0]
 *             and calls each frame's handler with the documented arguments
 *             (record, frame, context, dispatcher context), honouring
 *             ExceptionContinueExecution, ExceptionContinueSearch and
 *             ExceptionNestedException;
 *   unwind    RtlUnwind pops the frames above a target frame, calling each
 *             handler with EXCEPTION_UNWINDING so __finally blocks and
 *             destructors run, and honours ExceptionCollidedUnwind.
 *
 * Resuming in the middle of a live function (an __except block, a catch
 * continuation) is the lifter's half: a native anchor where the function
 * links its record and a longjmp back to it (recomp_seh_anchor /
 * recomp_eh_anchor, recomp_eh_continue in xbox_memory_layout.c;
 * tools/recomp/seh3.py and cxx_eh.py).
 *
 * Which raises dispatch (RECOMP_SEH, read once):
 *   unset/0  C++ throws (0xE06D7363) only, as before; RECOMP_EH_DISPATCH=0
 *            turns those off too. Every other code is logged and the raise
 *            returns, as it always has.
 *   1        every RtlRaiseException / RtlRaiseStatus code.
 *   2        that, and host faults in lifted code (Linux x86-64): an access
 *            violation becomes a guest STATUS_ACCESS_VIOLATION
 *            (xbox_SehPosixFault).
 *
 * Behaviour follows Microsoft's documentation of EXCEPTION_RECORD,
 * EXCEPTION_DISPOSITION and RtlUnwind, and nxdk's
 * lib/xboxrt/vcruntime/excpt.cpp (MIT) for the CRT side; the design follows
 * MisterAlex95/Xrecomp src/kernel/xbox_seh.c (MIT). See ANTBOX.md, "Guest
 * SEH".
 */
#ifndef XBOX_SEH_H
#define XBOX_SEH_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes (ntstatus.h values). */
#define XBOX_STATUS_ACCESS_VIOLATION       0xC0000005u
#define XBOX_STATUS_NONCONTINUABLE         0xC0000025u
#define XBOX_STATUS_INVALID_DISPOSITION    0xC0000026u
#define XBOX_STATUS_UNWIND                 0xC0000027u
#define XBOX_STATUS_BAD_STACK              0xC0000028u
#define XBOX_STATUS_INVALID_UNWIND_TARGET  0xC0000029u
#define XBOX_STATUS_INTEGER_DIVIDE_BY_ZERO 0xC0000094u
#define XBOX_STATUS_CXX_EXCEPTION          0xE06D7363u

/* ExceptionFlags (winnt.h). */
#define XBOX_EXCEPTION_NONCONTINUABLE  0x01u
#define XBOX_EXCEPTION_UNWINDING       0x02u
#define XBOX_EXCEPTION_EXIT_UNWIND     0x04u
#define XBOX_EXCEPTION_STACK_INVALID   0x08u
#define XBOX_EXCEPTION_NESTED_CALL     0x10u

/* EXCEPTION_DISPOSITION */
#define XBOX_DISP_CONTINUE_EXECUTION 0u
#define XBOX_DISP_CONTINUE_SEARCH    1u
#define XBOX_DISP_NESTED_EXCEPTION   2u
#define XBOX_DISP_COLLIDED_UNWIND    3u

#define XBOX_SEH_END_OF_CHAIN 0xFFFFFFFFu

/* EXCEPTION_RECORD (x86): code, flags, chained record, address, parameter
 * count, 15 parameters. */
#define XBOX_EXCREC_CODE     0x00u
#define XBOX_EXCREC_FLAGS    0x04u
#define XBOX_EXCREC_RECORD   0x08u
#define XBOX_EXCREC_ADDRESS  0x0Cu
#define XBOX_EXCREC_NPARAMS  0x10u
#define XBOX_EXCREC_PARAMS   0x14u
#define XBOX_EXCREC_SIZE     0x50u

/* The Xbox CONTEXT (nxdk xboxkrnl/xboxdef.h, MIT): ContextFlags, a 0x204-byte
 * FLOATING_SAVE_AREA, then the integer and control registers. Not the Win32
 * x86 CONTEXT: no debug or segment registers before the float area. */
#define XBOX_CTX_FLAGS   0x000u
#define XBOX_CTX_EDI     0x208u
#define XBOX_CTX_ESI     0x20Cu
#define XBOX_CTX_EBX     0x210u
#define XBOX_CTX_EDX     0x214u
#define XBOX_CTX_ECX     0x218u
#define XBOX_CTX_EAX     0x21Cu
#define XBOX_CTX_EBP     0x220u
#define XBOX_CTX_EIP     0x224u
#define XBOX_CTX_SEGCS   0x228u
#define XBOX_CTX_EFLAGS  0x22Cu
#define XBOX_CTX_ESP     0x230u
#define XBOX_CTX_SEGSS   0x234u
#define XBOX_CTX_SIZE    0x238u
#define XBOX_CONTEXT_FULL 0x00010007u   /* i386 | CONTROL | INTEGER | SEGMENTS */

/* RECOMP_SEH (see above): 0, 1 or 2. */
int xbox_SehMode(void);
/* Whether a raise of `code` walks the chain (RECOMP_SEH and
 * RECOMP_EH_DISPATCH). */
int xbox_SehWantsDispatch(uint32_t code);
/* Tests: set the two switches instead of reading the environment. */
void xbox_SehConfigure(int mode, int cxx_dispatch);

/* RtlDispatchException: walk fs:[0] for the record at record_va with the
 * CONTEXT at context_va. 1: a handler returned ExceptionContinueExecution;
 * 0: nothing handled it. A handler that resumes (an __except block, a catch)
 * does not return here. Uses the guest stack below g_esp for its frames. */
int xbox_SehDispatch(uint32_t record_va, uint32_t context_va);

/* RtlRaiseException's body for a record the guest built. eip is the call's
 * return address and esp_after the guest esp once the call has returned
 * (arguments popped): the context a raise captures. Fills ExceptionAddress
 * (as RtlRaiseException does), dispatches, and on ExceptionContinueExecution
 * puts the integer registers the handler left in the CONTEXT back in the
 * globals. Returns as xbox_SehDispatch. */
int xbox_SehRaise(uint32_t record_va, uint32_t eip, uint32_t esp_after);

/* A raise the runtime makes on the guest's behalf (RtlRaiseStatus, a host
 * fault): builds the record below the guest stack pointer and raises it. */
int xbox_SehRaiseCode(uint32_t code, uint32_t flags, uint32_t address,
                      uint32_t nparams, const uint32_t *params,
                      uint32_t esp_after);

/* RtlUnwind's body: pop and call (with EXCEPTION_UNWINDING) every frame
 * above target_frame (0: all of them, EXCEPTION_EXIT_UNWIND), and leave
 * fs:[0] at target_frame. exc_record may be 0. */
void xbox_SehUnwind(uint32_t target_frame, uint32_t exc_record, uint32_t eip);

/* Counters, for tests and logs. */
typedef struct {
    uint32_t raises;        /* dispatches started */
    uint32_t handled;       /* a handler continued execution */
    uint32_t unhandled;     /* the chain ran out */
    uint32_t handlers;      /* handler calls (dispatch and unwind) */
    uint32_t unwinds;       /* RtlUnwind calls */
    uint32_t host_faults;   /* host faults raised as guest exceptions */
} XboxSehStats;
void xbox_SehStats(XboxSehStats *out, int reset);

/* RECOMP_SEH=2, Linux x86-64: called by the POSIX SIGSEGV/SIGBUS handler
 * (xbox_PosixMmioFault calls it once trapped MMIO declined the fault, so a
 * title's handler needs no change; SIGFPE needs the title's handler to call
 * it). 1: taken, return from the signal handler; 0: not ours, go on as
 * before (the crash report). A fault is taken only when the faulting host
 * pc is in a lifted function (dladdr: sub_XXXXXXXX) and, for SIGSEGV/SIGBUS,
 * the address is in the guest window. */
int xbox_SehPosixFault(int sig, void *siginfo, void *ucontext);
/* The same for a SIGSEGV/SIGBUS known only by its address (what
 * xbox_PosixMmioFault is handed). */
int xbox_SehPosixFaultAt(void *ucontext, uintptr_t fault);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_SEH_H */
