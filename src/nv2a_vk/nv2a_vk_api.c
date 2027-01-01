/* The Vulkan loader, opened at run time (nv2a_vk_api.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_vk_api.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define DEFINE(name) PFN_##name name;
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
NV2A_VK_GLOBAL(DEFINE)
NV2A_VK_INSTANCE(DEFINE)
NV2A_VK_DEVICE(DEFINE)
NV2A_VK_DEVICE_BLEND(DEFINE)

static int missing(const char *name)
{
    fprintf(stderr, "[NV2A-VK] the Vulkan driver has no %s\n", name);
    return 0;
}

int nv2a_vk_api_load(void)
{
#if defined(_WIN32)
    HMODULE lib = LoadLibraryA("vulkan-1.dll");

    if (!lib)
        return 0;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void *)
        GetProcAddress(lib, "vkGetInstanceProcAddr");
#elif !defined(__APPLE__)               /* there: not done yet */
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);

    if (!lib)                           /* Android's name for it */
        lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return 0;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#endif
    if (!vkGetInstanceProcAddr)
        return 0;
#define GLOBAL(name) \
    if (!(name = (PFN_##name)vkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        return missing(#name);
    NV2A_VK_GLOBAL(GLOBAL)
    return 1;
}

int nv2a_vk_api_load_instance(VkInstance instance)
{
#define INSTANCE(name) \
    if (!(name = (PFN_##name)vkGetInstanceProcAddr(instance, #name))) \
        return missing(#name);
    NV2A_VK_INSTANCE(INSTANCE)
    return 1;
}

/* RECOMP_NV2A_VK_UNSEEN_SHADERS=<number>, to test a first run again: the driver keeps what it
 * compiled by the shaders' words, so a number not used before, in the word that names the
 * compiler's version, makes every shader new to it. With RECOMP_NV2A_VK_PIPELINE_CACHE=0. */
static PFN_vkCreateShaderModule s_create_module;
static uint32_t s_unseen;

static VKAPI_ATTR VkResult VKAPI_CALL create_unseen(VkDevice device,
                                                    const VkShaderModuleCreateInfo *ci,
                                                    const VkAllocationCallbacks *alloc,
                                                    VkShaderModule *out)
{
    VkShaderModuleCreateInfo as = *ci;
    uint32_t *words = malloc(ci->codeSize);
    VkResult r;

    if (!words)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    memcpy(words, ci->pCode, ci->codeSize);
    words[2] ^= s_unseen & 0xFFFFu;
    as.pCode = words;
    r = s_create_module(device, &as, alloc, out);
    free(words);
    return r;
}

int nv2a_vk_api_load_device(VkDevice device)
{
    const char *e;

#define DEVICE(name) \
    if (!(name = (PFN_##name)vkGetDeviceProcAddr(device, #name))) \
        return missing(#name);
    NV2A_VK_DEVICE(DEVICE)
#define OPTIONAL(name) name = (PFN_##name)vkGetDeviceProcAddr(device, #name);
    NV2A_VK_DEVICE_BLEND(OPTIONAL)
    e = getenv("RECOMP_NV2A_VK_UNSEEN_SHADERS");
    s_unseen = e ? (uint32_t)strtoul(e, NULL, 10) : 0;
    if (s_unseen) {
        s_create_module = vkCreateShaderModule;
        vkCreateShaderModule = create_unseen;
    }
    return 1;
}
