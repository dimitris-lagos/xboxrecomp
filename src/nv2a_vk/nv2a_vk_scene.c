/* nv2a_vk_scene.h. */
#include "nv2a_vk_scene.h"
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/win32_compat.h"
#endif
#include "platform/host_log.h"
#include "nv2a_vk_record.h"
#include "nv2a_vk_spirv.h"

const VkFormat nv2a_vk_scene_formats[NV2A_VK_SCENE_IMAGES]
    = { VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R32_SFLOAT };

enum { DRAWS = 4096, PIPELINES = 1024 };
enum { ASKED = 1, READY };              /* a pipeline's `made`; the rasteriser's thread */
/* In a pipeline's key, beside KEY_DEPTH_* and KEY_TWO_SIDED. */
#define UNWRITTEN 2ull
#define COVERS 4ull

static struct {
    VkDevice dev;
    VkPipelineLayout layout;
    VkShaderModule frag, depth_frag, cover_frag, cover_depth_frag;
    Nv2aVkSceneDraw *draws;
    uint32_t count;
    struct { uint32_t program; uint64_t key; int made; VkPipeline pipeline;
             const Nv2aVkOwnProgram *of; } pipes[PIPELINES];
    uint32_t pipe_count;
} s;

/* What `covers` shades as the scene does: a shader so large that the first draw waited over a
 * second for it. A thread compiles those. `ready` is under the lock, a pipeline is written
 * before it and read after it. */
static struct {
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE work;
    uint16_t next[PIPELINES];   /* places in s.pipes, in turn */
    uint32_t asked, done;
    uint8_t ready[PIPELINES];
    int started, runs;
} c;

static VkShaderModule module(const uint32_t *words, size_t bytes)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m;

    ci.codeSize = bytes;
    ci.pCode = words;
    return vkCreateShaderModule(s.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

int nv2a_vk_scene_start(VkDevice dev, VkPhysicalDevice phys, VkPipelineLayout layout)
{
    uint32_t i;

    for (i = 0; i < NV2A_VK_SCENE_IMAGES; i++) {
        const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                                        | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        VkFormatProperties can;

        vkGetPhysicalDeviceFormatProperties(phys, nv2a_vk_scene_formats[i], &can);
        if ((can.optimalTilingFeatures & want) != want)
            return 0;
    }
    memset(&s, 0, sizeof s);
    InitializeCriticalSection(&c.lock);
    InitializeConditionVariable(&c.work);
    s.dev = dev;
    s.layout = layout;
    s.frag = module(nv2a_vk_motion_frag_spv, sizeof nv2a_vk_motion_frag_spv);
    s.depth_frag = module(nv2a_vk_motion_depth_frag_spv, sizeof nv2a_vk_motion_depth_frag_spv);
    s.cover_frag = module(nv2a_vk_motion_cover_frag_spv, sizeof nv2a_vk_motion_cover_frag_spv);
    s.cover_depth_frag = module(nv2a_vk_motion_cover_depth_frag_spv,
                                sizeof nv2a_vk_motion_cover_depth_frag_spv);
    s.draws = (Nv2aVkSceneDraw *)malloc(DRAWS * sizeof *s.draws);
    return s.frag && s.depth_frag && s.cover_frag && s.cover_depth_frag && s.draws;
}

void nv2a_vk_scene_keep(const Nv2aVkSceneDraw *d)
{
    if (s.count < DRAWS)
        s.draws[s.count++] = *d;
}

uint32_t nv2a_vk_scene_kept(void) { return s.count; }
Nv2aVkSceneDraw *nv2a_vk_scene_draws(void) { return s.draws; }
void nv2a_vk_scene_drop(void) { s.count = 0; }

static VkPipeline pipeline_made(const Nv2aVkOwnProgram *program, uint64_t k)
{
    static const VkDynamicState dynamic[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY };
    static const VkSpecializationMapEntry sides_at = { 0, 0, sizeof(VkBool32) };
    static const VkBool32 two_sided = VK_TRUE;
    static const VkSpecializationInfo sides = { 1, &sides_at, sizeof two_sided, &two_sided };
    const VkShaderModule cover = k & KEY_DEPTH_REPLACE ? s.cover_depth_frag : s.cover_frag;
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb[16];
    VkVertexInputAttributeDescription va[16];
    VkPipelineVertexInputStateCreateInfo vi
        = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia
        = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs
        = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms
        = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds
        = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState at[NV2A_VK_SCENE_IMAGES];
    VkPipelineColorBlendStateCreateInfo cb
        = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline out;
    uint32_t i;

    memset(st, 0, sizeof st);
    for (i = 0; i < 2; i++) {
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].module = !i ? program->motion_shader : k & COVERS ? cover
                     : k & KEY_DEPTH_REPLACE ? s.depth_frag : s.frag;
        st[i].pSpecializationInfo = k & KEY_TWO_SIDED ? &sides : NULL;
        st[i].pName = "main";
    }
    for (i = 0; i < 16; i++) {
        vb[i].binding = va[i].binding = va[i].location = i;
        vb[i].stride = program->stride[i];
        vb[i].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        va[i].format = program->format[i];
        va[i].offset = 0;
    }
    vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = 16;
    vi.pVertexBindingDescriptions = vb;
    vi.pVertexAttributeDescriptions = va;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.depthClampEnable = (k & KEY_DEPTH_CLAMP) != 0;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = VK_TRUE;
    ds.depthCompareOp = k & (UNWRITTEN | COVERS) ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_EQUAL;
    memset(at, 0, sizeof at);
    for (i = 0; i < NV2A_VK_SCENE_IMAGES; i++)
        at[i].colorWriteMask = i == NV2A_VK_SCENE_DEPTH && k & UNWRITTEN ? 0 : 0xF;
    cb.attachmentCount = rc.colorAttachmentCount = NV2A_VK_SCENE_IMAGES;
    cb.pAttachments = at;
    rc.pColorAttachmentFormats = nv2a_vk_scene_formats;
    rc.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    dy.dynamicStateCount = sizeof dynamic / sizeof dynamic[0];
    dy.pDynamicStates = dynamic;
    ci.pNext = &rc;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = s.layout;
    return vkCreateGraphicsPipelines(s.dev, nv2a_vk_pipelines_cache(), 1, &ci, NULL, &out)
           == VK_SUCCESS ? out : VK_NULL_HANDLE;
}

static DWORD WINAPI compiler(LPVOID unused)
{
    (void)unused;
    EnterCriticalSection(&c.lock);
    for (;;) {
        uint32_t i;
        VkPipeline made;
        ULONGLONG from;

        while (c.done == c.asked)
            SleepConditionVariableCS(&c.work, &c.lock, INFINITE);
        i = c.next[c.done];
        LeaveCriticalSection(&c.lock);
        from = GetTickCount64();
        made = pipeline_made(s.pipes[i].of, s.pipes[i].key);
        from = GetTickCount64() - from;
        if (from >= 100)
            xbox_HostLog("[NV2A-VK] a motion pipeline took %u ms, on a thread of its own\n",
                         (unsigned)from);
        nv2a_vk_pipelines_cache_grew();
        EnterCriticalSection(&c.lock);
        s.pipes[i].pipeline = made;
        c.ready[i] = 1;
        c.done++;
    }
}

/* 0: there is no thread for it. */
static int compile_later(uint32_t i)
{
    if (!c.started) {
        HANDLE th = CreateThread(NULL, 0, compiler, NULL, 0, NULL);

        c.started = 1;
        if (th) {
            SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);    /* the title's go first */
            CloseHandle(th);
            c.runs = 1;
        }
    }
    if (!c.runs)
        return 0;
    EnterCriticalSection(&c.lock);
    c.next[c.asked++] = (uint16_t)i;        /* each place once: there is room */
    LeaveCriticalSection(&c.lock);
    WakeConditionVariable(&c.work);
    return 1;
}

/* Null: none; *later: not yet. */
static VkPipeline pipeline_for(const Nv2aVkOwnProgram *program, uint64_t key, int unwritten,
                               int covers, int *later)
{
    uint64_t k = (key & (KEY_DEPTH_CLAMP | KEY_DEPTH_REPLACE)) | 1
               | (covers ? COVERS | (key & KEY_TWO_SIDED) : unwritten ? UNWRITTEN : 0);
    uint32_t i = (program->id * 8u + (covers ? 5u : unwritten ? 4u : 0u) + (k & KEY_DEPTH_CLAMP ? 1u : 0u)
                  + (k & KEY_DEPTH_REPLACE ? 2u : 0u)) % PIPELINES;

    *later = 0;
    while (s.pipes[i].made && (s.pipes[i].program != program->id || s.pipes[i].key != k))
        i = (i + 1) % PIPELINES;
    if (!s.pipes[i].made) {
        if (s.pipe_count == PIPELINES - 1)
            return VK_NULL_HANDLE;
        s.pipe_count++;
        s.pipes[i].program = program->id;
        s.pipes[i].key = k;
        s.pipes[i].of = program;
        s.pipes[i].made = ASKED;
        if (!covers || !program->motion_shader
            || nv2a_vk_shader_compile_waits() || !compile_later(i)) {
            s.pipes[i].pipeline = program->motion_shader ? pipeline_made(program, k) : VK_NULL_HANDLE;
            s.pipes[i].made = READY;
        }
    }
    if (s.pipes[i].made == ASKED) {
        EnterCriticalSection(&c.lock);
        s.pipes[i].made = c.ready[i] ? READY : ASKED;
        LeaveCriticalSection(&c.lock);
        *later = s.pipes[i].made == ASKED;
        if (*later)
            return VK_NULL_HANDLE;
    }
    return s.pipes[i].pipeline;
}

uint32_t nv2a_vk_scene_record(const Nv2aVkScenePass *p)
{
    VkRenderingAttachmentInfo ca[NV2A_VK_SCENE_IMAGES], za
        = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkPipeline bound = VK_NULL_HANDLE;
    const Nv2aVkSceneDraw *last = NULL;         /* that was made: a skipped one set nothing */
    uint32_t i, made = 0, waiting = 0;
    int later;

    memset(ca, 0, sizeof ca);
    for (i = 0; i < NV2A_VK_SCENE_IMAGES; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = p->out[i];
        ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    ca[NV2A_VK_SCENE_NEW].clearValue.color.float32[0] = 1.0f;
    za.imageView = p->depth;
    za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = p->w;
    ri.renderArea.extent.height = p->h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = NV2A_VK_SCENE_IMAGES;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = &za;
    recCmdBeginRendering(p->cmd, &ri);
    recCmdBindDescriptorSets(p->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &p->set, 0,
                             NULL);
    recCmdBindIndexBuffer(p->cmd, p->stream, 0, VK_INDEX_TYPE_UINT32);
    for (i = 0; i < s.count; i++) {
        Nv2aVkSceneDraw *d = &s.draws[i];
        struct { uint32_t index, vertex, constants; float offset; uint32_t before; } push;
        VkPipeline pipe = pipeline_for(d->program, d->key, d->unwritten, d->covers, &later);

        waiting += (uint32_t)later;
        if (!pipe)
            continue;
        if (pipe != bound)
            recCmdBindPipeline(p->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bound = pipe;
        if (!made || last->far_end != d->far_end) {
            VkViewport vp;

            vp.x = p->jitter_x;
            vp.y = p->jitter_y;
            vp.width = (float)p->w;
            vp.height = (float)p->h;
            vp.minDepth = d->far_end;
            vp.maxDepth = 1.0f;
            recCmdSetViewport(p->cmd, 0, 1, &vp);
        }
        if (!made || memcmp(&last->clip, &d->clip, sizeof d->clip))
            recCmdSetScissor(p->cmd, 0, 1, &d->clip);
        if (!made || last->cull != d->cull)
            recCmdSetCullMode(p->cmd, d->cull);
        if (!made || last->front != d->front)
            recCmdSetFrontFace(p->cmd, d->front);
        if (!made || last->topology != d->topology)
            recCmdSetPrimitiveTopology(p->cmd, d->topology);
        recCmdBindVertexBuffers(p->cmd, 0, 16, d->from, d->at);
        push.index = d->index;
        push.vertex = d->vertex;
        push.constants = d->constants;
        push.offset = d->offset;
        push.before = d->before;
        recCmdPushConstants(p->cmd, s.layout,
                            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                            sizeof push, &push);
        recCmdDrawIndexed(p->cmd, d->indices, 1, d->first, d->base, 0);
        last = d;
        d->made = 1;
        made++;
    }
    recCmdEndRendering(p->cmd);
    return made + waiting;
}
