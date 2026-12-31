/*
 * nv2a_vk_fsr.h on a real card, with a picture that is worked out: a plane of fine
 * lines and discs that slides by a known amount a frame. It is sampled small and with the
 * jitter, as the renderer draws, and what FSR makes of it after 48 frames has to be nearer
 * to the large picture than the small one stretched is. With the motion or the jitter of
 * the wrong sign it has to be worse than with the right one: that pins both signs. Then
 * the picture's edges (edges.h). With FSR 3.1, then with FSR 4 where the card has it.
 */
#include "nv2a_vk_fsr.h"
#include "nv2a_vk_spirv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <windows.h>

enum { RW = 640, RH = 360, OW = 1280, OH = 720, FRAMES = 48 };

#define FNS(F) F(vkGetPhysicalDeviceMemoryProperties) F(vkGetPhysicalDeviceQueueFamilyProperties) \
    F(vkEnumeratePhysicalDevices) F(vkGetPhysicalDeviceProperties) F(vkCreateDevice) F(vkGetDeviceProcAddr) \
    F(vkGetDeviceQueue) F(vkCreateImage) F(vkGetImageMemoryRequirements) F(vkAllocateMemory) \
    F(vkBindImageMemory) F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) F(vkBindBufferMemory) \
    F(vkMapMemory) F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) \
    F(vkEndCommandBuffer) F(vkCmdPipelineBarrier) F(vkCmdCopyBufferToImage) F(vkCmdCopyImageToBuffer) \
    F(vkQueueSubmit) F(vkQueueWaitIdle) F(vkDestroyDevice) F(vkDestroyInstance) F(vkGetPhysicalDeviceFeatures2) \
    F(vkCreateImageView) F(vkCreateSampler) F(vkCreateShaderModule) F(vkCreateDescriptorSetLayout) \
    F(vkCreatePipelineLayout) F(vkCreateDescriptorPool) F(vkAllocateDescriptorSets) F(vkUpdateDescriptorSets) \
    F(vkCreateGraphicsPipelines) F(vkCmdBeginRendering) F(vkCmdEndRendering) F(vkCmdBindPipeline) \
    F(vkCmdBindDescriptorSets) F(vkCmdPushConstants) F(vkCmdSetViewport) F(vkCmdSetScissor) \
    F(vkCmdBindVertexBuffers) F(vkCmdDraw)
#define DECLARE(f) static PFN_##f f;
FNS(DECLARE)

static VkInstance s_inst;
static VkPhysicalDevice s_phys;
static VkDevice s_dev;
static VkQueue s_queue;
static VkCommandBuffer s_cmd;
static uint8_t *s_map;
static VkBuffer s_buf;

static uint32_t memory(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties m;

    vkGetPhysicalDeviceMemoryProperties(s_phys, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++)
        if ((bits >> i & 1) && (m.memoryTypes[i].propertyFlags & want) == want)
            return i;
    exit(2);
}

static int device(void)
{
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    PFN_vkGetInstanceProcAddr get = vk ? (PFN_vkGetInstanceProcAddr)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkPhysicalDevice list[8];
    uint32_t n = 8, q = 32, k;
    VkQueueFamilyProperties fam[32];
    float one = 1.0f;

    if (!get)
        return 0;
    app.apiVersion = VK_API_VERSION_1_3;
    ii.pApplicationInfo = &app;
    if (((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&ii, NULL, &s_inst) != VK_SUCCESS)
        return 0;
#define LOAD(f) f = (PFN_##f)get(s_inst, #f);
    FNS(LOAD)
    vkEnumeratePhysicalDevices(s_inst, &n, list);
    if (!n)
        return 0;
    s_phys = list[0];
    vkGetPhysicalDeviceQueueFamilyProperties(s_phys, &q, fam);
    for (k = 0; k < q; k++)
        if ((fam[k].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            break;
    if (k == q)
        return 0;
    /* What the renderer asks for now, and what may be added for FSR (RECOMP_FSR_TEST_BARE=1: not). */
    VkPhysicalDeviceVulkan13Features v13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
    VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
    VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11 }, have;
    VkPhysicalDeviceVulkan13Features h13 = v13;
    VkPhysicalDeviceVulkan12Features h12 = v12;
    VkPhysicalDeviceVulkan11Features h11 = v11;
    have = f;
    have.pNext = &h11;
    h11.pNext = &h12;
    h12.pNext = &h13;
    vkGetPhysicalDeviceFeatures2(s_phys, &have);
    v12.runtimeDescriptorArray = v12.descriptorBindingPartiallyBound = v12.timelineSemaphore = VK_TRUE;
    v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    v13.dynamicRendering = v13.synchronization2 = v13.shaderDemoteToHelperInvocation = VK_TRUE;
    f.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
    if (!getenv("RECOMP_FSR_TEST_BARE")) {
        f.features.shaderStorageImageExtendedFormats = have.features.shaderStorageImageExtendedFormats;
        f.features.shaderStorageImageWriteWithoutFormat = have.features.shaderStorageImageWriteWithoutFormat;
        f.features.shaderStorageImageReadWithoutFormat = have.features.shaderStorageImageReadWithoutFormat;
        f.features.shaderInt16 = have.features.shaderInt16;
        v11.storageBuffer16BitAccess = h11.storageBuffer16BitAccess;
        v12.shaderFloat16 = h12.shaderFloat16;
        v13.subgroupSizeControl = h13.subgroupSizeControl;
        v13.computeFullSubgroups = h13.computeFullSubgroups;
    }
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = k;
    qi.queueCount = 1;
    qi.pQueuePriorities = &one;
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    di.pNext = &f;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(s_phys, &di, NULL, &s_dev) != VK_SUCCESS)
        return 0;
    vkGetDeviceQueue(s_dev, k, 0, &s_queue);
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = k;
    VkCommandPool pool;
    vkCreateCommandPool(s_dev, &pi, NULL, &pool);
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(s_dev, &ai, &s_cmd);
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = 16u << 20;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
             | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    vkCreateBuffer(s_dev, &bi, NULL, &s_buf);
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(s_dev, s_buf, &r);
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size,
        memory(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkDeviceMemory mem;
    vkAllocateMemory(s_dev, &mi, NULL, &mem);
    vkBindBufferMemory(s_dev, s_buf, mem, 0);
    vkMapMemory(s_dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&s_map);
    return 1;
}

static Nv2aVkFsrImage image(VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags more)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    Nv2aVkFsrImage i = { VK_NULL_HANDLE, format };
    VkMemoryRequirements r;
    VkDeviceMemory mem;

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | more;
    vkCreateImage(s_dev, &ci, NULL, &i.image);
    vkGetImageMemoryRequirements(s_dev, i.image, &r);
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size,
                                memory(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    vkAllocateMemory(s_dev, &mi, NULL, &mem);
    vkBindImageMemory(s_dev, i.image, mem, 0);
    return i;
}

static void to(VkImage image, VkImageLayout from, VkImageLayout into,
               VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = into;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = { aspect, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
}

/* The plane at a point, in pixels of the large picture: 0 to 1. */
static float plane(float x, float y)
{
    float d = hypotf(fmodf(x + 6400.0f, 64.0f) - 32.0f, fmodf(y + 6400.0f, 64.0f) - 32.0f);
    float v = d < 20.0f ? 0.85f : 0.2f;

    if (fmodf(x * 0.9f + y * 0.35f + 9000.0f, 9.0f) < 2.0f)
        v = 1.0f - v;
    return v;
}

static float average(float x, float y, float size)
{
    float v = 0.0f;

    for (int i = 0; i < 16; i++)
        v += plane(x + ((float)(i & 3) + 0.5f) * size / 4.0f, y + ((float)(i >> 2) + 0.5f) * size / 4.0f);
    return v / 16.0f;
}

static uint32_t grey(float v)
{
    uint32_t g = (uint32_t)(v * 255.0f + 0.5f);

    return 0xFF000000u | g << 16 | g << 8 | g;
}

/* The mean square difference from the large picture after the last frame, over its middle. */
static double run(float motion_sign, float jitter_sign, int stretch)
{
    static int first = 1;
    static Nv2aVkFsrImage color, depth, motion, out;
    const float vx = 2.6f, vy = 1.2f;       /* of the large picture's pixels, a frame */
    const float kx = (float)OW / RW, ky = (float)OH / RH;
    uint32_t *c = (uint32_t *)s_map;
    float *z = (float *)(s_map + RW * RH * 4), *m = (float *)(s_map + RW * RH * 8);
    float ox = 0.0f, oy = 0.0f, jx, jy;
    double sum = 0.0;
    int i, x, y, n = 0;

    if (first) {
        color = image(VK_FORMAT_R8G8B8A8_UNORM, RW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        depth = image(VK_FORMAT_R32_SFLOAT, RW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        motion = image(VK_FORMAT_R32G32_SFLOAT, RW, RH, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        out = image(VK_FORMAT_R8G8B8A8_UNORM, OW, OH, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    }
    for (i = 0; i < (stretch ? 1 : FRAMES); i++) {
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        Nv2aVkFsrFrame f = {};

        ox = vx * (float)(stretch ? FRAMES - 1 : i);
        oy = vy * (float)(stretch ? FRAMES - 1 : i);
        nv2a_vk_fsr_jitter((uint32_t)i, RW, OW, &jx, &jy);
        if (stretch)
            jx = jy = 0.0f;
        /* The scene is moved right by jx: a pixel sees what is jx left of it. */
        for (y = 0; y < RH; y++)
            for (x = 0; x < RW; x++) {
                c[y * RW + x] = grey(plane(((float)x + 0.5f - jx) * kx - ox, ((float)y + 0.5f - jy) * ky - oy));
                z[y * RW + x] = 1.0f / 100.0f;
                m[2 * (y * RW + x)] = -vx / OW * motion_sign;
                m[2 * (y * RW + x) + 1] = -vy / OH * motion_sign;
            }
        if (stretch)
            break;
        vkBeginCommandBuffer(s_cmd, &bi);
        const Nv2aVkFsrImage *in[3] = { &color, &depth, &motion };
        const VkDeviceSize at[3] = { 0, RW * RH * 4, RW * RH * 8 };
        for (int k = 0; k < 3; k++) {
            VkBufferImageCopy up = {};
            up.bufferOffset = at[k];
            up.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            up.imageExtent = { RW, RH, 1 };
            to(in[k]->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(s_cmd, s_buf, in[k]->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
            to(in[k]->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        to(out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        f.cmd = s_cmd;
        f.color = color;
        f.depth = depth;
        f.motion = motion;
        f.out = out;
        f.jitter_x = jx * jitter_sign;
        f.jitter_y = jy * jitter_sign;
        f.ms = 1000.0f / 60.0f;
        f.fov = 0.8f;
        f.reset = i == 0;
        if (!nv2a_vk_fsr_record(&f)) {
            printf("FAIL: %s\n", nv2a_vk_fsr_says());
            exit(1);
        }
        if (i == FRAMES - 1) {
            VkBufferImageCopy down = {};
            down.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            down.imageExtent = { OW, OH, 1 };
            to(out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            vkCmdCopyImageToBuffer(s_cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_buf, 1, &down);
        }
        vkEndCommandBuffer(s_cmd);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s_cmd;
        if (vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(s_queue) != VK_SUCCESS) {
            printf("FAIL: the card was lost\n");
            exit(1);
        }
    }
    first = 0;
    std::vector<uint32_t> small(c, c + RW * RH);
    for (y = OH / 8; y < OH - OH / 8; y++)
        for (x = OW / 8; x < OW - OW / 8; x++, n++) {
            float want = average((float)x - ox, (float)y - oy, 1.0f), got;

            if (stretch) {
                float sx = ((float)x + 0.5f) / kx - 0.5f, sy = ((float)y + 0.5f) / ky - 0.5f;
                int ix = (int)sx, iy = (int)sy;
                float fx = sx - (float)ix, fy = sy - (float)iy;
#define S(a, b) ((float)(small[(iy + (b)) * RW + ix + (a)] & 255) / 255.0f)
                got = (S(0, 0) * (1 - fx) + S(1, 0) * fx) * (1 - fy) + (S(0, 1) * (1 - fx) + S(1, 1) * fx) * fy;
            } else {
                got = (float)(c[y * OW + x] & 255) / 255.0f;
            }
            sum += (double)(got - want) * (got - want);
        }
    return sum / n;
}

#include "edges.h"

int main(void)
{
    Nv2aVkFsrOf of;
    int bad = 0;
    static const char *const some[] = { "4.0.2", "3.0.9", "3.1.4", "3.10.1", "3.1.11", "2.3.4" };
    static const char *const more[] = { "4.0.9", "3.1.6", "4.1.2", "4.1.10", "2.3.4" };

    if (nv2a_vk_fsr_pick(some, 6, 0) != 4 || nv2a_vk_fsr_pick(some, 2, 0) != -1 || nv2a_vk_fsr_pick(some + 3, 1, 0) != -1
        || nv2a_vk_fsr_pick(more, 5, 1) != 3 || nv2a_vk_fsr_pick(more, 5, 0) != 1 || nv2a_vk_fsr_pick(some + 1, 5, 1) != -1) {
        printf("FAIL: the version picked\n");
        return 1;
    }

    if (!device()) {
        printf("skip: no Vulkan 1.3 device\n");
        return 77;
    }
    memset(&of, 0, sizeof of);
    of.phys = s_phys;
    of.dev = s_dev;
    of.proc = vkGetDeviceProcAddr;
    of.render_w = RW;
    of.render_h = RH;
    of.out_w = OW;
    of.out_h = OH;
    if (!nv2a_vk_fsr_open(&of)) {
        printf("skip: %s\n", nv2a_vk_fsr_says());
        return 77;
    }
    const double plain = run(1, 1, 1);
    /* Measured, of the stretched one: 3.1.6 0.61, 4.1.2 0.25; with a wrong sign 1.6 times it and more. */
    for (int four = 0; four < 2; four++) {
        of.four = four;
        if (!nv2a_vk_fsr_open(&of) || (four && !strncmp(nv2a_vk_fsr_says(), "FSR 3.1.", 8))) {
            /* A card without 4 has 3.1 again, and says so: no fault, and nothing new to measure. */
            printf("asked for %s: %s\n", four ? "4" : "3.1", nv2a_vk_fsr_says());
            bad |= strncmp(nv2a_vk_fsr_says(), "FSR 3.1.", 8) != 0;
            continue;
        }
        double right = run(1, 1, 0), motion = run(-1, 1, 0), jitter = run(1, -1, 0);
        printf("RESULT %s, mean square error x1000: stretched %.2f, FSR %.2f, motion turned round %.2f, jitter turned round %.2f\n",
               nv2a_vk_fsr_says(), plain * 1000, right * 1000, motion * 1000, jitter * 1000);
        bad |= !(right < (four ? 0.4 : 0.7) * plain);
        bad |= !(right < 0.8 * motion);
        bad |= !(right < 0.8 * jitter);
        bad |= edges();
    }
    nv2a_vk_fsr_close();
    vkDestroyDevice(s_dev, NULL);
    vkDestroyInstance(s_inst, NULL);
    printf("FSR on the renderer's device: %s\n", bad ? "FAILED" : "ok");
    return bad;
}
