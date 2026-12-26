/*
 * vsh_hw_gpu: the hardware records (tests/nv2a_vsh/hw, measured on a real
 * Xbox) run as vertex programs on this machine's GPU, through the GLSL the
 * Vulkan backend and the native renderer draw with.
 *
 * Each record is built as tests/nv2a_vsh/nv2a_vsh_hw_test.c builds it for the
 * CPU interpreter (hw/hw_programs.h). The GLSL has no constant writes, so
 * the instruction that writes the record's result (c[184..191], or oD0 for
 * ARL) writes oT0 instead and the program's other constant writes are
 * dropped; nothing in these programs reads them back. The program then goes
 * through d3d8_vsh_parse and d3d8_vsh_generate_glsl with the backends' flags
 * (nvk_vsh_glsl_flags), glslang (nvk_glsl_spirv) and the driver, on the
 * device both backends use (nvk_core). One point per record, at its own
 * pixel of an R32G32B32A32_UINT target; the fragment shader writes oT0's
 * bits as they arrive (flat), so the comparison is bit for bit, as the CPU
 * test's.
 *
 * Every record runs under each configuration (the backends', vsh_exact,
 * vsh_fc=0 and both); per group and per op, the counts of exact, approximate
 * (hw_approx: the ILU's own 2^x, log2 and 1/sqrt approximations), known
 * (hw_known) and other mismatches, and of those the ones the fast forms
 * leave to vsh_exact (left_to_exact). Then 2048 ordinary-valued MAC ops
 * against the CPU interpreter (build_rnd).
 *
 * Returns the mismatches the counted configurations have beyond what they
 * are held to (MoltenVK: reported only), -1 when there is no device.
 *
 * vsh_hw_cost (the argument vshcost) is not a test: typical programs
 * compiled under each configuration, the compile time printed, the
 * instructions for RADV_DEBUG=shaders.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nv2a_vk_core.h"
#include "nv2a_vk_glsl.h"
#include "d3d8_glsl.h"
#include "d3d8_vsh_parse.h"
#include "nv2a_vsh_cpu.h"
#include "hw_programs.h"

#define TW 64u                       /* target: one pixel per record */
#define TH 32u
#define CSTRIDE (NV2A_VS_MAX_CONSTANTS * 16u)
#define VSTRIDE (NV2A_VS_MAX_INPUTS * 16u)
#define NREC ((int)(sizeof k_hw_records / sizeof k_hw_records[0]))
#define MAXPIPE 512

static const char k_fs[] =
    "#version 450\n"
    "layout(location = 2) flat in vec4 i_t0;\n"
    "layout(location = 0) out uvec4 o;\n"
    "void main() { o = floatBitsToUint(i_t0); }\n";

static const struct nvk_core *C;
static VkDescriptorSetLayout s_dsl;
static VkPipelineLayout s_pl;
static VkShaderModule s_fs;

static double s_t_spv;               /* the last pipeline's glslang time, ms */

/* This thread's CPU time, ms: glslang and the driver compile on it, and it
 * counts less of what else the machine runs than the wall clock. */
static double ms_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static struct {
    char *glsl;
    uint16_t inputs;
    VkPipeline p;
} s_pipe[MAXPIPE];
static int s_npipe;

/* The result's instruction writes oT0; the other constant and output writes
 * (but oPos) are dropped. */
static void route(const HwWhere *w)
{
    int i;
    for (i = 0; i < hw_n; i++) {
        uint32_t *s = hw_prog[i];
        uint32_t out = get(s, 3, 11, 1), addr = get(s, 3, 3, 8);
        if (!get(s, 3, 12, 4) || (out && addr == NV2A_VSH_O_POS))
            continue;
        if ((int)out == w->is_out && (int)addr == w->idx) {
            put(s, 3, 11, 1, 1);
            put(s, 3, 3, 8, NV2A_VSH_O_T0);
        } else {
            put(s, 3, 12, 4, 0);
        }
    }
}

static VkShaderModule module(enum nvk_stage st, const char *src)
{
    static char err[16384];
    const uint32_t *w;
    size_t n;
    int compiled;
    VkShaderModuleCreateInfo ci;
    VkShaderModule m = VK_NULL_HANDLE;
    if (!nvk_glsl_spirv(st, src, &w, &n, &compiled, err, sizeof err)) {
        fprintf(stderr, "[vsh-hw-gpu] glslang: %s\n%s\n", err, src);
        return VK_NULL_HANDLE;
    }
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = n * 4;
    ci.pCode = w;
    if (vkCreateShaderModule(C->dev, &ci, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

static VkPipeline pipeline(const char *glsl, uint16_t inputs)
{
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb;
    VkVertexInputAttributeDescription va[NV2A_VS_MAX_INPUTS];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds;
    VkFormat fmt = VK_FORMAT_R32G32B32A32_UINT;
    VkPipelineRenderingCreateInfo ri;
    VkGraphicsPipelineCreateInfo gp;
    VkShaderModule vs;
    VkPipeline p = VK_NULL_HANDLE;
    int i, n = 0;

    for (i = 0; i < s_npipe; i++)
        if (!strcmp(s_pipe[i].glsl, glsl))
            return s_pipe[i].p;
    s_t_spv = ms_now();
    if (s_npipe == MAXPIPE || !(vs = module(NVK_STAGE_VERTEX, glsl)))
        return VK_NULL_HANDLE;
    memset(st, 0, sizeof st);
    for (i = 0; i < 2; i++) {
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].pName = "main";
    }
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = s_fs;
    vb.binding = 0;
    vb.stride = VSTRIDE;
    vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (inputs & (1u << i)) {
            va[n].location = (uint32_t)n;
            va[n].binding = 0;
            va[n].format = VK_FORMAT_R32G32B32A32_SFLOAT;
            va[n].offset = (uint32_t)i * 16u;
            n++;
        }
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = (uint32_t)n;
    vi.pVertexAttributeDescriptions = va;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = 0xF;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &fmt;
    memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &ri;
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = s_pl;
    s_t_spv = ms_now() - s_t_spv;
    if (vkCreateGraphicsPipelines(C->dev, VK_NULL_HANDLE, 1, &gp, NULL, &p) != VK_SUCCESS)
        p = VK_NULL_HANDLE;
    vkDestroyShaderModule(C->dev, vs, NULL);
    if (p) {
        s_pipe[s_npipe].glsl = strdup(glsl);
        s_pipe[s_npipe].inputs = inputs;
        s_pipe[s_npipe].p = p;
        s_npipe++;
    }
    return p;
}

static int setup(void)
{
    VkDescriptorSetLayoutBinding b[2];
    VkDescriptorSetLayoutCreateInfo dl;
    VkPipelineLayoutCreateInfo pl;
    memset(b, 0, sizeof b);
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    b[1] = b[0];
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    memset(&dl, 0, sizeof dl);
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 2;
    dl.pBindings = b;
    if (vkCreateDescriptorSetLayout(C->dev, &dl, NULL, &s_dsl) != VK_SUCCESS)
        return 0;
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &s_dsl;
    if (vkCreatePipelineLayout(C->dev, &pl, NULL, &s_pl) != VK_SUCCESS)
        return 0;
    return (s_fs = module(NVK_STAGE_FRAGMENT, k_fs)) != VK_NULL_HANDLE;
}

/* Cases 0..n-1, each built by build(i, &where) into hw_prog, hw_cst and
 * hw_in (0: none), under `flags`; their result bits in got[] (0xDEADBEEF:
 * not drawn). 0 on a Vulkan failure. */
static int run_all(unsigned flags, int n, int (*build)(int, HwWhere *), uint32_t *got,
                   int *built)
{
    static int comp[TW * TH];
    static NV2AVshProgram parsed;
    static char glsl[65536];
    struct nvk_buffer ubo, vpc, vtx, rb;
    struct nvk_image tgt;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb;
    VkFence fence = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet set;
    int i, ok = 0;

    memset(&ubo, 0, sizeof ubo); memset(&vpc, 0, sizeof vpc);
    memset(&vtx, 0, sizeof vtx); memset(&rb, 0, sizeof rb);
    memset(&tgt, 0, sizeof tgt);
    {
        const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                       | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (!nvk_buffer_new(&ubo, (VkDeviceSize)n * CSTRIDE,
                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hv, 0)
                || !nvk_buffer_new(&vpc, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hv, 0)
                || !nvk_buffer_new(&vtx, (VkDeviceSize)n * VSTRIDE,
                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hv, 0)
                || !nvk_buffer_new(&rb, TW * TH * 16u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   hv, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                || !nvk_image_new(&tgt, VK_FORMAT_R32G32B32A32_UINT, TW, TH, 1,
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                  | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  VK_IMAGE_ASPECT_COLOR_BIT))
            goto out;
    }
    /* VpConsts (d3d8_glsl.h): every point at the viewport's centre, z 0,
     * point size 1 (pt.x, times pt.z), no fog, no specular, no clip range. */
    {
        float *f = (float *)vpc.map;
        memset(vpc.map, 0, 256);
        f[5 * 4 + 0] = 1.0f;          /* pt.x */
        f[5 * 4 + 2] = 1.0f;          /* pt.z */
    }
    {
        VkDescriptorPoolSize ps[2] = {
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 },
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 } };
        VkDescriptorPoolCreateInfo pci;
        VkDescriptorSetAllocateInfo ai;
        VkDescriptorBufferInfo bi[2];
        VkWriteDescriptorSet wr[2];
        memset(&pci, 0, sizeof pci);
        pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pci.maxSets = 1;
        pci.poolSizeCount = 2;
        pci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(C->dev, &pci, NULL, &dp) != VK_SUCCESS)
            goto out;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = dp;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &s_dsl;
        if (vkAllocateDescriptorSets(C->dev, &ai, &set) != VK_SUCCESS)
            goto out;
        bi[0].buffer = ubo.buf; bi[0].offset = 0; bi[0].range = CSTRIDE;
        bi[1].buffer = vpc.buf; bi[1].offset = 0; bi[1].range = 256;
        memset(wr, 0, sizeof wr);
        for (i = 0; i < 2; i++) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = set;
            wr[i].dstBinding = (uint32_t)i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                     : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            wr[i].pBufferInfo = &bi[i];
        }
        vkUpdateDescriptorSets(C->dev, 2, wr, 0, NULL);
    }
    {
        VkCommandPoolCreateInfo pci;
        VkCommandBufferAllocateInfo ai;
        VkFenceCreateInfo fi;
        VkCommandBufferBeginInfo bi;
        memset(&pci, 0, sizeof pci);
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.queueFamilyIndex = C->qfam;
        if (vkCreateCommandPool(C->dev, &pci, NULL, &pool) != VK_SUCCESS)
            goto out;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkAllocateCommandBuffers(C->dev, &ai, &cb) != VK_SUCCESS
                || vkCreateFence(C->dev, &fi, NULL, &fence) != VK_SUCCESS)
            goto out;
        memset(&bi, 0, sizeof bi);
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);
    }
    nvk_image_to(cb, &tgt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    {
        VkRenderingAttachmentInfo ca;
        VkRenderingInfo ri;
        VkDeviceSize zero = 0;
        VkPipeline bound = VK_NULL_HANDLE;
        memset(&ca, 0, sizeof ca);
        ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca.imageView = tgt.view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        for (i = 0; i < 4; i++)
            ca.clearValue.color.uint32[i] = 0xDEADBEEFu;
        memset(&ri, 0, sizeof ri);
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea.extent.width = TW;
        ri.renderArea.extent.height = TH;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindVertexBuffers(cb, 0, 1, &vtx.buf, &zero);
        for (i = 0; i < n; i++) {
            HwWhere w;
            VkPipeline p;
            VkViewport v;
            VkRect2D sc;
            uint32_t off = (uint32_t)i * CSTRIDE;
            built[i] = 0;
            if (!build(i, &w))
                continue;
            comp[i] = w.comp;
            route(&w);
            d3d8_vsh_parse(&hw_prog[0][0], hw_n, &parsed);
            if (d3d8_vsh_generate_glsl(&parsed, flags, glsl, (int)sizeof glsl) <= 0
                    || !(p = pipeline(glsl, parsed.inputs_read)))
                continue;
            built[i] = 1;
            memcpy((uint8_t *)ubo.map + off, hw_cst, CSTRIDE);
            memcpy((uint8_t *)vtx.map + (size_t)i * VSTRIDE, hw_in, VSTRIDE);
            if (p != bound) {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                bound = p;
            }
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pl, 0, 1, &set,
                                    1, &off);
            v.x = (float)((uint32_t)i % TW);
            v.y = (float)((uint32_t)i / TW);
            v.width = v.height = 1.0f;
            v.minDepth = 0.0f;
            v.maxDepth = 1.0f;
            sc.offset.x = (int32_t)v.x;
            sc.offset.y = (int32_t)v.y;
            sc.extent.width = sc.extent.height = 1;
            vkCmdSetViewport(cb, 0, 1, &v);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdDraw(cb, 1, 1, (uint32_t)i, 0);
        }
        vkCmdEndRendering(cb);
    }
    nvk_image_to(cb, &tgt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    {
        VkBufferImageCopy r;
        VkMemoryBarrier2 mb;
        VkDependencyInfo di;
        VkSubmitInfo si;
        VkResult res;
        memset(&r, 0, sizeof r);
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.imageSubresource.layerCount = 1;
        r.imageExtent.width = TW;
        r.imageExtent.height = TH;
        r.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(cb, tgt.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &r);
        memset(&mb, 0, sizeof mb);
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        memset(&di, 0, sizeof di);
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb, &di);
        vkEndCommandBuffer(cb);
        memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        nvk_queue_lock();
        res = vkQueueSubmit(C->queue, 1, &si, fence);
        nvk_queue_unlock();
        if (res != VK_SUCCESS
                || vkWaitForFences(C->dev, 1, &fence, VK_TRUE, 10000000000ull) != VK_SUCCESS)
            goto out;
    }
    for (i = 0; i < n; i++)
        got[i] = ((const uint32_t *)rb.map)[(size_t)i * 4 + (size_t)comp[i]];
    ok = 1;
out:
    if (fence) vkDestroyFence(C->dev, fence, NULL);
    if (pool) vkDestroyCommandPool(C->dev, pool, NULL);
    if (dp) vkDestroyDescriptorPool(C->dev, dp, NULL);
    nvk_image_free(&tgt);
    nvk_buffer_free(&rb);
    nvk_buffer_free(&vtx);
    nvk_buffer_free(&vpc);
    nvk_buffer_free(&ubo);
    return ok;
}

static int build_record(int i, HwWhere *w)
{
    return hw_build(&k_hw_records[i], w);
}

/* ARL just below an integer (hw_programs.h k_arl_rule): floor, no bias. */
#define NARL ((int)(sizeof k_arl_rule / sizeof k_arl_rule[0]))
static int build_arl(int i, HwWhere *w)
{
    return hw_build(&k_arl_rule[i], w);
}

static int report_arl(const uint32_t *got, const int *built)
{
    int i, bad = 0;
    for (i = 0; i < NARL; i++) {
        const HwRecord *e = &k_arl_rule[i];
        if (built[i] && got[i] == hw_expected(e))
            continue;
        bad++;
        fprintf(stderr, "    ARL [%s]: got 0x%08X, want c[%d] 0x%08X%s\n", e->case_name,
                got[i], e->hw_addr, hw_expected(e), built[i] ? "" : " (no program)");
    }
    fprintf(stderr, "  ARL rule (floor, no bias): %d of %d differ\n", bad, NARL);
    return bad;
}

/* What a configuration is held to: every record (0, the exact forms), or
 * all but the rules d3d8_vsh_glsl.c leaves to vsh_exact (HOLD_FAST: the
 * fast forms), and without the device's float controls the denormal cases
 * (HOLD_NO_FTZ) and the signed zeros (HOLD_NO_SZ) too. */
enum { HOLD_ALL = 0, HOLD_FAST = 1, HOLD_NO_FTZ = 2, HOLD_NO_SZ = 4 };

/* A mismatch the fast forms may have: a NaN that is not 0x7FFFFFFF, or a
 * case at the float's range (saturation to FLT_MAX); a denormal case without
 * the device's flush; -0 without its SignedZeroInfNanPreserve. */
static int left_to_exact(const HwRecord *e, uint32_t got, uint32_t want, int hold)
{
    if (!(hold & HOLD_FAST))
        return 0;
    if (want == 0x7FFFFFFFu && (got & 0x7FFFFFFFu) > 0x7F800000u)
        return 1;
    if (strstr(e->case_name, "FLT_MAX"))
        return 1;
    if ((hold & HOLD_NO_FTZ)
            && (strstr(e->case_name, "denormal") || strstr(e->case_name, "2^-126")))
        return 1;
    return (hold & HOLD_NO_SZ) && strstr(e->case_name, "-0") != NULL;
}

/* Counts for `name`, per group and per op; returns the mismatches beyond
 * what `hold` allows. */
static int report(const char *name, const uint32_t *got, const int *built, int verbose,
                  int hold)
{
    static const char *const groups[] = { "mov", "mac", "ilu", "paths", "fog_chain" };
    static const char *ops[64];
    static int op_bad[64], op_n[64];
    int nops = 0, g, i, j, tot_ex = 0, tot_ap = 0, tot_kn = 0, tot_bad = 0, tot_left = 0;

    memset(op_bad, 0, sizeof op_bad);
    memset(op_n, 0, sizeof op_n);
    fprintf(stderr, "[vsh-hw-gpu] %s:\n", name);
    for (g = 0; g < (int)(sizeof groups / sizeof groups[0]); g++) {
        int count = 0, ex = 0, ap = 0, kn = 0, bad = 0, left = 0;
        for (i = 0; i < NREC; i++) {
            const HwRecord *e = &k_hw_records[i];
            uint32_t want = hw_expected(e);
            const char *opn = e->op;
            if (strcmp(e->group, groups[g]))
                continue;
            /* paths / fog_chain: "attr X" and "const X" as one op X */
            if (starts(opn, "attr ")) opn += 5;
            else if (starts(opn, "const ")) opn += 6;
            for (j = 0; j < nops && strcmp(ops[j], opn); j++)
                ;
            if (j == nops && nops < 64)
                ops[nops++] = opn;
            count++;
            if (j < 64)
                op_n[j]++;
            if (built[i] && got[i] == want) {
                ex++;
                continue;
            }
            if (built[i] && hw_approx(e, got[i], want)) {
                ap++;
                continue;
            }
            if (built[i] && hw_known(e)) {
                kn++;
                continue;
            }
            bad++;
            if (j < 64)
                op_bad[j]++;
            if (built[i] && left_to_exact(e, got[i], want, hold))
                left++;
            if (verbose)
                fprintf(stderr, "    %s [%s].%c: got 0x%08X, hw 0x%08X%s\n", e->op,
                        e->case_name, "xyzw"[e->component], got[i], want,
                        !built[i] ? " (no program)"
                        : left_to_exact(e, got[i], want, hold) ? " (vsh_exact's)" : "");
        }
        fprintf(stderr, "  %-10s %4d records: %4d exact, %3d approximate, %d known, %3d other"
                " (%d of them vsh_exact's)\n", groups[g], count, ex, ap, kn, bad, left);
        tot_ex += ex; tot_ap += ap; tot_kn += kn; tot_bad += bad; tot_left += left;
    }
    fprintf(stderr, "  by op (other mismatches / records):");
    for (j = 0; j < nops; j++)
        if (op_bad[j])
            fprintf(stderr, " %s %d/%d", ops[j], op_bad[j], op_n[j]);
    fprintf(stderr, "\n  total %d: %d exact, %d approximate, %d known, %d other (%d of them"
            " vsh_exact's)\n", NREC, tot_ex, tot_ap, tot_kn, tot_bad, tot_left);
    return tot_bad - tot_left;
}

/* ---- ordinary values against the CPU interpreter ------------------------
 * The records are edge cases; these are the common case: MUL, ADD, MAD,
 * the dot products, DST, MIN, MAX, SLT and SGE of random finite operands
 * (signs, magnitudes 2^-20..2^20, zeros), the GPU's bits against
 * nv2a_vsh_run's (whose rules the records verify), so rounding, fusing and
 * summation order must agree everywhere, not only at the edges. The first
 * four are built to tell a fused multiply-add from the hardware's rounded
 * product: x = 1 + 2^-12, x * x rounds to 1 + 2^-11, so x * x - (1 + 2^-11)
 * is +0 rounded and 2^-24 fused. */
#define NRND ((int)(TW * TH))
static uint32_t s_cpu[NRND];
static int s_rnd_op[NRND];
static const struct { const char *name; int op; } k_rnd_ops[] = {
    { "MUL", MAC_MUL }, { "ADD", MAC_ADD }, { "MAD", MAC_MAD }, { "DP3", MAC_DP3 },
    { "DPH", MAC_DPH }, { "DP4", MAC_DP4 }, { "DST", MAC_DST }, { "MIN", MAC_MIN },
    { "MAX", MAC_MAX }, { "SLT", MAC_SLT }, { "SGE", MAC_SGE },
};
#define NRNDOPS ((int)(sizeof k_rnd_ops / sizeof k_rnd_ops[0]))

static uint32_t f2bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static uint32_t rnd_next(uint64_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return (uint32_t)(*s >> 16);
}

static uint32_t rnd_val(uint64_t *s)
{
    uint32_t r = rnd_next(s), m = rnd_next(s) & 0x7FFFFFu;
    if ((r & 15) == 0)
        return r & 0x80000000u;                           /* +-0 */
    if ((r & 15) == 1)
        return f2bits((float)(int)(r >> 8 & 15) - 8.0f);    /* small integers */
    return (r & 0x80000000u) | ((107u + (r >> 4) % 41u) << 23) | m;
}

static int build_rnd(int i, HwWhere *w)
{
    static Nv2aVshOut out;
    static float c[NV2A_VSH_CONSTANTS][4];
    uint64_t s = 0x9E3779B97F4A7C15ull ^ ((uint64_t)(i + 1) * 0xD1B54A32D192ED03ull);
    uint32_t a[4], b[4], cc[4];
    int k, op;

    for (k = 0; k < 4; k++) {
        a[k] = rnd_val(&s); b[k] = rnd_val(&s); cc[k] = rnd_val(&s);
    }
    op = (int)(rnd_next(&s) % NRNDOPS);
    if (i < 4) {
        const uint32_t x = 0x3F800800u, xx = 0x3F801000u;  /* 1 + 2^-12, 1 + 2^-11 */
        static const int fused[4] = { 2, 3, 4, 5 };       /* MAD, DP3, DPH, DP4 */
        op = fused[i];
        for (k = 0; k < 4; k++) {
            a[k] = x; b[k] = x; cc[k] = xx | 0x80000000u;
        }
        b[0] = x | 0x80000000u;      /* the dots: -x * x + x * x (+ 0) */
        a[2] = b[2] = 0;
        if (op == 4) b[3] = 0;       /* DPH: + b.w = 0 */
        if (op == 5) a[3] = b[3] = 0;
    }
    s_rnd_op[i] = op;
    memset(hw_cst, 0, sizeof hw_cst);
    memset(hw_in, 0, sizeof hw_in);
    hw_n = 0;
    load(hw_cst[96], a);
    load(hw_cst[97], b);
    load(hw_cst[98], cc);
    mov(TEMP(0, 0xF), C_(96, XYZW));
    if (k_rnd_ops[op].op == MAC_MAD) {
        mov(TEMP(1, 0xF), C_(97, XYZW));
        mac(MAC_MAD, CONST(188), R_(0, XYZW), R_(1, XYZW), C_(98, XYZW));
    } else {
        op2(k_rnd_ops[op].op, CONST(188), R_(0, XYZW), C_(97, XYZW));
    }
    built(w, 0, 188, i < 4 ? 0 : (int)(rnd_next(&s) & 3));
    memcpy(c, hw_cst, sizeof c);
    nv2a_vsh_run((const uint32_t (*)[4])hw_prog, 0, c, 1, (const float (*)[4])hw_in, &out);
    memcpy(&s_cpu[i], &c[188][w->comp], 4);
    return 1;
}

/* Mismatches against the CPU, per op. */
static int report_rnd(const uint32_t *got, const int *built, int verbose)
{
    int bad[NRNDOPS], n[NRNDOPS], i, tot = 0;
    memset(bad, 0, sizeof bad);
    memset(n, 0, sizeof n);
    for (i = 0; i < NRND; i++) {
        n[s_rnd_op[i]]++;
        if (built[i] && got[i] == s_cpu[i])
            continue;
        bad[s_rnd_op[i]]++;
        tot++;
        if (verbose && tot <= 20)
            fprintf(stderr, "    %s case %d: got 0x%08X, cpu 0x%08X%s\n",
                    k_rnd_ops[s_rnd_op[i]].name, i, got[i], s_cpu[i],
                    i < 4 ? " (fused?)" : "");
    }
    fprintf(stderr, "  ordinary values, against the CPU interpreter: %d of %d differ",
            tot, NRND);
    for (i = 0; i < NRNDOPS; i++)
        fprintf(stderr, "%s %s %d/%d", i ? "," : " (", k_rnd_ops[i].name, bad[i], n[i]);
    fprintf(stderr, ")\n");
    return tot;
}

/* A title-shaped program: a matrix-palette skinned position (ARL, four
 * DP4s of c[a0 + n], then the composite's four), the normal through the
 * same bone (three DP3s), N.L lit (LIT), a clamped diffuse and specular
 * (MAD, MUL, MIN, MAX), fog from the eye distance (DP3, RSQ, MUL), texture
 * coordinates scaled and offset (MAD) and a 1/w (RCP, SGE). */
static int game_program(void)
{
    hw_n = 0;
    mac(MAC_ARL, NO_DST, V_(3, XXXX), NO_SRC, NO_SRC);
    op2(MAC_DP4, TEMP(0, 8), V_(0, XYZW), C_(40, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    op2(MAC_DP4, TEMP(0, 4), V_(0, XYZW), C_(41, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    op2(MAC_DP4, TEMP(0, 2), V_(0, XYZW), C_(42, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    mov(TEMP(0, 1), V_(0, WWWW));
    op2(MAC_DP3, TEMP(1, 8), V_(2, XYZW), C_(40, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    op2(MAC_DP3, TEMP(1, 4), V_(2, XYZW), C_(41, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    op2(MAC_DP3, TEMP(1, 2), V_(2, XYZW), C_(42, XYZW));
    put(hw_prog[hw_n - 1], 3, 1, 1, 1);
    op2(MAC_DP4, OUT(NV2A_VSH_O_POS), R_(0, XYZW), C_(0, XYZW));
    put(hw_prog[hw_n - 1], 3, 12, 4, 8);
    op2(MAC_DP4, OUT(NV2A_VSH_O_POS), R_(0, XYZW), C_(1, XYZW));
    put(hw_prog[hw_n - 1], 3, 12, 4, 4);
    op2(MAC_DP4, OUT(NV2A_VSH_O_POS), R_(0, XYZW), C_(2, XYZW));
    put(hw_prog[hw_n - 1], 3, 12, 4, 2);
    op2(MAC_DP4, OUT(NV2A_VSH_O_POS), R_(0, XYZW), C_(3, XYZW));
    put(hw_prog[hw_n - 1], 3, 12, 4, 1);
    op2(MAC_DP3, TEMP(2, 8), R_(1, XYZW), C_(10, XYZW));          /* N.L */
    op2(MAC_DP3, TEMP(2, 4), R_(1, XYZW), C_(11, XYZW));          /* N.H */
    mov(TEMP(2, 1), C_(12, WWWW));                                /* power */
    ilu(ILU_LIT, TEMP(3, 0xF), R_(2, XYZW));
    mac(MAC_MAD, TEMP(4, 0xF), R_(3, YYYY), C_(13, XYZW), C_(14, XYZW));
    op2(MAC_MIN, TEMP(4, 0xF), R_(4, XYZW), C_(15, XYZW));
    op2(MAC_MAX, OUT(NV2A_VSH_O_D0), R_(4, XYZW), C_(16, XXXX));
    op2(MAC_MUL, OUT(NV2A_VSH_O_D1), R_(3, WWWW), C_(17, XYZW));
    op2(MAC_DP3, TEMP(5, 8), R_(0, XYZW), R_(0, XYZW));
    ilu(ILU_RSQ, TEMP(5, 4), R_(5, XXXX));
    op2(MAC_MUL, OUT(NV2A_VSH_O_FOG), R_(5, XXXX), R_(5, YYYY));
    mac(MAC_MAD, OUT(NV2A_VSH_O_T0), V_(4, XYZW), C_(18, XYZW), C_(19, XYZW));
    ilu(ILU_RCP, TEMP(6, 8), R_(0, WWWW));
    op2(MAC_SGE, OUT(NV2A_VSH_O_T0 + 1), R_(6, XXXX), NEG(C_(20, XYZW)));
    put(hw_prog[hw_n - 1], 3, 0, 1, 1);
    return hw_n;
}

/* Cost: typical programs (the fixed-function transform, the same with
 * reflection texgen and texture matrices, game_program) compiled under each
 * configuration; with RADV_DEBUG=shaders (Mesa's RADV) the driver prints
 * each vertex shader's instructions. */
int vsh_hw_cost(void)
{
    static NV2AVshProgram parsed;
    static char glsl[65536];
    static const char *const names[3] = { "ff", "ff+texgen", "game" };
    uint32_t texgen[4][4] = { { 0 } }, texmat[4] = { 1, 1, 0, 0 };
    char err[512];
    unsigned base, fc;
    int p, c, n;

    C = nvk_core_init(NULL, 0, NULL, NULL, err, sizeof err);
    if (!C || !setup())
        return -1;
    base = D3D8_GLSL_SCREEN_SPACE | (C->depth_clamp ? D3D8_GLSL_CLIP_RANGE : 0u);
    fc = nvk_vsh_glsl_flags() & (D3D8_GLSL_DENORM_FTZ | D3D8_GLSL_SZ_INF_NAN);
    texgen[0][0] = texgen[0][1] = texgen[0][2] = 0x8512u;
    texgen[1][0] = texgen[1][1] = 0x2400u;
    for (p = 0; p < 3; p++) {
        unsigned cf[4] = { base | fc, base | fc | D3D8_GLSL_VSH_EXACT, base,
                           base | fc | D3D8_GLSL_VSH_RZ };
        static const char *const cn[4] = { "backends", "vsh_exact", "vsh_fc=0", "vsh_trunc" };
        memset(hw_prog, 0, sizeof hw_prog);
        n = p == 0 ? (int)nv2a_vsh_ff_program(hw_prog, NV2A_VSH_SLOTS)
          : p == 1 ? (int)nv2a_vsh_ff_program_tex(hw_prog, NV2A_VSH_SLOTS,
                                                 (const uint32_t (*)[4])texgen, texmat, 1)
          : game_program();
        d3d8_vsh_parse(&hw_prog[0][0], n, &parsed);
        for (c = 0; c < 4; c++) {
            int len = d3d8_vsh_generate_glsl(&parsed, cf[c], glsl, (int)sizeof glsl);
            int had = s_npipe;
            double t;
            fprintf(stderr, "[vsh-cost] %s %s: %d slots, GLSL %d bytes\n", names[p], cn[c],
                    n, len);
            t = ms_now();
            if (len <= 0 || !pipeline(glsl, parsed.inputs_read))
                return 1;
            t = ms_now() - t;
            if (s_npipe > had)
                fprintf(stderr, "[vsh-cost] %s %s: compiled in %.1f ms (glslang %.1f, the"
                        " driver %.1f)\n", names[p], cn[c], t, s_t_spv, t - s_t_spv);
            else
                fprintf(stderr, "[vsh-cost] %s %s: the same GLSL as above\n", names[p], cn[c]);
        }
    }
    return 0;
}

int vsh_hw_gpu(int verbose)
{
    static uint32_t got[2048];
    static int built[2048];
    char err[512];
    unsigned base;
    int f = 0;

    C = nvk_core_init(NULL, 0, NULL, NULL, err, sizeof err);
    if (!C) {
        fprintf(stderr, "[vsh-hw-gpu] no Vulkan device (%s): skipped\n", err);
        return -1;
    }
    if (NREC > (int)(TW * TH) || !setup()) {
        fprintf(stderr, "[vsh-hw-gpu] FAIL: setup\n");
        return 1;
    }
    fprintf(stderr, "[vsh-hw-gpu] %s, %d records\n", C->name, NREC);
    /* The backends' flags (nv2a_pb_vulkan.c and nvr_backend.c vs_build),
     * then the debug keys' (vsh_exact, vsh_fc=0) for comparison. */
    base = D3D8_GLSL_SCREEN_SPACE | (C->depth_clamp ? D3D8_GLSL_CLIP_RANGE : 0u);
    {
        unsigned fc = nvk_vsh_glsl_flags() & (D3D8_GLSL_DENORM_FTZ | D3D8_GLSL_SZ_INF_NAN);
        const int hold = HOLD_FAST | (fc & D3D8_GLSL_DENORM_FTZ ? 0 : HOLD_NO_FTZ)
                       | (fc & D3D8_GLSL_SZ_INF_NAN ? 0 : HOLD_NO_SZ);
        /* counted: the backends', vsh_trunc's and vsh_exact's; vsh_fc=0 is for
         * comparison. The backends' MAC rounds where the hardware (and the
         * CPU interpreter) truncates, so its ordinary values are reported,
         * not counted (rnd 0); vsh_trunc's must match the CPU's bit for bit. */
        const struct { const char *name; unsigned flags; int hold, counted, rnd; } cfg[] = {
            { "the backends' (fast forms, rounded MAC, the device's float controls)",
              base | fc, hold, 1, 0 },
            { "vsh_trunc (fast forms, truncating MAC)", base | fc | D3D8_GLSL_VSH_RZ, hold, 1, 1 },
            { "vsh_exact", base | fc | D3D8_GLSL_VSH_EXACT, HOLD_ALL, 1, 1 },
            { "vsh_fc=0", base, HOLD_FAST | HOLD_NO_FTZ | HOLD_NO_SZ, 0, 0 },
            { "vsh_fc=0,vsh_exact", base | D3D8_GLSL_VSH_EXACT, HOLD_ALL, 1, 1 },
        };
        int c, fc_bad;
        fprintf(stderr, "[vsh-hw-gpu] float controls: DenormFlushToZero %s,"
                " SignedZeroInfNanPreserve %s\n", C->ftz32 ? "yes" : "no",
                C->szinp32 ? "yes" : "no");
        for (c = 0; c < (int)(sizeof cfg / sizeof cfg[0]); c++) {
            if (!run_all(cfg[c].flags, NREC, build_record, got, built)) {
                fprintf(stderr, "[vsh-hw-gpu] FAIL: Vulkan\n");
                return 1;
            }
            fc_bad = report(cfg[c].name, got, built, verbose, cfg[c].hold);
            if (!run_all(cfg[c].flags, NRND, build_rnd, got, built)) {
                fprintf(stderr, "[vsh-hw-gpu] FAIL: Vulkan\n");
                return 1;
            }
            if (cfg[c].rnd)
                fc_bad += report_rnd(got, built, verbose);
            else if (report_rnd(got, built, 0))
                fprintf(stderr, "  (rounded MAC: reported, not counted)\n");
            if (!run_all(cfg[c].flags, NARL, build_arl, got, built)) {
                fprintf(stderr, "[vsh-hw-gpu] FAIL: Vulkan\n");
                return 1;
            }
            fc_bad += report_arl(got, built);
            if (cfg[c].counted)
                f += fc_bad;
        }
    }
    fprintf(stderr, "[vsh-hw-gpu] %d pipelines; %s\n", s_npipe,
            f ? "FAIL: mismatches beyond those allowed" : "done");
    if (f && C->portability) {
        /* MoltenVK: what it does is reported, not held to (unmeasured). */
        fprintf(stderr, "[vsh-hw-gpu] portability subset (MoltenVK): not counted\n");
        f = 0;
    }
    return f;
}
