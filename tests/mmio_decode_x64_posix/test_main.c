/*
 * mmio_decode_x64_posix - the trapped-MMIO decoder on x86-64 Linux, where it
 * edits a signal handler's ucontext_t rather than a VEH's CONTEXT.
 *
 * tests/mmio_decode covers the opcode table against a Windows CONTEXT and
 * builds only there. This runs here: first as a pure function (gregs[RIP]
 * pointed at hand-encoded bytes), then against a real fault on a PROT_NONE
 * page, which is the only thing that shows the gregs index of each register,
 * RIP written back where the kernel reloads it, and XMM written back through
 * uc_mcontext.fpregs.
 *
 * The cases are the forms taken from apexJCL/xboxrecomp 9247305e (MIT):
 * MOVSX, the accumulator moffs moves, MOVD/MOVQ and MOVUPS/MOVAPS through an
 * XMM register, the 67/segment/F0 prefixes, a legacy prefix after REX, and the
 * length of a SIB with no base ([index*s + disp32]), which was counted 4 bytes
 * short so the trap resumed inside the instruction.
 *
 * Skips (exit 77) on hosts that are not x86-64 Linux.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#if defined(__linux__) && defined(__x86_64__)
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include "mmio_decode.h"

static int failures;
#define CHECK(name, cond) \
    do { if (!(cond)) { printf("FAIL: %s\n", name); failures++; } } while (0)
#define CHECK_U64(name, got, want) \
    do { uint64_t g_=(uint64_t)(got), w_=(uint64_t)(want); \
         if (g_ != w_) { printf("FAIL: %s (got 0x%llX, want 0x%llX)\n", name, \
                   (unsigned long long)g_, (unsigned long long)w_); failures++; } } while (0)

/* gregs slots (REG_*), spelled out as the header does. */
enum { G_RAX = 13, G_RCX = 14, G_RIP = 16 };

/* ---- pure: a recording device and a ucontext with RIP at the bytes ---- */
static struct {
    uint32_t off; uint64_t val; int size; int reads, writes;
    uint64_t next_read;
} dev;

static uint64_t t_read(void *d, uint32_t off, int size)
{
    (void)d; dev.off = off; dev.size = size; dev.reads++;
    return dev.next_read;
}
static void t_write(void *d, uint32_t off, uint64_t v, int size)
{
    (void)d; dev.off = off; dev.val = v; dev.size = size; dev.writes++;
}

static ucontext_t uc;

static uint8_t *xmm(int r) { return (uint8_t *)&uc.__fpregs_mem._xmm[r]; }

static int run_rd(const uint8_t *code, size_t len, uint64_t next_read)
{
    int r;
    uint64_t start = (uint64_t)(uintptr_t)code;
    memset(&dev, 0, sizeof dev);
    dev.next_read = next_read;
    uc.uc_mcontext.gregs[G_RIP] = (greg_t)start;
    r = mmio_emulate(&uc, 0x54, NULL, t_read, t_write);
    if (r && (uint64_t)uc.uc_mcontext.gregs[G_RIP] - start != len) {
        printf("FAIL: Rip advanced %llu, instruction is %llu bytes\n",
               (unsigned long long)((uint64_t)uc.uc_mcontext.gregs[G_RIP] - start),
               (unsigned long long)len);
        failures++;
    }
    return r;
}
static int run(const uint8_t *code, size_t len) { return run_rd(code, len, 0); }

#define RCX uc.uc_mcontext.gregs[G_RCX]
#define RAX uc.uc_mcontext.gregs[G_RAX]

static void pure_cases(void)
{
    memset(&uc, 0, sizeof uc);
    uc.uc_mcontext.fpregs = &uc.__fpregs_mem;

    /* movsx ecx, byte [rax] / word [rax] -- 0F BE 08, 0F BF 08. */
    { const uint8_t b[] = { 0x0F, 0xBE, 0x08 };
      const uint8_t w[] = { 0x0F, 0xBF, 0x08 };
      RCX = -1;
      CHECK("movsx r32,m8 handled", run_rd(b, sizeof b, 0x80));
      CHECK_U64("movsx r32,m8 value", RCX, 0xFFFFFF80ULL);
      CHECK_U64("movsx m8 read size", dev.size, 1);
      CHECK("movsx r32,m16 handled", run_rd(w, sizeof w, 0x8001));
      CHECK_U64("movsx r32,m16 value", RCX, 0xFFFF8001ULL); }
    /* movsx rcx, word [rax] -- 48 0F BF 08. */
    { const uint8_t c[] = { 0x48, 0x0F, 0xBF, 0x08 };
      RCX = 0;
      CHECK("movsx r64,m16 handled", run_rd(c, sizeof c, 0xFFFE));
      CHECK_U64("movsx r64,m16 value", RCX, 0xFFFFFFFFFFFFFFFEULL); }
    /* movzx still zero-extends -- 0F B6 08. */
    { const uint8_t c[] = { 0x0F, 0xB6, 0x08 };
      RCX = -1;
      CHECK("movzx r32,m8 handled", run_rd(c, sizeof c, 0x91));
      CHECK_U64("movzx zero-extends", RCX, 0x91); }

    /* A0-A3 with a 64-bit moffs; 67 makes it 4 bytes. */
    { const uint8_t ld[]   = { 0xA1, 1, 2, 3, 4, 5, 6, 7, 8 };
      const uint8_t st[]   = { 0xA2, 1, 2, 3, 4, 5, 6, 7, 8 };
      const uint8_t ld67[] = { 0x67, 0xA1, 1, 2, 3, 4 };
      const uint8_t ldq[]  = { 0x48, 0xA1, 1, 2, 3, 4, 5, 6, 7, 8 };
      RAX = -1;
      CHECK("mov eax,moffs handled", run_rd(ld, sizeof ld, 0x12345678));
      CHECK_U64("mov eax,moffs value", RAX, 0x12345678ULL);
      RAX = 0x99;
      CHECK("mov moffs,al handled", run(st, sizeof st));
      CHECK_U64("mov moffs,al value", dev.val, 0x99);
      CHECK_U64("mov moffs,al size", dev.size, 1);
      CHECK("67 mov eax,moffs32 handled", run_rd(ld67, sizeof ld67, 7));
      CHECK_U64("67 mov eax,moffs32 value", RAX, 7);
      CHECK("mov rax,moffs handled", run_rd(ldq, sizeof ldq, 0x1122334455667788ULL));
      CHECK_U64("mov rax,moffs size", dev.size, 8); }

    /* MOVD/MOVQ through XMM1. A load zeroes the rest; without 66 it is MMX. */
    { const uint8_t ld[]  = { 0x66, 0x0F, 0x6E, 0x08 };
      const uint8_t st[]  = { 0x66, 0x0F, 0x7E, 0x08 };
      const uint8_t stq[] = { 0x66, 0x48, 0x0F, 0x7E, 0x08 };
      const uint8_t ldq[] = { 0xF3, 0x0F, 0x7E, 0x08 };
      const uint8_t mmx[] = { 0x0F, 0x6E, 0x08 };
      uint64_t lo, hi;
      memset(xmm(1), 0xEE, 16);
      CHECK("movd xmm,m32 handled", run_rd(ld, sizeof ld, 0xCAFEF00D));
      memcpy(&lo, xmm(1), 8); memcpy(&hi, xmm(1) + 8, 8);
      CHECK_U64("movd xmm,m32 low", lo, 0xCAFEF00DULL);
      CHECK_U64("movd xmm,m32 zeroes the rest", hi, 0);
      CHECK("movd m32,xmm handled", run(st, sizeof st));
      CHECK_U64("movd m32,xmm value", dev.val, 0xCAFEF00D);
      CHECK_U64("movd m32,xmm size", dev.size, 4);
      lo = 0x0123456789ABCDEFULL; memcpy(xmm(1), &lo, 8);
      CHECK("movq m64,xmm handled", run(stq, sizeof stq));
      CHECK_U64("movq m64,xmm value", dev.val, 0x0123456789ABCDEFULL);
      CHECK("movq xmm,m64 handled", run_rd(ldq, sizeof ldq, 0x1111222233334444ULL));
      memcpy(&lo, xmm(1), 8);
      CHECK_U64("movq xmm,m64 value", lo, 0x1111222233334444ULL);
      CHECK_U64("movq xmm,m64 size", dev.size, 8);
      CHECK("movd mm,m32 refused", run(mmx, sizeof mmx) == 0); }

    /* MOVUPS/MOVAPS through XMM2 as four dwords; MOVSS refused. */
    { const uint8_t ld[] = { 0x0F, 0x10, 0x10 };
      const uint8_t st[] = { 0x0F, 0x29, 0x10 };
      const uint8_t ss[] = { 0xF3, 0x0F, 0x10, 0x10 };
      uint32_t d[4];
      CHECK("movups xmm,m128 handled", run_rd(ld, sizeof ld, 0xA5A5A5A5));
      CHECK_U64("movups four reads", dev.reads, 4);
      CHECK_U64("movups last read offset", dev.off, 0x54 + 12);
      memcpy(d, xmm(2), 16);
      CHECK("movups fills all four lanes", d[0] == 0xA5A5A5A5 && d[3] == 0xA5A5A5A5);
      d[3] = 0x76543210; memcpy(xmm(2), d, 16);
      CHECK("movaps m128,xmm handled", run(st, sizeof st));
      CHECK_U64("movaps four writes", dev.writes, 4);
      CHECK_U64("movaps last lane", dev.val, 0x76543210);
      CHECK("movss refused", run(ss, sizeof ss) == 0); }

    /* Prefixes: FS override, LOCK on an RMW, and 66 after REX cancels REX. */
    { const uint8_t fs[] = { 0x64, 0x8B, 0x08 };
      const uint8_t lk[] = { 0xF0, 0x83, 0x00, 0x01 };
      const uint8_t rx[] = { 0x48, 0x66, 0x89, 0x08 };
      RCX = -1;
      CHECK("fs: mov r,m handled", run_rd(fs, sizeof fs, 0x42));
      CHECK_U64("fs: mov r,m value", RCX, 0x42);
      CHECK("lock add m,imm8 handled", run_rd(lk, sizeof lk, 0x41));
      CHECK_U64("lock add m,imm8 value", dev.val, 0x42);
      RCX = 0x1234;
      CHECK("REX then 66 handled", run(rx, sizeof rx));
      CHECK_U64("REX cancelled by 66: size", dev.size, 2); }

    /* mov ecx, [rcx*1 + disp32] -- 8B 0C 0D + disp32 (SIB, no base): 7
     * bytes. And mov ecx, [disp32] via SIB 25. */
    { const uint8_t c[]  = { 0x8B, 0x0C, 0x0D, 0x00, 0x10, 0x00, 0x00 };
      const uint8_t c2[] = { 0x8B, 0x0C, 0x25, 0x00, 0x10, 0x00, 0x00 };
      CHECK("mov r,[idx+disp32] handled", run_rd(c, sizeof c, 1));
      CHECK("mov r,[disp32] via SIB handled", run_rd(c2, sizeof c2, 1)); }

    /* Still refused: string load, register-only 0F forms. */
    { const uint8_t lods[] = { 0xAD };
      const uint8_t rr[]   = { 0x0F, 0xB6, 0xC1 };
      CHECK("lodsd refused", run(lods, sizeof lods) == 0);
      CHECK("movzx r,r refused", run(rr, sizeof rr) == 0); }
}

/* ---- a real fault on a PROT_NONE page ---- */
#define WIN 0x4000u
static uint8_t *win;
static uint8_t model[WIN];
static int unknown;

static uint64_t m_rd(void *d, uint32_t off, int size)
{ uint64_t v = 0; memcpy(&v, (uint8_t *)d + off, (size_t)size); return v; }
static void m_wr(void *d, uint32_t off, uint64_t v, int size)
{ memcpy((uint8_t *)d + off, &v, (size_t)size); }

static void handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t f = (uintptr_t)si->si_addr;
    if (f >= (uintptr_t)win && f < (uintptr_t)win + WIN) {
        if (mmio_emulate_host(ucv, (uint32_t)(f - (uintptr_t)win), model, m_rd, m_wr))
            return;
        unknown++;
    }
    signal(sig, SIG_DFL);
}

static void fault_cases(void)
{
    struct sigaction sa;
    win = mmap(NULL, WIN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (win == MAP_FAILED) { perror("mmap"); failures++; return; }
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    {
        uint64_t s8 = 0, s16 = 0;
        model[0xD0] = 0x80;
        *(uint16_t *)(model + 0xD2) = 0x8001;
        __asm__ volatile("movsbl (%1), %k0" : "=r"(s8) : "r"(win + 0xD0) : "memory");
        __asm__ volatile("movswl (%1), %k0" : "=r"(s16) : "r"(win + 0xD2) : "memory");
        CHECK_U64("fault: movsbl", s8, 0xFFFFFF80u);
        CHECK_U64("fault: movswl", s16, 0xFFFF8001u);
        *(uint32_t *)(model + 0xD4) = 41;
        __asm__ volatile("lock addl $1, (%0)" : : "r"(win + 0xD4) : "memory", "cc");
        CHECK_U64("fault: lock addl", *(uint32_t *)(model + 0xD4), 42);
    }
    {
        uint32_t lanes[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
        uint32_t back[4] = { 0 };
        uint32_t d = 0;
        *(uint32_t *)(model + 0xE0) = 0xCAFEF00Du;
        __asm__ volatile("movd (%1), %%xmm1\n\tmovd %%xmm1, %0"
                         : "=r"(d) : "r"(win + 0xE0) : "xmm1", "memory");
        CHECK_U64("fault: movd xmm load", d, 0xCAFEF00Du);
        __asm__ volatile("movups (%0), %%xmm3\n\tmovups %%xmm3, (%1)"
                         : : "r"(lanes), "r"(win + 0x100) : "xmm3", "memory");
        CHECK_U64("fault: movups store lane 3", *(uint32_t *)(model + 0x10C), 0x44444444u);
        __asm__ volatile("movups (%0), %%xmm4\n\tmovups %%xmm4, (%1)"
                         : : "r"(win + 0x100), "r"(back) : "xmm4", "memory");
        CHECK_U64("fault: movups load lane 3", back[3], 0x44444444u);
    }
    {
        /* [index*4 + disp32] with no base (SIB base 5, mod 0; disp32 = 0
         * here, the index carries the address). The instruction after it
         * must run: resuming 4 bytes short lands on the disp32's zeros. */
        uint64_t got = 0, after = 0;
        *(uint32_t *)(model + 0x40) = 0x5EED;
        __asm__ volatile("movl 0(,%2,4), %k0\n\tmovl $7, %k1"
                         : "=&r"(got), "=&r"(after)
                         : "r"(((uintptr_t)win + 0x40) / 4) : "memory");
        CHECK_U64("fault: [idx*4+disp32] value", got, 0x5EED);
        CHECK_U64("fault: [idx*4+disp32] resumes at the next insn", after, 7);
    }
    CHECK_U64("fault: nothing refused", unknown, 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("mmio_decode_x64_posix: running\n");
    pure_cases();
    fault_cases();
    if (failures == 0) {
        printf("mmio_decode_x64_posix: ALL PASS\n");
        return 0;
    }
    printf("mmio_decode_x64_posix: %d FAILURE(S)\n", failures);
    return 1;
}
#else
int main(void)
{
    printf("mmio_decode_x64_posix: not x86-64 Linux, skipped\n");
    return 77;
}
#endif
