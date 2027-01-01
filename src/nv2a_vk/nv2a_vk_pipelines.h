/*
 * The pipelines the renderer draws with, and the threads that compile them
 * (docs/technical/nv2a-vulkan.md, "Shaders"). A state has one of its own, fast to draw
 * with and slow to come; until it is there a general one, which reads the state, draws
 * the same. Both kinds are in one table, and one queue with one group of threads
 * compiles them.
 *
 * Only the executor's thread calls these, or whoever starts the renderer before it.
 */
#ifndef NV2A_VK_PIPELINES_H
#define NV2A_VK_PIPELINES_H

#include <stdint.h>
#include "kernel.h"
#include "nv2a_vk.h"
#include "nv2a_vk_api.h"

/* ---- the shaders' view of a batch (shaders/draw.glsl) ------------------- */

typedef struct {
    uint32_t kind, image, smp, flags;
    float    scale[2], lum[2], bump[4];
} GpuStage;

typedef struct {
    float    surface[4];
    uint32_t color_icw[8], alpha_icw[8], color_ocw[8], alpha_ocw[8];
    uint32_t factor0[8], factor1[8];
    uint32_t final0, final1, final_c0, final_c1;
    uint32_t control, stage_program, other_stage, clip_plane;
    uint32_t flags, alpha_func, alpha_ref, fog_color;
    uint32_t fog_mode;
    float    fog0, fog1;
    uint32_t dot_mapping;
    float    eye[3];
    uint32_t shadow_func;
    float    range[2], offset;
    uint32_t fade_image, fade_by, limits;
    float slope;
    uint32_t moved;
    GpuStage stage[4];
} GpuDraw;
typedef char gpu_draw_is_512_bytes[sizeof(GpuDraw) == 512 ? 1 : -1];

#define FLAG_RECIPROCAL (1u << 24)
#define FLAG_BY_W       (1u << 25)
#define FLAG_RANGE      (1u << 26)
#define FLAG_FADED      (1u << 27)
#define FLAG_SHADE_ONCE (1u << 28)
#define FLAG_PROJECTIONS (1u << 29)
#define FLAG_W_OFFSET   (1u << 30)

/* ---- what a pipeline is for ---------------------------------------------- */

/* How a surface's pixels are kept (s_classes). */
enum { C_8888, C_565, C_1555, C_8, C_88, CLASSES };
static inline int blue_first(uint32_t cls) { return cls == C_8 || cls == C_88; }

enum { TOPO_TRIANGLES, TOPO_LINES, TOPO_POINTS };

/* What Vulkan bakes into a pipeline, as a key. Bit 0 is always set: 0 is no key.
 * The numbers without a 1ull are where a field of several bits starts. */
#define KEY_TOPO   1                            /* two bits: TOPO_* */
#define KEY_ZETA   (1ull << 3)                  /* a depth buffer */
#define KEY_DEPTH_CLAMP (1ull << 4)
#define KEY_MASK   5                            /* four bits: the colour write mask */
#define KEY_BLEND  (1ull << 9)
#define KEY_BLEND_SRC 10                        /* six bits: VkBlendFactor */
#define KEY_BLEND_DST 16                        /* six bits: VkBlendFactor */
#define KEY_BLEND_OP 22                         /* three bits: VkBlendOp */
#define KEY_PROGRAM (1ull << 25)                /* the title's vertex program, on the card */
#define KEY_CLASS  26                           /* three bits: the colour surface's class */
#define KEY_TWO_SIDED (1ull << 29)              /* back faces have colours of their own */
#define KEY_FILL 30                             /* two bits: how triangles fill (fill_mode) */
#define KEY_SMOOTH (1ull << 32)                 /* lines, by how much is covered */
#define KEY_LOGIC  33                           /* one bit, and four of VkLogicOp */
#define KEY_DEPTH_REPLACE (1ull << 38)          /* the fragment's program sets it */
#define KEY_SAMPLES 39                          /* two bits: log2 of them */
#define KEY_CUTOUT (1ull << 41)                 /* alpha says which are covered */
#define KEY_EACH   (1ull << 42)                 /* the fragment's program runs for each */
#define KEY_NOTHING (1ull << 43)                /* no colour surface */
#define KEY_RECIPROCAL (1ull << 44)             /* the depths drawn are 1 over the title's */
#define KEY_FIXED  (1ull << 45)                 /* with KEY_PROGRAM: fixed.vert, not program.vert */
#define KEY_EXACT  (1ull << 46)                 /* the shaders with the exact depth */
#define KEYS_BLENDED (KEY_BLEND | 0x3Full << KEY_BLEND_SRC | 0x3Full << KEY_BLEND_DST \
                      | 7ull << KEY_BLEND_OP)
/* Set at each draw: no pipeline has them. */
#define KEYS_AT_A_DRAW (KEYS_BLENDED | 0xFull << KEY_MASK)
/* The key's primitives, each on its own; a draw may have strips of them instead. */
VkPrimitiveTopology nv2a_vk_topology(uint64_t key);

/* What Vulkan bakes into a pipeline, as a key. Bit 0 is always set: 0 is no key.
 * The numbers without a 1ull are where a field of several bits starts. */
#define KEY_TOPO   1                            /* two bits: TOPO_* */
#define KEY_ZETA   (1ull << 3)                  /* a depth buffer */
#define KEY_DEPTH_CLAMP (1ull << 4)
#define KEY_MASK   5                            /* four bits: the colour write mask */
#define KEY_BLEND  (1ull << 9)
#define KEY_BLEND_SRC 10                        /* six bits: VkBlendFactor */
#define KEY_BLEND_DST 16                        /* six bits: VkBlendFactor */
#define KEY_BLEND_OP 22                         /* three bits: VkBlendOp */
#define KEY_PROGRAM (1ull << 25)                /* the title's vertex program, on the card */
#define KEY_CLASS  26                           /* three bits: the colour surface's class */
#define KEY_TWO_SIDED (1ull << 29)              /* back faces have colours of their own */
#define KEY_FILL 30                             /* two bits: how triangles fill (fill_mode) */
#define KEY_SMOOTH (1ull << 32)                 /* lines, by how much is covered */
#define KEY_LOGIC  33                           /* one bit, and four of VkLogicOp */
#define KEY_DEPTH_REPLACE (1ull << 38)          /* the fragment's program sets it */
#define KEY_SAMPLES 39                          /* two bits: log2 of them */
#define KEY_CUTOUT (1ull << 41)                 /* alpha says which are covered */
#define KEY_EACH   (1ull << 42)                 /* the fragment's program runs for each */
#define KEY_NOTHING (1ull << 43)                /* no colour surface */
#define KEY_RECIPROCAL (1ull << 44)             /* the depths drawn are 1 over the title's */
#define KEY_FIXED  (1ull << 45)                 /* with KEY_PROGRAM: fixed.vert, not program.vert */
#define KEYS_BLENDED (KEY_BLEND | 0x3Full << KEY_BLEND_SRC | 0x3Full << KEY_BLEND_DST \
                      | 7ull << KEY_BLEND_OP)
/* Set at each draw, so that no pipeline has them, where the card can (has_blend_at_draw). */
#define KEYS_AT_A_DRAW (KEYS_BLENDED | 0xFull << KEY_MASK)
/* With the title's numbers for the blending. */
uint64_t nv2a_vk_pipeline_key(uint32_t topo, uint32_t mask, int blend, uint32_t src,
                              uint32_t dst, uint32_t eq, int zeta, int depth_clamp,
                              int program, uint32_t cls, int two_sided);

static inline uint32_t log2_of(uint32_t v)
{
    uint32_t n = 0;

    while (v >> (n + 1))
        n++;
    return n;
}

/* Of the settings, those that choose shaders. */
typedef struct { uint32_t samples; LONG each, alpha; } Nv2aVkQuality;
int nv2a_vk_quality_same(const Nv2aVkQuality *a, const Nv2aVkQuality *b);

/* ---- the pipelines -------------------------------------------------------- */

/* 0: this card has no such thing. */
typedef struct {
    VkShaderModule vert, prog, fixed, w_vert, w_prog, w_fixed;
    VkShaderModule frag, depth_frag, cutout_frag;
    VkShaderModule each_frag, each_depth_frag;      /* run for each sample */
} Nv2aVkShaders;

/* The state fixed.vert branches on, in the order of its constants with OWN_STATE (the first
 * of them is TWO_SIDED). */
#define NV2A_VK_FIXED_WORDS 10u

/* What a fragment shader's module was made from. */
typedef struct { VkShaderModule module; const uint32_t *words; size_t n; } Nv2aVkCode;

typedef struct {
    VkDevice dev;
    const VkPhysicalDeviceProperties *props;
    VkPipelineLayout layout;
    VkFormat formats[CLASSES];
    Nv2aVkShaders sh;
    Nv2aVkCode code[5];        /* of the fragment shaders in sh */
    Nv2aVkCode own_fixed, w_own_fixed;  /* fixed.vert with OWN_STATE: no modules */
    int quick;                  /* the general ones are compiled without optimising */
    int shrinks;                /* a state's own are made smaller first (nv2a_vk_shrink.h) */
    int has_parts;              /* pipelines can be made of them */
    int has_smooth_lines;
    int has_blend_at_draw;      /* else each way to blend is a pipeline of its own */
    int counts_pixels;          /* _shaded() will be called */
    int log_slow;               /* those that take from 100 ms */
    Nv2aVkStats *stats;
} Nv2aVkPipelinesCard;

/* Opens the cache's file too. */
void nv2a_vk_pipelines_start(const Nv2aVkPipelinesCard *card);
VkPipelineCache nv2a_vk_pipelines_cache(void);
void nv2a_vk_pipelines_cache_grew(void);     /* its file is to be written again. Any thread */
int  nv2a_vk_shader_compile_waits(void);     /* NV2A_VK_COMPILE_SYNC */
void nv2a_vk_shader_compile_named(const char *e);   /* RECOMP_NV2A_VK_SHADER_COMPILE */

typedef struct Nv2aVkPipeline Nv2aVkPipeline;

/* One vertex program with one layout of its attributes, as a shader of its own
 * (nv2a_vk_vsh.h). Attribute a comes from binding a. */
typedef struct {
    uint32_t id;                /* from 1 */
    VkShaderModule shader, w_shader;    /* the latter with KEY_RECIPROCAL */
    VkShaderModule motion_shader;       /* for nv2a_vk_scene.h, if that is on */
    VkFormat format[16];
    uint32_t stride[16];
} Nv2aVkOwnProgram;

/* `fixed`: with KEY_FIXED, its NV2A_VK_FIXED_WORDS; else NULL.
 * `program`: instead of program.vert, in the state's own pipeline; or NULL.
 * To draw with now; 0: none can be made. *instead: the state's own, while it is still to
 * come; else NULL. Waits only where the general one is not there either. */
VkPipeline nv2a_vk_pipeline_for(uint64_t key, const GpuDraw *d, const uint32_t *fixed,
                                const Nv2aVkOwnProgram *program,
                                Nv2aVkPipeline **instead);

/* For each frame, what it shaded with general pipelines, and instead of which: the most
 * pixels are compiled first. 0: in the order they came (RECOMP_NV2A_VK_COMPILE_ORDER=arrival). */
int nv2a_vk_pipelines_by_pixels(void);
void nv2a_vk_pipelines_shaded(Nv2aVkPipeline *const *instead, const uint64_t *pixels, uint32_t n);

/* The states' own: compiled, and still to compile. Any thread. */
void nv2a_vk_pipelines_stats(unsigned *made, unsigned *due, unsigned *shrunk);

/* ---- a title's run: compiled ahead ---------------------------------------- */

/* The general pipelines `q` can draw with, before the title starts, with a window that
 * says so; closed, it ends the process. 0: off, each is compiled when first drawn with. */
int nv2a_vk_pipelines_ahead(const Nv2aVkQuality *q);
/* The same ones without waiting: the title starts, and one it draws with before its turn is
 * compiled there and then. Before the first draw. 0: off, or no thread to do it. */
int nv2a_vk_pipelines_behind(const Nv2aVkQuality *q);

/* Once a flip, with what is asked for and what is drawn. Another quality is drawn (*drawn
 * changes) once its general pipelines are there, and all that the frames at hand would
 * draw with in it: while _next() is not NULL, _look() is called for each draw as that
 * quality draws it. */
void nv2a_vk_quality_follow(const Nv2aVkQuality *want, Nv2aVkQuality *drawn);
const Nv2aVkQuality *nv2a_vk_quality_next(void);
void nv2a_vk_quality_look(uint64_t key, const GpuDraw *d, const uint32_t *fixed);

#endif
