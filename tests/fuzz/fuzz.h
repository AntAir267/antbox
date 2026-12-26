/*
 * fuzz.h - what every harness in tests/fuzz shares: a reader that takes
 * fields from the front of the input (zeros once it runs out), and the
 * libFuzzer entry point's prototype.
 */
#ifndef ANTBOX_FUZZ_H
#define ANTBOX_FUZZ_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct {
    const uint8_t *p;
    size_t n;
} fz;

static inline uint8_t fz_u8(fz *f)
{
    uint8_t v = 0;
    if (f->n) {
        v = *f->p++;
        f->n--;
    }
    return v;
}

static inline uint16_t fz_u16(fz *f)
{
    uint16_t lo = fz_u8(f);
    return (uint16_t)(lo | (uint16_t)fz_u8(f) << 8);
}

static inline uint32_t fz_u32(fz *f)
{
    uint32_t lo = fz_u16(f);
    return lo | (uint32_t)fz_u16(f) << 16;
}

/* Up to n bytes into out (the rest zeros); how many came from the input. */
static inline size_t fz_take(fz *f, void *out, size_t n)
{
    size_t k = n < f->n ? n : f->n;
    if (k)
        memcpy(out, f->p, k);
    if (n > k)
        memset((uint8_t *)out + k, 0, n - k);
    f->p += k;
    f->n -= k;
    return k;
}

#endif
