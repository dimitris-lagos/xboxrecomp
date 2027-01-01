/* nv2a_vk_upscale.h. */
#include "nv2a_vk_upscale.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_vk_record.h"
#include "nv2a_vk_scene.h"
#include "nv2a_vk_spirv.h"
#include "nv2a_vk_dlss.h"
#include "nv2a_vk_present.h"
#if defined(NV2A_VK_FSR) || defined(NV2A_VK_DLSS)
#define ANY
#endif

enum { REDUCE, COMPOSE, PASSES };

static struct {
    Nv2aVkUpscaleOf of;
    int open, dlss;             /* 1: DLSS makes it, not FSR */
    volatile LONG failed, made;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool pool;
    VkDescriptorSet set[PASSES];
    VkPipeline pipe[PASSES];
} u;

VkFormat nv2a_vk_upscale_format(int image, VkFormat surface)
{
    return image >= UP_MOTION && image <= UP_DEPTH ? nv2a_vk_scene_formats[image - UP_MOTION]
         : image == UP_LARGE ? VK_FORMAT_R16G16B16A16_SFLOAT : surface;
}

const char *nv2a_vk_upscale_says(void)
{
    if (u.of.plain)
        return "the scene as it is";
    if (u.dlss)
        return nv2a_vk_dlss_says();
#ifdef NV2A_VK_FSR
    return nv2a_vk_fsr_says();
#else
    return "built without FSR";
#endif
}

uint32_t nv2a_vk_upscale_made(void)
{
    return (uint32_t)InterlockedCompareExchange(&u.made, 0, 0);
}

static struct { uint32_t number; int took; } s_took[16];      /* by the thread that records */
static uint32_t s_asked, s_recorded;

uint32_t nv2a_vk_upscale_asked(void) { return s_asked; }
int nv2a_vk_upscale_took(uint32_t number)
{
    return number && s_took[number % 16].number == number ? s_took[number % 16].took : -1;
}

int nv2a_vk_upscale_failed(void) { return InterlockedCompareExchange(&u.failed, 0, 0) != 0; }

static VkShaderModule module(const uint32_t *words, size_t bytes)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m;

    ci.codeSize = bytes;
    ci.pCode = words;
    return vkCreateShaderModule(u.of.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

static VkPipeline pipeline(VkShaderModule vert, VkShaderModule frag, uint32_t n,
                           const VkFormat *formats)
{
    static const VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi
        = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia
        = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs
        = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms
        = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState at[3];
    VkPipelineColorBlendStateCreateInfo cb
        = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline out;
    uint32_t i;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[0].module = vert;
    st[1].module = frag;
    st[0].pName = st[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(at, 0, sizeof at);
    for (i = 0; i < n; i++)
        at[i].colorWriteMask = 0xF;
    cb.attachmentCount = rc.colorAttachmentCount = n;
    cb.pAttachments = at;
    rc.pColorAttachmentFormats = formats;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    ci.pNext = &rc;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = u.layout;
    return vkCreateGraphicsPipelines(u.of.dev, VK_NULL_HANDLE, 1, &ci, NULL, &out) == VK_SUCCESS
           ? out : VK_NULL_HANDLE;
}

/* What no size changes. */
static int lasting(void)
{
    VkSamplerCreateInfo sa = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkDescriptorSetLayoutBinding b[3];
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPushConstantRange push = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * PASSES };
    VkDescriptorPoolCreateInfo pc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSetLayout both[PASSES];
    uint32_t i;

    if (u.pool)
        return 1;
    if (vkCreateSampler(u.of.dev, &sa, NULL, &u.sampler) != VK_SUCCESS)
        return 0;
    memset(b, 0, sizeof b);
    for (i = 0; i < 3; i++) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    sl.bindingCount = 3;
    sl.pBindings = b;
    if (vkCreateDescriptorSetLayout(u.of.dev, &sl, NULL, &u.set_layout) != VK_SUCCESS)
        return 0;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &u.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(u.of.dev, &pl, NULL, &u.layout) != VK_SUCCESS)
        return 0;
    pc.maxSets = PASSES;
    pc.poolSizeCount = 1;
    pc.pPoolSizes = &size;
    if (vkCreateDescriptorPool(u.of.dev, &pc, NULL, &u.pool) != VK_SUCCESS)
        return 0;
    both[0] = both[1] = u.set_layout;
    ai.descriptorPool = u.pool;
    ai.descriptorSetCount = PASSES;
    ai.pSetLayouts = both;
    return vkAllocateDescriptorSets(u.of.dev, &ai, u.set) == VK_SUCCESS;
}

static void reads(int pass, const VkImageView view[3])
{
    VkDescriptorImageInfo info[3];
    VkWriteDescriptorSet w[3];
    uint32_t i;

    memset(w, 0, sizeof w);
    for (i = 0; i < 3; i++) {
        info[i].sampler = u.sampler;
        info[i].imageView = view[i];
        info[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = u.set[pass];
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &info[i];
    }
    vkUpdateDescriptorSets(u.of.dev, 3, w, 0, NULL);
}

static void fsr_of(Nv2aVkFsrOf *f, const Nv2aVkUpscaleOf *of)
{
    memset(f, 0, sizeof *f);
    f->phys = of->phys;
    f->dev = of->dev;
    f->proc = vkGetDeviceProcAddr;
    f->render_w = of->w;
    f->render_h = of->h;
    f->out_w = of->out_w;
    f->out_h = of->out_h;
    f->four = of->fsr4;
    f->queue = of->queue;
    f->family = of->family;
}

#ifdef NV2A_VK_FSR
typedef struct { VkImage image; VkDeviceMemory mem; } Blank;

static int blank(const Nv2aVkFsrOf *of, Blank *b, VkFormat format, uint32_t w, uint32_t h,
                 VkImageUsageFlags usage)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkPhysicalDeviceMemoryProperties mem;
    VkMemoryRequirements req;

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(of->dev, &ci, NULL, &b->image) != VK_SUCCESS)
        return 0;
    vkGetImageMemoryRequirements(of->dev, b->image, &req);
    vkGetPhysicalDeviceMemoryProperties(of->phys, &mem);
    ai.allocationSize = req.size;
    while (ai.memoryTypeIndex < mem.memoryTypeCount
           && (!(req.memoryTypeBits >> ai.memoryTypeIndex & 1u)
               || !(mem.memoryTypes[ai.memoryTypeIndex].propertyFlags
                    & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
        ai.memoryTypeIndex++;
    return ai.memoryTypeIndex < mem.memoryTypeCount
        && vkAllocateMemory(of->dev, &ai, NULL, &b->mem) == VK_SUCCESS
        && vkBindImageMemory(of->dev, b->image, b->mem, 0) == VK_SUCCESS;
}

static void turned(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier2 m = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    m.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    m.oldLayout = from;
    m.newLayout = to;
    m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    m.image = image;
    m.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    m.subresourceRange.levelCount = m.subresourceRange.layerCount = 1;
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &m;
    vkCmdPipelineBarrier2(cmd, &d);
}

/* On nv2a_vk_fsr_ahead()'s thread: FSR has one frame, of black pictures, and the card runs it.
 * Where something of it is not to be had the title's first frame does the same. */
static void first_frame(const Nv2aVkFsrOf *of)
{
    enum { ONES = 5, LARGE = ONES - 1 };
    const VkFormat format[ONES] = { VK_FORMAT_B8G8R8A8_UNORM, nv2a_vk_upscale_format(UP_DEPTH, 0),
                                   nv2a_vk_upscale_format(UP_MOTION, 0),
                                   nv2a_vk_upscale_format(UP_NEW, 0),
                                   nv2a_vk_upscale_format(UP_LARGE, 0) };
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    Blank b[ONES];
    Nv2aVkFsrFrame f;
    Nv2aVkFsrImage *to[ONES] = { &f.color, &f.depth, &f.motion, &f.reactive, &f.out };
    int i, ok = 1;

    memset(b, 0, sizeof b);
    memset(&f, 0, sizeof f);
    for (i = 0; ok && i < ONES; i++) {
        ok = blank(of, &b[i], format[i], i == LARGE ? of->out_w : of->render_w,
                   i == LARGE ? of->out_h : of->render_h, i == LARGE ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        to[i]->image = b[i].image;
        to[i]->format = format[i];
    }
    pc.queueFamilyIndex = of->family;
    ok = ok && vkCreateCommandPool(of->dev, &pc, NULL, &pool) == VK_SUCCESS
      && vkCreateFence(of->dev, &fi, NULL, &fence) == VK_SUCCESS;
    ca.commandPool = pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (ok && vkAllocateCommandBuffers(of->dev, &ca, &f.cmd) == VK_SUCCESS
        && vkBeginCommandBuffer(f.cmd, &bi) == VK_SUCCESS) {
        for (i = 0; i < ONES; i++) {
            VkClearColorValue none;

            memset(&none, 0, sizeof none);
            turned(f.cmd, b[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            vkCmdClearColorImage(f.cmd, b[i].image, VK_IMAGE_LAYOUT_GENERAL, &none, 1, &range);
            turned(f.cmd, b[i].image, VK_IMAGE_LAYOUT_GENERAL,
                   i == LARGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        f.ms = 16.0f;
        f.fov = 0.8f;
        f.reset = 1;
        ok = nv2a_vk_fsr_record(&f);
        if (vkEndCommandBuffer(f.cmd) == VK_SUCCESS && ok) {
            VkResult r;

            si.commandBufferCount = 1;
            si.pCommandBuffers = &f.cmd;
            nv2a_vk_present_lock(1);
            r = vkQueueSubmit(of->queue, 1, &si, fence);
            nv2a_vk_present_unlock(1);
            if (r == VK_SUCCESS)
                vkWaitForFences(of->dev, 1, &fence, VK_TRUE, UINT64_MAX);
        }
    }
    if (fence)
        vkDestroyFence(of->dev, fence, NULL);
    if (pool)
        vkDestroyCommandPool(of->dev, pool, NULL);
    for (i = 0; i < ONES; i++) {
        if (b[i].image)
            vkDestroyImage(of->dev, b[i].image, NULL);
        if (b[i].mem)
            vkFreeMemory(of->dev, b[i].mem, NULL);
    }
}
#endif

int nv2a_vk_upscale_ahead(const Nv2aVkUpscaleOf *of)
{
#ifdef NV2A_VK_FSR
    Nv2aVkFsrOf f;
    int is;

    if (of->plain || of->dlss)          /* DLSS is made by commands */
        return 1;
    fsr_of(&f, of);
    is = nv2a_vk_fsr_ahead(&f, first_frame);
    if (is < 0)
        u.of.plain = u.dlss = 0;        /* what says() is about */
    return is;
#else
    (void)of;
    return 1;
#endif
}

int nv2a_vk_upscale_busy(void)
{
#ifdef NV2A_VK_FSR
    return nv2a_vk_fsr_busy();
#else
    return 0;
#endif
}

int nv2a_vk_upscale_open(const Nv2aVkUpscaleOf *of)
{
    VkFormat was = u.of.format;
    VkImageView over[3];
    int i;

    u.open = 0;
    u.of = *of;
    InterlockedExchange(&u.failed, 0);      /* of what was open before */
    if (!lasting())
        return 0;
    if (!u.pipe[REDUCE] || was != of->format) {
        VkShaderModule vert = module(nv2a_vk_rearrange_vert_spv, sizeof nv2a_vk_rearrange_vert_spv);
        VkShaderModule a = module(nv2a_vk_reduce_frag_spv, sizeof nv2a_vk_reduce_frag_spv);
        VkShaderModule b = module(nv2a_vk_compose_frag_spv, sizeof nv2a_vk_compose_frag_spv);

        for (i = 0; i < PASSES; i++)
            if (u.pipe[i])
                vkDestroyPipeline(of->dev, u.pipe[i], NULL);
        u.pipe[REDUCE] = pipeline(vert, a, 3, nv2a_vk_scene_formats);
        u.pipe[COMPOSE] = pipeline(vert, b, 1, &of->format);
        vkDestroyShaderModule(of->dev, vert, NULL);
        vkDestroyShaderModule(of->dev, a, NULL);
        vkDestroyShaderModule(of->dev, b, NULL);
        if (!u.pipe[REDUCE] || !u.pipe[COMPOSE])
            return 0;
    }
    over[0] = of->view[of->plain ? UP_COLOR : UP_LARGE];
    over[1] = of->view[UP_BLACK];
    over[2] = of->view[UP_GREY];
    reads(REDUCE, of->scene);
    reads(COMPOSE, over);
    u.dlss = 0;
    if (!of->plain) {
        Nv2aVkFsrOf f;

        fsr_of(&f, of);
        if (of->dlss) {
            Nv2aVkDlssOf d;

            d.instance = of->instance;
            d.instance_proc = vkGetInstanceProcAddr;
            d.of = f;
            u.dlss = nv2a_vk_dlss_open(&d);
            if (!u.dlss)
                fprintf(stderr, "[NV2A-VK] FSR in place of DLSS: %s\n", nv2a_vk_dlss_says());
        }
#ifdef NV2A_VK_FSR
        if (!u.dlss && !nv2a_vk_fsr_open(&f))
#else
        if (!u.dlss)
#endif
            return 0;
    }
    u.open = 1;
    return 1;
}

void nv2a_vk_upscale_close(void)
{
#ifdef NV2A_VK_FSR
    nv2a_vk_fsr_close();
#endif
    nv2a_vk_dlss_close();
    u.open = 0;
}

void nv2a_vk_upscale_jitter(uint32_t n, float *x, float *y)
{
    *x = *y = 0.0f;
#ifdef ANY
    if (!u.of.plain)
        nv2a_vk_fsr_jitter(n, u.of.w, u.of.out_w, x, y);
#else
    (void)n;
#endif
}

static void whole(VkCommandBuffer cmd, int pass, uint32_t first, uint32_t n, uint32_t w, uint32_t h)
{
    VkRenderingAttachmentInfo ca[3];
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkViewport vp;
    VkRect2D all;
    int32_t size[4];
    uint32_t i;

    memset(ca, 0, sizeof ca);
    for (i = 0; i < n; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = u.of.view[first + i];
        ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    memset(&all, 0, sizeof all);
    all.extent.width = w;
    all.extent.height = h;
    memset(&vp, 0, sizeof vp);
    vp.width = (float)w;
    vp.height = (float)h;
    vp.maxDepth = 1.0f;
    ri.renderArea = all;
    ri.layerCount = 1;
    ri.colorAttachmentCount = n;
    ri.pColorAttachments = ca;
    size[0] = (int32_t)w;
    size[1] = (int32_t)h;
    size[2] = (int32_t)u.of.out_w;
    size[3] = (int32_t)u.of.out_h;
    recCmdBeginRendering(cmd, &ri);
    recCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, u.pipe[pass]);
    recCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, u.layout, 0, 1, &u.set[pass], 0,
                             NULL);
    recCmdPushConstants(cmd, u.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof size, size);
    recCmdSetViewport(cmd, 0, 1, &vp);
    recCmdSetScissor(cmd, 0, 1, &all);
    recCmdDraw(cmd, 3, 1, 0, 0);
    recCmdEndRendering(cmd);
}

void nv2a_vk_upscale_reduce(VkCommandBuffer cmd) { whole(cmd, REDUCE, UP_MOTION, 3, u.of.w, u.of.h); }

void nv2a_vk_upscale_compose(VkCommandBuffer cmd)
{
    whole(cmd, COMPOSE, UP_FINAL, 1, u.of.out_w, u.of.out_h);
}

#ifdef ANY
/* On the thread that makes the commands. A frame that is refused is stretched. */
static void large(VkCommandBuffer cmd, const void *data)
{
    Nv2aVkFsrFrame f = *(const Nv2aVkFsrFrame *)data;
    VkImageBlit b;

    f.cmd = cmd;
    s_took[++s_recorded % 16].took = 1;
    s_took[s_recorded % 16].number = s_recorded;
    if (u.dlss) {
        Nv2aVkDlssFrame d;

        d.f = f;
        d.color = u.of.view[UP_COLOR];
        d.depth = u.of.view[UP_DEPTH];
        d.motion = u.of.view[UP_MOTION];
        d.reactive = u.of.view[UP_NEW];
        d.out = u.of.view[UP_LARGE];
        if (nv2a_vk_dlss_record(&d)) {
            InterlockedIncrement(&u.made);
            return;
        }
    }
#ifdef NV2A_VK_FSR
    else if (nv2a_vk_fsr_record(&f)) {
        InterlockedIncrement(&u.made);
        return;
    }
#endif
    s_took[s_recorded % 16].took = 0;
    InterlockedExchange(&u.failed, 1);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = (int32_t)u.of.w;
    b.srcOffsets[1].y = (int32_t)u.of.h;
    b.dstOffsets[1].x = (int32_t)u.of.out_w;
    b.dstOffsets[1].y = (int32_t)u.of.out_h;
    b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
    {
        VkImageMemoryBarrier2 m[2];
        VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        int i;

        memset(m, 0, sizeof m);
        for (i = 0; i < 2; i++) {
            m[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            m[i].srcStageMask = m[i].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            m[i].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            m[i].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            m[i].srcQueueFamilyIndex = m[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            m[i].image = i ? f.out.image : f.color.image;
            m[i].oldLayout = i ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            m[i].newLayout = i ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            m[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            m[i].subresourceRange.levelCount = m[i].subresourceRange.layerCount = 1;
        }
        d.imageMemoryBarrierCount = 2;
        d.pImageMemoryBarriers = m;
        vkCmdPipelineBarrier2(cmd, &d);
        vkCmdBlitImage(cmd, f.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.out.image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
        m[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        m[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier2(cmd, &d);
    }
}
#endif

void nv2a_vk_upscale_large(VkCommandBuffer cmd, float jitter_x, float jitter_y, float ms, int reset)
{
#ifdef ANY
    static const int from[5] = { UP_COLOR, UP_DEPTH, UP_MOTION, UP_NEW, UP_LARGE };
    Nv2aVkFsrFrame f;
    Nv2aVkFsrImage *to[5];
    int i;

    if (u.of.plain)
        return;
    memset(&f, 0, sizeof f);
    to[0] = &f.color;
    to[1] = &f.depth;
    to[2] = &f.motion;
    to[3] = &f.reactive;
    to[4] = &f.out;
    for (i = 0; i < 5; i++) {
        to[i]->image = u.of.image[from[i]];
        to[i]->format = nv2a_vk_upscale_format(from[i], u.of.format);
    }
    f.jitter_x = jitter_x;
    f.jitter_y = jitter_y;
    f.ms = ms;
    f.fov = 0.8f;       /* about: the depths' thresholds alone take it */
    f.reset = reset;
    s_asked++;
    recCall(cmd, large, &f, sizeof f);
#else
    (void)cmd; (void)jitter_x; (void)jitter_y; (void)ms; (void)reset;
#endif
}
