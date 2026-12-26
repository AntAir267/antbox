/**
 * Xbox Static Recompilation - Runtime Type Definitions
 *
 * Type definitions and helper macros used by mechanically translated
 * x86 -> C code. Each original x86 function is translated to a C
 * function that uses these types and macros.
 *
 * This is a reusable template for ANY Xbox game. Game-specific
 * customization should go in separate headers.
 *
 * Memory model:
 *   Xbox data sections are mapped to their original VAs via
 *   CreateFileMapping + MapViewOfFileEx (see xbox_memory.h).
 *   Recompiled code accesses globals via pointer casts, e.g.:
 *     *(uint32_t*)0x003B2360
 *
 * Register model:
 *   Volatile registers (eax, ecx, edx, esp) are global variables,
 *   matching real x86 behavior where these registers are shared
 *   across all code. This enables correct argument passing via the
 *   simulated stack and return value communication via eax.
 *
 *   Callee-saved registers (ebx, esi, edi) are also global because
 *   callers pass implicit parameters through them (e.g. 'this' via
 *   esi in thiscall). The callee-save contract is enforced by
 *   PUSH32/POP32 instructions in the generated code, not by C local
 *   variable scoping.
 *
 *   ebp is NOT global - it stays local in each function because many
 *   FPO (Frame Pointer Omission) functions use it as scratch without
 *   save/restore. For SEH functions, g_seh_ebp bridges the gap.
 *
 * Calling convention:
 *   All translated functions are void(void). Arguments are passed
 *   on the simulated Xbox stack (via push instructions before call).
 *   Return values are communicated through g_eax.
 *   The call instruction pushes the real guest return address (the VA of
 *   the instruction after the call); ret discards it with esp += 4.
 *   The value is never used to transfer control -- control flow is C
 *   call/return -- but it must be correct because guest code reads it
 *   (__SEH_prolog's scope table, _alloca probes, "mov eax, [esp]").
 */

#ifndef RECOMP_TYPES_H
#define RECOMP_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
/* math.h is load-bearing, and its absence was invisible.
 *
 * The lifter emits sqrt() and fabs() for fsqrt/fabs -- 146 of them in one of
 * Halo's nine chunks alone -- and now sin/cos/tan/atan2/log2/exp2/fmod for the
 * x87 transcendentals. With no declaration in scope, C89 implicit declaration
 * makes every one of them return `int`: the caller reads EAX instead of XMM0 and
 * gets garbage, then converts that garbage to double. Vector normalisation is
 * 1/sqrt(x), so this corrupts every matrix the title builds.
 *
 * Nothing reported it because generated code is compiled with /w (see the game
 * CMakeLists) -- MSVC's C4013 was emitted and discarded. Same failure as the
 * missing stdlib.h in kernel_bridge.c, in a hotter path. */
#include <math.h>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

/* The x87 transcendentals (fsin, fcos, fptan, fpatan, fyl2x, fyl2xp1, f2xm1).
 * Hosts' libm do not agree in the last bit (glibc and musl differ by an ulp on
 * 1 in 40 sines and 1 in 5 atan2s of everyday angles; the UCRT and MinGW are
 * others again), and a title that feeds those bits back into its state then
 * plays differently per host.
 * RECOMP_PORTABLE_MATH links musl's, built the same way on every host
 * (third_party/musl-math, recomp_musl_math): the runtime's CMake defines it
 * for everything that links xboxrecomp unless XBOXRECOMP_PORTABLE_MATH is
 * OFF. Without it (standalone snippets, the lifter's tests) they are the
 * host's libm. tests/portable_math checks the bits against a checked-in hash. */
#ifdef RECOMP_PORTABLE_MATH
#ifdef __cplusplus
extern "C" {
#endif
double recomp_sin(double x);
double recomp_cos(double x);
double recomp_tan(double x);
double recomp_atan2(double y, double x);
double recomp_log2(double x);
double recomp_log1p(double x);
double recomp_expm1(double x);
#ifdef __cplusplus
}
#endif
#else
static inline double recomp_sin(double x) { return sin(x); }
static inline double recomp_cos(double x) { return cos(x); }
static inline double recomp_tan(double x) { return tan(x); }
static inline double recomp_atan2(double y, double x) { return atan2(y, x); }
static inline double recomp_log2(double x) { return log2(x); }
static inline double recomp_log1p(double x) { return log1p(x); }
static inline double recomp_expm1(double x) { return expm1(x); }
#endif

/* MSVC's __forceinline -> gcc/clang equivalent on POSIX. */
#if !defined(_MSC_VER) && !defined(__forceinline)
#define __forceinline inline __attribute__((always_inline))
#endif

/* Guest debug output: INT 2D, the Xbox kernel debug trap.
 *
 * eax selects the service, ecx carries its argument. Service 1 prints the
 * ANSI_STRING ecx points at -- what OutputDebugStringA compiles to. The int3
 * that always follows is the slide byte the kernel steps over, so the lifter
 * emits nothing for it; lifting it to __debugbreak() terminated the process
 * with STATUS_BREAKPOINT the first time a title tried to print. */
void recomp_debug_service(uint32_t service, uint32_t arg_va);

/* MSVC's __debugbreak() intrinsic -> gcc/clang equivalent.
 * The auto-generated code emits __debugbreak for x86 INT 3 instructions.
 * !defined(__debugbreak) is not enough on its own: MinGW declares __debugbreak
 * as a function, not a macro, so that test passes and the macro is defined
 * anyway. Any windows.h reaching this TU afterwards then fails to declare it.
 * Excluding _WIN32 outright leaves the SDK's own int3 intrinsic in place. */
#if !defined(_MSC_VER) && !defined(_WIN32) && !defined(__debugbreak)
#define __debugbreak() __builtin_trap()
#endif

/* ================================================================
 * Memory offset
 * ================================================================ */

/**
 * Memory offset from Xbox VA to actual mapped address.
 * When Xbox memory is mapped at the original address (0x00010000),
 * this is 0 and the MEM macros are simple identity casts.
 * When mapped elsewhere, this adjusts all memory accesses.
 *
 * Set once during memory initialization, then read-only.
 */
extern ptrdiff_t g_xbox_mem_offset;

/* Bounds of the title's executable sections, filled in by
 * xbox_MemoryLayoutInit from the XBE's own section table. Zero means "not
 * loaded yet", which RECOMP_ICALL_IS_CODE treats as allow.
 *
 * These replace a hardcoded 0x00400000 cutoff that was only ever right for one
 * title -- see the comment where they are defined in xbox_memory_layout.c. */
/* --force-return: read once at startup, so the check at each forced ret is a
 * load rather than a getenv. Zero unless RECOMP_FORCE_RETURN is set, which is
 * what lets a build carrying forced functions behave normally by default. */
extern int g_force_return;

extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;

/* Is this indirect-call target plausibly code?
 *
 * Synthetic kernel thunks live at 0xFE0000xx and are dispatched by
 * recomp_lookup_kernel, so they are always allowed. Everything else has to lie
 * inside an executable section of the loaded title. A target that fails this is
 * a garbage pointer that reached a call site, and calling it would be worse
 * than dropping it. */
#define RECOMP_ICALL_IS_CODE(_va) \
    ((_va) >= 0xFE000000u || g_xbox_code_hi == 0u || \
     ((_va) >= g_xbox_code_lo && (_va) < g_xbox_code_hi))

/* ================================================================
 * Global registers
 * ================================================================ */

/**
 * Volatile x86 registers (caller-saved):
 *   eax - return values, general accumulator
 *   ecx - 'this' pointer for thiscall, loop counter
 *   edx - high dword of multiply/divide, general
 *   esp - stack pointer (initialized to top of Xbox stack)
 *
 * Callee-saved x86 registers (also global):
 *   ebx, esi, edi - global because callers pass implicit parameters
 *   through them. The callee-save contract is enforced by generated
 *   PUSH32/POP32 instructions.
 *
 * NOT global: ebp - stays local in each function because FPO
 * functions use it as scratch. For SEH, g_seh_ebp bridges the gap.
 */
/* Per-thread register state.
 *
 * These started as plain globals, which works exactly as long as one thread
 * runs recompiled code. Halo is the first title to create real workers (its
 * cache/file loader), and the runtime papered over that by running every worker
 * synchronously inside PsCreateSystemThreadEx -- so a worker that blocks
 * waiting for work never returns and startup deadlocks.
 *
 * On hardware each thread has its own register set, so model it that way.
 * Thread-local costs an indirection per access; a deadlock costs the title. */
#if defined(_MSC_VER)
#  define RECOMP_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_TLS __thread
#else
#  define RECOMP_TLS _Thread_local
#endif

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;

/* Chunks of a function split by --split-functions (upstream #392): inlining
 * them back into their dispatcher would rebuild the huge function the split
 * avoids. */
#if defined(_MSC_VER)
#  define RECOMP_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_NOINLINE __attribute__((noinline))
#else
#  define RECOMP_NOINLINE
#endif
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;

/* Generated with register locals (tools/recomp's default; translator.py,
 * _localize_registers), a function keeps the registers in C locals named
 * eax ... esp and these are where they meet the globals: written back before
 * anything else can read them (a call, a return), read again after anything
 * else can have changed them. Without it the names are the globals
 * themselves and both are nothing. RECOMP_REG_ESP/EAX name the register a
 * macro below adjusts on its own failure paths. */
#ifdef RECOMP_REG_LOCALS
/* All seven, the default. Each generated function redefines RECOMP_REGS_OUT
 * and RECOMP_REGS_IN for the registers it writes and uses, and puts these
 * back at its end (translator.py, _localize_registers). */
#define RECOMP_REGS_OUT_ALL() ((void)(g_eax = eax, g_ecx = ecx, g_edx = edx, \
    g_ebx = ebx, g_esi = esi, g_edi = edi, g_esp = esp))
#define RECOMP_REGS_IN_ALL() ((void)(eax = g_eax, ecx = g_ecx, edx = g_edx, \
    ebx = g_ebx, esi = g_esi, edi = g_edi, esp = g_esp))
#define RECOMP_REGS_OUT() RECOMP_REGS_OUT_ALL()
#define RECOMP_REGS_IN() RECOMP_REGS_IN_ALL()
#define RECOMP_REG_ESP esp
#define RECOMP_REG_EAX eax
/* --reg-verify: a narrowed write-back skipped this register because the
 * analysis says its local still equals its global. Checked, and said when
 * it does not (recomp_trace.c). */
void recomp_regs_mismatch(const char *reg, const char *func, int line,
                          uint32_t local, uint32_t global);
#define RECOMP_REGS_SKIPPED(r) \
    ((g_##r != (r)) ? recomp_regs_mismatch(#r, __func__, __LINE__, (r), g_##r) : (void)0)
#define RECOMP_SEH_SKIPPED() \
    ((g_seh_ebp != ebp) ? recomp_regs_mismatch("seh_ebp", __func__, __LINE__, ebp, g_seh_ebp) : (void)0)
/* --reg-verify: the rule the ebp narrowing rests on, that a call leaves
 * g_ebp and g_seh_ebp as it found them, checked at every return. A
 * RECOMP_REGS_SKIPPED(ebp) mismatch says where a caller saw it broken; this
 * names the function that broke it (the innermost one reports first).
 * Functions that build their caller's frame (__SEH_prolog and kin) are
 * expected to report. */
void recomp_ebp_changed(const char *func, int line, uint32_t ebp_in,
                        uint32_t seh_in);
#define RECOMP_EBP_ENTRY() \
    uint32_t _recomp_ebp_in = g_ebp, _recomp_seh_in = g_seh_ebp; \
    (void)_recomp_ebp_in; (void)_recomp_seh_in
#define RECOMP_EBP_RET() \
    ((g_ebp != _recomp_ebp_in || g_seh_ebp != _recomp_seh_in) \
     ? recomp_ebp_changed(__func__, __LINE__, _recomp_ebp_in, _recomp_seh_in) : (void)0)
#else
#define RECOMP_REGS_OUT() ((void)0)
#define RECOMP_REGS_IN() ((void)0)
#define RECOMP_REG_ESP g_esp
#define RECOMP_REG_EAX g_eax
#endif

/* x87 stack. Per-thread for the same reason the integer registers are:
 * arguments are passed in st(0)/st(1) across call boundaries. */
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS int g_fp_top;

/**
 * SEH frame pointer bridge.
 *
 * __SEH_prolog sets up ebp for the caller, but since ebp is a local
 * variable in each function, the caller can't see the prolog's change.
 * The prolog writes g_seh_ebp, and the caller reads it after the call.
 * Similarly, __SEH_epilog reads g_seh_ebp at entry and writes it at exit.
 */
/* Linear base of the fs segment: where the fake TIB lives. Generated code
 * adds this to every fs-relative address, so page zero stays unmapped and a
 * null dereference faults instead of hitting the TIB. Must match
 * XBOX_FS_BASE in src/kernel/xbox_memory_layout.h.
 *
 * Per-thread, because a TIB is. fs:[0] is the SEH chain head and fs:[4]
 * reaches the CRT's per-thread data, so a single shared base makes every
 * guest thread the same thread as far as the CRT is concerned. */
extern RECOMP_TLS uint32_t g_fs_base;
#define XBOX_FS_BASE g_fs_base

extern RECOMP_TLS uint32_t g_seh_ebp;

/* ---- non-local jumps (setjmp / longjmp) --------------------------------
 *
 * A recompiled function is a real C function, so restoring the guest esp is
 * only half of a longjmp: the abandoned frames are still on the native stack,
 * and control returns into them once the resume point finishes. Pairing each
 * guest jmp_buf with a native one -- taken at the setjmp call site, the only
 * place a native setjmp is valid -- makes the guest jump a native jump, so the
 * frames actually unwind.
 *
 * recomp_setjmp_slot() returns the native buffer for a guest jmp_buf address,
 * allocating one on first use. recomp_guest_longjmp() restores the guest
 * registers the CRT's longjmp would and jumps; it returns 0, without jumping,
 * for a buffer that has no native counterpart, leaving the caller to fall back
 * to the guest's own longjmp.
 */
/* Atomic read-modify-write, for the lock-prefixed instructions.
 *
 * "lock xadd" and "lock cmpxchg" are what InterlockedIncrement and
 * InterlockedCompareExchange compile to, so they carry a title's reference
 * counts and its lock-free lists. They used to lift to a TODO comment, which
 * meant a refcount that never moved and a compare-and-swap that never swapped
 * -- harmless while every guest thread ran synchronously, and not once the
 * runtime began spawning real ones.
 *
 * xchg with a memory operand is locked on x86 too (RECOMP_ATOMIC_XCHG*).
 *
 * Genuinely atomic, not merely correct in isolation: the guest's own threads
 * now run on real host threads, so a read-modify-write that races is exactly
 * the bug these instructions exist to prevent.
 */
/* Widths: the 8- and 16-bit forms are what `lock add byte ptr`, `xadd
 * word ptr` and `cmpxchg byte ptr` need; CAS64 is cmpxchg8b. Every one is a
 * full barrier (SEQ_CST), as the x86 locked instruction is.
 *
 * Alignment: these are applied to whatever address the guest computed. x86
 * allows a locked instruction on an unaligned word (a split lock); arm64
 * faults on an unaligned exclusive or CAS. Every live site in Burnout 3
 * addresses a compiler-aligned field, so nothing checks here; a title that
 * trips it stops with a SIGBUS at the site rather than silently. */
#if defined(_MSC_VER)
#include <intrin.h>
#define RECOMP_ATOMIC_ADD8(p, v)      ((uint8_t)_InterlockedExchangeAdd8((volatile char *)(p), (char)(v)))
#define RECOMP_ATOMIC_ADD16(p, v)     ((uint16_t)_InterlockedExchangeAdd16((volatile short *)(p), (short)(v)))
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)_InterlockedExchangeAdd((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_OR8(p, v)       ((uint8_t)_InterlockedOr8((volatile char *)(p), (char)(v)))
#define RECOMP_ATOMIC_OR16(p, v)      ((uint16_t)_InterlockedOr16((volatile short *)(p), (short)(v)))
#define RECOMP_ATOMIC_OR32(p, v)      ((uint32_t)_InterlockedOr((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_AND8(p, v)      ((uint8_t)_InterlockedAnd8((volatile char *)(p), (char)(v)))
#define RECOMP_ATOMIC_AND16(p, v)     ((uint16_t)_InterlockedAnd16((volatile short *)(p), (short)(v)))
#define RECOMP_ATOMIC_AND32(p, v)     ((uint32_t)_InterlockedAnd((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_XOR8(p, v)      ((uint8_t)_InterlockedXor8((volatile char *)(p), (char)(v)))
#define RECOMP_ATOMIC_XOR16(p, v)     ((uint16_t)_InterlockedXor16((volatile short *)(p), (short)(v)))
#define RECOMP_ATOMIC_XOR32(p, v)     ((uint32_t)_InterlockedXor((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_XCHG8(p, v)     ((uint8_t)_InterlockedExchange8((volatile char *)(p), (char)(v)))
#define RECOMP_ATOMIC_XCHG16(p, v)    ((uint16_t)_InterlockedExchange16((volatile short *)(p), (short)(v)))
#define RECOMP_ATOMIC_XCHG32(p, v)    ((uint32_t)_InterlockedExchange((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_CAS8(p, cmp, val)      ((uint8_t)_InterlockedCompareExchange8((volatile char *)(p), (char)(val), (char)(cmp)))
#define RECOMP_ATOMIC_CAS16(p, cmp, val)     ((uint16_t)_InterlockedCompareExchange16((volatile short *)(p), (short)(val), (short)(cmp)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)_InterlockedCompareExchange((volatile long *)(p), (long)(val), (long)(cmp)))
#define RECOMP_ATOMIC_CAS64(p, cmp, val)     ((uint64_t)_InterlockedCompareExchange64((volatile long long *)(p), (long long)(val), (long long)(cmp)))
#else
#define RECOMP_ATOMIC_ADD8(p, v)      ((uint8_t)__atomic_fetch_add((volatile uint8_t *)(p), (uint8_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_ADD16(p, v)     ((uint16_t)__atomic_fetch_add((volatile uint16_t *)(p), (uint16_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)__atomic_fetch_add((volatile uint32_t *)(p), (uint32_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_OR8(p, v)       ((uint8_t)__atomic_fetch_or((volatile uint8_t *)(p), (uint8_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_OR16(p, v)      ((uint16_t)__atomic_fetch_or((volatile uint16_t *)(p), (uint16_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_OR32(p, v)      ((uint32_t)__atomic_fetch_or((volatile uint32_t *)(p), (uint32_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_AND8(p, v)      ((uint8_t)__atomic_fetch_and((volatile uint8_t *)(p), (uint8_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_AND16(p, v)     ((uint16_t)__atomic_fetch_and((volatile uint16_t *)(p), (uint16_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_AND32(p, v)     ((uint32_t)__atomic_fetch_and((volatile uint32_t *)(p), (uint32_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XOR8(p, v)      ((uint8_t)__atomic_fetch_xor((volatile uint8_t *)(p), (uint8_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XOR16(p, v)     ((uint16_t)__atomic_fetch_xor((volatile uint16_t *)(p), (uint16_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XOR32(p, v)     ((uint32_t)__atomic_fetch_xor((volatile uint32_t *)(p), (uint32_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XCHG8(p, v)     ((uint8_t)__atomic_exchange_n((volatile uint8_t *)(p), (uint8_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XCHG16(p, v)    ((uint16_t)__atomic_exchange_n((volatile uint16_t *)(p), (uint16_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_XCHG32(p, v)    ((uint32_t)__atomic_exchange_n((volatile uint32_t *)(p), (uint32_t)(v), __ATOMIC_SEQ_CST))
#define RECOMP_ATOMIC_CAS8(p, cmp, val)      ((uint8_t)__sync_val_compare_and_swap((volatile uint8_t *)(p), (uint8_t)(cmp), (uint8_t)(val)))
#define RECOMP_ATOMIC_CAS16(p, cmp, val)     ((uint16_t)__sync_val_compare_and_swap((volatile uint16_t *)(p), (uint16_t)(cmp), (uint16_t)(val)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)__sync_val_compare_and_swap((volatile uint32_t *)(p), (uint32_t)(cmp), (uint32_t)(val)))
#define RECOMP_ATOMIC_CAS64(p, cmp, val)     ((uint64_t)__sync_val_compare_and_swap((volatile uint64_t *)(p), (uint64_t)(cmp), (uint64_t)(val)))
#endif

#include <setjmp.h>
jmp_buf *recomp_setjmp_slot(uint32_t buf_va);
int recomp_guest_longjmp(uint32_t buf_va, uint32_t value);
/* It reads the frame it restores from the guest buffer, but what it leaves
 * in the globals is what the landing reloads (register locals): write them back
 * first, so the registers it does not restore come back as they were. */
#ifdef RECOMP_REG_LOCALS
#define recomp_guest_longjmp(buf_va, value) \
    (RECOMP_REGS_OUT(), (recomp_guest_longjmp)((buf_va), (value)))
#endif
/* C++ catch continuations (xbox_memory_layout.c; MarkPremier 3f45f572, MIT).
 * A function with a try block arms recomp_eh_anchor() where it links its
 * registration into fs:[0]; the lifted _JumpToContinuation calls
 * recomp_eh_continue(), which longjmps there with g_eh_target set, or
 * returns 0 when no anchor matches. The landing reloads the registers, so
 * they are written back first, as for recomp_guest_longjmp. */
jmp_buf *recomp_eh_anchor(uint32_t frame_va);
/* __try/__except (tools/recomp/seh3.py): the same anchor, taken after an EH3
 * record is linked, with the function's __except blocks (0-terminated). A
 * resume to a target not in the list is refused, so a stale anchor at the
 * same record address is never jumped to. _except_handler3's jump into a
 * block is lifted to recomp_eh_continue(block, ebp - 0x10). */
jmp_buf *recomp_seh_anchor(uint32_t frame_va, const uint32_t *targets);
int recomp_eh_continue(uint32_t target, uint32_t frame_va);
void recomp_eh_lost(uint32_t target);
extern RECOMP_TLS uint32_t g_eh_target;
#ifdef RECOMP_REG_LOCALS
#define recomp_eh_continue(target, frame_va) \
    (RECOMP_REGS_OUT(), (recomp_eh_continue)((target), (frame_va)))
#endif
extern RECOMP_TLS uint32_t g_ebp;

/* EFLAGS.DF, and the signed step the string instructions take because of it.
 *
 * `cld`/`std` used to lift to a comment and every string instruction stepped
 * forwards regardless. That is right almost everywhere -- DF is 0 by ABI and
 * the compiler restores it -- but MSVC's strrchr is `std; repne scasb` from
 * the terminator backwards, so it scanned forwards off the end of the string
 * and returned a pointer into whatever followed. The Xbox Dashboard uses it to
 * split "y:\default.xip" into a mount path; with strrchr wrong the archive
 * registered itself under its own full filename, no resource in it could ever
 * be found by name, and the dashboard rebooted rather than showing a UI.
 * memmove's overlapping case is the same instruction and the same bug.
 */
extern RECOMP_TLS int g_df;
#define RECOMP_DF_STEP(n) (g_df ? -(int32_t)(n) : (int32_t)(n))

/* EFLAGS as pushfd and popfd see it.
 *
 * The arithmetic flags are lazy: a jcc rebuilds them from the instruction
 * that set them, so no EFLAGS word exists until pushfd needs one. g_eflags is
 * the last image popfd loaded, masked to the bits a P3 lets ring 0 write
 * (CF PF AF ZF SF TF IF DF OF IOPL NT AC ID), with bit 1 always set. The ID
 * bit (21) round-trips, which is how code learns the CPU has cpuid; a jcc
 * right after popfd reads its flags from here.
 *
 * recomp_pushfd(known, bits) builds the word: the flags in `known` from
 * `bits` (what the lifter rebuilt from the tracked setter), DF from g_df, the
 * rest from g_eflags. Thread-local like g_df.
 *
 * Only popfd (and aam/aad, which write their result flags here) writes
 * g_eflags. cli and sti do not update its IF bit (they
 * have no lift that touches it), so a pushfd after them reports the IF of
 * the last popfd image -- set, unless the guest popped it clear. */
extern RECOMP_TLS uint32_t g_eflags;
#define RECOMP_EFL_WRITABLE 0x00247FD5u
static inline uint32_t recomp_pushfd(uint32_t known, uint32_t bits) {
    return (g_eflags & ~(known | 0x400u)) | (bits & known) | 0x2u
         | (g_df ? 0x400u : 0u);
}
static inline void recomp_popfd(uint32_t v) {
    g_eflags = (v & RECOMP_EFL_WRITABLE) | 0x2u;
    g_df = (int)((v >> 10) & 1u);
}

/* cpuid: out[0..3] = eax, ebx, ecx, edx for leaf `leaf` (subleaf unused).
 * The runtime answers as the Xbox's Coppermine-class Pentium III. */
void xbox_Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);

/* x87 control and status. Thread-local for the same reason the x87 stack
   above is: one guest routine can lift to several C functions, so a compare
   and the FNSTSW that reads it can land in different bodies, and the control
   word has to survive a call. (g_fp_stack/g_fp_top are declared above.) */
extern RECOMP_TLS uint16_t g_fp_control_word;
extern RECOMP_TLS int g_fp_cmp;
extern RECOMP_TLS uint16_t g_fp_cc;
/* x87 locals (tools/recomp --fp-locals; translator.py FP_LOCALS_DECL). A
 * function that uses the x87 keeps the stack, TOP and the last compare
 * (g_fp_cmp, g_fp_cc) in C locals that shadow these names, and meets the
 * globals where the general registers do: around every call, at every
 * return, at a longjmp landing; and around the state helpers below
 * (fnsave, fxsave, fninit...), which read and write the globals. Defined
 * here, where the names are still the globals. */
static inline void recomp_fp_locals_in(double st[8], int *top, int *cmp, uint16_t *cc)
{
    memcpy(st, g_fp_stack, 8 * sizeof(double));
    *top = g_fp_top;
    *cmp = g_fp_cmp;
    *cc = g_fp_cc;
}
static inline void recomp_fp_locals_out(const double st[8], int top, int cmp, uint16_t cc)
{
    memcpy(g_fp_stack, st, 8 * sizeof(double));
    g_fp_top = top;
    g_fp_cmp = cmp;
    g_fp_cc = cc;
}
/* SSE control and status (MXCSR), reset value 0x1F80: every exception
 * masked, rounding to nearest. Like the x87 control word it is guest state
 * that STMXCSR stores and LDMXCSR loads (recomp_ldmxcsr). The rounding-control
 * bits (13-14) steer CVTSS2SI/CVTSD2SI. The exception flags (bits 0-5) are
 * not modelled and read as clear, as the x87 status word's exception byte
 * is not. */
extern RECOMP_TLS uint32_t g_mxcsr;
/* LDMXCSR and FXRSTOR. Flush-to-zero (bit 15) also goes to the host thread's
 * MXCSR, since the lifted SSE ops run on the host's: a title that sets it
 * gets 0 for a result below the normal range, as on the console (1e-20
 * squared). Rounding control stays guest-only (it would also steer the
 * runtime's own float code on that thread), and so does DAZ (bit 6), which
 * the console's Pentium III does not have. Sweep 2026-12-13 L387, after
 * rtaranu/xboxrecomp 13ab687e (MIT; NOTICE). */
static inline void recomp_ldmxcsr(uint32_t value) {
    g_mxcsr = value;
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    _mm_setcsr((_mm_getcsr() & ~0x8000u) | (value & 0x8000u));
#endif
}
/* x87 precision control (control word bits 8-9). The stack is double-backed,
 * which matches PC=53 and is close enough for PC=64, but PC=24 -- what the
 * Xbox runs with -- rounds every arithmetic result to float. A title that
 * compares a freshly computed value against the same value stored as a float
 * relies on that: Burnout 3's sorted draw list re-inserts a node by walking
 * while `v > next` / `v < prev`, and with v left at double precision it sits
 * between its own stored copy and a neighbour and walks back and forth
 * forever, which froze every race at the start line.
 *
 * PC narrows the significand only; the exponent keeps the register's range.
 * So a plain (float) cast is right only inside float's range -- outside it,
 * it would turn a large intermediate into inf (and inf*0 into NaN) or flush a
 * tiny one to 0, where the x87 carries on. Those go the long way. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
static double recomp_fp_round24_wide(double x) {
    int e;
    x = frexp(x, &e);                      /* |x| in [0.5, 1): float-exact range */
    return ldexp((double)(float)x, e);
}
/* The range test is on the bits: a double's magnitude orders like its bit
 * pattern, so |x| in [FLT_MIN, FLT_MAX] is one unsigned compare, 0 is the
 * zero pattern and inf/NaN the patterns from 0x7FF0...0 up -- the same cases
 * as the fabs and three float compares it replaces, at every x87 operation
 * of a PC=24 title (sweep 2026-12-13 L255, after MisterAlex95/Xrecomp
 * b73b6ec2, MIT; NOTICE). tools/recomp/test_sw_lifter.py checks it bit for
 * bit against the old test. */
static inline double recomp_fp_round24(double x) {
    uint64_t u;
    memcpy(&u, &x, sizeof u);
    u &= 0x7FFFFFFFFFFFFFFFull;
    if (u - 0x3810000000000000ull <= 0x47EFFFFFE0000000ull - 0x3810000000000000ull
        || u == 0 || u >= 0x7FF0000000000000ull)
        return (double)(float)x;
    return recomp_fp_round24_wide(x);
}
#define RECOMP_FP_PC(x) ((g_fp_control_word & 0x300u) ? (double)(x) : recomp_fp_round24(x))
#define RECOMP_FCMP_CC(c) ((uint16_t)((c)==2 ? 0x4500u : (c)<0 ? 0x0100u : (c)>0 ? 0u : 0x4000u))
/* Values in the existing double-backed stack are all representable as normal
 * x87 extended values, including binary64 subnormals. Empty stack tags and
 * unsupported extended encodings are not represented by this stack model. */
static inline uint16_t recomp_fxam(double value) {
    return (uint16_t)((signbit(value) ? 0x0200u : 0u) |
        (isnan(value) ? 0x0100u : isinf(value) ? 0x0500u :
         value == 0.0 ? 0x4000u : 0x0400u));
}

/* x87 FSCALE: st0 * 2^trunc(st1), truncated toward zero whatever RC says.
 * `ldexp(st0, (int)st1)` converted an unbounded double to int, which is
 * undefined for NaN, infinities and anything past INT_MAX (x86 hosts give
 * INT_MIN, so a huge positive scale came out as 0), and it never produced
 * the x87's answers for the special operands: NaN propagates; 2^+inf makes
 * inf of st0's sign (0 * 2^+inf is invalid: the default NaN); 2^-inf makes
 * a signed zero (inf * 2^-inf is invalid). A finite scale is clamped to a
 * range past which ldexp already saturates to inf or 0.
 * Upstream: MarkPremier 9ddfaef5 (serious-sam branch, MIT). */
static inline double recomp_fscale(double value, double scale) {
    int shift;
    if (value != value || scale != scale) return value + scale;
    if (scale == INFINITY) return value == 0.0 ? NAN : copysign(INFINITY, value);
    if (scale == -INFINITY) return (value == INFINITY || value == -INFINITY)
                                   ? NAN : copysign(0.0, value);
    shift = scale >= 65536.0 ? 65536 : scale <= -65536.0 ? -65536 : (int)scale;
    return ldexp(value, shift);
}

/* x87 FSIN, FCOS, FSINCOS and FPTAN, as the hardware computes them.
 *
 * The x87 reduces the operand modulo pi/4 with a 66-bit pi,
 * 0xC90FDAA22168C234C * 2^-66, not the true pi libm reduces with. The
 * reduced argument is off by k * (pi - pi66) / 4 for k eighth-turns removed,
 * so the hardware returns f(x * (1 + D)), D = (pi - pi66) / pi66, where libm
 * returns f(x). At x = 1e10 the two cosines differ in the 11th digit, and the
 * x87's fsin(pi) is 1.2246063538223773e-16, not 1.2246467991473532e-16. A
 * title that runs sin() on an accumulated, never-wrapped angle drifts from
 * libm that way on a Pentium III, so the recompiled one has to drift too.
 *
 * 1 + D rounds to 1, so the shift is applied as a correction to libm's s and
 * c by angle addition, in the versine form (v = 1 - cos e = 2 sin^2(e/2)):
 * the correction stays small next to s and the sum rounds once, which keeps a
 * result near a zero of the function accurate. Below |e| = 2^-26 (|x| under
 * about 1.16e13) sin e is e and v is below half an ulp, so that costs no
 * libm call beyond the other one of the pair. tests/x87_trig/model.py derives
 * the vectors and the error budget (a third of the conformance tolerance).
 * tan = sin/cos loses relative accuracy as cos(x * (1 + D)) nears 0, as the
 * hardware's own tan does there; the budget sweep leaves out |cos| < 1e-2.
 *
 * For |x| <= pi/4 the hardware does no reduction and libm's value is
 * returned as it is. No precision-control rounding: PC only narrows FADD,
 * FSUB, FMUL, FDIV and FSQRT, and the transcendentals always deliver 64 bits.
 *
 * Finite |x| >= 2^63 is out of range: the hardware sets C2, leaves st0 alone
 * and pushes nothing. In range, C2 is cleared. MSVC's CRT reads exactly that,
 * `fsin; fnstsw ax; sahf; jp reduce`, and reduces with an fprem1 loop. Inf
 * and NaN give NaN with C2 clear (invalid is masked), as libm's do, and the
 * value FSINCOS and FPTAN push is that NaN too: FPTAN pushes no 1.0 then
 * (measured with tools.conformance and a stack probe on an 8-core desktop CPU). Each
 * helper returns whether the operation completed, so the lifted FSINCOS and
 * FPTAN push only when the hardware does. */
#define RECOMP_X87_PI66_D 1.2874146789751208e-21 /* 0x1.8518e2da2e893p-70 */
static inline int recomp_x87_trig_oor(double x) {
    return isfinite(x) && fabs(x) >= 9223372036854775808.0; /* 2^63 */
}
/* With portable maths the shift is out of line, in recomp_musl_math, built
 * with contraction off: gcc's default -ffp-contract=fast fuses c*se - s*v
 * into an FMA wherever the target has one (arm64, -march=native), which
 * moved the last bit of 28 FSIN and 41 FCOS results of the ~470,000 that
 * take this path in tests/portable_math (gcc 15, -march=native). third_party/musl-math/recomp_x87_shift.c defines
 * RECOMP_X87_SHIFT_DEFINE to emit this body there. */
#if defined(RECOMP_PORTABLE_MATH) && !defined(RECOMP_X87_SHIFT_DEFINE)
#ifdef __cplusplus
extern "C"
#endif
void recomp_x87_shift(double x, double *s, double *c);
#else
#ifdef RECOMP_X87_SHIFT_DEFINE
#define RECOMP_X87_SHIFT_LINKAGE
#else
#define RECOMP_X87_SHIFT_LINKAGE static inline
#endif
RECOMP_X87_SHIFT_LINKAGE void recomp_x87_shift(double x, double *s, double *c) {
    double e = x * RECOMP_X87_PI66_D, se, v, sx = *s, cx = *c;
    if (fabs(e) < 1.4901161193847656e-08) { /* 2^-26 */
        se = e; v = 0.0;
    } else {
        double h = recomp_sin(0.5 * e);
        se = recomp_sin(e); v = 2.0 * h * h;
    }
    *s = sx + (cx * se - sx * v);
    *c = cx - (sx * se + cx * v);
}
#endif
static inline int recomp_x87_cc_c2(uint16_t *cc, int oor) {
    *cc = (uint16_t)((*cc & ~0x0400u) | (oor ? 0x0400u : 0u));
    return !oor;
}
static inline int recomp_x87_fsin(double *st0, uint16_t *cc) {
    double x = *st0, s, c;
    if (recomp_x87_trig_oor(x)) return recomp_x87_cc_c2(cc, 1);
    if (!(fabs(x) > 0.78539816339744830962) || !isfinite(x)) {
        *st0 = recomp_sin(x);
    } else {
        s = recomp_sin(x); c = recomp_cos(x);
        recomp_x87_shift(x, &s, &c);
        *st0 = s;
    }
    return recomp_x87_cc_c2(cc, 0);
}
static inline int recomp_x87_fcos(double *st0, uint16_t *cc) {
    double x = *st0, s, c;
    if (recomp_x87_trig_oor(x)) return recomp_x87_cc_c2(cc, 1);
    if (!(fabs(x) > 0.78539816339744830962) || !isfinite(x)) {
        *st0 = recomp_cos(x);
    } else {
        s = recomp_sin(x); c = recomp_cos(x);
        recomp_x87_shift(x, &s, &c);
        *st0 = c;
    }
    return recomp_x87_cc_c2(cc, 0);
}
/* st0 becomes sin, and *cos_out is what FSINCOS then pushes. */
static inline int recomp_x87_fsincos(double *st0, double *cos_out, uint16_t *cc) {
    double x = *st0, s, c;
    if (recomp_x87_trig_oor(x)) return recomp_x87_cc_c2(cc, 1);
    s = recomp_sin(x); c = recomp_cos(x);
    if (fabs(x) > 0.78539816339744830962 && isfinite(x))
        recomp_x87_shift(x, &s, &c);
    *st0 = s; *cos_out = c;
    return recomp_x87_cc_c2(cc, 0);
}
/* st0 becomes tan, and *push is what FPTAN then pushes: 1.0, which callers
 * divide by, or for an inf or NaN operand the NaN st0 now holds. */
static inline int recomp_x87_fptan(double *st0, double *push, uint16_t *cc) {
    double x = *st0, s, c;
    if (recomp_x87_trig_oor(x)) return recomp_x87_cc_c2(cc, 1);
    *push = 1.0;
    if (!isfinite(x)) {
        *st0 = *push = recomp_tan(x);
    } else if (!(fabs(x) > 0.78539816339744830962)) {
        *st0 = recomp_tan(x);
    } else {
        s = recomp_sin(x); c = recomp_cos(x);
        recomp_x87_shift(x, &s, &c);
        *st0 = s / c;
    }
    return recomp_x87_cc_c2(cc, 0);
}
/* FPREM (ieee 0: quotient truncated, fmod) and FPREM1 (ieee 1: rounded to
 * nearest, remainder): st0 becomes the remainder, C2 clears (complete), and
 * the quotient's low three bits go to C0 (q2), C3 (q1), C1 (q0) as the SDM
 * gives them; code that reduces an angle into octants reads those. remquo
 * gives the nearest quotient's low bits; a truncated quotient is one less
 * in magnitude when rounding went up, which the nearest remainder's sign
 * shows. */
static inline void recomp_x87_fprem(double *st0, double st1, int ieee, uint16_t *cc) {
    double a = *st0;
    int q = 0;
    double r = remquo(a, st1, &q);
    unsigned m = (unsigned)(q < 0 ? -q : q);
    if (!ieee) {
        if (r != 0.0 && signbit(r) != signbit(a)) m -= 1u;
        r = fmod(a, st1);
    }
    *st0 = r;
    *cc = (uint16_t)((*cc & ~0x4700u) | ((m & 1u) ? 0x0200u : 0u)
                     | ((m & 2u) ? 0x4000u : 0u) | ((m & 4u) ? 0x0100u : 0u));
}

/* Result of an x87 compare, in the shape the status word wants:
 *   -1 less, 0 equal, 1 greater, 2 unordered (either operand is NaN).
 * The unordered case is not a curiosity: `fucompp` of a value with itself
 * followed by `test ah, 0x44; jp` is how this era's CRT asks "is this a NaN",
 * and collapsing it to "equal" answers no every time. */
#define RECOMP_FCMP(a, b)     (((a) != (a) || (b) != (b)) ? 2 : (a) < (b) ? -1 : (a) > (b) ? 1 : 0)
/* x87 rounding to an integral value under the guest RC bits (control word
 * bits 10-11: 0 nearest-even, 1 down, 2 up, 3 toward zero). FRNDINT rounds
 * this way, and so does FIST before its store; neither may follow the HOST's
 * rounding mode, which the guest's fldcw never reaches. MSVC's CRT floor() and
 * ceil() are `fldcw RC=down/up` (via _ctrlfp) around _frnd, a bare frndint,
 * so a frndint lifted as rint() made both of them round to nearest.
 * NaN, the infinities and values already integral come back unchanged, and a
 * zero result keeps the operand's sign, as FRNDINT's does. */
static inline double recomp_frndint(double value, uint16_t control) {
    double rounded;
    if (!isfinite(value)) return value;
    switch((control>>10)&3) {
    case 1: rounded=floor(value); break;
    case 2: rounded=ceil(value); break;
    case 3: rounded=trunc(value); break;
    default: {
        /* A half is rounded to the even neighbour. lo's parity from its
         * integer value: a fraction of exactly 0.5 exists only below 2^52,
         * where the conversion is exact (fmod(lo, 2.0) gave the same, but
         * the compiler expands it to a fused multiply-add, BO-282.2). */
        double lo=floor(value), fraction=value-lo;
        rounded=lo;
        if(fraction>0.5 || (fraction==0.5 && ((int64_t)lo & 1))) rounded=lo+1.0;
        break;
    }
    }
    return rounded == 0.0 ? copysign(0.0, value) : rounded;
}
/* x87 integer stores use the guest RC bits, independently of host rounding.
 * Masked invalid conversions store the signed integer-indefinite value.
 * The limit 2^(bits-1) is an exact constant: it was ldexp(1.0, bits - 1),
 * which no compiler folds, so every fistp (MSVC's _ftol, every float-to-int
 * cast) called into libm and reloaded the guest registers after it. NaN and
 * the infinities fail both compares, as they failed isfinite (sweep
 * 2026-12-13 L267, after MisterAlex95/Xrecomp 9fbecab7, MIT; NOTICE). */
static inline int64_t recomp_fist(double value, uint16_t control, unsigned bits) {
    double rounded = recomp_frndint(value, control);
    double limit = (double)(UINT64_C(1) << ((bits - 1u) & 63u));
    if (!(rounded >= -limit && rounded < limit))
        return bits==64?INT64_MIN:-(INT64_C(1)<<(bits-1));
    return (int64_t)rounded;
}

/* CVTSS2SI/CVTSD2SI (and the truncating CVTT forms) to a 32-bit integer.
 * The non-truncating forms round under MXCSR.RC (bits 13-14), which uses the
 * x87 RC encoding, so recomp_frndint does the rounding. A C cast would always
 * truncate, and is undefined out of range; the hardware answers NaN, the
 * infinities and out-of-range values with the integer indefinite. */
static inline int32_t recomp_cvt_si32(double value, uint32_t mxcsr, int truncate) {
    double rounded = truncate ? (isfinite(value) ? trunc(value) : value)
                              : recomp_frndint(value, (uint16_t)(((mxcsr >> 13) & 3u) << 10));
    if (!(rounded >= -2147483648.0 && rounded <= 2147483647.0))
        return (int32_t)0x80000000u;
    return (int32_t)rounded;
}

/* ================================================================
 * ICALL trace ring buffer (for debugging indirect calls)
 * ================================================================ */

/** Size of the ring buffer (must be power of 2). */
#define ICALL_TRACE_SIZE 16

/* Every indirect call records its target, and the record is per thread.
 *
 * It used to go straight into the process-wide ring below, a volatile store
 * and two volatile increments on every indirect call of every guest thread.
 * Those three words share a cache line that every core then fights over:
 * option-c measured dispatch about 8x slower at four threads for exactly
 * this (almost-drowned-rat/xboxrecomp-option-c, docs/option_c.md section 3:
 * 69 vs 8.7 ns a call). Now each thread writes its own ring and count, which
 * stay in its own cache.
 *
 * The process-wide names stay, as the published copy: what crash reports,
 * the watchdog and every game's recomp_manual.c / main.c already read.
 * recomp_icall_trace_publish() copies the calling thread's ring and count
 * there. Generated code calls it on an indirect call's failure paths (before
 * recomp_icall_fail_log / recomp_icall_not_code_log), the runtime's crash
 * report and the MMIO fault hooks (a fault no device takes is about to be a
 * crash report) call it on the faulting thread. So a report shows the
 * faulting thread's last targets and its own indirect-call count, where it
 * used to show every thread's interleaved.
 *
 * -DRECOMP_ICALL_TRACE_SHARED brings back the shared ring (all threads, in
 * order, at the old cost) for hunting a cross-thread interleaving. */
extern RECOMP_TLS uint32_t g_icall_ring[ICALL_TRACE_SIZE];
extern RECOMP_TLS uint64_t g_icall_ring_count;
void recomp_icall_trace_publish(void);

/** The published ring of recent indirect call target VAs. */
extern volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE];

/** Write index into the published ring (oldest entry at idx & 15). */
extern volatile uint32_t g_icall_trace_idx;

/** Indirect calls the publishing thread has made. */
extern volatile uint64_t g_icall_count;

#ifdef RECOMP_ICALL_TRACE_SHARED
#define RECOMP_ICALL_RECORD(va) \
    ((void)(g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = (va), \
            g_icall_trace_idx++, g_icall_count++))
#define RECOMP_ICALL_TRACE_PUBLISH() ((void)0)
#else
#define RECOMP_ICALL_RECORD(va) \
    ((void)(g_icall_ring[(uint32_t)g_icall_ring_count++ & (ICALL_TRACE_SIZE-1)] = (va)))
#define RECOMP_ICALL_TRACE_PUBLISH() recomp_icall_trace_publish()
#endif

/**
 * Called when an indirect call target cannot be resolved.
 * Implement this in your game-specific code to log diagnostics.
 * The va parameter is the Xbox VA that failed to resolve.
 */
void recomp_icall_fail_log(uint32_t va);

/* Report an indirect call whose target is not code (a null or wild
 * function pointer). Rate-limited per address by the implementation,
 * because these usually arrive inside a loop -- which is exactly why
 * they must be reported: silently skipping one turns a diagnosable null
 * vtable call into an unexplained hang. */
void recomp_icall_not_code_log(uint32_t va);

/* Indirect-branch target feedback. The ring buffer above is crash forensics --
 * 16 entries, overwritten constantly. This is a durable, deduplicated record of
 * every target the title ever reached, for feeding back into the next codegen
 * run (tools/recomp/icall_feedback.py).
 *
 * The header is pulled in only when the feature is on, so a default build needs
 * neither the file nor src/kernel on its include path. Disabled,
 * RECOMP_ICALL_OBSERVE discards its arguments without expanding them, so the
 * RECOMP_ICALL_SEEN_* constants need not exist either. */
#ifdef RECOMP_ICALL_FEEDBACK
#include "recomp_icall_feedback.h"
#else
#define RECOMP_ICALL_OBSERVE(va, flags) ((void)0)
#define RECOMP_ICALL_OBSERVE_SITE(site, va) ((void)0)
#endif

/**
 * Function entry trace, emitted only for addresses passed to
 * tools.recomp --trace-functions. Bring-up is largely "which of these
 * init calls does it not come back from", and answering that by
 * overriding a function loses the body you were trying to observe.
 */
/* The guest's time source.
 *
 * Xbox's QueryPerformanceCounter is a bare rdtsc and its
 * QueryPerformanceFrequency returns the CPU clock as a constant, so the guest
 * divides this by 733,333,333 to get seconds. Returning the host TSC would
 * make that division wrong by the ratio of the two clocks; the runtime scales
 * to the console's rate instead. */
uint64_t xbox_ReadTimeStampCounter(void);

/* A guest busy-wait loop, lowered by tools.recomp --spin-waits: the back
 * edge of a loop that only reads memory and branches back calls this once
 * the condition was seen still true. In the "spin" pacing mode (the default)
 * it does nothing and the loop spins as on the console; in "sleep" the
 * thread blocks until the kernel signals a state change or 1 ms passes
 * (src/kernel/kernel_pacing.h). */
extern volatile int g_xbox_spin_sleep;
/* Non-zero while a device interrupt waits for the one-CPU gate holder: the
 * wait is then also the holder's safe point to run it, at any pacing
 * (src/kernel/kernel_hal.c, xbox_IrqPost). */
extern volatile int g_xbox_irq_pending;
/* Non-zero while the push-buffer executor sleeps waiting for work
 * (RECOMP_DEBUG=pb_wake=1): a pass then tells it when the guest has some (a
 * KickOff spinning on its flush, PUT moved), at any pacing
 * (src/kernel/xbox_memory_layout.c, xbox_Nv2aPoke). Always 0 without it. */
extern volatile int g_xbox_pb_armed;
/* Non-zero under RECOMP_DEBUG=cpu=one while the one guest CPU's owner has
 * something due at its next safe point (src/kernel/kernel_cpu.c): a switch,
 * a posted routine, a DPC. A lowered loop's pass is one, as a loop back
 * edge is (RECOMP_BACK_EDGE, below). Always 0 without it. */
extern volatile int32_t g_xbox_guest_cpu_preempt;
void xbox_SpinWait(uint32_t va);
#define RECOMP_SPIN_WAIT(va) \
    do { if (g_xbox_spin_sleep | g_xbox_irq_pending | g_xbox_pb_armed | g_xbox_guest_cpu_preempt) { RECOMP_REGS_OUT(); xbox_SpinWait(va); RECOMP_REGS_IN(); } } while (0)
/* A loop's back edge, in code lifted with --back-edge-yield: the one guest
 * CPU's quantum check (RECOMP_DEBUG=cpu=one; rtaranu/xboxrecomp). A thread
 * that has run its quantum with another ready, or one a higher thread or a
 * device line is waiting for, hands over here, as the console's clock
 * interrupt preempted it wherever it was. Off, one load and a branch not
 * taken. The registers go out first: a routine or DPC may run on this
 * thread's stack at the edge. */
void xbox_CpuPreempt(uint32_t va);
#define RECOMP_BACK_EDGE(va) \
    do { if (g_xbox_guest_cpu_preempt) { RECOMP_REGS_OUT(); xbox_CpuPreempt(va); RECOMP_REGS_IN(); } } while (0)
/* A poll loop's back edge (--poll-edges: one block that only reads `addr`
 * and compares): the quantum check, and under cpu=one, with a thread ready
 * at any priority, a device wait when `addr` is a register the device
 * model answers slowly (src/kernel/kernel_cpu.c, xbox_CpuPoll). The
 * address is formed from the registers before they go out. */
extern volatile int32_t g_xbox_guest_cpu_ready;
void xbox_CpuPoll(uint32_t va, uint32_t addr);
#define RECOMP_POLL_EDGE(va, addr) \
    do { if (g_xbox_guest_cpu_preempt | g_xbox_guest_cpu_ready) { uint32_t _pa = (addr); RECOMP_REGS_OUT(); xbox_CpuPoll((va), _pa); RECOMP_REGS_IN(); } } while (0)

/* Guest memory ordering on arm64 (tools/recomp/mem_order.py, --mem-order).
 *
 * Plain guest accesses are volatile and nothing more, which on x86-64 is the
 * x86 ordering the title assumes and on arm64 is none. A listed lock-release
 * store is emitted as RECOMP_STORE_REL* (a store-release: the owner's writes
 * before it are visible to whoever sees it), and every spin-wait candidate's
 * exit gets RECOMP_ACQUIRE_FENCE() (the loads after the loop are ordered
 * after the one that saw the flag). On x86-64 both are what the plain code
 * already was: a release store is a plain mov, the acquire fence is no
 * instruction; MSVC's /volatile:ms (the default on x86 and x64) makes the
 * volatile store a release already, so only a compiler barrier is needed. */
#if defined(_MSC_VER)
#define RECOMP_STORE_REL8(addr, v)   (MEM8(addr) = (uint8_t)(v))
#define RECOMP_STORE_REL16(addr, v)  (MEM16(addr) = (uint16_t)(v))
#define RECOMP_STORE_REL32(addr, v)  (MEM32(addr) = (uint32_t)(v))
#define RECOMP_ACQUIRE_FENCE()       _ReadWriteBarrier()
#else
#define RECOMP_STORE_REL8(addr, v)   __atomic_store_n((volatile uint8_t *)XBOX_PTR(addr), (uint8_t)(v), __ATOMIC_RELEASE)
#define RECOMP_STORE_REL16(addr, v)  __atomic_store_n((volatile uint16_t *)XBOX_PTR(addr), (uint16_t)(v), __ATOMIC_RELEASE)
#define RECOMP_STORE_REL32(addr, v)  __atomic_store_n((volatile uint32_t *)XBOX_PTR(addr), (uint32_t)(v), __ATOMIC_RELEASE)
#define RECOMP_ACQUIRE_FENCE()       __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

/* --patches (tools/recomp/patches.py): the value a patched guest load read,
 * or `value` while the setting `key` reads `when` (src/platform/
 * recomp_patch.h). A setting the host never enabled leaves the load alone. */
uint32_t recomp_patch_u32(const char *key, const char *when, uint32_t value,
                          uint32_t loaded);
uint32_t recomp_patch_u32_latch(const char *key, const char *when,
                                uint32_t value, uint32_t loaded, int mode);
#define RECOMP_PATCH_U32(key, when, value, loaded) \
    recomp_patch_u32((key), (when), (value), (loaded))
/* mode 1: this load samples the setting; 2: it follows the last sample. */
#define RECOMP_PATCH_U32_LATCH(key, when, value, loaded, mode) \
    recomp_patch_u32_latch((key), (when), (value), (loaded), (mode))
/* The float kinds (load_f32, store_f32): `expr` is a double expression of
 * the moved float and of the host's names (recomp_patch_var), evaluated only
 * while the setting is on. _BITS is the same for a float a `mov` carries in
 * a general register or stores from one. */
int recomp_patch_on(const char *key, const char *when, int mode);
double recomp_patch_var(const char *name);
static inline float RECOMP_F32_OF_BITS(uint32_t bits) {
    union { uint32_t u; float f; } v;
    v.u = bits;
    return v.f;
}
static inline uint32_t RECOMP_BITS_OF_F32(float f) {
    union { uint32_t u; float f; } v;
    v.f = f;
    return v.u;
}
/* kind "mark": the host learns the title reached this instruction (a
 * function registered for the name, recomp_patch_on_mark); nothing else. */
void recomp_patch_mark(const char *name);
#define RECOMP_PATCH_MARK(name) recomp_patch_mark(name)
#define RECOMP_PATCH_F32(key, when, mode, expr, loaded) \
    (recomp_patch_on((key), (when), (mode)) ? (float)(expr) : (loaded))
#define RECOMP_PATCH_F32_BITS(key, when, mode, expr, loaded) \
    (recomp_patch_on((key), (when), (mode)) \
        ? RECOMP_BITS_OF_F32((float)(expr)) : (loaded))

/* x86 port I/O (`in`/`out`). width is 1, 2 or 4 bytes. The runtime models
 * the ports titles are known to read (the field pin at 0x80C0) and logs the
 * first access to any other. */
uint32_t xbox_PortIn(uint32_t port, int width);
void     xbox_PortOut(uint32_t port, uint32_t value, int width);

void recomp_trace_enter(const char *name, uint32_t va);
#define RECOMP_TRACE_ENTER(name, va) (RECOMP_REGS_OUT(), recomp_trace_enter((name), (va)))
void recomp_trace_exit(const char *name, uint32_t va);
#define RECOMP_TRACE_EXIT(name, va) (RECOMP_REGS_OUT(), recomp_trace_exit((name), (va)))
void recomp_trace_esp(const char *name, const char *tag);
#define RECOMP_TRACE_ESP(name, tag) (RECOMP_REGS_OUT(), recomp_trace_esp((name), (tag)))


/* ================================================================
 * Memory access helpers
 * ================================================================ */

/**
 * Translate an Xbox VA to an actual pointer.
 * Mask to 32-bit first: Xbox addresses are 32-bit and arithmetic
 * in the recompiled code can overflow. Without the mask, a 64-bit
 * uintptr_t cast preserves the overflow bits, landing us 4GB+ past
 * our mapping and causing access violations.
 */
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)

/** Read/write N bytes at a flat Xbox memory address. */
#define MEM8(addr)   (*(volatile uint8_t  *)XBOX_PTR(addr))
#define MEM16(addr)  (*(volatile uint16_t *)XBOX_PTR(addr))
#define MEM32(addr)  (*(volatile uint32_t *)XBOX_PTR(addr))

/** Signed memory reads. */
#define SMEM8(addr)  (*(volatile int8_t   *)XBOX_PTR(addr))
#define SMEM16(addr) (*(volatile int16_t  *)XBOX_PTR(addr))
#define SMEM32(addr) (*(volatile int32_t  *)XBOX_PTR(addr))
#define SMEM64(addr) (*(volatile int64_t  *)XBOX_PTR(addr))

/** Float/double memory access. */
#define MEMF(addr)   (*(volatile float    *)XBOX_PTR(addr))
#define MEMD(addr)   (*(volatile double   *)XBOX_PTR(addr))

/** x87 80-bit reals in guest memory (fld/fstp tbyte), against the FPU stack's
 * doubles: rounded to nearest on the load, exact on the store. By bits, since
 * a host's long double may be a double. */
static inline double recomp_f80_decode(uint64_t m, uint16_t se)
{
    uint64_t sign = (uint64_t)(se >> 15) << 63, bits, rem;
    int e = se & 0x7FFF, x;
    double d;

    if (e == 0x7FFF) {
        bits = (m << 1) ? (0x7FF8000000000000ull | ((m >> 11) & 0xFFFFFFFFFFFFFull))
                        : 0x7FF0000000000000ull;
    } else if (!m || (x = e - 16383 + 1023) < -52) {
        bits = 0;       /* zero, or under a double's denormals */
    } else if (x == -52) {
        bits = m > 0x8000000000000000ull;   /* half the smallest denormal, ties to even */
    } else if (x <= 0) {
        int sh = 12 - x;
        bits = m >> sh;
        rem = m & ((1ull << sh) - 1);
        if (rem > (1ull << (sh - 1)) || (rem == (1ull << (sh - 1)) && (bits & 1)))
            bits++;
    } else if (x >= 0x7FF) {
        bits = 0x7FF0000000000000ull;
    } else {
        bits = m >> 11;
        rem = m & 0x7FF;
        if (rem > 0x400 || (rem == 0x400 && (bits & 1)))
            bits++;
        if (bits >> 53) {
            bits >>= 1;
            x++;
        }
        bits = x >= 0x7FF ? 0x7FF0000000000000ull
                          : ((uint64_t)x << 52) | (bits & 0xFFFFFFFFFFFFFull);
    }
    bits |= sign;
    memcpy(&d, &bits, 8);
    return d;
}

static inline void recomp_f80_encode(double d, uint64_t *m, uint16_t *se)
{
    uint64_t bits, frac;
    int x, e;

    memcpy(&bits, &d, 8);
    frac = bits & 0xFFFFFFFFFFFFFull;
    x = (int)((bits >> 52) & 0x7FF);
    *se = (uint16_t)((bits >> 63) << 15);
    if (x == 0x7FF) {
        *m = 0x8000000000000000ull | (frac << 11);
        *se |= 0x7FFF;
    } else if (x == 0 && !frac) {
        *m = 0;
    } else {
        e = x - 1023 + 16383;
        if (x == 0) {   /* a double's denormal is a normal number here */
            e = 1 - 1023 + 16383;
            while (!(frac >> 52)) {
                frac <<= 1;
                e--;
            }
            frac &= 0xFFFFFFFFFFFFFull;
        }
        *m = 0x8000000000000000ull | (frac << 11);
        *se |= (uint16_t)e;
    }
}

static inline double recomp_f80_load(uint32_t addr)
{
    uint64_t m;
    uint16_t se;
    memcpy(&m, (const void *)XBOX_PTR(addr), 8);
    memcpy(&se, (const void *)XBOX_PTR(addr + 8), 2);
    return recomp_f80_decode(m, se);
}

static inline void recomp_f80_store(uint32_t addr, double d)
{
    uint64_t m;
    uint16_t se;
    recomp_f80_encode(d, &m, &se);
    memcpy((void *)XBOX_PTR(addr), &m, 8);
    memcpy((void *)XBOX_PTR(addr + 8), &se, 2);
}

static inline double recomp_fbld(uint32_t addr)
{
    const uint8_t *p = (const uint8_t *)XBOX_PTR(addr);
    uint64_t v = 0;
    int i;

    for (i = 8; i >= 0; --i) {
        v = v * 10 + (uint64_t)(p[i] >> 4);
        v = v * 10 + (uint64_t)(p[i] & 0x0f);
    }
    return (p[9] & 0x80) ? -(double)v : (double)v;
}

static inline void recomp_fbstp(uint32_t addr, double v)
{
    uint8_t *p = (uint8_t *)XBOX_PTR(addr);
    int64_t n;
    uint64_t u;
    int i;
    int neg;

    if (v != v) {
        memset(p, 0, 7);
        p[7] = 0xC0;
        p[8] = 0xFF;
        p[9] = 0xFF;
        return;
    }
    n = recomp_fist(v, g_fp_control_word, 64);
    if (n > 999999999999999999LL || n < -999999999999999999LL) {
        memset(p, 0, 7);
        p[7] = 0xC0;
        p[8] = 0xFF;
        p[9] = 0xFF;
        return;
    }
    /* The sign comes from the source, not the rounded integer: -0.0 and a
     * negative value that rounds to 0 store a negative zero (Intel SDM,
     * FBSTP results table). QEMU 5 stores +0 there; difftest masks it. */
    neg = signbit(v) != 0;
    u = n < 0 ? (uint64_t)(-n) : (uint64_t)n;
    memset(p, 0, 10);
    for (i = 0; i < 9; i++) {
        p[i] = (uint8_t)(u % 10);
        u /= 10;
        p[i] |= (uint8_t)((u % 10) << 4);
        u /= 10;
    }
    if (neg)
        p[9] = 0x80;
}

/** Device registers at a constant address, by call instead of by fault.
 *
 * The lifter emits these for an 8/16/32-bit load or store whose address is a
 * literal inside a trapped device window (tools/recomp/mmio_lower.py): the
 * APU's registers and the OHCI controllers. As MEMn they would fault and be
 * decoded by the trap handler; here they call the same device model directly
 * (xbox_MmioLoad/Store, kernel/xbox_memory_layout.c), which falls back to the
 * plain access -- and so to the trap -- for anything no model owns. */
uint32_t xbox_MmioLoad(uint32_t va, int size);
void     xbox_MmioStore(uint32_t va, uint32_t v, int size);
#define MMIO_RD8(addr)      ((uint8_t)xbox_MmioLoad((uint32_t)(addr), 1))
#define MMIO_RD16(addr)     ((uint16_t)xbox_MmioLoad((uint32_t)(addr), 2))
#define MMIO_RD32(addr)     xbox_MmioLoad((uint32_t)(addr), 4)
#define MMIO_WR8(addr, v)   xbox_MmioStore((uint32_t)(addr), (uint8_t)(v), 1)
#define MMIO_WR16(addr, v)  xbox_MmioStore((uint32_t)(addr), (uint16_t)(v), 2)
#define MMIO_WR32(addr, v)  xbox_MmioStore((uint32_t)(addr), (uint32_t)(v), 4)

/* ================================================================
 * x87 environment and state images: FNINIT, FNSTENV/FLDENV,
 * FNSAVE/FRSTOR (upstream 47ea2b63), FXSAVE/FXRSTOR (upstream #353,
 * 451a8847, on AntBox's recomp_f80_load/store)
 *
 * The images are built from what the double-stack model tracks: the control
 * word, TOP, C3..C0 and eight register values (plus MXCSR and the XMM file for
 * FXSAVE). The rest is approximated:
 *
 * - The tag word is derived, not tracked. A register is empty unless TOP is
 *   non-zero and the register is at or above TOP: the shape of a stack that
 *   started empty at TOP=0, as the runtime's does and as compiled code keeps
 *   it between calls. So a full stack (eight values, TOP back at 0) reads as
 *   empty, and a value ffree or fincstp left behind reads as valid. A
 *   non-empty register is tagged from its value: zero, special (NaN or
 *   infinity) or valid.
 * - Exception flags, ES and B are not recorded by any lifted operation and
 *   are stored clear; the instruction/operand pointers and opcode are zero.
 * - On a load the tags and pointers in the image are ignored.
 *
 * The 32-bit layouts fill the reserved upper halves of the control, status
 * and tag words and of the data selector with ones, as the CPU does.
 * ================================================================ */

/* Tag of physical register reg: 0 valid, 1 zero, 2 special, 3 empty. The
 * model's g_fp_stack index is the physical register number. */
static inline unsigned recomp_fp_tag(unsigned reg) {
    unsigned top = (unsigned)g_fp_top & 7u;
    double value;
    reg &= 7u;
    if (top == 0 || reg < top)
        return 3u;
    value = g_fp_stack[reg];
    return value == 0.0 ? 1u : (isnan(value) || isinf(value)) ? 2u : 0u;
}

static inline uint16_t recomp_fp_tag_word(void) {
    unsigned reg, word = 0;
    for (reg = 0; reg < 8; ++reg)
        word |= recomp_fp_tag(reg) << (2u * reg);
    return (uint16_t)word;
}

static inline uint16_t recomp_fp_status_word(void) {
    return (uint16_t)((((unsigned)g_fp_top & 7u) << 11) | g_fp_cc);
}

/* TOP and C3..C0 from a stored status word, and the last compare as fnstsw
 * would read it back: C2 unordered, C3 equal, C0 less, else greater. */
static inline void recomp_fp_status_load(uint16_t status) {
    g_fp_top = (status >> 11) & 7u;
    g_fp_cc = status & 0x4700u;
    g_fp_cmp = (g_fp_cc & 0x0400u) ? 2 : (g_fp_cc & 0x4000u) ? 0
        : (g_fp_cc & 0x0100u) ? -1 : 1;
}

/* FNINIT: control word 0x037F (all exceptions masked, 64-bit precision,
 * round to nearest), status clear, every register empty -- which the derived
 * tags read from TOP=0. The register values themselves are kept. */
static inline void recomp_fninit(void) {
    g_fp_control_word = 0x037fu;
    g_fp_top = 0;
    g_fp_cc = 0;
    g_fp_cmp = 0;
}

/* The protected-mode environment: seven words (66-prefixed, 14 bytes) or
 * seven dwords (28 bytes). */
static inline void recomp_fp_env_store(uint32_t address, int short_env) {
    unsigned stride = short_env ? 2u : 4u;
    unsigned i;
    for (i = 0; i < 7u * stride; ++i) MEM8(address + i) = 0;
    if (!short_env) {
        MEM16(address + 2) = 0xffffu;
        MEM16(address + 6) = 0xffffu;
        MEM16(address + 10) = 0xffffu;
        MEM16(address + 26) = 0xffffu;
    }
    MEM16(address) = g_fp_control_word;
    MEM16(address + stride) = recomp_fp_status_word();
    MEM16(address + 2u * stride) = recomp_fp_tag_word();
}

static inline void recomp_fp_env_load(uint32_t address, int short_env) {
    unsigned stride = short_env ? 2u : 4u;
    g_fp_control_word = MEM16(address);
    recomp_fp_status_load(MEM16(address + stride));
}

/* FNSTENV stores the environment, then masks every exception. */
static inline void recomp_fnstenv(uint32_t address, int short_env) {
    recomp_fp_env_store(address, short_env);
    g_fp_control_word |= 0x003fu;
}

static inline void recomp_fldenv(uint32_t address, int short_env) {
    recomp_fp_env_load(address, short_env);
}

/* FNSAVE: the environment, then ST(0)..ST(7) as 80-bit reals, then FNINIT. */
static inline void recomp_fnsave(uint32_t address, int short_env) {
    unsigned env = 7u * (short_env ? 2u : 4u);
    unsigned i;
    recomp_fp_env_store(address, short_env);
    for (i = 0; i < 8; ++i)
        recomp_f80_store(address + env + 10u * i, g_fp_stack[(g_fp_top + i) & 7u]);
    recomp_fninit();
}

static inline void recomp_frstor(uint32_t address, int short_env) {
    unsigned env = 7u * (short_env ? 2u : 4u);
    unsigned i;
    recomp_fp_env_load(address, short_env);
    for (i = 0; i < 8; ++i)
        g_fp_stack[(g_fp_top + i) & 7u] = recomp_f80_load(address + env + 10u * i);
}

/* ================================================================
 * SSE / XMM register state
 *
 * XMM is 128 bits of architectural state, not a scalar float. Modelling
 * it as a `float` made movaps/movups transfer 4 of 16 bytes and silently
 * drop the upper three lanes, and left the packed arithmetic with no
 * representation at all.
 *
 * The registers are global for the same reason the volatile GPRs are:
 * one guest routine can lift to several C functions, so a value produced
 * in one body and read in the next has to outlive the body that wrote it.
 * A function-local declaration would also shadow these, and the local
 * starts zeroed -- a returned float would silently read as 0.0.
 *
 * The helpers are lane-wise C rather than host intrinsics: the guest
 * semantics stay explicit (MINPS returning src on unordered, CMPNEQPS
 * being the unordered form) and the header stays portable.
 * ================================================================ */

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif

extern RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
extern RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;

/* XMMn by number, for the state images below. */
static inline RecompXmm *recomp_xmm_reg(unsigned n) {
    switch (n & 7u) {
    case 0: return &g_xmm0; case 1: return &g_xmm1;
    case 2: return &g_xmm2; case 3: return &g_xmm3;
    case 4: return &g_xmm4; case 5: return &g_xmm5;
    case 6: return &g_xmm6; default: return &g_xmm7;
    }
}

/* FXSAVE/FXRSTOR's 512-byte image in the 32-bit layout the console's Pentium
 * III writes (upstream #353). The x87 part follows the environment notes
 * above: FCW, FSW and MXCSR are exact, the abridged tag byte (bit set =
 * register not empty) is derived the same way, FOP and the pointers are zero.
 * ST(0)..ST(7) go in stack order in 16-byte slots whose upper six bytes are
 * zero. MXCSR_MASK is zero, meaning the default mask 0xFFBF (no DAZ, which the
 * console's CPU does not have either).
 *
 * MMX: the hardware aliases MM0-7 onto the x87 registers; the model keeps
 * them apart (g_mm0..g_mm7), so the register slots hold the x87 stack and the
 * MMX registers are neither stored nor loaded.
 *
 * Bytes 288-511 are not written (reserved in the 32-bit layout; 464-511 are
 * left to software). FXRSTOR loads MXCSR as stored; the reserved-bit #GP is
 * not modelled, as LDMXCSR's is not. */
static inline void recomp_fxsave(uint32_t address) {
    unsigned i, k;
    unsigned ftw = 0;
    for (i = 0; i < 32; ++i) MEM8(address + i) = 0;
    for (i = 0; i < 8; ++i)
        if (recomp_fp_tag(i) != 3u) ftw |= 1u << i;
    MEM16(address) = g_fp_control_word;
    MEM16(address + 2) = recomp_fp_status_word();
    MEM8(address + 4) = (uint8_t)ftw;
    MEM32(address + 24) = g_mxcsr;
    for (i = 0; i < 8; ++i) {
        uint32_t slot = address + 32u + 16u * i;
        recomp_f80_store(slot, g_fp_stack[(g_fp_top + i) & 7u]);
        MEM16(slot + 10) = 0;
        MEM32(slot + 12) = 0;
        for (k = 0; k < 4; ++k)
            MEM32(address + 160u + 16u * i + 4u * k) = recomp_xmm_reg(i)->u[k];
    }
}

static inline void recomp_fxrstor(uint32_t address) {
    unsigned i, k;
    g_fp_control_word = MEM16(address);
    recomp_fp_status_load(MEM16(address + 2));
    recomp_ldmxcsr(MEM32(address + 24));
    for (i = 0; i < 8; ++i) {
        g_fp_stack[(g_fp_top + i) & 7u] = recomp_f80_load(address + 32u + 16u * i);
        for (k = 0; k < 4; ++k)
            recomp_xmm_reg(i)->u[k] = MEM32(address + 160u + 16u * i + 4u * k);
    }
}

/* -- construction -- */

static inline RecompXmm XMM_ZERO(void) {
    RecompXmm r; r.q[0] = 0; r.q[1] = 0; return r;
}

/** movss from memory: lane 0 set, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR(float v) {
    RecompXmm r = XMM_ZERO(); r.f[0] = v; return r;
}

/** movsd from memory: low double set, high double zeroed. */
static inline RecompXmm XMM_SCALAR_DOUBLE(double v) {
    RecompXmm r = XMM_ZERO(); r.d[0] = v; return r;
}

/** movd: 32 raw bits into lane 0, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR_BITS(uint32_t bits) {
    RecompXmm r = XMM_ZERO(); r.u[0] = bits; return r;
}

/** pinsrw: insert the low word of v at word `imm & 7`. */
static inline RecompXmm XMM_PINSRW(RecompXmm a, uint32_t v, uint32_t imm) {
    uint32_t idx = imm & 7u;
    uint32_t shift = (idx & 1u) * 16u;
    a.u[idx >> 1] = (a.u[idx >> 1] & ~(0xFFFFu << shift))
                    | ((v & 0xFFFFu) << shift);
    return a;
}

/** pextrw: word `imm & 7`, zero-extended. */
static inline uint32_t XMM_PEXTRW(RecompXmm a, uint32_t imm) {
    uint32_t idx = imm & 7u;
    return (a.u[idx >> 1] >> ((idx & 1u) * 16u)) & 0xFFFFu;
}

/** pmovmskb: one bit per byte sign bit. */
static inline uint32_t XMM_PMOVMSKB(RecompXmm a) {
    uint32_t m = 0;
    for (int i = 0; i < 16; i++)
        if ((a.u[i >> 2] >> ((i & 3) * 8)) & 0x80u)
            m |= 1u << i;
    return m;
}

/* -- guest memory --
 * Addresses are guest VAs, so they go through MEM32 like every other
 * access. Done lane-wise, which is also unaligned-safe for movups. */

static inline RecompXmm XMM_MEM(uint32_t addr) {
    RecompXmm r;
    r.u[0] = MEM32(addr);      r.u[1] = MEM32(addr + 4);
    r.u[2] = MEM32(addr + 8);  r.u[3] = MEM32(addr + 12);
    return r;
}

static inline void XMM_STORE(uint32_t addr, RecompXmm v) {
    MEM32(addr)      = v.u[0]; MEM32(addr + 4)  = v.u[1];
    MEM32(addr + 8)  = v.u[2]; MEM32(addr + 12) = v.u[3];
}

/* movlps/movhps move 8 bytes into or out of one half, leaving the
 * other half alone. */
#define XMM_LOAD_LOW(dst, addr)   recomp_xmm_load_half(&(dst), (addr), 0)
#define XMM_LOAD_HIGH(dst, addr)  recomp_xmm_load_half(&(dst), (addr), 1)
#define XMM_STORE_LOW(addr, src)  recomp_xmm_store_half((addr), (src), 0)
#define XMM_STORE_HIGH(addr, src) recomp_xmm_store_half((addr), (src), 1)

static inline void recomp_xmm_load_half(RecompXmm *dst, uint32_t addr,
                                        int high) {
    dst->u[high * 2]     = MEM32(addr);
    dst->u[high * 2 + 1] = MEM32(addr + 4);
}

static inline void recomp_xmm_store_half(uint32_t addr, RecompXmm src,
                                         int high) {
    MEM32(addr)     = src.u[high * 2];
    MEM32(addr + 4) = src.u[high * 2 + 1];
}

/** movlhps: dst high = src low. */
static inline RecompXmm XMM_MOVE_LOW_TO_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = a.q[0]; r.q[1] = b.q[0]; return r;
}

/** movhlps: dst low = src high. */
static inline RecompXmm XMM_MOVE_HIGH_TO_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = b.q[1]; r.q[1] = a.q[1]; return r;
}

/* -- packed arithmetic -- */

/* RCPSS/RCPPS and RSQRTSS/RSQRTPS as the Pentium III answers them.
 *
 * The CPU returns ~12-bit approximations, not 1/x and 1/sqrt(x), and titles
 * refine them with a Newton step, so the exact answer changes the last bits
 * of every result. Anything replayed from inputs drifts: PGR2's recorded
 * demos steered the cars into the barrier with exact maths. The host's own
 * rcpss/rsqrtss is no substitute (AMD's tables differ, e.g. on Zen
 * laptops and the Steam Deck).
 *
 * The answer depends only on the top 11 mantissa bits (RCP), or the top 10
 * and the exponent's parity (RSQRT). The tables hold the answer's mantissa
 * >> 10 for inputs in [1, 2) (RCP) and [1, 4) (RSQRT), both answers having
 * exponent 126; the functions match Intel for all 2^32 inputs (denormal
 * inputs and results as zero, NaN quieted).
 *
 * Tables and functions from AinslieSimons/XboxXBERecomp 42dff518
 * (runtime/cpu/sse_approx.h, MIT, (c) 2026 TGP482 and contributors),
 * rewritten from C++ to C. See NOTICE. */
static const uint16_t recomp_sse_rsqrt_table[2048] = {
    8188, 8180, 8172, 8164, 8156, 8148, 8140, 8132, 8124, 8116, 8108, 8100, 8092, 8086, 8078, 8070,
    8062, 8054, 8046, 8038, 8030, 8022, 8014, 8008, 8000, 7992, 7984, 7976, 7968, 7960, 7954, 7946,
    7938, 7930, 7922, 7916, 7908, 7900, 7892, 7884, 7878, 7870, 7862, 7854, 7848, 7840, 7832, 7824,
    7818, 7810, 7802, 7794, 7788, 7780, 7772, 7766, 7758, 7750, 7744, 7736, 7728, 7722, 7714, 7706,
    7700, 7692, 7684, 7678, 7670, 7662, 7656, 7648, 7642, 7634, 7626, 7620, 7612, 7606, 7598, 7590,
    7584, 7576, 7570, 7562, 7556, 7548, 7540, 7534, 7526, 7520, 7512, 7506, 7498, 7492, 7484, 7478,
    7470, 7464, 7456, 7450, 7442, 7436, 7428, 7422, 7414, 7408, 7402, 7394, 7388, 7380, 7374, 7366,
    7360, 7354, 7346, 7340, 7332, 7326, 7320, 7312, 7306, 7298, 7292, 7286, 7278, 7272, 7266, 7258,
    7252, 7244, 7238, 7232, 7224, 7218, 7212, 7204, 7198, 7192, 7186, 7178, 7172, 7166, 7158, 7152,
    7146, 7138, 7132, 7126, 7120, 7112, 7106, 7100, 7094, 7086, 7080, 7074, 7068, 7060, 7054, 7048,
    7042, 7036, 7028, 7022, 7016, 7010, 7004, 6996, 6990, 6984, 6978, 6972, 6966, 6958, 6952, 6946,
    6940, 6934, 6928, 6920, 6914, 6908, 6902, 6896, 6890, 6884, 6878, 6870, 6864, 6858, 6852, 6846,
    6840, 6834, 6828, 6822, 6816, 6810, 6802, 6796, 6790, 6784, 6778, 6772, 6766, 6760, 6754, 6748,
    6742, 6736, 6730, 6724, 6718, 6712, 6706, 6700, 6694, 6688, 6682, 6676, 6670, 6664, 6658, 6652,
    6646, 6640, 6634, 6628, 6622, 6616, 6610, 6604, 6598, 6592, 6586, 6582, 6576, 6570, 6564, 6558,
    6552, 6546, 6540, 6534, 6528, 6522, 6516, 6512, 6506, 6500, 6494, 6488, 6482, 6476, 6470, 6466,
    6460, 6454, 6448, 6442, 6436, 6430, 6426, 6420, 6414, 6408, 6402, 6396, 6392, 6386, 6380, 6374,
    6368, 6364, 6358, 6352, 6346, 6340, 6336, 6330, 6324, 6318, 6312, 6308, 6302, 6296, 6290, 6286,
    6280, 6274, 6268, 6264, 6258, 6252, 6246, 6242, 6236, 6230, 6224, 6220, 6214, 6208, 6204, 6198,
    6192, 6186, 6182, 6176, 6170, 6166, 6160, 6154, 6150, 6144, 6138, 6134, 6128, 6122, 6118, 6112,
    6106, 6102, 6096, 6090, 6086, 6080, 6074, 6070, 6064, 6058, 6054, 6048, 6044, 6038, 6032, 6028,
    6022, 6016, 6012, 6006, 6002, 5996, 5990, 5986, 5980, 5976, 5970, 5966, 5960, 5954, 5950, 5944,
    5940, 5934, 5930, 5924, 5918, 5914, 5908, 5904, 5898, 5894, 5888, 5884, 5878, 5874, 5868, 5862,
    5858, 5852, 5848, 5842, 5838, 5832, 5828, 5822, 5818, 5812, 5808, 5802, 5798, 5792, 5788, 5782,
    5778, 5772, 5768, 5762, 5758, 5754, 5748, 5744, 5738, 5734, 5728, 5724, 5718, 5714, 5708, 5704,
    5700, 5694, 5690, 5684, 5680, 5674, 5670, 5666, 5660, 5656, 5650, 5646, 5642, 5636, 5632, 5626,
    5622, 5618, 5612, 5608, 5602, 5598, 5594, 5588, 5584, 5578, 5574, 5570, 5564, 5560, 5556, 5550,
    5546, 5542, 5536, 5532, 5526, 5522, 5518, 5512, 5508, 5504, 5498, 5494, 5490, 5484, 5480, 5476,
    5470, 5466, 5462, 5456, 5452, 5448, 5444, 5438, 5434, 5430, 5424, 5420, 5416, 5410, 5406, 5402,
    5398, 5392, 5388, 5384, 5380, 5374, 5370, 5366, 5360, 5356, 5352, 5348, 5342, 5338, 5334, 5330,
    5324, 5320, 5316, 5312, 5306, 5302, 5298, 5294, 5290, 5284, 5280, 5276, 5272, 5266, 5262, 5258,
    5254, 5250, 5244, 5240, 5236, 5232, 5228, 5222, 5218, 5214, 5210, 5206, 5200, 5196, 5192, 5188,
    5184, 5178, 5174, 5170, 5166, 5162, 5158, 5152, 5148, 5144, 5140, 5136, 5132, 5128, 5122, 5118,
    5114, 5110, 5106, 5102, 5098, 5092, 5088, 5084, 5080, 5076, 5072, 5068, 5064, 5058, 5054, 5050,
    5046, 5042, 5038, 5034, 5030, 5026, 5020, 5016, 5012, 5008, 5004, 5000, 4996, 4992, 4988, 4984,
    4980, 4974, 4970, 4966, 4962, 4958, 4954, 4950, 4946, 4942, 4938, 4934, 4930, 4926, 4922, 4918,
    4914, 4910, 4904, 4900, 4896, 4892, 4888, 4884, 4880, 4876, 4872, 4868, 4864, 4860, 4856, 4852,
    4848, 4844, 4840, 4836, 4832, 4828, 4824, 4820, 4816, 4812, 4808, 4804, 4800, 4796, 4792, 4788,
    4784, 4780, 4776, 4772, 4768, 4764, 4760, 4756, 4752, 4748, 4744, 4740, 4736, 4732, 4728, 4724,
    4720, 4718, 4714, 4710, 4706, 4702, 4698, 4694, 4690, 4686, 4682, 4678, 4674, 4670, 4666, 4662,
    4658, 4654, 4652, 4648, 4644, 4640, 4636, 4632, 4628, 4624, 4620, 4616, 4612, 4608, 4606, 4602,
    4598, 4594, 4590, 4586, 4582, 4578, 4574, 4570, 4568, 4564, 4560, 4556, 4552, 4548, 4544, 4540,
    4536, 4534, 4530, 4526, 4522, 4518, 4514, 4510, 4508, 4504, 4500, 4496, 4492, 4488, 4484, 4482,
    4478, 4474, 4470, 4466, 4462, 4458, 4456, 4452, 4448, 4444, 4440, 4436, 4434, 4430, 4426, 4422,
    4418, 4414, 4412, 4408, 4404, 4400, 4396, 4394, 4390, 4386, 4382, 4378, 4376, 4372, 4368, 4364,
    4360, 4358, 4354, 4350, 4346, 4342, 4340, 4336, 4332, 4328, 4324, 4322, 4318, 4314, 4310, 4308,
    4304, 4300, 4296, 4292, 4290, 4286, 4282, 4278, 4276, 4272, 4268, 4264, 4262, 4258, 4254, 4250,
    4248, 4244, 4240, 4236, 4234, 4230, 4226, 4222, 4220, 4216, 4212, 4208, 4206, 4202, 4198, 4194,
    4192, 4188, 4184, 4182, 4178, 4174, 4170, 4168, 4164, 4160, 4158, 4154, 4150, 4146, 4144, 4140,
    4136, 4134, 4130, 4126, 4122, 4120, 4116, 4112, 4110, 4106, 4102, 4100, 4096, 4092, 4090, 4086,
    4082, 4078, 4076, 4072, 4068, 4066, 4062, 4058, 4056, 4052, 4048, 4046, 4042, 4038, 4036, 4032,
    4028, 4026, 4022, 4018, 4016, 4012, 4008, 4006, 4002, 4000, 3996, 3992, 3990, 3986, 3982, 3980,
    3976, 3972, 3970, 3966, 3964, 3960, 3956, 3954, 3950, 3946, 3944, 3940, 3936, 3934, 3930, 3928,
    3924, 3920, 3918, 3914, 3912, 3908, 3904, 3902, 3898, 3894, 3892, 3888, 3886, 3882, 3878, 3876,
    3872, 3870, 3866, 3862, 3860, 3856, 3854, 3850, 3848, 3844, 3840, 3838, 3834, 3832, 3828, 3824,
    3822, 3818, 3816, 3812, 3810, 3806, 3802, 3800, 3796, 3794, 3790, 3788, 3784, 3780, 3778, 3774,
    3772, 3768, 3766, 3762, 3760, 3756, 3752, 3750, 3746, 3744, 3740, 3738, 3734, 3732, 3728, 3726,
    3722, 3720, 3716, 3712, 3710, 3706, 3704, 3700, 3698, 3694, 3692, 3688, 3686, 3682, 3680, 3676,
    3674, 3670, 3668, 3664, 3662, 3658, 3654, 3652, 3648, 3646, 3642, 3640, 3636, 3634, 3630, 3628,
    3624, 3622, 3618, 3616, 3612, 3610, 3606, 3604, 3600, 3598, 3594, 3592, 3590, 3586, 3584, 3580,
    3578, 3574, 3572, 3568, 3566, 3562, 3560, 3556, 3554, 3550, 3548, 3544, 3542, 3538, 3536, 3532,
    3530, 3528, 3524, 3522, 3518, 3516, 3512, 3510, 3506, 3504, 3500, 3498, 3494, 3492, 3490, 3486,
    3484, 3480, 3478, 3474, 3472, 3468, 3466, 3464, 3460, 3458, 3454, 3452, 3448, 3446, 3444, 3440,
    3438, 3434, 3432, 3428, 3426, 3424, 3420, 3418, 3414, 3412, 3408, 3406, 3404, 3400, 3398, 3394,
    3390, 3384, 3380, 3374, 3368, 3362, 3356, 3352, 3346, 3340, 3334, 3328, 3324, 3318, 3312, 3306,
    3302, 3296, 3290, 3284, 3278, 3274, 3268, 3262, 3258, 3252, 3246, 3240, 3236, 3230, 3224, 3220,
    3214, 3208, 3202, 3198, 3192, 3186, 3182, 3176, 3170, 3166, 3160, 3154, 3150, 3144, 3138, 3134,
    3128, 3122, 3118, 3112, 3108, 3102, 3096, 3092, 3086, 3082, 3076, 3070, 3066, 3060, 3056, 3050,
    3044, 3040, 3034, 3030, 3024, 3020, 3014, 3008, 3004, 2998, 2994, 2988, 2984, 2978, 2974, 2968,
    2964, 2958, 2952, 2948, 2942, 2938, 2932, 2928, 2922, 2918, 2912, 2908, 2902, 2898, 2894, 2888,
    2884, 2878, 2874, 2868, 2864, 2858, 2854, 2848, 2844, 2838, 2834, 2830, 2824, 2820, 2814, 2810,
    2804, 2800, 2796, 2790, 2786, 2780, 2776, 2772, 2766, 2762, 2756, 2752, 2748, 2742, 2738, 2734,
    2728, 2724, 2718, 2714, 2710, 2704, 2700, 2696, 2690, 2686, 2682, 2676, 2672, 2668, 2662, 2658,
    2654, 2648, 2644, 2640, 2634, 2630, 2626, 2620, 2616, 2612, 2608, 2602, 2598, 2594, 2588, 2584,
    2580, 2576, 2570, 2566, 2562, 2558, 2552, 2548, 2544, 2540, 2534, 2530, 2526, 2522, 2516, 2512,
    2508, 2504, 2498, 2494, 2490, 2486, 2482, 2476, 2472, 2468, 2464, 2460, 2454, 2450, 2446, 2442,
    2438, 2432, 2428, 2424, 2420, 2416, 2412, 2406, 2402, 2398, 2394, 2390, 2386, 2380, 2376, 2372,
    2368, 2364, 2360, 2356, 2350, 2346, 2342, 2338, 2334, 2330, 2326, 2322, 2316, 2312, 2308, 2304,
    2300, 2296, 2292, 2288, 2284, 2280, 2274, 2270, 2266, 2262, 2258, 2254, 2250, 2246, 2242, 2238,
    2234, 2230, 2226, 2222, 2218, 2212, 2208, 2204, 2200, 2196, 2192, 2188, 2184, 2180, 2176, 2172,
    2168, 2164, 2160, 2156, 2152, 2148, 2144, 2140, 2136, 2132, 2128, 2124, 2120, 2116, 2112, 2108,
    2104, 2100, 2096, 2092, 2088, 2084, 2080, 2076, 2072, 2068, 2064, 2060, 2056, 2052, 2048, 2044,
    2042, 2038, 2034, 2030, 2026, 2022, 2018, 2014, 2010, 2006, 2002, 1998, 1994, 1990, 1986, 1984,
    1980, 1976, 1972, 1968, 1964, 1960, 1956, 1952, 1948, 1944, 1942, 1938, 1934, 1930, 1926, 1922,
    1918, 1914, 1912, 1908, 1904, 1900, 1896, 1892, 1888, 1884, 1882, 1878, 1874, 1870, 1866, 1862,
    1858, 1856, 1852, 1848, 1844, 1840, 1836, 1834, 1830, 1826, 1822, 1818, 1814, 1812, 1808, 1804,
    1800, 1796, 1794, 1790, 1786, 1782, 1778, 1776, 1772, 1768, 1764, 1760, 1758, 1754, 1750, 1746,
    1742, 1740, 1736, 1732, 1728, 1724, 1722, 1718, 1714, 1710, 1708, 1704, 1700, 1696, 1694, 1690,
    1686, 1682, 1680, 1676, 1672, 1668, 1666, 1662, 1658, 1654, 1652, 1648, 1644, 1640, 1638, 1634,
    1630, 1628, 1624, 1620, 1616, 1614, 1610, 1606, 1604, 1600, 1596, 1592, 1590, 1586, 1582, 1580,
    1576, 1572, 1570, 1566, 1562, 1558, 1556, 1552, 1548, 1546, 1542, 1538, 1536, 1532, 1528, 1526,
    1522, 1518, 1516, 1512, 1508, 1506, 1502, 1498, 1496, 1492, 1488, 1486, 1482, 1478, 1476, 1472,
    1470, 1466, 1462, 1460, 1456, 1452, 1450, 1446, 1442, 1440, 1436, 1434, 1430, 1426, 1424, 1420,
    1418, 1414, 1410, 1408, 1404, 1400, 1398, 1394, 1392, 1388, 1384, 1382, 1378, 1376, 1372, 1368,
    1366, 1362, 1360, 1356, 1354, 1350, 1346, 1344, 1340, 1338, 1334, 1332, 1328, 1324, 1322, 1318,
    1316, 1312, 1310, 1306, 1302, 1300, 1296, 1294, 1290, 1288, 1284, 1282, 1278, 1276, 1272, 1268,
    1266, 1262, 1260, 1256, 1254, 1250, 1248, 1244, 1242, 1238, 1236, 1232, 1230, 1226, 1222, 1220,
    1216, 1214, 1210, 1208, 1204, 1202, 1198, 1196, 1192, 1190, 1186, 1184, 1180, 1178, 1174, 1172,
    1168, 1166, 1162, 1160, 1156, 1154, 1150, 1148, 1146, 1142, 1140, 1136, 1134, 1130, 1128, 1124,
    1122, 1118, 1116, 1112, 1110, 1106, 1104, 1100, 1098, 1096, 1092, 1090, 1086, 1084, 1080, 1078,
    1074, 1072, 1068, 1066, 1064, 1060, 1058, 1054, 1052, 1048, 1046, 1044, 1040, 1038, 1034, 1032,
    1028, 1026, 1024, 1020, 1018, 1014, 1012, 1008, 1006, 1004, 1000, 998, 994, 992, 990, 986,
    984, 980, 978, 976, 972, 970, 966, 964, 962, 958, 956, 952, 950, 948, 944, 942,
    938, 936, 934, 930, 928, 926, 922, 920, 916, 914, 912, 908, 906, 904, 900, 898,
    894, 892, 890, 886, 884, 882, 878, 876, 874, 870, 868, 864, 862, 860, 856, 854,
    852, 848, 846, 844, 840, 838, 836, 832, 830, 828, 824, 822, 820, 816, 814, 812,
    808, 806, 804, 800, 798, 796, 792, 790, 788, 784, 782, 780, 778, 774, 772, 770,
    766, 764, 762, 758, 756, 754, 750, 748, 746, 744, 740, 738, 736, 732, 730, 728,
    726, 722, 720, 718, 714, 712, 710, 708, 704, 702, 700, 696, 694, 692, 690, 686,
    684, 682, 678, 676, 674, 672, 668, 666, 664, 662, 658, 656, 654, 652, 648, 646,
    644, 642, 638, 636, 634, 632, 628, 626, 624, 622, 618, 616, 614, 612, 608, 606,
    604, 602, 598, 596, 594, 592, 588, 586, 584, 582, 580, 576, 574, 572, 570, 566,
    564, 562, 560, 558, 554, 552, 550, 548, 544, 542, 540, 538, 536, 532, 530, 528,
    526, 524, 520, 518, 516, 514, 512, 508, 506, 504, 502, 500, 496, 494, 492, 490,
    488, 484, 482, 480, 478, 476, 474, 470, 468, 466, 464, 462, 458, 456, 454, 452,
    450, 448, 444, 442, 440, 438, 436, 434, 430, 428, 426, 424, 422, 420, 416, 414,
    412, 410, 408, 406, 402, 400, 398, 396, 394, 392, 390, 386, 384, 382, 380, 378,
    376, 374, 370, 368, 366, 364, 362, 360, 358, 354, 352, 350, 348, 346, 344, 342,
    338, 336, 334, 332, 330, 328, 326, 324, 320, 318, 316, 314, 312, 310, 308, 306,
    304, 300, 298, 296, 294, 292, 290, 288, 286, 284, 280, 278, 276, 274, 272, 270,
    268, 266, 264, 260, 258, 256, 254, 252, 250, 248, 246, 244, 242, 240, 236, 234,
    232, 230, 228, 226, 224, 222, 220, 218, 216, 214, 210, 208, 206, 204, 202, 200,
    198, 196, 194, 192, 190, 188, 186, 182, 180, 178, 176, 174, 172, 170, 168, 166,
    164, 162, 160, 158, 156, 154, 152, 148, 146, 144, 142, 140, 138, 136, 134, 132,
    130, 128, 126, 124, 122, 120, 118, 116, 114, 112, 110, 108, 104, 102, 100, 98,
    96, 94, 92, 90, 88, 86, 84, 82, 80, 78, 76, 74, 72, 70, 68, 66,
    64, 62, 60, 58, 56, 54, 52, 50, 48, 46, 44, 42, 40, 38, 36, 34,
    32, 30, 28, 26, 24, 22, 20, 18, 16, 14, 12, 10, 8, 6, 4, 2,
};
static const uint16_t recomp_sse_rcp_table[2048] = {
    8188, 8180, 8172, 8164, 8156, 8148, 8140, 8132, 8124, 8116, 8108, 8100, 8092, 8084, 8076, 8068,
    8062, 8054, 8046, 8038, 8030, 8022, 8014, 8006, 7998, 7990, 7982, 7974, 7968, 7960, 7952, 7944,
    7936, 7928, 7920, 7912, 7906, 7898, 7890, 7882, 7874, 7866, 7858, 7852, 7844, 7836, 7828, 7820,
    7812, 7806, 7798, 7790, 7782, 7774, 7768, 7760, 7752, 7744, 7736, 7730, 7722, 7714, 7706, 7700,
    7692, 7684, 7676, 7670, 7662, 7654, 7646, 7640, 7632, 7624, 7616, 7610, 7602, 7594, 7588, 7580,
    7572, 7564, 7558, 7550, 7542, 7536, 7528, 7520, 7514, 7506, 7498, 7492, 7484, 7476, 7470, 7462,
    7454, 7448, 7440, 7432, 7426, 7418, 7412, 7404, 7396, 7390, 7382, 7374, 7368, 7360, 7354, 7346,
    7338, 7332, 7324, 7318, 7310, 7304, 7296, 7288, 7282, 7274, 7268, 7260, 7254, 7246, 7238, 7232,
    7224, 7218, 7210, 7204, 7196, 7190, 7182, 7176, 7168, 7162, 7154, 7148, 7140, 7134, 7126, 7120,
    7112, 7106, 7098, 7092, 7084, 7078, 7070, 7064, 7056, 7050, 7042, 7036, 7028, 7022, 7016, 7008,
    7002, 6994, 6988, 6980, 6974, 6966, 6960, 6954, 6946, 6940, 6932, 6926, 6920, 6912, 6906, 6898,
    6892, 6886, 6878, 6872, 6864, 6858, 6852, 6844, 6838, 6832, 6824, 6818, 6812, 6804, 6798, 6792,
    6784, 6778, 6770, 6764, 6758, 6750, 6744, 6738, 6732, 6724, 6718, 6712, 6704, 6698, 6692, 6684,
    6678, 6672, 6664, 6658, 6652, 6646, 6638, 6632, 6626, 6620, 6612, 6606, 6600, 6592, 6586, 6580,
    6574, 6566, 6560, 6554, 6548, 6542, 6534, 6528, 6522, 6516, 6508, 6502, 6496, 6490, 6484, 6476,
    6470, 6464, 6458, 6450, 6444, 6438, 6432, 6426, 6420, 6412, 6406, 6400, 6394, 6388, 6382, 6374,
    6368, 6362, 6356, 6350, 6344, 6336, 6330, 6324, 6318, 6312, 6306, 6300, 6292, 6286, 6280, 6274,
    6268, 6262, 6256, 6250, 6244, 6236, 6230, 6224, 6218, 6212, 6206, 6200, 6194, 6188, 6182, 6176,
    6168, 6162, 6156, 6150, 6144, 6138, 6132, 6126, 6120, 6114, 6108, 6102, 6096, 6090, 6084, 6078,
    6072, 6066, 6060, 6054, 6048, 6042, 6036, 6028, 6022, 6016, 6010, 6004, 5998, 5992, 5986, 5980,
    5974, 5968, 5964, 5958, 5952, 5946, 5940, 5934, 5928, 5922, 5916, 5910, 5904, 5898, 5892, 5886,
    5880, 5874, 5868, 5862, 5856, 5850, 5844, 5838, 5832, 5826, 5822, 5816, 5810, 5804, 5798, 5792,
    5786, 5780, 5774, 5768, 5762, 5758, 5752, 5746, 5740, 5734, 5728, 5722, 5716, 5710, 5706, 5700,
    5694, 5688, 5682, 5676, 5670, 5664, 5660, 5654, 5648, 5642, 5636, 5630, 5624, 5620, 5614, 5608,
    5602, 5596, 5590, 5586, 5580, 5574, 5568, 5562, 5556, 5552, 5546, 5540, 5534, 5528, 5524, 5518,
    5512, 5506, 5500, 5496, 5490, 5484, 5478, 5474, 5468, 5462, 5456, 5450, 5446, 5440, 5434, 5428,
    5424, 5418, 5412, 5406, 5402, 5396, 5390, 5384, 5380, 5374, 5368, 5362, 5358, 5352, 5346, 5340,
    5336, 5330, 5324, 5318, 5314, 5308, 5302, 5298, 5292, 5286, 5280, 5276, 5270, 5264, 5260, 5254,
    5248, 5244, 5238, 5232, 5228, 5222, 5216, 5212, 5206, 5200, 5194, 5190, 5184, 5178, 5174, 5168,
    5162, 5158, 5152, 5148, 5142, 5136, 5132, 5126, 5120, 5116, 5110, 5104, 5100, 5094, 5088, 5084,
    5078, 5074, 5068, 5062, 5058, 5052, 5048, 5042, 5036, 5032, 5026, 5022, 5016, 5010, 5006, 5000,
    4996, 4990, 4984, 4980, 4974, 4970, 4964, 4958, 4954, 4948, 4944, 4938, 4934, 4928, 4922, 4918,
    4912, 4908, 4902, 4898, 4892, 4888, 4882, 4876, 4872, 4866, 4862, 4856, 4852, 4846, 4842, 4836,
    4832, 4826, 4822, 4816, 4812, 4806, 4802, 4796, 4790, 4786, 4780, 4776, 4770, 4766, 4760, 4756,
    4750, 4746, 4740, 4736, 4730, 4726, 4722, 4716, 4712, 4706, 4702, 4696, 4692, 4686, 4682, 4676,
    4672, 4666, 4662, 4656, 4652, 4646, 4642, 4638, 4632, 4628, 4622, 4618, 4612, 4608, 4602, 4598,
    4594, 4588, 4584, 4578, 4574, 4568, 4564, 4560, 4554, 4550, 4544, 4540, 4534, 4530, 4526, 4520,
    4516, 4510, 4506, 4502, 4496, 4492, 4486, 4482, 4478, 4472, 4468, 4462, 4458, 4454, 4448, 4444,
    4440, 4434, 4430, 4424, 4420, 4416, 4410, 4406, 4402, 4396, 4392, 4386, 4382, 4378, 4372, 4368,
    4364, 4358, 4354, 4350, 4344, 4340, 4336, 4330, 4326, 4322, 4316, 4312, 4308, 4302, 4298, 4294,
    4288, 4284, 4280, 4274, 4270, 4266, 4260, 4256, 4252, 4248, 4242, 4238, 4234, 4228, 4224, 4220,
    4214, 4210, 4206, 4202, 4196, 4192, 4188, 4182, 4178, 4174, 4170, 4164, 4160, 4156, 4150, 4146,
    4142, 4138, 4132, 4128, 4124, 4120, 4114, 4110, 4106, 4102, 4096, 4092, 4088, 4084, 4078, 4074,
    4070, 4066, 4060, 4056, 4052, 4048, 4042, 4038, 4034, 4030, 4026, 4020, 4016, 4012, 4008, 4002,
    3998, 3994, 3990, 3986, 3980, 3976, 3972, 3968, 3964, 3958, 3954, 3950, 3946, 3942, 3936, 3932,
    3928, 3924, 3920, 3914, 3910, 3906, 3902, 3898, 3894, 3888, 3884, 3880, 3876, 3872, 3868, 3862,
    3858, 3854, 3850, 3846, 3842, 3836, 3832, 3828, 3824, 3820, 3816, 3812, 3806, 3802, 3798, 3794,
    3790, 3786, 3782, 3776, 3772, 3768, 3764, 3760, 3756, 3752, 3746, 3742, 3738, 3734, 3730, 3726,
    3722, 3718, 3714, 3708, 3704, 3700, 3696, 3692, 3688, 3684, 3680, 3676, 3670, 3666, 3662, 3658,
    3654, 3650, 3646, 3642, 3638, 3634, 3630, 3626, 3620, 3616, 3612, 3608, 3604, 3600, 3596, 3592,
    3588, 3584, 3580, 3576, 3572, 3568, 3562, 3558, 3554, 3550, 3546, 3542, 3538, 3534, 3530, 3526,
    3522, 3518, 3514, 3510, 3506, 3502, 3498, 3494, 3490, 3486, 3482, 3478, 3474, 3468, 3464, 3460,
    3456, 3452, 3448, 3444, 3440, 3436, 3432, 3428, 3424, 3420, 3416, 3412, 3408, 3404, 3400, 3396,
    3392, 3388, 3384, 3380, 3376, 3372, 3368, 3364, 3360, 3356, 3352, 3348, 3344, 3340, 3336, 3332,
    3328, 3324, 3320, 3316, 3314, 3310, 3306, 3302, 3298, 3294, 3290, 3286, 3282, 3278, 3274, 3270,
    3266, 3262, 3258, 3254, 3250, 3246, 3242, 3238, 3234, 3230, 3226, 3224, 3220, 3216, 3212, 3208,
    3204, 3200, 3196, 3192, 3188, 3184, 3180, 3176, 3172, 3168, 3166, 3162, 3158, 3154, 3150, 3146,
    3142, 3138, 3134, 3130, 3126, 3122, 3120, 3116, 3112, 3108, 3104, 3100, 3096, 3092, 3088, 3084,
    3082, 3078, 3074, 3070, 3066, 3062, 3058, 3054, 3050, 3048, 3044, 3040, 3036, 3032, 3028, 3024,
    3020, 3018, 3014, 3010, 3006, 3002, 2998, 2994, 2990, 2988, 2984, 2980, 2976, 2972, 2968, 2964,
    2962, 2958, 2954, 2950, 2946, 2942, 2940, 2936, 2932, 2928, 2924, 2920, 2916, 2914, 2910, 2906,
    2902, 2898, 2894, 2892, 2888, 2884, 2880, 2876, 2872, 2870, 2866, 2862, 2858, 2854, 2852, 2848,
    2844, 2840, 2836, 2832, 2830, 2826, 2822, 2818, 2814, 2812, 2808, 2804, 2800, 2796, 2794, 2790,
    2786, 2782, 2778, 2776, 2772, 2768, 2764, 2760, 2758, 2754, 2750, 2746, 2744, 2740, 2736, 2732,
    2728, 2726, 2722, 2718, 2714, 2712, 2708, 2704, 2700, 2696, 2694, 2690, 2686, 2682, 2680, 2676,
    2672, 2668, 2666, 2662, 2658, 2654, 2652, 2648, 2644, 2640, 2638, 2634, 2630, 2626, 2624, 2620,
    2616, 2612, 2610, 2606, 2602, 2598, 2596, 2592, 2588, 2586, 2582, 2578, 2574, 2572, 2568, 2564,
    2560, 2558, 2554, 2550, 2548, 2544, 2540, 2536, 2534, 2530, 2526, 2524, 2520, 2516, 2512, 2510,
    2506, 2502, 2500, 2496, 2492, 2490, 2486, 2482, 2478, 2476, 2472, 2468, 2466, 2462, 2458, 2456,
    2452, 2448, 2446, 2442, 2438, 2434, 2432, 2428, 2424, 2422, 2418, 2414, 2412, 2408, 2404, 2402,
    2398, 2394, 2392, 2388, 2384, 2382, 2378, 2374, 2372, 2368, 2364, 2362, 2358, 2354, 2352, 2348,
    2344, 2342, 2338, 2334, 2332, 2328, 2324, 2322, 2318, 2316, 2312, 2308, 2306, 2302, 2298, 2296,
    2292, 2288, 2286, 2282, 2280, 2276, 2272, 2270, 2266, 2262, 2260, 2256, 2252, 2250, 2246, 2244,
    2240, 2236, 2234, 2230, 2228, 2224, 2220, 2218, 2214, 2210, 2208, 2204, 2202, 2198, 2194, 2192,
    2188, 2186, 2182, 2178, 2176, 2172, 2170, 2166, 2162, 2160, 2156, 2154, 2150, 2146, 2144, 2140,
    2138, 2134, 2130, 2128, 2124, 2122, 2118, 2114, 2112, 2108, 2106, 2102, 2100, 2096, 2092, 2090,
    2086, 2084, 2080, 2078, 2074, 2070, 2068, 2064, 2062, 2058, 2056, 2052, 2048, 2046, 2042, 2040,
    2036, 2034, 2030, 2028, 2024, 2020, 2018, 2014, 2012, 2008, 2006, 2002, 2000, 1996, 1992, 1990,
    1986, 1984, 1980, 1978, 1974, 1972, 1968, 1966, 1962, 1960, 1956, 1952, 1950, 1946, 1944, 1940,
    1938, 1934, 1932, 1928, 1926, 1922, 1920, 1916, 1914, 1910, 1908, 1904, 1902, 1898, 1896, 1892,
    1888, 1886, 1882, 1880, 1876, 1874, 1870, 1868, 1864, 1862, 1858, 1856, 1852, 1850, 1846, 1844,
    1840, 1838, 1834, 1832, 1828, 1826, 1822, 1820, 1816, 1814, 1810, 1808, 1804, 1802, 1798, 1796,
    1792, 1790, 1788, 1784, 1782, 1778, 1776, 1772, 1770, 1766, 1764, 1760, 1758, 1754, 1752, 1748,
    1746, 1742, 1740, 1736, 1734, 1730, 1728, 1726, 1722, 1720, 1716, 1714, 1710, 1708, 1704, 1702,
    1698, 1696, 1692, 1690, 1688, 1684, 1682, 1678, 1676, 1672, 1670, 1666, 1664, 1662, 1658, 1656,
    1652, 1650, 1646, 1644, 1640, 1638, 1636, 1632, 1630, 1626, 1624, 1620, 1618, 1614, 1612, 1610,
    1606, 1604, 1600, 1598, 1594, 1592, 1590, 1586, 1584, 1580, 1578, 1574, 1572, 1570, 1566, 1564,
    1560, 1558, 1556, 1552, 1550, 1546, 1544, 1540, 1538, 1536, 1532, 1530, 1526, 1524, 1522, 1518,
    1516, 1512, 1510, 1508, 1504, 1502, 1498, 1496, 1494, 1490, 1488, 1484, 1482, 1480, 1476, 1474,
    1470, 1468, 1466, 1462, 1460, 1458, 1454, 1452, 1448, 1446, 1444, 1440, 1438, 1434, 1432, 1430,
    1426, 1424, 1422, 1418, 1416, 1412, 1410, 1408, 1404, 1402, 1400, 1396, 1394, 1390, 1388, 1386,
    1382, 1380, 1378, 1374, 1372, 1370, 1366, 1364, 1360, 1358, 1356, 1352, 1350, 1348, 1344, 1342,
    1340, 1336, 1334, 1332, 1328, 1326, 1322, 1320, 1318, 1314, 1312, 1310, 1306, 1304, 1302, 1298,
    1296, 1294, 1290, 1288, 1286, 1282, 1280, 1278, 1274, 1272, 1270, 1266, 1264, 1262, 1258, 1256,
    1254, 1250, 1248, 1246, 1242, 1240, 1238, 1234, 1232, 1230, 1226, 1224, 1222, 1218, 1216, 1214,
    1210, 1208, 1206, 1204, 1200, 1198, 1196, 1192, 1190, 1188, 1184, 1182, 1180, 1176, 1174, 1172,
    1168, 1166, 1164, 1162, 1158, 1156, 1154, 1150, 1148, 1146, 1142, 1140, 1138, 1136, 1132, 1130,
    1128, 1124, 1122, 1120, 1118, 1114, 1112, 1110, 1106, 1104, 1102, 1098, 1096, 1094, 1092, 1088,
    1086, 1084, 1082, 1078, 1076, 1074, 1070, 1068, 1066, 1064, 1060, 1058, 1056, 1052, 1050, 1048,
    1046, 1042, 1040, 1038, 1036, 1032, 1030, 1028, 1024, 1022, 1020, 1018, 1014, 1012, 1010, 1008,
    1004, 1002, 1000, 998, 994, 992, 990, 988, 984, 982, 980, 978, 974, 972, 970, 968,
    964, 962, 960, 958, 954, 952, 950, 948, 944, 942, 940, 938, 934, 932, 930, 928,
    924, 922, 920, 918, 914, 912, 910, 908, 906, 902, 900, 898, 896, 892, 890, 888,
    886, 882, 880, 878, 876, 874, 870, 868, 866, 864, 860, 858, 856, 854, 852, 848,
    846, 844, 842, 838, 836, 834, 832, 830, 826, 824, 822, 820, 818, 814, 812, 810,
    808, 806, 802, 800, 798, 796, 792, 790, 788, 786, 784, 780, 778, 776, 774, 772,
    768, 766, 764, 762, 760, 758, 754, 752, 750, 748, 746, 742, 740, 738, 736, 734,
    730, 728, 726, 724, 722, 720, 716, 714, 712, 710, 708, 704, 702, 700, 698, 696,
    694, 690, 688, 686, 684, 682, 678, 676, 674, 672, 670, 668, 664, 662, 660, 658,
    656, 654, 650, 648, 646, 644, 642, 640, 636, 634, 632, 630, 628, 626, 624, 620,
    618, 616, 614, 612, 610, 606, 604, 602, 600, 598, 596, 594, 590, 588, 586, 584,
    582, 580, 576, 574, 572, 570, 568, 566, 564, 560, 558, 556, 554, 552, 550, 548,
    544, 542, 540, 538, 536, 534, 532, 530, 526, 524, 522, 520, 518, 516, 514, 512,
    508, 506, 504, 502, 500, 498, 496, 492, 490, 488, 486, 484, 482, 480, 478, 476,
    472, 470, 468, 466, 464, 462, 460, 458, 454, 452, 450, 448, 446, 444, 442, 440,
    438, 434, 432, 430, 428, 426, 424, 422, 420, 418, 416, 412, 410, 408, 406, 404,
    402, 400, 398, 396, 392, 390, 388, 386, 384, 382, 380, 378, 376, 374, 372, 368,
    366, 364, 362, 360, 358, 356, 354, 352, 350, 348, 344, 342, 340, 338, 336, 334,
    332, 330, 328, 326, 324, 322, 318, 316, 314, 312, 310, 308, 306, 304, 302, 300,
    298, 296, 294, 290, 288, 286, 284, 282, 280, 278, 276, 274, 272, 270, 268, 266,
    264, 262, 258, 256, 254, 252, 250, 248, 246, 244, 242, 240, 238, 236, 234, 232,
    230, 228, 226, 222, 220, 218, 216, 214, 212, 210, 208, 206, 204, 202, 200, 198,
    196, 194, 192, 190, 188, 186, 182, 180, 178, 176, 174, 172, 170, 168, 166, 164,
    162, 160, 158, 156, 154, 152, 150, 148, 146, 144, 142, 140, 138, 136, 134, 132,
    128, 126, 124, 122, 120, 118, 116, 114, 112, 110, 108, 106, 104, 102, 100, 98,
    96, 94, 92, 90, 88, 86, 84, 82, 80, 78, 76, 74, 72, 70, 68, 66,
    64, 62, 60, 58, 56, 54, 52, 50, 48, 46, 44, 42, 40, 38, 36, 34,
    32, 30, 28, 26, 24, 22, 20, 18, 16, 14, 12, 10, 8, 6, 4, 2,
};

static inline uint32_t recomp_sse_rsqrt_bits(uint32_t u) {
    uint32_t ex = (u >> 23) & 0xFFu, s = u & 0x80000000u;
    int e, p, k;
    if (ex == 0) return s | 0x7F800000u;           /* zero or denormal: inf of its sign */
    if (ex == 0xFF) {
        if (u & 0x7FFFFFu) return u | 0x400000u;   /* NaN, quieted */
        return s ? 0xFFC00000u : 0u;               /* +inf 0, -inf the default NaN */
    }
    if (s) return 0xFFC00000u;
    e = (int)ex - 127; p = e & 1; k = (e - p) / 2;
    return (uint32_t)(126 - k) << 23
         | (uint32_t)recomp_sse_rsqrt_table[p * 1024 + ((u >> 13) & 1023u)] << 10;
}

static inline uint32_t recomp_sse_rcp_bits(uint32_t u) {
    uint32_t ex = (u >> 23) & 0xFFu, s = u & 0x80000000u;
    int re;
    if (ex == 0) return s | 0x7F800000u;
    if (ex == 0xFF) return (u & 0x7FFFFFu) ? (u | 0x400000u) : s;
    re = 126 - ((int)ex - 127);
    if (re <= 0) return s;                          /* the answer would be denormal: zero */
    return s | (uint32_t)re << 23
         | (uint32_t)recomp_sse_rcp_table[(u >> 12) & 2047u] << 10;
}

static inline float recomp_sse_rsqrt(float v) {
    union { float f; uint32_t u; } x; x.f = v; x.u = recomp_sse_rsqrt_bits(x.u); return x.f;
}

static inline float recomp_sse_rcp(float v) {
    union { float f; uint32_t u; } x; x.f = v; x.u = recomp_sse_rcp_bits(x.u); return x.f;
}

#define RECOMP_XMM_LANEWISE(name, expr)                                   \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.f[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_LANEWISE(XMM_ADD, a.f[i] + b.f[i])
RECOMP_XMM_LANEWISE(XMM_SUB, a.f[i] - b.f[i])
RECOMP_XMM_LANEWISE(XMM_MUL, a.f[i] * b.f[i])
RECOMP_XMM_LANEWISE(XMM_DIV, a.f[i] / b.f[i])
/* MINPS/MAXPS return the second operand when the lanes are unordered or
 * equal -- that is the hardware's tie-break, not a C fmin/fmax. */
RECOMP_XMM_LANEWISE(XMM_MIN, (a.f[i] < b.f[i]) ? a.f[i] : b.f[i])
RECOMP_XMM_LANEWISE(XMM_MAX, (a.f[i] > b.f[i]) ? a.f[i] : b.f[i])


#define RECOMP_XMM_LANEWISE_PD(name, expr)                                \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 2; ++i) { (void)a; (void)b; r.d[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_LANEWISE_PD(XMM_ADD_PD, a.d[i] + b.d[i])
RECOMP_XMM_LANEWISE_PD(XMM_SUB_PD, a.d[i] - b.d[i])
RECOMP_XMM_LANEWISE_PD(XMM_MUL_PD, a.d[i] * b.d[i])
RECOMP_XMM_LANEWISE_PD(XMM_DIV_PD, a.d[i] / b.d[i])
/* MINPD/MAXPD return the second operand when the lanes are unordered or
 * equal, exactly like MINPS/MAXPS. */
RECOMP_XMM_LANEWISE_PD(XMM_MIN_PD, (a.d[i] < b.d[i]) ? a.d[i] : b.d[i])
RECOMP_XMM_LANEWISE_PD(XMM_MAX_PD, (a.d[i] > b.d[i]) ? a.d[i] : b.d[i])
RECOMP_XMM_LANEWISE_PD(XMM_SQRT_PD, sqrt(b.d[i]))

#define RECOMP_XMM_BITWISE(name, expr)                                    \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.u[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_BITWISE(XMM_AND,  a.u[i] & b.u[i])
RECOMP_XMM_BITWISE(XMM_OR,   a.u[i] | b.u[i])
RECOMP_XMM_BITWISE(XMM_XOR,  a.u[i] ^ b.u[i])
/* ANDNPS is ~dst & src, not dst & ~src. */
RECOMP_XMM_BITWISE(XMM_ANDN, (~a.u[i]) & b.u[i])
/* PCMPGTD: signed dword greater-than, dst = (dst > src). */
RECOMP_XMM_BITWISE(XMM_PCMPGTD, ((int32_t)a.u[i] > (int32_t)b.u[i]) ? 0xFFFFFFFFu : 0u)

/* Compares produce an all-ones or all-zero mask per lane. EQ/LT/LE are
 * the ordered forms (false when either lane is NaN); NEQ is the
 * unordered form, so it is true when a lane is NaN. */
RECOMP_XMM_BITWISE(XMM_CMP_EQ,  (a.f[i] == b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LT,  (a.f[i] <  b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LE,  (a.f[i] <= b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_NEQ, (a.f[i] == b.f[i]) ? 0u : 0xFFFFFFFFu)

/* The full SSE compare predicate set, by CMPPS/CMPSS immediate:
 * 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. The N forms are
 * the negations, so they are true when either side is NaN. */
static inline int recomp_cmp_pred(float a, float b, int p) {
    switch (p & 7) {
    case 0:  return a == b;
    case 1:  return a < b;
    case 2:  return a <= b;
    case 3:  return a != a || b != b;
    case 4:  return !(a == b);
    case 5:  return !(a < b);
    case 6:  return !(a <= b);
    default: return !(a != a || b != b);
    }
}
static inline RecompXmm XMM_CMP_PRED(RecompXmm a, RecompXmm b, int p) {
    RecompXmm r; int i;
    for (i = 0; i < 4; ++i)
        r.u[i] = recomp_cmp_pred(a.f[i], b.f[i], p) ? 0xFFFFFFFFu : 0u;
    return r;
}

static inline int recomp_cmp_pred_double(double a, double b, int p) {
    switch (p & 7) {
    case 0:  return a == b;
    case 1:  return a < b;
    case 2:  return a <= b;
    case 3:  return a != a || b != b;
    case 4:  return !(a == b);
    case 5:  return !(a < b);
    case 6:  return !(a <= b);
    default: return !(a != a || b != b);
    }
}

static inline RecompXmm XMM_CMP_PRED_PD(RecompXmm a, RecompXmm b, int p) {
    RecompXmm r; int i;
    for (i = 0; i < 2; ++i)
        r.q[i] = recomp_cmp_pred_double(a.d[i], b.d[i], p) ? -1LL : 0LL;
    return r;
}

/* Packed unary ops; the first argument is unused, as for the binary forms. */
RECOMP_XMM_LANEWISE(XMM_SQRT,  sqrtf(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RSQRT, recomp_sse_rsqrt(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RCP,   recomp_sse_rcp(b.f[i]))

/** movmskps: the four lane sign bits, packed into the low nibble. */
static inline uint32_t XMM_MOVEMASK(RecompXmm a) {
    return ((a.u[0] >> 31) & 1u) | (((a.u[1] >> 31) & 1u) << 1)
         | (((a.u[2] >> 31) & 1u) << 2) | (((a.u[3] >> 31) & 1u) << 3);
}

/** movmskpd: the two lane sign bits, packed into the low two bits. */
static inline uint32_t XMM_MOVEMASK_PD(RecompXmm a) {
    return ((a.u[1] >> 31) & 1u) | (((a.u[3] >> 31) & 1u) << 1);
}

/** shufps: lanes 0-1 selected out of `a`, lanes 2-3 out of `b`. */
static inline RecompXmm XMM_SHUFFLE(RecompXmm a, RecompXmm b, uint32_t imm) {
    RecompXmm r;
    r.u[0] = a.u[(imm >> 0) & 3u]; r.u[1] = a.u[(imm >> 2) & 3u];
    r.u[2] = b.u[(imm >> 4) & 3u]; r.u[3] = b.u[(imm >> 6) & 3u];
    return r;
}

/** shufpd: low double selected out of `a`, high out of `b`. */
static inline RecompXmm XMM_SHUFFLE_PD(RecompXmm a, RecompXmm b, uint32_t imm) {
    RecompXmm r;
    r.q[0] = a.q[imm & 1u]; r.q[1] = b.q[(imm >> 1) & 1u];
    return r;
}

/** unpcklps / unpckhps: interleave the low or high halves. */
static inline RecompXmm XMM_UNPACK_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[0]; r.u[1] = b.u[0]; r.u[2] = a.u[1]; r.u[3] = b.u[1];
    return r;
}

static inline RecompXmm XMM_UNPACK_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[2]; r.u[1] = b.u[2]; r.u[2] = a.u[3]; r.u[3] = b.u[3];
    return r;
}

static inline RecompXmm XMM_UNPACK_LOW_PD(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = a.q[0]; r.q[1] = b.q[0]; return r;
}

static inline RecompXmm XMM_UNPACK_HIGH_PD(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = a.q[1]; r.q[1] = b.q[1]; return r;
}

/* ================================================================
 * Flag computation helpers
 *
 * These macros compute x86 flags for conditional branches.
 * Used by the lifter's pattern-matching output:
 *   cmp a, b; jcc target  ->  if (COND(a, b)) goto target;
 * ================================================================ */

/* Unsigned comparison conditions (from CMP a, b -> a - b) */
#define CMP_EQ(a, b)  ((uint32_t)(a) == (uint32_t)(b))
#define CMP_NE(a, b)  ((uint32_t)(a) != (uint32_t)(b))
#define CMP_B(a, b)   ((uint32_t)(a) <  (uint32_t)(b))   /* below (CF=1) */
#define CMP_AE(a, b)  ((uint32_t)(a) >= (uint32_t)(b))   /* above or equal */
#define CMP_BE(a, b)  ((uint32_t)(a) <= (uint32_t)(b))   /* below or equal */
#define CMP_A(a, b)   ((uint32_t)(a) >  (uint32_t)(b))   /* above */

/* Signed comparison conditions */
/* x86 evaluates the signed conditions at the operand width, not at 32 bits.
   The generated code passes LO8/HI8/LO16 sub-register reads straight in, and
   those zero-extend, so recover the width and sign-extend before comparing. */
#define RECOMP_FLAG_WIDTH(a, b) (sizeof(a) < sizeof(b) ? sizeof(a) : sizeof(b))
#define RECOMP_SIGNED(value, width) \
    ((width) == 1u ? (int32_t)(int8_t)(uint8_t)(uint32_t)(value) \
     : (width) == 2u ? (int32_t)(int16_t)(uint16_t)(uint32_t)(value) \
     : (int32_t)(uint32_t)(value))
#define CMP_L(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* less */
#define CMP_GE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* >= */
#define CMP_LE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* <= */
#define CMP_G(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* > */

/* TEST-based conditions (AND without storing result) */
#define TEST_Z(a, b)  (((uint32_t)(a) & (uint32_t)(b)) == 0)  /* ZF=1 */
#define TEST_NZ(a, b) (((uint32_t)(a) & (uint32_t)(b)) != 0)  /* ZF=0 */
#define TEST_S(a, b)  (RECOMP_SIGNED((uint32_t)(a) & (uint32_t)(b), \
                                     RECOMP_FLAG_WIDTH(a, b)) < 0)  /* SF=1 */

/* ================================================================
 * Arithmetic with carry/overflow detection
 * ================================================================ */

/** Add with carry flag. Returns result, sets *cf. */
static inline uint32_t ADD32_CF(uint32_t a, uint32_t b, int *cf) {
    uint32_t r = a + b;
    *cf = (r < a);
    return r;
}

/** Sub with carry (borrow) flag. Returns result, sets *cf. */
static inline uint32_t SUB32_CF(uint32_t a, uint32_t b, int *cf) {
    *cf = (a < b);
    return a - b;
}

/* ================================================================
 * Rotation / shift helpers
 * ================================================================ */

/* x86 masks the rotate count to 5 bits, and THEN the rotate is modulo the
 * operand's own width -- so `rol al, 16` is a rotate by zero and `rol ax, 31`
 * is a rotate by 15. A narrow rotate performed at 32 bits is not a rotate at
 * all: the bits that should wrap around at bit 7 or 15 land above the operand
 * and are discarded by the store, which turns `ror al, 2` on 0x01 into 0x00
 * where x86 gives 0x40.
 *
 * The zero case is separated out because `val >> (32 - 0)` is a shift of a
 * uint32_t by 32, which is undefined behaviour -- it happened to survive
 * because x86 masks shift counts to 5 bits and gives back `val`, but the
 * compiler is under no obligation to agree, least of all at -O2. */
static inline uint32_t ROL32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val << n) | (val >> (32 - n))) : val;
}

static inline uint32_t ROR32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val >> n) | (val << (32 - n))) : val;
}

/* rcl/rcr: rotate through the carry flag.
 *
 * The carry is a bit sitting one place above the operand's top bit, so the
 * rotation is over width+1 bits. That is also why a count is reduced modulo
 * width+1 for the 8- and 16-bit forms rather than modulo the width: a byte
 * rotates through nine positions, not eight. The 32-bit form takes the count
 * masked to five bits and no further, which is already inside 33.
 *
 * `cf` carries in and out.
 */
static inline uint32_t RC_ROT(uint32_t val, unsigned n, int *cf,
                              unsigned width, int left) {
    unsigned mod = width + 1u;
    uint64_t mask = (width >= 32u) ? 0xFFFFFFFFull
                                   : ((((uint64_t)1 << width) - 1u));
    uint64_t x = (((uint64_t)(*cf & 1)) << width) | ((uint64_t)val & mask);

    n &= 31u;
    if (width < 32u)
        n %= mod;
    if (n) {
        uint64_t full = (((uint64_t)1 << mod) - 1u);
        x = left ? ((x << n) | (x >> (mod - n)))
                 : ((x >> n) | (x << (mod - n)));
        x &= full;
    }
    *cf = (int)((x >> width) & 1);
    return (uint32_t)(x & mask);
}

static inline uint8_t ROL8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val << n) | (val >> (8 - n))) : val;
}

static inline uint8_t ROR8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val >> n) | (val << (8 - n))) : val;
}

static inline uint16_t ROL16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val << n) | (val >> (16 - n))) : val;
}

static inline uint16_t ROR16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val >> n) | (val << (16 - n))) : val;
}

/* ================================================================
 * Sign/zero extension
 * ================================================================ */

#define ZX8(v)   ((uint32_t)(uint8_t)(v))
#define ZX16(v)  ((uint32_t)(uint16_t)(v))
#define SX8(v)   ((uint32_t)(int32_t)(int8_t)(v))
#define SX16(v)  ((uint32_t)(int32_t)(int16_t)(v))

/* ================================================================
 * Byte/word register access
 *
 * These macros extract or set partial registers, matching x86
 * behavior where writing AL doesn't affect bits 8-31 of EAX.
 * ================================================================ */

/** Extract low byte (al, bl, cl, dl). */
#define LO8(r)  ((uint8_t)((r) & 0xFF))
/** Extract high byte of low word (ah, bh, ch, dh). */
#define HI8(r)  ((uint8_t)(((r) >> 8) & 0xFF))
/** Extract low word (ax, bx, cx, dx). */
#define LO16(r) ((uint16_t)((r) & 0xFFFF))

/** Set low byte, preserving upper 24 bits. */
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
/** Set high byte of low word, preserving other bits. */
#define SET_HI8(r, v)  ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))
/** Set low word, preserving upper 16 bits. */
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))

/* ================================================================
 * Stack simulation
 *
 * For push/pop heavy prologues in the generated code.
 * ================================================================ */

/**
 * Push a 32-bit value onto the simulated stack.
 * Evaluates val BEFORE decrementing sp, matching x86 semantics
 * where push [esp+N] reads the operand before adjusting ESP.
 */
#define PUSH32(sp, val) do { \
    uint32_t _pv = (uint32_t)(val); \
    (sp) -= 4; \
    MEM32(sp) = _pv; \
} while(0)

/**
 * x86 parity flag: 1 when the low byte of the result has an EVEN number of set
 * bits (that is what PF means). Used by the x87 float-compare idiom
 * `fnstsw ax; test ah, mask; jp/jnp`, which is how all pre-SSE code branches on
 * a float comparison. Without a real parity here the branch was hardcoded and
 * every such comparison went one fixed direction.
 */
static inline int recomp_parity8(uint32_t x) {
    x &= 0xFFu; x ^= x >> 4; x ^= x >> 2; x ^= x >> 1;
    return (int)(~x & 1u);   /* 1 = even parity (PF set) */
}
#define RECOMP_PARITY8(x) recomp_parity8((uint32_t)(x))

/**
 * Pop a 32-bit value from the simulated stack.
 * Writes dst AFTER incrementing sp: for `pop esp` (dst == sp) x86 leaves ESP
 * equal to the popped value, not popped value + 4 (Intel SDM, POP). The old
 * read-then-increment order left every lifted `pop esp` 4 bytes high, so the
 * round-to-int idiom `push esp; push eax; ...; pop eax; pop esp` drifted the
 * stack and later pops read the wrong slots.
 */
#define POP32(sp, dst) do { \
    uint32_t _pv = MEM32(sp); \
    (sp) += 4; \
    (dst) = _pv; \
} while(0)

/* ================================================================
 * Byte swap (for endian conversion if needed)
 *
 * Xbox is little-endian like x86, so these are rarely needed,
 * but some games use bswap for network byte order or data parsing.
 * ================================================================ */

static inline uint32_t BSWAP32(uint32_t v) {
    return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
           ((v << 8) & 0xFF0000) | ((v << 24) & 0xFF000000u);
}

static inline uint16_t BSWAP16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

/* bsf/bsr on a NONZERO source: the index of the lowest / highest set bit.
 * The lifter tests the source for zero first (the destination is then left
 * alone, ZF set), so the builtins' undefined zero case never arises. A 16-bit
 * source arrives zero-extended, which leaves both answers as they are. One
 * instruction where the lift used to loop over 32 bits (sweep 2026-12-13
 * L249, after MisterAlex95/Xrecomp 0b5e398d, MIT; NOTICE). */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static inline uint32_t RECOMP_BSF32(uint32_t v) {
    unsigned long i; _BitScanForward(&i, v); return (uint32_t)i;
}
static inline uint32_t RECOMP_BSR32(uint32_t v) {
    unsigned long i; _BitScanReverse(&i, v); return (uint32_t)i;
}
#else
static inline uint32_t RECOMP_BSF32(uint32_t v) {
    return (uint32_t)__builtin_ctz(v);
}
static inline uint32_t RECOMP_BSR32(uint32_t v) {
    return 31u - (uint32_t)__builtin_clz(v);
}
#endif

/* ================================================================
 * Indirect call dispatch
 *
 * The dispatch system resolves Xbox virtual addresses to native
 * function pointers at runtime. Three lookup sources are checked:
 *   1. Manual overrides (hand-written reimplementations)
 *   2. Generated dispatch table (auto-recompiled functions)
 *   3. Kernel thunk bridge (Xbox kernel function replacements)
 * ================================================================ */

/**
 * Generic function pointer type for all recompiled functions.
 * All translated functions are void(void) - arguments and return
 * values are passed through global registers and the simulated stack.
 */
#ifndef RECOMP_DISPATCH_H  /* avoid conflict with recomp_dispatch.h */
typedef void (*recomp_func_t)(void);

/**
 * Look up a recompiled function by its Xbox VA.
 * Returns NULL if the VA is not in the generated dispatch table.
 */
recomp_func_t recomp_lookup(uint32_t xbox_va);

/**
 * Build the flat, directly-indexed dispatch table.
 *
 * Turns recomp_lookup from a binary search over every translated function into
 * a bounds check and one indexed load -- the C form of Microsoft's
 * `jmp [table + guest_eip*8]`. Call it once at startup, before any recompiled
 * code runs.
 *
 * Entirely optional: if it is never called, or returns 0 because the allocation
 * failed, recomp_lookup keeps using the binary search and everything still
 * works. Costs 8 bytes per byte of guest code span (see
 * recomp_dispatch_flat_bytes), allocated with calloc so the untouched middle
 * stays uncommitted.
 *
 * Returns 1 if the flat table is in use, 0 if the search is.
 */
int recomp_dispatch_init(void);

/** Bytes held by the flat table, or 0 if it was never built. */
size_t recomp_dispatch_flat_bytes(void);

/**
 * Look up a kernel thunk function by its synthetic VA.
 * Kernel thunks live at 0xFE000000+ (synthetic addresses assigned
 * during kernel bridge initialization).
 * Returns NULL if the VA is not a kernel thunk.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

/**
 * Look up a manually overridden function by its Xbox VA.
 * Manual overrides take priority over generated code.
 * Returns NULL if no manual override exists for this VA.
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
#endif

/**
 * RECOMP_ABI_CALL - call a resolved target, optionally checking the ABI.
 *
 * ebx, esi and edi are callee-saved on x86, and the recompiler keeps them in
 * globals rather than on the host's stack. So a lifted function that never
 * reaches its own epilogue -- the usual cause is a decode that lost sync on
 * embedded data -- does not merely lose its own state, it silently corrupts
 * every caller's.
 *
 * That failure is invisible at the crash site: the caller carries on with a
 * wrong loop cursor and simply does less work. Half-Life 2's C++ static
 * initialiser walks 5,305 constructors with esi as the cursor and edi as the
 * limit; a single callee returning with those changed ended the walk early and
 * left Source with no registered interfaces, with no error anywhere.
 *
 * Build with -DRECOMP_ABI_CHECK to have every indirect call verify them and
 * name the first offenders. esp is deliberately not checked: the convention
 * decides whether the callee pops arguments, so there is no single correct
 * value -- but there is one invariant that holds under every convention:
 * the callee at least pops its own return address, so esp must come back
 * at least 4 higher than it went in. Coming back lower means the epilogue
 * never ran, which is the failure this exists to catch.
 *
 * Covers direct calls as well as indirect: tools/recomp emits every direct
 * call through this macro, which expands to a plain call when the flag is
 * off. That matters because CRT and static-initialiser paths -- where these
 * clobbers actually bite -- are almost entirely direct calls.
 * Generated code emits a direct call as a plain C call to the symbol, with no
 * macro to hook, so a direct callee that clobbers these registers is invisible
 * here. That matters more than it sounds -- CRT and static-initialiser paths
 * are almost entirely direct calls, so this found nothing at all on Half-Life
 * 2's static init, where the clobber demonstrably exists. It is the right tool
 * for vtable-dispatch-heavy code and the wrong one for early boot.
 */
#ifdef RECOMP_ABI_CHECK
void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0);
/* The call alone, for a site that writes back and reloads the registers
 * itself (a direct call's line, which writes back only what changed). */
#define RECOMP_ABI_CALL_RAW(va, fn) do { \
    uint32_t _ab = g_ebx, _as = g_esi, _ad = g_edi, _ap = g_esp; \
    (fn)(); \
    if (g_ebx != _ab || g_esi != _as || g_edi != _ad || g_esp < _ap + 4) \
        recomp_abi_violation_log((va), _ab, _as, _ad, _ap); \
} while(0)
#define RECOMP_ABI_CALL(va, fn) do { \
    RECOMP_REGS_OUT(); RECOMP_ABI_CALL_RAW((va), fn); RECOMP_REGS_IN(); \
} while(0)
#else
#define RECOMP_ABI_CALL_RAW(va, fn) ((void)(va), (fn)())
#define RECOMP_ABI_CALL(va, fn) (RECOMP_REGS_OUT(), (fn)(), RECOMP_REGS_IN())
#endif

/* A guarded arm of an indirect call. When a recorded run saw a call site
 * reach only a few translated functions, the lifter compares the target
 * against each and calls the match directly (RECOMP_ABI_CALL), falling back
 * to RECOMP_ICALL_SAFE_AT for anything else -- so an unseen target is slow,
 * never wrong. Under RECOMP_ICALL_FEEDBACK the arms are counted, so a run
 * can say how often the guards held; otherwise they cost nothing. */
#ifdef RECOMP_ICALL_FEEDBACK
extern volatile uint64_t g_icall_guard_hits;
extern volatile uint64_t g_icall_guard_misses;
#define RECOMP_ICALL_GUARD_HIT()  ((void)g_icall_guard_hits++)
#define RECOMP_ICALL_GUARD_MISS() ((void)g_icall_guard_misses++)
#else
#define RECOMP_ICALL_GUARD_HIT()  ((void)0)
#define RECOMP_ICALL_GUARD_MISS() ((void)0)
#endif

/**
 * RECOMP_ICALL - Indirect call through the dispatch table.
 *
 * Looks up the Xbox VA and calls the translated function.
 * Falls back to kernel bridge for kernel thunk synthetic VAs.
 * The caller must PUSH32 the guest return address before this macro.
 * If not found, pops it back off to keep the stack balanced.
 *
 * RECOMP_ICALL_IS_CODE skips garbage VAs that come from uninitialized vtable
 * pointers. Kernel thunks at 0xFE000000+ are never blocked.
 *
 * Nothing to customize: the range comes from g_xbox_code_lo/g_xbox_code_hi,
 * which the memory layout fills in from the sections it actually mapped. This
 * used to say "change the VA range check to match your game's code range",
 * left over from a hardcoded 0x00400000 cutoff that was only ever right for
 * one title. Editing this header per project is no longer a thing.
 */
#define RECOMP_ICALL(xbox_va) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    RECOMP_ICALL_RECORD(_va); \
    /* Skip garbage VAs outside code section + kernel thunk range */ \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_not_code_log(_va); \
        RECOMP_REG_ESP += 4; eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_fail_log(_va); RECOMP_REG_ESP += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE - Stack-safe indirect call.
 *
 * Restores esp to saved_esp (pre-argument value) on lookup failure,
 * preventing stdcall argument leaks on failed vtable calls.
 * Use this when the caller pushes arguments that the callee would
 * normally clean up (stdcall convention).
 */
#define RECOMP_ICALL_SAFE(xbox_va, saved_esp) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    RECOMP_ICALL_RECORD(_va); \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_not_code_log(_va); \
        RECOMP_REG_ESP = (saved_esp); eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_fail_log(_va); RECOMP_REG_ESP = (saved_esp); eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE_AT - RECOMP_ICALL_SAFE that also names the call SITE.
 *
 * `site` is the guest address of the `call` instruction. Under
 * RECOMP_ICALL_FEEDBACK the runtime records which targets each site reaches
 * (icall_sites.dump), which is what lets the lifter guard a site with direct
 * calls on the next generation. Everything else is RECOMP_ICALL_SAFE.
 */
#define RECOMP_ICALL_SAFE_AT(xbox_va, saved_esp, site) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    RECOMP_ICALL_RECORD(_va); \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_not_code_log(_va); \
        RECOMP_REG_ESP = (saved_esp); eax = 0; break; \
    } \
    RECOMP_ICALL_OBSERVE_SITE((site), _va); \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_fail_log(_va); RECOMP_REG_ESP = (saved_esp); eax = 0; } \
} while(0)

/**
 * RECOMP_ITAIL - Indirect tail call (jmp through function pointer).
 *
 * No return address is pushed - reuses the current frame's return addr.
 * Used for tail-call optimization where the original code uses
 * jmp [reg] instead of call [reg].
 */
/* RECOMP_ITAIL_RET: the same from a function whose every ret is `ret N`.
 * A target that cannot run returns in the jumper's place, popping the
 * return address and the N bytes of arguments its ret would have (sweep
 * 2026-12-13 L222, after MisterAlex95/Xrecomp 16f5deb2, MIT; NOTICE). */
#define RECOMP_ITAIL_RET(xbox_va, ret_n) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           RECOMP_ICALL_TRACE_PUBLISH(); recomp_icall_fail_log(_va); \
           RECOMP_REG_ESP += 4u + (uint32_t)(ret_n); RECOMP_REG_EAX = 0; } \
} while(0)
#define RECOMP_ITAIL(xbox_va) RECOMP_ITAIL_RET(xbox_va, 0)

/* ================================================================
 * Register name aliases for generated code
 *
 * Map x86 volatile register names to global variables.
 * These #defines allow the generated code to use natural register
 * names (eax, ecx, edx, esp) which the preprocessor maps to the
 * corresponding globals (g_eax, g_ecx, g_edx, g_esp).
 *
 * Only active when RECOMP_GENERATED_CODE is defined (in generated
 * .c files) to avoid polluting hand-written code.
 * ================================================================ */

#ifdef RECOMP_GENERATED_CODE
#ifndef RECOMP_REG_LOCALS /* else each function's own locals */
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define esp g_esp
#define ebx g_ebx
#define esi g_esi
#define edi g_edi
#endif

/* ================================================================
 * MMX register file
 *
 * The Xbox is a Pentium III and every XDK codec leans on MMX: the WMV
 * decoder's IDCT and motion compensation are almost nothing else. Modelled the
 * same way as RecompXmm -- a union of lane views over one 64-bit register --
 * because that is what the instructions are: the same bits read as bytes,
 * words or dwords.
 *
 * mm0..mm7 alias the x87 stack on real hardware. Nothing here does, and
 * nothing needs to: a title that interleaves the two calls emms between, and
 * emms is a no-op for us. Modelling the aliasing would mean giving up the
 * separate x87 model that the FPU work depends on, to reproduce a hazard the
 * hardware exists to let software avoid.
 * ================================================================ */

#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif

extern RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
extern RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;

static inline RecompMmx MMX_ZERO(void) { RecompMmx r; r.q = 0; return r; }

/* CVTPS2PI rounds by the guest's MXCSR.RC (g_mxcsr), as CVTSS2SI does;
 * CVTTPS2PI truncates. The host intrinsic used before rounded by the HOST's
 * MXCSR, which the guest's ldmxcsr never reaches, so under RC=up/down/zero
 * the result was rounded to nearest (tools/difftest). */
static inline int32_t MMX_CVT_F2I(float v, int truncate)
{
    return recomp_cvt_si32((double)v, g_mxcsr, truncate);
}

static inline RecompMmx MMX_FROM_PS(float lo, float hi, int truncate)
{
    RecompMmx r;
    r.d[0] = MMX_CVT_F2I(lo, truncate);
    r.d[1] = MMX_CVT_F2I(hi, truncate);
    return r;
}

/** cvtpi2ps: two signed dwords in, two singles out, into the LOW half of the
 * destination -- lanes 2 and 3 keep whatever they held. That detail is the
 * whole instruction: code that builds a float4 from two of these relies on
 * the first one surviving the second. */
static inline RecompXmm XMM_FROM_PI(RecompXmm dst, RecompMmx src)
{
    dst.f[0] = (float)src.d[0];
    dst.f[1] = (float)src.d[1];
    return dst;
}

static inline RecompMmx MMX_MEM(uint32_t addr) {
    RecompMmx r;
    memcpy(&r, (const void *)XBOX_PTR(addr), 8);
    return r;
}

static inline void MMX_STORE(uint32_t addr, RecompMmx v) {
    memcpy((void *)XBOX_PTR(addr), &v, 8);
}

/** cvtps2pd: two packed singles from the low qword to two packed doubles. */
static inline RecompXmm XMM_CVTPS2PD_LOW(RecompMmx src)
{
    RecompXmm r = XMM_ZERO();
    float lo, hi;
    memcpy(&lo, &src.ud[0], 4);
    memcpy(&hi, &src.ud[1], 4);
    r.d[0] = (double)lo;
    r.d[1] = (double)hi;
    return r;
}

/** cvtdq2pd: two signed dwords from the low qword to two doubles, the
 * destination's upper 64 bits zeroed (SDM). */
static inline RecompXmm XMM_CVTDQ2PD_LOW(RecompMmx src)
{
    RecompXmm r = XMM_ZERO();
    r.d[0] = (double)src.d[0];
    r.d[1] = (double)src.d[1];
    return r;
}

/** cvtpi2pd: two signed dwords (mm or m64) to two doubles. Both lanes of
 * the destination are written (SDM CVTPI2PD); `dst` is only passed
 * through for the call's shape. */
static inline RecompXmm XMM_CVT_PI2PD(RecompXmm dst, RecompMmx src)
{
    dst.d[0] = (double)src.d[0];
    dst.d[1] = (double)src.d[1];
    return dst;
}

/** The low qword of an xmm as a RecompMmx, for the m64 source forms. */
static inline RecompMmx MMX_FROM_XMM_LOW(RecompXmm src)
{
    RecompMmx r;
    r.q = src.q[0];
    return r;
}

/** cvtpd2ps: two doubles to two singles in the low qword, upper zeroed. */
static inline RecompXmm XMM_CVTPD2PS(RecompXmm src)
{
    RecompXmm r = XMM_ZERO();
    r.f[0] = (float)src.d[0];
    r.f[1] = (float)src.d[1];
    return r;
}

/** cvtdq2ps: four signed dwords to four singles. */
static inline RecompXmm XMM_CVTDQ2PS(RecompXmm src)
{
    RecompXmm r;
    for (int k = 0; k < 4; k++)
        r.f[k] = (float)src.i[k];
    return r;
}

/** cvtps2dq/cvttps2dq: four singles to dwords by MXCSR.RC or truncation. */
static inline RecompXmm XMM_CVTPS2DQ(RecompXmm src, int truncate)
{
    RecompXmm r;
    for (int k = 0; k < 4; k++)
        r.i[k] = recomp_cvt_si32((double)src.f[k], g_mxcsr, truncate);
    return r;
}

/** cvtpd2dq/cvttpd2dq: two doubles to dwords in the low qword, the upper
 * qword zeroed. */
static inline RecompXmm XMM_CVTPD2DQ(RecompXmm src, int truncate)
{
    RecompXmm r = XMM_ZERO();
    r.i[0] = recomp_cvt_si32(src.d[0], g_mxcsr, truncate);
    r.i[1] = recomp_cvt_si32(src.d[1], g_mxcsr, truncate);
    return r;
}

/** cvtpd2pi/cvttpd2pi: two doubles to two dwords in an mm register. */
static inline RecompMmx MMX_CVT_PD2I(RecompXmm src, int truncate)
{
    RecompMmx r;
    r.d[0] = recomp_cvt_si32(src.d[0], g_mxcsr, truncate);
    r.d[1] = recomp_cvt_si32(src.d[1], g_mxcsr, truncate);
    return r;
}

/* maskmovq: the bytes of v whose mask byte has its top bit set, to [edi]
 * (the address is implicit). Wreckless builds its triangle index lists
 * with it, two or three 16-bit indices a store. */
static inline void MMX_MASKMOVQ(uint32_t addr, RecompMmx v, RecompMmx mask) {
    for (int i = 0; i < 8; i++)
        if (mask.ub[i] & 0x80u)
            *(volatile uint8_t *)XBOX_PTR(addr + (uint32_t)i) = v.ub[i];
}

/* maskmovdqu: the bytes of v whose mask byte has its top bit set, to [edi]. */
static inline void XMM_MASKMOVDQU(uint32_t addr, RecompXmm v, RecompXmm mask) {
    for (int i = 0; i < 16; i++) {
        uint32_t mb = (mask.u[i >> 2] >> ((i & 3) * 8)) & 0xFFu;
        if (mb & 0x80u)
            MEM8(addr + (uint32_t)i) = (uint8_t)(v.u[i >> 2] >> ((i & 3) * 8));
    }
}

static inline RecompMmx MMX_FROM32(uint32_t v) {
    RecompMmx r; r.q = 0; r.ud[0] = v; return r;
}

/* -- saturation helpers ---------------------------------------- */
static inline int16_t recomp_sat_i16(int32_t v) {
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}
static inline int8_t recomp_sat_i8(int32_t v) {
    return (int8_t)(v > 127 ? 127 : (v < -128 ? -128 : v));
}
static inline uint8_t recomp_sat_u8(int32_t v) {
    return (uint8_t)(v > 255 ? 255 : (v < 0 ? 0 : v));
}

static inline uint16_t recomp_sat_u16(int32_t v) {
    return (uint16_t)(v > 65535 ? 65535 : (v < 0 ? 0 : v));
}

/* -- integer arithmetic, lane-wise, wrapping -------------------- */
#define RECOMP_MMX_BINOP(NAME, LANES, FIELD, EXPR)                      \
    static inline RecompMmx NAME(RecompMmx a, RecompMmx b) {            \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++) { (void)b; r.FIELD[i] = (EXPR); } \
        return r;                                                       \
    }

RECOMP_MMX_BINOP(MMX_PADDB, 8, b, (int8_t)((uint8_t)a.b[i] + (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDW, 4, w, (int16_t)((uint16_t)a.w[i] + (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDD, 2, d, (int32_t)((uint32_t)a.d[i] + (uint32_t)b.d[i]))
static inline RecompMmx MMX_PADDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.q = a.q + b.q; return r;
}
RECOMP_MMX_BINOP(MMX_PSUBB, 8, b, (int8_t)((uint8_t)a.b[i] - (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBW, 4, w, (int16_t)((uint16_t)a.w[i] - (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBD, 2, d, (int32_t)((uint32_t)a.d[i] - (uint32_t)b.d[i]))
static inline RecompMmx MMX_PSUBQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.q = a.q - b.q; return r;
}
RECOMP_MMX_BINOP(MMX_PADDSB, 8, b, recomp_sat_i8((int32_t)a.b[i] + b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDSW, 4, w, recomp_sat_i16((int32_t)a.w[i] + b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBSB, 8, b, recomp_sat_i8((int32_t)a.b[i] - b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBSW, 4, w, recomp_sat_i16((int32_t)a.w[i] - b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] + b.ub[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] - b.ub[i]))
RECOMP_MMX_BINOP(MMX_PADDUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] + b.uw[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] - b.uw[i]))
RECOMP_MMX_BINOP(MMX_PMULLW, 4, w, (int16_t)((int32_t)a.w[i] * b.w[i]))
RECOMP_MMX_BINOP(MMX_PMULHW, 4, w, (int16_t)(((int32_t)a.w[i] * b.w[i]) >> 16))
RECOMP_MMX_BINOP(MMX_PAVGB, 8, ub, (uint8_t)(((int32_t)a.ub[i] + b.ub[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PAVGW, 4, uw, (uint16_t)(((int32_t)a.uw[i] + b.uw[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PMINSW, 4, w, (a.w[i] < b.w[i] ? a.w[i] : b.w[i]))
RECOMP_MMX_BINOP(MMX_PMAXSW, 4, w, (a.w[i] > b.w[i] ? a.w[i] : b.w[i]))
/* The other Pentium III SSE-integer additions on mm registers: unsigned byte
 * min/max and the unsigned high multiply (upstream #350, MIT). */
RECOMP_MMX_BINOP(MMX_PMINUB, 8, ub, (a.ub[i] < b.ub[i] ? a.ub[i] : b.ub[i]))
RECOMP_MMX_BINOP(MMX_PMAXUB, 8, ub, (a.ub[i] > b.ub[i] ? a.ub[i] : b.ub[i]))
RECOMP_MMX_BINOP(MMX_PMULHUW, 4, uw,
                 (uint16_t)(((uint32_t)a.uw[i] * b.uw[i]) >> 16))
static inline RecompMmx MMX_PMULUDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.q = (uint64_t)a.ud[0] * (uint64_t)b.ud[0]; return r;
}
RECOMP_MMX_BINOP(MMX_PCMPEQB, 8, b, (int8_t)(a.b[i] == b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQW, 4, w, (int16_t)(a.w[i] == b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQD, 2, d, (int32_t)(a.d[i] == b.d[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTB, 8, b, (int8_t)(a.b[i] > b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTW, 4, w, (int16_t)(a.w[i] > b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTD, 2, d, (int32_t)(a.d[i] > b.d[i] ? -1 : 0))

/* pmaddwd: multiply signed words, add adjacent pairs into dwords. */
/* Each product fits int32_t, but their sum does not always: two
 * 0x8000 * 0x8000 products add to 2^31, which pmaddwd wraps to 0x80000000.
 * A signed C sum overflows there (undefined; it only worked under -fwrapv),
 * so the products are added as uint32_t, which wraps by definition (sweep
 * 2026-12-13 L147, after MisterAlex95/Xrecomp 54a7a3ae, MIT; NOTICE). */
static inline RecompMmx MMX_PMADDWD(RecompMmx a, RecompMmx b) {
    RecompMmx r;
    r.ud[0] = (uint32_t)((int32_t)a.w[0] * b.w[0])
            + (uint32_t)((int32_t)a.w[1] * b.w[1]);
    r.ud[1] = (uint32_t)((int32_t)a.w[2] * b.w[2])
            + (uint32_t)((int32_t)a.w[3] * b.w[3]);
    return r;
}

static inline RecompMmx MMX_PSADBW(RecompMmx a, RecompMmx b);

#define RECOMP_XMM_INT_BINOP(NAME, MMXOP) \
    static inline RecompXmm NAME(RecompXmm a, RecompXmm b) { \
        RecompXmm r; RecompMmx al, bl; \
        al.q = a.q[0]; bl.q = b.q[0]; r.q[0] = MMXOP(al, bl).q; \
        al.q = a.q[1]; bl.q = b.q[1]; r.q[1] = MMXOP(al, bl).q; \
        return r; \
    }

RECOMP_XMM_INT_BINOP(XMM_PADDB, MMX_PADDB)
RECOMP_XMM_INT_BINOP(XMM_PADDW, MMX_PADDW)
RECOMP_XMM_INT_BINOP(XMM_PADDD, MMX_PADDD)
RECOMP_XMM_INT_BINOP(XMM_PADDQ, MMX_PADDQ)
RECOMP_XMM_INT_BINOP(XMM_PSUBB, MMX_PSUBB)
RECOMP_XMM_INT_BINOP(XMM_PSUBW, MMX_PSUBW)
RECOMP_XMM_INT_BINOP(XMM_PSUBD, MMX_PSUBD)
RECOMP_XMM_INT_BINOP(XMM_PSUBQ, MMX_PSUBQ)
RECOMP_XMM_INT_BINOP(XMM_PADDSB, MMX_PADDSB)
RECOMP_XMM_INT_BINOP(XMM_PADDSW, MMX_PADDSW)
RECOMP_XMM_INT_BINOP(XMM_PSUBSB, MMX_PSUBSB)
RECOMP_XMM_INT_BINOP(XMM_PSUBSW, MMX_PSUBSW)
RECOMP_XMM_INT_BINOP(XMM_PADDUSB, MMX_PADDUSB)
RECOMP_XMM_INT_BINOP(XMM_PSUBUSB, MMX_PSUBUSB)
RECOMP_XMM_INT_BINOP(XMM_PADDUSW, MMX_PADDUSW)
RECOMP_XMM_INT_BINOP(XMM_PSUBUSW, MMX_PSUBUSW)
RECOMP_XMM_INT_BINOP(XMM_PMULLW, MMX_PMULLW)
RECOMP_XMM_INT_BINOP(XMM_PMULHW, MMX_PMULHW)
RECOMP_XMM_INT_BINOP(XMM_PMULHUW, MMX_PMULHUW)
RECOMP_XMM_INT_BINOP(XMM_PMULUDQ, MMX_PMULUDQ)
RECOMP_XMM_INT_BINOP(XMM_PMADDWD, MMX_PMADDWD)
RECOMP_XMM_INT_BINOP(XMM_PAVGB, MMX_PAVGB)
RECOMP_XMM_INT_BINOP(XMM_PAVGW, MMX_PAVGW)
RECOMP_XMM_INT_BINOP(XMM_PMINSW, MMX_PMINSW)
RECOMP_XMM_INT_BINOP(XMM_PMAXSW, MMX_PMAXSW)
RECOMP_XMM_INT_BINOP(XMM_PMINUB, MMX_PMINUB)
RECOMP_XMM_INT_BINOP(XMM_PMAXUB, MMX_PMAXUB)
RECOMP_XMM_INT_BINOP(XMM_PSADBW, MMX_PSADBW)
RECOMP_XMM_INT_BINOP(XMM_PCMPEQB, MMX_PCMPEQB)
RECOMP_XMM_INT_BINOP(XMM_PCMPEQW, MMX_PCMPEQW)
RECOMP_XMM_INT_BINOP(XMM_PCMPEQD, MMX_PCMPEQD)
RECOMP_XMM_INT_BINOP(XMM_PCMPGTB, MMX_PCMPGTB)
RECOMP_XMM_INT_BINOP(XMM_PCMPGTW, MMX_PCMPGTW)

/* -- bitwise ---------------------------------------------------- */
static inline RecompMmx MMX_PAND(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q & b.q; return r; }
static inline RecompMmx MMX_PANDN(RecompMmx a, RecompMmx b) { RecompMmx r; r.q = ~a.q & b.q; return r; }
static inline RecompMmx MMX_POR(RecompMmx a, RecompMmx b)   { RecompMmx r; r.q = a.q | b.q; return r; }
static inline RecompMmx MMX_PXOR(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q ^ b.q; return r; }

/* -- shifts -----------------------------------------------------
 * A count at or past the lane width gives zero for the logical shifts and a
 * full sign fill for the arithmetic ones. The count is the whole 64-bit
 * register, not one lane, and it is unsigned -- a negative-looking count is a
 * huge one, which saturates the same way.
 */
#define RECOMP_MMX_SHIFT(NAME, LANES, FIELD, WIDTH, OP)                 \
    static inline RecompMmx NAME(RecompMmx a, uint64_t cnt) {           \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++)                                   \
            r.FIELD[i] = (cnt >= (WIDTH)) ? 0 : (OP);                   \
        return r;                                                       \
    }
RECOMP_MMX_SHIFT(MMX_PSLLW, 4, uw, 16, (uint16_t)(a.uw[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLW, 4, uw, 16, (uint16_t)(a.uw[i] >> cnt))
RECOMP_MMX_SHIFT(MMX_PSLLD, 2, ud, 32, (uint32_t)(a.ud[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLD, 2, ud, 32, (uint32_t)(a.ud[i] >> cnt))

static inline RecompMmx MMX_PSLLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q << cnt); return r;
}
static inline RecompMmx MMX_PSRLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q >> cnt); return r;
}
static inline RecompMmx MMX_PSRAW(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 16) ? 15 : cnt;
    for (i = 0; i < 4; i++) r.w[i] = (int16_t)(a.w[i] >> c);
    return r;
}
static inline RecompMmx MMX_PSRAD(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 32) ? 31 : cnt;
    for (i = 0; i < 2; i++) r.d[i] = (int32_t)(a.d[i] >> c);
    return r;
}

/* -- unpack / pack ---------------------------------------------- */
static inline RecompMmx MMX_PUNPCKLBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i]; r.ub[i*2+1] = b.ub[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i+4]; r.ub[i*2+1] = b.ub[i+4]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i]; r.uw[i*2+1] = b.uw[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i+2]; r.uw[i*2+1] = b.uw[i+2]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[0]; r.ud[1] = b.ud[0]; return r;
}
static inline RecompMmx MMX_PUNPCKHDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[1]; r.ud[1] = b.ud[1]; return r;
}
static inline RecompMmx MMX_PACKSSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.b[i]     = recomp_sat_i8(a.w[i]);
    for (i = 0; i < 4; i++) r.b[i + 4] = recomp_sat_i8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKUSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.ub[i]     = recomp_sat_u8(a.w[i]);
    for (i = 0; i < 4; i++) r.ub[i + 4] = recomp_sat_u8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKSSDW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) r.w[i]     = recomp_sat_i16(a.d[i]);
    for (i = 0; i < 2; i++) r.w[i + 2] = recomp_sat_i16(b.d[i]);
    return r;
}

/* -- SSE2 128-bit integer pack / unpack / shuffle / shift -------- */
static inline uint8_t recomp_xmm_get_ub(RecompXmm a, int i)
{
    return (uint8_t)(a.u[i >> 2] >> ((i & 3) * 8));
}
static inline void recomp_xmm_set_ub(RecompXmm *a, int i, uint8_t v)
{
    int sh = (i & 3) * 8;
    a->u[i >> 2] = (a->u[i >> 2] & ~(0xFFu << sh)) | ((uint32_t)v << sh);
}
static inline int16_t recomp_xmm_get_w(RecompXmm a, int i)
{
    return (int16_t)((a.u[i >> 1] >> ((i & 1) * 16)) & 0xFFFFu);
}
static inline void recomp_xmm_set_w(RecompXmm *a, int i, int16_t v)
{
    int sh = (i & 1) * 16;
    uint32_t uv = (uint16_t)v;
    a->u[i >> 1] = (a->u[i >> 1] & ~(0xFFFFu << sh)) | (uv << sh);
}

static inline RecompXmm XMM_PACKSSWB(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++)
        recomp_xmm_set_ub(&r, i, (uint8_t)recomp_sat_i8(recomp_xmm_get_w(a, i)));
    for (i = 0; i < 8; i++)
        recomp_xmm_set_ub(&r, i + 8, (uint8_t)recomp_sat_i8(recomp_xmm_get_w(b, i)));
    return r;
}
static inline RecompXmm XMM_PACKUSWB(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++)
        recomp_xmm_set_ub(&r, i, recomp_sat_u8(recomp_xmm_get_w(a, i)));
    for (i = 0; i < 8; i++)
        recomp_xmm_set_ub(&r, i + 8, recomp_sat_u8(recomp_xmm_get_w(b, i)));
    return r;
}
static inline RecompXmm XMM_PACKSSDW(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 4; i++)
        recomp_xmm_set_w(&r, i, recomp_sat_i16(a.i[i]));
    for (i = 0; i < 4; i++)
        recomp_xmm_set_w(&r, i + 4, recomp_sat_i16(b.i[i]));
    return r;
}

static inline RecompXmm XMM_PUNPCKLBW(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++) {
        recomp_xmm_set_ub(&r, i * 2, recomp_xmm_get_ub(a, i));
        recomp_xmm_set_ub(&r, i * 2 + 1, recomp_xmm_get_ub(b, i));
    }
    return r;
}
static inline RecompXmm XMM_PUNPCKHBW(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++) {
        recomp_xmm_set_ub(&r, i * 2, recomp_xmm_get_ub(a, i + 8));
        recomp_xmm_set_ub(&r, i * 2 + 1, recomp_xmm_get_ub(b, i + 8));
    }
    return r;
}
static inline RecompXmm XMM_PUNPCKLWD(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 4; i++) {
        recomp_xmm_set_w(&r, i * 2, recomp_xmm_get_w(a, i));
        recomp_xmm_set_w(&r, i * 2 + 1, recomp_xmm_get_w(b, i));
    }
    return r;
}
static inline RecompXmm XMM_PUNPCKHWD(RecompXmm a, RecompXmm b)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 4; i++) {
        recomp_xmm_set_w(&r, i * 2, recomp_xmm_get_w(a, i + 4));
        recomp_xmm_set_w(&r, i * 2 + 1, recomp_xmm_get_w(b, i + 4));
    }
    return r;
}
static inline RecompXmm XMM_PUNPCKLDQ(RecompXmm a, RecompXmm b)
{
    RecompXmm r;
    r.i[0] = a.i[0]; r.i[1] = b.i[0];
    r.i[2] = a.i[1]; r.i[3] = b.i[1];
    return r;
}
static inline RecompXmm XMM_PUNPCKHDQ(RecompXmm a, RecompXmm b)
{
    RecompXmm r;
    r.i[0] = a.i[2]; r.i[1] = b.i[2];
    r.i[2] = a.i[3]; r.i[3] = b.i[3];
    return r;
}
static inline RecompXmm XMM_PUNPCKLQDQ(RecompXmm a, RecompXmm b)
{
    RecompXmm r;
    r.q[0] = a.q[0]; r.q[1] = b.q[0];
    return r;
}
static inline RecompXmm XMM_PUNPCKHQDQ(RecompXmm a, RecompXmm b)
{
    RecompXmm r;
    r.q[0] = a.q[1]; r.q[1] = b.q[1];
    return r;
}

static inline RecompXmm XMM_PSHUFD(RecompXmm a, uint32_t imm)
{
    RecompXmm r; int i;
    for (i = 0; i < 4; i++)
        r.i[i] = a.i[(imm >> (i * 2)) & 3];
    return r;
}
static inline RecompXmm XMM_PSHUFLW(RecompXmm a, uint32_t imm)
{
    RecompXmm r = a; int i;
    for (i = 0; i < 4; i++)
        recomp_xmm_set_w(&r, i, recomp_xmm_get_w(a, (imm >> (i * 2)) & 3));
    return r;
}
static inline RecompXmm XMM_PSHUFHW(RecompXmm a, uint32_t imm)
{
    RecompXmm r = a; int i;
    for (i = 0; i < 4; i++)
        recomp_xmm_set_w(&r, i + 4, recomp_xmm_get_w(a, 4 + ((imm >> (i * 2)) & 3)));
    return r;
}

static inline RecompXmm XMM_PSLLW(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++)
        recomp_xmm_set_w(&r, i, (int16_t)(cnt >= 16 ? 0 : (uint16_t)((uint16_t)recomp_xmm_get_w(a, i) << cnt)));
    return r;
}
static inline RecompXmm XMM_PSRLW(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++)
        recomp_xmm_set_w(&r, i, (int16_t)(cnt >= 16 ? 0 : ((uint16_t)recomp_xmm_get_w(a, i) >> cnt)));
    return r;
}
static inline RecompXmm XMM_PSLLD(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i;
    for (i = 0; i < 4; i++)
        r.u[i] = (cnt >= 32) ? 0 : (uint32_t)(a.u[i] << cnt);
    return r;
}
static inline RecompXmm XMM_PSRLD(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i;
    for (i = 0; i < 4; i++)
        r.u[i] = (cnt >= 32) ? 0 : (a.u[i] >> cnt);
    return r;
}
static inline RecompXmm XMM_PSLLQ(RecompXmm a, uint64_t cnt)
{
    RecompXmm r;
    if (cnt >= 64) { r.q[0] = r.q[1] = 0; }
    else { r.q[0] = a.q[0] << cnt; r.q[1] = a.q[1] << cnt; }
    return r;
}
static inline RecompXmm XMM_PSRLQ(RecompXmm a, uint64_t cnt)
{
    RecompXmm r;
    if (cnt >= 64) { r.q[0] = r.q[1] = 0; }
    else { r.q[0] = a.q[0] >> cnt; r.q[1] = a.q[1] >> cnt; }
    return r;
}
static inline RecompXmm XMM_PSRAW(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i; uint64_t c = (cnt >= 16) ? 15 : cnt;
    r.q[0] = r.q[1] = 0;
    for (i = 0; i < 8; i++)
        recomp_xmm_set_w(&r, i, (int16_t)(recomp_xmm_get_w(a, i) >> c));
    return r;
}
static inline RecompXmm XMM_PSRAD(RecompXmm a, uint64_t cnt)
{
    RecompXmm r; int i; uint64_t c = (cnt >= 32) ? 31 : cnt;
    for (i = 0; i < 4; i++)
        r.i[i] = (int32_t)(a.i[i] >> c);
    return r;
}

static inline RecompXmm XMM_PSRLDQ(RecompXmm a, uint32_t imm)
{
    RecompXmm r; int i, n = (int)imm;
    r.q[0] = r.q[1] = 0;
    if (n > 15) return r;
    for (i = 0; i < 16; i++)
        if (i + n < 16)
            recomp_xmm_set_ub(&r, i, recomp_xmm_get_ub(a, i + n));
    return r;
}
static inline RecompXmm XMM_PSLLDQ(RecompXmm a, uint32_t imm)
{
    RecompXmm r; int i, n = (int)imm;
    r.q[0] = r.q[1] = 0;
    if (n > 15) return r;
    for (i = n; i < 16; i++)
        recomp_xmm_set_ub(&r, i, recomp_xmm_get_ub(a, i - n));
    return r;
}

/* -- word insert / extract / shuffle ----------------------------- */
static inline RecompMmx MMX_PSHUFW(RecompMmx a, uint32_t imm) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.uw[i] = a.uw[(imm >> (i * 2)) & 3];
    return r;
}
static inline RecompMmx MMX_PINSRW(RecompMmx a, uint32_t v, uint32_t imm) {
    RecompMmx r = a; r.uw[imm & 3] = (uint16_t)v; return r;
}
static inline uint32_t MMX_PEXTRW(RecompMmx a, uint32_t imm) {
    return (uint32_t)a.uw[imm & 3];
}
static inline uint32_t MMX_PMOVMSKB(RecompMmx a) {
    uint32_t m = 0; int i;
    for (i = 0; i < 8; i++) if (a.ub[i] & 0x80) m |= (1u << i);
    return m;
}
static inline RecompMmx MMX_PSADBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i; uint32_t s = 0;
    for (i = 0; i < 8; i++)
        s += (uint32_t)(a.ub[i] > b.ub[i] ? a.ub[i] - b.ub[i] : b.ub[i] - a.ub[i]);
    r.q = 0; r.uw[0] = (uint16_t)s;
    return r;
}

#define xmm0 g_xmm0
#define xmm1 g_xmm1
#define xmm2 g_xmm2
#define xmm3 g_xmm3
#define xmm4 g_xmm4
#define xmm5 g_xmm5
#define xmm6 g_xmm6
#define xmm7 g_xmm7
#define mm0 g_mm0
#define mm1 g_mm1
#define mm2 g_mm2
#define mm3 g_mm3
#define mm4 g_mm4
#define mm5 g_mm5
#define mm6 g_mm6
#define mm7 g_mm7
/* ebp is NOT global - it's local in each function.
 * For __SEH_prolog/epilog, use g_seh_ebp to bridge. */
#endif

/* ================================================================
 * Forward declarations for translated functions
 *
 * These are generated by the recompiler and included per-file.
 * The recomp_funcs.h header (generated) declares all translated
 * function prototypes.
 * ================================================================ */

/* An instruction the lifter has no translation for.
 *
 * The lifter used to emit a bare "TODO: mnemonic" C comment at such a site,
 * and a comment is a no-op: the instruction vanished, the guest carried
 * on, and nothing at runtime could say the site had been reached. Wreckless
 * died inside RtlAllocateHeap because `bsf` was a comment; Half-Life 2 painted
 * its intro red because `cvtpi2ps` was. Each was found by working backwards
 * from a subsystem failure that had nothing to do with the cause.
 *
 * Now the site calls this, with the instruction text and its guest address.
 * The instruction is STILL a no-op -- this changes no behaviour -- but the run
 * says which untranslated sites it reached, how often, and with what register
 * state, and with RECOMP_UNIMPL_TRAP=1 it stops at the first one. The lifter
 * keeps the comment beside the call so `grep TODO:` over a gen tree still
 * enumerates every site whether or not it is ever reached. */
void recomp_unimpl(const char *text, uint32_t va);
#define RECOMP_UNIMPL(_text, _va) recomp_unimpl((_text), (_va))

/* ================================================================
 * Plain guest memory (tools.recomp --plain-mem; off by default)
 *
 * Without it every MEMn access is volatile and XBOX_PTR reads the global
 * g_xbox_mem_offset each time -- which a guest store may alias, so the
 * compiler reloads it after every store. With it (the lifter defines
 * RECOMP_PLAIN_MEM in each generated file), and only for generated
 * function bodies -- the inline helpers above were expanded already and
 * keep the volatile, global-offset forms:
 * - XBOX_PTR adds recomp_mbase, a const local each lifted function copies
 *   from g_xbox_mem_offset at entry (translator.py, PLAIN_MEM_DECL);
 * - MEMn are RECOMP_MEMQ-qualified accesses through RECOMP_GPTR, with
 *   element types that may alias anything and be unaligned (the guest is
 *   an x86 that does both), so neither type-based aliasing nor an aligned
 *   vector load can be assumed. RECOMP_MEMQ is empty in the title's own
 *   code and `volatile` around functions in XDK library sections, where
 *   the lifter also points RECOMP_GPTR at RECOMP_LIB_GPTR;
 * - RECOMP_BACKEDGE(), a compiler barrier, sits on every backward goto,
 *   so a polling loop re-reads memory each round.
 * After almost-drowned-rat/xboxrecomp-option-c's C.2 code model (MIT,
 * docs/option_c.md, templates/runtime/recomp_types.h there), on AntBox's
 * global-offset layout instead of its base parameter.
 * ================================================================ */
#if defined(RECOMP_GENERATED_CODE) && defined(RECOMP_PLAIN_MEM)
#if defined(__GNUC__) || defined(__clang__)
typedef uint8_t  __attribute__((aligned(1), may_alias)) recomp_u8;
typedef uint16_t __attribute__((aligned(1), may_alias)) recomp_u16;
typedef uint32_t __attribute__((aligned(1), may_alias)) recomp_u32;
typedef int8_t   __attribute__((aligned(1), may_alias)) recomp_s8;
typedef int16_t  __attribute__((aligned(1), may_alias)) recomp_s16;
typedef int32_t  __attribute__((aligned(1), may_alias)) recomp_s32;
typedef int64_t  __attribute__((aligned(1), may_alias)) recomp_s64;
typedef float    __attribute__((aligned(1), may_alias)) recomp_f32;
typedef double   __attribute__((aligned(1), may_alias)) recomp_f64;
#define RECOMP_BACKEDGE() __asm__ __volatile__("" ::: "memory")
/* Release: on x86 a compiler barrier only (TSO orders the stores), on
 * arm64 a dmb. */
#define RECOMP_FENCE_STORE() __atomic_thread_fence(__ATOMIC_RELEASE)
#else
/* MSVC: x86 does unaligned accesses and MSVC assumes no strict aliasing. */
typedef uint8_t  recomp_u8;
typedef uint16_t recomp_u16;
typedef uint32_t recomp_u32;
typedef int8_t   recomp_s8;
typedef int16_t  recomp_s16;
typedef int32_t  recomp_s32;
typedef int64_t  recomp_s64;
typedef float    recomp_f32;
typedef double   recomp_f64;
#define RECOMP_BACKEDGE() _ReadWriteBarrier()
#define RECOMP_FENCE_STORE() _ReadWriteBarrier()
#endif

#undef XBOX_PTR
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + recomp_mbase)

/* XDK library code: the pushbuffer kickoff. The title writes pushbuffer
 * words with plain stores, then D3D stores DMA_PUT in the NV2A USER area
 * (0xFD800040; xbox_memory_layout.c, NV2A_USER_DMA_PUT), and the executor
 * thread reads PUT and then the words. An access to the USER area gets a
 * release fence first, so the plain stores -- a game function inlined into
 * this one included -- are emitted before the PUT store. Keyed to the
 * address, not to a function, so it holds for every XDK build. */
static inline uintptr_t recomp_lib_ptr(ptrdiff_t base, uint32_t a)
{
    if (a - 0xFD800000u < 0x100u)
        RECOMP_FENCE_STORE();
    return (uintptr_t)a + (uintptr_t)base;
}
#define RECOMP_LIB_GPTR(addr) recomp_lib_ptr(recomp_mbase, (uint32_t)(addr))

/* -DRECOMP_PLAIN_MEM_GUARD: every plain access is checked against the
 * device window (0xFD000000 and up: NV2A, APU, USB, flash); a hit is
 * reported once per function (recomp_trace.c). The title's own code
 * reaching a device register with a plain access -- an LTCG title's
 * inlined kickoff, say -- is what this mode cannot order; the guard is
 * how a game is checked before --plain-mem is turned on for it. */
#ifdef RECOMP_PLAIN_MEM_GUARD
void recomp_plain_mem_guard_hit(const char *func, uint32_t addr);
static inline uintptr_t recomp_guard_ptr(ptrdiff_t base, uint32_t a,
                                         const char *func)
{
    if (a >= 0xFD000000u)
        recomp_plain_mem_guard_hit(func, a);
    return (uintptr_t)a + (uintptr_t)base;
}
#define RECOMP_GAME_GPTR(addr) recomp_guard_ptr(recomp_mbase, (uint32_t)(addr), __func__)
#else
#define RECOMP_GAME_GPTR(addr) XBOX_PTR(addr)
#endif

#define RECOMP_MEMQ
#define RECOMP_GPTR(addr) RECOMP_GAME_GPTR(addr)

#undef MEM8
#undef MEM16
#undef MEM32
#undef SMEM8
#undef SMEM16
#undef SMEM32
#undef SMEM64
#undef MEMF
#undef MEMD
#define MEM8(addr)   (*(RECOMP_MEMQ recomp_u8  *)RECOMP_GPTR(addr))
#define MEM16(addr)  (*(RECOMP_MEMQ recomp_u16 *)RECOMP_GPTR(addr))
#define MEM32(addr)  (*(RECOMP_MEMQ recomp_u32 *)RECOMP_GPTR(addr))
#define SMEM8(addr)  (*(RECOMP_MEMQ recomp_s8  *)RECOMP_GPTR(addr))
#define SMEM16(addr) (*(RECOMP_MEMQ recomp_s16 *)RECOMP_GPTR(addr))
#define SMEM32(addr) (*(RECOMP_MEMQ recomp_s32 *)RECOMP_GPTR(addr))
#define SMEM64(addr) (*(RECOMP_MEMQ recomp_s64 *)RECOMP_GPTR(addr))
#define MEMF(addr)   (*(RECOMP_MEMQ recomp_f32 *)RECOMP_GPTR(addr))
#define MEMD(addr)   (*(RECOMP_MEMQ recomp_f64 *)RECOMP_GPTR(addr))
#endif /* RECOMP_GENERATED_CODE && RECOMP_PLAIN_MEM */

#endif /* RECOMP_TYPES_H */
