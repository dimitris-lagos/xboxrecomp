/*
 * NV2A render back-end interface.
 *
 * The pushbuffer executor (nv2a_pb_exec.c) decodes what a title asks the GPU
 * to do. By default it carries that out itself, on the CPU, into guest memory.
 * A game project can instead register a back end -- a D3D11 renderer, say --
 * and the executor hands it the work in already-decoded form:
 *
 *   surface state + clears, triangles (transformed to surface pixels, with
 *   per-vertex colour and texel-space UVs), the texture each batch samples,
 *   and the flip that ends a frame.
 *
 * Everything is called on the NV2A poll thread, one call at a time, so a back
 * end may create its window and device lazily on the first call and pump its
 * window messages from flip().
 *
 * Fixed-function, pre-transformed and vertex-program batches all arrive the
 * same way: the executor transforms fixed-function vertices itself, runs
 * vertex programs on the CPU (nv2a_vsh_interp.c) and clips at the near plane,
 * so a back end only ever sees surface pixels. Blend, depth, alpha, cull and
 * stencil state arrive in Nv2aRenderState.
 *
 * ponytail: register-combiner state and texture stages 1-3 are not passed on:
 * a back end sees stage 0 and the diffuse colour. Extend Nv2aBatch when that
 * matters rather than adding callbacks.
 *
 * A back end that renders on a GPU wants the batch before the CPU has
 * transformed it: nv2a_gpu_backend.h is that interface (vertex arrays,
 * vertex program or fixed-function state, all four texture stages, the
 * combiner registers). It takes precedence over this one.
 */
#ifndef NV2A_BACKEND_H
#define NV2A_BACKEND_H

#include <stdint.h>

/* The colour surface being drawn into, in real (anti-aliased) pixels.
 * aa_sx/aa_sy give the anti-aliasing factor, so width/aa_sx is the logical
 * size the title thinks it renders at (e.g. 640x480). */
typedef struct {
    uint32_t color_va;          /* guest address of pixel (0,0) */
    uint32_t width, height;     /* clip rectangle size, real pixels */
    uint32_t pitch;             /* bytes per row */
    uint32_t bytes_per_pixel;   /* 2 or 4 */
    uint32_t aa_sx, aa_sy;      /* 1 or 2 each */
} Nv2aSurface;

/* A texture as the title programmed it. uv in Nv2aVertex are in texels. */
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

typedef struct {
    float    x, y, z;           /* surface pixels; z as the title produced it */
    float    rhw;               /* 1/w, 1 for pre-transformed batches */
    uint32_t diffuse;           /* 0xAARRGGBB */
    float    u, v;              /* texels */
} Nv2aVertex;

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
    /* SET_ZMIN_MAX_CONTROL: 1 when depth outside the clip range is culled
     * (near/far clipping), 0 when it is clamped or not tested. A sky dome
     * drawn at the far plane relies on the clamp. */
    uint32_t depth_clip;
    /* SET_STENCIL_*: compare function as above; ops GL_KEEP 0x1E00, GL_ZERO 0,
     * GL_REPLACE 0x1E01, GL_INCR 0x1E02, GL_DECR 0x1E03, GL_INVERT 0x150A,
     * GL_INCR_WRAP 0x8507, GL_DECR_WRAP 0x8508. Reset values GL_ALWAYS, masks
     * 0xFF, GL_KEEP. A title can confine a pass to the pixels an earlier pass
     * marked (a full-screen quad that only marked pixels pass); a back end
     * that ignores these draws that pass over the whole surface. */
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_func_mask;
    uint32_t stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
    /* SET_CONTROL0 bit 16 (Z_PERSPECTIVE_ENABLE, D3D's D3DZB_USEW): the depth
     * written is the vertex w interpolated perspective-correctly, in the
     * zeta format's units, instead of z/w. Xbox D3D sets it for a W-buffer. */
    uint32_t z_perspective;
    /* SET_POLY_OFFSET_FILL_ENABLE, SET_POLYGON_OFFSET_SCALE_FACTOR and
     * _BIAS: glPolygonOffset for filled polygons. The depth of each fragment
     * moves by factor * (the polygon's depth slope) + units, units being one
     * step of the zeta format (Z16 or Z24 integer depth). Xbox D3D sets them
     * from D3DRS_ZBIAS / the solid-offset states, so decals and coplanar
     * layers win the depth test against the surface under them. */
    uint32_t poly_offset_fill;
    float    poly_offset_factor, poly_offset_units;
} Nv2aRenderState;

typedef struct {
    const Nv2aVertex  *vertices;    /* triangle list: count is a multiple of 3 */
    uint32_t           count;
    const Nv2aTexture *texture;     /* NULL: untextured */
    const Nv2aRenderState *state;
} Nv2aBatch;

typedef struct {
    /* flags: CLEAR_SURFACE bits (Z 0x1, stencil 0x2, colour 0xF0).
     * zstencil: SET_ZSTENCIL_CLEAR_VALUE (depth in the top 24 bits for Z24S8). */
    void (*clear)(const Nv2aSurface *s, const Nv2aRenderState *rs,
                  uint32_t flags, uint32_t argb, uint32_t zstencil);
    void (*draw)(const Nv2aSurface *s, const Nv2aBatch *b);
    void (*flip)(void);
} Nv2aBackend;

/* Register (or, with NULL, remove) the back end. Call before the title starts
 * submitting work; the executor must also be enabled (RECOMP_PB_EXEC). */
void nv2a_backend_register(const Nv2aBackend *backend);

/* Register a back end that must synchronize a surface into guest memory
 * before the flip's window snapshot or framebuffer dump. present_sync runs
 * synchronously on the executor thread and must complete pending GPU work and
 * readback before returning; it must not present a window. flip still runs
 * after the snapshot and dump. A NULL present_sync disables synchronization;
 * a NULL backend removes both registrations. A later nv2a_backend_register
 * call replaces both registrations. */
void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void));

/* Decode a whole texture to 0xAARRGGBB, row-major, width*height entries.
 * Handles every format the executor can sample (swizzled, linear, DXT).
 * Returns 0 if the format is not supported. */
int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out);

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) values land: the guest VA
 * of the semaphore the title reads GPU progress from (for XDK D3D, the
 * pointer at device+0x30). The executor writes each release there once it
 * has executed everything before it -- which is
 * what lets D3D's fence waits and ring-space checks see real progress.
 *
 * ponytail: the title supplies the address instead of the executor resolving
 * the semaphore context DMA object through RAMIN. */
void nv2a_pb_set_semaphore_target(uint32_t guest_va);

/* The same, asked for by the executor itself: while no target is set, each
 * release (and each kick latch) calls `resolve` on the executor's thread and
 * keeps the first non-zero answer. A title creates its device and submits its
 * first releases at once; a target handed over later from another thread can
 * arrive after them, and a dropped release leaves the title's next fence
 * wait waiting for good. */
void nv2a_pb_set_semaphore_resolver(uint32_t (*resolve)(void));

/* The software methods whose handler looks at nothing but the method's own
 * value: bit n is method n (NO_OPERATION's low five bits). With the pipeline
 * these are raised by the submit thread in their place among the draws, and the
 * decoder goes on. Any other one stops the decoder until everything before it
 * is played and the title's handler has run, as the GPU's FIFO stops: the
 * handler may read registers the push buffer loaded just before, or rewrite
 * what follows. That stop costs up to a whole picture, and the title feels it
 * as one long step and one short one. Which methods are of this kind depends on
 * the D3D library the title links, so the title's project says it; none is the
 * default. */
void nv2a_pb_set_ordered_swmethods(uint32_t mask);

/* A fence wait without spinning: when the walker has already reached a
 * release of `target` or later (wrapping order, as fence times count), wait
 * until the semaphore word holds it, sleeping between writes. The GPU
 * reaching it then needs nothing more from the title. Returns 1 once the
 * word is at or past `target`, 0 when no such release has been walked yet or
 * `timeout_ms` passed: the caller then waits its own way (a title's own fence
 * wait also kicks off unsent work, which this does not). */
int nv2a_pb_semaphore_wait(uint32_t target, unsigned timeout_ms);
/* The same for a release the walker may not have reached yet. The caller has
 * made sure it was kicked off; otherwise only the timeout ends the wait. On a
 * host with one processor a caller that spins instead keeps the walker itself
 * from running until its time slice ends. */
int nv2a_pb_semaphore_wait_sent(uint32_t target, unsigned timeout_ms);
/* Whether the walker has reached a release of `target` or later. */
int nv2a_pb_semaphore_walked(uint32_t target);

#endif /* NV2A_BACKEND_H */
