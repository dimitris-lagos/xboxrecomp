/*
 * Part of fsr_test.cpp: the picture's edges, through the renderer's own shaders. No dashes
 * where the picture slides in from outside (reduce.frag), and a scene moved by the jitter
 * leaves no sample of its surface out (vertex.glsl).
 */
static VkImageView view(const Nv2aVkFsrImage &i, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
{
    VkImageViewCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView v = VK_NULL_HANDLE;

    ci.image = i.image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = i.format;
    ci.subresourceRange = { aspect, 0, 1, 0, 1 };
    vkCreateImageView(s_dev, &ci, NULL, &v);
    return v;
}

static VkPipelineShaderStageCreateInfo stage(VkShaderStageFlagBits which, const uint32_t *words, size_t bytes)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };

    ci.codeSize = bytes;
    ci.pCode = words;
    st.stage = which;
    st.pName = "main";
    vkCreateShaderModule(s_dev, &ci, NULL, &st.module);
    return st;
}

typedef struct { VkPipelineLayout layout; VkDescriptorSet set; VkPipeline pipe; } Pass;

/* `n` descriptors at `at`; with a vertex shader alone, into depths alone. */
static Pass pass(const VkPipelineShaderStageCreateInfo *st, uint32_t stages, VkDescriptorType type,
                 const uint32_t *at, uint32_t n, uint32_t push, uint32_t attributes, VkPrimitiveTopology topology)
{
    static const VkFormat out[3] = { VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R32_SFLOAT };
    static const VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkShaderStageFlags all = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[8] = {};
    VkVertexInputAttributeDescription va[16] = {};
    VkVertexInputBindingDescription vb = { 0, 16 * attributes, VK_VERTEX_INPUT_RATE_VERTEX };
    VkPipelineColorBlendAttachmentState blend[3] = {};
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool pool;
    Pass p = {};
    uint32_t i;

    for (i = 0; i < n; i++)
        b[i] = { at[i], type, 1, all, NULL };
    for (i = 0; i < attributes; i++)
        va[i] = { i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16 * i };
    for (i = 0; i < 3; i++)
        blend[i].colorWriteMask = 0xF;
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, n, b };
    vkCreateDescriptorSetLayout(s_dev, &sl, NULL, &set_layout);
    VkPushConstantRange range = { all, 0, push };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &set_layout, 1, &range };
    vkCreatePipelineLayout(s_dev, &pl, NULL, &p.layout);
    VkDescriptorPoolSize size = { type, n };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &size };
    vkCreateDescriptorPool(s_dev, &dp, NULL, &pool);
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &set_layout };
    vkAllocateDescriptorSets(s_dev, &ai, &p.set);

    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = attributes != 0;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = attributes;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = topology;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = ds.depthWriteEnable = stages == 1;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = stages == 1 ? 0 : 3;
    cb.pAttachments = blend;
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dynamic };
    VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    rc.colorAttachmentCount = cb.attachmentCount;
    rc.pColorAttachmentFormats = out;
    rc.depthAttachmentFormat = stages == 1 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rc };
    ci.stageCount = stages;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = p.layout;
    if (vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &ci, NULL, &p.pipe) != VK_SUCCESS) {
        printf("FAIL: a pipeline of the test\n");
        exit(1);
    }
    return p;
}

static void open_pass(const Pass &p, const VkImageView *color, uint32_t n, VkImageView depth, uint32_t w, uint32_t h,
                      const void *push, uint32_t bytes)
{
    VkRenderingAttachmentInfo ca[3] = {}, za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };

    for (uint32_t i = 0; i < n; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = color[i];
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    za.imageView = depth;
    za.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent = { w, h };
    ri.layerCount = 1;
    ri.colorAttachmentCount = n;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = depth ? &za : NULL;
    vkCmdBeginRendering(s_cmd, &ri);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 1, &p.set, 0, NULL);
    vkCmdPushConstants(s_cmd, p.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, bytes, push);
    vkCmdSetViewport(s_cmd, 0, 1, &vp);
    vkCmdSetScissor(s_cmd, 0, 1, &ri.renderArea);
}

static void begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

    vkBeginCommandBuffer(s_cmd, &bi);
}

static void end(void)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };

    vkEndCommandBuffer(s_cmd);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cmd;
    if (vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(s_queue) != VK_SUCCESS) {
        printf("FAIL: the card was lost\n");
        exit(1);
    }
}

/* A float of a half float's normal range, or 0, as one. */
static uint32_t half(float v)
{
    uint32_t b;

    memcpy(&b, &v, 4);
    return v == 0.0f ? 0 : (b >> 16 & 0x8000) | ((b >> 23 & 255) - 112) << 10 | (b >> 13 & 1023);
}

/* A bright sky that slides by (mx, my) of the small picture's pixels a frame, its motion two
 * samples to a pixel's width as the title's scene has it. How many pixels of what FSR makes
 * are darker than nine tenths of the sky, in the worst of the frames. */
static int dashes(float mx, float my)
{
    enum { SW = 2 * RW, KEPT = 24, SMALL = RW * RH * 4 };
    static const uint32_t at[3] = { 0, 1, 2 };
    static Nv2aVkFsrImage in[4], out[4];
    static VkImageView shown[3];
    static Pass reduce;
    /* colour; then the scene's motion, news and depth */
    const VkDeviceSize from[4] = { 0, SMALL, SMALL + SW * RH * 4, SMALL + SW * RH * 5 };
    int worst = 0;

    if (!reduce.pipe) {
        VkPipelineShaderStageCreateInfo st[2] = {
            stage(VK_SHADER_STAGE_VERTEX_BIT, nv2a_vk_rearrange_vert_spv, sizeof nv2a_vk_rearrange_vert_spv),
            stage(VK_SHADER_STAGE_FRAGMENT_BIT, nv2a_vk_reduce_frag_spv, sizeof nv2a_vk_reduce_frag_spv) };
        VkSamplerCreateInfo sa = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        VkSampler sampler;

        reduce = pass(st, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, at, 3, 16, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        vkCreateSampler(s_dev, &sa, NULL, &sampler);
        in[0] = image(VK_FORMAT_R8G8B8A8_UNORM, RW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        in[1] = image(VK_FORMAT_R16G16_SFLOAT, SW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        in[2] = image(VK_FORMAT_R8_UNORM, SW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        in[3] = image(VK_FORMAT_R32_SFLOAT, SW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        for (int i = 0; i < 3; i++) {
            out[i] = image(in[i + 1].format, RW, RH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            shown[i] = view(out[i]);
            VkDescriptorImageInfo info = { sampler, view(in[i + 1]), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, reduce.set, (uint32_t)i, 0, 1,
                                       VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info };
            vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
        }
        out[3] = image(VK_FORMAT_R8G8B8A8_UNORM, OW, OH, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    }
    for (int i = 0; i < KEPT; i++) {
        const int32_t push[4] = { RW, RH, OW, OH };
        const uint32_t by = half(my / RH) << 16 | half(mx / RW);
        uint32_t *c = (uint32_t *)s_map, *m = (uint32_t *)(s_map + from[1]);
        float *z = (float *)(s_map + from[3]);
        Nv2aVkFsrFrame f = {};
        float jx, jy;

        nv2a_vk_fsr_jitter((uint32_t)i, RW, OW, &jx, &jy);
        for (int y = 0; y < RH; y++)
            for (int x = 0; x < RW; x++) {
                float sx = (float)x + 0.5f - jx + mx * (float)i, sy = (float)y + 0.5f - jy + my * (float)i;

                c[y * RW + x] = grey(0.6f + 0.05f * sinf(sx * 0.07f) * cosf(sy * 0.05f) + 0.02f * sinf(sx * 0.9f + sy * 0.7f));
            }
        for (int k = 0; k < SW * RH; k++) {
            m[k] = by;
            z[k] = 1.0f / 100.0f;
        }
        memset(s_map + from[2], 0, SW * RH);
        begin();
        for (int k = 0; k < 4; k++) {
            VkBufferImageCopy b = {};

            b.bufferOffset = from[k];
            b.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            b.imageExtent = { k ? (uint32_t)SW : (uint32_t)RW, RH, 1 };
            to(in[k].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(s_cmd, s_buf, in[k].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b);
            to(in[k].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            to(out[k].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        open_pass(reduce, shown, 3, VK_NULL_HANDLE, RW, RH, push, sizeof push);
        vkCmdDraw(s_cmd, 3, 1, 0, 0);
        vkCmdEndRendering(s_cmd);
        for (int k = 0; k < 3; k++)
            to(out[k].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        f.cmd = s_cmd;
        f.color = in[0];
        f.motion = out[0];
        f.reactive = out[1];
        f.depth = out[2];
        f.out = out[3];
        f.jitter_x = jx;
        f.jitter_y = jy;
        f.ms = 5.0f;
        f.fov = 0.8f;
        f.reset = i == 0;
        if (!nv2a_vk_fsr_record(&f)) {
            printf("FAIL: %s\n", nv2a_vk_fsr_says());
            exit(1);
        }
        VkBufferImageCopy down = {};
        down.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        down.imageExtent = { OW, OH, 1 };
        to(out[3].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkCmdCopyImageToBuffer(s_cmd, out[3].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_buf, 1, &down);
        end();
        std::vector<uint32_t> got(c, c + OW * OH);
        int n = 0;
        for (uint32_t v : got)
            n += (v & 255) < 0.9f * 0.53f * 255.0f;     /* the sky is 0.53 at its darkest */
        worst = n > worst ? n : worst;
    }
    return worst;
}

/* A thing from x = `left` to past every other edge of a surface with two samples to a pixel's
 * width, moved by a jitter of (jx, jy) pixels: the samples it leaves out, and the first column
 * it covers. */
static int left_out(float left, float jx, float jy, int *first)
{
    enum { SW = 2 * RW, DRAW = 512, WORDS = 64, VERTS = 1024, ATTRIBUTES = 11, MOVED = 79 };
    static const uint32_t at[2] = { 0, 5 };             /* Draws, Words */
    static Nv2aVkFsrImage depth;
    static VkImageView depths;
    static Pass p;
    float *d = (float *)s_map, *v = (float *)(s_map + VERTS);
    const uint32_t push[13] = { 0 };
    const VkDeviceSize where = VERTS;
    int n = 0;

    if (!p.pipe) {
        VkPipelineShaderStageCreateInfo st
            = stage(VK_SHADER_STAGE_VERTEX_BIT, nv2a_vk_vert_spv, sizeof nv2a_vk_vert_spv);

        p = pass(&st, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, at, 2, sizeof push, ATTRIBUTES,
                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
        depth = image(VK_FORMAT_D32_SFLOAT, SW, RH,
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        depths = view(depth, VK_IMAGE_ASPECT_DEPTH_BIT);
        for (int i = 0; i < 2; i++) {
            VkDescriptorBufferInfo info = { s_buf, i ? (VkDeviceSize)DRAW : 0, i ? (VkDeviceSize)WORDS * 4 : (VkDeviceSize)DRAW };
            VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, p.set, at[i], 0, 1,
                                       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &info };
            vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
        }
    }
    memset(s_map, 0, VERTS + 4 * ATTRIBUTES * 16);
    d[0] = 2.0f / SW;                                   /* GpuDraw.surface, .moved (nv2a_vk_pipelines.h) */
    d[1] = 2.0f / RH;
    d[2] = d[3] = 1.0f;
    ((uint32_t *)d)[MOVED] = ((uint32_t)lrintf(jx * 2.0f / RW * 256.0f * 32767.0f) & 0xFFFF)
                           | (uint32_t)lrintf(jy * 2.0f / RH * 256.0f * 32767.0f) << 16;
    for (int i = 0; i < 4; i++) {
        float *o = v + i * ATTRIBUTES * 4;

        o[0] = i & 1 ? 2.0f * SW : left;
        o[1] = i & 2 ? 2.0f * RH : -(float)RH;
        o[2] = 0.5f;
        o[3] = 2.0f;                                    /* w: a thing of the scene, no rectangle of the screen's */
    }
    begin();
    to(depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_DEPTH_BIT);
    open_pass(p, NULL, 0, depths, SW, RH, push, sizeof push);
    vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_buf, &where);
    vkCmdDraw(s_cmd, 4, 1, 0, 0);
    vkCmdEndRendering(s_cmd);
    VkBufferImageCopy down = {};
    down.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
    down.imageExtent = { SW, RH, 1 };
    to(depth.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
    vkCmdCopyImageToBuffer(s_cmd, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_buf, 1, &down);
    end();
    std::vector<float> z((float *)s_map, (float *)s_map + SW * RH);
    for (float one : z)
        n += one == 0.0f;
    for (*first = 0; *first < SW && z[(RH / 2) * SW + *first] == 0.0f; ++*first)
        ;
    return n;
}

static int edges(void)
{
    static const float slides[][2] = { { 0, 0 }, { -0.3f, 0 }, { 0.3f, 0 }, { 0, -0.3f }, { 0, 0.3f }, { -0.4f, 0.28f },
                                       { -1.3f, 0 }, { -3, 0 } };
    static const float jitters[][2] = { { 0, 0 }, { -0.02f, -0.02f }, { -0.48f, -0.48f }, { 0.48f, 0.48f }, { 0.4f, -0.4f } };
    int bad = 0, first, n;

    for (const auto &s : slides) {
        n = dashes(s[0], s[1]);
        printf("a sky sliding by %+.2f %+.2f: %d dark pixels\n", s[0], s[1], n);
        bad |= n != 0;
    }
    for (const auto &j : jitters) {
        n = left_out(-100.0f, j[0], j[1], &first);
        printf("a scene moved by %+.2f %+.2f: %d samples left out\n", j[0], j[1], n);
        bad |= n != 0;
        /* An edge at sample 100 goes with it, two samples to a pixel. */
        left_out(100.0f, j[0], j[1], &first);
        if (first != (int)floorf(100.0f + 2.0f * j[0] + 0.5f)) {
            printf("FAIL: an edge at 100 is at %d\n", first);
            bad = 1;
        }
    }
    return bad;
}
