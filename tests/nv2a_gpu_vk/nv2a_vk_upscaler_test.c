/*
 * An upscaler switched on and off while a title draws, as the settings menu does it: with
 * it off each frame is byte for byte that of before it was ever on, with anti-aliasing or
 * without, and neither Vulkan's objects nor the process grow with the switches. With FSR in
 * the build (CMakeLists.txt) also FSR itself, and that a choice that cannot be is off again
 * and said so. 77, skipped, where there is no Vulkan 1.3 device. Synthetic data only.
 */
#define MEM_BYTES 0x500000u
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "nv2a_gpu_scenes.h"
#include <psapi.h>
#include "../../src/nv2a_vk/host/nv2a_vk_host.h"
#include "../../src/nv2a_vk/nv2a_vk_settings.h"
#include "guest_dirty.h"
#include "platform/recomp_settings.h"

const Nv2aGpuBackend *nv2a_vk_backend(void);
uint32_t nv2a_vk_peek(uint32_t va, uint32_t bytes, uint8_t *out);
void nv2a_vk_wait(void);
/* Of headers that need the renderer's own: nv2a_vk.h, nv2a_vk_upscale.h. */
void nv2a_vk_upscaler(int which);
int nv2a_vk_upscaler_is(void);
uint32_t nv2a_vk_upscale_made(void);
int nv2a_vk_samples_is(void);

/* The title's scene, its depths, and the picture it shows. */
#define SCENE_VA 0x100000u
#define SCENE_Z  0x240000u
#define SHOWN_VA 0x380000u
enum { SW = 640, SH = 480, QUADS = 12, FRAMES = 4 };

/* ---- how many of each there are ---- */

#define KINDS(F) F(Image) F(ImageView) F(Buffer) F(ShaderModule) F(DescriptorPool) \
    F(DescriptorSetLayout) F(PipelineLayout) F(Sampler)
enum { Memory, Pipeline,
#define NAME(kind) kind,
       KINDS(NAME)
#undef NAME
       COUNTS };
static const char *const s_kind[COUNTS] = { "memory", "pipelines",
#define NAME(kind) #kind,
    KINDS(NAME)
#undef NAME
};
static volatile LONG s_live[COUNTS];

extern PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;
static PFN_vkGetDeviceProcAddr real_proc;

#define COUNTED(kind) \
    extern PFN_vkCreate##kind vkCreate##kind; \
    static PFN_vkCreate##kind real_create##kind; \
    static PFN_vkDestroy##kind real_destroy##kind; \
    static VkResult VKAPI_CALL create##kind(VkDevice d, const Vk##kind##CreateInfo *i, \
                                            const VkAllocationCallbacks *a, Vk##kind *o) \
    { \
        VkResult r; \
        if (!real_create##kind) \
            real_create##kind = (PFN_vkCreate##kind)real_proc(d, "vkCreate" #kind); \
        r = real_create##kind(d, i, a, o); \
        if (r == VK_SUCCESS) \
            InterlockedIncrement(&s_live[kind]); \
        return r; \
    } \
    static void VKAPI_CALL destroy##kind(VkDevice d, Vk##kind o, const VkAllocationCallbacks *a) \
    { \
        if (o) \
            InterlockedDecrement(&s_live[kind]); \
        if (!real_destroy##kind) \
            real_destroy##kind = (PFN_vkDestroy##kind)real_proc(d, "vkDestroy" #kind); \
        real_destroy##kind(d, o, a); \
    }
KINDS(COUNTED)

extern PFN_vkAllocateMemory vkAllocateMemory;
extern PFN_vkFreeMemory vkFreeMemory;
extern PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines;
extern PFN_vkCreateComputePipelines vkCreateComputePipelines;
extern PFN_vkDestroyPipeline vkDestroyPipeline;
extern PFN_vkDestroyImage vkDestroyImage;
extern PFN_vkDestroyImageView vkDestroyImageView;
extern PFN_vkDestroyBuffer vkDestroyBuffer;
extern PFN_vkDestroyShaderModule vkDestroyShaderModule;
static PFN_vkAllocateMemory real_allocate;
static PFN_vkFreeMemory real_free;
static PFN_vkCreateGraphicsPipelines real_graphics;
static PFN_vkCreateComputePipelines real_compute;
static PFN_vkDestroyPipeline real_pipeline;

static VkResult VKAPI_CALL allocate(VkDevice d, const VkMemoryAllocateInfo *i,
                                    const VkAllocationCallbacks *a, VkDeviceMemory *o)
{
    VkResult r = real_allocate(d, i, a, o);

    if (r == VK_SUCCESS)
        InterlockedIncrement(&s_live[Memory]);
    return r;
}
static void VKAPI_CALL release(VkDevice d, VkDeviceMemory o, const VkAllocationCallbacks *a)
{
    if (o)
        InterlockedDecrement(&s_live[Memory]);
    real_free(d, o, a);
}
static VkResult VKAPI_CALL graphics(VkDevice d, VkPipelineCache c, uint32_t n,
                                    const VkGraphicsPipelineCreateInfo *i,
                                    const VkAllocationCallbacks *a, VkPipeline *o)
{
    VkResult r = real_graphics(d, c, n, i, a, o);

    if (r == VK_SUCCESS)
        InterlockedExchangeAdd(&s_live[Pipeline], (LONG)n);
    return r;
}
static VkResult VKAPI_CALL compute(VkDevice d, VkPipelineCache c, uint32_t n,
                                   const VkComputePipelineCreateInfo *i,
                                   const VkAllocationCallbacks *a, VkPipeline *o)
{
    VkResult r = real_compute(d, c, n, i, a, o);

    if (r == VK_SUCCESS)
        InterlockedExchangeAdd(&s_live[Pipeline], (LONG)n);
    return r;
}
static void VKAPI_CALL pipeline_gone(VkDevice d, VkPipeline o, const VkAllocationCallbacks *a)
{
    if (o)
        InterlockedDecrement(&s_live[Pipeline]);
    real_pipeline(d, o, a);
}

/* The upscaler's DLL asks for its own. */
static PFN_vkVoidFunction VKAPI_CALL proc(VkDevice d, const char *name)
{
#define GIVE(kind) \
    if (!strcmp(name, "vkCreate" #kind)) \
        return (PFN_vkVoidFunction)create##kind; \
    if (!strcmp(name, "vkDestroy" #kind)) \
        return (PFN_vkVoidFunction)destroy##kind;
    KINDS(GIVE)
#undef GIVE
    if (!strcmp(name, "vkAllocateMemory"))
        return (PFN_vkVoidFunction)allocate;
    if (!strcmp(name, "vkFreeMemory"))
        return (PFN_vkVoidFunction)release;
    if (!strcmp(name, "vkCreateGraphicsPipelines"))
        return (PFN_vkVoidFunction)graphics;
    if (!strcmp(name, "vkCreateComputePipelines"))
        return (PFN_vkVoidFunction)compute;
    if (!strcmp(name, "vkDestroyPipeline"))
        return (PFN_vkVoidFunction)pipeline_gone;
    return real_proc(d, name);
}

/* Before the renderer makes the first upscaler; what it has by then is not counted. */
static void counted(void)
{
#define OURS(kind) vkCreate##kind = create##kind;
    KINDS(OURS)
#undef OURS
    real_proc = vkGetDeviceProcAddr;
    real_allocate = vkAllocateMemory;
    real_free = vkFreeMemory;
    real_graphics = vkCreateGraphicsPipelines;
    real_compute = vkCreateComputePipelines;
    real_pipeline = vkDestroyPipeline;
    vkGetDeviceProcAddr = proc;
    vkAllocateMemory = allocate;
    vkFreeMemory = release;
    vkCreateGraphicsPipelines = graphics;
    vkCreateComputePipelines = compute;
    vkDestroyPipeline = pipeline_gone;
    vkDestroyImage = destroyImage;
    vkDestroyImageView = destroyImageView;
    vkDestroyBuffer = destroyBuffer;
    vkDestroyShaderModule = destroyShaderModule;
}

/* ---- the title ---- */

static void target(uint32_t va, uint32_t zeta)
{
    surface_setup();
    m(0x0200, (uint32_t)SW << 16);
    m(0x0204, (uint32_t)SH << 16);
    m(0x020C, SW * 4u | (SW * 4u) << 16);
    m(0x0210, va);
    m(0x0214, zeta);
}

/* A texture with its smaller levels, each of its own: which one is read shows. */
static void texture_make(void)
{
    uint32_t level, at = TEX_VA, i;

    for (level = 0; level < 7; level++)
        for (i = 0; i < (64u >> level) * (64u >> level); i++, at += 4)
            put32(at, (i * 2654435761u >> 8 & 0x3F3F3Fu) + (s_lod_colour[level] & 0xC0C0C0u)
                      + 0xFF000000u);
}

static void quad_at(uint32_t i, float x, float y, float size, uint32_t argb, float uv)
{
    vertex(4 * i,     x,        y,        0.5f, argb, 0,  0);
    vertex(4 * i + 1, x + size, y,        0.5f, argb, uv, 0);
    vertex(4 * i + 2, x + size, y + size, 0.5f, argb, uv, uv);
    vertex(4 * i + 3, x,        y + size, 0.5f, argb, 0,  uv);
}

/* Frame `t`: quads in a w-buffer that move, a see-through one over them, the whole put on the
 * screen with one draw, and an instrument over that. */
static void frame(int t)
{
    uint32_t i;

    target(SCENE_VA, SCENE_Z);
    m(0x0290, 0x00110001u);
    mf(0x0394, 0.0f);
    mf(0x0398, 16777215.0f);
    clear(0xFF305070u, 0xF3);
    m(0x030C, 1);
    m(0x0354, 0x203);
    m(0x035C, 1);
    program_ins(0, 2, 0, 0, 2, 0, 3, 0, 0, 0, 0xF, 0, 0, 0, 0);     /* as wbuffer_draws */
    program_ins(1, 3, 1, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0xF, 0, 0);
    program_ins(2, 1, 0, 3, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 3, 0);
    program_ins(3, 1, 0, 9, 2, 0, 0, 0, 0, 0, 0, 0, 0xF, 9, 1);
    m(0x1EA0, 0);
    constant(59, 0, 0, 0, 0);
    m(0x1E94, 2);
    m(0x1B00, TEX_VA);
    m(0x1B04, (0x06u << 8) | (7u << 16) | (6u << 20) | (6u << 24) | (2u << 4) | 8u);
    m(0x1B08, 1u | (1u << 8) | (1u << 16));
    m(0x1B0C, 0x40000000u | (6u << 6));
    m(0x1B14, (4u << 16) | (2u << 24));
    for (i = 0; i <= QUADS; i++)
        quad_at(i, 0, 0, 170.0f, i < QUADS ? 0xFFFFFFFFu : 0x90FFE0C0u, 5.3f);
    arrays(0, 1);
    for (i = 0; i <= QUADS; i++) {
        if (i == QUADS) {
            m(0x0304, 1);
            m(0x0344, 0x302);
            m(0x0348, 0x303);
            m(0x0350, 0x8006);
            m(0x035C, 0);
        }
        constant(0, 1, 1, 16777215.0f, 1000.0f + 50.0f * (float)(i % 5));
        constant(1, 11.3f + 97.0f * (float)(i % 6) + 1.7f * (float)t,
                 20.6f + 190.0f * (float)(i / 6) + 0.6f * (float)t, 0, 0);
        draw(8, 4 * i, 4);
    }
    m(0x0304, 0);
    m(0x030C, 0);
    m(0x035C, 0);
    m(0x0290, 0x00100001u);

    target(SHOWN_VA, SCENE_Z);
    m(0x1B00, SCENE_VA);
    m(0x1B04, (0x12u << 8) | (1u << 16) | (2u << 4) | 8u);
    m(0x1B08, 3u | (3u << 8) | (3u << 16));
    m(0x1B0C, 0x40000000u);
    m(0x1B10, (SW * 4u) << 16);
    m(0x1B14, (1u << 16) | (1u << 24));
    m(0x1B1C, ((uint32_t)SW << 16) | SH);
    constant(0, 1, 1, 0, 1);
    constant(1, 0, 0, 0, 0);
    vertex(60, 0, 0, 0, 0xFFFFFFFFu, 0, 0);
    vertex(61, SW, 0, 0, 0xFFFFFFFFu, SW, 0);
    vertex(62, SW, SH, 0, 0xFFFFFFFFu, SW, SH);
    vertex(63, 0, SH, 0, 0xFFFFFFFFu, 0, SH);
    arrays(0, 1);
    draw(8, 60, 4);
    m(0x1B0C, 0);
    m(0x1B00, 0);
    quad_at(20, 500.0f, 400.0f, 60.0f, 0xFFFFC000u, 0);
    draw(8, 80, 4);
    m(0x1E94, 0);
}

static void flip(void) { m(0x0130, 0); }

/* The same frames each time, with the scene and what is shown read back. */
static uint32_t s_is[2 * FRAMES][SW * SH], s_first[2][2 * FRAMES][SW * SH];

static void frames_read(void)
{
    int t;

    for (t = 0; t < FRAMES; t++) {
        frame(t);
        memset(s_is[2 * t], 0, 2 * sizeof s_is[0]);
        CHECK(nv2a_vk_peek(SCENE_VA, sizeof s_is[0], (uint8_t *)s_is[2 * t]));
        CHECK(nv2a_vk_peek(SHOWN_VA, sizeof s_is[0], (uint8_t *)s_is[2 * t + 1]));
        flip();
    }
}

static void frames_drawn(int n)
{
    int t;

    for (t = 0; t < n; t++) {
        frame(t);
        flip();
    }
}

static uint32_t moved(const uint32_t (*was)[SW * SH])
{
    uint32_t i, k, n = 0;

    for (k = 0; k < 2 * FRAMES; k++)
        for (i = 0; i < SW * SH; i++)
            n += was[k][i] != s_is[k][i];
    return n;
}

static void live_set(const char *name, const char *value)
{
    _putenv_s(name, value);
    recomp_settings_changed();
}

static size_t private_bytes(void)
{
    PROCESS_MEMORY_COUNTERS_EX c = { sizeof c };

    return GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&c, sizeof c)
           ? c.PrivateUsage : 0;
}

static void on(const char *word)
{
    if (word)
        live_set("RECOMP_NV2A_VK_UPSCALE", word);
    else
        nv2a_vk_upscaler(2);                    /* "plain" */
}

static void off(const char *word)
{
    if (word)
        live_set("RECOMP_NV2A_VK_UPSCALE", "off");
    else
        nv2a_vk_upscaler(0);
}

/* `word`: of the settings; NULL: the way there without an upscaler. `first`: the frames of
 * before. */
static void switched(const char *name, const char *word, const uint32_t (*first)[SW * SH])
{
    enum { TIMES = 12, SETTLED = 4 };
    LONG was[COUNTS], idle = 0;
    size_t bytes = 0, now;
    uint32_t wrong = 0, made = nv2a_vk_upscale_made();
    int i, k, more = 0;

    memset(was, 0, sizeof was);
    for (i = 0; i < TIMES; i++) {
        /* Off again before it had a scene, after a few, and in the middle of them. */
        const int n = i % 4 == 1 ? 1 : 8 + i;

        nv2a_vk_wait();
        idle = s_live[Image];
        on(word);
        frames_drawn(n);
        if (n > 1) {
            CHECK(s_live[Image] > idle && nv2a_vk_upscaler_is() == (word ? 1 : 2));
            more = s_live[Image] - idle;
        }
        off(word);
        frames_drawn(i % 3 + 1);
        frames_read();
        k = (int)moved(first);
        wrong += (uint32_t)k;
        CHECK(k == 0 && nv2a_vk_upscaler_is() == 0 && s_live[Image] == idle);
        if (i == SETTLED) {
            memcpy(was, (const void *)s_live, sizeof was);
            bytes = private_bytes();
        }
    }
    now = private_bytes();
    printf("RESULT %s: %d times on and off, %u pixels moved; %d images more while on;"
           " the upscaler took %u; process %+.1f MB\n", name, TIMES, wrong, more, nv2a_vk_upscale_made() - made,
           ((double)now - (double)bytes) / 1048576.0);
    for (k = 0; k < COUNTS; k++) {
        if (s_live[k] != was[k])
            printf("  %s: %ld, then %ld\n", s_kind[k], was[k], s_live[k]);
        CHECK(s_live[k] == was[k]);
    }
    CHECK(now < bytes + (16u << 20));
    CHECK((nv2a_vk_upscale_made() != made) == (word != NULL));
}

#ifdef NV2A_VK_FSR
static int is_now(const char *word)
{
    const char *e = getenv("RECOMP_NV2A_VK_UPSCALE");

    const int is = nv2a_vk_setting_is(NV2A_VK_SET_UPSCALER);

    return e && !strcmp(e, word) && !strcmp(nv2a_vk_setting_value(NV2A_VK_SET_UPSCALER, is), word);
}

/* No DLL where it is looked for, and none loaded yet: off again, and the variable the menu
 * looks at says so. Then it is there. */
static void refused(const uint32_t (*first)[SW * SH])
{
    const uint32_t made = nv2a_vk_upscale_made();
    char dir[1024];

    snprintf(dir, sizeof dir, "%s", getenv("RECOMP_NV2A_VK_FSR_DIR"));
    SetEnvironmentVariableA("RECOMP_NV2A_VK_FSR_DIR", "nowhere");
    live_set("RECOMP_NV2A_VK_UPSCALE", "fsr");
    frames_drawn(8);
    printf("RESULT no DLL: \"%s\"\n", getenv("RECOMP_NV2A_VK_UPSCALE"));
    CHECK(is_now("off") && nv2a_vk_upscale_made() == made);
    frames_read();
    CHECK(moved(first) == 0);
    SetEnvironmentVariableA("RECOMP_NV2A_VK_FSR_DIR", dir);
}
#endif

/* The row: its words, and that the variable wins over the file. */
static void row(void)
{
    const int which = NV2A_VK_SET_UPSCALER;

    CHECK(!strcmp(nv2a_vk_setting_name(which), "upscaling"));
    CHECK(!strcmp(nv2a_vk_setting_label(which), "Upscaling"));
    CHECK(!strcmp(nv2a_vk_setting_value(which, 0), "off"));
    CHECK(!strcmp(nv2a_vk_setting_value_label(which, 0), "Off"));
    CHECK(nv2a_vk_setting_is(which) == 0 && nv2a_vk_setting_default_is(which) == 0);
#ifdef NV2A_VK_FSR
    CHECK(!strcmp(nv2a_vk_setting_value(which, 1), "fsr"));
    nv2a_vk_setting_choose(which, 1);
    CHECK(nv2a_vk_setting_is(which) == 1 && nv2a_vk_upscaler_is() == 1);
    nv2a_vk_setting_choose(which, 0);
    CHECK(nv2a_vk_setting_is(which) == 0);
#else
    CHECK(nv2a_vk_setting_value(which, 1) == NULL);
#endif
    _putenv_s("RECOMP_NV2A_VK_UPSCALE", "off");
    CHECK(nv2a_vk_setting_forced(which) != NULL);
    _putenv_s("RECOMP_NV2A_VK_UPSCALE", "");
    CHECK(nv2a_vk_setting_forced(which) == NULL);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    guest_dirty_init(s_mem, sizeof s_mem, NULL, 0);
    if (!nv2a_vk_install_from_env()) {
        printf("skip: no Vulkan 1.3 device\n");
        return 77;
    }
    counted();
    nv2a_gpu_backend_register(nv2a_vk_backend());
    texture_make();
    row();

    /* It was never on. */
    frames_drawn(3);
    frames_read();
    memcpy(s_first[0], s_is, sizeof s_is);
    frames_read();
    CHECK(moved(s_first[0]) == 0);
    live_set("RECOMP_NV2A_D3D11_SSAA", "2");
    frames_drawn(3);
    frames_read();
    memcpy(s_first[1], s_is, sizeof s_is);
    CHECK(nv2a_vk_samples_is() == 4 && moved(s_first[0]) != 0);
    live_set("RECOMP_NV2A_D3D11_SSAA", "1");
    frames_drawn(3);
    frames_read();
    CHECK(moved(s_first[0]) == 0);

    switched("the way there", NULL, s_first[0]);
#ifdef NV2A_VK_FSR
    refused(s_first[0]);
    live_set("RECOMP_NV2A_D3D11_SSAA", "2");
    frames_drawn(3);
    refused(s_first[1]);
    live_set("RECOMP_NV2A_D3D11_SSAA", "1");
    frames_drawn(3);
    switched("FSR", "fsr", s_first[0]);
    live_set("RECOMP_NV2A_D3D11_SSAA", "2");
    frames_drawn(3);
    switched("FSR, else supersampled", "fsr", s_first[1]);
#endif
    nv2a_vk_wait();
    if (!s_fail)
        printf("the upscaler switches: ok\n");
    return s_fail;
}
