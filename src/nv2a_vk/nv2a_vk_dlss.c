/* nv2a_vk_dlss.h. */
#include "nv2a_vk_dlss.h"
#include <stdio.h>
#include <string.h>

static char s_says[160] = "not asked for";
static int s_not;

const char *nv2a_vk_dlss_says(void) { return s_says; }

void nv2a_vk_dlss_not(const char *why)
{
    snprintf(s_says, sizeof s_says, "%s", why);
    s_not = 1;
}

#if defined(NV2A_VK_DLSS) && defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <nvsdk_ngx_vk.h>

#define PROJECT "5c0f0d1e-6b0a-4c55-9d0e-3a7f1b2c8e41"      /* any one, always the same */
#define ENGINE  "1.0"
#define MOST 32

static struct {
    int asked;                  /* the paths are there */
    wchar_t dir[1024], logs[1024];
    const wchar_t *dirs[1];
    NVSDK_NGX_FeatureCommonInfo info;
    int up;                     /* NGX runs on `device` */
    VkDevice device;
    NVSDK_NGX_Parameter *caps;
    NVSDK_NGX_Handle *handle;
    Nv2aVkDlssOf of;
} s;

static void refused(const char *what, NVSDK_NGX_Result r)
{
    snprintf(s_says, sizeof s_says, "%s (%08X)", what, (unsigned)r);
}

static void paths(void)
{
    DWORD n;

    if (s.asked)
        return;
    s.asked = 1;
    n = GetEnvironmentVariableW(L"RECOMP_NV2A_VK_DLSS_DIR", s.dir, 1024);
    if (!n || n >= 1024) {
        n = GetModuleFileNameW(NULL, s.dir, 1024);
        while (n && s.dir[n - 1] != L'\\' && s.dir[n - 1] != L'/')
            n--;
        s.dir[n] = 0;
    }
    n = GetTempPathW(1024, s.logs);
    if (!n || n >= 1024)
        wcscpy_s(s.logs, 1024, s.dir);
    s.dirs[0] = s.dir;
    s.info.PathListInfo.Path = s.dirs;
    s.info.PathListInfo.Length = 1;
}

static NVSDK_NGX_FeatureDiscoveryInfo discovery(void)
{
    NVSDK_NGX_FeatureDiscoveryInfo d;

    paths();
    memset(&d, 0, sizeof d);
    d.SDKVersion = NVSDK_NGX_Version_API;
    d.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    d.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    d.Identifier.v.ProjectDesc.ProjectId = PROJECT;
    d.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    d.Identifier.v.ProjectDesc.EngineVersion = ENGINE;
    d.ApplicationDataPath = s.logs;
    d.FeatureInfo = &s.info;
    return d;
}

static uint32_t names(const VkExtensionProperties *p, uint32_t n, char text[][VK_MAX_EXTENSION_NAME_SIZE],
                      const char **out)
{
    uint32_t i;

    if (n > MOST)
        return 0;
    for (i = 0; i < n; i++) {
        memcpy(text[i], p[i].extensionName, VK_MAX_EXTENSION_NAME_SIZE);
        text[i][VK_MAX_EXTENSION_NAME_SIZE - 1] = 0;
        out[i] = text[i];
    }
    return n;
}

const char *const *nv2a_vk_dlss_instance_extensions(uint32_t *n)
{
    static char text[MOST][VK_MAX_EXTENSION_NAME_SIZE];
    static const char *list[MOST];
    NVSDK_NGX_FeatureDiscoveryInfo d = discovery();
    VkExtensionProperties *p = NULL;
    uint32_t count = 0;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&d, &count, &p);

    *n = 0;
    if (NVSDK_NGX_FAILED(r) || (count && !p)) {
        refused("NGX does not say what it needs", r);
        s_not = 1;
        return list;
    }
    *n = names(p, count, text, list);
    return list;
}

const char *const *nv2a_vk_dlss_device_extensions(VkInstance instance, VkPhysicalDevice phys,
                                                  uint32_t *n)
{
    static char text[MOST][VK_MAX_EXTENSION_NAME_SIZE];
    static const char *list[MOST];
    NVSDK_NGX_FeatureDiscoveryInfo d = discovery();
    NVSDK_NGX_FeatureRequirement can;
    VkExtensionProperties *p = NULL;
    uint32_t count = 0;
    NVSDK_NGX_Result r;

    *n = 0;
    if (s_not)
        return list;
    memset(&can, 0, sizeof can);
    r = NVSDK_NGX_VULKAN_GetFeatureRequirements(instance, phys, &d, &can);
    if (NVSDK_NGX_FAILED(r) || can.FeatureSupported) {
        if (NVSDK_NGX_FAILED(r))
            refused("this card or its driver has no DLSS", r);
        else
            snprintf(s_says, sizeof s_says, "this card or its driver has no DLSS (reason %u)",
                     (unsigned)can.FeatureSupported);
        s_not = 1;
        return list;
    }
    r = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, phys, &d, &count, &p);
    if (NVSDK_NGX_FAILED(r) || (count && !p)) {
        refused("NGX does not say what it needs of the device", r);
        s_not = 1;
        return list;
    }
    *n = names(p, count, text, list);
    return list;
}

static void release(void)
{
    if (s.handle)
        NVSDK_NGX_VULKAN_ReleaseFeature(s.handle);
    s.handle = NULL;
}

void nv2a_vk_dlss_close(void)
{
    release();
    if (s.caps)
        NVSDK_NGX_VULKAN_DestroyParameters(s.caps);
    s.caps = NULL;
    if (s.up)
        NVSDK_NGX_VULKAN_Shutdown1(s.device);
    s.up = 0;
}

int nv2a_vk_dlss_open(const Nv2aVkDlssOf *of)
{
    NVSDK_NGX_Result r;
    int has = 0;

    if (s_not)
        return 0;
    if (s.up && s.device != of->of.dev)
        nv2a_vk_dlss_close();
    release();                  /* the one of this size is made by the first frame */
    s.of = *of;
    if (!s.up) {
        paths();
        r = NVSDK_NGX_VULKAN_Init_with_ProjectID(PROJECT, NVSDK_NGX_ENGINE_TYPE_CUSTOM, ENGINE,
                                                 s.logs, of->instance, of->of.phys, of->of.dev,
                                                 of->instance_proc, of->of.proc, &s.info,
                                                 NVSDK_NGX_Version_API);
        if (NVSDK_NGX_FAILED(r)) {
            refused("NGX could not start", r);
            return 0;
        }
        s.up = 1;
        s.device = of->of.dev;
        r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&s.caps);
        if (NVSDK_NGX_FAILED(r)) {
            refused("NGX does not say what it can", r);
            s.caps = NULL;
            nv2a_vk_dlss_close();
            return 0;
        }
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(s.caps, NVSDK_NGX_Parameter_SuperSampling_Available,
                                                  &has)) || !has) {
        int why = 0;

        NVSDK_NGX_Parameter_GetI(s.caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &why);
        refused("no DLSS: its DLL, the card or the driver", (NVSDK_NGX_Result)why);
        nv2a_vk_dlss_close();
        return 0;
    }
    snprintf(s_says, sizeof s_says, "DLSS");
    return 1;
}

static NVSDK_NGX_PerfQuality_Value quality(void)
{
    const float by = (float)s.of.of.out_h / (float)s.of.of.render_h;

    return by <= 1.01f ? NVSDK_NGX_PerfQuality_Value_DLAA
         : by < 1.6f ? NVSDK_NGX_PerfQuality_Value_MaxQuality
         : by < 1.85f ? NVSDK_NGX_PerfQuality_Value_Balanced
         : by < 2.5f ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                     : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}

/* The parameters are set here by name: NVIDIA's helpers want Direct3D's and CUDA's headers too. */
#define PU(name, v) NVSDK_NGX_Parameter_SetUI(s.caps, NVSDK_NGX_Parameter_##name, v)
#define PI(name, v) NVSDK_NGX_Parameter_SetI(s.caps, NVSDK_NGX_Parameter_##name, v)
#define PF(name, v) NVSDK_NGX_Parameter_SetF(s.caps, NVSDK_NGX_Parameter_##name, v)
#define PP(name, v) NVSDK_NGX_Parameter_SetVoidPointer(s.caps, NVSDK_NGX_Parameter_##name, v)

static int create(VkCommandBuffer cmd)
{
    NVSDK_NGX_Result r;

    PU(CreationNodeMask, 1);
    PU(VisibilityNodeMask, 1);
    PU(Width, s.of.of.render_w);
    PU(Height, s.of.of.render_h);
    PU(OutWidth, s.of.of.out_w);
    PU(OutHeight, s.of.of.out_h);
    PI(PerfQualityValue, quality());
    /* Depth is 1 / w: near 1, far 0. The colours are a screen's, 0 to 1. */
    PI(DLSS_Feature_Create_Flags, NVSDK_NGX_DLSS_Feature_Flags_MVLowRes
                                  | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
                                  | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure);
    PI(DLSS_Enable_Output_Subrects, 0);
    r = NVSDK_NGX_VULKAN_CreateFeature1(s.device, cmd, NVSDK_NGX_Feature_SuperSampling, s.caps,
                                        &s.handle);
    if (NVSDK_NGX_FAILED(r)) {
        s.handle = NULL;
        refused("DLSS does not take these sizes", r);
        return 0;
    }
    return 1;
}

static NVSDK_NGX_Resource_VK resource(const Nv2aVkFsrImage *i, VkImageView view, int out)
{
    NVSDK_NGX_Resource_VK r;

    memset(&r, 0, sizeof r);
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.ReadWrite = out != 0;
    r.Resource.ImageViewInfo.ImageView = view;
    r.Resource.ImageViewInfo.Image = i->image;
    r.Resource.ImageViewInfo.SubresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.Resource.ImageViewInfo.SubresourceRange.levelCount = 1;
    r.Resource.ImageViewInfo.SubresourceRange.layerCount = 1;
    r.Resource.ImageViewInfo.Format = i->format;
    r.Resource.ImageViewInfo.Width = out ? s.of.of.out_w : s.of.of.render_w;
    r.Resource.ImageViewInfo.Height = out ? s.of.of.out_h : s.of.of.render_h;
    return r;
}

int nv2a_vk_dlss_record(const Nv2aVkDlssFrame *f)
{
    NVSDK_NGX_Resource_VK color, depth, motion, mask, out;
    NVSDK_NGX_Result r;

    if (!s.up || (!s.handle && !create(f->f.cmd)))
        return 0;
    color = resource(&f->f.color, f->color, 0);
    depth = resource(&f->f.depth, f->depth, 0);
    motion = resource(&f->f.motion, f->motion, 0);
    mask = resource(&f->f.reactive, f->reactive, 0);
    out = resource(&f->f.out, f->out, 1);
    PP(Color, &color);
    PP(Output, &out);
    PP(Depth, &depth);
    PP(MotionVectors, &motion);
    /* Its meaning is the reactive mask's: how much the frame at hand counts. */
    PP(DLSS_Input_Bias_Current_Color_Mask, f->f.reactive.image ? &mask : NULL);
    PF(Jitter_Offset_X, f->f.jitter_x);
    PF(Jitter_Offset_Y, f->f.jitter_y);
    PF(MV_Scale_X, (float)s.of.of.render_w);
    PF(MV_Scale_Y, (float)s.of.of.render_h);
    PU(DLSS_Render_Subrect_Dimensions_Width, s.of.of.render_w);
    PU(DLSS_Render_Subrect_Dimensions_Height, s.of.of.render_h);
    PF(DLSS_Pre_Exposure, 1.0f);
    PF(DLSS_Exposure_Scale, 1.0f);
    PF(FrameTimeDeltaInMsec, f->f.ms);
    PI(Reset, f->f.reset != 0);
    r = NVSDK_NGX_VULKAN_EvaluateFeature_C(f->f.cmd, s.handle, s.caps, NULL);
    if (NVSDK_NGX_FAILED(r))
        refused("a frame was refused", r);
    return !NVSDK_NGX_FAILED(r);
}

#else

const char *const *nv2a_vk_dlss_instance_extensions(uint32_t *n) { *n = 0; return NULL; }
const char *const *nv2a_vk_dlss_device_extensions(VkInstance instance, VkPhysicalDevice phys,
                                                  uint32_t *n)
{
    (void)instance; (void)phys;
    *n = 0;
    return NULL;
}
int nv2a_vk_dlss_open(const Nv2aVkDlssOf *of)
{
    (void)of;
    if (!s_not)
        nv2a_vk_dlss_not("built without DLSS");
    return 0;
}
void nv2a_vk_dlss_close(void) {}
int nv2a_vk_dlss_record(const Nv2aVkDlssFrame *f) { (void)f; return 0; }

#endif
