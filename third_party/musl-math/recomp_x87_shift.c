/* AntBox's own (MIT, LICENSE at the root), not musl's: the x87 66-bit-pi
 * correction (recomp_x87_shift, templates/runtime/recomp_types.h) out of
 * line, so it is compiled here with contraction off rather than with
 * whatever flags the game's generated code uses. Portable maths only. */
#define RECOMP_PORTABLE_MATH 1
#define RECOMP_X87_SHIFT_DEFINE 1
#include "recomp_types.h"
