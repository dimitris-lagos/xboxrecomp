/* FXAA and SMAA over a finished picture (nv2a_vk_smooth.h). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_vk_smooth.h"
#include "nv2a_vk_present_spirv.h"
#include "platform/host_log.h"
#include "smaa/AreaTex.h"
#include "smaa/SearchTex.h"

enum { FXAA, EDGES, WEIGHTS, BLEND, PASSES };
enum { BIND_OUT = 3, BINDS };           /* the passes' bindings: three they read, one written */
enum { LAST, EDGE, WEIGHT, TARGETS };   /* what they write: the picture's size, RGBA8 */

#define READS (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)
#define WRITES (VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)

typedef struct {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
} Image;

static struct {
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t family;
    VkPhysicalDeviceMemoryProperties mem;
    int made;                           /* -1: cannot be */
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool pool;
    VkPipeline pipe[PASSES];
    Image out[TARGETS];
    uint32_t w, h;                      /* theirs */

    /* SMAA's two tables, and what they are filled from at its first picture. */
    Image area, search;
    VkBuffer tables;
    VkDeviceMemory tables_mem;
    int filled;

    struct {
        VkDescriptorSet set[PASSES];
        VkImageView from;
        VkImage picture;
        int how;
    } slot[NV2A_VK_SMOOTH_SLOTS];
} s;

void nv2a_vk_smooth_start(VkPhysicalDevice phys, VkDevice dev, uint32_t family)
{
    s.phys = phys;
    s.dev = dev;
    s.family = family;
    vkGetPhysicalDeviceMemoryProperties(phys, &s.mem);
}

static int cannot(const char *why)
{
    s.made = -1;
    xbox_HostLog("[NV2A-VK] edges are not smoothed: %s\n", why);
    return 0;
}

static uint32_t memory_for(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < s.mem.memoryTypeCount; i++)
        if (bits >> i & 1 && (s.mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static VkImageView view_make(VkImage image, VkFormat format)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView view;

    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    return vkCreateImageView(s.dev, &vi, NULL, &view) == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static void image_free(Image *im)
{
    if (im->view)
        vkDestroyImageView(s.dev, im->view, NULL);
    if (im->image)
        vkDestroyImage(s.dev, im->image, NULL);
    if (im->mem)
        vkFreeMemory(s.dev, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static int image_make(Image *im, VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    if (vkCreateImage(s.dev, &ci, NULL, &im->image) == VK_SUCCESS) {
        vkGetImageMemoryRequirements(s.dev, im->image, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex != UINT32_MAX
            && vkAllocateMemory(s.dev, &ai, NULL, &im->mem) == VK_SUCCESS
            && vkBindImageMemory(s.dev, im->image, im->mem, 0) == VK_SUCCESS
            && (im->view = view_make(im->image, format)) != VK_NULL_HANDLE)
            return 1;
    } else {
        im->image = VK_NULL_HANDLE;
    }
    image_free(im);
    return 0;
}

/* ---- once ---------------------------------------------------------------- */

static int make(void)
{
    VkQueueFamilyProperties fam[16];
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkDescriptorSetLayoutBinding b[BINDS];
    VkDescriptorPoolSize sizes[2];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(float) };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSetLayout all[PASSES];
    uint32_t i, n = 16;

    if (s.made)
        return s.made > 0;
    vkGetPhysicalDeviceQueueFamilyProperties(s.phys, &n, fam);
    if (s.family >= n || !(fam[s.family].queueFlags & VK_QUEUE_COMPUTE_BIT))
        return cannot("no compute on the queue");
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(s.dev, &si, NULL, &s.sampler) != VK_SUCCESS)
        return cannot("no sampler");
    memset(b, 0, sizeof b);
    for (i = 0; i < BINDS; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[i].descriptorType = i == BIND_OUT ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                            : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].pImmutableSamplers = i == BIND_OUT ? NULL : &s.sampler;
    }
    li.bindingCount = BINDS;
    li.pBindings = b;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &s.set_layout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    dpi.maxSets = NV2A_VK_SMOOTH_SLOTS * PASSES;
    sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sizes[0].descriptorCount = dpi.maxSets * BIND_OUT;
    sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    sizes[1].descriptorCount = dpi.maxSets;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorSetLayout(s.dev, &li, NULL, &s.set_layout) != VK_SUCCESS
        || vkCreatePipelineLayout(s.dev, &pli, NULL, &s.layout) != VK_SUCCESS
        || vkCreateDescriptorPool(s.dev, &dpi, NULL, &s.pool) != VK_SUCCESS)
        return cannot("no pipeline layout");
    for (i = 0; i < PASSES; i++)
        all[i] = s.set_layout;
    ai.descriptorPool = s.pool;
    ai.descriptorSetCount = PASSES;
    ai.pSetLayouts = all;
    for (i = 0; i < NV2A_VK_SMOOTH_SLOTS; i++)
        if (vkAllocateDescriptorSets(s.dev, &ai, s.slot[i].set) != VK_SUCCESS)
            return cannot("no descriptors");
    s.made = 1;
    return 1;
}

static int pipeline(int pass)
{
    static const struct { const uint32_t *code; size_t size; } k[PASSES] = {
        { nv2a_vk_fxaa_comp_spv, sizeof nv2a_vk_fxaa_comp_spv },
        { nv2a_vk_smaa_edges_comp_spv, sizeof nv2a_vk_smaa_edges_comp_spv },
        { nv2a_vk_smaa_weights_comp_spv, sizeof nv2a_vk_smaa_weights_comp_spv },
        { nv2a_vk_smaa_blend_comp_spv, sizeof nv2a_vk_smaa_blend_comp_spv } };
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    VkShaderModule module;
    VkResult r;

    if (s.pipe[pass])
        return 1;
    mi.codeSize = k[pass].size;
    mi.pCode = k[pass].code;
    if (vkCreateShaderModule(s.dev, &mi, NULL, &module) != VK_SUCCESS)
        return cannot("no shader");
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = s.layout;
    r = vkCreateComputePipelines(s.dev, VK_NULL_HANDLE, 1, &ci, NULL, &s.pipe[pass]);
    vkDestroyShaderModule(s.dev, module, NULL);
    if (r != VK_SUCCESS) {
        s.pipe[pass] = VK_NULL_HANDLE;
        return cannot("no pipeline");
    }
    return 1;
}

/* The tables' images, and a buffer with both: the area table first. */
static int tables_make(void)
{
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;
    uint8_t *to;

    if (s.tables)
        return 1;
    if (!image_make(&s.area, VK_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, usage)
        || !image_make(&s.search, VK_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, usage))
        return cannot("no memory for SMAA's tables");
    bi.size = AREATEX_SIZE + SEARCHTEX_SIZE;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(s.dev, &bi, NULL, &s.tables) != VK_SUCCESS)
        return cannot("no memory for SMAA's tables");
    vkGetBufferMemoryRequirements(s.dev, s.tables, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX
        || vkAllocateMemory(s.dev, &ai, NULL, &s.tables_mem) != VK_SUCCESS
        || vkBindBufferMemory(s.dev, s.tables, s.tables_mem, 0) != VK_SUCCESS
        || vkMapMemory(s.dev, s.tables_mem, 0, VK_WHOLE_SIZE, 0, (void **)&to) != VK_SUCCESS)
        return cannot("no memory for SMAA's tables");
    memcpy(to, areaTexBytes, AREATEX_SIZE);
    memcpy(to + AREATEX_SIZE, searchTexBytes, SEARCHTEX_SIZE);
    return 1;
}

/* ---- a picture ----------------------------------------------------------- */

static int targets(int how, uint32_t w, uint32_t h, void (*idle)(void))
{
    int i, n = how == NV2A_VK_SMOOTH_SMAA ? TARGETS : 1;

    if (s.w != w || s.h != h) {
        if (s.out[LAST].image)
            idle();                     /* the old ones may still be read */
        for (i = 0; i < TARGETS; i++)
            image_free(&s.out[i]);
        s.w = w;
        s.h = h;
    }
    for (i = 0; i < n; i++)
        if (!s.out[i].image
            && !image_make(&s.out[i], NV2A_VK_SMOOTH_FORMAT, w, h, VK_IMAGE_USAGE_STORAGE_BIT
                           | VK_IMAGE_USAGE_SAMPLED_BIT
                           | (i == LAST ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0)))
            return 0;
    return 1;
}

static void bind(VkDescriptorSet set, VkImageView a, VkImageView b, VkImageView c, VkImageView out)
{
    const VkImageView view[BINDS] = { a, b, c, out };
    VkDescriptorImageInfo info[BINDS];
    VkWriteDescriptorSet w[BINDS];
    uint32_t i, n = 0;

    memset(info, 0, sizeof info);
    memset(w, 0, sizeof w);
    for (i = 0; i < BINDS; i++) {
        if (!view[i])
            continue;
        info[i].imageView = view[i];
        info[i].imageLayout = i == BIND_OUT ? VK_IMAGE_LAYOUT_GENERAL
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstSet = set;
        w[n].dstBinding = i;
        w[n].descriptorCount = 1;
        w[n].descriptorType = i == BIND_OUT ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                            : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[n++].pImageInfo = &info[i];
    }
    vkUpdateDescriptorSets(s.dev, n, w, 0, NULL);
}

int nv2a_vk_smooth_prepare(unsigned slot, int how, VkImage picture, VkFormat format, uint32_t w,
                           uint32_t h, void (*idle)(void))
{
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                    | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    VkFormatProperties fp;
    VkDescriptorSet *set = s.slot[slot].set;
    VkImageView from;

    if (s.slot[slot].from)
        vkDestroyImageView(s.dev, s.slot[slot].from, NULL);
    s.slot[slot].from = VK_NULL_HANDLE;
    if ((how != NV2A_VK_SMOOTH_FXAA && how != NV2A_VK_SMOOTH_SMAA) || !make())
        return 0;
    vkGetPhysicalDeviceFormatProperties(s.phys, format, &fp);
    if ((fp.optimalTilingFeatures & need) != need || !targets(how, w, h, idle))
        return 0;
    if (how == NV2A_VK_SMOOTH_FXAA ? !pipeline(FXAA)
        : !pipeline(EDGES) || !pipeline(WEIGHTS) || !pipeline(BLEND) || !tables_make())
        return 0;
    from = view_make(picture, format);
    if (!from)
        return 0;
    if (how == NV2A_VK_SMOOTH_FXAA) {
        bind(set[FXAA], from, VK_NULL_HANDLE, VK_NULL_HANDLE, s.out[LAST].view);
    } else {
        bind(set[EDGES], from, VK_NULL_HANDLE, VK_NULL_HANDLE, s.out[EDGE].view);
        bind(set[WEIGHTS], s.out[EDGE].view, s.area.view, s.search.view, s.out[WEIGHT].view);
        bind(set[BLEND], from, s.out[WEIGHT].view, VK_NULL_HANDLE, s.out[LAST].view);
    }
    s.slot[slot].from = from;
    s.slot[slot].picture = picture;
    s.slot[slot].how = how;
    return 1;
}

static VkPipelineStageFlags2 stage_of(VkAccessFlags2 access)
{
    return access & (READS | WRITES) ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                     : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags2 src, VkAccessFlags2 dst)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = stage_of(src);
    b.dstStageMask = stage_of(dst);
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = b.subresourceRange.layerCount = 1;
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

static void table_fill(VkCommandBuffer cmd, const Image *im, uint32_t w, uint32_t h,
                       VkDeviceSize at)
{
    VkBufferImageCopy c;

    memset(&c, 0, sizeof c);
    c.bufferOffset = at;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = w;
    c.imageExtent.height = h;
    c.imageExtent.depth = 1;
    barrier(cmd, im->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(cmd, s.tables, im->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier(cmd, im->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT, READS);
}

/* One pass into a target, then for `next` to read in `layout`. `before`: what
 * the picture before this one did with the target last. */
static void pass(VkCommandBuffer cmd, unsigned slot, int which, int target, VkAccessFlags2 before,
                 VkImageLayout layout, VkAccessFlags2 next)
{
    VkImage image = s.out[target].image;

    barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, before, WRITES);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipe[which]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.layout, 0, 1,
                            &s.slot[slot].set[which], 0, NULL);
    vkCmdDispatch(cmd, (s.w + 7) / 8, (s.h + 7) / 8, 1);
    barrier(cmd, image, VK_IMAGE_LAYOUT_GENERAL, layout, WRITES, next);
}

VkImage nv2a_vk_smooth_record(unsigned slot, VkCommandBuffer cmd)
{
    const VkAccessFlags2 copied = VK_ACCESS_2_TRANSFER_READ_BIT;
    const VkImageLayout read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout source = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const float size[4] = { 1.0f / (float)s.w, 1.0f / (float)s.h, (float)s.w, (float)s.h };
    VkImage picture = s.slot[slot].picture;

    barrier(cmd, picture, source, read, copied, READS);
    vkCmdPushConstants(cmd, s.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof size, size);
    if (s.slot[slot].how == NV2A_VK_SMOOTH_FXAA) {
        pass(cmd, slot, FXAA, LAST, copied, source, copied);
    } else {
        if (!s.filled) {
            table_fill(cmd, &s.area, AREATEX_WIDTH, AREATEX_HEIGHT, 0);
            table_fill(cmd, &s.search, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, AREATEX_SIZE);
            s.filled = 1;
        }
        pass(cmd, slot, EDGES, EDGE, READS, read, READS);
        pass(cmd, slot, WEIGHTS, WEIGHT, READS, read, READS);
        pass(cmd, slot, BLEND, LAST, copied, source, copied);
    }
    barrier(cmd, picture, read, source, READS, copied);
    return s.out[LAST].image;
}
