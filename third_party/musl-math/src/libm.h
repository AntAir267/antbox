/* Adapted from musl 1.2.5 src/internal/libm.h (git.musl-libc.org, commit
 * 0784374, MIT, see ../COPYRIGHT) for AntBox's portable x87 maths.
 *
 * Why these files exist: the x87 transcendentals are lifted to sin, cos, tan,
 * atan2, log2, log1p and expm1, and glibc, the UCRT and MinGW's libm do not
 * agree in the last bit. A title's state then depends on the host. One
 * implementation, compiled the same way everywhere (no FMA contraction, no
 * fast-math, SSE2 double evaluation), gives every host the same bits.
 *
 * Changes from upstream, all in this header unless noted:
 * - Only what the copied double-precision files use; the long double,
 *   float and lgamma parts are gone, and so are <endian.h> and fp_arch.h,
 *   which Windows does not have. fp_barrier is the generic volatile one.
 * - Every public and internal name is renamed below (sin -> recomp_sin,
 *   __rem_pio2 -> recomp_musl__rem_pio2, ...), after <math.h>, so nothing
 *   clashes with the host's libm and no compiler treats a call as its
 *   builtin sin (gcc would fold or fuse sin/cos pairs into sincos).
 * - asuint64/asdouble are inline functions over memcpy instead of compound
 *   literal unions: same bits, and any C compiler takes them.
 * - log2.c, log2_data.[ch]: __FP_FAST_FMA is RECOMP_MUSL_FMA, always 0. With
 *   -mfma (or -march=native) gcc defines __FP_FAST_FMA and log2 would take a
 *   different, equally accurate path with different last bits.
 * - log2_data.h includes this header instead of <features.h>; scalbn.c
 *   includes it instead of <math.h>. */
#ifndef RECOMP_MUSL_LIBM_H
#define RECOMP_MUSL_LIBM_H

#include <stdint.h>
#include <string.h>
#include <float.h>
#include <math.h>

/* x87 excess precision (32-bit gcc without -mfpmath=sse) makes double_t long
 * double and changes every result: refuse it rather than drift. */
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD != 0 && FLT_EVAL_METHOD != -1
#error "musl-math needs FLT_EVAL_METHOD 0 (SSE2 doubles); build with -msse2 -mfpmath=sse"
#endif

/* No contraction of a*b+c into an FMA, whatever the build flags say: hosts
 * with and without FMA must round the same way. CMake passes the flags too
 * (-ffp-contract=off, /fp:precise), as gcc ignores the STDC pragma. */
#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)
#elif defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

#define RECOMP_MUSL_FMA 0

#define hidden

/* The names. */
#define sin recomp_sin
#define cos recomp_cos
#define tan recomp_tan
#define atan recomp_atan
#define atan2 recomp_atan2
#define log2 recomp_log2
#define log1p recomp_log1p
#define expm1 recomp_expm1
#define scalbn recomp_musl_scalbn
#define __sin recomp_musl__sin
#define __cos recomp_musl__cos
#define __tan recomp_musl__tan
#define __rem_pio2 recomp_musl__rem_pio2
#define __rem_pio2_large recomp_musl__rem_pio2_large
#define __log2_data recomp_musl__log2_data
#define __math_divzero recomp_musl__math_divzero
#define __math_invalid recomp_musl__math_invalid

/* Support non-nearest rounding mode.  */
#define WANT_ROUNDING 1

/* Helps static branch prediction so hot path can be better optimized.  */
#ifdef __GNUC__
#define predict_true(x) __builtin_expect(!!(x), 1)
#define predict_false(x) __builtin_expect(x, 0)
#else
#define predict_true(x) (x)
#define predict_false(x) (x)
#endif

static inline double eval_as_double(double x)
{
	double y = x;
	return y;
}

/* fp_barrier returns its input, but limits code transformations
   as if it had a side-effect (e.g. observable io) and returned
   an arbitrary value.  */
static inline double fp_barrier(double x)
{
	volatile double y = x;
	return y;
}

static inline void fp_force_evalf(float x)
{
	volatile float y;
	y = x;
}

static inline void fp_force_eval(double x)
{
	volatile double y;
	y = x;
}

static inline void fp_force_evall(long double x)
{
	volatile long double y;
	y = x;
}

#define FORCE_EVAL(x) do {                        \
	if (sizeof(x) == sizeof(float)) {         \
		fp_force_evalf(x);                \
	} else if (sizeof(x) == sizeof(double)) { \
		fp_force_eval(x);                 \
	} else {                                  \
		fp_force_evall(x);                \
	}                                         \
} while(0)

static inline uint64_t recomp_musl_asuint64(double f)
{
	uint64_t i;
	memcpy(&i, &f, sizeof i);
	return i;
}
static inline double recomp_musl_asdouble(uint64_t i)
{
	double f;
	memcpy(&f, &i, sizeof f);
	return f;
}
#define asuint64(f) recomp_musl_asuint64(f)
#define asdouble(i) recomp_musl_asdouble(i)

#define EXTRACT_WORDS(hi,lo,d)                    \
do {                                              \
  uint64_t __u = asuint64(d);                     \
  (hi) = __u >> 32;                               \
  (lo) = (uint32_t)__u;                           \
} while (0)

#define GET_HIGH_WORD(hi,d)                       \
do {                                              \
  (hi) = asuint64(d) >> 32;                       \
} while (0)

#define GET_LOW_WORD(lo,d)                        \
do {                                              \
  (lo) = (uint32_t)asuint64(d);                   \
} while (0)

#define INSERT_WORDS(d,hi,lo)                     \
do {                                              \
  (d) = asdouble(((uint64_t)(hi)<<32) | (uint32_t)(lo)); \
} while (0)

#define SET_HIGH_WORD(d,hi)                       \
  INSERT_WORDS(d, hi, (uint32_t)asuint64(d))

#define SET_LOW_WORD(d,lo)                        \
  INSERT_WORDS(d, asuint64(d)>>32, lo)

double sin(double);
double cos(double);
double tan(double);
double atan(double);
double atan2(double, double);
double log2(double);
double log1p(double);
double expm1(double);
double scalbn(double, int);

hidden int    __rem_pio2_large(double*,double*,int,int,int);
hidden int    __rem_pio2(double,double*);
hidden double __sin(double,double,int);
hidden double __cos(double,double);
hidden double __tan(double,double,int);

/* error handling functions */
hidden double __math_divzero(uint32_t);
hidden double __math_invalid(double);

#endif
