/*
 * The Vulkan rasteriser for the pushbuffer executor: a back end
 * (../kernel/nv2a_backend.h). Design: docs/technical/nv2a-vulkan.md.
 */
#ifndef NV2A_VK_H
#define NV2A_VK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bring Vulkan up and register with the executor. Call before the title
 * submits work. 0: this host cannot (said on stderr); nothing has changed. */
int nv2a_vk_init(void);

/* After it, for a title's run: the shaders any title draws with are compiled while it
 * starts, not at their first draw (RECOMP_NV2A_VK_PREPARE=0: at their first draw). */
void nv2a_vk_prepare_behind(void);

/* The same as nv2a_vk_init(), when RECOMP_NV2A_VK asks for it; the process ends if the host
 * cannot, or cannot show the pictures. */
void nv2a_vk_init_from_env(void);

/* Before the title starts, after xbox_HostWindowOpen (../video/host_window.h):
 * waits at most `ms` until its pictures can be shown. NULL: they can, or the run
 * has no window or another renderer; else why not, and the caller ends the run. */
const char *nv2a_vk_window_wait(unsigned ms);

/* Nonzero: what the GPU drew is sampled by way of guest memory, to compare with.
 * Slow. For tests. */
void nv2a_vk_textures_via_ram(int on);

/* The title wrote texels in the middle of a frame (a glyph cache): the next
 * draws compare their textures with memory again, not only once a frame.
 * Any thread. */
void nv2a_vk_textures_written(void);

/* The title's 2D textures, for a tool that looks on (nv2a-replay's --textures). Not cubes,
 * volumes, those with signed channels or a border, nor what the GPU drew. */
typedef struct {
    uint64_t id;                /* nv2a_vk_upscaled_id(): the same in every run */
    uint32_t width, height, levels;
    uint32_t block;             /* 0: 0xAARRGGBB dwords; else BC1, 2 or 3 */
    const uint8_t *texels;      /* every level, the largest first, rows tightly packed */
    uint32_t bytes;
} Nv2aVkTitleTexture;
typedef struct {
    void (*upload)(const Nv2aVkTitleTexture *t);
    /* A stage samples it: SET_TEXTURE_ADDRESS and _FILTER, and whether the draw tests
     * depths. */
    void (*sampled)(uint64_t id, uint32_t address, uint32_t filter, int depth_test);
} Nv2aVkTextureHooks;
/* On the executor's thread, before its first texture; NULL: none. */
void nv2a_vk_texture_hooks(const Nv2aVkTextureHooks *hooks);

/* When what the GPU drew reaches guest memory, for the title's CPU to see.
 * NEVER, the default: only where the toolkit itself needs it. For a title that
 * reads its own pictures, ALWAYS: at each flip, which waits for the GPU; or TOUCH:
 * when it looks (guest_guard.h; where pages cannot be guarded, ALWAYS). A title
 * project may call this for its default before the executor starts;
 * RECOMP_NV2A_VK_COPYBACK=always|touch|never wins. */
typedef enum {
    NV2A_VK_COPYBACK_ALWAYS = 0, NV2A_VK_COPYBACK_NEVER, NV2A_VK_COPYBACK_TOUCH
} Nv2aVkCopyback;
void nv2a_vk_copyback(Nv2aVkCopyback mode);

/* Frame capture on: ALWAYS instead of TOUCH, whose closed pages it cannot read;
 * off: TOUCH again. Any thread. */
void nv2a_vk_capture_copyback(int on);

/* How many pixels wide and high the GPU draws one of the title's, 1 to
 * NV2A_VK_SCALES, or NV2A_VK_SCALE_FIT: the fewest that fill the picture in the
 * window, once that has kept its size for a while (RECOMP_NV2A_VK_SCALE, a
 * number or `fit`). Any thread, any time: from the next flip on. Fewer once the
 * title draws into an image that would be larger than the card can have. */
#define NV2A_VK_SCALES 5
#define NV2A_VK_SCALE_FIT 0
void nv2a_vk_scale(int scale);
int nv2a_vk_scale_is(void);

/* For tests: the widest and highest image the card can have, 0 for what it says. */
void nv2a_vk_image_most(uint32_t most);

/* The least anisotropy, 2 to 16, of textures with mip levels that the title
 * filters; 1 is the title's own (RECOMP_NV2A_VK_ANISO=title|2|4|8|16). Any
 * thread, any time. */
#define NV2A_VK_ANISOTROPY 16
void nv2a_vk_anisotropy(int most);
int nv2a_vk_anisotropy_is(void);

/* Drawn at 2x or more: a flat picture with its texels one to the title's pixel
 * (text, a HUD icon) read no nearer its edges than at 1x, past which a linear
 * filter would take in what lies next to it, a font's next glyph
 * (nv2a_vk_edges.h; RECOMP_NV2A_VK_FIX_EDGE_BLEEDING=on|off). On by default. Any
 * thread, any time: from the next batch on. */
void nv2a_vk_fix_edge_bleeding(int on);
int nv2a_vk_fix_edge_bleeding_is(void);

/* The title's textures twice as large, those there are files for, made ahead of playing
 * by a program of its own (nv2a_vk_upscaled.h): each is sampled as it is until its file has
 * been read. RECOMP_NV2A_VK_TEXTURE_UPSCALE=on|off. Off by default. Any thread, any time:
 * from the next frame on. And whether there are files, as of the start or the last time it
 * was switched on. */
void nv2a_vk_texture_upscale(int on);
int nv2a_vk_texture_upscale_is(void);
int nv2a_vk_texture_upscale_can(void);

/* Samples of a pixel where the title draws with a depth buffer as large as a
 * picture, 1, 2, 4 or 8, or what the card has below that; what it draws without
 * depths keeps its pixels. And whether the fragment's program runs for each of them
 * (supersampling) where the card can. RECOMP_NV2A_VK_AA=off, msaa2, msaa4, msaa8, or
 * ssaa2, ssaa4, ssaa8 for both. Any thread, any time: from the next flip and the
 * next batch on. */
#define NV2A_VK_SAMPLES 8
void nv2a_vk_samples(int n);
int nv2a_vk_samples_is(void);
int nv2a_vk_samples_can(int n);                 /* the card has as many */

/* What makes the scene larger, from the next flip on: 0 nothing, else a number of
 * nv2a_vk_upscale.h's list. Any thread. nv2a_vk_upscaler_is(): what was asked for, until it
 * is tried with the next scene; then what is on, 0 or another where that could not be. While
 * it is not 0 the scene has one sample, whatever nv2a_vk_samples() says. */
void nv2a_vk_upscaler(int which);
int nv2a_vk_upscaler_is(void);

/* With an upscaler, the lines the scene is made (the resolution chosen; 0: those of the
 * window), and how many of them, in percent, it is drawn at (RECOMP_NV2A_VK_UPSCALE_PERCENT;
 * 67 at first; 0: nv2a_vk_scale() says, for tests). To the nearest 30 lines, and never fewer
 * than the title draws. Any thread, any time. */
void nv2a_vk_upscale_lines(int lines);
/* For tests: an upscaler is made by the frame that needs it, not ahead on a thread. */
void nv2a_vk_upscale_waits(int on);
void nv2a_vk_upscale_percent(int percent);
int nv2a_vk_upscale_percent_is(void);
void nv2a_vk_shade_samples(int on);
int nv2a_vk_shade_samples_is(void);

/* An alpha test there, without blending, as cut-out leaves and fences have edges
 * of their own (RECOMP_NV2A_VK_ALPHA_TEST_AA=pixel|soft|sharp|sample). PIXEL: one for a
 * pixel, as the console's. SOFT: alpha says how many samples are covered. SHARP,
 * the default: as many as the pixel's part of the edge. SAMPLE: one for each.
 * All are PIXEL where the card shades no samples. With supersampling too: SOFT and
 * SHARP then go by each sample's own alpha, and PIXEL shades a cut-out as the pixel. Any
 * thread, any time: from the next batch on. */
typedef enum {
    NV2A_VK_ALPHA_TEST_AA_PIXEL = 0, NV2A_VK_ALPHA_TEST_AA_SOFT, NV2A_VK_ALPHA_TEST_AA_SHARP,
    NV2A_VK_ALPHA_TEST_AA_SAMPLE,
    NV2A_VK_ALPHA_TEST_AA_MODES
} Nv2aVkAlphaTestAa;
void nv2a_vk_alpha_test_aa(Nv2aVkAlphaTestAa how);
Nv2aVkAlphaTestAa nv2a_vk_alpha_test_aa_is(void);

/* Whether the fragment's program becomes a pipeline of its own for each of the
 * title's states: many times as fast for the card, slow to compile. ASYNC, the
 * default: other threads compile them, and until one is there a pipeline that reads
 * the state draws the same. SYNC: each before its first draw, to compare with.
 * RECOMP_NV2A_VK_SHADER_COMPILE=off|async|sync. Any thread, any time: from the next
 * batch on. */
typedef enum {
    NV2A_VK_COMPILE_OFF = 0, NV2A_VK_COMPILE_ASYNC, NV2A_VK_COMPILE_SYNC,
    NV2A_VK_COMPILE_MODES
} Nv2aVkShaderCompile;
void nv2a_vk_shader_compile(Nv2aVkShaderCompile how);

/* Whether the shaders that draw until then are being compiled, how many of how many: in
 * a title's run, before it starts, and after the antialiasing or the alpha test's
 * is changed (RECOMP_NV2A_VK_PREPARE=0: each at its first draw, as in tools).
 * Any thread. */
int nv2a_vk_preparing(int *done, int *count);
/* Whether those settings are drawn as asked for: in a title's run a change waits for its
 * shaders, those of the title's scene too. Any thread. */
int nv2a_vk_quality_drawn(void);
/* Whether any pipeline is being compiled behind a title's run: those, or (*count 0)
 * ones with the title's state. 0 in tools. Any thread. */
int nv2a_vk_compiling(int *done, int *count);

/* The picture's aspect ratio in the window. AUTO: 16:9 when the title set a
 * widescreen mode, its movies too, as on the console; else 4:3. Any thread,
 * any time; RECOMP_NV2A_VK_ASPECT=auto|4:3|16:9. */
typedef enum {
    NV2A_VK_ASPECT_AUTO = 0, NV2A_VK_ASPECT_4_3, NV2A_VK_ASPECT_16_9,
    NV2A_VK_ASPECTS
} Nv2aVkAspect;
void nv2a_vk_aspect(Nv2aVkAspect aspect);
Nv2aVkAspect nv2a_vk_aspect_is(void);

/* Waits until everything drawn is done and every picture handed over: for
 * tools, on the executor's thread. */
void nv2a_vk_wait(void);
/* Before nv2a_vk_init(), for the tests: the window shares the queue, as on a card that
 * has one. */
void nv2a_vk_test_one_queue(int one);

/* Everything drawn, into guest memory. On the executor's thread. */
void nv2a_vk_store(void);

/* The pipeline cache's file written now, if any is new, not after the
 * compiler's quiet spell: for a process that ends sooner. Any thread. */
void nv2a_vk_pipeline_cache_flush(void);

/* Guest memory's [va, va + bytes) as the title would read it now, into `out`:
 * the pixels of the surfaces newer than it over it, oldest first. Nothing else
 * changes; it waits for the GPU. For tests. Returns how many surfaces there were. */
uint32_t nv2a_vk_peek(uint32_t va, uint32_t bytes, uint8_t *out);

/* The newest surface at va as drawn, before any scaling down: w x h pixels
 * (its size times the drawing scale, in sixteenths), `bytes` each, laid out as guest memory
 * has them but in plain rows. malloc'd; NULL if there is none. For tools, on
 * the executor's thread; it waits for the GPU. */
uint8_t *nv2a_vk_read_scaled(uint32_t va, uint32_t *w, uint32_t *h, uint32_t *bytes,
                             uint32_t *scale);

/* The card, and the title's size of the last picture shown and how many sixteenths
 * of its width and height it was drawn at; 0: none yet. For the menu; any thread. */
const char *nv2a_vk_card(void);
uint32_t nv2a_vk_picture(uint32_t *w, uint32_t *h);

/* Why surfaces went to guest memory (Nv2aVkStats.back_by). */
enum {
    NV2A_VK_BACK_TEXTURE,       /* for a texture the card could not make */
    NV2A_VK_BACK_SURFACE,       /* for a surface about to be used, likewise */
    NV2A_VK_BACK_BLIT,          /* for a 2D copy */
    NV2A_VK_BACK_READ,          /* read by the executor or the title's CPU */
    NV2A_VK_BACK_EVICT,         /* its record taken for another surface */
    NV2A_VK_BACK_SHOW,          /* the picture shown, or a flip */
    NV2A_VK_BACK_STORE,         /* asked for: nv2a_vk_store() */
    NV2A_VK_BACK_CAUSES
};

/* Why the card did not combine overlapping surfaces itself (Nv2aVkStats.refused_by). */
enum {
    NV2A_VK_REFUSED_SIZE,       /* pixels of other sizes */
    NV2A_VK_REFUSED_FRACTION,   /* a fraction of a pixel apart */
    NV2A_VK_REFUSED_ROWS,       /* rows not a whole number of pixels */
    NV2A_VK_REFUSED_FORMAT,     /* the card cannot draw the target's format */
    NV2A_VK_REFUSED_KIND,       /* a texture's texels of no kind the card makes */
    NV2A_VK_REFUSED_SHAPE,      /* a texture with a border or depth slices */
    NV2A_VK_REFUSED_COVER,      /* a converted texture part not all drawn */
    NV2A_VK_REFUSED_VIEW,       /* no view of a surface to read */
    NV2A_VK_REFUSALS
};

/* Why a batch was not drawn: the card cannot transform its vertices
 * (Nv2aVkStats.dropped_by). */
enum {
    NV2A_VK_DROPPED_CONSTANTS,  /* the vertex program writes constants */
    NV2A_VK_DROPPED_PLAN,       /* its attributes have no plan for the card */
    NV2A_VK_DROPPED_SPAN,       /* a vertex range outside guest memory */
    NV2A_VK_DROPPED_NONE,       /* no transform: positions are pixels */
    NV2A_VK_DROPPED_REASONS
};

/* Why a 2D copy over drawn surfaces went through guest memory, not the card
 * (Nv2aVkStats.blit_by). */
enum {
    NV2A_VK_BLIT_ROWS,          /* not whole rows of one pitch on both sides */
    NV2A_VK_BLIT_SOURCE,        /* the source is not inside the newest surface
                                 * over it, of rows */
    NV2A_VK_BLIT_WRITTEN,       /* the title wrote that surface's memory since */
    NV2A_VK_BLIT_TARGET,        /* the two overlap, or the destination has a
                                 * record of another shape */
    NV2A_VK_BLIT_DEPTH,         /* a depth buffer under either */
    NV2A_VK_BLIT_RECORD,        /* no record for the destination */
    NV2A_VK_BLIT_REASONS
};

/* Slow calls the executor's thread makes (Nv2aVkStats.slow). */
enum {
    NV2A_VK_SLOW_SUBMIT,        /* vkQueueSubmit, with the window's use of the queue */
    NV2A_VK_SLOW_WAIT,          /* for the card to finish a frame */
    NV2A_VK_SLOW_PIPELINE,      /* a pipeline made while drawing */
    NV2A_VK_SLOW_KINDS
};

/* Their names, for lists. */
const char *nv2a_vk_back_name(unsigned cause);
const char *nv2a_vk_refusal_name(unsigned reason);
const char *nv2a_vk_dropped_name(unsigned reason);
const char *nv2a_vk_blit_name(unsigned reason);

/* Totals since the start, for tools. */
typedef struct {
    unsigned draws, vertices;
    unsigned refused;           /* draws and clears into a target the card
                                 * cannot draw: not drawn */
    unsigned programs;          /* draws whose vertices the GPU transformed */
    unsigned own_programs;      /* those with the program as a shader of its own */
    unsigned specialized_draws; /* draws with a pipeline of their state's own */
    unsigned specialized_pipelines;     /* such pipelines, */
    unsigned specialized_due;   /* and those still to compile */
    unsigned shrunk;            /* those with their shaders cut down to it (nv2a_vk_shrink.h) */
    unsigned waits;             /* in a title's run: draws that waited for a general
                                 * pipeline to compile; from 10 ms each is logged */
    unsigned waits_unlike;      /* of those: none with its shaders was there */
    unsigned long long vertex_bytes;    /* copied for those */
    unsigned long long card_bytes;      /* pages of guest memory copied to the card */
    unsigned flushes;           /* submit and wait for the GPU */
    unsigned touches;           /* by the title's CPU, of guarded pages */
    unsigned reports;           /* visibility tests taken */
    unsigned early;             /* submissions before the flip, for their sake */
    unsigned rhythm_age, rhythm_draws;  /* submissions on the rhythm, by which limit */
    unsigned rhythm_capped;     /* frames whose slots for the rhythm ran out */
    unsigned readbacks;         /* surfaces copied to guest memory */
    unsigned mid_frame;         /* of those, before a flip asked for it */
    unsigned back_by[NV2A_VK_BACK_CAUSES];      /* of readbacks, why */
    unsigned refused_by[NV2A_VK_REFUSALS];      /* times, why */
    unsigned dropped_by[NV2A_VK_DROPPED_REASONS];       /* batches not drawn, why */
    unsigned blits_card;        /* 2D copies done on the card, */
    unsigned blits_memory;      /* and in guest memory; */
    unsigned blit_by[NV2A_VK_BLIT_REASONS];     /* of those, over drawn surfaces, why */
    unsigned surface_uploads, texture_uploads;
    unsigned sampled;           /* stages that sampled a drawn surface on the card */
    unsigned card_copies;       /* surfaces' pixels copied there as they are, */
    unsigned rearranged;        /* or placed by the pass (place.frag) */
    unsigned checked, check_differ;     /* RECOMP_NV2A_VK_CHECK: passes compared with
                                         * the way through guest memory, and not the same */
    unsigned resolved, spread;  /* from several samples to one, and back */
    unsigned long long texture_bytes, hashed_bytes, compared_bytes;
    double wait_ms, readback_ms;
    /* Only timed with RECOMP_NV2A_VK_STATS: */
    double texture_ms;
    double vertex_ms;           /* copying vertices, programs and constants */
    double gpu_ms;              /* busy, by its own clock; 0 if it has none */
    double frame_wait_ms;       /* of wait_ms, for the GPU to finish an earlier frame */
    /* Slow calls on the executor's thread (NV2A_VK_SLOW_*): how many, how
     * long, and how many returned with a D3D kickoff pending (it spun). */
    unsigned slow[NV2A_VK_SLOW_KINDS], slow_kicked[NV2A_VK_SLOW_KINDS];
    double slow_ms[NV2A_VK_SLOW_KINDS];
} Nv2aVkStats;
void nv2a_vk_stats(Nv2aVkStats *out);
/* Whether the shader fades surfaces of 16 bits (RECOMP_NV2A_VK_FADE), and was. */
int nv2a_vk_fade(int on);

#ifdef __cplusplus
}
#endif

#endif
