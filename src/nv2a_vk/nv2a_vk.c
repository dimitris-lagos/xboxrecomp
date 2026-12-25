/*
 * The Vulkan rasteriser (nv2a_vk.h), docs/technical/nv2a-vulkan.md: vertex
 * programs, the fixed function and everything after them on the GPU. A batch
 * whose vertices the card cannot transform is not drawn, and counted.
 *
 * A surface drawn on the GPU is sampled on the GPU, whichever way its memory
 * is looked at, as far as texture_drawn() knows the way. For the rest it is
 * copied back to guest memory, before what cannot be done on the card. Each
 * copy back waits for the GPU (docs/technical/nv2a-vulkan-sync.md). The window
 * is Vulkan's (nv2a_vk_present.h).
 *
 * Commands are recorded into one pair of command buffers, uploads of textures
 * in the first and everything in the title's order in the second. flush()
 * submits both and waits. A flip does so only with
 * RECOMP_NV2A_VK_COPYBACK=always. Otherwise frame_end() submits them and goes on
 * with the next frame's. With touch the pages of drawn surfaces are
 * guarded, and the title's CPU gets the pixels when it looks (touched()).
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "nv2a_backend_services.h"
#include "nv2a_vk.h"
#include "nv2a_vk_api.h"
#include "nv2a_vk_pipeline_cache.h"
#include "nv2a_vk_pipelines.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_vk_tex.h"
#include "nv2a_vk_vtx.h"
#include "nv2a_vk_spirv.h"
#include "guest_dirty.h"

#define SLOTS_2D   8192u
#define SLOTS_3D   512u
#define SLOTS_CUBE 1024u
#define SAMPLERS   1024u
#define STREAM_BYTES (128u << 20)
#define FRAME_SUBMITS 16u
#define COUNTS     4096u        /* visibility queries, a power of two */
#define ANSWERS    8192u        /* reports in flight, a power of two: two to a query */

/* ---- state -------------------------------------------------------------- */

typedef struct { uint32_t block; VkDeviceSize at, bytes; } Mem;

typedef struct { VkImage image; VkImageView view; Mem mem; } Image;

#define MAX_VIEWS 4
typedef struct { uint32_t key, slot; VkImageView view; } SurfaceView;

/* Bytes of guest memory looked at once: nothing to look at again while no page of
 * them was written (guest_dirty.h). */
typedef struct {
    uint64_t sig;
    int      on;
    uint32_t rest, wait;        /* memory written all the time is not watched: looks
                                 * to let pass, and still to pass */
} Watch;

/* A colour surface the title draws into. */
/* Where a surface's newest pixels are. */
enum { IN_ONE, IN_MANY, IN_BOTH };

typedef struct Surface {
    int      used;
    int      valid;             /* its image has been given pixels */
    int      dirty;             /* and they are newer than guest memory's */
    uint32_t va, pitch, color, cls, swizzled, bpp, w, h;
    uint32_t drawn_w;           /* the widest column drawn or written into it
                                 * (0: none yet); w comes from the pitch,
                                 * which may be padded past it */
    uint32_t bytes;             /* of guest memory, from va */
    GuestGuard guard;           /* of its pages, with TOUCH */
    int      seen;              /* guest memory cannot have changed since it was
                                 * compared: the guard would have said so */
    uint8_t *shadow;            /* guest memory at the last copy either way */
    Image    img;
    VkImageLayout layout;
    Image    flat;              /* scaled: its pixels as the title has them, on
                                 * their way to or from memory */
    VkImageLayout flat_layout;
    Image    many;              /* several samples of each pixel; `img` is what
                                 * they come to, for all but drawing */
    VkImageLayout many_layout;
    int      newest;
    uint64_t turn_frame;        /* the frame of these: */
    uint32_t turns;             /* img to many, for a draw */
    SurfaceView views[MAX_VIEWS];       /* to sample */
    uint32_t view_count;
    uint32_t serial, version;   /* which surface, and which of its pictures */
    uint64_t drawn;             /* g.drawn when it was last drawn into */
    uint32_t copy_of, copy_version;     /* the picture it was rearranged from */
    uint64_t last_use;
    uint64_t checked;           /* the frame guest memory was last compared */
    Watch    watch;             /* guest memory is as the shadow has it */
    int      by_title;          /* the title has written pixels over drawn ones */
} Surface;

typedef struct {
    int      used;
    uint32_t va, w, h;
    uint32_t pitch, swizzled;   /* as when it was last drawn into */
    Nv2aVkDepth format;
    uint32_t serial, version;   /* which buffer, and which of its depths */
    uint64_t drawn, drawn_frame;        /* g.drawn and g.frame at the last of them */
    uint64_t copied_over;       /* g.drawn when a 2D copy wrote its memory */
    uint64_t memory, memory_frame;      /* hash of its guest memory, and g.frame + 1 */
    uint64_t looked;            /* zeta_memory()'s last, */
    Watch    watch;             /* which holds while this does */
    uint32_t samples;           /* of img's pixels */
    int      alone;             /* never drawn into with a colour surface */
    int      title_aa;          /* only with surfaces the title anti-aliases itself */
    int      reciprocal;        /* the image has 1 over each depth: zeta_holds() */
    float    fresh;             /* the only depth in it, over the largest, or -1 */
    Image    img;
    VkImageLayout layout;
    Image    one;               /* with several, a sample of each, to copy */
    VkImageLayout one_layout;
    uint64_t last_use;
} Zeta;

/* A face's level: the surface's picture it holds, or (serial 0) guest
 * memory's. */
typedef struct {
    uint32_t serial, version, x, y, known;
    uint64_t hash;
    uint64_t from;              /* placed (texture_place): of the owners, or 0 */
} Part;

#define MAX_PARTS (6 * 16)

typedef struct Texture {
    struct Texture *next;       /* in its hash bucket */
    uint32_t offset, palette, format_word, width, height, pitch, filter;
    uint32_t drawn;             /* put together from surfaces, on the card; or 2,
                                 * a depth buffer's copy, 3, as colours, 4, a
                                 * surface's as depths, or 5, with signed
                                 * channels */
    Nv2aVkTexInfo info;
    uint64_t hash, frame;       /* of the contents, and when last compared */
    LONG     written;           /* s_textures_written then */
    Watch    watch, palette_watch;      /* the hash holds while both do */
    uint64_t last_use;
    Image    img;
    uint32_t kind, slot;
    VkImageLayout layout;       /* of the drawn ones */
    Part    *parts;
} Texture;

typedef struct { uint32_t key[4]; VkSampler sampler; } Sampler;

typedef struct { Image img; uint32_t kind, slot; } Retired;

/* What belongs to a frame until the GPU is done with it. */
#define MAX_FRAMES 3
#define SHADED 512u             /* draws of a frame whose pixels are counted */
typedef struct {
    VkCommandPool pool;
    VkCommandBuffer list[FRAME_SUBMITS][2];     /* up and cmd of each submission */
    uint32_t used;              /* submitted, of these */
    int open;                   /* and its last one is still to come */
    VkFence fence;
    VkQueryPool clock;          /* two timestamps a submission; or none */
    VkQueryPool shaded;         /* pixels shaded with pipelines that read the state; or none */
    Nv2aVkPipeline *shaded_for[SHADED];    /* what each was drawn in place of */
    uint32_t shaded_count;
    uint32_t perf;              /* nv2a_perf_frame_open() when it began */
    int submitted;              /* all of it */
    Retired *retired;
    uint32_t retired_count, retired_room;
} Frame;

static struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue, show_queue;  /* the second, or the same */
    uint32_t family;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;
    int has_border, has_fill_modes, has_wide_lines, has_smooth_lines, has_aniso, has_exact_counts;
    int has_parts;              /* pipelines can be made of them */
    int fades;                  /* surfaces of 16 bits in the shader: fade() */
    int has_logic_ops;
    int has_shaded_counts;              /* fragment shaders run, by draw */
    int has_sample_shading;
    int view_ok[NV2A_VK_VIEWS];
    int draw_ok[NV2A_VK_VIEWS];         /* and drawn into */
    int signed_ok;                      /* R16G16B16A16_SNORM drawn into, and sampled */

    Frame frames[MAX_FRAMES];
    Frame *f;                   /* being recorded */
    uint32_t frame_count;
    VkCommandBuffer up, cmd;    /* its, of this submission */
    int lost;
    int recording, rendering;

    VkBuffer stream;
    uint8_t *stream_map;
    VkDeviceSize stream_at, stream_from, stream_end;    /* this frame's part */
    uint32_t stream_round;      /* changes when it starts over */
    VkBuffer card;              /* what vertex shaders read; none: the stream */
    VkBuffer back;              /* readback */
    VkDeviceMemory back_mem;
    uint8_t *back_map;
    VkDeviceSize back_bytes;
    int back_coherent;

    VkDescriptorSetLayout set_layout;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkSemaphore timeline;       /* the number of the last submission done */
    uint64_t submits;           /* of the last one made */
    uint64_t clocked;           /* GPU time counted up to here, in its ticks */
    VkQueryPool counts;
    uint32_t counted;           /* queries begun */
    int counting;               /* the last of them is open */
    uint64_t answer_at;         /* the submission the last report needs */
    uint64_t recorded_ns;       /* when what is recording now began */
    uint32_t recorded_draws;    /* draws in it */
    int rhythm_capped;          /* this frame's slots for the rhythm are used */
    Nv2aVkShaders sh;                   /* those the title's draws use; then our passes' */
    VkShaderModule rearrange_vert, place_frag, depths_frag;
    VkShaderModule zeta_frag;           /* with stencils, if has_stencil_export */
    int has_stencil_export;
    int has_exact_depth;                /* the card can (double, barycentrics) */
    int textures_via_ram;
    uint32_t scale;                     /* what is drawn is larger than the title's:
                                         * images by this, all other sizes not */
    uint32_t samples;                   /* of a pixel, in what is drawn in depth */
    int many;                           /* the batch is drawn with them */
    int bound_many;                     /* and what rendering is open on is so */
    Nv2aVkCopyback copyback;            /* as asked for */
    Nv2aVkCopyback mode;                /* as it is done */
    uint8_t *window;                    /* the window's unguarded view, or NULL */
    int busy;                           /* in a call from the executor */
    int part;                           /* nv2a_perf_part() before it */
    uint32_t drawn_lo, drawn_hi;        /* every surface is within */

    uint64_t frame;             /* counts flips, from 1 */
    uint64_t drawn;             /* and draws and clears */
    Surface *surf;              /* what the batch draws into */
    Zeta    *zeta;
    Surface *bound_surf;        /* what rendering is open on */
    Zeta    *bound_zeta;
    VkPipeline bound_pipe;
    GpuDraw  last_draw;
    uint32_t last_index;
    int      last_valid;
    struct {                    /* dynamic state as last set (dyn_same) */
        uint32_t known;         /* DS_ bits: the value below is set */
        float    blend[4], bias[3];
        uint32_t cull, front, ztest, zwrite, zop, bias_on;
        uint32_t stest, sop, scmp, swrite, sref, topology;
        uint64_t output;        /* KEYS_AT_A_DRAW */
        VkRect2D scissor;
    } dyn;
    float far_end;              /* the viewport's minDepth, 0 as rendering begins: dyn_far() */
} g = { .scale = 1, .samples = 1, .copyback = NV2A_VK_COPYBACK_NEVER };
static volatile LONG s_scale = 1;       /* as asked for */
static volatile LONG s_aniso = 1;       /* likewise */
static volatile LONG s_samples = 1, s_shade_samples;
static volatile LONG s_alpha_test_aa = NV2A_VK_ALPHA_TEST_AA_SHARP;
static volatile LONG s_exact_depth = 1;    /* as asked for; on where the card can */
/* Of those, what chooses shaders, as drawn now: what is asked for, once its shaders are
 * there in a title's run. The samples are g.samples. */
static Nv2aVkQuality s_now = { 1, 0, NV2A_VK_ALPHA_TEST_AA_SHARP, 0 };
static volatile LONG s_sharp_2d = 1;    /* likewise */
static volatile LONG s_picture;         /* the last shown: its scale and size */
static volatile LONG s_aspect = NV2A_VK_ASPECT_AUTO;
static volatile LONG s_textures_written;    /* nv2a_vk_textures_written() calls */

static Nv2aVkStats s_stats;

#define MAX_SURFACES 64
#define MAX_ZETAS    32
static Surface s_surfaces[MAX_SURFACES];
static uint32_t s_surface_top;          /* those from here on were never used */
static Zeta    s_zetas[MAX_ZETAS];

#define TEX_BUCKETS 4096u
static Texture *s_tex[TEX_BUCKETS];
static uint32_t *s_free_slots[4], s_free_count[4];

static Sampler s_samplers[SAMPLERS];
static uint32_t s_sampler_count;
static int s_ahead;                     /* a title's run, with pipelines compiled ahead */

static Nv2aVkQuality quality_wanted(void);

static double now_ms(void) { return (double)xbox_HostNowNs() / 1e6; }

/* For what is timed at every draw: 0 unless RECOMP_NV2A_VK_STATS asks. */
static int s_draw_clock;
static double draw_ms(void) { return s_draw_clock ? now_ms() : 0.0; }

/* A slow call on the executor's thread, counted with RECOMP_NV2A_VK_STATS:
 * whether D3D's kickoff (PFB 0x100410 bit 16, which it spins on) was pending
 * when it returned says the title waited on it. */
static double slow_begin(void) { return draw_ms(); }
static void slow_end(int kind, double from)
{
    volatile uint32_t *kick;

    if (!s_draw_clock)
        return;
    s_stats.slow[kind]++;
    s_stats.slow_ms[kind] += now_ms() - from;
    kick = xbox_Nv2aRegPtr(0x100410);
    if (kick && (*kick & 0x00010000u))
        s_stats.slow_kicked[kind]++;
}

static uint8_t *guest(uint32_t va)
{
    if (g.window && va - GUEST_WINDOW_BASE < GUEST_WINDOW_SIZE)
        return g.window + (va - GUEST_WINDOW_BASE);
    return (uint8_t *)xbox_GetMemoryOffset() + va;
}

static int watch_holds(Watch *w, uint32_t va, uint32_t bytes)
{
    if (!w->on || guest_dirty_changed(guest(va), bytes, w->sig))
        return 0;
    w->rest = 0;
    return 1;
}

/* Before the bytes are read. */
static void watch_begin(Watch *w, uint32_t va, uint32_t bytes)
{
    if (w->on)                          /* it did not hold */
        w->wait = w->rest = w->rest < 32 ? 2 * w->rest + 1 : 63;
    w->on = 0;
    if (w->wait)
        w->wait--;
    else
        w->on = guest_dirty_watch(guest(va), bytes, &w->sig);
}

static void say_once(uint32_t key, const char *what, uint32_t value)
{
    static uint32_t seen[64];
    static unsigned n;
    unsigned i;

    for (i = 0; i < n; i++)
        if (seen[i] == key)
            return;
    if (n < 64)
        seen[n++] = key;
    fprintf(stderr, "[NV2A-VK] %s (0x%X)\n", what, value);
}

/* ---- device memory: blocks, each with a sorted list of free ranges ------ */

#define BLOCK_BYTES (64u << 20)
typedef struct { VkDeviceSize at, bytes; } Range;
typedef struct {
    VkDeviceMemory mem;
    uint32_t type, count, room;
    Range *free;
} Block;
static Block *s_blocks;
static uint32_t s_block_count;

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < g.mem.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (g.mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static int block_take(Block *b, VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *at)
{
    uint32_t i;

    for (i = 0; i < b->count; i++) {
        Range r = b->free[i];
        VkDeviceSize start = (r.at + align - 1) / align * align;
        VkDeviceSize end = start + bytes;

        if (end > r.at + r.bytes)
            continue;
        *at = start;
        if (start > r.at && end < r.at + r.bytes) {         /* split */
            if (b->count == b->room) {
                Range *more = (Range *)realloc(b->free, (b->room * 2 + 16) * sizeof *more);
                if (!more)
                    return 0;
                b->free = more;
                b->room = b->room * 2 + 16;
            }
            memmove(&b->free[i + 2], &b->free[i + 1], (b->count - i - 1) * sizeof *b->free);
            b->count++;
            b->free[i].bytes = start - r.at;
            b->free[i + 1].at = end;
            b->free[i + 1].bytes = r.at + r.bytes - end;
        } else if (start > r.at) {
            b->free[i].bytes = start - r.at;
        } else if (end < r.at + r.bytes) {
            b->free[i].at = end;
            b->free[i].bytes = r.at + r.bytes - end;
        } else {
            memmove(&b->free[i], &b->free[i + 1], (b->count - i - 1) * sizeof *b->free);
            b->count--;
        }
        return 1;
    }
    return 0;
}

static int mem_alloc(const VkMemoryRequirements *req, Mem *out)
{
    uint32_t type = memory_type(req->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), i;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    Block *b;

    if (type == UINT32_MAX)
        return 0;
    out->bytes = req->size;
    for (i = 0; i < s_block_count; i++)
        if (s_blocks[i].type == type
            && block_take(&s_blocks[i], req->size, req->alignment, &out->at)) {
            out->block = i;
            return 1;
        }
    b = (Block *)realloc(s_blocks, (s_block_count + 1) * sizeof *b);
    if (!b)
        return 0;
    s_blocks = b;
    b = &s_blocks[s_block_count];
    memset(b, 0, sizeof *b);
    b->type = type;
    b->free = (Range *)malloc(16 * sizeof *b->free);
    if (!b->free)
        return 0;
    b->room = 16;
    b->count = 1;
    b->free[0].at = 0;
    b->free[0].bytes = req->size > BLOCK_BYTES ? req->size : BLOCK_BYTES;
    ai.allocationSize = b->free[0].bytes;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g.dev, &ai, NULL, &b->mem) != VK_SUCCESS) {
        free(b->free);
        return 0;
    }
    out->block = s_block_count++;
    return block_take(b, req->size, req->alignment, &out->at);
}

static void mem_free(const Mem *m)
{
    Block *b = &s_blocks[m->block];
    uint32_t i = 0;

    while (i < b->count && b->free[i].at < m->at)
        i++;
    if (i > 0 && b->free[i - 1].at + b->free[i - 1].bytes == m->at) {
        b->free[i - 1].bytes += m->bytes;
        if (i < b->count && b->free[i - 1].at + b->free[i - 1].bytes == b->free[i].at) {
            b->free[i - 1].bytes += b->free[i].bytes;
            memmove(&b->free[i], &b->free[i + 1], (b->count - i - 1) * sizeof *b->free);
            b->count--;
        }
        return;
    }
    if (i < b->count && m->at + m->bytes == b->free[i].at) {
        b->free[i].at = m->at;
        b->free[i].bytes += m->bytes;
        return;
    }
    if (b->count == b->room) {
        Range *more = (Range *)realloc(b->free, (b->room * 2) * sizeof *more);
        if (!more)
            return;                     /* leaked: the block keeps it */
        b->free = more;
        b->room *= 2;
    }
    memmove(&b->free[i + 1], &b->free[i], (b->count - i) * sizeof *b->free);
    b->free[i].at = m->at;
    b->free[i].bytes = m->bytes;
    b->count++;
}

static void image_destroy(Image *i)
{
    if (i->view)
        vkDestroyImageView(g.dev, i->view, NULL);
    if (i->image) {
        vkDestroyImage(g.dev, i->image, NULL);
        mem_free(&i->mem);
    }
    memset(i, 0, sizeof *i);
}

/* Which channel of the image each of r, g, b and a reads; 1 is one. */
static VkComponentMapping components(const char *swizzle)
{
    VkComponentSwizzle c[4];
    VkComponentMapping m;
    uint32_t i;

    for (i = 0; i < 4; i++)
        c[i] = swizzle[i] == 'r' ? VK_COMPONENT_SWIZZLE_R
             : swizzle[i] == 'g' ? VK_COMPONENT_SWIZZLE_G
             : swizzle[i] == 'b' ? VK_COMPONENT_SWIZZLE_B
             : swizzle[i] == 'a' ? VK_COMPONENT_SWIZZLE_A : VK_COMPONENT_SWIZZLE_ONE;
    m.r = c[0];
    m.g = c[1];
    m.b = c[2];
    m.a = c[3];
    return m;
}

static int image_make(Image *out, VkFormat format, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, uint32_t w, uint32_t h,
                      uint32_t d, uint32_t layers, uint32_t levels, uint32_t samples,
                      VkImageCreateFlags flags, const char *swizzle)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements req;

    memset(out, 0, sizeof *out);
    ci.flags = flags;
    ci.imageType = d > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = d;
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    ci.samples = (VkSampleCountFlagBits)samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    if (vkCreateImage(g.dev, &ci, NULL, &out->image) != VK_SUCCESS)
        return 0;
    vkGetImageMemoryRequirements(g.dev, out->image, &req);
    if (!mem_alloc(&req, &out->mem)) {
        vkDestroyImage(g.dev, out->image, NULL);
        memset(out, 0, sizeof *out);
        return 0;
    }
    vkBindImageMemory(g.dev, out->image, s_blocks[out->mem.block].mem, out->mem.at);
    vi.image = out->image;
    vi.viewType = flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT ? VK_IMAGE_VIEW_TYPE_CUBE
                : d > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.components = components(swizzle);
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = layers;
    if (vkCreateImageView(g.dev, &vi, NULL, &out->view) != VK_SUCCESS) {
        image_destroy(out);
        return 0;
    }
    return 1;
}

static int image_create(Image *out, VkFormat format, VkImageUsageFlags usage,
                        VkImageAspectFlags aspect, uint32_t w, uint32_t h,
                        uint32_t d, uint32_t layers, uint32_t levels,
                        VkImageCreateFlags flags, const char *swizzle)
{
    return image_make(out, format, usage, aspect, w, h, d, layers, levels, 1, flags, swizzle);
}

/* Destroyed once the GPU is past everything recorded so far. */
static void retire(Image *img, uint32_t kind, uint32_t slot)
{
    Frame *f = g.f;

    if (f->retired_count == f->retired_room) {
        uint32_t room = f->retired_room ? f->retired_room * 2 : 64;
        Retired *more = (Retired *)realloc(f->retired, room * sizeof *more);
        if (!more)
            return;
        f->retired = more;
        f->retired_room = room;
    }
    f->retired[f->retired_count].img = *img;
    f->retired[f->retired_count].kind = kind;
    f->retired[f->retired_count++].slot = slot;
    memset(img, 0, sizeof *img);
}

/* ---- visibility tests ---------------------------------------------------- */

/* For the answer thread, in the title's order. */
enum { ANSWER_NONE, ANSWER_CLEAR, ANSWER_REPORT };
typedef struct {
    int      kind;
    uint64_t at;                /* the submission that has what it counts */
    uint32_t upto;              /* queries begun before it */
    uint8_t *to;
    uint32_t va, pixels;
    uint32_t each;              /* samples counted for one of the title's pixels */
    uint64_t time;
} Answer;

static Answer s_answers[ANSWERS];
static volatile LONG s_answer_head, s_answer_tail;      /* executor's, thread's */
static volatile LONG s_counts_read;                     /* of g.counted */
static uint32_t s_count_samples[COUNTS];                /* of a pixel, in each */
static SRWLOCK s_answer_lock = SRWLOCK_INIT;
static HANDLE s_answer_ready, s_answer_done;

static void flush(void);

static DWORD WINAPI answer_thread(LPVOID unused)
{
    uint64_t total = 0, base = 0, past = 0;     /* past: the GPU is past it */
    uint32_t read = 0;

    (void)unused;
    for (;;) {
        VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
        Answer *a;

        WaitForSingleObject(s_answer_ready, INFINITE);  /* one for each */
        a = &s_answers[(uint32_t)s_answer_tail % ANSWERS];
        /* A wait costs microseconds even when it is over, and a frame can
         * hold thousands of answers: wait once for each submission. */
        if (a->at > past) {
            wi.semaphoreCount = 1;
            wi.pSemaphores = &g.timeline;
            wi.pValues = &a->at;
            if (vkWaitSemaphores(g.dev, &wi, UINT64_MAX) == VK_SUCCESS)
                past = a->at;
        }
        while (read != a->upto) {
            uint64_t v[64] = {0};
            uint32_t first = read % COUNTS, n = COUNTS - first, i;

            if (n > 64)
                n = 64;
            if (n > a->upto - read)
                n = a->upto - read;
            vkGetQueryPoolResults(g.dev, g.counts, first, n, n * sizeof v[0], v, sizeof v[0],
                                  VK_QUERY_RESULT_64_BIT);
            for (i = 0; i < n; i++)
                total += v[i] * (NV2A_VK_SAMPLES / s_count_samples[first + i]);
            read += n;
        }
        InterlockedExchange(&s_counts_read, (LONG)read);
        AcquireSRWLockExclusive(&s_answer_lock);
        if (a->kind == ANSWER_CLEAR)
            base = total;
        else if (a->kind == ANSWER_REPORT)
            nv2a_batch_report(a->to, a->time,
                              (uint32_t)((total - base + a->each - 1) / a->each) + a->pixels);
        InterlockedIncrement(&s_answer_tail);
        ReleaseSRWLockExclusive(&s_answer_lock);
        SetEvent(s_answer_done);
    }
}

static int answers_start(void)
{
    VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    static int tried;
    HANDLE th;

    if (tried)
        return g.counts != VK_NULL_HANDLE;
    tried = 1;
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = COUNTS;
    s_answer_ready = CreateSemaphoreA(NULL, 0, ANSWERS, NULL);
    s_answer_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    th = s_answer_ready && s_answer_done
            && vkCreateQueryPool(g.dev, &qi, NULL, &g.counts) == VK_SUCCESS
        ? CreateThread(NULL, 0, answer_thread, NULL, 0, NULL) : NULL;
    if (!th) {
        g.counts = VK_NULL_HANDLE;
        say_once(11, "visibility tests are answered with 0 pixels", 0);
        return 0;
    }
    CloseHandle(th);
    if (!g.has_exact_counts)
        say_once(12, "visibility tests say seen or not, without a count", 0);
    return 1;
}

/* The phase of a wait for the GPU: a copy back's own is part of what it costs. */
static int waits_for_gpu(void)
{
    return nv2a_perf_phase(nv2a_perf_phase_is == NV2A_PERF_BACK ? NV2A_PERF_BACK
                                                                : NV2A_PERF_GPU);
}

/* Until `left` are unanswered. What they need has been submitted. */
static void answers_wait(uint32_t left)
{
    while (!g.lost && (uint32_t)(s_answer_head - s_answer_tail) > left) {
        int phase = waits_for_gpu();

        WaitForSingleObject(s_answer_done, 100);
        nv2a_perf_phase(phase);
    }
}

static int answer_push(int kind, const Nv2aReport *r)
{
    Answer *a;

    if (!answers_start())
        return 0;
    if ((uint32_t)(s_answer_head - s_answer_tail) >= ANSWERS) {
        flush();
        answers_wait(ANSWERS / 2);
    }
    if (g.lost)
        return 0;
    a = &s_answers[(uint32_t)s_answer_head % ANSWERS];
    memset(a, 0, sizeof *a);
    a->kind = kind;
    a->at = g.recording ? g.submits + 1 : g.submits;
    a->upto = g.counted;
    if (r) {
        a->to = guest(r->va);
        a->va = r->va;
        a->time = r->time;
        a->pixels = r->pixels;
        a->each = g.scale * g.scale * NV2A_VK_SAMPLES;
        g.answer_at = a->at;
        s_stats.reports++;
    }
    InterlockedIncrement(&s_answer_head);
    ReleaseSemaphore(s_answer_ready, 1, NULL);
    return 1;
}

/* Reports into memory the title freed are not wanted. Any thread. */
static void answers_freed(uint32_t va, uint32_t bytes)
{
    LONG i;

    AcquireSRWLockExclusive(&s_answer_lock);
    for (i = s_answer_tail; i != s_answer_head; i++) {
        Answer *a = &s_answers[(uint32_t)i % ANSWERS];

        if (a->kind == ANSWER_REPORT && a->va < (uint64_t)va + bytes
                && va < (uint64_t)a->va + 16)
            a->kind = ANSWER_NONE;
    }
    ReleaseSRWLockExclusive(&s_answer_lock);
}

static void count_end(void)
{
    if (!g.counting)
        return;
    vkCmdEndQuery(g.cmd, g.counts, (g.counted - 1) % COUNTS);
    g.counting = 0;
}

/* Room for another query: may flush, so before rendering is open. */
static void count_room(void)
{
    if (!answers_start() || g.counted - (uint32_t)s_counts_read < COUNTS)
        return;
    if (answer_push(ANSWER_NONE, NULL)) {       /* to have them read */
        flush();
        answers_wait(0);
    }
}

/* What is drawn now counts. Rendering is open. */
static void count_begin(void)
{
    uint32_t q = g.counted % COUNTS;

    if (g.counting || !g.counts || g.lost)
        return;
    vkCmdResetQueryPool(g.up, g.counts, q, 1);
    vkCmdBeginQuery(g.cmd, g.counts, q,
                    g.has_exact_counts ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    s_count_samples[q] = g.bound_many ? g.samples : 1;
    g.counted++;
    g.counting = 1;
}

/* ---- recording ---------------------------------------------------------- */

static void begin_recording(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

    if (g.recording)
        return;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!g.f->used)
        vkResetCommandPool(g.dev, g.f->pool, 0);
    g.up = g.f->list[g.f->used][0];
    g.cmd = g.f->list[g.f->used][1];
    vkBeginCommandBuffer(g.up, &bi);
    vkBeginCommandBuffer(g.cmd, &bi);
    if (!g.f->used)
        g.f->perf = nv2a_perf_frame_open();
    if (g.f->clock) {
        if (!g.f->used)
            vkCmdResetQueryPool(g.up, g.f->clock, 0, 2 * FRAME_SUBMITS);
        vkCmdWriteTimestamp2(g.up, VK_PIPELINE_STAGE_2_NONE, g.f->clock, 2 * g.f->used);
    }
    if (g.f->shaded && !g.f->used)
        vkCmdResetQueryPool(g.up, g.f->shaded, 0, SHADED);
    g.recording = 1;
    g.bound_pipe = VK_NULL_HANDLE;
    g.last_valid = 0;
    g.dyn.known = 0;
    g.recorded_ns = xbox_HostNowNs();
    g.recorded_draws = 0;
    if (!g.f->used)
        g.rhythm_capped = 0;
}

static void end_rendering(void)
{
    if (!g.rendering)
        return;
    count_end();
    vkCmdEndRendering(g.cmd);
    g.rendering = 0;
    g.bound_surf = NULL;
    g.bound_zeta = NULL;
}

static void card_fill(void);

/* The recorded commands, to the GPU. The frame's last carry its fence, which
 * is signalled after its earlier ones too. */
static void submit_commands(int last)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkTimelineSemaphoreSubmitInfo ti = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    uint64_t number = g.submits + 1;
    VkResult r;
    double from;

    if (g.recording) {
        end_rendering();
        if (g.f->clock)
            vkCmdWriteTimestamp2(g.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.f->clock,
                                 2 * g.f->used + 1);
        card_fill();
        vkEndCommandBuffer(g.up);
        vkEndCommandBuffer(g.cmd);
        si.commandBufferCount = 2;
        si.pCommandBuffers = g.f->list[g.f->used++];
        g.recording = 0;
    }
    si.pNext = &ti;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.timeline;
    ti.signalSemaphoreValueCount = 1;
    ti.pSignalSemaphoreValues = &number;
    from = slow_begin();
    nv2a_vk_present_lock(0);
    slow_end(NV2A_VK_SLOW_LOCK, from);
    from = slow_begin();
    r = vkQueueSubmit(g.queue, 1, &si, last ? g.f->fence : VK_NULL_HANDLE);
    slow_end(NV2A_VK_SLOW_SUBMIT, from);
    nv2a_vk_present_unlock(0);
    if (r != VK_SUCCESS) {
        say_once(1, "the device is lost", 0);
        g.lost = 1;
        return;
    }
    g.submits = number;
    g.f->open = !last;
    g.f->submitted = last;
}

static void submit_frame(void) { submit_commands(1); }

/* The GPU's time for a frame it is done with; called in the order they were
 * submitted. A submission that began before the one ahead of it ended did not
 * have the GPU to itself: that part counts once. */
static void frame_clock(Frame *f)
{
    uint64_t t[2 * FRAME_SUBMITS], ticks = 0;
    double ms;
    uint32_t i;

    if (!f->clock || !f->used
        || vkGetQueryPoolResults(g.dev, f->clock, 0, 2 * f->used, sizeof t, t, sizeof t[0],
                                 VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    for (i = 0; i < f->used; i++) {
        uint64_t from = t[2 * i] > g.clocked ? t[2 * i] : g.clocked;

        if (t[2 * i + 1] > from) {
            ticks += t[2 * i + 1] - from;
            g.clocked = t[2 * i + 1];
        }
    }
    ms = (double)ticks * (double)g.props.limits.timestampPeriod / 1e6;
    s_stats.gpu_ms += ms;
    nv2a_perf_gpu(f->perf, ms);
}

/* What general pipelines shaded in a frame the GPU is done with. */
static void frame_shaded(Frame *f)
{
    uint64_t v[SHADED];
    uint32_t n = f->shaded_count;

    f->shaded_count = 0;
    if (n && vkGetQueryPoolResults(g.dev, f->shaded, 0, n, n * sizeof v[0], v, sizeof v[0],
                                   VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        n = 0;
    if (f->shaded)
        nv2a_vk_pipelines_shaded(f->shaded_for, v, n);
}

/* Until the GPU is done with a frame; what it kept alive goes. */
static void frame_wait(Frame *f)
{
    uint32_t i;

    if (f->submitted) {
        double from = now_ms();
        int phase = waits_for_gpu();

        if (vkWaitForFences(g.dev, 1, &f->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
            say_once(1, "the device is lost", 0);
        nv2a_perf_phase(phase);
        slow_end(NV2A_VK_SLOW_WAIT, from);
        s_stats.wait_ms += now_ms() - from;
        vkResetFences(g.dev, 1, &f->fence);
        frame_clock(f);
        frame_shaded(f);
        f->submitted = 0;
    }
    f->used = 0;
    f->open = 0;
    for (i = 0; i < f->retired_count; i++) {
        uint32_t k = f->retired[i].kind;        /* the array its slot is in */

        image_destroy(&f->retired[i].img);
        if (k)
            s_free_slots[k][s_free_count[k]++] = f->retired[i].slot;
    }
    f->retired_count = 0;
}

static void stream_start(void)
{
    g.stream_at = g.stream_from;
    g.stream_round++;
}

/* All of them, the oldest first. */
static void frames_wait(void)
{
    uint32_t i;

    for (i = 1; i <= g.frame_count; i++)
        frame_wait(&g.frames[((uint32_t)(g.f - g.frames) + i) % g.frame_count]);
}

/* The same frame goes on, with the GPU past all of it so far. */
static void flush(void)
{
    if (!g.recording && !g.f->open)
        return;
    submit_frame();
    frames_wait();
    s_stats.flushes++;
    stream_start();
}

static void frame_use(uint32_t n)
{
    VkDeviceSize part = STREAM_BYTES / g.frame_count;

    g.f = &g.frames[n];
    g.stream_from = part * n;
    g.stream_end = g.stream_from + part;
    stream_start();
}

/* The frame is all recorded: on to the next, once the GPU is done with what
 * that one held before. */
static void frame_end(void)
{
    double from = now_ms();

    if (g.recording || g.f->open)
        submit_frame();
    frame_use((uint32_t)(g.f - g.frames + 1) % g.frame_count);
    frame_wait(g.f);
    s_stats.frame_wait_ms += now_ms() - from;
}

/* Room in the mapped buffer the GPU reads from. Flushes when it is full, so a
 * caller that needs several pieces takes them together. */
static uint8_t *stream(VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *at)
{
    VkDeviceSize start = (g.stream_at + align - 1) / align * align;

    if (start + bytes > g.stream_end) {
        flush();
        begin_recording();
        start = (g.stream_from + align - 1) / align * align;
        if (start + bytes > g.stream_end)
            return NULL;
    }
    g.stream_at = start + bytes;
    *at = start;
    return g.stream_map + start;
}

static void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                          VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags2 src_stage, VkAccessFlags2 src,
                          VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = src_stage;
    b.srcAccessMask = src;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

#define ALL_GRAPHICS VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT
#define TRANSFER     VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT
#define ANY_WRITE    VK_ACCESS_2_MEMORY_WRITE_BIT
#define ANY_ACCESS   (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT)
#define COLOR_BIT    VK_IMAGE_ASPECT_COLOR_BIT
#define ZS_BITS      (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)

/* In the title's order: outside rendering, in the main command buffer. */
static void to_layout(Image *img, VkImageAspectFlags aspect, VkImageLayout *now,
                      VkImageLayout want)
{
    image_barrier(g.cmd, img->image, aspect, *now, want,
                  ALL_GRAPHICS | TRANSFER, ANY_WRITE,
                  ALL_GRAPHICS | TRANSFER, ANY_ACCESS);
    *now = want;
}

/* ---- guest memory ------------------------------------------------------- */

/* Memory the guest owns (the executor's guest_span_ok). */
static int guest_span_ok(uint64_t va, uint64_t bytes)
{
    if (!va || !bytes || bytes > 0x10000000u)
        return 0;
    return va <= 0xFFFFFFFFu && xbox_GuestMapped((uint32_t)va, (uint32_t)bytes);
}

static uint64_t zeta_bytes(const Zeta *z)
{
    return (uint64_t)(z->pitch ? z->pitch : z->w * z->format.bytes) * z->h;
}

/* A hash of the guest memory under a depth buffer, 0 if it has none. Depths
 * never go to guest memory, so a change there is the title's own. */
static uint64_t zeta_memory(Zeta *z)
{
    uint64_t bytes = zeta_bytes(z);

    if (!guest_span_ok(z->va, bytes))
        return 0;
    if (!watch_holds(&z->watch, z->va, (uint32_t)bytes)) {
        watch_begin(&z->watch, z->va, (uint32_t)bytes);
        z->looked = nv2a_vk_hash(guest(z->va), (uint32_t)bytes) | 1;
    }
    return z->looked;
}

/* And that may be written: not the title's image, nor a stack. */
static int guest_writable(uint32_t va, uint64_t bytes)
{
    return guest_span_ok(va, bytes) && nv2a_guest_writable(va, bytes);
}

/* ---- colour surfaces ---------------------------------------------------- */

static void write_descriptor(uint32_t binding, uint32_t slot, VkDescriptorType type,
                             VkImageView view, VkSampler sampler)
{
    VkDescriptorImageInfo ii = { sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };

    w.dstSet = g.set;
    w.dstBinding = binding;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = type;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, NULL);
}

/* The title's pixels as the card keeps them, bit for bit. */
static const struct { VkFormat format; uint32_t bytes; Nv2aVkTexView view; } s_classes[CLASSES] = {
    { VK_FORMAT_B8G8R8A8_UNORM,        4, NV2A_VK_VIEW_8888 },
    { VK_FORMAT_R5G6B5_UNORM_PACK16,   2, NV2A_VK_VIEW_565 },
    { VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2, NV2A_VK_VIEW_1555 },
    { VK_FORMAT_R8_UNORM,              1, NV2A_VK_VIEW_8 },
    { VK_FORMAT_R8G8_UNORM,            2, NV2A_VK_VIEW_88 },
};

static uint32_t class_of(uint32_t color)
{
    switch (color) {
    case 0x1: case 0x2: return C_1555;
    case 0x3:           return C_565;
    case 0x9:           return C_8;                         /* B8 */
    case 0xA:           return C_88;                        /* G8B8 */
    default:            return C_8888;
    }
}

/* Blue is in the red channel, where Vulkan's formats of one and two have it. */

static VkFormat view_format(Nv2aVkTexView v)
{
    switch (v) {
    case NV2A_VK_VIEW_565:  return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case NV2A_VK_VIEW_1555: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case NV2A_VK_VIEW_4444: return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
    case NV2A_VK_VIEW_5551: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
    case NV2A_VK_VIEW_8:    return VK_FORMAT_R8_UNORM;
    case NV2A_VK_VIEW_88:   return VK_FORMAT_R8G8_UNORM;
    default:                return VK_FORMAT_B8G8R8A8_UNORM;
    }
}

/* 0xAARRGGBB to the surface's pixel, and that pixel's channels from 0 to 1. */
static uint32_t pixel_out(uint32_t color, uint32_t c)
{
    switch (color) {
    case 0x1: case 0x2:                                     /* X1R5G5B5 */
        return ((c >> 9) & 0x7C00u) | ((c >> 6) & 0x03E0u) | ((c >> 3) & 0x1Fu)
             | (color == 0x2 ? 0x8000u : 0u);
    case 0x3:                                               /* R5G6B5 */
        return ((c >> 8) & 0xF800u) | ((c >> 5) & 0x07E0u) | ((c >> 3) & 0x1Fu);
    case 0x9:  return c & 0xFFu;                            /* B8 */
    case 0xA:  return c & 0xFFFFu;                          /* G8B8 */
    default:   return c;
    }
}

static void pixel_floats(uint32_t color, uint32_t v, float out[4])
{
    switch (class_of(color)) {
    case C_1555:
        out[0] = (float)((v >> 10) & 0x1F) / 31.0f;
        out[1] = (float)((v >> 5) & 0x1F) / 31.0f;
        out[2] = (float)(v & 0x1F) / 31.0f;
        out[3] = (float)((v >> 15) & 1);
        break;
    case C_565:
        out[0] = (float)((v >> 11) & 0x1F) / 31.0f;
        out[1] = (float)((v >> 5) & 0x3F) / 63.0f;
        out[2] = (float)(v & 0x1F) / 31.0f;
        out[3] = 1.0f;
        break;
    default:
        out[0] = (float)((v >> 16) & 0xFF) / 255.0f;
        out[1] = (float)((v >> 8) & 0xFF) / 255.0f;
        out[2] = (float)(v & 0xFF) / 255.0f;
        out[3] = (float)(v >> 24) / 255.0f;
        break;
    }
}

static void put(uint8_t *p, uint32_t bpp, uint32_t v) { memcpy(p, &v, bpp); }

/* Where row y's pixels are: at[x] from the start of the surface. */
static void row_offsets(const Surface *s, uint32_t y, uint32_t *at)
{
    uint32_t x, mx, my, ox = 0, oy;

    if (!s->swizzled) {
        for (x = 0; x < s->w; x++)
            at[x] = y * s->pitch + x * s->bpp;
        return;
    }
    xbox_swizzle_masks(s->w, s->h, &mx, &my);
    oy = swizzle_deposit(y, my);
    for (x = 0; x < s->w; x++) {
        at[x] = (ox | oy) * s->bpp;
        ox = (ox - mx) & mx;
    }
}

/* How many surfaces lie on each 64 KB of guest addresses: whether a texture
 * may lie on any, without looking at each. */
static uint8_t s_cover[1u << 16];
static uint32_t s_layout;       /* moves with what surfaces, depth buffers and textures there are */

static void cover(const Surface *s, int by)
{
    uint32_t c;

    s_layout++;
    for (c = s->va >> 16; c <= (uint32_t)(((uint64_t)s->va + s->bytes - 1) >> 16); c++)
        s_cover[c] = (uint8_t)(s_cover[c] + by);
}

static int covered(uint32_t va, uint64_t bytes)
{
    uint64_t c, end = (va + bytes - 1) >> 16;

    for (c = va >> 16; c <= end && c < (1u << 16); c++)
        if (s_cover[c])
            return 1;
    return 0;
}

static int overlaps(const Surface *s, uint32_t va, uint64_t bytes)
{
    return s->used && s->va < va + bytes && (uint64_t)s->va + s->bytes > va;
}

/* Guarded with TOUCH. Elsewhere than in the window, a surface is copied back at
 * each flip. */
static int tracked(const Surface *s)
{
    uint32_t at = s->va - GUEST_WINDOW_BASE;

    return g.mode == NV2A_VK_COPYBACK_TOUCH && at < GUEST_WINDOW_SIZE
        && s->bytes <= GUEST_WINDOW_SIZE - at;
}

/* A page has the strictest guard of the surfaces on it. */
static void pages_guard(uint32_t va, uint32_t bytes)
{
    uint32_t page = va & ~0xFFFu, end = (va + bytes + 0xFFFu) & ~0xFFFu, from, i;
    GuestGuard run = GUEST_OPEN, now;

    for (from = page; page < end; page += 0x1000u) {
        now = GUEST_OPEN;
        for (i = 0; i < s_surface_top; i++)
            if (s_surfaces[i].guard > now && overlaps(&s_surfaces[i], page, 0x1000u))
                now = s_surfaces[i].guard;
        if (now != run && page > from) {
            guest_guard_set(from, page - from, run);
            from = page;
        }
        run = now;
    }
    guest_guard_set(from, end - from, run);
}

static void surface_guard(Surface *s, GuestGuard to)
{
    if (s->guard == to)
        return;
    s->guard = to;
    if (to == GUEST_OPEN)
        s->seen = 0;
    pages_guard(s->va, s->bytes);
}

/* Before its guest memory is compared, so that nothing is missed. */
static void surface_watch(Surface *s)
{
    GuestGuard want = s->dirty ? GUEST_CLOSED : GUEST_READ_ONLY;

    if (tracked(s) && s->guard < want)
        surface_guard(s, want);
}

/* It is being drawn into: newer than guest memory, which closes. */
static void surface_drawn(Surface *s)
{
    if (!s->dirty) {
        s->dirty = 1;
        surface_watch(s);
    }
}

/* And has been. */
static void surface_changed(Surface *s)
{
    s->version++;
    s->drawn = ++g.drawn;
}

/* Pixels up to column `right` now hold a picture: the width shown grows to it. */
static void surface_widen(Surface *s, uint32_t right)
{
    if (right > s->drawn_w)
        s->drawn_w = right < s->w ? right : s->w;
}

/* Guest memory is as it was at the last copy either way. */
static int unchanged(Surface *s)
{
    if (s->guard != GUEST_OPEN && s->seen)
        return 1;
    if (watch_holds(&s->watch, s->va, s->bytes))
        return 1;
    surface_watch(s);
    watch_begin(&s->watch, s->va, s->bytes);
    if (memcmp(guest(s->va), s->shadow, s->bytes) != 0) {
        s->watch.on = 0;                /* till the shadow has them */
        return 0;
    }
    s->seen = s->guard != GUEST_OPEN;
    return 1;
}

/* Guest memory changed: look again at what else is over it. */
static void memory_changed(uint32_t va, uint32_t bytes, const Surface *except)
{
    uint32_t i;
    Texture *t;

    for (i = 0; i < TEX_BUCKETS; i++)
        for (t = s_tex[i]; t; t = t->next)
            if (t->offset < (uint64_t)va + bytes
                && (uint64_t)t->offset + t->info.guest_bytes > va)
                t->frame = 0;
    for (i = 0; i < s_surface_top; i++)
        if (&s_surfaces[i] != except && overlaps(&s_surfaces[i], va, bytes)) {
            s_surfaces[i].checked = 0;
            s_surfaces[i].seen = 0;
        }
}

/* What its samples come to, if they are newer. */
static void surface_resolve(Surface *s)
{
    VkImageResolve r = {0};

    if (s->newest != IN_MANY)
        return;
    end_rendering();
    begin_recording();
    to_layout(&s->many, COLOR_BIT, &s->many_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(&s->img, COLOR_BIT, &s->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.extent.width = s->w * g.scale;
    r.extent.height = s->h * g.scale;
    r.extent.depth = 1;
    vkCmdResolveImage(g.cmd, s->many.image, s->many_layout, s->img.image, s->layout, 1, &r);
    s->newest = IN_BOTH;
    s_stats.resolved++;
}

/* Its image, to be changed but for drawing into it with many samples. */
static void surface_one(Surface *s)
{
    surface_resolve(s);
    s->newest = IN_ONE;
}

static void surface_layout(Surface *s, VkImageLayout want)
{
    if (want == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
        surface_one(s);
    else
        surface_resolve(s);
    if (s->layout == want)
        return;
    end_rendering();
    begin_recording();
    to_layout(&s->img, COLOR_BIT, &s->layout, want);
}

/* The surface at the title's own size, for buffers. */
static int surface_flat(Surface *s)
{
    if (s->flat.image)
        return 1;
    s->flat_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return image_create(&s->flat, s_classes[s->cls].format,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                        | VK_IMAGE_USAGE_SAMPLED_BIT, COLOR_BIT, s->w, s->h, 1, 1, 1, 0, "rgba");
}

/* Part of a picture between two images, `up` or down by the scale. */
static VkImageBlit scaled_blit(int up, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    int32_t k = (int32_t)g.scale, from = up ? 1 : k, to = up ? k : 1;
    VkImageBlit b;

    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[0].x = x * from;
    b.srcOffsets[0].y = y * from;
    b.srcOffsets[1].x = (x + (int32_t)w) * from;
    b.srcOffsets[1].y = (y + (int32_t)h) * from;
    b.dstOffsets[0].x = x * to;
    b.dstOffsets[0].y = y * to;
    b.dstOffsets[1].x = (x + (int32_t)w) * to;
    b.dstOffsets[1].y = (y + (int32_t)h) * to;
    b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
    return b;
}

/* Parts of the stream buffer over the surface's pixels. */
static void surface_put(Surface *s, uint32_t n, const VkBufferImageCopy *c)
{
    uint32_t i;

    surface_one(s);
    if (g.scale == 1) {
        to_layout(&s->img, COLOR_BIT, &s->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(g.cmd, g.stream, s->img.image, s->layout, n, c);
        return;
    }
    if (!surface_flat(s))
        return;
    to_layout(&s->flat, COLOR_BIT, &s->flat_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(g.cmd, g.stream, s->flat.image, s->flat_layout, n, c);
    to_layout(&s->flat, COLOR_BIT, &s->flat_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(&s->img, COLOR_BIT, &s->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (i = 0; i < n; i++) {
        VkImageBlit b = scaled_blit(1, c[i].imageOffset.x, c[i].imageOffset.y,
                                    c[i].imageExtent.width, c[i].imageExtent.height);

        vkCmdBlitImage(g.cmd, s->flat.image, s->flat_layout, s->img.image, s->layout, 1, &b,
                       VK_FILTER_NEAREST);
    }
}

/* All of its pixels into a buffer. */
static void surface_get(Surface *s, VkBuffer to, VkDeviceSize at)
{
    VkBufferImageCopy c = {0};
    Image *from = &s->img;
    VkImageLayout *layout = &s->layout;

    surface_resolve(s);
    to_layout(&s->img, COLOR_BIT, &s->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (g.scale > 1) {
        VkImageBlit b = scaled_blit(0, 0, 0, s->w, s->h);

        if (!surface_flat(s))
            return;
        from = &s->flat;
        layout = &s->flat_layout;
        to_layout(from, COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(g.cmd, s->img.image, s->layout, from->image, *layout, 1, &b,
                       VK_FILTER_LINEAR);
        to_layout(from, COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    c.bufferOffset = at;
    c.imageSubresource.aspectMask = COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = s->w;
    c.imageExtent.height = s->h;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(g.cmd, from->image, *layout, to, 1, &c);
}

/* All of it, as guest memory has it. */
static void surface_upload(Surface *s)
{
    VkDeviceSize at;
    VkBufferImageCopy c = {0};
    uint8_t *px;

    end_rendering();
    begin_recording();
    px = stream((VkDeviceSize)s->w * s->h * s->bpp, 16, &at);
    if (!px)
        return;
    if (!s->swizzled) {                 /* the title's own pixels, past those drawn */
        const uint8_t *mem = guest(s->va);
        uint32_t y, x;

        for (y = 0; y < s->h && s->drawn_w < s->w; y++)
            for (x = s->w; x > s->drawn_w; x--) {
                uint32_t at_px = y * s->pitch + (x - 1) * s->bpp;

                if (memcmp(mem + at_px, s->shadow + at_px, s->bpp) != 0) {
                    surface_widen(s, x);
                    break;
                }
            }
    }
    memcpy(s->shadow, guest(s->va), s->bytes);
    nv2a_vk_tex_raw(s->shadow, s->bpp, (int)s->swizzled, s->w, s->h, s->pitch, px);
    c.bufferOffset = at;
    c.imageSubresource.aspectMask = COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = s->w;
    c.imageExtent.height = s->h;
    c.imageExtent.depth = 1;
    surface_put(s, 1, &c);
    s->dirty = 0;
    s->valid = 1;
    s->seen = s->guard != GUEST_OPEN;
    s->version++;
    s_stats.surface_uploads++;
}

/* The title rewrote more than half of it. Pixels it happened to write as they
 * were in stale guest memory do not show as written, so all are taken as its. */
static int mostly_rewritten(const Surface *s)
{
    const uint8_t *mem = guest(s->va);
    uint32_t i, n = 0;

    for (i = 0; i + s->bpp <= s->bytes; i += s->bpp)
        n += memcmp(mem + i, s->shadow + i, s->bpp) != 0;
    return n > s->bytes / s->bpp / 2;
}

/* The pixels the title wrote since the last copy, over the card's. */
static void surface_patch(Surface *s)
{
    static VkBufferImageCopy *c;
    static uint32_t room;
    uint32_t offs[4096], x, y, n = 0;
    VkDeviceSize at, used = 0;
    const uint8_t *mem = guest(s->va);
    uint8_t *px;

    end_rendering();
    begin_recording();
    px = stream((VkDeviceSize)s->w * s->h * s->bpp, 16, &at);
    if (!px)
        return;
    for (y = 0; y < s->h; y++) {
        row_offsets(s, y, offs);
        for (x = 0; x < s->w; x++) {
            VkBufferImageCopy *r;
            uint32_t from = x;

            while (x < s->w && memcmp(mem + offs[x], s->shadow + offs[x], s->bpp) != 0) {
                memcpy(s->shadow + offs[x], mem + offs[x], s->bpp);
                memcpy(px + used, s->shadow + offs[x], s->bpp);
                used += s->bpp;
                x++;
            }
            if (x == from)
                continue;
            surface_widen(s, x);
            r = n ? &c[n - 1] : NULL;
            if (r && r->imageOffset.x == (int32_t)from && r->imageExtent.width == x - from
                && (uint32_t)r->imageOffset.y + r->imageExtent.height == y) {
                r->imageExtent.height++;        /* the same columns, next row */
                continue;
            }
            if (n == room) {
                uint32_t more = room ? room * 2 : 256;
                VkBufferImageCopy *p = (VkBufferImageCopy *)realloc(c, more * sizeof *c);
                if (!p)
                    return;
                c = p;
                room = more;
            }
            r = &c[n++];
            memset(r, 0, sizeof *r);
            r->bufferOffset = at + used - (VkDeviceSize)(x - from) * s->bpp;
            r->imageSubresource.aspectMask = COLOR_BIT;
            r->imageSubresource.layerCount = 1;
            r->imageOffset.x = (int32_t)from;
            r->imageOffset.y = (int32_t)y;
            r->imageExtent.width = x - from;
            r->imageExtent.height = r->imageExtent.depth = 1;
        }
    }
    s->seen = s->guard != GUEST_OPEN;
    if (!n)
        return;                         /* between the rows of a wider pitch */
    surface_put(s, n, c);
    s->version++;
    s_stats.surface_uploads++;
}

/* The GPU's pixels into guest memory. A pixel the title wrote itself since
 * the last copy is kept, and goes to the card when the surface is next used. */
static void surface_store(Surface *s, const uint8_t *px)
{
    uint8_t *mem = guest(s->va);
    uint32_t offs[4096], x, y, kept = 0, n;
    int untouched = (s->guard != GUEST_OPEN && s->seen)
                 || memcmp(mem, s->shadow, s->bytes) == 0;
    Zeta *ours[MAX_ZETAS];
    uint32_t mine = 0;

    for (n = 0; n < MAX_ZETAS; n++) {   /* this write is ours, not the title's */
        Zeta *z = &s_zetas[n];

        if (z->used && z->memory_frame && overlaps(s, z->va, zeta_bytes(z))
            && zeta_memory(z) == z->memory)
            ours[mine++] = z;
    }

    for (y = 0; y < s->h; y++) {
        row_offsets(s, y, offs);
        if (untouched && !s->swizzled) {
            memcpy(mem + offs[0], px, (size_t)s->w * s->bpp);
            memcpy(s->shadow + offs[0], px, (size_t)s->w * s->bpp);
            px += (size_t)s->w * s->bpp;
            continue;
        }
        for (x = 0; x < s->w; x++, px += s->bpp) {
            if (!untouched && memcmp(mem + offs[x], s->shadow + offs[x], s->bpp) != 0)
                kept++;
            else
                memcpy(mem + offs[x], px, s->bpp);
            memcpy(s->shadow + offs[x], px, s->bpp);
        }
    }
    s->dirty = 0;
    while (mine-- > 0)
        ours[mine]->memory = zeta_memory(ours[mine]);
    if (s->guard == GUEST_CLOSED)
        surface_guard(s, GUEST_READ_ONLY);      /* a read needs no more */
    memory_changed(s->va, s->bytes, kept ? NULL : s);
}

/* s was just copied back under newer surfaces that stay on the card: their copies
 * of guest memory take what it wrote, which is not the title's. */
static void newer_over(const Surface *s)
{
    uint32_t i;

    for (i = 0; i < s_surface_top; i++) {
        Surface *q = &s_surfaces[i];
        uint64_t from, to;

        if (q == s || !q->dirty || q->drawn < s->drawn || !overlaps(q, s->va, s->bytes))
            continue;
        from = s->va > q->va ? s->va : q->va;
        to = (uint64_t)s->va + s->bytes < (uint64_t)q->va + q->bytes
           ? (uint64_t)s->va + s->bytes : (uint64_t)q->va + q->bytes;
        memcpy(q->shadow + (from - q->va), guest((uint32_t)from), (size_t)(to - from));
    }
}

/* A mapped buffer the GPU writes and the CPU reads. */
static int create_readback(VkDeviceSize bytes, VkBuffer *buffer, VkDeviceMemory *mem,
                           uint8_t **map, int *coherent)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;
    uint32_t type;

    ci.size = bytes;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(g.dev, &ci, NULL, buffer) != VK_SUCCESS)
        return 0;
    vkGetBufferMemoryRequirements(g.dev, *buffer, &req);
    type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                         | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (type == UINT32_MAX)
        type = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || vkAllocateMemory(g.dev, &ai, NULL, mem) != VK_SUCCESS)
        return 0;
    vkBindBufferMemory(g.dev, *buffer, *mem, 0);
    if (vkMapMemory(g.dev, *mem, 0, VK_WHOLE_SIZE, 0, (void **)map) != VK_SUCCESS)
        return 0;
    *coherent = (g.mem.memoryTypes[type].propertyFlags
                 & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    return 1;
}

static int readback_room(VkDeviceSize bytes)
{
    if (bytes <= g.back_bytes)
        return 1;
    flush();                                /* nothing recorded uses the old one */
    if (g.back) {
        vkDestroyBuffer(g.dev, g.back, NULL);
        vkFreeMemory(g.dev, g.back_mem, NULL);
        g.back = VK_NULL_HANDLE;
        g.back_bytes = 0;
    }
    bytes += bytes / 2;
    if (!create_readback(bytes, &g.back, &g.back_mem, &g.back_map, &g.back_coherent))
        return 0;
    g.back_bytes = bytes;
    return 1;
}

/* What has been recorded into g.back, for the CPU to read. */
static void back_wait(void)
{
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    mb.srcStageMask = TRANSFER;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cmd, &di);
    flush();
    if (!g.back_coherent) {
        VkMappedMemoryRange r = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };

        r.memory = g.back_mem;
        r.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(g.dev, 1, &r);
    }
}

const char *nv2a_vk_back_name(unsigned cause)
{
    static const char *const names[NV2A_VK_BACK_CAUSES] = {
        "texture", "surface", "2D copy", "read", "evicted", "shown", "asked" };

    return cause < NV2A_VK_BACK_CAUSES ? names[cause] : "?";
}

/* With RECOMP_NV2A_VK_STATS, the first copies back for a texture or a surface,
 * with the shapes of what went: how the next match nobody has seen shows. */
static void back_said(uint32_t va, uint64_t bytes, Surface *const *list, unsigned n,
                      int cause)
{
    static unsigned said;
    unsigned i;

    if (!s_draw_clock || said >= 32
        || (cause != NV2A_VK_BACK_TEXTURE && cause != NV2A_VK_BACK_SURFACE))
        return;
    said++;
    fprintf(stderr, "[NV2A-VK] back for a %s at %08X+%llX:", nv2a_vk_back_name((unsigned)cause),
            va, (unsigned long long)bytes);
    for (i = 0; i < n; i++)
        fprintf(stderr, " %08X %ux%u %s %u bytes;", list[i]->va, list[i]->w, list[i]->h,
                list[i]->swizzled ? "swizzled" : "rows", list[i]->bpp);
    fprintf(stderr, "\n");
}

/* Copy every dirty surface that meets [va, va + bytes) into guest memory, for
 * `cause` (NV2A_VK_BACK_*). Returns how many there were. */
static unsigned store_range(uint32_t va, uint64_t bytes, const Surface *except, int cause)
{
    Surface *list[MAX_SURFACES];
    VkDeviceSize at[MAX_SURFACES], total = 0;
    unsigned n = 0, i, j, more = 1;
    uint8_t taken[MAX_SURFACES] = {0};
    double from;
    int phase;

    while (more) {                      /* and older ones over those (surface_place): */
        more = 0;                       /* none stays to be copied back over them later; */
        for (i = 0; i < s_surface_top; i++) {    /* newer ones stay (newer_over) */
            Surface *s = &s_surfaces[i];

            if (taken[i] || s == except || !s->dirty)
                continue;
            for (j = 0; j < n && !(list[j]->drawn > s->drawn
                                   && overlaps(s, list[j]->va, list[j]->bytes)); j++)
                ;
            if (j == n && !overlaps(s, va, bytes))
                continue;
            for (j = n; j > 0 && list[j - 1]->drawn > s->drawn; j--)
                list[j] = list[j - 1];  /* oldest first: newer pixels win */
            list[j] = s;
            n++;
            taken[i] = 1;
            more = 1;
        }
    }
    for (i = 0; i < n; i++) {
        at[i] = total;
        total += ((VkDeviceSize)list[i]->w * list[i]->h * list[i]->bpp + 15) & ~(VkDeviceSize)15;
    }
    if (!n || !readback_room(total))
        return 0;
    back_said(va, bytes, list, n, cause);
    phase = nv2a_perf_phase(NV2A_PERF_BACK);
    from = now_ms();
    end_rendering();
    begin_recording();
    for (i = 0; i < n; i++)
        surface_get(list[i], g.back, at[i]);
    back_wait();
    for (i = 0; i < n; i++) {
        surface_store(list[i], g.back_map + at[i]);
        newer_over(list[i]);
    }
    s_stats.readbacks += n;
    s_stats.back_by[cause] += n;
    s_stats.readback_ms += now_ms() - from;
    nv2a_perf_phase(phase);
    return n;
}

static uint32_t owners(uint32_t va, uint64_t bytes, const Surface *except, Surface **list);

/* Guest memory's [va, va + bytes) as a copy back of everything would leave it
 * (store_range), into `out`, without one: the dirty surfaces' pixels over it,
 * oldest first, but where the title wrote since. Waits for the GPU. Returns how
 * many surfaces there were; ~0u: no room to read them, `out` is guest memory's. */
static uint32_t overlay(uint32_t va, uint32_t bytes, uint8_t *out)
{
    Surface *list[MAX_SURFACES];
    VkDeviceSize at[MAX_SURFACES], total = 0;
    const uint8_t *mem = guest(va);
    uint32_t n, i, x, y, offs[4096];

    memcpy(out, mem, bytes);
    n = owners(va, bytes, NULL, list);
    for (i = 0; i < n; i++) {
        at[i] = total;
        total += ((VkDeviceSize)list[i]->w * list[i]->h * list[i]->bpp + 15) & ~(VkDeviceSize)15;
    }
    if (!n)
        return 0;
    if (!readback_room(total))
        return ~0u;
    end_rendering();
    begin_recording();
    for (i = 0; i < n; i++)
        surface_get(list[i], g.back, at[i]);
    back_wait();
    for (i = 0; i < n; i++) {                   /* oldest first: newer pixels win */
        const Surface *s = list[i];
        const uint8_t *px = g.back_map + at[i];

        for (y = 0; y < s->h; y++) {
            row_offsets(s, y, offs);
            for (x = 0; x < s->w; x++, px += s->bpp) {
                uint64_t a = (uint64_t)s->va + offs[x];

                if (a >= va && a + s->bpp <= (uint64_t)va + bytes
                    && memcmp(mem + (a - va), s->shadow + offs[x], s->bpp) == 0)
                    memcpy(out + (a - va), px, s->bpp);
            }
        }
    }
    return n;
}

/* RECOMP_NV2A_VK_CHECK: what the pass made is compared with the way through
 * guest memory, at the title's own size. */
static int s_check;

static int checking(void) { return s_check && g.scale == 1; }

/* A pass made `got` (w by h pixels of bpp, in rows) of what should be `want`,
 * in guest memory's layout for `layout`. Counted, and the first said. */
static void check_said(const char *what, const Surface *layout, uint32_t va, const uint8_t *want,
                       const uint8_t *got)
{
    uint32_t x, y, offs[4096], wrong = 0;

    s_stats.checked++;
    for (y = 0; y < layout->h; y++) {
        row_offsets(layout, y, offs);
        for (x = 0; x < layout->w; x++, got += layout->bpp)
            wrong += memcmp(want + offs[x], got, layout->bpp) != 0;
    }
    if (!wrong)
        return;
    if (!s_stats.check_differ++)
        fprintf(stderr, "[NV2A-VK] check: %u pixels of %s %08X %ux%u %s differ from the way"
                " through guest memory\n", wrong, what, va, layout->w, layout->h,
                layout->swizzled ? "swizzled" : "rows");
}

/* s, just placed: its pixels against `want`, overlay() before the pass. */
static void check_surface(Surface *s, const uint8_t *want)
{
    if (!readback_room((VkDeviceSize)s->w * s->h * s->bpp))
        return;
    end_rendering();
    begin_recording();
    surface_get(s, g.back, 0);
    back_wait();
    check_said("surface", s, s->va, want, g.back_map);
}

static void surface_drop(Surface *s)
{
    uint32_t i;

    if (s->dirty)
        store_range(s->va, s->bytes, NULL, NV2A_VK_BACK_EVICT);
    end_rendering();
    for (i = 0; i < s->view_count; i++) {
        Image v;

        memset(&v, 0, sizeof v);
        v.view = s->views[i].view;
        retire(&v, 1, s->views[i].slot);
    }
    retire(&s->img, 0, 0);
    if (s->flat.image)
        retire(&s->flat, 0, 0);
    if (s->many.image)
        retire(&s->many, 0, 0);
    free(s->shadow);
    if (g.surf == s)
        g.surf = NULL;
    surface_guard(s, GUEST_OPEN);
    if (s->used)
        cover(s, -1);
    memset(s, 0, sizeof *s);
}

/* A view of the surface the shader can sample, its channels as `swizzle` says
 * (Nv2aVkTexNative). 0: no such view. */
static int surface_view(Surface *s, Nv2aVkTexView format, const char *swizzle, uint32_t *slot)
{
    VkImageViewUsageCreateInfo use = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    uint32_t key = (uint32_t)format << 24, i;

    for (i = 0; i < 4; i++)             /* the low five bits tell them apart */
        key |= ((uint32_t)swizzle[i] & 0x1Fu) << (i * 5);
    for (i = 0; i < s->view_count; i++)
        if (s->views[i].key == key) {
            *slot = s->views[i].slot;
            return 1;
        }
    if (s->view_count == MAX_VIEWS || !s_free_count[1] || !g.view_ok[format])
        return 0;
    use.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    vi.pNext = &use;
    vi.image = s->img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = view_format(format);
    vi.components = components(swizzle);
    vi.subresourceRange.aspectMask = COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g.dev, &vi, NULL, &s->views[i].view) != VK_SUCCESS)
        return 0;
    s->views[i].key = key;
    s->views[i].slot = *slot = s_free_slots[1][--s_free_count[1]];
    s->view_count++;
    write_descriptor(1, *slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, s->views[i].view,
                     VK_NULL_HANDLE);
    return 1;
}

/* A new record, with no pixels yet. */
static Surface *surface_new(uint32_t va, uint32_t pitch, uint32_t color, uint32_t swizzled,
                            uint32_t w, uint32_t h)
{
    static uint32_t serial;
    uint32_t i, cls = class_of(color);
    Surface *s = NULL;

    for (i = 0; i < MAX_SURFACES && !s; i++)
        if (!s_surfaces[i].used)
            s = &s_surfaces[i];
    if (s && i > s_surface_top)
        s_surface_top = i;
    if (!s) {
        for (i = 0; i < s_surface_top; i++)
            if (&s_surfaces[i] != g.surf && (!s || s_surfaces[i].last_use < s->last_use))
                s = &s_surfaces[i];
        surface_drop(s);
    }
    s->va = va;
    s->pitch = pitch;
    s->color = color;
    s->cls = cls;
    s->swizzled = swizzled;
    s->bpp = s_classes[cls].bytes;
    s->w = w;
    s->h = h;
    s->drawn_w = 0;
    s->bytes = swizzled ? w * h * s->bpp : pitch * h;
    s->serial = ++serial;
    s->last_use = g.frame;
    s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    s->shadow = (uint8_t *)calloc(1, s->bytes);     /* compared before it is filled */
    if (!s->shadow
        || !image_create(&s->img, s_classes[cls].format,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                         | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         COLOR_BIT, w * g.scale, h * g.scale, 1, 1, 1,
                         s->bpp == 2 ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, "rgba")) {
        free(s->shadow);
        memset(s, 0, sizeof *s);
        return NULL;
    }
    s->used = 1;
    cover(s, 1);
    if (g.drawn_lo >= g.drawn_hi) {
        g.drawn_lo = s->va;
        g.drawn_hi = s->va + s->bytes;
    }
    if (s->va < g.drawn_lo)
        g.drawn_lo = s->va;
    if (s->va + s->bytes > g.drawn_hi)
        g.drawn_hi = s->va + s->bytes;
    return s;
}

/* All of a picture drawn by `frag`: colours, or into D32_SFLOAT_S8_UINT, depths. */
static VkPipeline picture_pipeline(VkPipeline *made, VkFormat format, VkShaderModule frag,
                                   uint32_t samples)
{
    static const VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT,
                                              VK_DYNAMIC_STATE_SCISSOR };
    int phase;
    double from;
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi =
        { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia =
        { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp =
        { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs =
        { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms =
        { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState at;
    VkPipelineColorBlendStateCreateInfo cb =
        { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy =
        { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds =
        { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };

    if (*made)
        return *made;
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = g.rearrange_vert;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = frag;
    st[0].pName = st[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)samples;
    memset(&at, 0, sizeof at);
    at.colorWriteMask = 0xF;
    cb.attachmentCount = 1;
    cb.pAttachments = &at;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    if (format == VK_FORMAT_D32_SFLOAT_S8_UINT) {   /* depths, and the shader's stencils */
        ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        ds.stencilTestEnable = (VkBool32)g.has_stencil_export;
        ds.front.compareOp = VK_COMPARE_OP_ALWAYS;
        ds.front.passOp = VK_STENCIL_OP_REPLACE;
        ds.front.compareMask = ds.front.writeMask = 0xFF;
        ds.back = ds.front;
        rc.depthAttachmentFormat = rc.stencilAttachmentFormat = format;
        ci.pDepthStencilState = &ds;
    } else {
        rc.colorAttachmentCount = 1;
        rc.pColorAttachmentFormats = &format;
        ci.pColorBlendState = &cb;
    }
    ci.pNext = &rc;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDynamicState = &dy;
    ci.layout = g.layout;
    phase = nv2a_perf_phase(NV2A_PERF_PIPELINES);
    from = slow_begin();
    if (vkCreateGraphicsPipelines(g.dev, nv2a_vk_pipelines_cache(), 1, &ci, NULL, made) != VK_SUCCESS)
        say_once(10, "cannot make a pipeline", format);
    slow_end(NV2A_VK_SLOW_PIPELINE, from);
    nv2a_perf_phase(phase);
    return *made;
}

/* place.frag's, drawing into `format`: a surface's (with any count of samples),
 * a texture view's, R16G16B16A16_SNORM or R32_SFLOAT, so the room never runs out. */
static VkPipeline place_pipeline(VkFormat format, uint32_t samples)
{
    static struct { VkFormat format; uint32_t samples; VkPipeline pipe; }
        made[(CLASSES + NV2A_VK_VIEWS + 2) * (NV2A_VK_SAMPLES + 1)];
    static uint32_t n;
    uint32_t i;

    for (i = 0; i < n; i++)
        if (made[i].format == format && made[i].samples == samples)
            return made[i].pipe;
    if (n == sizeof made / sizeof made[0])
        return VK_NULL_HANDLE;
    made[n].format = format;
    made[n].samples = samples;
    made[n].pipe = VK_NULL_HANDLE;
    picture_pipeline(&made[n].pipe, format, g.place_frag, samples);
    return made[n++].pipe;
}

/* The same memory, laid out differently: every pixel of one is a pixel of the
 * other. */
static int same_memory(const Surface *a, const Surface *b)
{
    return a->va == b->va && a->bytes == b->bytes && a->cls == b->cls
        && !g.textures_via_ram && (a->swizzled || a->pitch == a->w * a->bpp)
        && (b->swizzled || b->pitch == b->w * b->bpp);
}

/* `view`, w by h of the image's pixels, becomes what the push constants say
 * (`words` of them); with `keep`, where the shader draws nothing it stays. */
static void picture_draw(VkImageView view, uint32_t w, uint32_t h, VkPipeline pipe,
                         const uint32_t *push, uint32_t words, int keep)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkViewport vp;

    ca.imageView = view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = w;
    ri.renderArea.extent.height = h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(g.cmd, &ri);
    memset(&vp, 0, sizeof vp);
    vp.width = (float)w;
    vp.height = (float)h;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
    vkCmdSetScissor(g.cmd, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    g.dyn.known = 0;                    /* its state is fixed: the draws' is lost */
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &g.set,
                            0, NULL);
    vkCmdPushConstants(g.cmd, g.layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       words * sizeof *push, push);
    vkCmdDraw(g.cmd, 3, 1, 0, 0);
    vkCmdEndRendering(g.cmd);
}

/* `view`, so large without the scale, becomes what the push constants say. */
static void picture_into(VkImageView view, uint32_t w, uint32_t h, VkPipeline pipe,
                         const uint32_t push[5])
{
    picture_draw(view, w * g.scale, h * g.scale, pipe, push, 5, 0);
}

/* ---- one rule for overlapping surfaces ----------------------------------
 * (docs/technical/nv2a-vulkan-overlaps.md) A surface with stamp t (`drawn`)
 * held the right pixels for all of its bytes at t; of two dirty surfaces over
 * the same byte, the later stamp is right. Whatever needs pixels in another
 * shape takes them from the owners of its bytes, oldest first, by one pass on
 * the card: each pixel of the target is an address, that address a pixel of
 * the owner, if it has one, and that pixel a value as the target has it. */

/* What the value step of place.frag makes of an owner's texel. */
enum { PLACE_AS_IS, PLACE_SIGNED, PLACE_DEPTHS, PLACE_FLOAT_DEPTHS };

/* Where the pass draws: guest memory from `va` as an image's pixels. */
typedef struct {
    Image *img;
    VkImageLayout *layout;
    VkImageView view;           /* of img */
    VkFormat format;
    uint32_t samples;
    uint32_t va, bpp, swizzled, w, h;
    uint32_t row;               /* texels from a row to the next, of rows */
    uint32_t pw, ph;            /* of the image's pixels drawn */
    uint32_t kind, mask;        /* PLACE_*, and the signed channels, A R G B from bit 0 */
    Nv2aVkTexView read_as;      /* the owners' texels, */
    const char *swizzle;        /* and their channels */
} Place;

const char *nv2a_vk_refusal_name(unsigned reason)
{
    static const char *const names[NV2A_VK_REFUSALS] = {
        "pixel sizes", "a fraction of a pixel apart", "rows of part pixels",
        "a format not drawn", "texels of no kind made", "a border or depth slices",
        "a converted part not all drawn", "no view" };

    return reason < NV2A_VK_REFUSALS ? names[reason] : "?";
}

/* Counted, and the first of each said with RECOMP_NV2A_VK_STATS. */
static int refuse(unsigned reason, uint32_t va, uint32_t owner)
{
    static unsigned said;

    s_stats.refused_by[reason]++;
    if (s_draw_clock && !(said & 1u << reason)) {
        said |= 1u << reason;
        fprintf(stderr, "[NV2A-VK] overlapping surfaces through guest memory: %s"
                " (%08X over %08X)\n", nv2a_vk_refusal_name(reason), owner, va);
    }
    return 0;
}

/* The surfaces newer than guest memory that meet [va, va + bytes), but
 * `except`, oldest first. */
static uint32_t owners(uint32_t va, uint64_t bytes, const Surface *except, Surface **list)
{
    uint32_t i, j, n = 0;

    for (i = 0; i < s_surface_top; i++) {
        Surface *k = &s_surfaces[i];

        if (k == except || !k->dirty || !overlaps(k, va, bytes))
            continue;
        for (j = n; j > 0 && list[j - 1]->drawn > k->drawn; j--)
            list[j] = list[j - 1];
        list[j] = k;
        n++;
    }
    return n;
}

/* The pass can take k's pixels into t, and k has a view to read them by. */
static int place_ok(const Place *t, Surface *k, uint32_t *slot)
{
    if (k->bpp != t->bpp)
        return refuse(NV2A_VK_REFUSED_SIZE, t->va, k->va);
    if ((k->va - t->va) % t->bpp)       /* bpp is a power of two: wraps right */
        return refuse(NV2A_VK_REFUSED_FRACTION, t->va, k->va);
    if (!k->swizzled && k->pitch % k->bpp)
        return refuse(NV2A_VK_REFUSED_ROWS, t->va, k->va);
    if (!surface_view(k, t->read_as, t->swizzle, slot))
        return refuse(NV2A_VK_REFUSED_VIEW, t->va, k->va);
    return 1;
}

/* k's pixels into t, where k has them. */
static int place_pass(const Place *t, Surface *k)
{
    VkPipeline pipe = place_pipeline(t->format, t->samples);
    uint32_t push[8] = {0};

    if (!pipe || !place_ok(t, k, &push[0]))
        return 0;
    end_rendering();
    begin_recording();
    surface_layout(k, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(t->img, COLOR_BIT, t->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    push[1] = t->swizzled | g.scale << 1 | log2_of(t->w) << 8 | log2_of(t->h) << 16
            | t->kind << 24 | t->mask << 28;
    push[2] = t->row;
    push[3] = k->swizzled | log2_of(k->w) << 8 | log2_of(k->h) << 16;
    push[4] = k->w;
    push[5] = (uint32_t)((int32_t)(k->va - t->va) / (int32_t)t->bpp);
    push[6] = k->bytes / k->bpp;
    picture_draw(t->view, t->pw, t->ph, pipe, push, 8, 1);
    s_stats.rearranged++;
    return 1;
}

/* s's own image as a target, its owners read as they are. */
static Place surface_target(Surface *s)
{
    Place t;

    memset(&t, 0, sizeof t);
    t.img = &s->img;
    t.layout = &s->layout;
    t.view = s->img.view;
    t.format = s_classes[s->cls].format;
    t.samples = 1;
    t.va = s->va;
    t.bpp = s->bpp;
    t.swizzled = s->swizzled;
    t.w = s->w;
    t.h = s->h;
    t.row = s->w;
    t.pw = s->w * g.scale;
    t.ph = s->h * g.scale;
    t.read_as = s_classes[s->cls].view;
    t.swizzle = "rgba";
    return t;
}

/* The image for its samples. 0: none. */
static int surface_many(Surface *s)
{
    if (s->many.image)
        return 1;
    s->many_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    s->newest = IN_ONE;
    return image_make(&s->many, s_classes[s->cls].format,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                      | VK_IMAGE_USAGE_SAMPLED_BIT,     /* zeta_from_colours */
                      COLOR_BIT, s->w * g.scale, s->h * g.scale, 1, 1, 1, g.samples, 0, "rgba");
}

/* Its image's pixels for all samples of each. 0: not done. */
static int surface_spread(Surface *s)
{
    Place t = surface_target(s);

    t.img = &s->many;
    t.layout = &s->many_layout;
    t.view = s->many.view;
    t.samples = g.samples;
    if (!place_pass(&t, s))
        return 0;
    s_stats.rearranged--;               /* the same pixels, not placed */
    s->newest = IN_BOTH;
    s_stats.spread++;
    return 1;
}

/* `to` becomes what `from`, of the same memory (same_memory), is, on the card. */
static int rearrange(Surface *to, Surface *from)
{
    Place t = surface_target(to);

    to->newest = IN_ONE;                /* all of it is drawn */
    if (!place_pass(&t, from))
        return 0;
    memcpy(to->shadow, from->shadow, to->bytes);
    to->valid = 1;
    to->dirty = 0;
    to->seen = to->guard != GUEST_OPEN && from->seen;
    to->checked = from->checked;
    to->version++;
    to->copy_of = from->serial;
    to->copy_version = from->version;
    return 1;
}

/* Guest memory's changes onto the card. */
static void surface_refresh(Surface *s)
{
    s->checked = g.frame;
    if (unchanged(s))
        return;
    s->by_title = 1;
    if (s->dirty && !(g.mode == NV2A_VK_COPYBACK_NEVER && mostly_rewritten(s)))
        surface_patch(s);
    else
        surface_upload(s);
}

/* With guest memory stale for long, a range the title wrote to and then uses as
 * something else than the surface that was there is the title's, whole. */
static void title_owns(uint32_t va, uint64_t bytes, const Surface *except)
{
    uint32_t i;

    if (g.mode != NV2A_VK_COPYBACK_NEVER)
        return;
    for (i = 0; i < s_surface_top; i++) {
        Surface *s = &s_surfaces[i];
        uint64_t from, to;

        if (s == except || s == g.surf || !s->dirty || !overlaps(s, va, bytes)
            || watch_holds(&s->watch, s->va, s->bytes))
            continue;
        from = va > s->va ? va : s->va;
        to = va + bytes < (uint64_t)s->va + s->bytes ? va + bytes : (uint64_t)s->va + s->bytes;
        if (memcmp(guest((uint32_t)from), s->shadow + (from - s->va), (size_t)(to - from)) != 0) {
            s->dirty = s->valid = 0;
            s->by_title = 1;
        }
    }
}

/* Before the CPU reads what is neither a surface nor a texture. */
static void memory_read(uint32_t va, uint64_t bytes)
{
    if (va < g.drawn_hi && va + bytes > g.drawn_lo)
        s_stats.mid_frame += store_range(va, bytes, NULL, NV2A_VK_BACK_READ);
}

/* [va, va + bytes) as the title's CPU, or the executor, may use it: what was
 * drawn on its pages is copied back, and the pages allow it. */
static void pages_open(uint32_t va, uint64_t bytes, int write)
{
    uint64_t lo = va & ~0xFFFu, end = (va + bytes + 0xFFFu) & ~0xFFFull;
    GuestGuard most = write ? GUEST_OPEN : GUEST_READ_ONLY;
    uint32_t i;

    s_stats.mid_frame += store_range((uint32_t)lo, end - lo, NULL, NV2A_VK_BACK_READ);
    for (i = 0; i < s_surface_top; i++) {
        Surface *s = &s_surfaces[i];

        if (s->guard <= most || !overlaps(s, (uint32_t)lo, end - lo))
            continue;
        surface_guard(s, most);
    }
}

/* Before the executor reads guest memory itself. */
static void memory_open(uint32_t va, uint64_t bytes)
{
    if (g.mode != NV2A_VK_COPYBACK_TOUCH)
        memory_read(va, bytes);
    else if (va < g.drawn_hi + 0x1000u && va + bytes + 0x1000u > g.drawn_lo)
        pages_open(va, bytes, 0);
}

static void surface_memory(Surface *s, int draw);

/* What the title wrote over an owner, onto the card before the pass reads it,
 * once a frame. With `never`, title_owns() has already taken every owner it
 * wrote over, where it matters, as the title's. */
static void owner_refresh(Surface *k)
{
    if (k->checked != g.frame && g.mode != NV2A_VK_COPYBACK_NEVER)
        surface_refresh(k);
}

/* s, about to be used, from the owners of its memory (`list`, oldest first):
 * guest memory's changes first, then each owner newer than s by the pass, and s
 * takes the newest stamp. `draw`: it is about to be drawn into, so an owner
 * wholly inside it is s's now and forgotten; one that sticks out stays, older,
 * for its other bytes. 0: one cannot be placed; s is as it was, or not valid. */
static int surface_place(Surface *s, Surface **list, uint32_t n, int draw)
{
    Place t = surface_target(s);
    uint64_t before = s->drawn, newest = s->drawn;
    uint32_t i, slot, todo = 0;
    int was_dirty = s->dirty, covered = 0;
    uint8_t *want;

    if (g.textures_via_ram)
        return 0;
    if (!s->swizzled && s->pitch % s->bpp)
        return refuse(NV2A_VK_REFUSED_ROWS, s->va, s->va);
    if (!place_pipeline(t.format, 1))
        return refuse(NV2A_VK_REFUSED_FORMAT, s->va, list[0]->va);
    for (i = 0; i < n; i++) {
        Surface *k = list[i];

        if (was_dirty && k->drawn <= before)
            continue;                   /* s's pixels there are newer */
        if (!place_ok(&t, k, &slot))
            return 0;
        covered |= k->va <= s->va && (uint64_t)k->va + k->bytes >= (uint64_t)s->va + s->bytes;
        todo++;
    }
    want = todo && checking() ? (uint8_t *)malloc(s->bytes) : NULL;
    if (want && overlay(s->va, s->bytes, want) == ~0u) {
        free(want);                     /* nothing to check against */
        want = NULL;
    }
    if (covered && !was_dirty) {        /* guest memory is not needed */
        memcpy(s->shadow, guest(s->va), s->bytes);
        s->valid = 1;
        s->seen = 0;
        s->checked = g.frame;
    } else {
        surface_memory(s, draw);
    }
    if (todo) {
        surface_one(s);                 /* the pass leaves the rest as it is */
        for (i = 0; i < n; i++) {
            Surface *k = list[i];

            if (was_dirty && k->drawn <= before)
                continue;
            owner_refresh(k);
            if (!place_pass(&t, k)) {   /* though place_ok() said it can: s, part */
                s->valid = 0;           /* placed, through guest memory (the caller) */
                free(want);
                return 0;
            }
            if (k->drawn > newest)
                newest = k->drawn;
        }
        surface_drawn(s);
        s->version++;
        s->drawn = newest;
        s->copy_of = 0;
    }
    if (want) {
        check_surface(s, want);
        free(want);
    }
    if (draw)
        for (i = 0; i < n; i++) {
            Surface *k = list[i];

            if (k->va >= s->va && (uint64_t)k->va + k->bytes <= (uint64_t)s->va + s->bytes) {
                k->dirty = k->valid = 0;
                surface_guard(k, GUEST_OPEN);       /* s has its pages */
            }
        }
    return 1;
}

/* Its newest pixels on the card, wherever they are now. `draw`: it is about to
 * be drawn into. */
static void surface_current(Surface *s, int draw)
{
    Surface *list[MAX_SURFACES];
    uint32_t i, n;

    s->last_use = g.frame;
    if (draw && tracked(s))             /* its memory is about to be stale */
        surface_guard(s, GUEST_CLOSED);
    else
        surface_watch(s);
    n = owners(s->va, s->bytes, s, list);
    if (n) {
        title_owns(s->va, s->bytes, s);
        n = owners(s->va, s->bytes, s, list);
    }
    if (n) {
        if (surface_place(s, list, n, draw))
            return;
        for (i = 0; i < n && !(s->dirty && list[i]->drawn > s->drawn); i++)
            ;                           /* older than what is over it: back with the rest */
        s_stats.mid_frame += store_range(s->va, s->bytes, i < n ? NULL : s,
                                         NV2A_VK_BACK_SURFACE);
    }
    surface_memory(s, draw);
}

/* Guest memory's changes to it onto the card, once a frame unless drawn into. */
static void surface_memory(Surface *s, int draw)
{
    uint32_t i;

    if (s->valid && !draw && s->checked == g.frame && (s->seen || !tracked(s)))
        return;
    if (!s->valid || (!s->dirty && !unchanged(s)))
        for (i = 0; i < s_surface_top; i++) {    /* from a clean one, if there is */
            Surface *k = &s_surfaces[i];

            if (k != s && k->used && k->valid && !k->dirty && same_memory(k, s)
                && unchanged(k) && rearrange(s, k)) {
                s->checked = g.frame;
                return;
            }
        }
    if (!s->valid) {
        surface_upload(s);
        s->checked = g.frame;
    } else {
        surface_refresh(s);
    }
}

/* The surface a batch draws into, its pixels current. NULL: not one this can
 * draw into. */
static Surface *surface_for(const Nv2aTarget *t)
{
    uint32_t color = t->format & 0xF, swizzled = ((t->format >> 8) & 0xF) == 2;
    uint32_t w, h, i, bpp = t->bytes_per_pixel;
    uint64_t bytes;
    Surface *s = NULL, *low = NULL;

    if (!t->color_va || !t->color_pitch || !t->clip_w || !t->clip_h
        || bpp != s_classes[class_of(color)].bytes)
        return NULL;
    if (swizzled) {
        w = 1u << ((t->format >> 16) & 0xF);
        h = 1u << ((t->format >> 24) & 0xF);
        bytes = (uint64_t)w * h * bpp;
    } else {
        w = t->color_pitch / bpp;
        h = t->clip_y + t->clip_h;
        bytes = (uint64_t)t->color_pitch * h;
    }
    if (!w || w > 4096 || h > 4096 || !guest_writable(t->color_va, bytes))
        return NULL;

    for (i = 0; i < s_surface_top; i++) {
        Surface *k = &s_surfaces[i];

        if (!k->used || k->va != t->color_va || k->cls != class_of(color)
            || k->swizzled != swizzled || k->w != w
            || (swizzled ? k->h != h : k->pitch != t->color_pitch))
            continue;
        if (k->h >= h)
            s = k;
        else
            low = k;
    }
    if (s && s == g.surf && (s->guard == GUEST_CLOSED || !tracked(s))) {
        s->color = color;
        surface_widen(s, t->clip_x + t->clip_w);
        return s;                       /* still the one being drawn into */
    }
    if (!s) {
        s = surface_new(t->color_va, t->color_pitch, color, swizzled, w, h);
        if (!s)
            return NULL;
        if (low == s)                   /* evicted for it */
            low = NULL;
    } else {
        low = NULL;
    }
    s->color = color;
    surface_widen(s, t->clip_x + t->clip_w);
    if (low)                            /* the same surface with fewer rows: */
        surface_widen(s, low->drawn_w);
    surface_current(s, 1);              /* an owner of it, if newer than memory, */
    if (low)                            /* and s's now */
        surface_drop(low);
    return s;
}

/* What a clear leaves, written to guest memory as the GPU will draw it, so
 * that a title which then writes pixels itself writes over the clear: its pixels
 * show by differing from what was there. Only for a surface with by_title. */
static void surface_fill_guest(Surface *s, const VkRect2D *r, uint32_t v)
{
    uint32_t offs[4096], x, y, i, n = 0;
    uint8_t *mem = guest(s->va);
    Surface *under[MAX_SURFACES];

    guest_dirty_touch(mem, s->bytes);   /* at once, not page by page */
    for (i = 0; i < s_surface_top; i++)  /* older pixels over its memory */
        if (&s_surfaces[i] != s && s_surfaces[i].dirty
            && overlaps(&s_surfaces[i], s->va, s->bytes))
            under[n++] = &s_surfaces[i];
    for (y = 0; y < r->extent.height; y++) {
        row_offsets(s, (uint32_t)r->offset.y + y, offs);
        for (x = 0; x < r->extent.width; x++) {
            uint32_t at = offs[(uint32_t)r->offset.x + x];
            put(mem + at, s->bpp, v);
            put(s->shadow + at, s->bpp, v);
            for (i = 0; i < n; i++)     /* theirs too, not the title's: s stays */
                if (s->va + at >= under[i]->va      /* newer, copied back after */
                    && s->va + at + s->bpp <= (uint64_t)under[i]->va + under[i]->bytes)
                    put(under[i]->shadow + (s->va + at - under[i]->va), s->bpp, v);
        }
        if (!s->swizzled && r->extent.width && !n) {        /* the other rows alike */
            uint32_t at = offs[r->offset.x], w = r->extent.width * s->bpp;
            for (y = 1; y < r->extent.height; y++) {
                memcpy(mem + at + (size_t)y * s->pitch, mem + at, w);
                memcpy(s->shadow + at + (size_t)y * s->pitch, mem + at, w);
            }
        }
    }
    if (r->extent.width == s->w && r->extent.height == s->h && !n)
        s->dirty = 0;
    memory_changed(s->va, s->bytes, s);
}

/* ---- depth and stencil surfaces: on the GPU only ------------------------ */

/* Whether what is drawn with a depth buffer of this size has several samples:
 * not a texture's, which is square or small, nor what the title gives several
 * samples itself. */
static int takes_samples(const Nv2aTarget *t, uint32_t w, uint32_t h)
{
    return w >= 320 && h >= 200 && w != h && t->aa_sx * t->aa_sy == 1;
}

static uint32_t samples_for(const Nv2aTarget *t, uint32_t w, uint32_t h)
{
    return takes_samples(t, w, h) ? g.samples : 1;
}

static int zeta_image(Zeta *z, uint32_t samples, uint32_t w, uint32_t h)
{
    z->samples = samples;
    return image_make(&z->img, VK_FORMAT_D32_SFLOAT_S8_UINT,
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                      | (samples == 1 ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u),
                      ZS_BITS, w * g.scale, h * g.scale, 1, 1, 1, samples, 0, "rgba");
}

/* No room for them: one, from the next flip on. */
static void samples_off(void)
{
    say_once(13, "no memory for multisampling, samples", g.samples);
    InterlockedExchange(&s_samples, 1);
}

/* What is drawn into with no colour surface: a size. */
static Surface s_nothing;

static Surface *nothing_for(const Nv2aTarget *t)
{
    uint32_t bytes = ((t->format >> 4) & 0xF) == 1 ? 2 : 4, w, h;

    if (!t->zeta_va || !t->zeta_pitch || !t->clip_w || !t->clip_h)
        return NULL;
    if (((t->format >> 8) & 0xF) == 2) {
        w = 1u << ((t->format >> 16) & 0xF);
        h = 1u << ((t->format >> 24) & 0xF);
    } else {
        w = t->zeta_pitch / bytes;
        h = t->clip_y + t->clip_h;
    }
    if (!w || w > 4096 || h > 4096)
        return NULL;
    if (s_nothing.w != w || s_nothing.h != h)
        end_rendering();
    s_nothing.w = w;
    s_nothing.h = h;
    s_nothing.color = 0x8;
    s_nothing.cls = C_8888;
    return &s_nothing;
}

static Zeta *zeta_for(const Nv2aTarget *t, const Surface *s)
{
    Zeta *z = NULL, *spare = NULL;
    static uint32_t serials;
    VkClearDepthStencilValue far_away = { 1.0f, 0 };
    VkImageSubresourceRange whole = { ZS_BITS, 0, 1, 0, 1 };
    Image old;
    VkImageLayout old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t i, w = s->w, h = s->h, old_w = 0, old_h = 0, old_samples = 1;
    int alone = s == &s_nothing, title_aa = t->aa_sx * t->aa_sy != 1;

    if (!t->zeta_va)
        return NULL;
    for (i = 0; i < MAX_ZETAS; i++) {
        if (!s_zetas[i].used)
            spare = &s_zetas[i];
        else if (s_zetas[i].va == t->zeta_va)
            z = &s_zetas[i];
    }
    /* A buffer first drawn into alone, or for a surface the title anti-aliases,
     * gets several samples once a plain surface uses it too. */
    if (z && !alone && (z->alone || (z->title_aa && !title_aa))) {
        z->alone = 0;
        z->title_aa = title_aa;
        if (z->samples != samples_for(t, z->w, z->h)) {     /* its depths are lost */
            w = w > z->w ? w : z->w;                        /* not its size */
            h = h > z->h ? h : z->h;
            end_rendering();
            retire(&z->img, 0, 0);
            if (z->one.image)
                retire(&z->one, 0, 0);
            memset(z, 0, sizeof *z);
            spare = z;
            z = NULL;
        }
    }
    if (z && z->w >= w && z->h >= h) {
        z->last_use = g.frame;
        return z;
    }
    memset(&old, 0, sizeof old);
    end_rendering();
    begin_recording();
    if (z) {                            /* too small: keep what it holds */
        old = z->img;
        old_w = z->w;
        old_h = z->h;
        old_layout = z->layout;
        old_samples = z->samples;
        if (z->one.image)
            retire(&z->one, 0, 0);
        w = w > z->w ? w : z->w;
        h = h > z->h ? h : z->h;
    } else {
        if (!spare) {
            for (i = 0; i < MAX_ZETAS; i++)
                if (!spare || s_zetas[i].last_use < spare->last_use)
                    spare = &s_zetas[i];
            retire(&spare->img, 0, 0);
            if (spare->one.image)
                retire(&spare->one, 0, 0);
        }
        z = spare;
    }
    if (!zeta_image(z, old.image && old_samples > 1 ? old_samples
                       : alone ? 1 : samples_for(t, w, h), w, h)) {
        if (z->samples > 1)
            samples_off();
        if (!zeta_image(z, 1, w, h)) {
            if (old.image)
                retire(&old, 0, 0);
            memset(z, 0, sizeof *z);
            return NULL;
        }
    }
    if (old.image && old_samples != z->samples)     /* cannot be copied */
        retire(&old, 0, 0);
    if (!old.image) {
        z->serial = ++serials;
        z->version = 0;
        z->format.bytes = 0;                /* nothing in it yet */
        z->alone = alone;
        z->title_aa = title_aa && !alone;
        z->reciprocal = 0;
        z->fresh = 1.0f;
    }
    s_layout++;
    z->used = 1;
    z->va = t->zeta_va;
    z->w = w;
    z->h = h;
    z->memory = z->memory_frame = 0;    /* taken again at its next drawing */
    z->last_use = g.frame;
    z->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (z->reciprocal)
        far_away.depth = 0.0f;
    to_layout(&z->img, ZS_BITS, &z->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearDepthStencilImage(g.cmd, z->img.image, z->layout, &far_away, 1, &whole);
    if (old.image) {
        VkImageCopy c = {0};

        to_layout(&old, ZS_BITS, &old_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(&z->img, ZS_BITS, &z->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = ZS_BITS;
        c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
        c.extent.width = old_w * g.scale;
        c.extent.height = old_h * g.scale;
        c.extent.depth = 1;
        vkCmdCopyImage(g.cmd, old.image, old_layout, z->img.image, z->layout, 1, &c);
        retire(&old, 0, 0);
    }
    to_layout(&z->img, ZS_BITS, &z->layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    return z;
}

/* One sample of each pixel's, in `one`. */
static int zeta_one(Zeta *z)
{
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    if (!z->one.image) {
        z->one_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!image_create(&z->one, VK_FORMAT_D32_SFLOAT_S8_UINT,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                          | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          ZS_BITS, z->w * g.scale,
                          z->h * g.scale, 1, 1, 1, 0, "rgba"))
            return 0;
    }
    end_rendering();
    begin_recording();
    to_layout(&z->one, ZS_BITS, &z->one_layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    mb.srcStageMask = mb.dstStageMask = ALL_GRAPHICS;
    mb.srcAccessMask = ANY_WRITE;
    mb.dstAccessMask = ANY_ACCESS;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cmd, &di);
    za.imageView = z->img.view;
    za.imageLayout = z->layout;
    za.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    za.resolveImageView = z->one.view;
    za.resolveImageLayout = z->one_layout;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = z->w * g.scale;
    ri.renderArea.extent.height = z->h * g.scale;
    ri.layerCount = 1;
    ri.pDepthAttachment = ri.pStencilAttachment = &za;
    vkCmdBeginRendering(g.cmd, &ri);
    vkCmdEndRendering(g.cmd);
    s_stats.resolved++;
    return 1;
}

/* What the batch is drawn with: the title's, if it has as many samples. */
static Zeta *zeta_used(void)
{
    return g.zeta && (g.zeta->samples > 1) == (g.many != 0) ? g.zeta : NULL;
}

/* ---- textures ----------------------------------------------------------- */

static VkFormat vk_format(Nv2aVkTexFormat f)
{
    switch (f) {
    case NV2A_VK_BC1:     return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case NV2A_VK_BC2:     return VK_FORMAT_BC2_UNORM_BLOCK;
    case NV2A_VK_BC3:     return VK_FORMAT_BC3_UNORM_BLOCK;
    case NV2A_VK_RGBA16S: return VK_FORMAT_R16G16B16A16_SNORM;
    case NV2A_VK_DEPTH:   return VK_FORMAT_R32_SFLOAT;
    default:              return VK_FORMAT_B8G8R8A8_UNORM;
    }
}

static uint32_t texture_kind(const Nv2aVkTexInfo *i)
{
    return i->faces == 6 ? 3 : i->depth > 1 ? 2 : 1;
}

/* A place for the shaders to find it. */
static int texture_slot(Texture *t)
{
    t->kind = texture_kind(&t->info);
    if (!s_free_count[t->kind]) {
        retire(&t->img, 0, 0);
        return 0;
    }
    t->slot = s_free_slots[t->kind][--s_free_count[t->kind]];
    write_descriptor(t->kind, t->slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, t->img.view,
                     VK_NULL_HANDLE);
    return 1;
}

static void part_copy(VkBufferImageCopy *c, const Nv2aVkTexInfo *i, uint32_t face,
                      uint32_t level, VkDeviceSize at)
{
    memset(c, 0, sizeof *c);
    c->bufferOffset = at;
    c->imageSubresource.aspectMask = COLOR_BIT;
    c->imageSubresource.mipLevel = level;
    c->imageSubresource.baseArrayLayer = face;
    c->imageSubresource.layerCount = 1;
    c->imageExtent.width  = i->width >> level ? i->width >> level : 1;
    c->imageExtent.height = i->height >> level ? i->height >> level : 1;
    c->imageExtent.depth  = i->depth >> level ? i->depth >> level : 1;
}

/* Into the upload command buffer, which runs before everything recorded since
 * the last flush: only for an image nothing recorded samples yet. */
static int texture_upload(Texture *t, uint32_t color, uint32_t pitch)
{
    const Nv2aVkTexInfo *i = &t->info;
    VkBufferImageCopy c[MAX_PARTS];
    VkDeviceSize at;
    uint8_t *map;
    uint32_t face, level, n = 0;

    begin_recording();
    map = stream(i->host_bytes, 16, &at);
    if (!map)
        return 0;
    if (!image_create(&t->img, vk_format(i->format),
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, COLOR_BIT,
                      i->width, i->height, i->depth, i->faces, i->levels,
                      i->faces == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, "rgba"))
        return 0;
    nv2a_vk_tex_decode(guest(t->offset),
                       t->palette ? (const uint32_t *)(void *)guest(t->palette) : NULL,
                       color, pitch, t->filter, i, map);
    for (face = 0; face < i->faces; face++)
        for (level = 0; level < i->levels; level++, n++)
            part_copy(&c[n], i, face, level, at + nv2a_vk_tex_level_offset(i, face, level));
    image_barrier(g.up, t->img.image, COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                  TRANSFER, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBufferToImage(g.up, g.stream, t->img.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, c);
    image_barrier(g.up, t->img.image, COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, TRANSFER,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    if (!texture_slot(t))
        return 0;
    s_stats.texture_uploads++;
    s_stats.texture_bytes += i->host_bytes;
    return 1;
}

static void texture_release(Texture *t)
{
    s_layout++;
    if (t->img.image)
        retire(&t->img, t->kind, t->slot);
    free(t->parts);
    t->parts = NULL;
}

static uint64_t texture_hash(Texture *t)
{
    uint64_t h;

    watch_begin(&t->watch, t->offset, t->info.guest_bytes);
    if (t->palette)
        watch_begin(&t->palette_watch, t->palette, 1024);
    h = nv2a_vk_hash(guest(t->offset), t->info.guest_bytes);

    s_stats.hashed_bytes += t->info.guest_bytes;
    if (t->palette)
        h ^= nv2a_vk_hash(guest(t->palette), 1024) * 3;
    return h;
}

/* Nothing wrote its memory since texture_hash(). */
static int texture_holds(Texture *t)
{
    return watch_holds(&t->watch, t->offset, t->info.guest_bytes)
        && (!t->palette || watch_holds(&t->palette_watch, t->palette, 1024));
}

static int zeta_at(uint32_t va)
{
    uint32_t i;

    for (i = 0; i < MAX_ZETAS; i++)
        if (s_zetas[i].used && s_zetas[i].va == va)
            return 1;
    return 0;
}

/* Plain textures of guest memory found in this frame, by all that names them: most draws
 * have those of the draw before. */
static struct {
    Nv2aBatchTexture b;
    uint32_t format_word, layout;
    Texture *t;
} s_found[256];

static uint32_t found_at(const Nv2aBatchTexture *b, uint32_t format_word)
{
    return ((b->t.offset >> 7) * 0x9E3779B1u ^ format_word * 0x85EBCA77u) >> 24;
}

/* The key's entry, made if there is none. */
static Texture *texture_entry(const Texture *key)
{
    uint64_t h = key->offset * 0x9E3779B97F4A7C15ull ^ key->format_word * 0xC2B2AE3D27D4EB4Full
               ^ key->palette * 0x165667B19E3779F9ull ^ ((uint64_t)key->width << 40)
               ^ key->pitch;
    uint32_t bucket = (uint32_t)(h >> 40) % TEX_BUCKETS;
    Texture *t;

    for (t = s_tex[bucket]; t; t = t->next)
        if (t->offset == key->offset && t->palette == key->palette
            && t->format_word == key->format_word && t->width == key->width
            && t->height == key->height && t->pitch == key->pitch
            && t->filter == key->filter && t->drawn == key->drawn)
            return t;
    t = (Texture *)malloc(sizeof *t);
    if (!t)
        return NULL;
    *t = *key;
    t->next = s_tex[bucket];
    s_tex[bucket] = t;
    return t;
}

/* ---- textures the GPU drew ---------------------------------------------- */

/* Part of a texture: the surface it is in, and where; or, `placed`, made from
 * the owners of its bytes (owners()). */
typedef struct { Surface *s; uint32_t x, y, placed; } Source;

/* 1: found, one surface the part is a copy of. 0: no surface has newer pixels
 * than guest memory, or any. -1: one does, and the part is made by the pass. */
static int source_find(uint32_t va, const Nv2aVkTexNative *n, uint32_t w, uint32_t h,
                       uint32_t pitch, Source *out)
{
    uint32_t i, bytes = n->swizzled ? w * h * n->bytes : pitch * (h - 1) + w * n->bytes;
    uint32_t dirty = 0;

    memset(out, 0, sizeof *out);
    for (i = 0; i < s_surface_top; i++) {
        Surface *s = &s_surfaces[i];
        uint32_t d = va - s->va;

        if (!overlaps(s, va, bytes))
            continue;
        dirty |= (uint32_t)s->dirty;
        if (s->bpp != n->bytes || s->swizzled != (uint32_t)n->swizzled || va < s->va)
            continue;
        if (s->swizzled) {
            if (d || s->w != w || s->h != h)
                continue;
        } else if (s->pitch != pitch || d % pitch % s->bpp || d % pitch / s->bpp + w > s->w
                   || d / pitch + h > s->h) {
            continue;
        }
        if (out->s && !(s->w == w && s->h == h))
            continue;                   /* the exact one, if there is */
        out->s = s;
        out->x = s->swizzled ? 0 : d % pitch / s->bpp;
        out->y = s->swizzled ? 0 : d / pitch;
    }
    if (out->s) {
        out->s->last_use = g.frame;
        return 1;
    }
    if (!dirty)
        return 0;
    out->placed = 1;
    return -1;
}

static void barrier_parts(Texture *t, VkImageLayout want)
{
    to_layout(&t->img, COLOR_BIT, &t->layout, want);
}

/* A face's level, w by h texels, to_w by to_h in the image. */
typedef struct {
    uint32_t face, level, w, h, to_w, to_h;
    uint32_t va, bytes;         /* of guest memory */
} Level;

static Level level_of(const Texture *t, const Nv2aVkTexNative *n, uint32_t color, uint32_t face,
                      uint32_t level)
{
    const Nv2aVkTexInfo *i = &t->info;
    Level l;

    l.face = face;
    l.level = level;
    l.w = i->width >> level ? i->width >> level : 1;
    l.h = i->height >> level ? i->height >> level : 1;
    l.to_w = (i->width * g.scale) >> level;     /* where a level one texel wide */
    l.to_h = (i->height * g.scale) >> level;    /* may be fewer than the scale */
    l.to_w = l.to_w ? l.to_w : 1;
    l.to_h = l.to_h ? l.to_h : 1;
    l.va = t->offset + nv2a_vk_tex_guest_offset(i, color, face, level);
    l.bytes = n->swizzled ? l.w * l.h * n->bytes : t->pitch * (l.h - 1) + l.w * n->bytes;
    return l;
}

/* The part a copy of surface s at (x, y), on the card. */
static void part_from_surface(Texture *t, const Level *l, Surface *s, uint32_t x, uint32_t y)
{
    VkImageCopy c = {0};

    surface_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    end_rendering();
    begin_recording();
    barrier_parts(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.dstSubresource.mipLevel = l->level;
    c.dstSubresource.baseArrayLayer = l->face;
    c.srcOffset.x = (int32_t)(x * g.scale);
    c.srcOffset.y = (int32_t)(y * g.scale);
    c.extent.width = l->to_w;
    c.extent.height = l->to_h;
    c.extent.depth = 1;
    vkCmdCopyImage(g.cmd, s->img.image, s->layout, t->img.image, t->layout, 1, &c);
    s_stats.card_copies++;
}

/* The part guest memory's texels, as they are. 0: no room. */
static int part_from_memory(Texture *t, const Nv2aVkTexNative *n, const Level *l)
{
    const uint8_t *mem = guest(l->va);
    VkDeviceSize room = (VkDeviceSize)l->w * l->h * n->bytes, at;
    VkBufferImageCopy c;
    uint8_t *map;

    end_rendering();
    begin_recording();
    if (g.scale > 1)
        room += (VkDeviceSize)l->to_w * l->to_h * n->bytes + 15;
    map = stream(room, 16, &at);
    if (!map)
        return 0;
    nv2a_vk_tex_raw(mem, n->bytes, n->swizzled, l->w, l->h, t->pitch, map);
    part_copy(&c, &t->info, l->face, l->level, at);
    if (g.scale > 1) {                  /* larger, texel by texel */
        uint32_t x, y, from = l->w * l->h * n->bytes, to = (from + 15) & ~15u;

        for (y = 0; y < l->to_h; y++)
            for (x = 0; x < l->to_w; x++)
                memcpy(map + to + (y * l->to_w + x) * n->bytes,
                       map + (y * l->h / l->to_h * l->w + x * l->w / l->to_w) * n->bytes,
                       n->bytes);
        c.bufferOffset = at + to;
        c.imageExtent.width = l->to_w;
        c.imageExtent.height = l->to_h;
    }
    barrier_parts(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(g.cmd, g.stream, t->img.image, t->layout, 1, &c);
    s_stats.texture_uploads++;
    s_stats.texture_bytes += l->w * l->h * n->bytes;
    return 1;
}

/* [va, va + bytes) is all in the surfaces of `list`. */
static int all_drawn(uint32_t va, uint32_t bytes, Surface *const *list, uint32_t n)
{
    uint64_t at = va, end = (uint64_t)va + bytes;
    uint32_t j;
    int more = 1;

    while (at < end && more)
        for (more = 0, j = 0; j < n; j++)
            if (list[j]->va <= at && (uint64_t)list[j]->va + list[j]->bytes > at) {
                at = (uint64_t)list[j]->va + list[j]->bytes;
                more = 1;
            }
    return at >= end;
}

/* What a stage samples. */
typedef struct {
    uint32_t kind, slot, width, height, levels;
    int linear, border;
    int reciprocal;                     /* depths, 1 over each */
} Sampled;

static void sampled_texture(Sampled *out, const Texture *t)
{
    out->kind = t->kind;
    out->slot = t->slot;
    out->width = t->info.width;
    out->height = t->info.height;
    out->levels = t->info.levels;
    out->linear = t->info.linear;
    out->border = t->info.border;
}

/* A view of it until what is recorded so far is done, and, to sample, its slot. */
static VkImageView view_for_now(VkImage image, VkFormat format, VkImageAspectFlags aspect,
                                uint32_t *slot)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView view;
    Image v;

    if (slot && !s_free_count[1])
        return VK_NULL_HANDLE;
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g.dev, &vi, NULL, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (slot) {
        *slot = s_free_slots[1][--s_free_count[1]];
        write_descriptor(1, *slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, view, VK_NULL_HANDLE);
    }
    memset(&v, 0, sizeof v);
    v.view = view;
    retire(&v, slot ? 1 : 0, slot ? *slot : 0);
    return view;
}

/* A view of one level of one face, to draw into, until what is recorded so far
 * is done. */
static VkImageView part_view(VkImage image, VkFormat format, uint32_t level, uint32_t face)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView view;
    Image v;

    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = COLOR_BIT;
    vi.subresourceRange.baseMipLevel = level;
    vi.subresourceRange.baseArrayLayer = face;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g.dev, &vi, NULL, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    memset(&v, 0, sizeof v);
    v.view = view;
    retire(&v, 0, 0);
    return view;
}

/* A texture of colours out of a depth buffer's depths and stencils: depths.frag,
 * for which the push constants are. */
static int texture_convert(Texture *t, const char *swizzle, const uint32_t push[5])
{
    static VkPipeline made;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipeline pipe = picture_pipeline(&made, format, g.depths_frag, 1);
    const Nv2aVkTexInfo *i = &t->info;
    VkImageView view;

    if (!pipe)
        return 0;
    if (!t->img.image) {
        if (!image_create(&t->img, format,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                          COLOR_BIT, i->width * g.scale, i->height * g.scale, 1, 1, 1, 0,
                          swizzle))
            return 0;
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!texture_slot(t)) {
            image_destroy(&t->img);
            return 0;
        }
    }
    view = view_for_now(t->img.image, format, COLOR_BIT, NULL);
    if (!view)
        return 0;
    to_layout(&t->img, COLOR_BIT, &t->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    picture_into(view, i->width, i->height, pipe, push);
    to_layout(&t->img, COLOR_BIT, &t->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s_stats.card_copies++;
    return 1;
}

/* A part just placed, its texels as they are: against `want`, overlay() of its
 * bytes before the pass. */
static void check_part(Texture *t, const Nv2aVkTexNative *n, const Level *l, const uint8_t *want)
{
    VkBufferImageCopy c;
    Surface layout;                     /* of the part in guest memory */

    if (!readback_room((VkDeviceSize)l->w * l->h * n->bytes))
        return;
    memset(&layout, 0, sizeof layout);
    layout.swizzled = (uint32_t)n->swizzled;
    layout.w = l->w;
    layout.h = l->h;
    layout.pitch = t->pitch;
    layout.bpp = n->bytes;
    end_rendering();
    begin_recording();
    barrier_parts(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    part_copy(&c, &t->info, l->face, l->level, 0);
    vkCmdCopyImageToBuffer(g.cmd, t->img.image, t->layout, g.back, 1, &c);
    back_wait();
    check_said("texture part", &layout, l->va, want, g.back_map);
}

/* The pass's target for a face's level of a texture of `kind`. */
static Place part_target(const Texture *t, const Nv2aVkTexNative *n, uint32_t kind,
                         uint32_t mask, const Level *l, VkFormat format)
{
    Place p;

    memset(&p, 0, sizeof p);
    p.format = format;
    p.samples = 1;
    p.va = l->va;
    p.bpp = n->bytes;
    p.swizzled = (uint32_t)n->swizzled;
    p.w = l->w;
    p.h = l->h;
    p.row = n->swizzled ? l->w : t->pitch / n->bytes;
    p.pw = l->to_w;
    p.ph = l->to_h;
    p.kind = kind;
    p.mask = mask;
    p.read_as = kind == PLACE_DEPTHS || kind == PLACE_FLOAT_DEPTHS ? NV2A_VK_VIEW_8888 : n->view;
    p.swizzle = kind == PLACE_SIGNED ? n->swizzle : "rgba";
    return p;
}

/* Which surfaces, in order, each part is made of: part p's `counts[p]` from
 * `lists[p]`. */
static Surface *s_part_lists[MAX_PARTS][MAX_SURFACES];

/* What texture_place() is asked to make, for the parts it hands on. */
typedef struct {
    const Texture *key;
    const Nv2aVkTexNative *n;
    uint32_t color, kind, mask;
    VkFormat format;
} PlaceAsk;

/* Before anything is made: the surfaces each part is placed from (`counts`,
 * s_part_lists), and whether every one of them can be. 0: the pass cannot. */
static int parts_check(const PlaceAsk *a, const Source *src, int drawable, uint32_t *counts)
{
    const Nv2aVkTexInfo *i = &a->key->info;
    uint32_t face, level, p, j, slot;

    for (p = face = 0; face < i->faces; face++)
        for (level = 0; level < i->levels; level++, p++) {
            Level l = level_of(a->key, a->n, a->color, face, level);
            Place pl = part_target(a->key, a->n, a->kind, a->mask, &l, a->format);
            Surface **list = s_part_lists[p];

            counts[p] = 0;
            if (src[p].s && a->kind != PLACE_AS_IS)
                list[counts[p]++] = src[p].s;
            else if (src[p].placed)
                counts[p] = owners(l.va, l.bytes, NULL, list);
            if (!counts[p]) {
                if (a->kind != PLACE_AS_IS && !src[p].s)
                    return 0;                   /* guest memory's: decoded there */
                continue;
            }
            if (!drawable)
                return refuse(NV2A_VK_REFUSED_FORMAT, l.va, list[0]->va);
            if (!a->n->swizzled && a->key->pitch % a->n->bytes)
                return refuse(NV2A_VK_REFUSED_ROWS, l.va, list[0]->va);
            if (a->kind != PLACE_AS_IS && !all_drawn(l.va, l.bytes, list, counts[p]))
                return refuse(NV2A_VK_REFUSED_COVER, l.va, list[0]->va);
            for (j = 0; j < counts[p]; j++)
                if (!place_ok(&pl, list[j], &slot))
                    return 0;
            for (j = 0; j < counts[p]; j++)     /* guest memory's changes first */
                owner_refresh(list[j]);
        }
    return 1;
}

/* The texture's entry, with its image made if it has none. */
static Texture *texture_image(const PlaceAsk *a, int drawable)
{
    const Nv2aVkTexInfo *i = &a->key->info;
    Texture entry = *a->key, *t;

    entry.drawn = a->kind == PLACE_AS_IS ? 1 : a->kind == PLACE_SIGNED ? 5 : 4;
    t = texture_entry(&entry);
    if (!t || t->img.image)
        return t;
    if (!image_create(&t->img, a->format,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT          /* for the check */
                      | (drawable ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
                      COLOR_BIT, i->width * g.scale, i->height * g.scale, 1, i->faces,
                      i->levels, i->faces == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                      a->kind == PLACE_AS_IS ? a->n->swizzle : "rgba"))
        return NULL;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    free(t->parts);
    t->parts = (Part *)calloc(i->faces * i->levels, sizeof *t->parts);
    if (!t->parts || !texture_slot(t)) {
        image_destroy(&t->img);
        return NULL;
    }
    return t;
}

/* Which surfaces, at which versions, a part was placed from; 0 for none. */
static uint64_t owners_hash(Surface *const *list, uint32_t count)
{
    uint64_t from = 1469598103934665603ull;
    uint32_t j;

    for (j = 0; j < count; j++)
        from = ((from ^ ((uint64_t)list[j]->serial << 32 | list[j]->version))
                * 1099511628211ull) ^ list[j]->va;
    return count ? from : 0;
}

enum { UPDATE_FAILED, UPDATE_SAME, UPDATE_MOVED };

/* One face's level, part p: copied from the surface it is, or from guest memory
 * (checked against what the owners give, RECOMP_NV2A_VK_CHECK), then placed from
 * its `count` owners. `look`: hash guest memory again. */
static int part_update(const PlaceAsk *a, Texture *t, uint32_t face, uint32_t level,
                       uint32_t p, const Source *src, uint32_t count, int look)
{
    Level l = level_of(a->key, a->n, a->color, face, level);
    Part *part = &t->parts[p];
    Surface *s = src->s, **list = s_part_lists[p];
    uint64_t from, hash;
    uint8_t *want = NULL;
    int moved = 0;
    Place pl;
    uint32_t j;

    if (s && a->kind == PLACE_AS_IS) {
        if (part->serial == s->serial && part->version == s->version
            && part->x == src->x && part->y == src->y)
            return UPDATE_SAME;
        part_from_surface(t, &l, s, src->x, src->y);
        part->serial = s->serial;
        part->version = s->version;
        part->x = src->x;
        part->y = src->y;
        part->from = 0;
        return UPDATE_MOVED;
    }
    from = owners_hash(list, count);
    if (a->kind == PLACE_AS_IS
        && (look || part->serial || part->from != from || !part->known)) {
        hash = nv2a_vk_hash(guest(l.va), l.bytes);
        s_stats.hashed_bytes += l.bytes;
        if (part->known && !part->serial && part->from == from && part->hash == hash)
            return UPDATE_SAME;
        if (!part_from_memory(t, a->n, &l))
            return UPDATE_SAME;
        if (count && checking() && (want = (uint8_t *)malloc(l.bytes)) != NULL
            && overlay(l.va, l.bytes, want) == ~0u) {
            free(want);                 /* nothing to check against */
            want = NULL;
        }
        part->hash = hash;
        part->known = 1;
        part->serial = 0;
        part->from = 0;
        moved = 1;
    } else if (part->from == from && !part->serial) {
        return UPDATE_SAME;
    }
    if (!count)
        return moved ? UPDATE_MOVED : UPDATE_SAME;
    pl = part_target(a->key, a->n, a->kind, a->mask, &l, a->format);
    pl.img = &t->img;
    pl.layout = &t->layout;
    pl.view = part_view(t->img.image, a->format, level, face);
    for (j = 0; j < count && pl.view; j++)
        if (!place_pass(&pl, list[j]))
            break;
    if (!pl.view || j < count) {        /* not after the checks above */
        part->known = 0;
        part->from = 0;
        free(want);
        return UPDATE_FAILED;
    }
    part->serial = 0;
    part->from = from;
    if (want) {
        check_part(t, a->n, &l, want);
        free(want);
    }
    return UPDATE_MOVED;
}

/* A texture whose parts are what the GPU drew, made on the card in its own image:
 * each face's level a copy of the surface it is (a short cut, for texels as they
 * are), or placed from the owners of its bytes over guest memory's texels. With
 * a `kind` that converts them (signed channels as nv2a_vk_tex.c decodes them, or
 * depths), every part is drawn. 0: the pass cannot; nothing is done. */
static int texture_place(const Texture *key, const Nv2aVkTexNative *n, uint32_t color,
                         uint32_t kind, uint32_t mask, const Source *src, Sampled *out)
{
    const Nv2aVkTexInfo *i = &key->info;
    PlaceAsk a = { key, n, color, kind, mask,
                   kind == PLACE_SIGNED ? VK_FORMAT_R16G16B16A16_SNORM
                   : kind == PLACE_AS_IS ? view_format(n->view) : VK_FORMAT_R32_SFLOAT };
    int drawable = kind == PLACE_AS_IS ? g.draw_ok[n->view]
                 : kind == PLACE_SIGNED ? g.signed_ok : 1;
    uint32_t counts[MAX_PARTS], face, level, p;
    Texture *t;
    int look, moved = 0, r;

    if (!g.view_ok[n->view] || !place_pipeline(a.format, 1))
        return refuse(NV2A_VK_REFUSED_FORMAT, key->offset, key->offset);
    if (!parts_check(&a, src, drawable, counts))
        return 0;
    t = texture_image(&a, drawable);
    if (!t)
        return 0;
    look = t->frame != g.frame || t->written != s_textures_written;
    t->frame = t->last_use = g.frame;
    t->written = s_textures_written;
    for (p = face = 0; face < i->faces; face++)
        for (level = 0; level < i->levels; level++, p++) {
            r = part_update(&a, t, face, level, p, &src[p], counts[p], look);
            if (r == UPDATE_FAILED)
                return 0;
            moved |= r == UPDATE_MOVED;
        }
    if (moved || t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        end_rendering();
        begin_recording();              /* a check may have waited since */
        barrier_parts(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    sampled_texture(out, t);
    s_stats.sampled++;
    return 1;
}

/* The texture is, or has in it, what the GPU drew, and the card can make it
 * without guest memory. */
static int texture_drawn(const Texture *key, uint32_t color, Sampled *out)
{
    const Nv2aVkTexInfo *i = &key->info;
    Source src[MAX_PARTS];
    Nv2aVkTexNative n = { NV2A_VK_VIEW_8888, "rgb", 4, 0 };
    Nv2aVkDepth depth;
    uint32_t face, level, p = 0, any = 0, dirty = 0, placed = 0, slot, mask = 0, kind;
    int depths = nv2a_vk_tex_depth(color, &depth);

    for (p = 0; p < s_surface_top; p++)
        if (overlaps(&s_surfaces[p], key->offset, i->guest_bytes)) {
            any = 1;
            dirty |= (uint32_t)s_surfaces[p].dirty;
        }
    n.swizzled = !i->linear;
    if (!any || g.textures_via_ram)
        return 0;
    if (i->depth > 1 || i->bordered)
        return dirty ? refuse(NV2A_VK_REFUSED_SHAPE, key->offset, key->offset) : 0;
    if (depths ? depth.bytes != 4 || i->faces * i->levels != 1
               : !nv2a_vk_tex_native(color, key->filter, &n)
                 && (!g.signed_ok || !(mask = nv2a_vk_tex_signed(color, key->filter))
                     || !nv2a_vk_tex_native(color, 0, &n)))
        return dirty ? refuse(NV2A_VK_REFUSED_KIND, key->offset, color) : 0;
    any = p = 0;
    for (face = 0; face < i->faces; face++)
        for (level = 0; level < i->levels; level++, p++) {
            int found = source_find(key->offset
                                    + nv2a_vk_tex_guest_offset(i, color, face, level), &n,
                                    i->width >> level ? i->width >> level : 1,
                                    i->height >> level ? i->height >> level : 1,
                                    key->pitch, &src[p]);

            any |= (uint32_t)(found != 0);
            placed |= src[p].placed;
        }
    if (!any)
        return 0;
    if (placed)                         /* what the title wrote over them is its */
        title_owns(key->offset, i->guest_bytes, NULL);
    while (p-- > 0)
        if (src[p].s)
            surface_current(src[p].s, 0);
    kind = depths ? (depth.is_float ? PLACE_FLOAT_DEPTHS : PLACE_DEPTHS)
         : mask ? PLACE_SIGNED : PLACE_AS_IS;

    /* One whole surface: its own image. Not while it is drawn into. */
    if (kind == PLACE_AS_IS && i->faces * i->levels == 1 && src[0].s && src[0].s != g.surf
        && src[0].s->w == i->width && src[0].s->h == i->height
        && surface_view(src[0].s, n.view, n.swizzle, &slot)) {
        surface_layout(src[0].s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        out->kind = 1;
        out->slot = slot;
        out->width = i->width;
        out->height = i->height;
        out->levels = 1;
        out->linear = i->linear;
        out->border = 0;
        s_stats.sampled++;
        return 1;
    }
    return texture_place(key, &n, color, kind, mask, src, out);
}

/* Its depths, or stencils, are not what they were. */
static void zeta_drawn(Zeta *z, const Nv2aVkDepth *format, const Nv2aTarget *t)
{
    z->version++;
    z->drawn = ++g.drawn;
    z->drawn_frame = g.frame;
    z->format = *format;
    z->pitch = t->zeta_pitch;
    z->swizzled = ((t->format >> 8) & 0xF) == 2;
    if (z->memory_frame != g.frame + 1) {       /* once a frame is enough */
        z->memory = zeta_memory(z);
        z->memory_frame = g.frame + 1;
    }
}

/* Its depths and stencils as texels of 32 bits, of which a texture's image has the
 * top left: a picture of them in `t`. */
static int zeta_colours(Zeta *z, Image *from, VkImageLayout *layout, Texture *t,
                        const char *swizzle)
{
    uint32_t push[5] = {0};
    int done;

    push[1] = (z->format.is_float ? 2u : 0u) | (z->reciprocal ? 4u : 0u);
    end_rendering();
    begin_recording();
    if (!view_for_now(from->image, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT,
                      &push[0])
        || !view_for_now(from->image, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT,
                         &push[4]))
        return 0;
    to_layout(from, ZS_BITS, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    done = texture_convert(t, swizzle, push);
    to_layout(from, ZS_BITS, layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    return done;
}

/* A texture of colours where a depth buffer was that long ago is the title's, put
 * there since. */
#define ZETA_FRAMES 60u

/* A texture that is a depth buffer: a copy of it, as the title may go on to draw
 * into the one it samples. */
static int texture_depth(const Texture *key, uint32_t color, Sampled *out)
{
    const Nv2aVkTexInfo *i = &key->info;
    Nv2aVkDepth format;
    Nv2aVkTexNative native;
    Texture want = *key, *t;
    VkImageCopy c = {0};
    Zeta *z = NULL;
    Image *from;
    VkImageLayout *layout;
    uint32_t n;
    int depth = nv2a_vk_tex_depth(color, &format), as_drawn;

    for (n = 0; n < MAX_ZETAS; n++)
        if (s_zetas[n].used && s_zetas[n].format.bytes && s_zetas[n].va == key->offset)
            z = &s_zetas[n];
    if (!z || z->copied_over > z->drawn)        /* a picture copied there since */
        return 0;
    if (!depth && z->memory && zeta_memory(z) != z->memory) {
        say_once(z->va, "depth buffer memory written by the title, sampled as it",
                 z->va);
        return 0;                       /* the title's own picture, put there since */
    }
    for (n = 0; n < s_surface_top; n++)  /* something else since */
        if (overlaps(&s_surfaces[n], key->offset, i->guest_bytes)
            && s_surfaces[n].drawn > z->drawn)
            return 0;
    as_drawn = z->swizzled != (uint32_t)i->linear && (!i->linear || z->pitch == key->pitch)
            && z->w >= i->width && z->h >= i->height && i->levels * i->faces * i->depth == 1
            && !i->bordered;
    if (!depth && g.frame - z->drawn_frame > ZETA_FRAMES)
        return 0;
    if (!as_drawn || (depth ? z->format.bytes != format.bytes
                              || z->format.is_float != format.is_float
                            : z->format.bytes != 4
                              || !nv2a_vk_tex_native(color, key->filter, &native)
                              || native.view != NV2A_VK_VIEW_8888)) {
        say_once(0x60000u | color, depth ? "depth buffer not sampled as drawn: format"
                                         : "depth buffer sampled as colours: format", color);
        return 0;
    }
    want.drawn = depth ? 2 : 3;
    t = texture_entry(&want);
    if (!t)
        return 0;
    if (depth && !t->img.image) {
        if (!image_create(&t->img, VK_FORMAT_D32_SFLOAT_S8_UINT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT, i->width * g.scale, i->height * g.scale,
                          1, 1, 1, 0, "rgba"))
            return 0;
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!texture_slot(t)) {
            image_destroy(&t->img);
            return 0;
        }
    }
    t->frame = t->last_use = g.frame;
    z->last_use = g.frame;
    if (!t->img.image || t->hash != ((uint64_t)z->serial << 32 | z->version)) {
        from = &z->img;
        layout = &z->layout;
        if (z->samples > 1) {
            if (!zeta_one(z))
                return 0;
            from = &z->one;
            layout = &z->one_layout;
        }
        t->hash = (uint64_t)z->serial << 32 | z->version;
        if (!depth) {
            if (!zeta_colours(z, from, layout, t, native.swizzle)) {
                t->hash = 0;
                return 0;
            }
            sampled_texture(out, t);
            s_stats.sampled++;
            return 1;
        }
        end_rendering();
        begin_recording();
        to_layout(from, ZS_BITS, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(&t->img, ZS_BITS, &t->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
        c.extent.width = i->width * g.scale;
        c.extent.height = i->height * g.scale;
        c.extent.depth = 1;
        vkCmdCopyImage(g.cmd, from->image, *layout, t->img.image, t->layout, 1, &c);
        to_layout(&t->img, ZS_BITS, &t->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        to_layout(from, ZS_BITS, layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        s_stats.card_copies++;
    }
    sampled_texture(out, t);
    out->reciprocal = z->reciprocal;
    s_stats.sampled++;
    return 1;
}

/* The texture a stage samples, its texels current; 0 if it has none. May
 * flush. */
static int texture_for(const Nv2aBatchTexture *b, uint32_t format_word, Sampled *out)
{
    Texture key, *t;
    uint64_t h;
    unsigned stored;
    uint32_t at;
    int on_surface;

    if (!b->valid)
        return 0;
    at = found_at(b, format_word);
    t = s_found[at].t;
    if (t && s_found[at].layout == s_layout && s_found[at].format_word == format_word
        && t->frame == g.frame && t->written == s_textures_written
        && memcmp(&s_found[at].b, b, sizeof *b) == 0) {
        t->last_use = g.frame;
        sampled_texture(out, t);
        return 1;
    }
    memset(&key, 0, sizeof key);
    if (!nv2a_vk_tex_info(b, format_word, b->t.filter, &key.info)) {
        say_once(0x10000u | b->t.color, "texture not decoded, drawn white: format", b->t.color);
        return 0;
    }
    key.offset = b->t.offset;
    key.palette = b->t.color == 0x0B ? b->palette : 0;
    key.format_word = (format_word & ~3u)           /* less the DMA context */
                    | (key.info.border ? 1u : 0u);
    if (key.info.bordered && !key.info.border)
        say_once(10, "border texels not sampled: format", format_word);
    key.width = b->t.width;
    key.height = b->t.height;
    key.pitch = key.info.linear ? b->t.pitch : 0;
    key.filter = b->t.filter & 0xF0000000u;
    if (!guest_span_ok(key.offset, key.info.guest_bytes)
        || (key.palette && !guest_span_ok(key.palette, 1024))) {
        say_once(2, "texture outside guest memory", key.offset);
        return 0;
    }
    /* Most textures lie on no surface: the three looks over all of them below
     * are then for nothing. */
    on_surface = covered(key.offset, key.info.guest_bytes);
    if (texture_depth(&key, b->t.color, out)
        || (on_surface && texture_drawn(&key, b->t.color, out)))
        return 1;
    /* Drawn on the GPU, not in memory yet and nothing the card can copy. */
    if (on_surface)
        title_owns(key.offset, key.info.guest_bytes, NULL);
    if (key.palette)
        memory_read(key.palette, 1024);
    stored = on_surface ? store_range(key.offset, key.info.guest_bytes, NULL,
                                      NV2A_VK_BACK_TEXTURE)
                        : 0;
    if (stored) {
        s_stats.mid_frame += stored;
        say_once(0x50000u | b->t.color, "drawn pixels sampled by way of guest memory:"
                 " texture format", b->t.color);
    }
    t = texture_entry(&key);
    if (!t)
        return 0;
    if (t->frame != g.frame || t->written != s_textures_written) {
        double from = draw_ms();

        t->frame = g.frame;
        t->written = s_textures_written;
        h = t->img.image && texture_holds(t) ? t->hash : texture_hash(t);
        if (!t->img.image || h != t->hash) {
            int phase = nv2a_perf_phase(t->img.image ? nv2a_perf_phase_is
                                                     : NV2A_PERF_NEW_TEXTURES);

            texture_release(t);
            t->hash = h;
            if (!texture_upload(t, b->t.color, b->t.pitch)) {
                say_once(3, "no room for a texture", key.info.host_bytes);
                image_destroy(&t->img);
            }
            nv2a_perf_phase(phase);
        }
        s_stats.texture_ms += draw_ms() - from;
    }
    t->last_use = g.frame;
    if (!t->img.image)
        return 0;
    if (!on_surface && !(key.palette && covered(key.palette, 1024)) && !zeta_at(key.offset)) {
        s_found[at].b = *b;
        s_found[at].format_word = format_word;
        s_found[at].layout = s_layout;
        s_found[at].t = t;
    }
    sampled_texture(out, t);
    return 1;
}

/* Textures not used for a while, once a frame. */
static void textures_trim(void)
{
    uint32_t i;

    for (i = 0; i < TEX_BUCKETS; i++) {
        Texture **p = &s_tex[i];
        while (*p) {
            Texture *t = *p;
            if (t->last_use + 120 < g.frame) {
                *p = t->next;
                texture_release(t);
                free(t);
            } else {
                p = &t->next;
            }
        }
    }
}

static VkSamplerAddressMode wrap(uint32_t mode)
{
    switch (mode & 0xF) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

/* SET_TEXTURE_ADDRESS, _CONTROL0, _FILTER and the border colour, as one of the
 * samplers the shader indexes. */
static uint32_t sampler_for(uint32_t address, uint32_t control0, uint32_t filter,
                            uint32_t border, int border_color, uint32_t levels)
{
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkSamplerCustomBorderColorCreateInfoEXT bc =
        { VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT };
    uint32_t min = (filter >> 16) & 0xFF, mag = (filter >> 24) & 0xF, i;
    uint32_t key[4], aniso = 1u << ((control0 >> 4) & 3), least = (uint32_t)s_aniso;
    float bias;

    /* Without a border colour BORDER would read the texture's own border
     * texels, which are not kept: clamp, as the CPU rasteriser does. */
    if (!border_color) {
        for (i = 0; i < 24; i += 8)
            if (((address >> i) & 0xF) == 4)
                address = (address & ~(0xFu << i)) | (3u << i);
        border = 0;
    }
    /* Not what is drawn texel for texel, or compared as a depth. */
    if (levels > 1 && mag != 1 && (min == 4 || min == 6) && (control0 & 0x3FFC0u)
        && least > aniso)
        aniso = least;
    key[0] = address & 0x000F0F0Fu;
    key[1] = (control0 & 0x3FFFFFC0u) | aniso;
    key[2] = (filter & 0x0FFF1FFFu) | (levels << 28);
    key[3] = border;
    for (i = 0; i < s_sampler_count; i++)
        if (!memcmp(s_samplers[i].key, key, sizeof key))
            return i;
    if (s_sampler_count == SAMPLERS) {
        say_once(4, "too many samplers", SAMPLERS);
        return 0;
    }
    ci.addressModeU = wrap(address);
    ci.addressModeV = wrap(address >> 8);
    ci.addressModeW = wrap(address >> 16);
    ci.magFilter = mag == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = min == 1 || min == 3 || min == 5 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = min == 5 || min == 6 ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                         : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    /* 4.8 fixed point, the bias signed. */
    bias = (float)((int32_t)(filter << 19) >> 19) / 256.0f;
    if (bias > g.props.limits.maxSamplerLodBias)
        bias = g.props.limits.maxSamplerLodBias;
    if (bias < -g.props.limits.maxSamplerLodBias)
        bias = -g.props.limits.maxSamplerLodBias;
    ci.mipLodBias = bias;
    if (min == 1 || min == 2 || levels < 2) {
        /* No mip levels, but both filters: Vulkan magnifies at LOD 0. */
        ci.minLod = 0.0f;
        ci.maxLod = 0.25f;
    } else {
        ci.minLod = (float)((control0 >> 18) & 0xFFF) / 256.0f;
        ci.maxLod = (float)((control0 >> 6) & 0xFFF) / 256.0f;
        if (ci.maxLod > (float)(levels - 1))
            ci.maxLod = (float)(levels - 1);
        if (ci.minLod > ci.maxLod)
            ci.minLod = ci.maxLod;
    }
    if (g.has_aniso && aniso > 1 && ci.minFilter == VK_FILTER_LINEAR) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = (float)aniso;
        if (ci.maxAnisotropy > g.props.limits.maxSamplerAnisotropy)
            ci.maxAnisotropy = g.props.limits.maxSamplerAnisotropy;
    }
    ci.borderColor = (border >> 24) ? ((border & 0xFFFFFF)
                                       ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                       : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK)
                                    : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (border_color && g.has_border) {
        bc.customBorderColor.float32[0] = (float)((border >> 16) & 0xFF) / 255.0f;
        bc.customBorderColor.float32[1] = (float)((border >> 8) & 0xFF) / 255.0f;
        bc.customBorderColor.float32[2] = (float)(border & 0xFF) / 255.0f;
        bc.customBorderColor.float32[3] = (float)(border >> 24) / 255.0f;
        bc.format = VK_FORMAT_UNDEFINED;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        ci.pNext = &bc;
    }
    if (vkCreateSampler(g.dev, &ci, NULL, &s_samplers[i].sampler) != VK_SUCCESS) {
        say_once(5, "cannot make a sampler", filter);
        return 0;
    }
    memcpy(s_samplers[i].key, key, sizeof key);
    write_descriptor(4, i, VK_DESCRIPTOR_TYPE_SAMPLER, VK_NULL_HANDLE, s_samplers[i].sampler);
    return s_sampler_count++;
}

/* ---- state as Vulkan names it ------------------------------------------- */

static VkCompareOp compare_op(uint32_t f)
{
    switch (f) {
    case 0x200: return VK_COMPARE_OP_NEVER;
    case 0x201: return VK_COMPARE_OP_LESS;
    case 0x202: return VK_COMPARE_OP_EQUAL;
    case 0x203: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 0x204: return VK_COMPARE_OP_GREATER;
    case 0x205: return VK_COMPARE_OP_NOT_EQUAL;
    case 0x206: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default:    return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

static int samples_can(uint32_t n)
{
    const VkPhysicalDeviceLimits *l = &g.props.limits;

    return (l->framebufferColorSampleCounts & l->framebufferDepthSampleCounts
            & l->framebufferStencilSampleCounts & n) != 0;
}

/* ---- drawing ------------------------------------------------------------ */

/* Open rendering on the current surfaces, if it is not. */
static void begin_rendering(void)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    VkViewport vp;
    VkDeviceSize zero = 0;

    begin_recording();
    if (g.rendering && g.bound_surf == g.surf && g.bound_zeta == g.zeta
        && g.bound_many == g.many)
        return;
    end_rendering();
    if (g.surf == &s_nothing) {
        ;
    } else if (g.many) {
        if (g.surf->newest == IN_ONE && !surface_spread(g.surf))
            say_once(14, "cannot spread a surface over its samples", g.surf->cls);
        to_layout(&g.surf->many, COLOR_BIT, &g.surf->many_layout,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        g.surf->newest = IN_MANY;
    } else {
        surface_layout(g.surf, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    /* Rendering that follows rendering on the same images. */
    mb.srcStageMask = mb.dstStageMask = ALL_GRAPHICS;
    mb.srcAccessMask = ANY_WRITE;
    mb.dstAccessMask = ANY_ACCESS;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cmd, &di);
    ca.imageView = g.many ? g.surf->many.view : g.surf->img.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = g.surf->w * g.scale;
    ri.renderArea.extent.height = g.surf->h * g.scale;
    ri.layerCount = 1;
    ri.colorAttachmentCount = g.surf != &s_nothing;
    ri.pColorAttachments = &ca;
    if (zeta_used()) {
        za.imageView = g.zeta->img.view;
        za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = ri.pStencilAttachment = &za;
    }
    vkCmdBeginRendering(g.cmd, &ri);
    g.rendering = 1;
    g.bound_surf = g.surf;
    g.bound_zeta = g.zeta;
    g.bound_many = g.many;
    g.bound_pipe = VK_NULL_HANDLE;
    memset(&vp, 0, sizeof vp);
    vp.width = (float)(g.surf->w * g.scale);
    vp.height = (float)(g.surf->h * g.scale);
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
    g.far_end = 0.0f;
    vkCmdSetLineWidth(g.cmd, 1.0f);
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &g.set,
                            0, NULL);
    vkCmdBindVertexBuffers(g.cmd, 0, 1, &g.stream, &zero);
}

/* ---- memory the title freed --------------------------------------------- */

typedef struct { uint32_t va, bytes; } Freed;

static Freed s_freed_first[256];
static Freed *s_freed = s_freed_first;  /* grows: none may be forgotten */
static LONG s_freed_room = (LONG)(sizeof s_freed_first / sizeof s_freed_first[0]);
static volatile LONG s_freed_count;
static SRWLOCK s_freed_lock = SRWLOCK_INIT;

static void vk_memory_freed(uint32_t va, uint32_t bytes)
{
    answers_freed(va, bytes);
    AcquireSRWLockExclusive(&s_freed_lock);
    if (s_freed_count == s_freed_room) {
        Freed *more = (Freed *)malloc((size_t)s_freed_room * 2 * sizeof *more);

        if (more) {
            memcpy(more, s_freed, (size_t)s_freed_room * sizeof *more);
            if (s_freed != s_freed_first)
                free(s_freed);
            s_freed = more;
            s_freed_room *= 2;
        } else {                        /* no room: all of memory, as one */
            va = 0;
            bytes = 0xFFFFFFFFu;
            s_freed_count = 0;
        }
    }
    s_freed[s_freed_count].va = va;
    s_freed[s_freed_count].bytes = bytes;
    s_freed_count++;
    ReleaseSRWLockExclusive(&s_freed_lock);
}

/* What was drawn there is nobody's: not to be stored over what comes next. */
static void freed_surfaces(void)
{
    LONG n;
    uint32_t i;

    if (!s_freed_count)
        return;
    AcquireSRWLockExclusive(&s_freed_lock);
    for (n = 0; n < s_freed_count; n++)
        for (i = 0; i < s_surface_top; i++) {
            Surface *s = &s_surfaces[i];

            if (overlaps(s, s_freed[n].va, s_freed[n].bytes)) {
                s->dirty = 0;
                surface_drop(s);
            }
        }
    s_freed_count = 0;
    ReleaseSRWLockExclusive(&s_freed_lock);
}

static float as_float(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* The current surfaces. 0: cannot draw here. */
static int bind_target(const Nv2aTarget *t)
{
    Surface *s;

    freed_surfaces();
    s = t->color_va ? surface_for(t) : nothing_for(t);
    if (s) {
        g.surf = s;
        g.zeta = zeta_for(t, s);
    }
    if (!s || (s == &s_nothing && !g.zeta)) {
        say_once(0x20000u | (t->format & 0xFFF), "surface not drawn into: format", t->format);
        g.surf = NULL;
        return 0;
    }
    g.many = 0;
    return 1;
}

/* Between one sample and many, so often in a frame; then it stays with many. */
#define TURNS 8u

/* After bind_target(): whether to draw with several samples. What is in depth,
 * or has the same edges as the depths: the title's pictures keep their pixels.
 * Rendering from `fresh` on needs none of what is there. */
static void choose_many(int in_depth, int fresh)
{
    Surface *s = g.surf;

    g.many = 0;
    if (!g.zeta || g.zeta->samples == 1)
        return;
    if (s == &s_nothing) {
        g.many = 1;
        return;
    }
    if (s->turn_frame != g.frame) {
        s->turn_frame = g.frame;
        s->turns = 0;
    }
    if (!in_depth && (s->newest != IN_MANY || s->turns < TURNS))
        return;
    if (!surface_many(s)) {
        samples_off();
        return;
    }
    g.many = 1;
    if (s->newest == IN_ONE) {
        s->turns++;
        if (fresh)
            s->newest = IN_BOTH;        /* nothing to spread */
    }
}

/* Whether depths or stencils decide what is drawn, or are. */
static int in_depth(const Nv2aRenderState *r)
{
    return r->stencil_enable
        || (r->depth_test_enable && (r->depth_write || r->depth_func != 0x207));
}

/* SET_SURFACE_FORMAT and SET_CONTROL0's Z_FORMAT: the title's depths are in its
 * buffer's own units, and the image holds them over the largest. Below 4, the
 * 24-bit floating-point ones are all 0 in the image. */
static int depth_is_float(const uint32_t *regs) { return (regs[0x0290 / 4] >> 12) & 1; }

static Nv2aVkDepth depth_of(const Nv2aTarget *t, const uint32_t *regs)
{
    Nv2aVkDepth d = { ((t->format >> 4) & 0xF) == 1 ? 2 : 4, regs && depth_is_float(regs) };
    return d;
}

/* SET_CONTROL0's Z_PERSPECTIVE_ENABLE: a w-buffer, the depth is the position's w. */
static int by_w(const uint32_t *regs) { return (regs[0x0290 / 4] >> 16) & 1; }

/* Depths over the largest as the image has them. 1 over each where the title draws
 * a w-buffer: 1 / w is what the GPU interpolates, and what is near is precise
 * enough in a float; the comparisons turn. Below 1 a depth is 1. */
static float zeta_holds(const Zeta *z, const Nv2aVkDepth *d, float depth)
{
    double v = depth * nv2a_vk_depth_most(d);

    return z->reciprocal ? (float)(1.0 / (v < 1.0 ? 1.0 : v)) : depth;
}

/* A depth buffer whose memory a surface was drawn into since its own depths: the
 * title means that surface's pixels as depths (it copied depths there to test
 * against). They go into the buffer, where the two are laid out alike. */
static void zeta_from_colours(Zeta *z, const Nv2aVkDepth *d, const Nv2aTarget *t)
{
    static VkPipeline made[NV2A_VK_SAMPLES + 1];
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    VkViewport vp;
    Surface *s = NULL;
    uint32_t push[2], i;

    for (i = 0; i < s_surface_top; i++)
        if (s_surfaces[i].valid && s_surfaces[i].drawn > z->drawn
            && overlaps(&s_surfaces[i], z->va, (uint64_t)t->zeta_pitch * z->h)
            && (!s || s_surfaces[i].drawn > s->drawn))
            s = &s_surfaces[i];
    if (!s)
        return;
    if (s == g.surf || s->va != z->va || s->bpp != 4 || d->bytes != 4 || s->swizzled
        || ((t->format >> 8) & 0xF) == 2 || s->pitch != t->zeta_pitch) {
        say_once(20, "depth buffer over a surface laid out otherwise, depths kept", z->va);
        return;
    }
    if (!picture_pipeline(&made[z->samples], VK_FORMAT_D32_SFLOAT_S8_UINT, g.zeta_frag,
                          z->samples))
        return;
    end_rendering();
    begin_recording();
    push[1] = (d->is_float ? 2u : 0u) | (z->reciprocal ? 4u : 0u);
    if (s->newest == IN_MANY) {         /* one sample: averaged, the bytes are no depth */
        to_layout(&s->many, COLOR_BIT, &s->many_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!view_for_now(s->many.image, s_classes[s->cls].format, COLOR_BIT, &push[0]))
            return;
        push[1] |= 8u;
    } else {
        surface_layout(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!view_for_now(s->img.image, s_classes[s->cls].format, COLOR_BIT, &push[0]))
            return;
    }
    to_layout(&z->img, ZS_BITS, &z->layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    mb.srcStageMask = mb.dstStageMask = ALL_GRAPHICS;
    mb.srcAccessMask = ANY_WRITE;
    mb.dstAccessMask = ANY_ACCESS;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cmd, &di);
    za.imageView = z->img.view;
    za.imageLayout = z->layout;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = (s->w < z->w ? s->w : z->w) * g.scale;
    ri.renderArea.extent.height = (s->h < z->h ? s->h : z->h) * g.scale;
    ri.layerCount = 1;
    ri.pDepthAttachment = ri.pStencilAttachment = &za;
    vkCmdBeginRendering(g.cmd, &ri);
    memset(&vp, 0, sizeof vp);
    vp.width = (float)ri.renderArea.extent.width;
    vp.height = (float)ri.renderArea.extent.height;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
    vkCmdSetScissor(g.cmd, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, made[z->samples]);
    g.dyn.known = 0;                    /* its state is fixed: the draws' is lost */
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &g.set,
                            0, NULL);
    vkCmdPushConstants(g.cmd, g.layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof push, push);
    vkCmdDraw(g.cmd, 3, 1, 0, 0);
    vkCmdEndRendering(g.cmd);
    z->fresh = -1.0f;
    zeta_drawn(z, d, t);
    s_stats.card_copies++;
}

static int clear_locks_up(const VkRect2D *rect, int zeta);
static int clear_drawn(const Nv2aTarget *t, const VkRect2D *rect, uint32_t mask, const float *color,
                       VkImageAspectFlags aspect, const VkClearDepthStencilValue *zs);

/* Before a batch that is drawn in depth: the first one after a clear says what its
 * depths are like, and a surface drawn over its memory since, what they are. */
static void zeta_for_batch(const Nv2aRawBatch *b)
{
    const Nv2aRenderState *r = b->state;
    Nv2aVkDepth depth = depth_of(b->target, b->regs);
    Zeta *z = zeta_used();
    int w = by_w(b->regs);

    if (z && r->stencil_enable && !r->depth_test_enable)
        zeta_from_colours(z, &depth, b->target);
    if (!z || !r->depth_test_enable || (!r->depth_write && r->depth_func == 0x207))
        return;
    if (z->reciprocal != w && (z->fresh >= 0.0f || w)) {
        VkClearAttachment at;
        VkClearRect cr;
        VkRect2D all = { { 0, 0 }, { g.surf->w, g.surf->h } };

        if (z->fresh < 0.0f)
            say_once(15, "a w-buffer where other depths are, which are lost", b->target->zeta_va);
        z->reciprocal = w;
        memset(&at, 0, sizeof at);
        memset(&cr, 0, sizeof cr);
        at.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        at.clearValue.depthStencil.depth = zeta_holds(z, &depth, z->fresh < 0.0f ? 1.0f : z->fresh);
        cr.rect.extent.width = g.surf->w * g.scale;
        cr.rect.extent.height = g.surf->h * g.scale;
        cr.layerCount = 1;
        if (!clear_locks_up(&all, 1)
            || !clear_drawn(b->target, &all, 0, NULL, at.aspectMask, &at.clearValue.depthStencil)) {
            begin_rendering();
            vkCmdClearAttachments(g.cmd, 1, &at, 1, &cr);
        }
        z->version++;
    }
    zeta_from_colours(z, &depth, b->target);
    if (r->depth_write)
        z->fresh = -1.0f;
}

static void clip_rect(const Nv2aTarget *t, const uint32_t *regs, VkRect2D *out)
{
    uint32_t x0 = t->clip_x, y0 = t->clip_y, x1 = x0 + t->clip_w, y1 = y0 + t->clip_h;

    /* SET_WINDOW_CLIP_*: up to eight rectangles, inclusive, drawing inside
     * their union (type 0). Their bounding box here, which is exact for one.
     * Scaled like the surface clip, in logical pixels: no title with an
     * anti-aliased surface has shown whether that is right. */
    if (regs && !(regs[0x02B4 / 4] & 1)) {
        uint32_t i, l = UINT32_MAX, r = 0, u = UINT32_MAX, d = 0;
        for (i = 0; i < 8; i++) {
            uint32_t h = regs[0x02C0 / 4 + i], v = regs[0x02E0 / 4 + i];
            if (!h && !v)
                continue;
            if ((h & 0xFFF) < l) l = h & 0xFFF;
            if (((h >> 16) & 0xFFF) + 1 > r) r = ((h >> 16) & 0xFFF) + 1;
            if ((v & 0xFFF) < u) u = v & 0xFFF;
            if (((v >> 16) & 0xFFF) + 1 > d) d = ((v >> 16) & 0xFFF) + 1;
        }
        if (r && d) {
            l *= t->aa_sx; r *= t->aa_sx;
            u *= t->aa_sy; d *= t->aa_sy;
            if (l > x0) x0 = l;
            if (u > y0) y0 = u;
            if (r < x1) x1 = r;
            if (d < y1) y1 = d;
        }
    }
    if (x1 > g.surf->w) x1 = g.surf->w;
    if (y1 > g.surf->h) y1 = g.surf->h;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    out->offset.x = (int32_t)x0;
    out->offset.y = (int32_t)y0;
    out->extent.width = x1 - x0;
    out->extent.height = y1 - y0;
}

/* SET_COLOR_MASK's bytes to Vulkan's write mask. */
static uint32_t write_mask(uint32_t m)
{
    return (m & 0x00010000u ? 1u : 0u) | (m & 0x00000100u ? 2u : 0u)
         | (m & 0x00000001u ? 4u : 0u) | (m & 0x01000000u ? 8u : 0u);
}

/* Triangles, lines or points out of the batch's primitive: vertex numbers, the
 * provoking vertex of each primitive first (Vulkan's convention), the winding
 * the title's. Returns how many; *topo says of what. */
static uint32_t expand(uint32_t prim, uint32_t n, int last, uint32_t *out, uint32_t *topo)
{
    uint32_t i, k = 0;

#define TRI(a, b, c) do { out[k++] = (a); out[k++] = (b); out[k++] = (c); } while (0)
    *topo = TOPO_TRIANGLES;
    switch (prim) {
    case 1:
        *topo = TOPO_POINTS;
        for (i = 0; i < n; i++)
            out[k++] = i;
        break;
    case 2:
        *topo = TOPO_LINES;
        for (i = 0; i + 1 < n; i += 2) {
            out[k++] = last ? i + 1 : i;
            out[k++] = last ? i : i + 1;
        }
        break;
    case 3: case 4:
        *topo = TOPO_LINES;
        for (i = 0; i + 1 < n; i++) {
            out[k++] = last ? i + 1 : i;
            out[k++] = last ? i : i + 1;
        }
        if (prim == 3 && n > 2) {
            out[k++] = last ? 0 : n - 1;
            out[k++] = last ? n - 1 : 0;
        }
        break;
    case 5:
        for (i = 0; i + 2 < n; i += 3)
            if (last) TRI(i + 2, i, i + 1); else TRI(i, i + 1, i + 2);
        break;
    case 6:
        for (i = 0; i + 2 < n; i++)
            if (!(i & 1)) {
                if (last) TRI(i + 2, i, i + 1); else TRI(i, i + 1, i + 2);
            } else {
                if (last) TRI(i + 2, i + 1, i); else TRI(i, i + 2, i + 1);
            }
        break;
    case 7: case 10:
        for (i = 1; i + 1 < n; i++)
            if (prim == 10) TRI(0, i, i + 1);       /* a polygon has one colour */
            else if (last) TRI(i + 1, 0, i);
            else TRI(i, i + 1, 0);
        break;
    case 8:
        for (i = 0; i + 3 < n; i += 4)
            if (last) {
                TRI(i + 3, i, i + 1);
                TRI(i + 3, i + 1, i + 2);
            } else {
                TRI(i, i + 1, i + 2);
                TRI(i, i + 2, i + 3);
            }
        break;
    case 9:
        for (i = 0; i + 3 < n; i += 2)
            if (last) {
                TRI(i + 3, i, i + 1);
                TRI(i + 3, i + 2, i);
            } else {
                TRI(i, i + 1, i + 3);
                TRI(i, i + 3, i + 2);
            }
        break;
    default:
        break;
    }
#undef TRI
    return k;
}

/* The edges of quads (8), of a strip of them (9) or of a polygon, as lines. */
static uint32_t outline(uint32_t prim, uint32_t n, uint32_t *out)
{
    static const uint32_t strip[4] = { 0, 1, 3, 2 };
    uint32_t i, j, k = 0, step = prim == 8 ? 4 : prim == 9 ? 2 : n, of = prim == 10 ? n : 4;

    for (i = 0; n > 2 && i + of <= n; i += step)
        for (j = 0; j < of; j++) {
            uint32_t next = (j + 1) % of;

            out[k++] = i + (prim == 9 ? strip[j] : j);
            out[k++] = i + (prim == 9 ? strip[next] : next);
        }
    return k;
}

/* Scratch for one batch, kept. */
static Nv2aVshOutput *s_verts;
static uint32_t *s_index, s_verts_room, s_index_room;
/* The next submit()'s: from s_index, or the title's own as they are. */
static struct {
    const uint32_t *list;       /* NULL: s_index */
    int32_t  base;              /* what the card adds to each */
    int      strip;             /* a triangle strip, else separate primitives */
} s_indices;

static int scratch(uint32_t verts)
{
    uint32_t indices = verts * 4 + 8;

    if (verts > s_verts_room) {
        Nv2aVshOutput *v = (Nv2aVshOutput *)realloc(s_verts, (size_t)verts * sizeof *v);
        if (!v)
            return 0;
        s_verts = v;
        s_verts_room = verts;
    }
    if (indices > s_index_room) {
        uint32_t *x = (uint32_t *)realloc(s_index, (size_t)indices * sizeof *x);
        if (!x)
            return 0;
        s_index = x;
        s_index_room = indices;
    }
    return 1;
}

/* The program and the constants of the last batch that had them, kept in the
 * buffer until it starts over. */
static struct {
    Nv2aVkProgram info;
    uint32_t revision, known, round, at;        /* at: in words */
    uint32_t number;                            /* nv2a_vk_vertex_program()'s */
} s_program;
static struct { uint32_t revision, round, at; } s_constants;

/* ---- what vertex shaders read, on the card ------------------------------- */

/* The stream is in the system's memory, and a card reads that over the bus for every
 * vertex. So vertex shaders read a buffer of the card's own: what a draw puts into the
 * stream for them at the same place, and past it a copy of guest memory's pages, for
 * the arrays that stay as they are from frame to frame. Both are filled in the upload
 * command buffer, before all the submission's draws: a page one of those reads is not
 * copied again, and what the title wrote over it since goes with the draw. */

#define CARD_PAGE   4096u
#define CARD_REST   16u         /* frames until a page written over is copied again */
#define CARD_COPIES 512u

static struct {
    uint32_t at, pages;         /* guest memory's copy in g.card; 0: none */
    struct { uint32_t gen, frame; uint64_t used; } *page;       /* gen: + 1, of the copy;
                                 * used: the last submission that reads it */
    VkBufferCopy words[CARD_COPIES], memory[CARD_COPIES];
    uint32_t word_count, memory_count;
} s_card;

/* Of the stream, for vertex shaders. */
static void card_words(VkDeviceSize at, VkDeviceSize bytes)
{
    VkBufferCopy *c = s_card.word_count ? &s_card.words[s_card.word_count - 1] : NULL;

    if (!g.card)
        return;
    if (!c || (at > c->srcOffset + c->size + 1024 && s_card.word_count < CARD_COPIES)) {
        c = &s_card.words[s_card.word_count++];
        c->srcOffset = c->dstOffset = at;
    }
    c->size = at + bytes - c->srcOffset;
}

static void card_barrier(VkPipelineStageFlags2 from, VkAccessFlags2 src,
                         VkPipelineStageFlags2 to, VkAccessFlags2 dst)
{
    VkMemoryBarrier2 b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = from;
    b.srcAccessMask = src;
    b.dstStageMask = to;
    b.dstAccessMask = dst;
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(g.up, &d);
}

/* The submission is recorded: what its vertex shaders read, ahead of it. */
static void card_fill(void)
{
    if (!s_card.word_count && !s_card.memory_count)
        return;
    card_barrier(VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, 0, TRANSFER,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (s_card.word_count)
        vkCmdCopyBuffer(g.up, g.stream, g.card, s_card.word_count, s_card.words);
    if (s_card.memory_count)
        vkCmdCopyBuffer(g.up, g.stream, g.card, s_card.memory_count, s_card.memory);
    card_barrier(TRANSFER, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                 VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    s_card.word_count = s_card.memory_count = 0;
}

/* Pages [i, end) of guest memory, on their way to the card. */
static int card_copy(size_t i, size_t end)
{
    VkDeviceSize at, bytes = (VkDeviceSize)(end - i) * CARD_PAGE;
    VkBufferCopy *c;
    uint8_t *map;
    size_t k;

    if (s_card.memory_count == CARD_COPIES || bytes > (4u << 20))
        return 0;
    begin_recording();
    map = stream(bytes, 16, &at);
    if (!map)
        return 0;
    c = &s_card.memory[s_card.memory_count++];
    c->srcOffset = at;
    c->dstOffset = s_card.at + (VkDeviceSize)i * CARD_PAGE;
    c->size = bytes;
    s_stats.card_bytes += bytes;
    for (k = i; k < end; k++) {         /* the generations before the watch: guest_dirty.h */
        s_card.page[k].gen = guest_dirty_page_gen(k) + 1;
        s_card.page[k].frame = (uint32_t)g.frame;
        s_card.page[k].used = g.submits + 1;
    }
    guest_dirty_watch_pages(i, end - 1);
    memcpy(map, guest_dirty_base() + i * CARD_PAGE, (size_t)bytes);
    return 1;
}

/* Where the card has [va, va + bytes) of guest memory, 0 if it has not. */
static uint32_t card_memory(uint32_t va, uint32_t bytes)
{
    size_t first, last, offset, i, end;

    if (!s_card.pages || !guest_dirty_page_range(guest(va), bytes, &first, &last, &offset)
        || last >= s_card.pages)
        return 0;
    for (i = first; i <= last; i++)
        if (s_card.page[i].gen != guest_dirty_page_gen(i) + 1 && s_card.page[i].gen
            && (s_card.page[i].used > g.submits
                || (uint32_t)g.frame - s_card.page[i].frame < CARD_REST))
            return 0;
    for (i = first; i <= last; i = end) {
        end = i + 1;
        if (s_card.page[i].gen == guest_dirty_page_gen(i) + 1)
            continue;
        while (end <= last && s_card.page[end].gen != guest_dirty_page_gen(end) + 1)
            end++;
        if (!card_copy(i, end))
            return 0;
    }
    return s_card.at + (uint32_t)offset;
}

/* The draw being recorded reads them there. */
static void card_used(const Nv2aVkVertices *v)
{
    size_t first, last, offset;
    uint32_t i;

    for (i = 0; i < v->ranges; i++)
        if (v->range[i].card
            && guest_dirty_page_range(guest(v->range[i].from), v->range[i].bytes, &first, &last,
                                      &offset))
            for (; first <= last; first++)
                s_card.page[first].used = g.submits + 1;
}

/* Not on a card without memory of its own, which reads the stream as fast. */
static void create_card(void)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;
    VkDeviceMemory mem;
    size_t guest_bytes = guest_dirty_size();
    const char *e = getenv("RECOMP_NV2A_VK_CARD_VERTICES");

    if (g.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU || (e && *e == '0'))
        return;
    if (guest_bytes > (128u << 20)
        || STREAM_BYTES + guest_bytes + 16 > g.props.limits.maxStorageBufferRange)
        guest_bytes = 0;
    s_card.page = guest_bytes ? calloc(guest_bytes / CARD_PAGE, sizeof *s_card.page) : NULL;
    ci.size = STREAM_BYTES + (s_card.page ? guest_bytes : 0) + 16;  /* whole words are read */
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(g.dev, &ci, NULL, &g.card) != VK_SUCCESS) {
        g.card = VK_NULL_HANDLE;
        return;
    }
    vkGetBufferMemoryRequirements(g.dev, g.card, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, NULL, &mem) != VK_SUCCESS
        || vkBindBufferMemory(g.dev, g.card, mem, 0) != VK_SUCCESS) {
        g.card = VK_NULL_HANDLE;
        return;
    }
    if (s_card.page) {
        s_card.at = STREAM_BYTES;
        s_card.pages = (uint32_t)(guest_bytes / CARD_PAGE);
    }
}

/* Where the arrays are read from, as guest address 0: the window's unguarded
 * view if they are all in the window. */
static const uint8_t *vertices_memory(const Nv2aVkVertices *v)
{
    uint32_t i;

    for (i = 0; i < v->ranges; i++)
        if (!g.window || v->range[i].from - GUEST_WINDOW_BASE >= GUEST_WINDOW_SIZE)
            return (const uint8_t *)xbox_GetMemoryOffset();
    return g.window - GUEST_WINDOW_BASE;
}

/* fixed.vert's word 6 of the header: the attributes nv2a_pb_exec.c's
 * color_attr() and texcoord_attr() pick, and RECOMP_FFP_FLIP_NORMALS. */
static uint32_t fixed_misc(const Nv2aRawBatch *b)
{
    static int flip = -1;
    const Nv2aBatchAttr *a = b->attrs;
    uint32_t colour = 3, tex = 9, i;

    if (flip < 0)
        flip = getenv("RECOMP_FFP_FLIP_NORMALS") != NULL;
    if (!(a[3].offset && a[3].stride))
        for (i = 0; i < 16; i++)
            if (a[i].type == 0 && a[i].size == 4 && a[i].offset && a[i].stride) {
                colour = i;
                break;
            }
    if (!(a[9].offset && a[9].stride))
        for (i = 0; i < 16; i++)
            if (a[i].type == 2 && a[i].size == 2 && a[i].offset && a[i].stride) {
                tex = i;
                break;
            }
    return colour | tex << 8 | (uint32_t)flip << 16;
}

const char *nv2a_vk_dropped_name(unsigned reason)
{
    static const char *const names[NV2A_VK_DROPPED_REASONS] = {
        "a vertex program that writes constants", "attributes with no plan for the card",
        "a vertex range outside guest memory", "no transform" };

    return reason < NV2A_VK_DROPPED_REASONS ? names[reason] : "?";
}

/* A batch whose vertices the card cannot transform: not drawn, counted, and
 * the first of each reason said. Returns -1, vertices_on_gpu()'s "not at
 * all". */
static int dropped(unsigned reason)
{
    char what[96];

    if (!s_stats.dropped_by[reason]++) {
        snprintf(what, sizeof what, "batches not drawn: %s",
                 nv2a_vk_dropped_name(reason));
        say_once(22 + reason, what, 0);
    }
    return -1;
}

/* How the batch's vertices get transformed: 1 on the GPU by its program, 2 on
 * the GPU by fixed.vert, -1 not at all. */
static int vertices_on_gpu(const Nv2aRawBatch *b, Nv2aVkVertices *v)
{
    uint32_t i;
    int how = 1;

    if (b->transform == NV2A_TRANSFORM_FIXED) {
        uint32_t misc = fixed_misc(b);

        how = 2;
        if (!nv2a_vk_vertices_plan(b, 0x1E3Fu | 1u << (misc & 0xFFu)
                                      | 1u << (misc >> 8 & 0xFFu), v))
            return dropped(NV2A_VK_DROPPED_PLAN);
        v->header[6] = misc;
    } else if (b->transform != NV2A_TRANSFORM_PROGRAM) {
        return dropped(NV2A_VK_DROPPED_NONE);
    } else {
        if (!s_program.known || s_program.revision != b->program_revision) {
            nv2a_vk_program_scan(b->program, b->program_start, &s_program.info);
            s_program.revision = b->program_revision;
            s_program.known = 1;
            s_program.round = g.stream_round - 1;
            s_program.number = s_program.info.complete && !s_program.info.writes_constants
                ? nv2a_vk_vertex_program(&b->program[b->program_start], s_program.info.count) : 0;
        }
        if (!s_program.info.complete)
            return -1;
        /* Every vertex reads the constants the one before left. */
        if (s_program.info.writes_constants)
            return dropped(NV2A_VK_DROPPED_CONSTANTS);
        if (!nv2a_vk_vertices_plan(b, s_program.info.inputs, v))
            return dropped(NV2A_VK_DROPPED_PLAN);
    }
    if (!b->inline_data)
        for (i = 0; i < v->ranges; i++)
            if (!guest_span_ok(v->range[i].from, v->range[i].bytes))
                return dropped(NV2A_VK_DROPPED_SPAN);
    if (!b->inline_data) {
        int guarded = vertices_memory(v) == (const uint8_t *)xbox_GetMemoryOffset();

        for (i = 0; i < v->ranges; i++)
            if (guarded)
                memory_open(v->range[i].from, v->range[i].bytes);
            else
                memory_read(v->range[i].from, v->range[i].bytes);
        for (i = 0; i < v->ranges; i++)
            v->range[i].card = card_memory(v->range[i].from, v->range[i].bytes);
        nv2a_vk_vertices_on_card(v);
    }
    return how;
}

#define PROGRAM_BYTES   (NV2A_VSH_SLOTS * 16u)
#define CONSTANT_BYTES  (NV2A_VSH_CONSTANTS * 16u)

/* Into the buffer, where there is room: the caller has seen to that. Returns
 * the header's place in words, UINT32_MAX if there was none. */
/* fixed.vert's two blocks of the title's registers: the matrices, and the
 * ranges its reg() maps, in that order. */
#define FIXED_MATRICES ((0x07C0u - 0x0440u) / 4u)
#define FIXED_REST     532u
static const struct { uint32_t from, to; } s_fixed_ranges[] = {
    { 0x0280, 0x0440 }, { 0x09C0, 0x0A20 }, { 0x0C00, 0x0E00 }, { 0x1000, 0x1400 },
    { 0x17A0, 0x17D0 },
};
static struct {
    uint32_t words[FIXED_REST], count, round, at;
} s_fixed_block[2];

/* A block where the GPU reads it: the last one again if it has not changed
 * since. UINT32_MAX if there was no room. */
static uint32_t stream_block(int which, const uint32_t *words, uint32_t count)
{
    VkDeviceSize at;
    uint8_t *map;

    if (s_fixed_block[which].round == g.stream_round && s_fixed_block[which].count == count
        && memcmp(s_fixed_block[which].words, words, count * 4u) == 0)
        return s_fixed_block[which].at;
    map = stream(count * 4u, 16, &at);
    if (!map)
        return UINT32_MAX;
    memcpy(map, words, count * 4u);
    card_words(at, count * 4u);
    memcpy(s_fixed_block[which].words, words, count * 4u);
    s_fixed_block[which].count = count;
    s_fixed_block[which].round = g.stream_round;
    s_fixed_block[which].at = (uint32_t)(at / 4);
    return s_fixed_block[which].at;
}

static int stream_fixed_blocks(const Nv2aRawBatch *b, Nv2aVkVertices *v)
{
    uint32_t rest[FIXED_REST], n = 0, i;

    for (i = 0; i < sizeof s_fixed_ranges / sizeof s_fixed_ranges[0]; i++) {
        uint32_t words = (s_fixed_ranges[i].to - s_fixed_ranges[i].from) / 4u;

        memcpy(rest + n, b->regs + s_fixed_ranges[i].from / 4u, words * 4u);
        n += words;
    }
    v->header[0] = stream_block(0, b->regs + 0x0440 / 4, FIXED_MATRICES);
    v->header[1] = stream_block(1, rest, n);
    return v->header[0] != UINT32_MAX && v->header[1] != UINT32_MAX;
}

static uint32_t stream_vertices(const Nv2aRawBatch *b, Nv2aVkVertices *v, int fixed)
{
    VkDeviceSize at;
    uint8_t *map;
    uint32_t i, data;

    if (fixed) {
        if (!stream_fixed_blocks(b, v))
            return UINT32_MAX;
    } else if (s_program.round != g.stream_round) {
        map = stream((VkDeviceSize)s_program.info.count * 16, 16, &at);
        if (!map)
            return UINT32_MAX;
        memcpy(map, b->program[b->program_start], (size_t)s_program.info.count * 16);
        card_words(at, (VkDeviceSize)s_program.info.count * 16);
        s_program.at = (uint32_t)(at / 4);
        s_program.round = g.stream_round;
    }
    if (s_constants.round != g.stream_round || s_constants.revision != b->constants_revision) {
        map = stream(CONSTANT_BYTES, 16, &at);
        if (!map)
            return UINT32_MAX;
        memcpy(map, b->constants, CONSTANT_BYTES);
        card_words(at, CONSTANT_BYTES);
        s_constants.at = (uint32_t)(at / 4);
        s_constants.round = g.stream_round;
        s_constants.revision = b->constants_revision;
    }
    map = stream(sizeof v->header + v->bytes, 16, &at);
    if (!map)
        return UINT32_MAX;
    data = (uint32_t)(at + sizeof v->header);
    if (!fixed) {
        v->header[0] = s_program.at;
        v->header[1] = s_program.info.count;
    }
    v->header[2] = s_constants.at;
    {
        float aa[2];
        aa[0] = (float)b->target->aa_sx;
        aa[1] = (float)b->target->aa_sy;
        memcpy(&v->header[4], aa, sizeof aa);
    }
    for (i = 0; i < v->attrs; i++)
        if (v->gather || !v->range[v->attr[i].range].card)
            v->header[8 + 4 * v->attr[i].a] += data;
    card_words(at, sizeof v->header + v->bytes);
    card_used(v);
    memcpy(map, v->header, sizeof v->header);
    nv2a_vk_vertices_copy(v, b, b->inline_data ? (const uint8_t *)b->inline_data
                                               : vertices_memory(v),
                          map + sizeof v->header);
    s_stats.vertex_bytes += v->bytes;
    return (uint32_t)(at / 4);
}

/* Put the batch's vertices, indices and state where the GPU reads them, and
 * draw. Rendering is opened here, after anything that may flush. `verts`
 * vertices are the CPU's, and `vertex` is what batch.vert places them with, or
 * UINT32_MAX; with 0 of them it is program.vert's header. */
static VkRect2D scaled_rect(const VkRect2D *r)
{
    VkRect2D out = *r;

    out.offset.x *= (int32_t)g.scale;
    out.offset.y *= (int32_t)g.scale;
    out.extent.width *= g.scale;
    out.extent.height *= g.scale;
    return out;
}

/* Dynamic state is set only when it changes: most draws repeat the last one's.
 * Forgotten with a new command buffer and when a pipeline with fixed state is bound. */
enum {
    DS_BLEND = 1u << 0, DS_CULL = 1u << 1, DS_FRONT = 1u << 2, DS_ZTEST = 1u << 3,
    DS_ZWRITE = 1u << 4, DS_ZOP = 1u << 5, DS_BIAS_ON = 1u << 6, DS_BIAS = 1u << 7,
    DS_STEST = 1u << 8, DS_SOP = 1u << 9, DS_SCMP = 1u << 10, DS_SWRITE = 1u << 11,
    DS_SREF = 1u << 12, DS_SCISSOR = 1u << 13, DS_INDEX = 1u << 14,
    DS_OUTPUT = 1u << 15, DS_TOPOLOGY = 1u << 16
};

/* Nonzero: `slot` already holds `v`; else it does from now. */
static int dyn_same(uint32_t bit, void *slot, const void *v, size_t bytes)
{
    if ((g.dyn.known & bit) && memcmp(slot, v, bytes) == 0)
        return 1;
    memcpy(slot, v, bytes);
    g.dyn.known |= bit;
    return 0;
}

static void dyn_u32(uint32_t bit, uint32_t *slot, uint32_t v)
{
    VkStencilFaceFlags both = VK_STENCIL_FACE_FRONT_AND_BACK;

    if (dyn_same(bit, slot, &v, sizeof v))
        return;
    switch (bit) {
    case DS_CULL:    vkCmdSetCullMode(g.cmd, v); break;
    case DS_FRONT:   vkCmdSetFrontFace(g.cmd, (VkFrontFace)v); break;
    case DS_ZTEST:   vkCmdSetDepthTestEnable(g.cmd, v); break;
    case DS_ZWRITE:  vkCmdSetDepthWriteEnable(g.cmd, v); break;
    case DS_ZOP:     vkCmdSetDepthCompareOp(g.cmd, (VkCompareOp)v); break;
    case DS_BIAS_ON: vkCmdSetDepthBiasEnable(g.cmd, v); break;
    case DS_STEST:   vkCmdSetStencilTestEnable(g.cmd, v); break;
    case DS_SOP:     vkCmdSetStencilOp(g.cmd, both, (VkStencilOp)(v & 0xFF),
                                       (VkStencilOp)(v >> 8 & 0xFF),
                                       (VkStencilOp)(v >> 16 & 0xFF), (VkCompareOp)(v >> 24));
                     break;
    case DS_SCMP:    vkCmdSetStencilCompareMask(g.cmd, both, v); break;
    case DS_SWRITE:  vkCmdSetStencilWriteMask(g.cmd, both, v); break;
    case DS_SREF:    vkCmdSetStencilReference(g.cmd, both, v); break;
    case DS_TOPOLOGY: vkCmdSetPrimitiveTopology(g.cmd, (VkPrimitiveTopology)v); break;
    }
}

static void dyn_blend(const float c[4])
{
    if (!dyn_same(DS_BLEND, g.dyn.blend, c, sizeof g.dyn.blend))
        vkCmdSetBlendConstants(g.cmd, c);
}

static void dyn_bias(float constant, float clamp, float slope)
{
    float b[3] = { constant, clamp, slope };

    if (!dyn_same(DS_BIAS, g.dyn.bias, b, sizeof b))
        vkCmdSetDepthBias(g.cmd, constant, clamp, slope);
}

static void dyn_stencil_op(VkStencilOp fail, VkStencilOp pass, VkStencilOp zfail,
                           VkCompareOp cmp)
{
    dyn_u32(DS_SOP, &g.dyn.sop, (uint32_t)fail | (uint32_t)pass << 8
                                | (uint32_t)zfail << 16 | (uint32_t)cmp << 24);
}

/* What of the key no pipeline has. */
static void dyn_output(uint64_t key)
{
    VkBool32 on = (key & KEY_BLEND) != 0;
    VkColorComponentFlags mask = (VkColorComponentFlags)(key >> KEY_MASK & 0xF);
    VkColorBlendEquationEXT e;

    key &= KEYS_AT_A_DRAW;
    if (dyn_same(DS_OUTPUT, &g.dyn.output, &key, sizeof key))
        return;
    e.srcColorBlendFactor = e.srcAlphaBlendFactor = (VkBlendFactor)(key >> KEY_BLEND_SRC & 0x3F);
    e.dstColorBlendFactor = e.dstAlphaBlendFactor = (VkBlendFactor)(key >> KEY_BLEND_DST & 0x3F);
    e.colorBlendOp = e.alphaBlendOp = (VkBlendOp)(key >> KEY_BLEND_OP & 7);
    vkCmdSetColorBlendEnableEXT(g.cmd, 0, 1, &on);
    vkCmdSetColorBlendEquationEXT(g.cmd, 0, 1, &e);
    vkCmdSetColorWriteMaskEXT(g.cmd, 0, 1, &mask);
}

/* What a w-buffer's draw may write at the far end: with ZMIN_MAX_CONTROL's clamp
 * a vertex past SET_CLIP_MAX has the depth of that limit, and 1 over its w is
 * less than what the buffer was cleared to (a sky at w 1e10 was drawn nowhere). */
static float far_limit(const Nv2aRawBatch *b, uint32_t flags)
{
    float most = as_float(b->regs[0x0398 / 4]);
    Nv2aVkDepth depth = depth_of(b->target, b->regs);
    double held = nv2a_vk_depth_most(&depth);

    if ((flags & (FLAG_BY_W | FLAG_RANGE)) != FLAG_BY_W || !(most > 1.0f))
        return 0.0f;
    return (float)(1.0 / (most < held ? most : held));
}

static float s_far_end;         /* the next submit()'s */

static void dyn_far(void)
{
    VkViewport vp;

    if (g.far_end == s_far_end)
        return;
    g.far_end = s_far_end;
    memset(&vp, 0, sizeof vp);
    vp.width = (float)(g.surf->w * g.scale);
    vp.height = (float)(g.surf->h * g.scale);
    vp.minDepth = s_far_end;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
}

/* `scissor` in the title's pixels. */
static int submit(const GpuDraw *d, uint32_t verts, uint32_t vertex, uint32_t indices,
                  uint64_t key, const VkRect2D *scissor)
{
    VkRect2D clip = scaled_rect(scissor);
    VkDeviceSize vbytes = (VkDeviceSize)verts * sizeof(Nv2aVshOutput);
    VkDeviceSize ibytes = (VkDeviceSize)indices * 4, at, vat, iat, dat;
    Nv2aVkPipeline *instead;
    VkPipeline pipe = nv2a_vk_pipeline_for(key, d, s_program.number, &instead);
    uint32_t push[2];
    uint8_t *map;
    int count;

    if (!pipe)
        return 0;
    begin_recording();
    map = stream(vbytes + ibytes + 3 * sizeof *d, sizeof(Nv2aVshOutput), &at);
    if (!map)
        return 0;
    vat = at;
    iat = vat + vbytes;
    memcpy(g.stream_map + vat, s_verts, (size_t)vbytes);
    memcpy(g.stream_map + iat, s_indices.list ? s_indices.list : s_index, (size_t)ibytes);
    if (!g.last_valid || memcmp(&g.last_draw, d, sizeof *d) != 0) {
        dat = (iat + ibytes + sizeof *d - 1) / sizeof *d * sizeof *d;
        memcpy(g.stream_map + dat, d, sizeof *d);
        g.last_draw = *d;
        g.last_index = (uint32_t)(dat / sizeof *d);
        g.last_valid = 1;
        g.stream_at = dat + sizeof *d;
    } else {
        g.stream_at = iat + ibytes;
    }
    begin_rendering();
    if (g.bound_pipe != pipe) {
        vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        g.bound_pipe = pipe;
    }
    dyn_output(key);
    dyn_u32(DS_TOPOLOGY, &g.dyn.topology,
            s_indices.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                            : nv2a_vk_topology(key));
    if (!dyn_same(DS_SCISSOR, &g.dyn.scissor, &clip, sizeof clip))
        vkCmdSetScissor(g.cmd, 0, 1, &clip);
    dyn_far();
    push[0] = g.last_index;
    push[1] = vertex;
    vkCmdPushConstants(g.cmd, g.layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof push, push);
    /* The whole stream once; each draw's indices by where they start. */
    if (!(g.dyn.known & DS_INDEX)) {
        vkCmdBindIndexBuffer(g.cmd, g.stream, 0, VK_INDEX_TYPE_UINT32);
        g.dyn.known |= DS_INDEX;
    }
    count = instead && g.f->shaded && g.f->shaded_count < SHADED;
    if (count) {
        g.f->shaded_for[g.f->shaded_count] = instead;
        vkCmdBeginQuery(g.cmd, g.f->shaded, g.f->shaded_count, 0);
    }
    vkCmdDrawIndexed(g.cmd, indices, 1, (uint32_t)(iat / 4),
                     verts ? (int32_t)(vat / sizeof(Nv2aVshOutput)) : s_indices.base, 0);
    if (count)
        vkCmdEndQuery(g.cmd, g.f->shaded, g.f->shaded_count++);
    return 1;
}

static void fixed_state(void)
{
    static const float zero[4];

    s_far_end = 0.0f;
    dyn_blend(zero);
    dyn_u32(DS_CULL, &g.dyn.cull, VK_CULL_MODE_NONE);
    dyn_u32(DS_FRONT, &g.dyn.front, VK_FRONT_FACE_CLOCKWISE);
    dyn_u32(DS_ZTEST, &g.dyn.ztest, VK_FALSE);
    dyn_u32(DS_ZWRITE, &g.dyn.zwrite, VK_FALSE);
    dyn_u32(DS_ZOP, &g.dyn.zop, VK_COMPARE_OP_ALWAYS);
    dyn_u32(DS_BIAS_ON, &g.dyn.bias_on, VK_FALSE);
    dyn_bias(0.0f, 0.0f, 0.0f);
    dyn_u32(DS_STEST, &g.dyn.stest, VK_FALSE);
    dyn_stencil_op(VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                   VK_COMPARE_OP_ALWAYS);
    dyn_u32(DS_SCMP, &g.dyn.scmp, 0xFF);
    dyn_u32(DS_SWRITE, &g.dyn.swrite, 0xFF);
    dyn_u32(DS_SREF, &g.dyn.sref, 0);
}

/* SET_FRONT_POLYGON_MODE's values to VkPolygonMode's. */
static uint32_t fill_mode(uint32_t v)
{
    return v == 0x1B00 ? VK_POLYGON_MODE_POINT : v == 0x1B01 ? VK_POLYGON_MODE_LINE
                                                             : VK_POLYGON_MODE_FILL;
}

/* For triangles filled as `fill`, without the faces in `skip` and the ones the
 * title culls. */
static const uint32_t offset_on[3] = { 0x0338, 0x0334, 0x0330 };

static void fill_state(const Nv2aRawBatch *b, uint32_t fill, VkCullModeFlags skip)
{
    const Nv2aRenderState *r = b->state;

    if (r->cull_enable)
        skip |= r->cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
              : r->cull_face == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
    dyn_u32(DS_CULL, &g.dyn.cull, skip);
    /* SET_POLY_OFFSET_FILL_ENABLE, or _LINE_ or _POINT_. */
    dyn_u32(DS_BIAS_ON, &g.dyn.bias_on, b->regs[offset_on[fill] / 4] & 1);
}

/* SET_LINE_WIDTH is in eighths of a pixel. */
static float line_width(const Nv2aRawBatch *b)
{
    float w = (float)(b->regs[0x0380 / 4] & 0x1FF) / 8.0f;

    if (b->target->aa_sx == 2 && b->target->aa_sy == 2)
        w *= 2.0f;
    w *= (float)g.scale;
    if (!g.has_wide_lines || w < 1.0f)
        return 1.0f;
    return w < g.props.limits.lineWidthRange[1] ? w : g.props.limits.lineWidthRange[1];
}

/* As compared with the numbers the other way round. */
static VkCompareOp turned(VkCompareOp op)
{
    return op == VK_COMPARE_OP_LESS ? VK_COMPARE_OP_GREATER
         : op == VK_COMPARE_OP_GREATER ? VK_COMPARE_OP_LESS
         : op == VK_COMPARE_OP_LESS_OR_EQUAL ? VK_COMPARE_OP_GREATER_OR_EQUAL
         : op == VK_COMPARE_OP_GREATER_OR_EQUAL ? VK_COMPARE_OP_LESS_OR_EQUAL : op;
}

static void batch_state(const Nv2aRawBatch *b)
{
    const Nv2aRenderState *r = b->state;
    uint32_t i;
    float c[4];

    for (i = 0; i < 3; i++)
        c[i] = (float)((r->blend_color >> (16 - 8 * i)) & 0xFF) / 255.0f;
    c[3] = (float)(r->blend_color >> 24) / 255.0f;
    if (blue_first(g.surf->cls)) {
        float red = c[0];
        c[0] = c[2];
        c[2] = red;
    }
    dyn_blend(c);
    dyn_u32(DS_FRONT, &g.dyn.front, r->front_face == 0x900 ? VK_FRONT_FACE_CLOCKWISE
                                                           : VK_FRONT_FACE_COUNTER_CLOCKWISE);
    /* GL's depth write needs the depth test on; so does Vulkan's. */
    dyn_u32(DS_ZTEST, &g.dyn.ztest, zeta_used() && r->depth_test_enable);
    dyn_u32(DS_ZWRITE, &g.dyn.zwrite, zeta_used() && r->depth_test_enable && r->depth_write);
    if (zeta_used() && zeta_used()->reciprocal) {
        dyn_u32(DS_ZOP, &g.dyn.zop, turned(compare_op(r->depth_func)));
        /* The units are the vertex shader's: no constant of the host's. */
        dyn_bias(0.0f, 0.0f, -as_float(b->regs[0x0384 / 4]) * (float)g.scale);
    } else {
        dyn_u32(DS_ZOP, &g.dyn.zop, compare_op(r->depth_func));
        /* SET_POLYGON_OFFSET_*. A unit is one step of the title's depth buffer,
         * about the host's smallest at 24 bits. */
        dyn_bias(as_float(b->regs[0x0388 / 4])
                 * (((b->target->format >> 4) & 0xF) == 1
                    ? (depth_is_float(b->regs) ? 2048.0f : 256.0f)
                    : depth_is_float(b->regs) ? 128.0f : 1.0f),
                 0.0f, as_float(b->regs[0x0384 / 4]) * (float)g.scale);
    }
    dyn_u32(DS_STEST, &g.dyn.stest, zeta_used() && r->stencil_enable);
    dyn_stencil_op(stencil_op(r->stencil_fail), stencil_op(r->stencil_zpass),
                   stencil_op(r->stencil_zfail), compare_op(r->stencil_func));
    dyn_u32(DS_SCMP, &g.dyn.scmp, r->stencil_func_mask & 0xFF);
    dyn_u32(DS_SWRITE, &g.dyn.swrite, r->stencil_write_mask & 0xFF);
    dyn_u32(DS_SREF, &g.dyn.sref, r->stencil_ref & 0xFF);
}

static void flag_samples(GpuDraw *d, uint32_t samples)
{
    d->flags = (d->flags & ~(3u << 12)) | log2_of(samples) << 12;
}

static void surface_state(GpuDraw *d, const Nv2aTarget *t)
{
    Nv2aVkDepth z = depth_of(t, NULL);

    if (blue_first(g.surf->cls))
        d->flags |= 8;
    if (g.scale > 1)
        d->flags |= g.scale << 16;
    flag_samples(d, g.many ? g.samples : 1);
    d->surface[0] = 2.0f / (float)g.surf->w;
    d->surface[1] = 2.0f / (float)g.surf->h;
    d->surface[2] = (float)(1.0 / nv2a_vk_depth_most(&z));
    d->surface[3] = 1.0f;
}

/* 1 over the largest, of which the 24-bit one's is no normal float: 1 if it is
 * to be taken 2^-64 again. */
static int depth_scale(const Nv2aVkDepth *d, float *out)
{
    double most = nv2a_vk_depth_most(d);

    *out = (float)((most > 1e38 ? 18446744073709551616.0 : 1.0) / most);
    return most > 1e38;
}

/* The stage's texture and how to sample it, by its program. May flush. */
static void fill_stage(GpuDraw *d, const Nv2aRawBatch *b, uint32_t st, uint32_t mode)
{
    const uint32_t *reg = b->regs + (0x1B00 + 0x40 * st) / 4;
    const Nv2aBatchTexture *bt = &b->textures[st];
    GpuStage *s = &d->stage[st];
    Sampled t = {0};
    Nv2aVkDepth depth;
    uint32_t want, filter = bt->t.filter;
    int part, found;

    switch (mode) {
    case 1: case 6: case 7: case 9: case 15: case 16: want = 1; break;
    case 2: case 13:                                  want = 2; break;
    case 3: case 11: case 12: case 14: case 18:       want = 3; break;
    case 0: case 4: case 5: case 10: case 17:         return;
    default:
        say_once(0x30000u | mode, "stage program not done, reads zero: mode", mode);
        return;
    }
    part = nv2a_perf_part(NV2A_PERF_TEXTURES);
    found = texture_for(bt, reg[1], &t);
    nv2a_perf_part(part);
    if (!found)
        return;
    if (t.kind != want && !(want == 2 && t.kind == 1) && !(want == 3 && t.kind == 1)) {
        say_once(0x40000u | want << 4 | t.kind, "stage program and texture disagree",
                 want << 4 | t.kind);
        return;
    }
    s->kind = t.kind;
    s->image = t.slot;
    s->scale[0] = t.linear ? 1.0f / (float)t.width : 1.0f;
    s->scale[1] = t.linear ? 1.0f / (float)t.height : 1.0f;
    if (t.border) {
        s->scale[0] = (float)(t.width - 2 * t.border) / (float)t.width;
        s->scale[1] = (float)(t.height - 2 * t.border) / (float)t.height;
        s->flags = 2;
    }
    if (nv2a_vk_tex_depth(bt->t.color, &depth)) {
        s->flags |= 4;
        if (((filter >> 24) & 0xFF) != 1)
            s->flags |= 8;
        if (t.reciprocal)
            s->flags |= 16;
        filter = (filter & 0xF000FFFFu) | 0x01010000u;
        s->lum[0] = 1.0f;
        s->lum[1] = depth_scale(&depth, &s->lum[0]) ? 1.0f / 18446744073709551616.0f : 1.0f;
    }
    s->smp = sampler_for(reg[0x08 / 4], reg[0x0C / 4], filter, bt->border, bt->border_color,
                         t.levels);
    s->flags |= (reg[0x0C / 4] >> 2) & 1;           /* ALPHA_KILL_ENABLE */
    if (s_sharp_2d && t.kind == 1 && !(s->flags & 4) && ((filter >> 24) & 0xF) != 1)
        s->flags |= 32;                 /* batch.frag's sharp(): it tells which draws. Set at
                                         * a scale of 1 too, where it does nothing: one shader for all */
    /* SET_TEXTURE_SET_BUMP_ENV_MAT holds D3D's 00, 01, 11, 10: a title's
     * plain (0.5, 0.5) scaling arrives as 0.5, 0, 0.5, 0. */
    s->bump[0] = as_float(reg[0x28 / 4]);
    s->bump[1] = as_float(reg[0x2C / 4]);
    s->bump[2] = as_float(reg[0x34 / 4]);
    s->bump[3] = as_float(reg[0x30 / 4]);
    if (!(s->flags & 4)) {
        s->lum[0] = as_float(reg[0x38 / 4]);
        s->lum[1] = as_float(reg[0x3C / 4]);
    }
}

/* SET_POINT_SIZE is in eighths of a pixel, at most 0x1FF, and a program's own
 * point size counts only with SET_POINT_PARAMS_ENABLE, as it is
 * (nxdk_pgraph_tests' Point_size results, taken on the hardware). */
static void fill_points(GpuDraw *d, const Nv2aRawBatch *b)
{
    uint32_t size = b->regs[0x043C / 4];

    if (size && size <= 0x1FF)
        d->surface[3] = (float)size / 8.0f;
    if (b->target->aa_sx == 2 && b->target->aa_sy == 2)
        d->surface[3] *= 2.0f;
    d->surface[3] *= (float)g.scale;
    if (b->regs[0x0318 / 4] & 1) {
        if (b->transform == NV2A_TRANSFORM_PROGRAM)
            d->flags |= 256;
        else
            say_once(11, "points not scaled by distance", b->regs[0x0318 / 4]);
    }
    if (b->regs[0x031C / 4] & 1)                    /* SET_POINT_SMOOTH_ENABLE */
        d->flags |= 512;
}

static void fill_draw(GpuDraw *d, const Nv2aRawBatch *b)
{
    const Nv2aCombiner *rc = b->combiner;
    const uint32_t *reg = b->regs;
    uint32_t st;

    memset(d, 0, sizeof *d);
    surface_state(d, b->target);
    if (depth_is_float(reg)) {
        Nv2aVkDepth z = depth_of(b->target, reg);

        if (depth_scale(&z, &d->surface[2]))
            d->flags |= 1024;
    }
    /* With no depth buffer a depth only decides what is cut, and the GPU cuts
     * at SET_CLIP_MAX, which may lie past the format's largest depth (a 24-bit
     * range with a 16-bit format). Not handled: a range from other than 0, and
     * one past the format with a depth buffer. */
    if (!zeta_used()) {
        float most = as_float(reg[0x0398 / 4]);

        if (most > 0.0f && 1.0f / most < d->surface[2] && !(d->flags & 1024))
            d->surface[2] = 1.0f / most;
    }
    if (rc) {
        memcpy(d->color_icw, rc->color_icw, sizeof d->color_icw);
        memcpy(d->alpha_icw, rc->alpha_icw, sizeof d->alpha_icw);
        memcpy(d->color_ocw, rc->color_ocw, sizeof d->color_ocw);
        memcpy(d->alpha_ocw, rc->alpha_ocw, sizeof d->alpha_ocw);
        memcpy(d->factor0, rc->factor0, sizeof d->factor0);
        memcpy(d->factor1, rc->factor1, sizeof d->factor1);
        d->final0 = rc->final0;
        d->final1 = rc->final1;
        d->final_c0 = rc->final_c0;
        d->final_c1 = rc->final_c1;
        d->control = rc->control;
        d->stage_program = rc->stage_program;
        d->flags |= 1;
    } else if (b->textures[0].valid) {
        d->stage_program = 1;
    }
    d->other_stage = reg[0x1E78 / 4];
    d->clip_plane = reg[0x17F8 / 4];
    d->dot_mapping = reg[0x1E74 / 4];
    for (st = 0; st < 12; st += 4)
        if (((d->dot_mapping >> st) & 7) > 4)
            say_once(9, "dot mapping not done", d->dot_mapping);
    memcpy(d->eye, &reg[0x181C / 4], 12);           /* SET_EYE_VECTOR */
    d->shadow_func = reg[0x1E6C / 4];
    if (reg[0x02A4 / 4])
        d->flags |= 2;
    if (reg[0x037C / 4] == 0x1D00)                  /* SET_SHADE_MODE: flat */
        d->flags |= 4;
    if (reg[0x0310 / 4] && g.surf->cls == C_1555)   /* SET_DITHER_ENABLE */
        d->flags |= 16;
    if (reg[0x0310 / 4] && g.surf->cls == C_565)
        d->flags |= 16 | 32;
    if (!(reg[0x03B8 / 4] & 1))                     /* SET_SPECULAR_ENABLE */
        d->flags |= 64;
    if (!(reg[0x0294 / 4] & 0x20000))               /* SET_LIGHT_CONTROL */
        d->flags |= 128;
    if (b->prim == 1)
        fill_points(d, b);
    d->fog_mode = reg[0x029C / 4];
    d->fog_color = reg[0x02A8 / 4];
    d->fog0 = as_float(reg[0x09C0 / 4]);
    d->fog1 = as_float(reg[0x09C4 / 4]);
    if (b->state->alpha_test_enable) {
        d->alpha_func = b->state->alpha_func;
        d->alpha_ref = b->state->alpha_ref & 0xFF;
    }
    for (st = 0; st < 4; st++)
        fill_stage(d, b, st, (d->stage_program >> (5 * st)) & 0x1F);
}

/* A draw or a clear into a target the card cannot draw: not drawn, counted
 * (bind_target() has said why, once for each format). */
static int refused(void)
{
    s_stats.refused++;
    return 0;
}

/* The batch's vertices, run on the card: 1 by the title's program, 2 by the
 * fixed function (`plan`). -1: nothing to draw. */
static int draw_vertices(const Nv2aRawBatch *b, Nv2aVkVertices *plan)
{
    double from = draw_ms();
    int gpu = vertices_on_gpu(b, plan);

    s_stats.vertex_ms += draw_ms() - from;
    return gpu;
}

/* The batch's primitives as indices, where s_indices says: how many, of which topology,
 * and how front and back faces fill (wireframe quads as their outlines). */
static uint32_t draw_primitives(const Nv2aRawBatch *b, const Nv2aVkVertices *plan,
                                uint32_t *topo, uint32_t fill[2])
{
    const Nv2aRenderState *r = b->state;
    uint32_t n = b->index_count, from = b->index_first + plan->first, indices, i;
    int last = !(b->regs[0x09FC / 4] & 1);  /* SET_PROVOKING_VERTEX: 1 is D3D's, the first */

    memset(&s_indices, 0, sizeof s_indices);
    if (!last && !plan->gather && (b->prim == 5 || b->prim == 6)) {
        s_indices.list = b->indices;
        s_indices.base = (int32_t)(0u - from);
        s_indices.strip = b->prim == 6;
        indices = b->prim == 5 ? n - n % 3 : n > 2 ? n : 0;
        *topo = TOPO_TRIANGLES;
    } else {
        indices = expand(b->prim, n, last, s_index, topo);
    }
    fill[0] = fill_mode(b->regs[0x038C / 4]);
    fill[1] = fill_mode(b->regs[0x0390 / 4]);
    if (*topo != TOPO_TRIANGLES || !g.has_fill_modes)
        fill[0] = fill[1] = VK_POLYGON_MODE_FILL;
    else if (b->prim >= 8 && fill[0] == VK_POLYGON_MODE_LINE && fill[1] == fill[0]
             && !r->cull_enable && !(b->regs[0x0334 / 4] & 1)) {
        indices = outline(b->prim, n, s_index);     /* without the diagonals */
        *topo = TOPO_LINES;
        fill[0] = fill[1] = VK_POLYGON_MODE_FILL;
    }
    if (!plan->gather && !s_indices.list)
        for (i = 0; i < indices; i++)
            s_index[i] = b->indices[s_index[i]] - from;
    return indices;
}

/* What decides the depths a draw writes, before its pipeline key. */
typedef struct {
    int clamp;          /* ZMIN_MAX_CONTROL: depths held at the limits */
    int replace;        /* a texture stage sets the depth */
    int reciprocal;     /* drawn as 1 over the title's depth (w-buffers) */
} DrawDepth;

/* What chooses a batch's shaders beside the batch: as it is drawn now, or will be with
 * another quality. */
typedef struct {
    Nv2aVkQuality q;
    int many;                   /* several samples */
    const Zeta *zeta;           /* the depth buffer, if it has as many */
    int ahead;                  /* only to compile for */
} DrawnAs;

static DrawDepth depth_state(const Nv2aRawBatch *b, const uint32_t fill[2], const DrawnAs *as,
                             GpuDraw *d)
{
    DrawDepth z = { ((b->regs[0x1D78 / 4] >> 4) & 0xF) == 1, 0, 0 };
    uint32_t i;

    for (i = 0; i < 20; i += 5)
        if (((d->stage_program >> i) & 0x1F) == 10)
            z.replace = 1;
    if (z.replace && z.clamp)
        d->flags |= 2048;
    z.reciprocal = by_w(b->regs)
                   || (as->zeta && as->zeta->reciprocal && in_depth(b->state));
    if (!z.reciprocal)
        return z;
    d->flags |= FLAG_RECIPROCAL;
    if (by_w(b->regs)) {
        /* Fragment by fragment: what is cut at a limit, and has others as
         * corners, has other depths than a pass with another limit. */
        d->flags |= FLAG_BY_W | (z.clamp ? 0u : FLAG_RANGE);
        d->range[0] = as_float(b->regs[0x0394 / 4]);       /* SET_CLIP_MIN, _MAX */
        d->range[1] = as_float(b->regs[0x0398 / 4]);
    }
    if (b->regs[offset_on[fill[0]] / 4] & 1)
        d->offset = as_float(b->regs[0x0388 / 4]);
    if (as->zeta && !as->zeta->reciprocal)                  /* no depths to replace */
        d->flags &= ~FLAG_RECIPROCAL;
    return z;
}

/* The key's depth shaders: 1 over the depth, the exact depth or neither. */
static uint64_t depth_key(const Nv2aRawBatch *b, uint32_t topo, const uint32_t fill[2],
                          const DrawDepth *z, const DrawnAs *as, GpuDraw *d)
{
    uint32_t front = b->regs[offset_on[fill[0]] / 4] & 1;
    uint32_t back = b->regs[offset_on[fill[1]] / 4] & 1;
    uint64_t key = z->replace ? KEY_DEPTH_REPLACE : 0;

    if (as->q.exact && !g.has_exact_depth)
        say_once(21, "the card has no double or barycentrics: no exact depth", 0);
    if (z->reciprocal)
        return key | KEY_RECIPROCAL;
    /* Vulkan's depth bias is lost with the depth the fragment shader writes, so
     * batch.frag adds a polygon offset itself, in steps of a fixed-point depth:
     * not on float depths, nor when only one side is offset. With no depth buffer
     * nothing keeps the depth. */
    if (!as->q.exact || !g.has_exact_depth || !as->zeta || topo != TOPO_TRIANGLES
        || front != back || (front && depth_is_float(b->regs)))
        return key;
    if (front) {
        d->offset = as_float(b->regs[0x0388 / 4]);           /* _BIAS: units */
        d->offset_factor = as_float(b->regs[0x0384 / 4]);    /* _SCALE_FACTOR */
    }
    return key | KEY_EXACT;
}

/* The key's samples: each shaded, and alpha as coverage; and the logic op. */
static uint64_t output_key(const Nv2aRawBatch *b, uint32_t topo, int replace,
                           const DrawnAs *as, GpuDraw *d, uint64_t key)
{
    if (g.surf == &s_nothing)
        key |= KEY_NOTHING;
    if (as->many)
        key |= (uint64_t)log2_of(as->q.samples) << KEY_SAMPLES;
    if (as->many && as->q.each && !g.sh.each_frag)
        say_once(16, "the card shades no samples: MSAA", as->q.samples);
    if (as->many && as->q.each && g.sh.each_frag)
        key |= KEY_EACH;
    if (as->many && !replace && topo == TOPO_TRIANGLES && !b->state->blend_enable
        && (d->alpha_func == 0x201 || d->alpha_func == 0x203 || d->alpha_func == 0x204
            || d->alpha_func == 0x206)) {
        LONG how = as->q.alpha;

        if (how == NV2A_VK_ALPHA_TEST_AA_PIXEL) /* all of it once for a pixel */
            key &= ~KEY_EACH;
        else if (how == NV2A_VK_ALPHA_TEST_AA_SAMPLE && g.sh.each_frag)
            key |= KEY_EACH;
        else if (!(key & KEY_EACH))
            key |= KEY_CUTOUT;
        d->flags |= (uint32_t)how << 14;
    }
    if (b->regs[0x17BC / 4] & 1) {
        /* SET_LOGIC_OP's values are OpenGL's, from CLEAR (0x1500) to SET, in
         * Vulkan's order; with one there is no blending in any of them. */
        if (g.has_logic_ops)
            key |= 1ull << KEY_LOGIC | (uint64_t)(b->regs[0x17C0 / 4] & 0xF) << (KEY_LOGIC + 1);
        else
            say_once(8, "logic op ignored", b->regs[0x17C0 / 4]);
    }
    /* Nothing is written: how it would blend is no other pipeline. */
    if (key & KEY_NOTHING)
        key &= ~(0xFull << KEY_MASK);
    if (!(key >> KEY_MASK & 0xF))
        key &= ~KEYS_BLENDED;
    return key;
}

/* Room in the stream for the draw, then rendering open, counting pixels if
 * the title asks. Rendering must be open for the state, and submit() opens it
 * after its last chance to flush; so the state goes in between. */
static void draw_open(const Nv2aRawBatch *b, const Nv2aVkVertices *plan,
                      uint32_t indices, const uint32_t fill[2])
{
    VkDeviceSize need = (VkDeviceSize)indices * 4 + 4 * sizeof(GpuDraw) + 4096
        + plan->bytes + sizeof plan->header + PROGRAM_BYTES + CONSTANT_BYTES
        + (FIXED_MATRICES + FIXED_REST) * 4u + 32u;

    if (fill[0] != fill[1])
        need *= 2;
    if (g.stream_at + need > g.stream_end)
        flush();
    if (b->regs[0x17CC / 4])
        count_room();
    begin_rendering();
    if (b->regs[0x17CC / 4])
        count_begin();
    else
        count_end();
}

/* The vertices into the stream: where they start. 0: they could not be. */
static int draw_upload(const Nv2aRawBatch *b, int gpu, Nv2aVkVertices *plan, int part,
                       uint32_t *vertex)
{
    double from;

    nv2a_perf_part(NV2A_PERF_VERTICES);
    from = draw_ms();
    *vertex = stream_vertices(b, plan, gpu == 2);
    s_stats.vertex_ms += draw_ms() - from;
    nv2a_perf_part(part);
    if (*vertex == UINT32_MAX)
        return 0;
    if (gpu == 1)
        s_stats.programs++;
    return 1;
}

/* ---- fading a surface of 16 bits ---- */

/* Pictures of surfaces before a draw, a few sizes of them. */
static struct {
    Image img;
    VkImageLayout layout;
    uint32_t w, h, cls, slot;
    uint64_t last_use;
} s_before[4];
static uint64_t s_before_uses;

/* The surface's pixels in `part`, the title's, for the shaders: their slot, or
 * UINT32_MAX. */
static uint32_t surface_before(const VkRect2D *part)
{
    uint32_t w = g.surf->w * g.scale, h = g.surf->h * g.scale, i, at = 0;
    VkRect2D r = scaled_rect(part);
    VkImageCopy c = {0};

    for (i = 0; i < 4; i++) {
        if (s_before[i].img.image && s_before[i].w == w && s_before[i].h == h
            && s_before[i].cls == g.surf->cls)
            break;
        if (s_before[i].last_use < s_before[at].last_use)
            at = i;
    }
    if (i == 4) {
        if (s_before[at].img.image)
            retire(&s_before[at].img, 1, s_before[at].slot);
        memset(&s_before[at], 0, sizeof s_before[at]);
        if (!s_free_count[1]
            || !image_create(&s_before[at].img, s_classes[g.surf->cls].format,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             COLOR_BIT, w, h, 1, 1, 1, 0, "rgba"))
            return UINT32_MAX;
        s_before[at].layout = VK_IMAGE_LAYOUT_UNDEFINED;
        s_before[at].slot = s_free_slots[1][--s_free_count[1]];
        s_before[at].w = w;
        s_before[at].h = h;
        s_before[at].cls = g.surf->cls;
        write_descriptor(1, s_before[at].slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                         s_before[at].img.view, VK_NULL_HANDLE);
        i = at;
    }
    s_before[i].last_use = ++s_before_uses;
    surface_layout(g.surf, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    end_rendering();
    begin_recording();
    to_layout(&s_before[i].img, COLOR_BIT, &s_before[i].layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.srcOffset.x = c.dstOffset.x = r.offset.x;
    c.srcOffset.y = c.dstOffset.y = r.offset.y;
    c.extent.width = r.extent.width;
    c.extent.height = r.extent.height;
    c.extent.depth = 1;
    vkCmdCopyImage(g.cmd, g.surf->img.image, g.surf->layout, s_before[i].img.image,
                   s_before[i].layout, 1, &c);
    to_layout(&s_before[i].img, COLOR_BIT, &s_before[i].layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s_stats.card_copies++;
    return s_before[i].slot;
}

/* A title fades a surface of its own a little each frame. Cards round the result each
 * their own way, and one that takes the nearest level never gets the lowest ones to 0:
 * the shader blends, as the console does, from a copy. One triangle or quad, as no pixel
 * may be drawn twice from the one copy; and without dithering, whose pattern is not
 * known. */
static uint64_t fade(const Nv2aRawBatch *b, GpuDraw *d, uint64_t key, uint32_t topo,
                     const uint32_t fill[2], const VkRect2D *scissor, const DrawnAs *as)
{
    const Nv2aRenderState *r = b->state;
    uint32_t by, c = r->blend_color;

    if (!g.fades || (g.surf->cls != C_565 && g.surf->cls != C_1555) || as->many
        || !r->blend_enable || r->blend_src != 1 || r->blend_eq != 0x8006
        || r->blend_dst < 0x8001 || r->blend_dst > 0x8004 || b->index_count > 4
        || topo != TOPO_TRIANGLES || fill[0] != VK_POLYGON_MODE_FILL
        || fill[1] != VK_POLYGON_MODE_FILL || (key >> KEY_LOGIC & 1)
        || (b->regs[0x0310 / 4] & 1))
        return key;
    by = r->blend_dst >= 0x8003 ? (c >> 24) * 0x010101u : c & 0xFFFFFFu;
    if (r->blend_dst == 0x8002 || r->blend_dst == 0x8004)
        by ^= 0xFFFFFFu;
    d->fade_image = as->ahead ? 0 : surface_before(scissor);
    if (d->fade_image == UINT32_MAX) {
        d->fade_image = 0;
        return key;
    }
    d->fade_by = by | (g.surf->cls == C_565 ? 1u << 24 : 0u);
    d->flags |= FLAG_FADED;
    return key & ~KEYS_BLENDED;
}

static int draws_lines(uint32_t topo, const uint32_t fill[2])
{
    return topo == TOPO_LINES || fill[0] == VK_POLYGON_MODE_LINE || fill[1] == VK_POLYGON_MODE_LINE;
}

/* The batch's pipeline, but for how its triangles fill, and what that takes of `d`.
 * `gpu`: draw_vertices()'. */
static uint64_t draw_key(const Nv2aRawBatch *b, int gpu, uint32_t topo, const uint32_t fill[2],
                         const VkRect2D *scissor, const DrawnAs *as, GpuDraw *d)
{
    const Nv2aRenderState *r = b->state;
    DrawDepth z = depth_state(b, fill, as, d);
    uint64_t key = nv2a_vk_pipeline_key(topo, write_mask(r->color_mask), r->blend_enable != 0,
                                r->blend_src, r->blend_dst, r->blend_eq, as->zeta != NULL,
                                z.clamp, gpu, g.surf->cls,
                                topo == TOPO_TRIANGLES && (b->regs[0x17C4 / 4] & 1));

    if (gpu == 2)
        key |= KEY_FIXED;
    key |= depth_key(b, topo, fill, &z, as, d);
    key = output_key(b, topo, z.replace, as, d, key);
    key = fade(b, d, key, topo, fill, scissor, as);
    /* SET_LINE_SMOOTH_ENABLE: the part of a pixel that is covered scales its
     * alpha, as in OpenGL and in nxdk_pgraph_tests' Smoothing_control, from
     * the hardware. Not with SET_ANTI_ALIASING_CONTROL's bit 0. */
    if (draws_lines(topo, fill) && g.has_smooth_lines && (b->regs[0x0320 / 4] & 1)
        && !(b->regs[0x1D7C / 4] & 1))
        key |= KEY_SMOOTH;
    return key;
}

/* The batch as the quality asked for will draw it, for nv2a_vk_quality_look(). What is in
 * neither depth nor several samples now keeps its pixels, as choose_many() starts. */
static void next_draw(const Nv2aVkQuality *q, const Nv2aRawBatch *b, int gpu, uint32_t topo, const uint32_t fill[2],
                      const VkRect2D *scissor, GpuDraw d)
{
    DrawnAs as = { *q, 0, g.zeta, 1 };
    uint64_t key;

    if (g.zeta && as.q.samples > 1 && !g.zeta->alone
        && takes_samples(b->target, g.zeta->w, g.zeta->h)) {
        as.many = in_depth(b->state) || g.surf == &s_nothing;
        if (!as.many)
            as.zeta = NULL;
    }
    flag_samples(&d, as.many ? as.q.samples : 1);       /* not those it is drawn with now */
    key = draw_key(b, gpu, topo, fill, scissor, &as, &d);
    nv2a_vk_quality_look(key | (uint64_t)fill[0] << KEY_FILL, &d, s_program.number);
    if (fill[1] != fill[0])
        nv2a_vk_quality_look(key | (uint64_t)fill[1] << KEY_FILL, &d, s_program.number);
}

static int draw(const Nv2aRawBatch *b)
{
    const Nv2aRenderState *r = b->state;
    GpuDraw d;
    VkRect2D scissor;
    uint32_t n = b->index_count, indices, topo, i, vertex, fill[2], sides;
    static Nv2aVkVertices plan;
    DrawnAs as;
    uint64_t key;
    int gpu, part;

    if (!s_ahead)
        s_now = quality_wanted();
    if (!bind_target(b->target))
        return refused();
    choose_many(in_depth(r), 0);
    if (!scratch(n))
        return 0;
    part = nv2a_perf_part(NV2A_PERF_VERTICES);
    gpu = draw_vertices(b, &plan);
    if (gpu < 0)
        return 1;
    indices = draw_primitives(b, &plan, &topo, fill);
    nv2a_perf_part(part);
    clip_rect(b->target, b->regs, &scissor);
    s_stats.draws++;
    s_stats.vertices += n;
    if (!indices || !scissor.extent.width || !scissor.extent.height)
        return 1;
    zeta_for_batch(b);
    fill_draw(&d, b);
    if (nv2a_vk_quality_next())
        next_draw(nv2a_vk_quality_next(), b, gpu, topo, fill, &scissor, d);
    as.q = s_now;
    as.q.samples = g.samples;
    as.many = g.many;
    as.zeta = zeta_used();
    as.ahead = 0;
    key = draw_key(b, gpu, topo, fill, &scissor, &as, &d);
    draw_open(b, &plan, indices, fill);
    batch_state(b);
    s_far_end = far_limit(b, d.flags);
    if (draws_lines(topo, fill))
        vkCmdSetLineWidth(g.cmd, line_width(b));
    if (!draw_upload(b, gpu, &plan, part, &vertex))
        return 1;
    sides = fill[0] != fill[1] ? 2 : 1;             /* back faces after front ones */
    for (i = 0; i < sides; i++) {
        fill_state(b, fill[i], sides == 1 ? VK_CULL_MODE_NONE
                             : i ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
        if (!submit(&d, 0, vertex, indices, key | (uint64_t)fill[i] << KEY_FILL,
                    &scissor))
            return 1;
    }
    if (g.surf != &s_nothing) {
        surface_drawn(g.surf);
        surface_changed(g.surf);
    }
    if (g.zeta && ((r->depth_test_enable && r->depth_write) || r->stencil_enable)) {
        Nv2aVkDepth dz = depth_of(b->target, b->regs);

        zeta_drawn(g.zeta, &dz, b->target);
    }
    return 1;
}

/* NVIDIA's driver may lock the card up when a part of a multisampled image is cleared
 * (Dolphin's BUG_BROKEN_MSAA_CLEAR). A depth buffer may be larger than the surface. */
static int clear_locks_up(const VkRect2D *rect, int zeta)
{
    const uint32_t nvidia = 0x10DE;
    uint32_t w = rect->extent.width, h = rect->extent.height;

    return g.many && g.props.vendorID == nvidia
        && (w != g.surf->w || h != g.surf->h
            || (zeta && zeta_used() && (w != g.zeta->w || h != g.zeta->h)));
}

/* A clear drawn as a rectangle, after choose_many(): the colour's channels in `mask` (red is
 * 1), and what `aspect` names of the depths. 0: it could not be. */
static int clear_drawn(const Nv2aTarget *t, const VkRect2D *rect, uint32_t mask, const float *color,
                       VkImageAspectFlags aspect, const VkClearDepthStencilValue *zs)
{
    float x0 = (float)rect->offset.x, y0 = (float)rect->offset.y;
    float x1 = x0 + (float)rect->extent.width, y1 = y0 + (float)rect->extent.height;
    Nv2aVshOutput verts[4];             /* a batch's own may be waiting in these */
    uint32_t index[6], i;
    uint64_t key;
    GpuDraw d;
    int drawn, strip = s_indices.strip;
    const uint32_t *list = s_indices.list;

    if (!scratch(4))
        return 0;
    s_indices.list = NULL;
    s_indices.strip = 0;
    memcpy(verts, s_verts, sizeof verts);
    memcpy(index, s_index, sizeof index);
    memset(&d, 0, sizeof d);
    surface_state(&d, t);
    d.surface[2] = 1.0f;                /* the depth is as the image holds it */
    memset(s_verts, 0, 4 * sizeof *s_verts);
    for (i = 0; i < 4; i++) {
        s_verts[i].pos[0] = i == 1 || i == 2 ? x1 : x0;
        s_verts[i].pos[1] = i >= 2 ? y1 : y0;
        s_verts[i].pos[2] = aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? zs->depth : 0.0f;
        s_verts[i].pos[3] = 1.0f;
        if (mask)
            memcpy(s_verts[i].d0, color, 4 * sizeof *color);
    }
    for (i = 0; i < 6; i++)
        s_index[i] = i < 3 ? i : i == 3 ? 0 : i - 2;
    if (g.stream_at + 8192 > g.stream_end)
        flush();
    begin_rendering();
    count_end();
    fixed_state();
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        dyn_u32(DS_ZTEST, &g.dyn.ztest, VK_TRUE);
        dyn_u32(DS_ZWRITE, &g.dyn.zwrite, VK_TRUE);
    }
    if (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
        dyn_u32(DS_STEST, &g.dyn.stest, VK_TRUE);
        dyn_stencil_op(VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                       VK_COMPARE_OP_ALWAYS);
        dyn_u32(DS_SREF, &g.dyn.sref, zs->stencil);
    }
    key = nv2a_vk_pipeline_key(TOPO_TRIANGLES, mask, 0, 0, 0, 0, zeta_used() != NULL, 0, 0,
                               g.surf->cls, 0);
    if (mask == 0xF)
        key |= 0xFull << KEY_MASK;      /* the bit of X1R5G5B5 too */
    if (g.surf == &s_nothing)
        key |= KEY_NOTHING;
    if (nv2a_vk_quality_next()) {
        /* What is in neither depth nor several samples now keeps its pixels. */
        uint32_t samples = g.many ? nv2a_vk_quality_next()->samples : 1;
        GpuDraw next = d;

        flag_samples(&next, samples);
        nv2a_vk_quality_look(key | (uint64_t)log2_of(samples) << KEY_SAMPLES, &next,
                             s_program.number);
    }
    if (g.many)
        key |= (uint64_t)log2_of(g.samples) << KEY_SAMPLES;
    drawn = submit(&d, 4, UINT32_MAX, 6, key, rect);
    memcpy(s_verts, verts, sizeof verts);
    memcpy(s_index, index, sizeof index);
    s_indices.list = list;
    s_indices.strip = strip;
    return drawn;
}

static int clear(const Nv2aTarget *t, const Nv2aRenderState *rs, const Nv2aRawClear *c)
{
    VkClearAttachment at[2];
    VkClearRect cr;
    Nv2aVkDepth depth = depth_of(t, c->regs);
    uint32_t n = 0, color = c->flags & 0xF0, v;
    float f[4];

    (void)rs;
    if (!bind_target(t))
        return refused();
    if (g.surf == &s_nothing)
        color = 0;
    memset(&cr, 0, sizeof cr);
    cr.layerCount = 1;
    clip_rect(t, NULL, &cr.rect);
    if (c->rect_set) {
        uint32_t x0 = c->rect_h & 0xFFFF, x1 = (c->rect_h >> 16) + 1;
        uint32_t y0 = c->rect_v & 0xFFFF, y1 = (c->rect_v >> 16) + 1;

        /* Not bounded by the surface clip (nv2a_pb_exec.c clear_surface), and
         * in logical pixels like it. */
        x0 *= t->aa_sx; x1 *= t->aa_sx;
        y0 *= t->aa_sy; y1 *= t->aa_sy;
        if (x1 > g.surf->w) x1 = g.surf->w;
        if (y1 > g.surf->h) y1 = g.surf->h;
        if (x0 >= x1 || y0 >= y1)
            return 1;
        cr.rect.offset.x = (int32_t)x0;
        cr.rect.offset.y = (int32_t)y0;
        cr.rect.extent.width = x1 - x0;
        cr.rect.extent.height = y1 - y0;
    }
    if (!cr.rect.extent.width || !cr.rect.extent.height)
        return 1;

    /* The card must round as surface_fill_guest does. */
    v = pixel_out(g.surf->color, c->argb);
    pixel_floats(g.surf->color, v, f);
    memset(at, 0, sizeof at);
    if (color == 0xF0) {
        int swap = blue_first(g.surf->cls);

        at[n].aspectMask = COLOR_BIT;
        at[n].clearValue.color.float32[0] = f[swap ? 2 : 0];
        at[n].clearValue.color.float32[1] = f[1];
        at[n].clearValue.color.float32[2] = f[swap ? 0 : 2];
        at[n].clearValue.color.float32[3] = f[3];
        n++;
    }
    if (g.zeta && (c->flags & 3)) {
        at[n].aspectMask = (c->flags & 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                         | (c->flags & 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        at[n].clearValue.depthStencil.depth
            = zeta_holds(g.zeta, &depth, nv2a_vk_depth_read(&depth, c->zstencil));
        if (c->flags & 1)
            g.zeta->fresh = cr.rect.offset.x || cr.rect.offset.y
                            || cr.rect.extent.width != g.surf->w
                            || cr.rect.extent.height != g.surf->h
                          ? -1.0f : nv2a_vk_depth_read(&depth, c->zstencil);
        at[n].clearValue.depthStencil.stencil = depth.bytes == 2 ? 0 : c->zstencil & 0xFF;
        n++;
        zeta_drawn(g.zeta, &depth, t);
    }
    choose_many(g.zeta && (c->flags & 3),
                color == 0xF0 && cr.rect.extent.width == g.surf->w
                && cr.rect.extent.height == g.surf->h);
    if (n && !(clear_locks_up(&cr.rect, (c->flags & 3) != 0)
               && clear_drawn(t, &cr.rect, color == 0xF0 ? 0xFu : 0, f,
                              g.zeta && (c->flags & 3) ? at[n - 1].aspectMask : 0,
                              &at[n - 1].clearValue.depthStencil))) {
        VkClearRect larger = cr;

        larger.rect = scaled_rect(&cr.rect);
        begin_rendering();
        vkCmdClearAttachments(g.cmd, n, at, 1, &larger);
    }
    if (color == 0xF0) {
        if (tracked(g.surf) || !g.surf->by_title)
            surface_drawn(g.surf);      /* the title writes over it once it has it */
        else
            surface_fill_guest(g.surf, &cr.rect, v);
        surface_changed(g.surf);
    } else if (color) {
        /* Some channels only: drawn with the others masked. */
        uint32_t mask = (color & 0x10 ? 1u : 0u) | (color & 0x20 ? 2u : 0u)
                      | (color & 0x40 ? 4u : 0u) | (color & 0x80 ? 8u : 0u);

        choose_many(0, 0);
        if (clear_drawn(t, &cr.rect, mask, f, 0, NULL)) {
            surface_drawn(g.surf);
            surface_changed(g.surf);
        }
    }
    return 1;
}

/* ---- the flip ----------------------------------------------------------- */

static void report(void)
{
    static int on = -1;
    static Nv2aVkStats was;
    static unsigned flips;
    double n = 60.0;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_VK_STATS");
        on = e && strcmp(e, "0") != 0;
    }
    if (!on || ++flips % 60)
        return;
    fprintf(stderr, "[NV2A-VK] refused draws and clears since the start: %u\n",
            s_stats.refused);
    fprintf(stderr, "[NV2A-VK] batches not drawn since the start, vertices the card"
            " cannot transform: %u program writes constants, %u no plan, %u outside"
            " memory, %u no transform\n",
            s_stats.dropped_by[NV2A_VK_DROPPED_CONSTANTS],
            s_stats.dropped_by[NV2A_VK_DROPPED_PLAN],
            s_stats.dropped_by[NV2A_VK_DROPPED_SPAN],
            s_stats.dropped_by[NV2A_VK_DROPPED_NONE]);
    {
        unsigned over = 0, k;

        for (k = 0; k < NV2A_VK_BLIT_REASONS; k++)
            over += s_stats.blit_by[k];
        fprintf(stderr, "[NV2A-VK] 2D copies since the start: %u on the card, %u in guest"
                " memory (%u of them over drawn surfaces)\n", s_stats.blits_card,
                s_stats.blits_memory, over);
    }
    fprintf(stderr, "[NV2A-VK] a frame: %.0f draws (%.0f programs, %.0f specialized),"
            " %.0f vertices (%.0f KB, and %.0f KB of memory to the card),"
            " %.1f flushes, %.1f surfaces"
            " back (%.1f mid-frame), %.1f up, %.1f sampled (%.1f copies, %.1f rearranged),"
            " %.1f textures (%.0f KB, %.0f KB hashed), %.1f touched,"
            " %.1f reports (%.1f early);"
            " ms: vertex copy %.2f, textures %.2f, gpu wait %.2f"
            " (%.2f for an earlier frame), copying back %.2f; gpu %.2f\n",
            (s_stats.draws - was.draws) / n, (s_stats.programs - was.programs) / n,
            (s_stats.specialized_draws - was.specialized_draws) / n,
            (s_stats.vertices - was.vertices) / n,
            (double)(s_stats.vertex_bytes - was.vertex_bytes) / n / 1024.0,
            (double)(s_stats.card_bytes - was.card_bytes) / n / 1024.0,
            (s_stats.flushes - was.flushes) / n, (s_stats.readbacks - was.readbacks) / n,
            (s_stats.mid_frame - was.mid_frame) / n,
            (s_stats.surface_uploads - was.surface_uploads) / n,
            (s_stats.sampled - was.sampled) / n, (s_stats.card_copies - was.card_copies) / n,
            (s_stats.rearranged - was.rearranged) / n,
            (s_stats.texture_uploads - was.texture_uploads) / n,
            (double)(s_stats.texture_bytes - was.texture_bytes) / n / 1024.0,
            (double)(s_stats.hashed_bytes - was.hashed_bytes) / n / 1024.0,
            (s_stats.touches - was.touches) / n,
            (s_stats.reports - was.reports) / n, (s_stats.early - was.early) / n,
            (s_stats.vertex_ms - was.vertex_ms) / n,
            (s_stats.texture_ms - was.texture_ms) / n, (s_stats.wait_ms - was.wait_ms) / n,
            (s_stats.frame_wait_ms - was.frame_wait_ms) / n,
            (s_stats.readback_ms - was.readback_ms) / n, (s_stats.gpu_ms - was.gpu_ms) / n);
    {
        static const char *const names[NV2A_VK_SLOW_KINDS] = { "lock", "submit", "wait", "pipeline" };
        int k;

        fprintf(stderr, "[NV2A-VK] slow calls a frame (count, ms, kickoff pending after):");
        for (k = 0; k < NV2A_VK_SLOW_KINDS; k++)
            fprintf(stderr, " %s %.1f %.2f %.1f%s", names[k], (s_stats.slow[k] - was.slow[k]) / n,
                    (s_stats.slow_ms[k] - was.slow_ms[k]) / n,
                    (s_stats.slow_kicked[k] - was.slow_kicked[k]) / n,
                    k + 1 < NV2A_VK_SLOW_KINDS ? "," : "");
        fprintf(stderr, "; rhythm %.1f by age, %.1f by draws, capped in %.0f%% of frames\n",
                (s_stats.rhythm_age - was.rhythm_age) / n,
                (s_stats.rhythm_draws - was.rhythm_draws) / n,
                100.0 * (s_stats.rhythm_capped - was.rhythm_capped) / n);
    }
    was = s_stats;
}

/* Records a copy of the picture to show for the window's swap chain
 * (nv2a_vk_present.h), from the surface it was drawn in or else from guest
 * memory. -1: not this time, or there is no window. */
static int picture_copy(uint32_t va, uint32_t pitch, uint32_t aa_sy, uint32_t *scale)
{
    uint32_t rows = 480 * aa_sy, i, w, h, cls = C_8888;
    VkDeviceSize at = 0;
    VkBufferImageCopy up = {0};
    VkImageCopy c = {0};
    VkImage image;
    Surface *s = NULL;
    int picture;

    if (!va)
        return -1;
    for (i = 0; i < s_surface_top; i++) {
        Surface *q = &s_surfaces[i];

        if (q->used && q->valid && !q->swizzled && q->va == va && q->pitch == pitch
            && pitch == q->w * q->bpp && q->cls <= C_1555 && (!s || q->dirty))
            s = q;
    }
    if (s) {
        if (!s->dirty)                  /* another may be newer */
            store_range(va, s->bytes, s, NV2A_VK_BACK_SHOW);
        surface_refresh(s);             /* with what the title wrote over it */
        if (!nv2a_vk_present_on())
            return -1;
        w = (s->drawn_w ? s->drawn_w : s->w) * g.scale;     /* not the pitch's padding */
        h = (s->h < rows ? s->h : rows) * g.scale;
        cls = s->cls;
        *scale = g.scale;
    } else {
        uint8_t *px;

        /* As the window reads it (fb_present.c): 640 wide, 1280 with AA. */
        if (pitch != 640 * 2 && pitch != 640 * 4 && pitch != 640 * 8)
            return -1;
        if (!guest_span_ok(va, (uint64_t)pitch * rows))
            return -1;
        if (pitch == 640 * 2)
            cls = C_565;
        w = pitch / s_classes[cls].bytes;
        h = rows;
        store_range(va, (uint64_t)pitch * rows, NULL, NV2A_VK_BACK_SHOW);
        if (!nv2a_vk_present_on())
            return -1;
        begin_recording();
        px = stream((VkDeviceSize)pitch * rows, 16, &at);
        if (!px)
            return -1;
        memcpy(px, guest(va), (size_t)pitch * rows);
    }
    picture = nv2a_vk_present_take(s_classes[cls].format, w, h, &image);
    if (picture < 0)
        return -1;
    InterlockedExchange(&s_picture, (LONG)(*scale << 28 | w / *scale << 14 | h / *scale));
    end_rendering();
    begin_recording();
    if (s)
        surface_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    image_barrier(g.cmd, image, COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, TRANSFER, 0,
                  TRANSFER, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    c.srcSubresource.aspectMask = COLOR_BIT;
    c.srcSubresource.layerCount = 1;
    c.dstSubresource = up.imageSubresource = c.srcSubresource;
    c.extent.width = w;
    c.extent.height = h;
    c.extent.depth = 1;
    up.bufferOffset = at;
    up.imageExtent = c.extent;
    if (s)
        vkCmdCopyImage(g.cmd, s->img.image, s->layout, image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    else
        vkCmdCopyBufferToImage(g.cmd, g.stream, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               1, &up);
    image_barrier(g.cmd, image, COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, TRANSFER,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, TRANSFER, VK_ACCESS_2_TRANSFER_READ_BIT);
    return picture;
}

/* A flip to the window, once the swap chain is there; never to guest memory
 * for the host's window. With copy-back always, guest memory has it too. */
static void present_picture(const Nv2aPresent *p)
{
    uint32_t scale = 1;
    int picture = picture_copy(p->va, p->pitch, p->aa_sy, &scale);

    if (g.mode == NV2A_VK_COPYBACK_ALWAYS) {
        store_range(0, 0x100000000ull, NULL, NV2A_VK_BACK_SHOW);
        flush();
    } else {
        if (g.recording)
            submit_frame();
        frame_end();
    }
    if (picture >= 0 && g.lost)
        nv2a_vk_present_drop(picture);
    else if (picture >= 0)
        nv2a_vk_present_show(picture, g.submits, 480 * p->aa_sy * scale,
                             nv2a_perf_frame_open());
}

/* What was drawn where no page can be guarded. */
static void store_untracked(void)
{
    uint32_t i;

    for (i = 0; i < s_surface_top; i++)
        if (s_surfaces[i].dirty && !tracked(&s_surfaces[i])) {
            say_once(10, "a surface outside the contiguous window is copied back at each"
                     " flip", s_surfaces[i].va);
            store_range(s_surfaces[i].va, s_surfaces[i].bytes, NULL, NV2A_VK_BACK_SHOW);
        }
}

/* Everything drawn is put into memory and drawn anew at another size, or with
 * other samples; depths are lost until the next clear. */
static void rescale(uint32_t scale, uint32_t samples)
{
    uint32_t i;

    begin_recording();
    for (i = 0; i < s_surface_top; i++)
        if (s_surfaces[i].used)
            surface_drop(&s_surfaces[i]);
    for (i = 0; i < MAX_ZETAS; i++)
        if (s_zetas[i].used) {
            retire(&s_zetas[i].img, 0, 0);
            if (s_zetas[i].one.image)
                retire(&s_zetas[i].one, 0, 0);
            memset(&s_zetas[i], 0, sizeof s_zetas[i]);
        }
    for (i = 0; i < TEX_BUCKETS; i++) {
        Texture *t;

        for (t = s_tex[i]; t; t = t->next)
            if (t->drawn && t->img.image) {
                texture_release(t);
                memset(&t->img, 0, sizeof t->img);
                t->hash = 0;
            }
    }
    g.surf = g.bound_surf = NULL;
    g.zeta = g.bound_zeta = NULL;
    g.last_valid = 0;
    g.scale = scale;
    g.samples = samples;
}

void nv2a_vk_scale(int scale)
{
    if (scale >= NV2A_VK_SCALE_FIT && scale <= NV2A_VK_SCALES)
        InterlockedExchange(&s_scale, scale);
}

/* Once a flip. Another scale draws everything anew: not while a window is being
 * dragged to its size. */
#define SETTLED 30u
static uint32_t scale_wanted(void)
{
    static uint32_t seen, flips;
    uint32_t scale = (uint32_t)s_scale;

    if (scale != NV2A_VK_SCALE_FIT)
        return scale;
    scale = (uint32_t)nv2a_vk_present_scale();
    flips = scale == seen ? flips + 1 : 0;
    seen = scale;
    return flips >= SETTLED ? scale : g.scale;
}

int nv2a_vk_scale_is(void) { return (int)s_scale; }

void nv2a_vk_samples(int n)
{
    if (n >= 1 && n <= NV2A_VK_SAMPLES && !(n & (n - 1)))
        InterlockedExchange(&s_samples, n);
}

int nv2a_vk_samples_is(void) { return (int)s_samples; }

void nv2a_vk_shade_samples(int on) { InterlockedExchange(&s_shade_samples, on != 0); }
int nv2a_vk_shade_samples_is(void) { return (int)s_shade_samples; }

/* As asked for, or what the card has below that. */
static uint32_t samples_wanted(void)
{
    uint32_t n = (uint32_t)s_samples;

    while (n > 1 && !samples_can(n))
        n /= 2;
    if (n != (uint32_t)s_samples)
        say_once(15, "the card has fewer samples", n);
    return n;
}

static Nv2aVkQuality quality_wanted(void)
{
    Nv2aVkQuality q;

    q.samples = samples_wanted();
    q.each = s_shade_samples;
    q.alpha = s_alpha_test_aa;
    q.exact = s_exact_depth;
    return q;
}

int nv2a_vk_quality_drawn(void)
{
    Nv2aVkQuality want = quality_wanted();

    return nv2a_vk_quality_same(&want, &s_now);
}

void nv2a_vk_alpha_test_aa(Nv2aVkAlphaTestAa how)
{
    if ((int)how >= 0 && how < NV2A_VK_ALPHA_TEST_AA_MODES)
        InterlockedExchange(&s_alpha_test_aa, how);
}

Nv2aVkAlphaTestAa nv2a_vk_alpha_test_aa_is(void) { return (Nv2aVkAlphaTestAa)s_alpha_test_aa; }

void nv2a_vk_anisotropy(int most)
{
    if (most >= 1 && most <= NV2A_VK_ANISOTROPY && !(most & (most - 1)))
        InterlockedExchange(&s_aniso, most);
}

int nv2a_vk_anisotropy_is(void) { return (int)s_aniso; }

void nv2a_vk_exact_depth(int on) { InterlockedExchange(&s_exact_depth, on != 0); }

int nv2a_vk_exact_depth_is(void) { return (int)s_exact_depth; }

int nv2a_vk_exact_depth_can(void) { return g.has_exact_depth; }

void nv2a_vk_sharp_2d(int on) { InterlockedExchange(&s_sharp_2d, on != 0); }

int nv2a_vk_sharp_2d_is(void) { return (int)s_sharp_2d; }

const char *nv2a_vk_card(void) { return g.props.deviceName; }

uint32_t nv2a_vk_picture(uint32_t *w, uint32_t *h)
{
    uint32_t v = (uint32_t)s_picture;

    *w = v >> 14 & 0x3FFF;
    *h = v & 0x3FFF;
    return v >> 28;
}

void nv2a_vk_aspect(Nv2aVkAspect aspect)
{
    if ((unsigned)aspect < NV2A_VK_ASPECTS)
        InterlockedExchange(&s_aspect, (LONG)aspect);
}

Nv2aVkAspect nv2a_vk_aspect_is(void) { return (Nv2aVkAspect)s_aspect; }

static void present(const Nv2aPresent *p)
{
    uint32_t scale, samples;

    freed_surfaces();
    if (g.mode == NV2A_VK_COPYBACK_TOUCH)
        store_untracked();
    present_picture(p);
    g.surf = NULL;                      /* look at guest memory again */
    g.frame++;
    textures_trim();
    scale = scale_wanted();
    if (s_ahead) {
        Nv2aVkQuality want = quality_wanted();

        nv2a_vk_quality_follow(&want, &s_now);
    }
    samples = s_ahead ? s_now.samples : samples_wanted();
    if ((g.scale != scale || g.samples != samples) && !g.lost)
        rescale(scale, samples);
    report();
}

/* ---- the title looks (RECOMP_NV2A_VK_COPYBACK=touch) -------------------- */

/* Who touched which surface, said once each with RECOMP_NV2A_VK_STATS. */
static void touch_list(const GuestTouch *t)
{
    static struct { uintptr_t code; uint32_t va, w, h; int write; } seen[256];
    static uint32_t n;
    const char *e = getenv("RECOMP_NV2A_VK_STATS");
    const Surface *s = NULL;
    char name[128];
    uint32_t i;

    if (!e || strcmp(e, "0") == 0)
        return;
    for (i = 0; i < s_surface_top; i++)          /* the one it is in, or beside */
        if (s_surfaces[i].guard != GUEST_OPEN
            && overlaps(&s_surfaces[i], t->va & ~0xFFFu, t->bytes + 0x1000u)
            && (!s || overlaps(&s_surfaces[i], t->va, t->bytes)))
            s = &s_surfaces[i];
    if (!s)
        return;
    for (i = 0; i < n; i++)
        if (seen[i].code == t->code && seen[i].va == s->va && seen[i].w == s->w
            && seen[i].h == s->h && seen[i].write == t->write)
            return;
    if (n == sizeof seen / sizeof seen[0])
        return;
    seen[n].code = t->code;
    seen[n].va = s->va;
    seen[n].w = s->w;
    seen[n].h = s->h;
    seen[n++].write = t->write;
    guest_guard_name(t->code, name, sizeof name);
    fprintf(stderr, "[NV2A-VK] the title %s 0x%08X, %s the surface 0x%08X (%ux%u, %u bytes a"
            " pixel%s): %s\n", t->write ? "writes" : "reads", t->va,
            overlaps(s, t->va, t->bytes) ? "in" : "beside", s->va, s->w, s->h, s->bpp,
            s->dirty ? "" : ", not drawn since", name);
}

static void touched(const GuestTouch *t)
{
    freed_surfaces();
    touch_list(t);
    s_stats.touches++;
    if (t->bytes == GUEST_WINDOW_SIZE) {        /* opened unasked: nothing is known */
        uint32_t i;
        for (i = 0; i < s_surface_top; i++)
            s_surfaces[i].seen = 0;
    }
    /* The title uses drawn pixels mid-frame and may write textures from them,
     * which are not guarded: each is compared again at its next use. */
    InterlockedIncrement(&s_textures_written);
    pages_open(t->va, t->bytes, t->write);
}

static int vk_touched(const GuestTouch *t);

/* The mode as asked for: what is guarded, and what is known of it. */
static void mode_settle(void)
{
    uint32_t i;

    if (g.copyback == NV2A_VK_COPYBACK_TOUCH && !g.window) {
        g.window = guest_guard_start(vk_touched);
        if (!g.window) {
            fprintf(stderr, "[NV2A-VK] pages cannot be guarded here: copy-back always\n");
            g.copyback = NV2A_VK_COPYBACK_ALWAYS;
        }
    }
    g.mode = g.copyback;
    for (i = 0; i < s_surface_top; i++)
        if (g.mode != NV2A_VK_COPYBACK_TOUCH)
            surface_guard(&s_surfaces[i], GUEST_OPEN);
        else if (s_surfaces[i].dirty)
            surface_watch(&s_surfaces[i]);
}

/* From the executor: in, and out. */
static void enter(void)
{
    guest_guard_own();
    g.busy = 1;
    g.part = nv2a_perf_part(NV2A_PERF_DRAWS);
    if (g.mode != g.copyback)
        mode_settle();
}

static void leave(void)
{
    nv2a_perf_part(g.part);
    g.busy = 0;
}

static int vk_touched(const GuestTouch *t)
{
    if (g.busy) {
        /* Our own code, in spite of guest(), or the executor for us: no place
         * to copy back. The pages are opened, and looked at again. */
        uint32_t i;
        for (i = 0; i < s_surface_top; i++)
            if (overlaps(&s_surfaces[i], t->va & ~0xFFFu, 0x1000u))
                surface_guard(&s_surfaces[i], GUEST_OPEN);
        return 0;
    }
    enter();
    touched(t);
    leave();
    return 1;
}

/* Submits on a rhythm (docs/technical/nv2a-vulkan-submits.md, part 1): what
 * is recorded goes to the card once it is RECOMP_NV2A_SUBMIT_AGE_US old or
 * holds RECOMP_NV2A_SUBMIT_DRAWS draws, so the card starts early and an
 * answer waits at most about that long. The age unset: 2000 us; the draws
 * unset: off; 0: off. Until slots are pooled it never waits for the card: it
 * stops for the frame once RHYTHM_SLOTS of its submissions are used, leaving
 * the rest for reports. */
#define RHYTHM_SLOTS (FRAME_SUBMITS - 4u)
#define SUBMIT_AGE_US_DEFAULT 2000
static uint64_t s_submit_age_ns;
static uint32_t s_submit_draws;

static int rhythm_due(void)
{
    if (!g.recording || g.lost)
        return 0;
    if (s_submit_draws && g.recorded_draws >= s_submit_draws)
        return 2;
    if (s_submit_age_ns && xbox_HostNowNs() - g.recorded_ns >= s_submit_age_ns)
        return 1;
    return 0;
}

/* Inside enter() and leave(). */
static void rhythm(void)
{
    int due = rhythm_due();

    if (!due)
        return;
    if (g.f->used + 1 >= RHYTHM_SLOTS) {
        if (!g.rhythm_capped) {
            g.rhythm_capped = 1;
            s_stats.rhythm_capped++;
        }
        return;
    }
    submit_commands(0);
    if (due == 2)
        s_stats.rhythm_draws++;
    else
        s_stats.rhythm_age++;
}

static void vk_poll(void)
{
    if (g.rhythm_capped || !rhythm_due())
        return;
    enter();
    rhythm();
    leave();
}

static void vk_draw(const Nv2aRawBatch *b)
{
    int drawn;

    enter();
    drawn = draw(b);
    if (drawn && g.recording) {
        g.recorded_draws++;
        if (!g.rhythm_capped)
            rhythm();
    }
    leave();
}

static void vk_clear(const Nv2aTarget *t, const Nv2aRenderState *rs, const Nv2aRawClear *c)
{
    enter();
    clear(t, rs, c);
    leave();
}

const char *nv2a_vk_blit_name(unsigned reason)
{
    static const char *const names[NV2A_VK_BLIT_REASONS] = {
        "not whole rows of one pitch", "the source is not one newer surface's rows",
        "the title wrote the source's surface", "overlapping, or a destination of another shape",
        "a depth buffer under it", "no record for the destination" };

    return reason < NV2A_VK_BLIT_REASONS ? names[reason] : "?";
}

/* A 2D copy over drawn surfaces that goes through guest memory: counted, and
 * the first of each reason said with its shapes. */
static void blit_through_memory(const Nv2aBlit *b, unsigned why, const Surface *s)
{
    static unsigned said;

    s_stats.blit_by[why]++;
    if (said & 1u << why)
        return;
    said |= 1u << why;
    fprintf(stderr, "[NV2A-VK] 2D copy through guest memory: %s (%08X pitch %u, %u bytes"
            " x %u rows, to %08X pitch %u", nv2a_vk_blit_name(why), b->src, b->spitch,
            b->row, b->h, b->dst, b->dpitch);
    if (s)
        fprintf(stderr, "; newest surface over the source %08X %ux%u pitch %u, %u bytes%s",
                s->va, s->w, s->h, s->pitch, s->bpp, s->swizzled ? ", swizzled" : "");
    fprintf(stderr, ")\n");
}

/* A depth buffer under [va, va + bytes). */
static int zeta_under(uint32_t va, uint64_t bytes)
{
    uint32_t n;

    for (n = 0; n < MAX_ZETAS; n++)
        if (s_zetas[n].used && s_zetas[n].va < va + bytes
            && s_zetas[n].va + zeta_bytes(&s_zetas[n]) > va)
            return 1;
    return 0;
}

/* A 2D copy on the card, with no wait, where the source's newest pixels are
 * whole rows of one surface the card holds: the destination becomes a surface
 * of the same shape, newer than guest memory (created if it has no record),
 * as if drawn. Else 0, and why in *why (NV2A_VK_BLIT_REASONS: nothing drawn
 * under either, guest memory is the picture). */
static int blit_on_card(const Nv2aBlit *b, uint64_t sbytes, uint64_t dbytes, unsigned *why)
{
    Surface *list[MAX_SURFACES], *under[MAX_SURFACES], *s, *d = NULL;
    uint32_t ns, nd, i, serial;
    VkImageCopy c = {0};

    *why = NV2A_VK_BLIT_REASONS;
    ns = owners(b->src, sbytes, NULL, list);
    nd = owners(b->dst, dbytes, NULL, under);
    if ((!ns && !nd) || g.textures_via_ram)
        return 0;
    s = ns ? list[ns - 1] : NULL;       /* the newest over the source */
    if (b->spitch != b->dpitch || b->row != b->spitch)
        return *why = NV2A_VK_BLIT_ROWS, 0;
    if (!s || s->swizzled || s->pitch != b->spitch || b->src < s->va
        || b->src + sbytes > (uint64_t)s->va + s->bytes || (b->src - s->va) % s->pitch
        || s->w * s->bpp != s->pitch)
        return *why = NV2A_VK_BLIT_SOURCE, 0;
    if (b->dst < b->src + sbytes && b->src < b->dst + dbytes)
        return *why = NV2A_VK_BLIT_TARGET, 0;
    if (zeta_under(b->src, sbytes) || zeta_under(b->dst, dbytes))
        return *why = NV2A_VK_BLIT_DEPTH, 0;
    if (!unchanged(s))
        return *why = NV2A_VK_BLIT_WRITTEN, 0;
    for (i = 0; i < s_surface_top; i++) {
        Surface *k = &s_surfaces[i];

        if (!k->used || k->va != b->dst)
            continue;
        if (k->swizzled || k->cls != s->cls || k->pitch != s->pitch || k->h != b->h)
            return *why = NV2A_VK_BLIT_TARGET, 0;
        d = k;
    }
    if (!d) {
        serial = s->serial;
        d = surface_new(b->dst, s->pitch, s->color, 0, s->w, b->h);
        if (!d)
            return *why = NV2A_VK_BLIT_RECORD, 0;
        if (!s->used || s->serial != serial)    /* evicted for it: in memory now */
            return *why = NV2A_VK_BLIT_RECORD, 0;
    }
    end_rendering();
    begin_recording();
    surface_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    d->newest = IN_ONE;                 /* all of it is replaced */
    surface_layout(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.srcOffset.y = (int32_t)((b->src - s->va) / s->pitch * g.scale);
    c.extent.width = s->w * g.scale;
    c.extent.height = b->h * g.scale;
    c.extent.depth = 1;
    vkCmdCopyImage(g.cmd, s->img.image, s->layout, d->img.image, d->layout, 1, &c);
    /* Guest memory is as it was: what the title writes there from now on is
     * told by the shadow, as for a surface drawn into. */
    memcpy(d->shadow, guest(d->va), d->bytes);
    d->valid = 1;
    d->seen = 0;
    d->checked = g.frame;
    d->copy_of = 0;
    d->last_use = s->last_use = g.frame;
    d->color = s->color;
    d->drawn_w = s->drawn_w;
    surface_drawn(d);
    surface_changed(d);
    memory_changed(b->dst, (uint32_t)dbytes, d);
    s_stats.blits_card++;
    return 1;
}

/* A 2D copy: on the card where it can be (blit_on_card), else in guest memory
 * as xemu does it: what was drawn under either rectangle is copied back first,
 * and afterwards memory is the newest picture there, over colour surfaces and
 * depth buffers alike. */
static int blit(const Nv2aBlit *b)
{
    uint64_t sbytes = (uint64_t)(b->h - 1) * b->spitch + b->row;
    uint64_t dbytes = (uint64_t)(b->h - 1) * b->dpitch + b->row;
    Surface *list[MAX_SURFACES];
    uint8_t *s, *d;
    uint32_t y, n;
    unsigned why;

    if (!b->h || !b->row || !guest_span_ok(b->src, sbytes) || !guest_writable(b->dst, dbytes))
        return 0;
    if (blit_on_card(b, sbytes, dbytes, &why))
        return 1;
    s_stats.blits_memory++;
    if (why < NV2A_VK_BLIT_REASONS) {
        n = owners(b->src, sbytes, NULL, list);
        blit_through_memory(b, why, n ? list[n - 1] : NULL);
    }
    if (g.mode == NV2A_VK_COPYBACK_TOUCH) {
        pages_open(b->src, sbytes, 0);
        pages_open(b->dst, dbytes, 1);
    } else {
        s_stats.mid_frame += store_range(b->src, sbytes, NULL, NV2A_VK_BACK_BLIT);
        s_stats.mid_frame += store_range(b->dst, dbytes, NULL, NV2A_VK_BACK_BLIT);
    }
    s = guest(b->src);
    d = guest(b->dst);
    if (d > s)                          /* overlapping: each row read before written */
        for (y = b->h; y-- > 0; )
            memmove(d + (size_t)y * b->dpitch, s + (size_t)y * b->spitch, b->row);
    else
        for (y = 0; y < b->h; y++)
            memmove(d + (size_t)y * b->dpitch, s + (size_t)y * b->spitch, b->row);
    memory_changed(b->dst, (uint32_t)dbytes, NULL);
    for (n = 0; n < MAX_ZETAS; n++) {
        Zeta *z = &s_zetas[n];
        uint64_t zbytes = (uint64_t)(z->pitch ? z->pitch : z->w * z->format.bytes) * z->h;

        if (z->used && z->va < b->dst + dbytes && z->va + zbytes > b->dst)
            z->copied_over = ++g.drawn;
    }
    return 1;
}

static void vk_blit(const Nv2aBlit *b)
{
    static int said;
    int done;

    enter();
    done = blit(b);
    leave();
    if (!done && said++ < 4)
        fprintf(stderr, "[NV2A-VK] 2D copy not done: %u rows of %u bytes, %08X to %08X:"
                " source outside guest memory or destination not writable\n",
                b->h, b->row, b->src, b->dst);
}

static void vk_report_clear(void)
{
    enter();
    count_end();
    answer_push(ANSWER_CLEAR, NULL);
    leave();
}

static int vk_report(const Nv2aReport *r)
{
    int taken;

    enter();
    count_end();
    taken = guest_writable(r->va, 16) && answer_push(ANSWER_REPORT, r);
    leave();
    return taken;
}

/* The title may be waiting for what has not been submitted. */
static void vk_idle(void)
{
    enter();
    if (g.answer_at > g.submits) {
        if (g.f->used + 1 < FRAME_SUBMITS) {
            submit_commands(0);
            s_stats.early++;
        } else {
            flush();
        }
    }
    leave();
}

static void vk_present(const Nv2aPresent *p)
{
    enter();
    present(p);
    leave();
}

void nv2a_vk_store(void)
{
    enter();
    store_range(0, 0x100000000ull, NULL, NV2A_VK_BACK_STORE);
    leave();
}

static void vk_sync(uint32_t va, uint64_t bytes)
{
    enter();
    store_range(va, bytes, NULL, NV2A_VK_BACK_STORE);
    leave();
}

uint32_t nv2a_vk_peek(uint32_t va, uint32_t bytes, uint8_t *out)
{
    uint32_t n;

    enter();
    n = overlay(va, bytes, out);
    leave();
    return n;
}

uint8_t *nv2a_vk_read_scaled(uint32_t va, uint32_t *w, uint32_t *h, uint32_t *bytes,
                             uint32_t *scale)
{
    Surface *s = NULL;
    VkBufferImageCopy c = {0};
    VkDeviceSize size;
    uint8_t *out = NULL;
    uint32_t i;

    enter();
    for (i = 0; i < s_surface_top; i++)          /* the newest picture at va */
        if (s_surfaces[i].used && s_surfaces[i].valid && s_surfaces[i].va == va
            && (!s || s_surfaces[i].drawn > s->drawn))
            s = &s_surfaces[i];
    size = s ? (VkDeviceSize)s->w * g.scale * s->h * g.scale * s->bpp : 0;
    if (s && !g.lost && readback_room(size) && (out = (uint8_t *)malloc((size_t)size))) {
        end_rendering();
        begin_recording();
        surface_resolve(s);
        to_layout(&s->img, COLOR_BIT, &s->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        c.imageSubresource.aspectMask = COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = s->w * g.scale;
        c.imageExtent.height = s->h * g.scale;
        c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(g.cmd, s->img.image, s->layout, g.back, 1, &c);
        back_wait();
        memcpy(out, g.back_map, (size_t)size);
        *w = s->w * g.scale;
        *h = s->h * g.scale;
        *bytes = s->bpp;
        *scale = g.scale;
    }
    leave();
    return out;
}

void nv2a_vk_wait(void)
{
    flush();
    nv2a_vk_present_wait();
    nv2a_vk_present_lock(1);
    vkDeviceWaitIdle(g.dev);
    nv2a_vk_present_unlock(1);
    frames_wait();
    answers_wait(0);
}

/* ---- bring-up ----------------------------------------------------------- */

static int has_extension(VkPhysicalDevice phys, const char *name)
{
    VkExtensionProperties *list;
    uint32_t n = 0, i;
    int found = 0;

    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL);
    list = (VkExtensionProperties *)calloc(n + 1, sizeof *list);
    if (!list)
        return 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, list);
    for (i = 0; i < n; i++)
        found |= strcmp(list[i].extensionName, name) == 0;
    free(list);
    return found;
}

static int create_instance(void)
{
    static const char *const layer = "VK_LAYER_KHRONOS_validation";
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    const char *e = getenv("RECOMP_NV2A_VK_VALIDATE");

    app.apiVersion = VK_API_VERSION_1_3;
    ci.pApplicationInfo = &app;
    ci.ppEnabledExtensionNames = nv2a_vk_present_instance_extensions(&ci.enabledExtensionCount);
    if (e && strcmp(e, "0") != 0) {     /* the layer logs to stdout by itself */
        ci.enabledLayerCount = 1;
        ci.ppEnabledLayerNames = &layer;
    }
    if (vkCreateInstance(&ci, NULL, &g.instance) == VK_SUCCESS)
        return 1;
    if (!ci.enabledLayerCount)
        return 0;
    fprintf(stderr, "[NV2A-VK] no validation layer on this host\n");
    ci.enabledLayerCount = 0;
    return vkCreateInstance(&ci, NULL, &g.instance) == VK_SUCCESS;
}

typedef struct {
    VkPhysicalDeviceFeatures2 f;
    VkPhysicalDeviceVulkan12Features v12;
    VkPhysicalDeviceVulkan13Features v13;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border;
    VkPhysicalDeviceLineRasterizationFeaturesEXT lines;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT parts;
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT blend;
} Features;

typedef struct { int border, smooth_lines, parts, stencil_export, exact; } Extras;

static void features_chain(Features *x)
{
    memset(x, 0, sizeof *x);
    x->f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    x->v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    x->v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    x->border.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
    x->lines.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT;
    x->parts.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
    x->bary.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR;
    x->blend.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT;
    x->f.pNext = &x->v12;
    x->v12.pNext = &x->v13;
}

/* What the shaders and the recording here need; 0 if one is missing. */
static int usable(VkPhysicalDevice phys, Features *want, Extras *extra)
{
    Features have;
    VkPhysicalDeviceProperties p;

    vkGetPhysicalDeviceProperties(phys, &p);
    if (p.apiVersion < VK_API_VERSION_1_3
        || !has_extension(phys, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME))
        return 0;
    features_chain(&have);
    extra->border = has_extension(phys, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    extra->smooth_lines = has_extension(phys, VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
    if (extra->border)
        have.v13.pNext = &have.border;
    if (extra->smooth_lines) {
        have.lines.pNext = have.v13.pNext;
        have.v13.pNext = &have.lines;
    }
    extra->stencil_export = has_extension(phys, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    extra->parts = has_extension(phys, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)
                && has_extension(phys, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    if (extra->parts) {
        have.parts.pNext = have.v13.pNext;
        have.v13.pNext = &have.parts;
    }
    extra->exact = has_extension(phys, VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    if (extra->exact) {
        have.bary.pNext = have.v13.pNext;
        have.v13.pNext = &have.bary;
    }
    have.blend.pNext = have.v13.pNext;
    have.v13.pNext = &have.blend;
    vkGetPhysicalDeviceFeatures2(phys, &have.f);
    extra->exact = extra->exact && have.bary.fragmentShaderBarycentric
                 && have.f.features.shaderFloat64;
    extra->parts = extra->parts && have.parts.graphicsPipelineLibrary;
    extra->border = extra->border && have.border.customBorderColors
                  && have.border.customBorderColorWithoutFormat;
    extra->smooth_lines = extra->smooth_lines && have.lines.smoothLines;
    if (!have.v12.runtimeDescriptorArray || !have.v12.descriptorBindingPartiallyBound
        || !have.v12.descriptorBindingSampledImageUpdateAfterBind
        || !have.v12.timelineSemaphore
        || !have.v13.dynamicRendering || !have.v13.synchronization2
        || !have.v13.shaderDemoteToHelperInvocation
        || !have.blend.extendedDynamicState3ColorBlendEnable
        || !have.blend.extendedDynamicState3ColorBlendEquation
        || !have.blend.extendedDynamicState3ColorWriteMask
        || !have.f.features.shaderSampledImageArrayDynamicIndexing
        || !have.f.features.textureCompressionBC)
        return 0;
    features_chain(want);
    want->v12.runtimeDescriptorArray = VK_TRUE;
    want->v12.descriptorBindingPartiallyBound = VK_TRUE;
    want->v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    want->v12.descriptorIndexing = have.v12.descriptorIndexing;
    want->v12.timelineSemaphore = VK_TRUE;
    want->v13.dynamicRendering = VK_TRUE;
    want->v13.synchronization2 = VK_TRUE;
    want->v13.shaderDemoteToHelperInvocation = VK_TRUE;
    want->f.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
    want->f.features.textureCompressionBC = VK_TRUE;
    want->f.features.samplerAnisotropy = have.f.features.samplerAnisotropy;
    want->f.features.sampleRateShading = have.f.features.sampleRateShading;
    want->f.features.depthClamp = have.f.features.depthClamp;
    want->f.features.fillModeNonSolid = have.f.features.fillModeNonSolid;
    want->f.features.logicOp = have.f.features.logicOp;
    want->f.features.wideLines = have.f.features.wideLines;
    want->f.features.largePoints = have.f.features.largePoints;
    want->f.features.pipelineStatisticsQuery = have.f.features.pipelineStatisticsQuery;
    want->f.features.occlusionQueryPrecise = have.f.features.occlusionQueryPrecise;
    if (extra->border) {
        want->border.customBorderColors = VK_TRUE;
        want->border.customBorderColorWithoutFormat = VK_TRUE;
        want->v13.pNext = &want->border;
    }
    if (extra->smooth_lines) {
        want->lines.smoothLines = VK_TRUE;
        want->lines.pNext = want->v13.pNext;
        want->v13.pNext = &want->lines;
    }
    if (extra->parts) {
        want->parts.graphicsPipelineLibrary = VK_TRUE;
        want->parts.pNext = want->v13.pNext;
        want->v13.pNext = &want->parts;
    }
    if (extra->exact) {
        want->f.features.shaderFloat64 = VK_TRUE;
        want->bary.fragmentShaderBarycentric = VK_TRUE;
        want->bary.pNext = want->v13.pNext;
        want->v13.pNext = &want->bary;
    }
    want->blend.extendedDynamicState3ColorBlendEnable = VK_TRUE;
    want->blend.extendedDynamicState3ColorBlendEquation = VK_TRUE;
    want->blend.extendedDynamicState3ColorWriteMask = VK_TRUE;
    want->blend.pNext = want->v13.pNext;
    want->v13.pNext = &want->blend;
    return 1;
}

static int create_device(void)
{
    const char *parts;
    VkPhysicalDevice list[16];
    VkQueueFamilyProperties fam[32];
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo ci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    const char *ext[13];
    const char *const *more;
    uint32_t exts = 0, queues = 1;
    float one[2] = { 1.0f, 1.0f };
    Features want, chosen;
    uint32_t n = 16, i, k, q;
    Extras extra = { 0, 0, 0, 0, 0 };
    int best = -1;

    if (vkEnumeratePhysicalDevices(g.instance, &n, list) < 0)
        return 0;
    memset(&chosen, 0, sizeof chosen);
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        int score;

        if (!usable(list[i], &want, &extra))
            continue;
        more = nv2a_vk_present_device_extensions(&q);
        for (k = 0; k < q && has_extension(list[i], more[k]); k++)
            ;
        if (k < q)
            continue;
        vkGetPhysicalDeviceProperties(list[i], &p);
        score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2
              : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
        q = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(list[i], &q, fam);
        for (k = 0; k < q; k++)
            if ((fam[k].queueFlags & VK_QUEUE_GRAPHICS_BIT)
                && nv2a_vk_present_can(g.instance, list[i], k))
                break;
        if (k == q || score <= best)
            continue;
        best = score;
        g.phys = list[i];
        g.family = k;
        g.props = p;
    }
    if (best < 0 || !usable(g.phys, &chosen, &extra))
        return 0;
    vkGetPhysicalDeviceMemoryProperties(g.phys, &g.mem);
    qi.queueFamilyIndex = g.family;
    if (extra.border)
        ext[exts++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    if (extra.smooth_lines)
        ext[exts++] = VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME;
    if (extra.parts) {
        ext[exts++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[exts++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    if (extra.stencil_export)
        ext[exts++] = VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME;
    if (extra.exact)
        ext[exts++] = VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME;
    ext[exts++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
    more =nv2a_vk_present_device_extensions(&n);
    for (i = 0; i < n; i++)
        ext[exts++] = more[i];
    q = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &q, fam);
    if (fam[g.family].queueCount > 1)
        queues = 2;
    qi.queueCount = queues;
    qi.pQueuePriorities = one;
    ci.pNext = &chosen.f;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = exts;
    ci.ppEnabledExtensionNames = ext;
    if (vkCreateDevice(g.phys, &ci, NULL, &g.dev) != VK_SUCCESS
        || !nv2a_vk_api_load_device(g.dev))
        return 0;
    g.has_border = extra.border;
    g.has_smooth_lines = extra.smooth_lines;
    parts = getenv("RECOMP_NV2A_VK_PARTS");
    g.has_parts = extra.parts && !(parts && strcmp(parts, "0") == 0);
    g.fades = 1;
    g.has_stencil_export = extra.stencil_export;
    g.has_exact_counts = chosen.f.features.occlusionQueryPrecise != 0;
    g.has_shaded_counts = chosen.f.features.pipelineStatisticsQuery != 0;
    g.has_logic_ops = chosen.f.features.logicOp;
    g.has_sample_shading = chosen.f.features.sampleRateShading;
    g.has_exact_depth = extra.exact;
    g.has_wide_lines = chosen.f.features.wideLines != 0;
    g.has_fill_modes = chosen.f.features.fillModeNonSolid != 0;
    g.has_aniso = chosen.f.features.samplerAnisotropy != 0;
    vkGetDeviceQueue(g.dev, g.family, 0, &g.queue);
    g.show_queue = g.queue;
    if (queues > 1)
        vkGetDeviceQueue(g.dev, g.family, 1, &g.show_queue);
    for (i = 0; i < NV2A_VK_VIEWS; i++) {
        VkFormatProperties p;

        vkGetPhysicalDeviceFormatProperties(g.phys, view_format((Nv2aVkTexView)i), &p);
        g.view_ok[i] = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                    && (p.optimalTilingFeatures
                        & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        g.draw_ok[i] = g.view_ok[i]
                    && (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    }
    {
        VkFormatProperties p;
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                  | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                                  | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;

        vkGetPhysicalDeviceFormatProperties(g.phys, VK_FORMAT_R16G16B16A16_SNORM, &p);
        g.signed_ok = (p.optimalTilingFeatures & need) == need;
    }
    return 1;
}

static int create_stream(void)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;
    VkDeviceMemory mem;

    ci.size = STREAM_BYTES;
    ci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
             | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(g.dev, &ci, NULL, &g.stream) != VK_SUCCESS)
        return 0;
    vkGetBufferMemoryRequirements(g.dev, g.stream, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                       | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX
        || vkAllocateMemory(g.dev, &ai, NULL, &mem) != VK_SUCCESS)
        return 0;
    vkBindBufferMemory(g.dev, g.stream, mem, 0);
    return vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&g.stream_map) == VK_SUCCESS;
}

static int create_descriptors(void)
{
    static const uint32_t counts[6] = { 1, SLOTS_2D, SLOTS_3D, SLOTS_CUBE, SAMPLERS, 1 };
    VkDescriptorSetLayoutBinding b[6];
    VkDescriptorBindingFlags flags[6];
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf =
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize ps[3];
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorBufferInfo bi;
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    VkDescriptorPool pool;      /* bindings 0 and 5 are the same buffer without g.card */
    uint32_t i, k;

    memset(b, 0, sizeof b);
    for (i = 0; i < 6; i++) {
        b[i].binding = i;
        b[i].descriptorCount = counts[i];
        b[i].descriptorType = i == 0 || i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                            : i == 4 ? VK_DESCRIPTOR_TYPE_SAMPLER
                                     : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        b[i].stageFlags = (i == 5 ? 0 : VK_SHADER_STAGE_FRAGMENT_BIT)
                        | (i == 0 || i == 5 ? VK_SHADER_STAGE_VERTEX_BIT : 0);
        flags[i] = i == 0 || i == 5 ? 0 : VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
                                        | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    }
    bf.bindingCount = 6;
    bf.pBindingFlags = flags;
    li.pNext = &bf;
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    li.bindingCount = 6;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(g.dev, &li, NULL, &g.set_layout) != VK_SUCCESS)
        return 0;
    ps[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    ps[0].descriptorCount = 2;
    ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    ps[1].descriptorCount = SLOTS_2D + SLOTS_3D + SLOTS_CUBE;
    ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER;
    ps[2].descriptorCount = SAMPLERS;
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pi.maxSets = 1;
    pi.poolSizeCount = 3;
    pi.pPoolSizes = ps;
    if (vkCreateDescriptorPool(g.dev, &pi, NULL, &pool) != VK_SUCCESS)
        return 0;
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g.set_layout;
    if (vkAllocateDescriptorSets(g.dev, &ai, &g.set) != VK_SUCCESS)
        return 0;
    bi.buffer = g.stream;
    bi.offset = 0;
    bi.range = VK_WHOLE_SIZE;
    w.dstSet = g.set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, NULL);
    w.dstBinding = 5;
    if (g.card)
        bi.buffer = g.card;
    vkUpdateDescriptorSets(g.dev, 1, &w, 0, NULL);
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g.set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(g.dev, &pl, NULL, &g.layout) != VK_SUCCESS)
        return 0;
    for (k = 1; k <= 3; k++) {
        s_free_slots[k] = (uint32_t *)malloc(counts[k] * sizeof(uint32_t));
        if (!s_free_slots[k])
            return 0;
        for (i = 0; i < counts[k]; i++)
            s_free_slots[k][i] = counts[k] - 1 - i;
        s_free_count[k] = counts[k];
    }
    return 1;
}

static int create_shaders(void)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };

    ci.codeSize = sizeof nv2a_vk_vert_spv;
    ci.pCode = nv2a_vk_vert_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.vert) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_prog_spv;
    ci.pCode = nv2a_vk_prog_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.prog) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_w_vert_spv;
    ci.pCode = nv2a_vk_w_vert_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.w_vert) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_w_prog_spv;
    ci.pCode = nv2a_vk_w_prog_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.w_prog) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_fixed_spv;
    ci.pCode = nv2a_vk_fixed_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.fixed) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_w_fixed_spv;
    ci.pCode = nv2a_vk_w_fixed_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.w_fixed) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_frag_spv;
    ci.pCode = nv2a_vk_frag_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.frag) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_depth_frag_spv;
    ci.pCode = nv2a_vk_depth_frag_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.depth_frag) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_cutout_frag_spv;
    ci.pCode = nv2a_vk_cutout_frag_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.cutout_frag) != VK_SUCCESS)
        return 0;
    if (g.has_sample_shading) {
        ci.codeSize = sizeof nv2a_vk_each_frag_spv;
        ci.pCode = nv2a_vk_each_frag_spv;
        if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.each_frag) != VK_SUCCESS)
            return 0;
        ci.codeSize = sizeof nv2a_vk_each_depth_frag_spv;
        ci.pCode = nv2a_vk_each_depth_frag_spv;
        if (vkCreateShaderModule(g.dev, &ci, NULL, &g.sh.each_depth_frag) != VK_SUCCESS)
            return 0;
    }
    if (g.has_exact_depth) {
        static const struct { const uint32_t *code; size_t size; VkShaderModule *to; } x[] = {
            { nv2a_vk_x_vert_spv, sizeof nv2a_vk_x_vert_spv, &g.sh.x_vert },
            { nv2a_vk_x_prog_spv, sizeof nv2a_vk_x_prog_spv, &g.sh.x_prog },
            { nv2a_vk_x_fixed_spv, sizeof nv2a_vk_x_fixed_spv, &g.sh.x_fixed },
            { nv2a_vk_x_frag_spv, sizeof nv2a_vk_x_frag_spv, &g.sh.x_frag },
            { nv2a_vk_x_depth_frag_spv, sizeof nv2a_vk_x_depth_frag_spv, &g.sh.x_depth_frag },
            { nv2a_vk_x_cutout_frag_spv, sizeof nv2a_vk_x_cutout_frag_spv, &g.sh.x_cutout_frag },
            { nv2a_vk_x_each_frag_spv, sizeof nv2a_vk_x_each_frag_spv, &g.sh.x_each_frag },
            { nv2a_vk_x_each_depth_frag_spv, sizeof nv2a_vk_x_each_depth_frag_spv,
              &g.sh.x_each_depth_frag } };
        size_t j;

        for (j = 0; j < sizeof x / sizeof *x; j++) {
            if (x[j].to == &g.sh.x_each_frag && !g.has_sample_shading)
                break;                          /* and the last */
            ci.codeSize = x[j].size;
            ci.pCode = x[j].code;
            if (vkCreateShaderModule(g.dev, &ci, NULL, x[j].to) != VK_SUCCESS)
                return 0;
        }
    }
    ci.codeSize = sizeof nv2a_vk_rearrange_vert_spv;
    ci.pCode = nv2a_vk_rearrange_vert_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.rearrange_vert) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_place_frag_spv;
    ci.pCode = nv2a_vk_place_frag_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.place_frag) != VK_SUCCESS)
        return 0;
    ci.codeSize = g.has_stencil_export ? sizeof nv2a_vk_zeta_stencil_frag_spv
                                       : sizeof nv2a_vk_zeta_frag_spv;
    ci.pCode = g.has_stencil_export ? nv2a_vk_zeta_stencil_frag_spv : nv2a_vk_zeta_frag_spv;
    if (vkCreateShaderModule(g.dev, &ci, NULL, &g.zeta_frag) != VK_SUCCESS)
        return 0;
    ci.codeSize = sizeof nv2a_vk_depths_frag_spv;
    ci.pCode = nv2a_vk_depths_frag_spv;
    return vkCreateShaderModule(g.dev, &ci, NULL, &g.depths_frag) == VK_SUCCESS;
}

static int create_commands(void)
{
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreTypeCreateInfo ti = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    const char *e = getenv("RECOMP_NV2A_VK_FRAMES_IN_FLIGHT");
    uint32_t i;

    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    si.pNext = &ti;
    if (vkCreateSemaphore(g.dev, &si, NULL, &g.timeline) != VK_SUCCESS)
        return 0;

    g.frame_count = e ? (uint32_t)atoi(e) : 2;
    if (g.frame_count < 1 || g.frame_count > MAX_FRAMES)
        g.frame_count = 2;
    pi.queueFamilyIndex = g.family;
    for (i = 0; i < g.frame_count; i++) {
        Frame *f = &g.frames[i];

        if (vkCreateCommandPool(g.dev, &pi, NULL, &f->pool) != VK_SUCCESS)
            return 0;
        ai.commandPool = f->pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2 * FRAME_SUBMITS;
        if (vkAllocateCommandBuffers(g.dev, &ai, f->list[0]) != VK_SUCCESS
            || vkCreateFence(g.dev, &fi, NULL, &f->fence) != VK_SUCCESS)
            return 0;
        if (g.props.limits.timestampComputeAndGraphics) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };

            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = 2 * FRAME_SUBMITS;
            if (vkCreateQueryPool(g.dev, &qi, NULL, &f->clock) != VK_SUCCESS)
                f->clock = VK_NULL_HANDLE;
        }
        if (g.has_shaded_counts && nv2a_vk_pipelines_by_pixels()) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };

            qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            qi.queryCount = SHADED;
            qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            if (vkCreateQueryPool(g.dev, &qi, NULL, &f->shaded) != VK_SUCCESS)
                f->shaded = VK_NULL_HANDLE;
        }
    }
    frame_use(0);
    return 1;
}

static void pipelines_start(void)
{
    Nv2aVkPipelinesCard card = { 0 };
    uint32_t i;

    card.dev = g.dev;
    card.props = &g.props;
    card.layout = g.layout;
    for (i = 0; i < CLASSES; i++)
        card.formats[i] = s_classes[i].format;
    card.sh = g.sh;
    card.prog.code = nv2a_vk_prog_spv;
    card.prog.words = sizeof nv2a_vk_prog_spv / 4;
    card.w_prog.code = nv2a_vk_w_prog_spv;
    card.w_prog.words = sizeof nv2a_vk_w_prog_spv / 4;
    card.x_prog.code = nv2a_vk_x_prog_spv;
    card.x_prog.words = sizeof nv2a_vk_x_prog_spv / 4;
    card.has_parts = g.has_parts;
    card.has_exact_depth = g.has_exact_depth;
    card.counts_pixels = g.f->shaded != VK_NULL_HANDLE;
    card.log_slow = s_draw_clock;
    card.stats = &s_stats;
    nv2a_vk_pipelines_start(&card);
}

static const Nv2aBackend s_table = {
    vk_draw, vk_clear, vk_blit, vk_present, vk_sync, vk_memory_freed,
    vk_report_clear, vk_report, vk_idle, vk_poll
};

/* NULL, or why this host cannot. */
static const char *start(void)
{
    const char *failed = NULL, *e;

    if (g.frame)
        return NULL;
    (void)nv2a_vk_pipeline_cache_path();    /* before there are threads */
    if (!nv2a_vk_api_load())                failed = "no Vulkan loader";
    else if (!create_instance())            failed = "no Vulkan instance";
    else if (!nv2a_vk_api_load_instance(g.instance)) failed = "an incomplete driver";
    else if (!create_device())              failed = "no device with what it needs";
    else if (!create_commands())            failed = "no command buffers";
    else if (!create_stream())              failed = "no memory for vertices";
    else if (create_card(), !create_descriptors())         failed = "no descriptors";
    else if (!create_shaders())             failed = "no shaders";
    if (failed)
        return failed;
    nv2a_backend_register(&s_table);
    g.frame = 1;
    nv2a_vk_present_start(g.instance, g.phys, g.dev, g.family, g.show_queue,
                          g.show_queue == g.queue, g.timeline);
    e = getenv("RECOMP_NV2A_VK_STATS");
    s_draw_clock = e && strcmp(e, "0") != 0;
    pipelines_start();
    e = getenv("RECOMP_NV2A_SUBMIT_AGE_US");
    {
        long long us = e ? atoll(e) : SUBMIT_AGE_US_DEFAULT;

        s_submit_age_ns = us > 0 ? (uint64_t)us * 1000u : 0;
    }
    e = getenv("RECOMP_NV2A_SUBMIT_DRAWS");
    s_submit_draws = e && atol(e) > 0 ? (uint32_t)atol(e) : 0;
    e = getenv("RECOMP_NV2A_VK_CHECK");
    s_check = e && strcmp(e, "0") != 0;
    nv2a_vk_settings_env();             /* RECOMP_NV2A_VK_SCALE, _AA and the rest */
    if (s_scale != NV2A_VK_SCALE_FIT)
        g.scale = (uint32_t)s_scale;
    e = getenv("RECOMP_NV2A_VK_FADE");
    if (e && *e)
        g.fades = strcmp(e, "0") != 0;
    g.samples = samples_wanted();
    e = getenv("RECOMP_NV2A_VK_SHADER_COMPILE");
    if (e)
        nv2a_vk_shader_compile_named(e);
    e = getenv("RECOMP_NV2A_VK_COPYBACK");
    if (e && strcmp(e, "never") == 0)
        g.copyback = NV2A_VK_COPYBACK_NEVER;
    else if (e && strcmp(e, "always") == 0)
        g.copyback = NV2A_VK_COPYBACK_ALWAYS;
    else if (e && strcmp(e, "touch") == 0)
        g.copyback = NV2A_VK_COPYBACK_TOUCH;
    else if (e)
        fprintf(stderr, "[NV2A-VK] no copy-back mode %s: always, touch or never\n", e);
    else if (nv2a_capture_on())                 /* it saves guest memory as it is */
        nv2a_vk_capture_copyback(1);
    fprintf(stderr, "[NV2A-VK] drawing on %s\n", g.props.deviceName);
    return NULL;
}

int nv2a_vk_init(void)
{
    const char *why = start();

    if (why)
        fprintf(stderr, "[NV2A-VK] not used: %s\n", why);
    return !why;
}

/* For who has no log open. Only with a window, so that a run by a script never waits. */
static void say_unsupported(void)
{
    if (!g.dev && getenv("RECOMP_FB_WINDOW"))
        MessageBoxA(NULL, "Your graphics card or driver does not support the Vulkan version"
                    " this game needs.\n\nTry updating your graphics driver.",
                    "Cannot start the game", MB_OK | MB_ICONERROR);
}

void nv2a_vk_init_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_VK"), *why;

    if (!e || strcmp(e, "0") == 0)
        return;
    why = nv2a_vk_present_possible() ? start() : "no window output on this host";
    if (why) {
        fprintf(stderr, "[NV2A-VK] RECOMP_NV2A_VK asks for Vulkan, which cannot start"
                " (%s): ending. RECOMP_NV2A_VK=0 draws on the CPU.\n", why);
        fflush(stdout);
        fflush(stderr);
        say_unsupported();
        _Exit(1);
    }
    nv2a_vk_settings_load();
    s_now = quality_wanted();
    s_ahead = nv2a_vk_pipelines_ahead(&s_now);
    if (s_ahead)
        g.samples = s_now.samples;      /* nothing is drawn yet */
}

void nv2a_vk_textures_via_ram(int on) { g.textures_via_ram = on; }
void nv2a_vk_textures_written(void) { InterlockedIncrement(&s_textures_written); }

void nv2a_vk_copyback(Nv2aVkCopyback mode) { g.copyback = mode; }

/* The mode before capture asked for always, put back when it is off; -1: none
 * kept. RECOMP_NV2A_VK_COPYBACK wins over capture. */
static int s_copyback_before = -1;

void nv2a_vk_capture_copyback(int on)
{
    if (getenv("RECOMP_NV2A_VK_COPYBACK"))
        return;
    if (on && s_copyback_before < 0) {
        s_copyback_before = (int)g.copyback;
        g.copyback = NV2A_VK_COPYBACK_ALWAYS;
    } else if (!on && s_copyback_before >= 0) {
        g.copyback = (Nv2aVkCopyback)s_copyback_before;
        s_copyback_before = -1;
    }
}

int nv2a_vk_fade(int on)
{
    int was = g.fades;

    g.fades = on;
    return was;
}

void nv2a_vk_stats(Nv2aVkStats *out)
{
    *out = s_stats;
    nv2a_vk_pipelines_stats(&out->specialized_pipelines, &out->specialized_due);
}
