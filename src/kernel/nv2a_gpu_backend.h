/*
 * NV2A GPU-level back-end interface.
 *
 * nv2a_backend.h hands a back end triangles the executor has already
 * transformed, clipped and reduced to surface pixels on the CPU, with texture
 * stage 0 and the diffuse colour. That keeps the CPU on the hot path: the
 * vertex program still runs per vertex in nv2a_vsh_interp.c. This interface
 * hands over what the title asked the GPU to do instead, one draw batch at a
 * time, so a back end can run the whole pipeline on a real GPU:
 *
 *   - the vertex data as the title laid it out (per-attribute format, stride
 *     and a span of bytes), the indices in draw order and the primitive type;
 *   - how the vertices are transformed: the vertex program (program memory,
 *     start slot, constant file), the fixed-function state (composite and
 *     model-view matrices, lights through the register mirror), or
 *     pre-transformed screen-space positions;
 *   - texture stages 0-3, the raw register-combiner state, the colour and
 *     depth surfaces and the blend/depth/stencil/cull/alpha state;
 *   - clears and the flip that ends a frame.
 *
 * Registering one (nv2a_gpu_backend_register) takes over drawing, clears and
 * presentation: the CPU rasteriser no longer touches guest memory for colour
 * or depth, and the framebuffer window is not fed from guest memory at the
 * flip -- the back end presents. With nothing registered the executor behaves
 * exactly as before. A GPU-level back end takes precedence over an
 * nv2a_backend.h one.
 *
 * Threading and ownership. Every call comes from the thread that executes the
 * pushbuffer (the NV2A poll thread) or, with RECOMP_PB_PIPELINE=1, from the
 * pipeline's submit thread, which gets copies of what the executor would have
 * passed; one at a time, so a back end may create its device lazily on the
 * first call and needs no lock against the executor.
 * Every pointer in a descriptor -- vertex spans, indices, program memory,
 * constants, the register mirror, the combiner state -- is borrowed for the
 * duration of the call only: the title rewrites guest memory and the executor
 * reuses its buffers as soon as the call returns, so a back end copies (or
 * uploads) what it needs before returning and never keeps a pointer.
 *
 * Enum values are the NV2A's own, as in nv2a_backend.h: OpenGL-style blend,
 * compare and stencil enums, NV097 colour-format codes, SET_BEGIN_END
 * primitive numbers (1 points .. 10 polygon).
 */
#ifndef NV2A_GPU_BACKEND_H
#define NV2A_GPU_BACKEND_H

#include <stdint.h>
#include <string.h>            /* memcpy */
#include "nv2a_backend.h"     /* Nv2aRenderState */
#include "nv2a_combiner.h"    /* Nv2aCombiner */

#define NV2A_GPU_ATTRS    16
#define NV2A_GPU_STAGES   4
#define NV2A_GPU_PROGRAM_SLOTS 136
#define NV2A_GPU_CONSTANTS     192
#define NV2A_GPU_REGS     (0x2000 / 4)

/* The colour surface (and its depth/stencil companion) a call renders into.
 * Sizes and the clip are in real pixels: with anti-aliasing the surface is
 * aa_sx x aa_sy times the size the title thinks it renders at. */
typedef struct {
    uint32_t color_va;          /* guest address of pixel (0,0) */
    uint32_t pitch;             /* bytes per row (linear surfaces) */
    uint32_t format;            /* SET_SURFACE_FORMAT as sent */
    uint32_t bytes_per_pixel;   /* 2 or 4 */
    uint32_t width, height;     /* extent drawn so far: clip origin + size */
    uint32_t clip_x, clip_y, clip_w, clip_h;
    /* SET_WINDOW_CLIP_* when the title set one (win_set), real pixels,
     * exclusive ends. It limits draws like the surface clip but says nothing
     * about the surface's size: draws take nv2a_gpu_surface_scissor(). */
    uint32_t win_set, win_x0, win_y0, win_x1, win_y1;
    uint32_t aa_sx, aa_sy;      /* 1 or 2 each */
    /* Swizzled colour surface (format type 2): a render-to-texture target,
     * laid out in Morton order, log2 size in the format word. */
    uint32_t swizzled, swz_width, swz_height;
    uint32_t zeta_va;           /* 0: no depth surface */
    uint32_t zeta_pitch;        /* SET_SURFACE_PITCH bits 16-31 */
    uint32_t zeta_format;       /* 1 Z16, 2 Z24S8 (format bits 4-7) */
    /* flip only: the framebuffer the title's swap asked the display to show
     * (guest VA), 0 when no swap named one. */
    uint32_t scanout_va;
} Nv2aGpuSurface;

/* Where a draw may write: the surface clip and the window clip together, as
 * r = x0, y0, x1, y1 with exclusive ends. Returns 0 when nothing is left. */
static inline int nv2a_gpu_surface_scissor(const Nv2aGpuSurface *s, uint32_t r[4])
{
    r[0] = s->clip_x;
    r[1] = s->clip_y;
    r[2] = s->clip_x + s->clip_w;
    r[3] = s->clip_y + s->clip_h;
    if (s->win_set) {
        if (s->win_x0 > r[0]) r[0] = s->win_x0;
        if (s->win_y0 > r[1]) r[1] = s->win_y0;
        if (s->win_x1 < r[2]) r[2] = s->win_x1;
        if (s->win_y1 < r[3]) r[3] = s->win_y1;
    }
    return r[0] < r[2] && r[1] < r[3];
}

/* One vertex attribute. `data` points at the element of vertex `first`
 * (Nv2aGpuDraw) and `span` bytes are readable from there; element i of the
 * batch is at data + i * stride. type/size are the NV097
 * SET_VERTEX_DATA_ARRAY_FORMAT fields (0 D3DCOLOR, 1 signed short normalised,
 * 2 float, 4 unsigned byte normalised, 5 signed short, 6 packed 11:11:10);
 * nv2a_gpu_attr_decode() reads one the way the CPU path does.
 * data == NULL: the attribute has no usable array and every vertex reads
 * `current` -- the value SET_VERTEX_DATA* left, as the hardware does. */
typedef struct {
    uint32_t       type, size, stride;
    const uint8_t *data;
    uint32_t       span;
    uint32_t       guest_va;    /* where data lives in guest memory; 0 for
                                 * inline and immediate-mode batches */
    float          current[4];
} Nv2aGpuAttr;

/* One texture stage as the title programmed it. */
typedef struct {
    uint32_t valid;             /* the executor can sample it (image present) */
    uint32_t enabled;           /* SET_TEXTURE_CONTROL0 enable bit */
    uint32_t offset;            /* guest address of texel (0,0) */
    uint32_t width, height;
    uint32_t pitch;             /* linear formats only */
    uint32_t color;             /* NV097 colour-format code */
    uint32_t normalized;        /* coordinates in [0,1] (swizzled, DXT) rather
                                 * than in texels (linear) */
    uint32_t levels;            /* mip levels stored */
    uint32_t cube;
    uint32_t depth;             /* slices of a volume texture; 1 otherwise */
    uint32_t bytes;            /* guest bytes the image (all levels, faces)
                                 * occupies: what a cache hashes */
    uint32_t addr_u, addr_v, addr_p;    /* 1 wrap, 2 mirror, 3 clamp, 4 border */
    uint32_t filter;            /* SET_TEXTURE_FILTER as sent */
    uint32_t border, border_color;      /* colour; FORMAT selects it */
    uint32_t palette;           /* guest address of the CLUT (P8), 0 none */
    uint32_t format_raw, control0, control1;    /* the registers as sent */
} Nv2aGpuTexture;

enum {
    NV2A_GPU_XF_PROGRAM = 1,    /* the title's vertex program */
    NV2A_GPU_XF_FIXED   = 2,    /* fixed-function transform and lighting */
    NV2A_GPU_XF_SCREEN  = 3     /* attribute 0 already in logical pixels */
};

/* How the batch's vertices reach the screen.
 *
 * PROGRAM: run `program` from `program_start` against `constants`, with the
 * semantics of nv2a_vsh_interp.c. oPos comes out in logical surface pixels
 * (x, y), depth units (z) and the clip-space w, because Xbox D3D appends the
 * viewport transform to every program.
 *
 * FIXED: clip = composite * position; screen = clip.xyz / clip.w + c[59];
 * lighting (when `lighting`) as in the executor's lit_color(), from the
 * register mirror; diffuse otherwise from attribute `color_attr`, texture
 * coordinates for stage 0 from `texcoord_attr` and 1-3 from attributes 10-12.
 *
 * SCREEN: attribute 0 is (x, y, z) in logical pixels; colour and stage-0
 * coordinates as for FIXED. */
typedef struct {
    uint32_t        mode;                               /* NV2A_GPU_XF_* */
    const uint32_t (*program)[4];                       /* NV2A_GPU_PROGRAM_SLOTS */
    uint32_t        program_start;
    const float   (*constants)[4];                      /* NV2A_GPU_CONSTANTS */
    uint32_t        program_writes_constants;           /* _CXT_WRITE_EN set */
    /* With constants_gen_ok, a number that changes whenever any constant
     * does (nv2a_vsh_constant_generation): equal numbers, equal constants,
     * so a back end need not compare the 3 KB. Without it, compare. */
    uint32_t        constants_gen, constants_gen_ok;
    /* The same for the program's words; 0 when unknown. */
    uint32_t        program_gen;
    const float    *composite;                         /* 16 floats, rows */
    float           viewport_offset[4];                 /* c[59] */
    uint32_t        color_attr, texcoord_attr;
    uint32_t        lighting;                           /* SET_LIGHTING_ENABLE
                                                         * and a normal array */
    uint32_t        flip_normals;                       /* RECOMP_FFP_FLIP_NORMALS */
} Nv2aGpuTransform;

typedef struct {
    uint32_t           primitive;       /* SET_BEGIN_END */
    const uint32_t    *indices;         /* vertex numbers, in draw order */
    const uint16_t    *indices16;       /* or here, all of them, and `indices` is
                                         * NULL: only to a back end with
                                         * narrow_indices */
    uint32_t           index_list;      /* they are all of a list the title sent
                                         * by name (nv2a_index_lists.h): equal
                                         * names, equal indices, `first` and
                                         * count, while index_gen is equal too.
                                         * 0: they are not */
    uint32_t           index_gen;       /* counts the lists' copies: a name
                                         * comes back after a million of them */
    uint32_t           index_count;
    uint32_t           first;           /* lowest vertex number used */
    uint32_t           vertex_count;    /* highest - lowest + 1 */
    Nv2aGpuAttr        attr[NV2A_GPU_ATTRS];
    Nv2aGpuTransform   xf;
    Nv2aGpuTexture     tex[NV2A_GPU_STAGES];
    /* Without combiners (phase A of the D3D11 back end), the CPU path's
     * stand-in: stage 0 texel * diffuse when `textured`, else diffuse. */
    uint32_t           textured;
    const Nv2aCombiner *combiner;       /* raw combiner registers */
    uint32_t           combiner_active; /* the title has programmed them */
    const Nv2aRenderState *state;
    const uint32_t    *regs;            /* Kelvin register mirror, last value
                                         * written to every 3D-class method:
                                         * fog, lights, texgen, anything the
                                         * fields above do not decode yet */
    /* Equal for two draws when no state method changed a value between them
     * (only geometry did); 0 when unknown. A back end may then reuse what it
     * set up for the earlier draw. */
    uint32_t           state_gen;
    /* As state_gen, but a new vertex program or constant leaves it alone:
     * equal for two draws whose registers (textures, combiners, render state)
     * are the same. Most draws change only the object's constants. 0 unknown. */
    uint32_t           regs_gen;
} Nv2aGpuDraw;

/* What CLEAR_SURFACE asked for. flags are its bits (Z 0x1, stencil 0x2,
 * colour 0xF0 as R 0x10 G 0x20 B 0x40 A 0x80); argb SET_COLOR_CLEAR_VALUE;
 * zstencil SET_ZSTENCIL_CLEAR_VALUE (Z24S8: depth in bits 8-31, stencil in
 * 0-7; Z16: depth in 0-15). x0..y1 is the rectangle (exclusive ends, real
 * pixels) the CPU path clears: CLEAR_RECT, within the clip unless the surface
 * is swizzled; the clip while the title has sent no CLEAR_RECT. */
typedef struct {
    uint32_t flags, argb, zstencil;
    uint32_t x0, y0, x1, y1;
} Nv2aGpuClear;

typedef struct {
    void (*clear)(const Nv2aGpuSurface *s, const Nv2aRenderState *rs,
                  const Nv2aGpuClear *c);
    void (*draw)(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d);
    /* FLIP_STALL: `front` is the surface that has just been finished (the
     * largest one drawn since the last flip); front->scanout_va, when set, is
     * the framebuffer the title swapped to, which a back end presents. */
    void (*flip)(const Nv2aGpuSurface *front);
    /* The title's CPU is about to read what was drawn (nv2a_cpu_read.h). A
     * back end has one of the two, or neither (NULL) and guest memory stays
     * as it is. Everything drawn before the call counts.
     *
     * read: pixels [x, x + w) x [y, y + h) of the colour surface at color_va
     * as 0xAARRGGBB rows, in the surface's real pixels whatever the internal
     * resolution; 1 when they are in `argb`. The caller packs them.
     * store: for a back end that keeps guest memory in step itself, write what
     * it drew in [va, va + bytes) there, in the surfaces' own layout. */
    int (*read)(uint32_t color_va, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                uint32_t *argb);
    void (*store)(uint32_t va, uint32_t bytes);
    /* Set: draw() takes a batch whose indices fit 16 bits in indices16, as
     * the title sent them. */
    int narrow_indices;
#define NV2A_GPU_NARROW_INDICES 1
    /* Set, beside narrow_indices: the title may name lists it sent before
     * instead of sending them again. */
    int index_lists;
#define NV2A_GPU_INDEX_LISTS 1
    /* Set: both of these also hold for draws from the pipeline's submit
     * thread. A list stays as it is until the draws that name it are done. */
    int any_thread;
#define NV2A_GPU_ANY_THREAD 1
} Nv2aGpuBackend;

/* Register (or, with NULL, remove) the GPU-level back end. Call before the
 * title starts submitting work; the executor must be enabled (RECOMP_PB_EXEC).
 *
 * Once the pipeline's submit thread runs, this only leaves the wish, from
 * whatever thread: the executor takes it up before its next draw, clear or
 * flip, after everything sent before has been played to the old back end.
 * Whoever wants to take a back end down registers NULL and lets the executor
 * come to that point; after it nothing calls the old one any more, nothing
 * waits in the ring and nothing reads a kept index list. */
void nv2a_gpu_backend_register(const Nv2aGpuBackend *backend);
const Nv2aGpuBackend *nv2a_gpu_backend_current(void);

/* Told, on the executor's thread, that the back end has drawn colour into `s`
 * within r (x0, y0, x1, y1, real pixels, exclusive ends): at a clear, and at
 * the first draw after the surface or its clip changed, not at every draw.
 * nv2a_gpu_drawn_again: the next draw counts as such a first one. */
void nv2a_gpu_drawn_observer(void (*fn)(const Nv2aGpuSurface *s, const uint32_t r[4]));
void nv2a_gpu_drawn_again(void);

/* Decode level 0 (face 0) of a texture stage to 0xAARRGGBB, row-major,
 * width*height entries, through the executor's own sampler -- every format
 * the CPU path can sample, identically. Returns 0 if the format is not
 * supported. Call from the executor's thread (it is the one that owns the
 * sampler's caches). */
int nv2a_gpu_decode_texture(const Nv2aGpuTexture *tex, uint32_t *argb_out);
/* Mip level `level` (< tex->levels) the same way: argb_out holds
 * max(width >> level, 1) * max(height >> level, 1) * max(depth >> level, 1). */
int nv2a_gpu_decode_texture_level(const Nv2aGpuTexture *tex, uint32_t level,
                                  uint32_t *argb_out);
/* Cube textures: face `face` (0..5: +X -X +Y -Y +Z -Z) of level 0, and the
 * bytes from one face to the next in guest memory. */
int nv2a_gpu_decode_texture_face(const Nv2aGpuTexture *tex, uint32_t face,
                                 uint32_t *argb_out);
uint32_t nv2a_gpu_texture_face_stride(const Nv2aGpuTexture *tex);
/* Bytes of level 0 alone (no smaller levels, no face alignment). */
uint32_t nv2a_gpu_texture_level0_bytes(const Nv2aGpuTexture *tex);

/* One element of an attribute as floats, missing components (0, 0, 0, 1).
 * Returns 0 for a type the executor does not decode (out stays 0,0,0,1).
 * Shared by the CPU path and back ends so the two cannot disagree. */
static inline int nv2a_gpu_attr_decode(uint32_t type, uint32_t size,
                                       const uint8_t *p, float out[4])
{
    uint32_t i, n = size < 4 ? size : 4;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (type) {
    case 0:                                  /* D3DCOLOR */
        /* A DWORD 0xAARRGGBB, so little-endian bytes are B,G,R,A -- not the
         * component order of every other format here. Returned as R,G,B,A so
         * callers need not know which format the title chose. */
        out[0] = (float)p[2] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
        return 1;
    case 2:                                  /* float */
        for (i = 0; i < n; i++) {
            float f;
            memcpy(&f, p + 4 * i, 4);
            out[i] = f;
        }
        return 1;
    case 4:                                  /* unsigned byte, normalised */
        for (i = 0; i < n; i++)
            out[i] = (float)p[i] / 255.0f;
        return 1;
    /* The formats 3D geometry uses and screen-space quads never did. */
    case 1:                                  /* signed short, normalised */
        for (i = 0; i < n; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = (float)s / 32767.0f;
        }
        return 1;
    case 5:                                  /* signed short, as is */
        for (i = 0; i < n; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = (float)s;
        }
        return 1;
    case 6: {                                /* packed 11:11:10 normal */
        uint32_t v;
        memcpy(&v, p, 4);
        out[0] = (float)((int32_t)(v << 21) >> 21) / 1023.0f;
        out[1] = (float)((int32_t)(v << 10) >> 21) / 1023.0f;
        out[2] = (float)((int32_t)v >> 22) / 511.0f;
        return 1;
    }
    default:
        return 0;
    }
}

/* Bytes one element of an attribute occupies, as nv2a_gpu_attr_decode reads
 * it: what a bounds check must cover. */
static inline uint32_t nv2a_gpu_attr_bytes(uint32_t type, uint32_t size)
{
    uint32_t n = size < 4 ? size : 4;

    switch (type) {
    case 0: case 6: return 4;
    case 1: case 5: return 2u * n;
    case 4:         return n;
    default:        return 4u * n;
    }
}

/* Whether a texture of this colour format can be a surface the GPU drew. A
 * back end finds a render target by its address; memory a title has since
 * reused for a palettised, DXT or YUV image is not one, since the NV2A draws
 * none of those formats. */
static inline int nv2a_gpu_texture_may_be_target(uint32_t color)
{
    switch (color) {
    case 0x0B:                                  /* P8 */
    case 0x0C: case 0x0E: case 0x0F:            /* DXT1, DXT2/3, DXT4/5 */
    case 0x24: case 0x25:                       /* YUY2, UYVY */
        return 0;
    default:
        return 1;
    }
}

/* Whether a colour format of the RGB kind has no alpha bits: the texture unit
 * then hands the combiners alpha 1, whatever the memory (or a render target
 * sampled in its place) holds in the unused bits. A title can draw a scene
 * into a surface, alpha included, and read it back as X8R8G8B8. */
static inline int nv2a_gpu_texture_alpha_is_one(uint32_t color)
{
    switch (color) {
    case 0x03: case 0x1C:                       /* X1R5G5B5 */
    case 0x05: case 0x11:                       /* R5G6B5 */
    case 0x07: case 0x1E:                       /* X8R8G8B8 */
        return 1;
    default:
        return 0;
    }
}

#endif /* NV2A_GPU_BACKEND_H */
