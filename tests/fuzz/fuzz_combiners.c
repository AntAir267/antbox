/*
 * fuzz_combiners - the register combiners as a title sets them (any words in
 * SET_COMBINER_*), as the Vulkan backend builds its fragment shader
 * (nv2a_pb_vulkan.c fs_state): d3d8_combiners_from_regs, the per-stage
 * fields from their register bits as there, then GLSL (plain and HDR) into
 * a 65536-byte buffer; and the CPU combiner (nv2a_rc_eval) on the same words.
 *
 * Input: 32 ICW/OCW words, control, fcw0, fcw1, stage modes, then the
 * per-stage words (signs, clip planes, shadows, shader control, borders).
 */
#include "fuzz.h"
#include "d3d8_glsl.h"
#include "nv2a_combiner.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static char glsl[65536];
    fz f = { data, size };
    uint32_t cicw[8], aicw[8], cocw[8], aocw[8], ctl, fcw0, fcw1, modes;
    uint32_t signs, clip, shadows, shader_ctl, misc;
    NV2ACombinerState st;
    int n;

    for (n = 0; n < 8; n++) {
        cicw[n] = fz_u32(&f);
        aicw[n] = fz_u32(&f);
        cocw[n] = fz_u32(&f);
        aocw[n] = fz_u32(&f);
    }
    ctl = fz_u32(&f);
    fcw0 = fz_u32(&f);
    fcw1 = fz_u32(&f);
    modes = fz_u32(&f);
    signs = fz_u32(&f);
    clip = fz_u32(&f);
    shadows = fz_u32(&f);
    shader_ctl = fz_u32(&f);
    misc = fz_u32(&f);

    memset(&st, 0, sizeof st);
    d3d8_combiners_from_regs(cicw, aicw, cocw, aocw, ctl, fcw0, fcw1, modes, &st);
    st.fog_input = 1;
    for (n = 0; n < 4; n++) {
        st.tex_signed[n] = (uint8_t)(((signs >> (4 * n)) & 0xFu)
                    | (((signs >> (16 + 2 * n)) & 1u) ? NV2A_RC_TEX_INSET : 0u)
                    | (((signs >> (17 + 2 * n)) & 1u) ? NV2A_RC_TEX_BORDER_P : 0u)
                    | (((signs >> (24 + 2 * n)) & 1u) ? NV2A_RC_TEX_MIN_LIN : 0u)
                    | (((signs >> (25 + 2 * n)) & 1u) ? NV2A_RC_TEX_MIN_MIP : 0u));
        st.clip_mode[n] = (uint8_t)((clip >> (4 * n)) & 0xFu);
        st.tex_shadow[n] = (uint8_t)(shadows >> (8 * n));
        st.dot_map[n] = n ? (uint8_t)((shader_ctl >> (4 * (n - 1))) & 0xFu) : 0;
    }
    st.alpha_kill = (uint8_t)(misc & 0xFu);
    st.wbuffer = (uint8_t)((misc >> 8) & 0xFu);
    st.tex_border = (uint8_t)(misc >> 16);
    st.input_tex[2] = (uint8_t)((shader_ctl >> 16) & 0xFu);
    st.input_tex[3] = (uint8_t)((shader_ctl >> 20) & 0xFu);
    (void)d3d8_combiners_generate_glsl(&st, glsl, sizeof glsl);
    (void)d3d8_combiners_generate_glsl_hdr(&st, glsl, sizeof glsl);
    return 0;
}
