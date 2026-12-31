/* A finished picture drawn into the window's image (nv2a_vk_window_draw.h). */
#include <stdint.h>
#include <string.h>

#include "nv2a_vk_window_draw.h"
#include "nv2a_vk_present_spirv.h"
#include "platform/host_log.h"

#define SLOTS NV2A_VK_WINDOW_DRAW_SLOTS

static struct {
    VkPhysicalDevice phys;
    VkDevice dev;
    int made;                           /* -1: cannot be */
    VkSampler sampler[2];               /* linear, nearest */
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool pool;
    VkPipeline pipe;
    struct {
        VkDescriptorSet set[2];         /* by sampler */
        VkBuffer buffer;
        VkDeviceMemory mem;
        uint32_t *rgb;                  /* the palette, 0x00BBGGRR */
        VkImage picture;
        VkImageView view;
    } slot[SLOTS];
} d;

void nv2a_vk_window_draw_start(VkPhysicalDevice phys, VkDevice dev)
{
    d.phys = phys;
    d.dev = dev;
}

static int slot_make(unsigned slot)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    const VkDescriptorSetLayout layouts[2] = { d.set_layout, d.set_layout };
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkPhysicalDeviceMemoryProperties mem;
    VkMemoryRequirements req;
    uint32_t i;

    bi.size = 256 * 4;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (vkCreateBuffer(d.dev, &bi, NULL, &d.slot[slot].buffer) != VK_SUCCESS)
        return 0;
    vkGetPhysicalDeviceMemoryProperties(d.phys, &mem);
    vkGetBufferMemoryRequirements(d.dev, d.slot[slot].buffer, &req);
    for (i = 0; i < mem.memoryTypeCount; i++)
        if (req.memoryTypeBits >> i & 1 && (mem.memoryTypes[i].propertyFlags & want) == want)
            break;
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = i;
    ai.descriptorPool = d.pool;
    ai.descriptorSetCount = 2;
    ai.pSetLayouts = layouts;
    return i < mem.memoryTypeCount
        && vkAllocateMemory(d.dev, &mi, NULL, &d.slot[slot].mem) == VK_SUCCESS
        && vkBindBufferMemory(d.dev, d.slot[slot].buffer, d.slot[slot].mem, 0) == VK_SUCCESS
        && vkMapMemory(d.dev, d.slot[slot].mem, 0, VK_WHOLE_SIZE, 0,
                       (void **)&d.slot[slot].rgb) == VK_SUCCESS
        && vkAllocateDescriptorSets(d.dev, &ai, d.slot[slot].set) == VK_SUCCESS;
}

static int pipeline_make(VkFormat window)
{
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo stage[2];
    VkPipelineVertexInputStateCreateInfo in
        = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia
        = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs
        = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms
        = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState all = {0};
    VkPipelineColorBlendStateCreateInfo cb
        = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    const VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo gi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    int ok;

    mi.codeSize = sizeof nv2a_vk_window_vert_spv;
    mi.pCode = nv2a_vk_window_vert_spv;
    ok = vkCreateShaderModule(d.dev, &mi, NULL, &vert) == VK_SUCCESS;
    mi.codeSize = sizeof nv2a_vk_window_frag_spv;
    mi.pCode = nv2a_vk_window_frag_spv;
    ok = ok && vkCreateShaderModule(d.dev, &mi, NULL, &frag) == VK_SUCCESS;
    memset(stage, 0, sizeof stage);
    stage[0].sType = stage[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stage[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stage[0].module = vert;
    stage[1].module = frag;
    stage[0].pName = stage[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    vp.viewportCount = vp.scissorCount = 1;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    all.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                       | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cb.attachmentCount = 1;
    cb.pAttachments = &all;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &window;
    gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = stage;
    gi.pVertexInputState = &in;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = d.layout;
    ok = ok && vkCreateGraphicsPipelines(d.dev, VK_NULL_HANDLE, 1, &gi, NULL, &d.pipe)
               == VK_SUCCESS;
    if (vert)
        vkDestroyShaderModule(d.dev, vert, NULL);
    if (frag)
        vkDestroyShaderModule(d.dev, frag, NULL);
    return ok;
}

/* Once: the window's format stays (surface_again()). */
static int make(VkFormat window)
{
    VkSamplerCreateInfo sc = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkDescriptorSetLayoutBinding b[2];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    const VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT, 0, 4 * sizeof(float) };
    VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize sizes[2];
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    unsigned i;

    if (d.made)
        return d.made > 0;
    d.made = -1;
    sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    memset(b, 0, sizeof b);
    for (i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        b[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[i].type = b[i].descriptorType;
        sizes[i].descriptorCount = 2 * SLOTS;
        sc.magFilter = sc.minFilter = i ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        if (vkCreateSampler(d.dev, &sc, NULL, &d.sampler[i]) != VK_SUCCESS)
            return 0;
    }
    li.bindingCount = 2;
    li.pBindings = b;
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &d.set_layout;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &range;
    dpi.maxSets = 2 * SLOTS;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorSetLayout(d.dev, &li, NULL, &d.set_layout) != VK_SUCCESS
        || vkCreatePipelineLayout(d.dev, &pi, NULL, &d.layout) != VK_SUCCESS
        || vkCreateDescriptorPool(d.dev, &dpi, NULL, &d.pool) != VK_SUCCESS
        || !pipeline_make(window))
        return 0;
    for (i = 0; i < SLOTS; i++)
        if (!slot_make(i))
            return 0;
    d.made = 1;
    return 1;
}

/* Between the draw and what writes the picture before and after it: a copy, or the smoothing's
 * compute pass. Named here though those have barriers to and from the transfer stage: a
 * Mali-G68 drew blocks of the next picture without. */
static void barrier(VkCommandBuffer cmd, VkImage picture, int to_draw)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    const VkPipelineStageFlags2 others = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT
                                       | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = to_draw ? others : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    b.dstStageMask = to_draw ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : others;
    b.dstAccessMask = to_draw ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                              : VK_ACCESS_2_TRANSFER_READ_BIT;
    b.oldLayout = to_draw ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = to_draw ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                          : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = picture;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = b.subresourceRange.layerCount = 1;
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
}

int nv2a_vk_window_draw_prepare(unsigned slot, VkCommandBuffer cmd, VkImage picture,
                                VkFormat format, const uint8_t *rgb, VkFormat window)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkDescriptorImageInfo image[2];
    VkDescriptorBufferInfo palette = {0};
    VkWriteDescriptorSet w[4];
    static int said;
    uint32_t i;

    if (make(window)) {
        if (d.slot[slot].view)
            vkDestroyImageView(d.dev, d.slot[slot].view, NULL);
        vi.image = picture;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(d.dev, &vi, NULL, &d.slot[slot].view) != VK_SUCCESS)
            d.slot[slot].view = VK_NULL_HANDLE;
    }
    if (d.made < 0 || !d.slot[slot].view) {
        if (!said++)
            xbox_HostLog("[NV2A-VK] window: pictures cannot be drawn, it stays black\n");
        return 0;
    }
    for (i = 0; i < 256; i++)
        d.slot[slot].rgb[i] = rgb ? rgb[i * 3] | (uint32_t)rgb[i * 3 + 1] << 8
                                    | (uint32_t)rgb[i * 3 + 2] << 16
                                  : i * 0x010101u;
    palette.buffer = d.slot[slot].buffer;
    palette.range = VK_WHOLE_SIZE;
    memset(w, 0, sizeof w);
    for (i = 0; i < 4; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = d.slot[slot].set[i / 2];
        w[i].dstBinding = i % 2;
        w[i].descriptorCount = 1;
        w[i].descriptorType = i % 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                    : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (i % 2) {
            w[i].pBufferInfo = &palette;
            continue;
        }
        image[i / 2].sampler = d.sampler[i / 2];
        image[i / 2].imageView = d.slot[slot].view;
        image[i / 2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        w[i].pImageInfo = &image[i / 2];
    }
    vkUpdateDescriptorSets(d.dev, 4, w, 0, NULL);
    d.slot[slot].picture = picture;
    barrier(cmd, picture, 1);
    return 1;
}

void nv2a_vk_window_draw(unsigned slot, VkCommandBuffer cmd, const VkOffset3D to[2],
                         const VkOffset3D from[2], uint32_t w, uint32_t h, int nearest)
{
    const float part[4] = { (float)from[0].x / (float)w, (float)from[0].y / (float)h,
                            (float)from[1].x / (float)w, (float)from[1].y / (float)h };
    VkViewport v = {0};
    VkRect2D r;

    if (to[1].x <= to[0].x || to[1].y <= to[0].y)
        return;
    r.offset.x = to[0].x;
    r.offset.y = to[0].y;
    r.extent.width = (uint32_t)(to[1].x - to[0].x);
    r.extent.height = (uint32_t)(to[1].y - to[0].y);
    v.x = (float)to[0].x;
    v.y = (float)to[0].y;
    v.width = (float)r.extent.width;
    v.height = (float)r.extent.height;
    v.maxDepth = 1.0f;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, 1,
                            &d.slot[slot].set[nearest != 0], 0, NULL);
    vkCmdSetViewport(cmd, 0, 1, &v);
    vkCmdSetScissor(cmd, 0, 1, &r);
    vkCmdPushConstants(cmd, d.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof part, part);
    vkCmdDraw(cmd, 4, 1, 0, 0);
}

void nv2a_vk_window_draw_done(unsigned slot, VkCommandBuffer cmd)
{
    barrier(cmd, d.slot[slot].picture, 0);
}
