/* x87 FPREM/FPREM1 (recomp_x87_fprem): the remainder, C2 cleared, and the
 * quotient's low bits in C0 (q2), C3 (q1), C1 (q0), per the Intel SDM's
 * FPREM/FPREM1 pages. Values worked by hand: fprem truncates the quotient,
 * fprem1 rounds it to nearest even. */
#include "recomp_types.h"
#include <stdio.h>

static int failures;

static void check(const char *what, double a, double b, int ieee, double want_r, uint16_t want_cc)
{
    double st0 = a;
    uint16_t cc = 0x0400u | 0x0080u;    /* C2 left set by a loop before; ES kept */
    recomp_x87_fprem(&st0, b, ieee, &cc);
    want_cc |= 0x0080u;
    if (st0 != want_r || cc != want_cc) {
        fprintf(stderr, "FAIL %s: got %g cc=%04x, want %g cc=%04x\n", what, st0, cc, want_r, want_cc);
        failures++;
    }
}

int main(void)
{
    check("fprem 7/2.5 (q 2)",      7.0, 2.5, 0,  2.0, 0x4000);
    check("fprem1 7/2.5 (q 3)",     7.0, 2.5, 1, -0.5, 0x4200);
    check("fprem -7/2.5 (q -2)",   -7.0, 2.5, 0, -2.0, 0x4000);
    check("fprem 10/1 (q 10)",     10.0, 1.0, 0,  0.0, 0x4000);
    check("fprem 5.5/1 (q 5)",      5.5, 1.0, 0,  0.5, 0x0300);
    check("fprem1 5.5/1 (q 6)",     5.5, 1.0, 1, -0.5, 0x4100);
    check("fprem 4.5/1 (q 4)",      4.5, 1.0, 0,  0.5, 0x0100);
    check("fprem 1/3 (q 0)",        1.0, 3.0, 0,  1.0, 0x0000);
    check("fprem 15.25/2 (q 7)",   15.25, 2.0, 0, 1.25, 0x4300);
    if (!failures) printf("x87 fprem: ok\n");
    return failures ? 1 : 0;
}
