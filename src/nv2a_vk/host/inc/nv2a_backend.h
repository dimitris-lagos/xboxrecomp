/*
 * NV2A render back end: the one table (docs/technical/nv2a-backend-interface.md).
 *
 * The pushbuffer executor (nv2a_pb_exec.c) decodes what a title asks the GPU
 * to do and hands it to the registered back end: each batch as the title sent
 * it (where the vertices are, the indices, the state as programmed), each
 * clear, each 2D copy and each flip. There are two, built with the toolkit: the
 * software one (a CPU rasteriser, into guest memory) and the Vulkan renderer
 * (src/nv2a_vk). One is in use at a time, and until one is registered nothing
 * is drawn.
 *
 * A back end asks the toolkit for what it needs through
 * nv2a_backend_services.h, and through nothing else.
 *
 * Threads: every callback but memory_freed runs on the executor's thread, one
 * call at a time, and the next command waits for it. Every pointer is valid
 * for the call only. Once a call returns, the title may be told the GPU is
 * past it and reuse its vertices and textures, so a back end that records for
 * later copies what it has not read yet.
 *
 * Guest memory: guest memory holds what was drawn in a range before anything
 * outside the back end reads it. A back end that keeps newer pixels than guest
 * memory (on a card) meets this by writing them back on its own (when, it
 * decides: the Vulkan renderer's copy-back modes), when sync() asks, or when
 * the page guard reports a read (guest_guard.h). memory_freed() and blit() say
 * that guest memory changed under it.
 */
#ifndef NV2A_BACKEND_H
#define NV2A_BACKEND_H

#include <stdint.h>
#include "nv2a_combiner.h"
#include "nv2a_vsh_interp.h"

/* This runtime has a table of its own by this name (src/kernel/nv2a_backend.h);
 * the renderer registers with host/nv2a_vk_host.c instead. */
#define nv2a_backend_register nv2a_vk_host_table

/* A texture as the title programmed it. */
typedef struct {
    uint32_t offset;            /* guest address of texel (0,0) */
    uint32_t width, height;
    uint32_t pitch;             /* linear formats only */
    uint32_t color;             /* NV097 colour-format code */
    uint32_t addr_u, addr_v;    /* NV097 wrap mode per axis (1 wrap, 3 clamp) */
    /* Mip levels stored after level 0 (the format word's MIPMAP_LEVELS; 1 for
     * a linear texture) and the raw SET_TEXTURE_FILTER word (MIN in bits
     * 16-23). A back end that ignores them samples level 0. */
    uint32_t levels, filter;
} Nv2aTexture;

/* Render state as the title set it, in NV2A's own (OpenGL) enum values:
 * blend factors GL_ZERO/GL_ONE/0x300..0x308/0x8001..0x8004, equations
 * GL_FUNC_ADD 0x8006 etc., compare functions GL_NEVER 0x200 .. GL_ALWAYS 0x207.
 * color_mask uses NV2A's bytes: A 0x01000000, R 0x00010000, G 0x100, B 0x1. */
typedef struct {
    uint32_t blend_enable, blend_src, blend_dst, blend_eq, blend_color;
    uint32_t alpha_test_enable, alpha_func, alpha_ref;   /* ref 0..255 */
    uint32_t depth_test_enable, depth_func, depth_write;
    uint32_t color_mask;
    uint32_t cull_enable, cull_face, front_face;
    uint32_t zeta_va;                                    /* 0: no depth surface */
    float    depth_min, depth_max;                       /* SET_CLIP_MIN/MAX */
    /* SET_STENCIL_*: compare function as above; ops GL_KEEP 0x1E00, GL_ZERO 0,
     * GL_REPLACE 0x1E01, GL_INCR 0x1E02, GL_DECR 0x1E03, GL_INVERT 0x150A,
     * GL_INCR_WRAP 0x8507, GL_DECR_WRAP 0x8508. Reset values GL_ALWAYS, masks
     * 0xFF, GL_KEEP. A title can confine a pass to the pixels an earlier pass
     * marked (a full-screen quad that only marked pixels pass); a back end
     * that ignores these draws that pass over the whole surface. */
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_func_mask;
    uint32_t stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
} Nv2aRenderState;

/* What is being drawn into. */
typedef struct {
    uint32_t color_va, zeta_va;         /* guest addresses; 0: none bound */
    uint32_t color_pitch, zeta_pitch;   /* bytes per row */
    uint32_t format;                    /* SET_SURFACE_FORMAT as sent: colour
                                         * 0-3, zeta 4-7, type 8-11 (2 is
                                         * swizzled), anti-aliasing 12-15,
                                         * log2 width 16-23, height 24-31 */
    uint32_t bytes_per_pixel;           /* of the colour surface */
    uint32_t clip_x, clip_y, clip_w, clip_h;   /* real (anti-aliased) pixels */
    uint32_t aa_sx, aa_sy;              /* 1 or 2 each */
} Nv2aTarget;

/* One vertex attribute. size 0: no array, every vertex reads `current`. */
typedef struct {
    uint32_t offset;                    /* of element 0: a guest address, or
                                         * bytes into inline_data */
    uint32_t type, size, stride;        /* SET_VERTEX_DATA_ARRAY_FORMAT's:
                                         * type 0 D3DCOLOR, 1 s16 normalised,
                                         * 2 float, 4 u8 normalised, 5 s16,
                                         * 6 packed 11:11:10 */
    float    current[4];
} Nv2aBatchAttr;

typedef struct {
    Nv2aTexture t;                      /* offset, size, format, wrap, levels */
    uint32_t    palette;                /* guest address of the CLUT */
    uint32_t    border;                 /* SET_TEXTURE_BORDER_COLOR */
    int         border_color;           /* BORDER reads `border` */
    int         cube;
    int         valid;                  /* 0: nothing the stage could sample */
} Nv2aBatchTexture;

typedef enum {
    NV2A_TRANSFORM_PROGRAM = 0,         /* the vertex program below */
    NV2A_TRANSFORM_FIXED,               /* fixed function: matrices and
                                         * lighting are in `regs` */
    NV2A_TRANSFORM_NONE                 /* positions are logical pixels */
} Nv2aTransform;

typedef struct {
    uint32_t        prim;               /* SET_BEGIN_END: 1 points .. 10
                                         * polygon */
    const uint32_t *indices;
    uint32_t        index_count;        /* 1 or more */
    uint32_t        index_first;        /* element 0 of the arrays is this vertex */
    uint32_t        index_span;         /* and every index is within this many from it,
                                         * the first and last used; 0: not known */
    const Nv2aBatchAttr *attrs;         /* 16 */
    const void     *inline_data;        /* NULL: attribute offsets are guest
                                         * addresses */
    uint32_t        inline_bytes;

    Nv2aTransform   transform;
    /* Vertex program memory and constants, whole. A revision changes whenever
     * the contents may have; equal revisions mean equal contents. */
    const uint32_t (*program)[4];       /* NV2A_VSH_SLOTS */
    uint32_t        program_start;
    uint32_t        program_revision;
    const float   (*constants)[4];      /* NV2A_VSH_CONSTANTS */
    uint32_t        constants_revision;

    const Nv2aBatchTexture *textures;   /* 4 */
    const Nv2aCombiner     *combiner;   /* NULL: the title never set them up */
    const Nv2aRenderState  *state;
    const Nv2aTarget       *target;

    /* The 3D class's methods 0x0000-0x1FFC, the last value sent to each,
     * indexed by method / 4: whatever has no field above. */
    const uint32_t *regs;
} Nv2aRawBatch;

typedef struct {
    uint32_t flags;                     /* CLEAR_SURFACE: Z 0x1, stencil 0x2,
                                         * colour 0xF0 */
    uint32_t argb, zstencil;            /* the clear values as sent */
    int      rect_set;                  /* the rectangle below was sent */
    uint32_t rect_h, rect_v;            /* SET_CLEAR_RECT_*: first | last << 16,
                                         * inclusive, as sent */
    const uint32_t *regs;               /* Nv2aRawBatch's */
} Nv2aRawClear;

/* A visibility test's answer, as the title asked for it (GET_REPORT). */
typedef struct {
    uint32_t va;                        /* 16 bytes of guest memory */
    uint64_t time;
    uint32_t pixels;                    /* counted by the software back end
                                         * since the last CLEAR_REPORT_VALUE */
} Nv2aReport;

/* A 2D copy (IMAGE_BLIT, SRCCOPY), its addresses resolved: h rows of `row`
 * bytes, from guest address src to dst. */
typedef struct {
    uint32_t src, dst, spitch, dpitch, row, h;
} Nv2aBlit;

/* What a flip hands the back end. The executor fills it and may add fields at
 * the end; it is good for the call only. */
typedef struct Nv2aPresent {
    uint32_t va;        /* the surface to show; 0: none */
    uint32_t pitch;
    uint32_t aa_sy;     /* its vertical anti-aliasing factor, 1 or 2 */
} Nv2aPresent;

/* Both back ends fill in every function. */
typedef struct Nv2aBackend {
    /* A batch, and a clear (Nv2aRawClear.flags says of what). */
    void (*draw)(const Nv2aRawBatch *b);
    void (*clear)(const Nv2aTarget *t, const Nv2aRenderState *rs,
                  const Nv2aRawClear *c);
    /* A 2D copy: the back end's surfaces may be newer than guest memory. */
    void (*blit)(const Nv2aBlit *b);

    /* The frame is done: a back end with a window of its own shows it there.
     * Nothing comes back: who draws the window is settled when the back end
     * starts, and a reader of the pixels asks with sync(). Returns without
     * waiting for the vblank. */
    void (*flip)(const Nv2aPresent *p);

    /* Guest memory must hold what was drawn in [va, va + bytes) before this
     * returns: something outside the back end is about to read it. */
    void (*sync)(uint32_t va, uint64_t bytes);
    /* The title freed contiguous memory: whatever the back end keeps by these
     * guest addresses (textures, surfaces) is no longer what is there. Called
     * on the thread that freed it, any thread, while others may be drawing. */
    void (*memory_freed)(uint32_t va, uint32_t bytes);

    /* Visibility tests: pixels that pass every test of batches drawn while
     * regs[0x17CC / 4] (SET_ZPASS_PIXEL_COUNT_ENABLE) is not 0. Clears do not
     * count.
     * report_clear: the count starts at 0 again.
     * report: nonzero if the back end answers, with nv2a_batch_report() on any
     * thread, once it has the count: pixels plus its own. Until then the title
     * sees the test unfinished, and it may wait. 0: answered by the executor,
     * with pixels.
     * idle: a report was taken, and every command the title sent so far has
     * been carried out. It may be waiting for the answer. */
    void (*report_clear)(void);
    int  (*report)(const Nv2aReport *r);
    void (*idle)(void);
    /* The walk found nothing new on this pass. Called often, from the thread
     * that walks: return at once unless there is something to do. */
    void (*poll)(void);

    /* 1: it draws from the executor's own state and not from what it is
     * handed (the software back end). So each immediate vertex carries all 16
     * attributes, and it notes itself which surface it drew into. */
    int reads_executor;
} Nv2aBackend;

/* The back end in use from now on, in place of the one before. The table is
 * kept by address. Call while the title submits no work. */
void nv2a_backend_register(const Nv2aBackend *backend);

/* Draws nothing: in use until another is registered, and a start for a table
 * that has only some of the functions. */
const Nv2aBackend *nv2a_backend_none(void);

/* The software back end, in a build that has nv2a_soft.c, and what a message
 * about Vulkan missing says of it. */
#if defined(XBOXRECOMP_NV2A_SOFT)
const Nv2aBackend *nv2a_backend_software(void);
#define NV2A_OR_THE_CPU " RECOMP_NV2A_VK=0 draws on the CPU."
#else
#define NV2A_OR_THE_CPU ""
#endif

#endif /* NV2A_BACKEND_H */
