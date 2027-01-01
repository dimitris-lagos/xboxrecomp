/* nv2a_vk_fsr.h. C++ for the helpers of AMD's Vulkan header. */
#include "nv2a_vk_fsr.h"
#include <stdio.h>
#include <string.h>

static char s_says[160] = "not asked for";

extern "C" const char *nv2a_vk_fsr_says(void) { return s_says; }

/* Whatever the order. 4 is a network, for cards of its own: only when it is asked for. */
extern "C" int nv2a_vk_fsr_pick(const char *const *names, uint32_t n, int four)
{
    int best = -1, most = -1, major, minor, patch;

    for (uint32_t i = 0; i < n; i++) {
        if (!names[i] || sscanf(names[i], "%d.%d.%d", &major, &minor, &patch) != 3)
            continue;
        if (four ? major != 4 : major != 3 || minor != 1)
            continue;
        if (minor * 1000 + patch > most) {
            most = minor * 1000 + patch;
            best = (int)i;
        }
    }
    return best;
}

/* Halton's sequence, as AMD's own query gives it; here so that DLSS has it without AMD's DLLs. */
static float halton(uint32_t i, uint32_t base)
{
    float f = 1.0f, r = 0.0f;

    for (; i; i /= base) {
        f /= (float)base;
        r += f * (float)(i % base);
    }
    return r;
}

extern "C" void nv2a_vk_fsr_jitter(uint32_t n, uint32_t render_w, uint32_t out_w, float *x, float *y)
{
    float ratio = render_w ? (float)out_w / (float)render_w : 1.0f;
    uint32_t phases = (uint32_t)(8.0f * ratio * ratio);

    n = n % (phases ? phases : 1u) + 1u;
    *x = halton(n, 2) - 0.5f;
    *y = halton(n, 3) - 0.5f;
}

#if defined(NV2A_VK_FSR) && defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ffx_api.h>
#include <vk/ffx_api_vk.h>
#include <ffx_upscale.h>

static struct {
    HMODULE dll;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    ffxContext context;
    Nv2aVkFsrOf of;
} s;

static void message(uint32_t type, const wchar_t *text)
{
    fprintf(stderr, "[NV2A-VK] FSR (%u): %ls\n", type, text);
}

/* The loader finds the upscaler's DLL beside itself: so by its whole path. */
static int loaded(void)
{
    wchar_t path[1024];
    DWORD n;

    if (s.dll)
        return 1;
    n = GetEnvironmentVariableW(L"RECOMP_NV2A_VK_FSR_DIR", path, 900);
    if (!n || n >= 900) {
        n = GetModuleFileNameW(NULL, path, 900);
        while (n && path[n - 1] != L'\\' && path[n - 1] != L'/')
            n--;
    } else if (path[n - 1] != L'\\' && path[n - 1] != L'/') {
        path[n++] = L'\\';
    }
    wcscpy_s(path + n, 1024 - n, L"amd_fidelityfx_loader_vk.dll");
    s.dll = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!s.dll) {
        snprintf(s_says, sizeof s_says, "amd_fidelityfx_loader_vk.dll is not there (%lu)",
                 GetLastError());
        return 0;
    }
    s.create = (PfnFfxCreateContext)GetProcAddress(s.dll, "ffxCreateContext");
    s.destroy = (PfnFfxDestroyContext)GetProcAddress(s.dll, "ffxDestroyContext");
    s.query = (PfnFfxQuery)GetProcAddress(s.dll, "ffxQuery");
    s.dispatch = (PfnFfxDispatch)GetProcAddress(s.dll, "ffxDispatch");
    if (s.create && s.destroy && s.query && s.dispatch)
        return 1;
    FreeLibrary(s.dll);
    s.dll = NULL;
    snprintf(s_says, sizeof s_says, "the DLL is not the one expected");
    return 0;
}

/* The FSR 3.1, or 4, the DLL has for this card. (Names and ids belong together in one query only.) */
static int version_of(VkDeviceContext *device, int four, uint64_t *id)
{
    ffxQueryDescGetVersions q = {};
    uint64_t ids[16], count = 0;
    const char *names[16];

    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = device;
    q.outputCount = &count;
    if (s.query(NULL, &q.header) != FFX_API_RETURN_OK || !count) {
        snprintf(s_says, sizeof s_says, "the DLL has no upscaler for this card");
        return 0;
    }
    if (count > 16)
        count = 16;
    q.versionIds = ids;
    q.versionNames = names;
    if (s.query(NULL, &q.header) != FFX_API_RETURN_OK)
        return 0;
    int i = nv2a_vk_fsr_pick(names, (uint32_t)count, four);
    if (i < 0) {
        snprintf(s_says, sizeof s_says, "the DLL has no FSR %s for this card (its newest: %s)",
                 four ? "4" : "3.1", names[0] ? names[0] : "?");
        return 0;
    }
    *id = ids[i];
    snprintf(s_says, sizeof s_says, "FSR %s", names[i]);
    return 1;
}

/* nv2a_vk_fsr_ahead()'s. While it runs, `s` is its own. */
static struct {
    HANDLE thread;
    Nv2aVkFsrOf of;
    void (*first)(const Nv2aVkFsrOf *of);
    int made;
} s_job;

static void job_wait(void)
{
    if (!s_job.thread)
        return;
    WaitForSingleObject(s_job.thread, INFINITE);
    CloseHandle(s_job.thread);
    s_job.thread = NULL;
}

static void context_drop(void)
{
    if (s.context)
        s.destroy(&s.context, NULL);
    s.context = NULL;
}

extern "C" void nv2a_vk_fsr_close(void)
{
    job_wait();
    context_drop();
}

static int open_version(const Nv2aVkFsrOf *of, int four)
{
    ffxCreateContextDescUpscale up = {};
    ffxCreateBackendVKDesc vk = {};
    ffxOverrideVersion version = {};
    ffxCreateContextDescUpscaleVersion built = {};
    ffxReturnCode_t r;

    vk.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    vk.deviceContext.vkDevice = of->dev;
    vk.deviceContext.vkPhysicalDevice = of->phys;
    vk.deviceContext.vkDeviceProcAddr = of->proc;
    if (!version_of(&vk.deviceContext, four, &version.versionId))
        return 0;
    version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &vk.header;
    vk.header.pNext = &version.header;
    built.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    built.version = FFX_UPSCALER_VERSION;       /* of the headers, not the one asked for */
    version.header.pNext = &built.header;
    /* A w-buffer holds 1 / w: near 1, far 0, no end. The title's colours are a screen's. */
    up.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE
             | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    if (GetEnvironmentVariableA("RECOMP_NV2A_VK_FSR_CHECK", NULL, 0)) {
        up.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
        up.fpMessage = message;
    }
    up.maxRenderSize.width = of->render_w;
    up.maxRenderSize.height = of->render_h;
    up.maxUpscaleSize.width = of->out_w;
    up.maxUpscaleSize.height = of->out_h;
    r = s.create(&s.context, &up.header, NULL);
    if (r != FFX_API_RETURN_OK) {
        s.context = NULL;
        snprintf(s_says, sizeof s_says, "FSR %s could not start (%u)", four ? "4" : "3.1", (unsigned)r);
        return 0;
    }
    return 1;
}

static int open_now(const Nv2aVkFsrOf *of)
{
    if (!loaded())
        return 0;
    if (!of->four || !open_version(of, 1)) {
        if (of->four)
            fprintf(stderr, "[NV2A-VK] FSR 3.1 in place of 4: %s\n", s_says);
        if (!open_version(of, 0))
            return 0;
    }
    s.of = *of;
    return 1;
}

static int open_is(const Nv2aVkFsrOf *of) { return s.context && !memcmp(&s.of, of, sizeof *of); }

extern "C" int nv2a_vk_fsr_open(const Nv2aVkFsrOf *of)
{
    job_wait();
    if (open_is(of))
        return 1;
    context_drop();
    return open_now(of);
}

static DWORD WINAPI job_run(LPVOID unused)
{
    ULONGLONG from = GetTickCount64(), made;

    (void)unused;
    s_job.made = open_now(&s_job.of);
    if (!s_job.made)
        return 0;
    made = GetTickCount64();
    s_job.first(&s_job.of);
    fprintf(stderr, "[NV2A-VK] %s for %ux%u to %ux%u made behind the title, %llu ms and %llu ms for"
                    " a first frame\n", s_says, s_job.of.render_w, s_job.of.render_h, s_job.of.out_w,
            s_job.of.out_h, (unsigned long long)(made - from),
            (unsigned long long)(GetTickCount64() - made));
    return 0;
}

extern "C" int nv2a_vk_fsr_busy(void)
{
    return s_job.thread && WaitForSingleObject(s_job.thread, 0) != WAIT_OBJECT_0;
}

extern "C" int nv2a_vk_fsr_ahead(const Nv2aVkFsrOf *of, void (*first)(const Nv2aVkFsrOf *of))
{
    if (nv2a_vk_fsr_busy())
        return 0;
    if (s_job.thread) {
        job_wait();
        if (!s_job.made && !memcmp(&s_job.of, of, sizeof *of))
            return -1;
    }
    if (open_is(of))
        return 1;
    context_drop();
    s_job.of = *of;
    s_job.first = first;
    s_job.made = 0;
    s_job.thread = CreateThread(NULL, 0, job_run, NULL, 0, NULL);
    return s_job.thread ? 0 : 1;        /* then open() makes it */
}

static FfxApiResource resource(const Nv2aVkFsrImage *i, uint32_t w, uint32_t h, int out)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = i->format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = ci.arrayLayers = 1;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (out ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
    return ffxApiGetResourceVK((void *)i->image, ffxApiGetImageResourceDescriptionVK(i->image, ci, 0),
                               out ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                                   : FFX_API_RESOURCE_STATE_COMPUTE_READ);
}

extern "C" int nv2a_vk_fsr_record(const Nv2aVkFsrFrame *f)
{
    ffxDispatchDescUpscale d = {};
    const uint32_t w = s.of.render_w, h = s.of.render_h;
    ffxReturnCode_t r;

    if (!s.context)
        return 0;
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = f->cmd;
    d.color = resource(&f->color, w, h, 0);
    d.depth = resource(&f->depth, w, h, 0);
    d.motionVectors = resource(&f->motion, w, h, 0);
    if (f->reactive.image)
        d.reactive = resource(&f->reactive, w, h, 0);
    d.output = resource(&f->out, s.of.out_w, s.of.out_h, 1);
    /* As much as the scene was moved right and down (the test measures both signs). */
    d.jitterOffset.x = f->jitter_x;
    d.jitterOffset.y = f->jitter_y;
    d.motionVectorScale.x = (float)w;
    d.motionVectorScale.y = (float)h;
    d.renderSize.width = w;
    d.renderSize.height = h;
    d.upscaleSize.width = s.of.out_w;
    d.upscaleSize.height = s.of.out_h;
    d.enableSharpening = f->sharpness > 0.0f;
    d.sharpness = f->sharpness;
    d.frameTimeDelta = f->ms;
    d.preExposure = 1.0f;
    d.reset = f->reset != 0;
    d.cameraNear = 3.402823466e+38f;        /* inverted: the two change places */
    d.cameraFar = 1.0f;
    d.cameraFovAngleVertical = f->fov;
    d.viewSpaceToMetersFactor = 1.0f;
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    r = s.dispatch(&s.context, &d.header);
    if (r != FFX_API_RETURN_OK)
        snprintf(s_says, sizeof s_says, "a frame was refused (%u)", (unsigned)r);
    return r == FFX_API_RETURN_OK;
}

#else

extern "C" int nv2a_vk_fsr_open(const Nv2aVkFsrOf *of)
{
    (void)of;
    snprintf(s_says, sizeof s_says, "built without FSR");
    return 0;
}
extern "C" int nv2a_vk_fsr_ahead(const Nv2aVkFsrOf *of, void (*first)(const Nv2aVkFsrOf *of))
{
    (void)of;
    (void)first;
    return 1;
}
extern "C" int nv2a_vk_fsr_busy(void) { return 0; }
extern "C" void nv2a_vk_fsr_close(void) {}
extern "C" int nv2a_vk_fsr_record(const Nv2aVkFsrFrame *f) { (void)f; return 0; }

#endif
