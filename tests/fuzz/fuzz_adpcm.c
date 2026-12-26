/*
 * fuzz_adpcm - the voice processor's IMA ADPCM block decoder
 * (src/apu/apu_adpcm.h) on any block, 1 or 2 channels, into exactly the
 * samples the block holds (1 + 8 per 4 bytes past the header, a channel).
 *
 * Input: [u8 channels] then the block.
 */
#include "fuzz.h"
#include "apu_adpcm.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fz f = { data, size };
    int channels = 1 + (fz_u8(&f) & 1);
    size_t chunks, samples;
    uint8_t *in;
    int16_t *out;

    if (f.n > 65536)
        return 0;
    chunks = f.n >= (size_t)channels * 4 ? (f.n - (size_t)channels * 4) / ((size_t)channels * 4) : 0;
    samples = (1 + chunks * 8) * (size_t)channels;
    in = (uint8_t *)malloc(f.n ? f.n : 1);
    out = (int16_t *)malloc(samples * sizeof *out);
    if (in && out) {
        memcpy(in, f.p, f.n);
        adpcm_decode_block(out, in, f.n, channels);
    }
    free(in);
    free(out);
    return 0;
}
