/**
 * Execute the parts of the title's pushbuffer that produce visible pixels.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; without
 * something consuming them the framebuffer stays whatever it was, which is how
 * a fully booted title renders a black screen. This walks the same command
 * stream nv2a_pb_scan.c surveys and carries out the subset that decides what is
 * on screen: which surface is being drawn into, and clearing it.
 *
 * It also rasterises geometry, but only the part that can be drawn honestly:
 * batches whose attribute 0 is already in screen space, flat-shaded, straight
 * into the same guest framebuffer the clear writes. Titles draw their UI, HUD
 * and 2D overlays that way, so it is the first geometry to appear. Batches that
 * need a vertex program executed are counted and skipped rather than drawn
 * somewhere wrong -- see raster_batch(). Texturing, depth and vertex programs
 * are still a renderer, not a command decoder; the upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c.
 *
 * A back end can take the drawing over: nv2a_backend.h receives the
 * triangles this file has transformed, nv2a_gpu_backend.h the batch as the
 * title described it, for a GPU to transform and draw (src/video/nv2a_d3d11.c,
 * RECOMP_NV2A_BACKEND=d3d11).
 *
 * Everything this does not handle is counted and ranked by
 * nv2a_pb_exec_report(), so what remains is a list rather than a guess.
 *
 * Enabled with RECOMP_PB_EXEC. RECOMP_RASTER_TEST draws one known triangle
 * after every clear, which separates "the pixel path is broken" from "the title
 * has not given us any vertices". RECOMP_FB_DUMP=<prefix> writes the surface to
 * <prefix>NNN.bmp, so the result can be looked at without a display.
 */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel.h"   /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "xbox_memory_layout.h"   /* xbox_Nv2aFrameCounterFlip */
#include "nv2a_flip_hold.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include "platform/recomp_snapshot_hook.h"   /* recomp_snapshot_note_frame */
#include "../platform/host_thread_name.h"
#include "../platform/host_sampler.h"     /* host_stacks_log */
#if !defined(_WIN32)
#include <pthread.h>              /* the raster worker pool */
#include <unistd.h>               /* sysconf(_SC_NPROCESSORS_ONLN) */
#endif
/* The swizzle decoder the D3D8 layer already uses -- one implementation of
 * Morton order, not a second one that can disagree with it. */
#include "../d3d/d3d8_swizzle.h"
#include "nv2a_vsh_interp.h"
#include "nv2a_combiner.h"
#include "nv2a_backend.h"
#include "nv2a_gpu_backend.h"
#include "nv2a_dxt.h"
#include "nv2a_index_range.h"
#include "nv2a_index_lists.h"
#if defined(_WIN32)
#include <windows.h>
#define NV_TLS __declspec(thread)
#else
#define NV_TLS __thread
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The host pointer of a guest address. base + va on a 64-bit host; on a
 * 32-bit host with the address mask the windows above RAM are folded or
 * relocated, so a plain sum would wrap (XBOX_HOST_ADDR). */
static inline uint8_t *pb_host(uint32_t va)
{
    return (uint8_t *)XBOX_HOST_ADDR(va);
}

extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowSetAA(uint32_t sy);
extern uint32_t xbox_Nv2aFenceWordVa(void);
extern int nv2a_pb_dma_walk(void);   /* nv2a_pb_scan.c: RECOMP_PB_WALK=dma */
extern void xbox_FramebufferWindowStart(void);
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;

/* Would writing this surface land on the title's own image?
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset within the colour DMA object,
 * not a guest virtual address, and this executor has always used it as one.
 * That is harmless while the two happen to agree and catastrophic when they do
 * not: the Xbox Dashboard names surface 0x00088000 at 1280x960x4, so clearing
 * it wrote 4.9 MB of opaque black from 0x00088000 to 0x00538000 -- straight
 * over its own code, its D3D context at 0x000BBFC0 and the register-block
 * pointer at 0x000BE2C4. The symptom was a title that submitted one perfect
 * frame and then spun forever in a pushbuffer-full loop, three layers away,
 * with every D3D global reading 0xFF000000: the clear colour.
 *
 * So refuse, and say so. Getting the address right needs the DMA object base
 * this ignores (NV097_SET_CONTEXT_DMA_COLOR); until that exists, writing
 * nothing is strictly better than writing over the guest, and a title that
 * cannot draw is easier to debug than one that has been overwritten.
 */
static int guest_span_ok(uint64_t addr, uint32_t bytes);

static int surface_hits_image(uint32_t base, uint32_t bytes)
{
    if (!bytes)
        return 0;
    /* The thread stacks sit just above the image. No surface lives there, so
     * a DMA offset that reads as a VA in that range is just as wrong as one
     * that lands on the image. */
    if (base < XBOX_HEAP_BASE && (uint64_t)base + bytes > XBOX_STACK_BASE)
        return 1;
    /* And anything that is not guest memory at all: a clear wrote to
     * 0xC532311B, an offset that names no memory the guest owns. */
    if (!guest_span_ok(base, bytes))
        return 1;
    if (!g_xbox_image_hi)
        return 0;
    return base < g_xbox_image_hi && base + bytes > g_xbox_image_lo;
}

/* Where a DMA-object offset actually lives.
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset inside the colour DMA object,
 * and for a framebuffer that object covers physical memory -- so the offset
 * is a physical address, not a guest VA. Those are the same number in this
 * runtime, which is why treating it as a VA works until it does not: on
 * hardware the image is mapped at VA 0x00010000 from arbitrary physical
 * pages, so a framebuffer at physical 0x84000 does not overlap it. Here it
 * would.
 *
 * The title tells us which it is by where it allocated. Half-Life 2's
 * framebuffer comes from MmAllocateContiguousMemory, which this runtime
 * serves from the window at XBOX_CONTIG_BASE, so physical P is visible at
 * XBOX_CONTIG_BASE + P -- clear of the image, and the same bytes the title's
 * own writes and the framebuffer window reach.
 *
 * So: use the offset as a VA when that is credible, and fall back to the
 * physical mirror exactly when it is not. Titles whose surfaces already sit
 * in ordinary RAM (Wreckless renders to the tiled alias of physical
 * 0x01954000) keep the first path and are unaffected.
 */
static uint32_t dma_resolve(uint32_t offset)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);

    /* Did this runtime hand the offset out as contiguous memory? Then the
     * bytes live in the window, and that is not a guess: the arena is a bump
     * allocator from XBOX_CONTIG_BASE, so everything below its high-water
     * mark is memory some MmAllocateContiguousMemory call returned. The
     * title's own writes go through the window, so the executor's must too.
     *
     * Checking this BEFORE the image test is the whole point. The image test
     * only catches an offset that would land on the title's code, and whether
     * it does is an accident of where the image happens to end: Half-Life 2's
     * colour surface is physical 0x00A6C000, which clears the image by 700 KB.
     * So it looked like an ordinary VA, and the executor cleared 1.2 MB of
     * black straight through the guest heap -- which faulted the title three
     * frames later on a pointer that had been overwritten, while the real
     * framebuffer at 0x80A6C000 stayed untouched and the screen stayed black. */
    if (offset < xbox_ContiguousAllocatedBytes())
        return XBOX_CONTIG_BASE + offset;
    if (!surface_hits_image(offset, 1))
        return offset;
    if ((uint64_t)offset < XBOX_CONTIG_SIZE)
        return XBOX_CONTIG_BASE + offset;
    return offset;                         /* nothing better to offer */
}

static int surface_write_refused(uint32_t base, uint32_t bytes, const char *what)
{
    static int said;

    if (!surface_hits_image(base, bytes))
        return 0;
    if (!said) {
        said = 1;
        fprintf(stderr,
                "  [GPU] REFUSING to %s surface 0x%08X..0x%08X: that overlaps "
                "the loaded image (0x%08X..0x%08X), a thread stack, or is "
                "outside guest memory.\n"
                "  [GPU]   SET_SURFACE_COLOR_OFFSET is a DMA-object offset, not "
                "a guest VA, and this executor treats it as one. Writing here "
                "would destroy the title's own code and globals.\n",
                what, base, base + bytes, g_xbox_image_lo, g_xbox_image_hi);
        fflush(stderr);
    }
    return 1;
}

/* NV097 methods this executor acts on. */
/* Blending. The pair this title programs, read from its own pushbuffer
 * rather than guessed: BLEND_ENABLE written 1168 times and left on,
 * SFACTOR 0x0302 (SRC_ALPHA) and DFACTOR 0x0303 (ONE_MINUS_SRC_ALPHA).
 * ALPHA_TEST_ENABLE is written 390 times and left at zero, so this is
 * blending and not an alpha test. */
#define NV097_SET_BLEND_ENABLE            0x0304
#define NV097_SET_BLEND_FUNC_SFACTOR      0x0344
#define NV097_SET_BLEND_FUNC_DFACTOR      0x0348
#define NV_BLEND_SRC_ALPHA                0x0302
#define NV_BLEND_ONE_MINUS_SRC_ALPHA      0x0303
#define NV097_SET_BLEND_COLOR             0x034C
#define NV097_SET_BLEND_EQUATION          0x0350

#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200
#define NV097_SET_SURFACE_CLIP_VERTICAL   0x0204
#define NV097_SET_WINDOW_CLIP_TYPE        0x02B4
#define NV097_SET_WINDOW_CLIP_HORIZONTAL  0x02C0   /* eight, to 0x02DC */
#define NV097_SET_WINDOW_CLIP_VERTICAL    0x02E0   /* eight, to 0x02FC */
#define NV097_SET_SURFACE_FORMAT          0x0208
#define NV097_SET_SURFACE_PITCH           0x020C
#define NV097_SET_SURFACE_COLOR_OFFSET    0x0210
#define NV097_SET_COLOR_CLEAR_VALUE       0x1D90
#define NV097_CLEAR_SURFACE               0x1D94
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720   /* +i*4, 16 attributes */
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760   /* +i*4 */
#define NV097_SET_BEGIN_END               0x17FC
#define NV097_SET_TEXTURE_OFFSET          0x1B00   /* +i*0x40 */
#define NV097_SET_TEXTURE_FORMAT          0x1B04
#define NV097_SET_TEXTURE_PALETTE         0x1B20   /* offset | size<<2 | dma */
#define NV097_SET_TEXTURE_ADDRESS         0x1B08
#define NV097_SET_TEXTURE_CONTROL1        0x1B10
#define NV097_SET_TEXTURE_IMAGE_RECT      0x1B1C
/* The buffer flip. A title double-buffers by telling the GPU which buffer
 * the CRTC reads and which it draws into, advancing the write index and
 * then stalling until the flip has happened. Ignoring these means the
 * stall never clears: Half-Life 2's loader submits its initialisation,
 * asks for a flip, and waits for it in a loop that makes no kernel calls
 * and burns no dispatch, which reads as a hang with no cause.
 *
 * The flip completes here at once, because there is no scanout to be in the
 * middle of; what the console's stall did to the title (wait for the vblank
 * the swap asked for) is the flip hold's job: FLIP_STALL arms it, and the
 * ack loop holds the next walk until the guest's vblank count allows the
 * flip (nv2a_flip_hold.h). The swap's interval comes from the NO_OPERATION
 * D3D pushes before it, software method 1. */
#define NV097_NO_OPERATION                0x0100
#define NV097_SET_FLIP_READ               0x0120
#define NV097_SET_FLIP_WRITE              0x0124
#define NV097_SET_FLIP_MODULO             0x0128
#define NV097_FLIP_INCREMENT_WRITE        0x012C
#define NV097_FLIP_STALL                  0x0130
#define NV097_ARRAY_ELEMENT16             0x1800
/* Draw a run of vertices straight out of the arrays, with no index list:
 * bits 0..23 are the first vertex, bits 24..31 the count minus one. It may
 * appear several times inside one BEGIN_END to draw a longer run. */
#define NV097_DRAW_ARRAYS                 0x1810
#define NV097_INLINE_ARRAY                0x1818
/* Immediate-mode vertices. SET_VERTEX3F/4F carry the position, and writing
 * its last component completes a vertex using whatever the SET_VERTEX_DATA*
 * registers currently hold for the other attributes. This is how Half-Life
 * 2's Xbox loader and the game's own 2D drawing submit every quad -- neither
 * uses INLINE_ARRAY -- so without these the executor saw SET_BEGIN_END pairs
 * with nothing attached and reported `draws 0` while a million and a half
 * textured quads a minute went past it. */
#define NV097_SET_VERTEX3F                0x1500   /* +0..0x08, 3 floats */
#define NV097_SET_VERTEX4F                0x1518   /* +0..0x0C, 4 floats */
#define NV097_SET_VERTEX_DATA2F_M         0x1880   /* + attr*8,  2 floats */
#define NV097_SET_VERTEX_DATA4F_M         0x1A00   /* + attr*16, 4 floats */
#define NV097_SET_VERTEX_DATA4UB          0x1940   /* + attr*4,  4 x u8 */
#define NV097_SET_VERTEX_DATA2S           0x1900   /* + attr*4,  2 x s16 */
#define NV097_SET_VERTEX_DATA4S_M         0x1980   /* + attr*8,  4 x s16 */

/* The attributes every immediate vertex carries, set or not: position,
 * normal, diffuse and texture coordinate 0. Whether these are there decides
 * lighting, vertex colour and texturing (color_attr, texcoord_attr, gpu_draw). */
#define IMM_ALWAYS ((1u << 0) | (1u << 2) | (1u << 3) | (1u << 9))

#define NV097_CLEAR_COLOR_MASK            0xF0   /* R,G,B,A bits */

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
#define NV_MAX_INDICES  65536
#define NV_MAX_INLINE   65536           /* dwords of INLINE_ARRAY per batch */

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* guest address of texel (0,0)  */
    uint32_t width, height;             /* from IMAGE_RECT               */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t addr_u, addr_v;            /* wrap mode per axis            */
    uint32_t palette;                   /* guest address of the CLUT, P8 */
    uint32_t levels;                    /* mip levels, from FORMAT       */
    uint32_t filter;                    /* SET_TEXTURE_FILTER            */
    uint32_t border;                    /* SET_TEXTURE_BORDER_COLOR      */
    int      border_color;              /* FORMAT: BORDER reads `border` */
    int      cube;                      /* FORMAT: six faces, not one    */
    uint32_t depth;                     /* FORMAT: slices of a volume; 1 */
    uint32_t slice;                     /* the slice sample_tex reads    */
    int      valid;
} Texture;

static struct {
    VertexAttr attr[NV_VERTEX_ATTRS];
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint32_t   idx_count, inline_count;     /* of idx and inline_buf, below */
    /* The lowest and highest of the first idx_known indices: good for the
     * batch while idx_known is idx_count (append_indices16). */
    uint32_t   idx_known, idx_lo, idx_hi;
    /* Current values of the immediate-mode attributes, and how many complete
     * vertices they have produced in this batch. */
    /* Immediate mode: every attribute's current value, as the SET_VERTEX
     * methods leave it. Writing attribute 0 (position) emits a vertex. */
    float      imm_attr[NV_VERTEX_ATTRS][4];
    uint16_t   imm_used;                /* attributes written since BEGIN */
    uint16_t   imm_lay;                 /* those each vertex carries (imm_emit_vertex) */
    uint8_t    imm_list[NV_VERTEX_ATTRS];   /* imm_lay's attributes, in order */
    uint32_t   imm_stride;              /* its dwords, 4 an attribute */
    int        imm_drawing;             /* draw_immediate's batch is handed over */
    uint32_t   imm_count;
    int        inline_active;
    uint32_t   draws, verts, nonzero_draws, looked;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    /* The surface the last batch actually drew into. A double-buffered title
     * has already pointed color_offset at the next buffer and cleared it by
     * the time the flip arrives, so dumping the current one dumps the frame
     * that has not been drawn yet -- which is how a correctly rendered
     * sequence came out as 12 black BMPs. */
    uint32_t drawn_offset;
    /* ...and the shape of that surface. A title also draws into small
     * render targets (Burnout 3: 128x128 shadow/reflection maps, pitch 512),
     * often after the main scene, so "last surface drawn" alone picked one of
     * those and read it with the framebuffer's pitch: horizontal noise. The
     * biggest surface drawn since the last flip is the one being presented. */
    uint32_t drawn_pitch, drawn_x, drawn_y, drawn_w, drawn_h, drawn_bpp;
    int drawn_stale;      /* set at a flip: the next draw starts a new frame */
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;       /* real (anti-aliased) pixels */
    uint32_t clip_raw_h, clip_raw_v;    /* SET_SURFACE_CLIP_* as sent: logical */
    float    aa_sx, aa_sy;              /* anti-aliasing scale of the surface */
    uint32_t clear_color;
    uint32_t clears, unhandled_total;
    uint32_t flip_read, flip_write, flip_modulo, flips;
    /* The framebuffer the title's last swap named (software method 1's
     * payload, what D3D's interrupt handler programs PCRTC_START with), as a
     * guest VA; 0 before the first swap. */
    uint32_t scanout_va;
    uint32_t tris_drawn, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    uint32_t blend_equation, blend_color;
    uint32_t color_mask;        /* SET_COLOR_MASK: A<<24 R<<16 G<<8 B */
    /* Visibility tests (D3D's Begin/EndVisibilityTest): pixels that pass the
     * depth test while counting is on, reported by GET_REPORT. */
    uint32_t zpass_enable, zpass_count, reports;
    uint32_t blend_pairs[16];   /* sfactor<<16 | dfactor seen, for the report */
    int blend_npairs;
    Texture  texs[4];                   /* one per texture stage */
    /* Register combiners and the per-pixel state around them. rc_seen: the
     * title has programmed the combiners, so they decide every pixel's
     * colour; until then the old "stage 0 texel * diffuse" stands in. */
    Nv2aCombiner rc;
    int      rc_seen;
    uint32_t clip_plane_mode;           /* SET_SHADER_CLIP_PLANE_MODE */
    uint32_t unread;                    /* where pk_store puts what only s_reg is read for */
    uint32_t alpha_test, alpha_func, alpha_ref;
    uint32_t fog_enable, fog_mode, fog_color;
    float    fog_param[2];
    /* Vertex programs (nv2a_vsh_interp.c) and the depth buffer, which
     * together are what a 3D scene needs and a 2D one never used. */
    uint32_t xf_mode;                   /* TRANSFORM_EXECUTION_MODE: 2 = program */
    uint32_t batches_program, verts_program, tris_behind;
    /* Where program-path triangles go, so "nothing drew" has a reason. */
    uint32_t xf_degenerate, xf_offscreen, xf_drawn;
    uint64_t xf_depth_fail, xf_pixels;
    float xf_min[3], xf_max[3];
    uint32_t xf_fmt[16];  /* attribute formats seen: type | size<<4 | slot<<8 */
    int xf_nfmt, xf_seeded;
    uint32_t depth_test, depth_func, depth_mask;
    uint32_t zeta_offset, zstencil_clear;
    /* SET_CLEAR_RECT_HORIZONTAL / _VERTICAL (x0 | x1 << 16, inclusive):
     * the area CLEAR_SURFACE covers on a swizzled surface (clear_surface).
     * clear_rect_set: bit 0 horizontal, bit 1 vertical sent; the rect
     * applies once both have been. */
    uint32_t clear_rect_h, clear_rect_v;
    int clear_rect_set;
    /* SET_WINDOW_CLIP_TYPE / _HORIZONTAL / _VERTICAL as sent (min | max << 16,
     * inclusive, logical pixels), and what they leave: the window in real
     * pixels with exclusive ends, and with the surface clip the rectangle
     * the rasteriser may write (window_clip_update). win_sent: bit 0 a
     * horizontal range sent, bit 1 a vertical one. */
    uint32_t win_type, win_h[8], win_v[8];
    int win_sent, win_set;
    uint32_t win_x0, win_y0, win_x1, win_y1;
    uint32_t sc_x0, sc_y0, sc_x1, sc_y1;
    /* Fixed-function transform: the composite matrix (world * view *
     * projection * viewport, as D3D uploads it) and whether the title has
     * sent one. The viewport offset is the constant-file entry c[59]. */
    float    composite[16];
    int      composite_set;
    uint32_t batches_ffp;
    /* The big arrays last, so that the rest shares few cache lines. */
    uint32_t   idx[NV_MAX_INDICES];     /* DRAW_ARRAYS starts are 24-bit */
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
} s_gpu;

/* The batch's indices while s_idx_narrow, and s_gpu.idx does not have them:
 * ARRAY_ELEMENT16's as they came, for a back end that takes them so
 * (Nv2aGpuBackend.narrow_indices). Everything else asks idx_widen first.
 * While narrow, s_gpu.idx_lo and idx_hi are always known.
 * They are at s_idx16_at: s_idx16, or a kept list, whose name s_idx_list then
 * is (nv2a_index_lists.h). */
static uint16_t s_idx16[NV_MAX_INDICES];
static const uint16_t *s_idx16_at = s_idx16;
static uint32_t s_idx_list, s_idx_gen;
static int s_idx_narrow, s_takes_narrow, s_takes_lists;

static void idx_widen(void)
{
    uint32_t i;

    if (!s_idx_narrow)
        return;
    for (i = 0; i < s_gpu.idx_count; i++)
        s_gpu.idx[i] = s_idx16_at[i];
    s_idx_narrow = 0;
}

/* The last value written to every Kelvin method, as the GPU's register file
 * would hold it. State the executor does not model explicitly (lights,
 * material colours, cull and clip state handed to a back end) is read from
 * here. */
static uint32_t s_reg[0x2000 / 4];
static int s_zminmax_seen;

/* Registers changed since the last draw record (pipeline mode): a draw
 * record carries these values, not a copy of the whole 8 KB file, and the
 * submit thread keeps its own copy of the file up to date from them. Marked
 * wherever s_reg_gen is raised, the writes a draw's register snapshot
 * followed. */
static uint16_t s_reg_dirty_list[0x2000 / 4];
static uint32_t s_reg_ndirty;

/* One byte a register, for the three things a write asks about it: whether it
 * is on the list of changes since the last draw (s_dirty), on that of the last
 * draw record (above), and whether the executor's own state holds what the
 * register does, so that writing the same value again changes nothing. */
enum { RM_STATE = 1, RM_RECORD = 2, RM_DECODED = 4 };
static uint8_t s_mark[0x2000 / 4];
static uint16_t s_dirty[0x2000 / 4];
static uint32_t s_ndirty;

static inline void reg_mark(uint32_t k, uint32_t bits)
{
    uint32_t m = s_mark[k];

    bits &= ~m;
    if (!bits)
        return;
    s_mark[k] = (uint8_t)(m | bits);
    if (bits & RM_STATE)
        s_dirty[s_ndirty++] = (uint16_t)k;
    if (bits & RM_RECORD)
        s_reg_dirty_list[s_reg_ndirty++] = (uint16_t)k;
}

/* All of 0x0B00-0x0BFF is on the record's list (the bulk copies there mark
 * the whole range, once a record). */
static int s_xf_marked;

static void reg_changed(uint32_t k)
{
    reg_mark(k, RM_RECORD);
}

/* What the description of the next draw (gpu_draw_kept) has to make again:
 * stages and attributes by bit, attributes whose current value alone changed,
 * any array's address, the render state, the surface. */
static uint32_t s_tex_stale = 0xF, s_attr_stale = 0xFFFF, s_attr_value = 0xFFFF;
static int s_attr_moved = 1, s_rs_stale = 1, s_surf_stale = 1;

/* Raised at a draw when a register holds another value than at the draw
 * before, except the methods that only carry a batch's geometry or move a
 * load pointer: no-ops and notifies
 * (0x0100-0x013F), program and constant words (0x0B00-0x0BFF; the vertex
 * program unit tracks those, nv2a_vsh_generation), immediate attributes
 * (0x1500-0x16FF), array offsets (0x1720-0x175F), report clears and gets,
 * begin/end, indices and inline data (0x1800-0x181B, 0x1880-0x1AFF), the
 * semaphore and the program and constant load pointers. Any method of
 * another class raises it too. Two draws with the same Nv2aGpuDraw.state_gen
 * differ only in geometry, which lets a back end skip the rest. */
static uint32_t s_state_gen = 1;
/* Registers written with a new value since the last draw, and what each held
 * at that draw: a title that switches a state for one draw and back before
 * the next (cull, a texture stage) leaves the draws after it equal. */
static uint32_t s_reg_drawn[0x800];

static void state_dirty(uint32_t k)
{
    reg_mark(k, RM_STATE);
}

static uint32_t state_gen_at_draw(void)
{
    uint32_t i, changed = 0;
    for (i = 0; i < s_ndirty; i++) {
        uint32_t k = s_dirty[i];
        if (s_reg[k] != s_reg_drawn[k]) {
            s_reg_drawn[k] = s_reg[k];
            changed = 1;
        }
        s_mark[k] &= (uint8_t)~RM_STATE;
    }
    s_ndirty = 0;
    if (changed)
        s_state_gen++;
    return s_state_gen;
}

static int state_method(uint32_t m)
{
    return !((m >= 0x0100 && m < 0x0140) || (m >= 0x0B00 && m < 0x0C00)
             || (m >= 0x1500 && m < 0x1700) || (m >= 0x1720 && m < 0x1760)
             || m == 0x17C8 || m == 0x17D0 || m == 0x17FC
             || (m >= 0x1800 && m < 0x181C) || (m >= 0x1880 && m < 0x1B00)
             || m == 0x1D6C || m == 0x1D70 || m == 0x1E9C || m == 0x1EA4);
}          /* SET_ZMIN_MAX_CONTROL arrived at least once */
static float reg_f(uint32_t method)
{
    float f;
    memcpy(&f, &s_reg[method / 4], 4);
    return f;
}

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE lands; see nv2a_backend.h. */
static uint32_t s_sem_va;
static uint32_t (*s_sem_resolve)(void);
void nv2a_pb_set_semaphore_target(uint32_t guest_va) { s_sem_va = guest_va; }
void nv2a_pb_set_semaphore_resolver(uint32_t (*resolve)(void)) { s_sem_resolve = resolve; }

/* The software methods the decoder does not stop for; see nv2a_backend.h. */
static uint32_t s_swm_ordered;
void nv2a_pb_set_ordered_swmethods(uint32_t mask) { s_swm_ordered = mask; }

static uint32_t sem_va(void)
{
    if (!s_sem_va && s_sem_resolve)
        s_sem_va = s_sem_resolve();
    return s_sem_va;
}

/* nv2a_pb_semaphore_wait: the last release value the walker reached, and a
 * waiter's flag so a release only signals when someone sleeps on it. */
static volatile long s_sem_walked, s_sem_walked_any, s_sem_waiting;
/* For the [PIPE] line: the waits, those that ran out, their time. */
static volatile long long s_fw_n, s_fw_timeouts, s_fw_us, s_fw_max_us;
#if defined(_WIN32)
static HANDLE s_sem_event;                 /* auto reset */
#endif

static void sem_written(void)
{
#if defined(_WIN32)
    MemoryBarrier();                       /* the word before the flag */
    if (s_sem_waiting && s_sem_event)
        SetEvent(s_sem_event);
#endif
}

int nv2a_pb_semaphore_walked(uint32_t target)
{
    return s_sem_va && s_sem_walked_any && (int32_t)((uint32_t)s_sem_walked - target) >= 0;
}

int nv2a_pb_semaphore_wait(uint32_t target, unsigned timeout_ms)
{
    return nv2a_pb_semaphore_walked(target) && nv2a_pb_semaphore_wait_sent(target, timeout_ms);
}

int nv2a_pb_semaphore_wait_sent(uint32_t target, unsigned timeout_ms)
{
#if defined(_WIN32)
    volatile uint32_t *word;
    uint64_t end;
    int ok = 0;

    if (!sem_va())
        return 0;
    if (!s_sem_event) {
        HANDLE e = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!e)
            return 0;
        if (InterlockedCompareExchangePointer((PVOID volatile *)&s_sem_event, e, NULL))
            CloseHandle(e);
    }
    word = (volatile uint32_t *)pb_host(s_sem_va);
    end = xbox_HostNowNs() + (uint64_t)timeout_ms * 1000000u;
    InterlockedExchange(&s_sem_waiting, 1);    /* the flag before the word */
    for (;;) {
        uint64_t now;
        if ((int32_t)(*word - target) >= 0) {
            ok = 1;
            break;
        }
        now = xbox_HostNowNs();
        if (now >= end)
            break;
        WaitForSingleObject(s_sem_event, (DWORD)((end - now) / 1000000u) + 1);
    }
    InterlockedExchange(&s_sem_waiting, 0);
    {
        long long us = (long long)((xbox_HostNowNs() - (end - (uint64_t)timeout_ms * 1000000u)) / 1000u);
        InterlockedIncrement64(&s_fw_n);
        if (!ok)
            InterlockedIncrement64(&s_fw_timeouts);
        InterlockedExchangeAdd64(&s_fw_us, us);
        if (us > s_fw_max_us)
            InterlockedExchange64(&s_fw_max_us, us);
    }
    return ok;
#else
    (void)target; (void)timeout_ms;
    return 0;
#endif
}

/* Unhandled methods, ranked. The interesting output is not that something was
 * skipped but which things dominate, because that is the order to implement
 * them in. */
#define PB_EXEC_MAX_UNHANDLED 2048
typedef struct { uint32_t method, count, last_param; } PbUnhandled;
static PbUnhandled s_unhandled[PB_EXEC_MAX_UNHANDLED];
static int s_unhandled_count;

/* Every texture-stage register, as the title last set it.
 * Texturing is not implemented yet; knowing which formats and sizes a title
 * actually programs is what decides which ones are worth implementing. */
#define NV_TEX_FIRST 0x1B00
#define NV_TEX_LAST  0x1BFC
static uint32_t s_tex_reg[(NV_TEX_LAST - NV_TEX_FIRST) / 4 + 1];
static uint8_t  s_tex_set[(NV_TEX_LAST - NV_TEX_FIRST) / 4 + 1];

/* Formats whose dimensions come from the format word and whose coordinates
 * arrive normalised, rather than from a pitch and SET_TEXTURE_IMAGE_RECT with
 * coordinates in texels. Swizzled and block-compressed are both in this group,
 * and every place that used to test only for swizzled needs the pair. */
static int tex_size_from_format(uint32_t fmt)
{
    static uint8_t known[256];          /* 1 no, 2 yes: asked several times a texture change */

    if (fmt > 0xFF)
        return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
    if (!known[fmt])
        known[fmt] = d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt) ? 2 : 1;
    return known[fmt] - 1;
}

static void tex_update_valid(Texture *t)
{
    t->valid = t->offset && t->width && t->height
            && (tex_size_from_format(t->color) || t->pitch);
}

static void record_tex_reg(uint32_t method, uint32_t param)
{
    s_tex_reg[(method - NV_TEX_FIRST) / 4] = param;
    s_tex_set[(method - NV_TEX_FIRST) / 4] = 1;
    /* A pitch is a linear texture's property. A swizzled one has no rows and
     * so no pitch, and requiring one here refused every swizzled texture --
     * which is nearly all of them, since swizzled is the Xbox default. That
     * left the title's own textures unsampled and every textured quad drawn in
     * flat vertex colour. */
    tex_update_valid(&s_gpu.texs[0]);
}

/* Every distinct texture a batch was drawn with, and how many batches used it.
 *
 * The per-draw verbose print shows the first few draws of the first frame,
 * which is enough to see that texturing works at all and not enough to answer
 * "is a font page ever bound". This is the same shape as the unhandled-method
 * table below it: a small set, ranked, printed with the rest of the report. */
#define PB_EXEC_MAX_TEXTURES 64
typedef struct {
    uint32_t offset, color, width, height, batches;
} PbTexUse;
static PbTexUse s_tex_use[PB_EXEC_MAX_TEXTURES];
static uint8_t s_tex_use_at[256];
static int s_tex_use_count, s_tex_use_told;

/* Defined below, next to the sampler it goes through. */
static void dump_texture_bmp(uint32_t seq);

/* Repeat dumps are numbered from well past the first-use sequence, so a
 * listing sorts them after the textures they came from and no first-use file
 * is ever overwritten by one. */
#define TEX_DUMP_SEQ_BASE 1000u
#define TEX_DUMP_SEQ_MAX  40u

static void note_texture_use(void)
{
    /* The entry the last call counted, or NULL when the full table had none
     * for it: entries stay where they are. */
    static uint32_t last_offset, last_color = ~0u;
    static PbTexUse *last;
    int i;

    if (!s_gpu.texs[0].valid)
        return;
    if (s_gpu.texs[0].offset == last_offset && s_gpu.texs[0].color == last_color) {
        if (last)
            last->batches++;
        return;
    }
    last_color = ~0u;
    {
        /* Not in the full table, the last time too: the search would go
         * through all of it for nearly every draw of a race. */
        static uint32_t miss[256][2];
        uint32_t *m = miss[(s_gpu.texs[0].offset >> 7) & 255];
        i = s_tex_use_at[(s_gpu.texs[0].offset >> 7) & 255];
        if (s_tex_use_count == PB_EXEC_MAX_TEXTURES && (s_tex_use[i].offset != s_gpu.texs[0].offset
                || s_tex_use[i].color != s_gpu.texs[0].color)) {
            if (m[0] == s_gpu.texs[0].offset && m[1] == s_gpu.texs[0].color + 1u) {
                last = NULL;
                last_offset = s_gpu.texs[0].offset;
                last_color = s_gpu.texs[0].color;
                return;
            }
            for (i = 0; i < s_tex_use_count; i++)
                if (s_tex_use[i].offset == s_gpu.texs[0].offset
                        && s_tex_use[i].color == s_gpu.texs[0].color)
                    break;
            if (i == s_tex_use_count) {
                m[0] = s_gpu.texs[0].offset;
                m[1] = s_gpu.texs[0].color + 1u;
                return;
            }
        }
    }
    /* where this address was found last, before the whole table */
    i = s_tex_use_at[(s_gpu.texs[0].offset >> 7) & 255];
    if (i >= s_tex_use_count || s_tex_use[i].offset != s_gpu.texs[0].offset
            || s_tex_use[i].color != s_gpu.texs[0].color)
        i = 0;
    for (; i < s_tex_use_count; i++) {
        if (s_tex_use[i].offset == s_gpu.texs[0].offset
         && s_tex_use[i].color  == s_gpu.texs[0].color) {
            s_tex_use[i].batches++;
            s_tex_use_at[(s_gpu.texs[0].offset >> 7) & 255] = (uint8_t)i;
            /* Dump a surface that is redrawn, every Nth time it is bound.
             *
             * First use alone cannot tell a decode error that is wrong in
             * every frame from one that accumulates across them. A block
             * transform that is wrong is wrong on its own, in the keyframe
             * as much as anywhere; motion compensation that is wrong starts
             * from a clean keyframe and smears further with each predicted
             * frame after it. In a single frame the two look identical, and
             * in a sequence they look nothing alike -- so the sequence is
             * what has to be captured.
             *
             * It belongs on this side of the return: a video surface keeps
             * one address for the whole film, so after the first frame it is
             * only ever found here, and the first-use dump below never fires
             * for it again. RECOMP_TEX_DUMP_EVERY=<n> sets the interval, and
             * RECOMP_TEX_DUMP still names the files. */
            {
                static int every = -1;
                static unsigned binds, seq;
                if (every < 0) {
                    const char *e = getenv("RECOMP_TEX_DUMP_EVERY");
                    every = e ? atoi(e) : 0;
                }
                if (every > 0 && ++binds % (unsigned)every == 0
                    && seq < TEX_DUMP_SEQ_MAX)
                    dump_texture_bmp(TEX_DUMP_SEQ_BASE + seq++);
                if (every <= 0) {       /* else each use has to come by here */
                    last = &s_tex_use[i];
                    last_offset = s_gpu.texs[0].offset;
                    last_color = s_gpu.texs[0].color;
                }
            }
            return;
        }
    }
    if (s_tex_use_count < PB_EXEC_MAX_TEXTURES) {
        s_tex_use[s_tex_use_count].offset  = s_gpu.texs[0].offset;
        s_tex_use[s_tex_use_count].color   = s_gpu.texs[0].color;
        s_tex_use[s_tex_use_count].width   = s_gpu.texs[0].width;
        s_tex_use[s_tex_use_count].height  = s_gpu.texs[0].height;
        s_tex_use[s_tex_use_count].batches = 1;
        s_tex_use_count++;
        dump_texture_bmp((uint32_t)s_tex_use_count - 1);
    }
}

/* Slot + 1 of each method in s_unhandled: this runs for every method the
 * executor does not model, millions of times a second, so no search. The
 * report sorts s_unhandled and rebuilds the slots afterwards. */
static uint16_t s_unhandled_slot[0x2000 / 4];

static void note_unhandled(uint32_t method, uint32_t param)
{
    uint16_t *slot = &s_unhandled_slot[(method & 0x1FFC) / 4];

    s_gpu.unhandled_total++;
    if (*slot) {
        s_unhandled[*slot - 1].count++;
        s_unhandled[*slot - 1].last_param = param;
        return;
    }
    if (s_unhandled_count < PB_EXEC_MAX_UNHANDLED) {
        s_unhandled[s_unhandled_count].method = method;
        s_unhandled[s_unhandled_count].count = 1;
        s_unhandled[s_unhandled_count].last_param = param;
        s_unhandled_count++;
        *slot = (uint16_t)s_unhandled_count;
    }
}

/* Is [addr, addr + bytes) inside memory the guest owns? That is ordinary RAM
 * from 0, and the contiguous window at XBOX_CONTIG_BASE. The index of a vertex
 * comes from the title's pushbuffer, 32 bits of it, so after a desync it can
 * be anything; this is the one place every vertex read passes through. */
static int guest_span_ok(uint64_t addr, uint32_t bytes)
{
    uint64_t end = addr + bytes;

    if (end <= (uint64_t)XBOX_CONTIG_SIZE)
        return 1;
    return addr >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

/* Bytes one element of attribute `a` occupies, as fetch_attr reads it. */
static uint32_t attr_elem_bytes(const VertexAttr *a)
{
    return nv2a_gpu_attr_bytes(a->type, a->size);
}

/* Read attribute `a` of vertex `index` as floats. Only the float and the
 * normalised-byte types appear in practice; anything else returns 0 so a
 * caller sees a degenerate vertex rather than reading past the array. The
 * decode itself is nv2a_gpu_attr_decode(), shared with GPU back ends so the
 * two paths read a vertex the same way. */
static int fetch_attr(const VertexAttr *a, uint32_t index, float out[4])
{
    const uint8_t *p;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!a->size && s_gpu.imm_drawing && a >= s_gpu.attr && a < s_gpu.attr + NV_VERTEX_ATTRS) {
        memcpy(out, s_gpu.imm_attr[a - s_gpu.attr], 16);    /* not laid out: alike */
        return 1;
    }
    if (!a->size || !a->stride)
        return 0;
    if (s_gpu.inline_active) {
        /* The batch arrived as INLINE_ARRAY, so `offset` is a byte offset into
         * the buffered payload rather than a guest address -- and 0 is a legal
         * one there, which is why the offset test is on the other side of this
         * branch. */
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        if (at + 4 > (size_t)s_gpu.inline_count * 4)
            return 0;
        p = (const uint8_t *)s_gpu.inline_buf + at;
    } else {
        uint64_t at = (uint64_t)a->offset + (uint64_t)index * a->stride;

        if (!a->offset || !guest_span_ok(at, attr_elem_bytes(a)))
            return 0;
        p = pb_host((uint32_t)at);
    }
    return nv2a_gpu_attr_decode(a->type, a->size, p, out);
}

static uint32_t surface_bpp(void);

static void note_drawn(void)
{
    if (!s_gpu.drawn_stale && s_gpu.drawn_offset
        && s_gpu.clip_w * s_gpu.clip_h < s_gpu.drawn_w * s_gpu.drawn_h)
        return;
    s_gpu.drawn_stale = 0;
    s_gpu.drawn_offset = s_gpu.color_offset;
    s_gpu.drawn_pitch = s_gpu.pitch;
    s_gpu.drawn_bpp = surface_bpp();
    s_gpu.drawn_x = s_gpu.clip_x; s_gpu.drawn_y = s_gpu.clip_y;
    s_gpu.drawn_w = s_gpu.clip_w; s_gpu.drawn_h = s_gpu.clip_h;
}

static uint32_t surface_bpp(void)
{
    /* The surface format says it outright (NV097_SET_SURFACE_FORMAT_COLOR).
     * Deriving it from pitch / clip width -- the only way before -- is right
     * only while the clip spans the whole surface: Burnout 3 narrows the clip
     * to a 250-pixel window to draw its option values, 2560 / 250 came out as
     * 10 bytes a pixel, and every such text quad was refused. */
    switch (s_gpu.format & 0xF) {
    case 0x1: case 0x2: case 0x3: case 0xA:
        return 2;
    case 0x4: case 0x5: case 0x6: case 0x7: case 0x8:
        return 4;
    case 0x9:
        return 1;
    default:
        break;
    }
    /* The pitch and the clip width together give the pixel size, which is more
     * reliable than decoding the format field: the format's colour code is
     * only meaningful alongside a type the title also sets, while the pitch is
     * always exactly how many bytes a row occupies. */
    if (!s_gpu.clip_w)
        return 0;
    return s_gpu.pitch / s_gpu.clip_w;
}


/* Write the current surface out as a 24-bit BMP.
 *
 * A framebuffer window needs someone watching it. A file does not, which makes
 * this the only way to check what a title actually rendered on a machine you
 * are not sitting at -- and the only way to put a picture in a bug report.
 *
 * ponytail: bottom-up 24bpp BMP, no palette, no compression. That is the one
 * format every viewer reads and it is 30 lines; PNG would need a dependency.
 */
/* Set while RECOMP_FB_DUMP_FLIPS is dumping every flip: the report and
 * after-draw dumps stand down then, or they would put duplicate frames into
 * the sequence. */
static int s_flip_dumping;

static void dump_surface_bmp(void)
{
    const char *prefix = getenv("RECOMP_FB_DUMP");
    int drawn = s_gpu.drawn_offset != 0;
    uint32_t offset = drawn ? s_gpu.drawn_offset : s_gpu.color_offset;
    uint32_t pitch = drawn ? s_gpu.drawn_pitch : s_gpu.pitch;
    uint32_t cx = drawn ? s_gpu.drawn_x : s_gpu.clip_x;
    uint32_t cy = drawn ? s_gpu.drawn_y : s_gpu.clip_y;
    static int seq;
    char path[512];
    uint32_t w = drawn ? s_gpu.drawn_w : s_gpu.clip_w;
    uint32_t h = drawn ? s_gpu.drawn_h : s_gpu.clip_h, y, x;
    uint32_t bpp = drawn ? s_gpu.drawn_bpp : surface_bpp();
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    FILE *f;

    if (!prefix || !w || !h || (bpp != 2 && bpp != 4) || !offset)
        return;

    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq++);
    f = fopen(path, "wb");
    if (!f)
        return;

    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54;
    hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1;
    hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    /* BMP rows run bottom-up. */
    for (y = h; y-- > 0; ) {
        const uint8_t *row = pb_host(dma_resolve(offset))
                           + (size_t)(cy + y) * pitch;
        for (x = 0; x < w; x++) {
            uint8_t bgr[3];
            if (bpp == 4) {
                uint32_t v = ((const uint32_t *)row)[cx + x];
                bgr[0] = (uint8_t)(v);
                bgr[1] = (uint8_t)(v >> 8);
                bgr[2] = (uint8_t)(v >> 16);
            } else {
                uint16_t v = ((const uint16_t *)row)[cx + x];
                bgr[0] = (uint8_t)(( v        & 0x1F) << 3);
                bgr[1] = (uint8_t)(((v >>  5) & 0x3F) << 2);
                bgr[2] = (uint8_t)(((v >> 11) & 0x1F) << 3);
            }
            fwrite(bgr, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    if (seq == 1)
        fprintf(stderr, "  [GPU] framebuffer dump: %s (%ux%u from 0x%08X %ubpp)\n",
                path, w, h, s_gpu.color_offset, bpp);
}

/* Defined below, next to the rest of the rasteriser; the clear path uses it
 * for RECOMP_RASTER_TEST. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2]);

/* The window clip: up to eight rectangles, drawing inside their union (type
 * 0) or outside it (type 1). D3D's viewport arrives here: a triangle is not
 * cut at the viewport by anything else, and the XDK decides which clip carries
 * it. The 5849 library narrows the surface clip and leaves the window clip as
 * wide as the surface; the 4831 one leaves the surface clip whole and sends
 * the viewport only here (Sega GT 2002's mirror, drawn over the whole frame
 * while this was ignored).
 *
 * In logical pixels, scaled like the surface clip: Forza sends 0..640 for a
 * 1280x480 surface with 2x1 anti-aliasing. Its library puts one and the same
 * word, the surface's width << 16, into the window clip when the viewport
 * narrows the surface clip, and into the surface clip when scissor rectangles
 * narrow the window clip: the two count in the same units.
 *
 * One rectangle is exact. Several become their bounding box, and "outside"
 * does not clip: neither has been seen in a title, and both are reported. */
static void window_clip_update(void)
{
    uint32_t x0 = 0xFFF, y0 = 0xFFF, x1 = 0, y1 = 0, i, several = 0;

    s_gpu.win_set = 0;
    s_gpu.sc_x0 = s_gpu.clip_x;
    s_gpu.sc_y0 = s_gpu.clip_y;
    s_gpu.sc_x1 = s_gpu.clip_x + s_gpu.clip_w;
    s_gpu.sc_y1 = s_gpu.clip_y + s_gpu.clip_h;
    if (s_gpu.win_sent != 3)
        return;
    if (s_gpu.win_type & 1) {
        static int said;
        if (!said++)
            fprintf(stderr, "  [GPU] window clip type 1 (draw outside) is not applied\n");
        return;
    }
    for (i = 0; i < 8; i++) {
        uint32_t h = s_gpu.win_h[i], v = s_gpu.win_v[i];
        if ((h & 0xFFF) < x0) x0 = h & 0xFFF;
        if ((v & 0xFFF) < y0) y0 = v & 0xFFF;
        if (((h >> 16) & 0xFFF) > x1) x1 = (h >> 16) & 0xFFF;
        if (((v >> 16) & 0xFFF) > y1) y1 = (v >> 16) & 0xFFF;
        several |= h != s_gpu.win_h[0] || v != s_gpu.win_v[0];
    }
    if (several) {
        /* Also true between the two writes that replace a rectangle, so it
         * is said for what a draw meets (gpu_current_surface). */
        s_gpu.win_set = 2;
    } else {
        s_gpu.win_set = 1;
    }
    s_gpu.win_x0 = x0 * (uint32_t)s_gpu.aa_sx;
    s_gpu.win_y0 = y0 * (uint32_t)s_gpu.aa_sy;
    s_gpu.win_x1 = (x1 + 1) * (uint32_t)s_gpu.aa_sx;
    s_gpu.win_y1 = (y1 + 1) * (uint32_t)s_gpu.aa_sy;
    if (s_gpu.win_x0 > s_gpu.sc_x0) s_gpu.sc_x0 = s_gpu.win_x0;
    if (s_gpu.win_y0 > s_gpu.sc_y0) s_gpu.sc_y0 = s_gpu.win_y0;
    if (s_gpu.win_x1 < s_gpu.sc_x1) s_gpu.sc_x1 = s_gpu.win_x1;
    if (s_gpu.win_y1 < s_gpu.sc_y1) s_gpu.sc_y1 = s_gpu.win_y1;
}

/* A write of rectangle `slot` also sets the ones after it: the library sends
 * only the rectangles it uses and no count, so one rectangle after two has to
 * replace both. */
static void window_clip_write(uint32_t *range, uint32_t slot, uint32_t param, int sent)
{
    uint32_t i, other = (uint32_t)(sent & ~s_gpu.win_sent);

    for (i = slot; i < 8; i++) {
        other |= range[i] ^ param;
        range[i] = param;
    }
    if (!other)
        return;                         /* as it was */
    s_gpu.win_sent |= sent;
    s_surf_stale = 1;
    window_clip_update();
}

/* The surface rectangle in real pixels.
 *
 * SET_SURFACE_CLIP_* is in logical pixels; with anti-aliasing on, the surface
 * is larger by the AA factor in SET_SURFACE_FORMAT bits 12-15 (0 = 1x1,
 * 1 = 2x1 "center corner 2", 2 = 2x2 "square offset 4"), and so are the
 * coordinates a vertex program or the composite matrix produces. X-Men
 * Legends renders its 640x480 menu into a 1280x960 surface (pitch 5120),
 * which read as an 8-bytes-per-pixel surface and drew nothing until this was
 * applied. */
static void surface_apply_clip(void)
{
    uint32_t aa = (s_gpu.format >> 12) & 0xF;
    uint32_t sx = aa ? 2 : 1, sy = aa == 2 ? 2 : 1;

    s_gpu.aa_sx = (float)sx;
    s_gpu.aa_sy = (float)sy;

    s_gpu.clip_x = (s_gpu.clip_raw_h & 0xFFFF) * sx;
    s_gpu.clip_w = ((s_gpu.clip_raw_h >> 16) & 0xFFFF) * sx;
    s_gpu.clip_y = (s_gpu.clip_raw_v & 0xFFFF) * sy;
    s_gpu.clip_h = ((s_gpu.clip_raw_v >> 16) & 0xFFFF) * sy;
    window_clip_update();
}

/* ---- Render back end (nv2a_backend.h) ------------------------------- */

static const Nv2aBackend *s_backend;
static void (*s_backend_present_sync)(void);

void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void))
{
    s_backend = backend;
    s_backend_present_sync = backend ? present_sync : NULL;
}

void nv2a_backend_register(const Nv2aBackend *backend)
{
    nv2a_backend_register_with_present_sync(backend, NULL);
}

/* The GPU-level back end (nv2a_gpu_backend.h). When set it owns drawing,
 * clears and presentation, and the CPU rasteriser stays out of guest memory. */
static const Nv2aGpuBackend *s_gpu_backend;

/* ---- Executor pipeline (RECOMP_PB_PIPELINE=1) ---------------------------
 *
 * The executor thread used to decode the push buffer and drive the GPU back
 * end in turn, so a frame cost the decode (methods, register state, building
 * the batch) plus the back end (D3D11 calls, uploads, Present). The title
 * fences every frame on the GPU (D3DDevice_BlockOnFence), so that sum was the
 * frame time. With the pipeline the executor only decodes; each back-end call
 * is copied, with everything it points at that the decoder will change, into
 * a ring that a second thread ("nv2a-submit") plays to the real back end. The
 * two halves of a frame then run side by side.
 *
 * What a record carries: the surface, the batch, its indices (16 or 32 bits;
 * of a list the title named, where its copy is), inline vertex
 * arrays (guest_va 0: the decoder's own buffers), the render state, the
 * combiner, the composite matrix, and the vertex program, its constants and
 * the register mirror as shared snapshots, copied only when they changed.
 * Arrays and textures in guest memory stay pointers: the title reuses them
 * only after a fence, and the fence (semaphore release, the kick's latch,
 * D3D's software-method interrupt) is played by the submit thread in stream
 * order, after every record before it. The decoder therefore never makes the
 * title believe the GPU is further than it is, and adds no frame of delay.
 * Off unless RECOMP_PB_PIPELINE=1: a title asks for it once it has said which
 * of its software methods may travel in the queue
 * (nv2a_pb_set_ordered_swmethods); any other one stops it until it is empty. */
#if defined(_WIN32)
#define PL_RING_BYTES (64u << 20)
enum { PL_DRAW = 1, PL_CLEAR, PL_FLIP, PL_SEM, PL_LATCH, PL_SWM, PL_WRAP, PL_DRAWD, PL_READ,
       PL_LIST_DONE };

typedef struct PlSnap {
    volatile LONG refs;
    uint32_t bytes;
    uint32_t gen;
    uint32_t pad;
    uint8_t data[];
} PlSnap;

typedef struct {
    uint32_t type, bytes;            /* bytes: the whole record, header included */
} PlHead;

typedef struct {
    PlHead h;
    Nv2aGpuSurface surf;
    Nv2aGpuDraw d;
    Nv2aRenderState rs;
    Nv2aCombiner rc;
    float composite[16];
    PlSnap *prog, *cons, *regs;
    PlSnap *vregs;                   /* RECOMP_PB_REG_DELTA=verify: the full copy */
    /* With regs NULL and d.regs set: nregs changed registers, as register
     * index (bits 0-10) and value pairs, follow the record (before the
     * indices); the submit thread applies them to its own register file. */
    uint32_t nregs;
    volatile uint32_t *done;         /* list_done: counted up before this draw */
    /* indices and inline arrays follow */
} PlDraw;

/* A draw's state as one flat block: what a PlDraw carries by value. With
 * RECOMP_PB_DRAW_DELTA (default on) a draw record carries only the 64-byte
 * blocks of it that differ from the previous draw's (PL_DRAWD, a bit per
 * block in `mask`); the submit thread keeps its own copy and applies them.
 * The full record wrote ~1.8 KB a draw, ~9 MB a frame at 5000 draws, into a
 * ring too large to stay in the caches. Pointers are left out (NULL) or, for
 * inline arrays, replaced by their offset in the record's data, so that a
 * block only differs when the state does. =verify also sends the whole
 * block and counts differences. */
typedef struct {
    Nv2aGpuSurface surf;
    Nv2aGpuDraw d;
    Nv2aRenderState rs;
    Nv2aCombiner rc;
    float composite[16];
    uint32_t has;                   /* PL_HAS_* */
    uint32_t inl;                   /* attributes whose data is in the record */
} PlBody;
enum { PL_HAS_STATE = 1, PL_HAS_COMBINER = 2, PL_HAS_COMPOSITE = 4, PL_HAS_REGS = 8 };
#define PL_BLK 64u
#define PL_BODY_BLKS ((uint32_t)((sizeof(PlBody) + PL_BLK - 1) / PL_BLK))
typedef union {
    PlBody b;
    uint8_t raw[PL_BODY_BLKS * PL_BLK];
} PlBodyU;
typedef char pl_body_fits_mask[PL_BODY_BLKS <= 32 ? 1 : -1];

typedef struct {
    PlHead h;
    uint32_t mask, nregs;
    PlSnap *prog, *cons, *regs, *vregs;
    uint32_t form;                  /* PL_IDX_*: where the indices are */
    const uint16_t *list;           /* PL_IDX_LIST: there, and nothing follows */
    volatile uint32_t *done;        /* list_done: counted up before this draw */
    /* nregs (index, value) pairs, the changed blocks, with =verify the whole
     * body, then indices and inline arrays follow */
} PlDrawD;

enum { PL_IDX_WIDE, PL_IDX_NARROW, PL_IDX_LIST };

typedef struct {
    PlHead h;
    Nv2aGpuSurface surf;
    Nv2aRenderState rs;
    Nv2aGpuClear c;
} PlClear;

typedef struct {
    PlHead h;
    Nv2aGpuSurface front;
} PlFlip;

typedef struct {
    PlHead h;
    uint32_t a, b, c;
    volatile uint32_t *reg;
} PlOp;

/* The title's CPU wants pixels: the back end's read (argb set) or store. The
 * decoder waits for it, so the pointers are the caller's own. */
typedef struct {
    PlHead h;
    uint32_t va, x, y, w, height;
    uint32_t bytes;
    uint32_t *argb;
    int *ok;
} PlRead;

static const Nv2aGpuBackend *s_pl_real;  /* the back end the records are played to */
static Nv2aGpuBackend s_pl_proxy;
static int s_pl_on = -1;
static int s_pl_running;                 /* the submit thread was started; it never ends */
static volatile uint32_t *s_pl_retired;  /* a use of a list that is through, not sent yet (list_done) */
static uint8_t *s_pl_ring;
static volatile LONG64 s_pl_wr_pub, s_pl_rd_pub;   /* bytes written / played, published */
static uint64_t s_pl_wr;                           /* the decoder's own count */
static volatile LONG s_pl_sub_sleeping, s_pl_dec_sleeping;
static HANDLE s_pl_ev_data, s_pl_ev_space;
static PlSnap *s_pl_prog, *s_pl_cons, *s_pl_regs; /* the decoder's latest snapshots */
static uint32_t s_reg_gen;                         /* raised by every register-mirror write */
static volatile LONG64 s_pl_records, s_pl_waits_full, s_pl_snaps;
static uint32_t s_pl_regs_gen = ~0u;
static int s_pl_regs_sent;                         /* the whole file went in a record */
static uint32_t s_pl_sub_regs[0x2000 / 4];         /* the submit thread's register file */

/* RECOMP_PB_REG_DELTA=0: each draw record copies the whole register file
 * (8 KB) when any register changed, as before. =verify (diagnosis): the
 * changes and a full copy as well; the submit thread compares the two and
 * reports words that differ outside the vertex data and draw trigger
 * methods (0x1500-0x1AFF, which only the full copy carries, and no reader
 * takes from the file). */
static int pl_reg_delta(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PB_REG_DELTA");
        on = (e && e[0] == '0') ? 0 : (e && e[0] == 'v') ? 2 : 1;
    }
    return on;
}
static volatile LONG64 s_pl_vdraws, s_pl_vbad;
static int pl_draw_delta(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PB_DRAW_DELTA");
        on = (e && e[0] == '0') ? 0 : (e && e[0] == 'v') ? 2 : 1;
    }
    return on;
}
static PlBodyU s_pl_body[2];        /* the decoder's: current and previous */
static int s_pl_body_cur;
static PlBodyU s_pl_sbody;          /* the submit thread's */
static volatile LONG64 s_pl_dd_n, s_pl_dd_blocks, s_pl_dd_bad;
/* nv2a_vsh_*_generation when the program and constant snapshots were taken */
static uint32_t s_pl_prog_gen, s_pl_cons_gen;

static void pl_snap_release(PlSnap *s)
{
    if (s && InterlockedDecrement(&s->refs) == 0)
        free(s);
}

/* The decoder's current copy of `src`, a new one when it changed. The
 * returned snapshot carries one reference for the record. */
static PlSnap *pl_snap(PlSnap **cur, const void *src, uint32_t bytes, int changed)
{
    PlSnap *s = *cur;
    if (!s || s->bytes != bytes || changed) {
        s = (PlSnap *)malloc(sizeof *s + bytes);
        if (!s)
            return NULL;
        s->refs = 1;                   /* the decoder's own */
        s->bytes = bytes;
        memcpy(s->data, src, bytes);
        pl_snap_release(*cur);
        *cur = s;
        InterlockedIncrement64(&s_pl_snaps);
    }
    InterlockedIncrement(&s->refs);
    return s;
}

/* Room for `bytes` (a multiple of 16) at the write position; waits while
 * the ring is full. */
static uint8_t *pl_alloc(uint32_t bytes)
{
    for (;;) {
        uint64_t rd = (uint64_t)InterlockedCompareExchange64(&s_pl_rd_pub, 0, 0);
        uint32_t pos = (uint32_t)(s_pl_wr % PL_RING_BYTES);
        uint32_t skip = pos + bytes > PL_RING_BYTES ? PL_RING_BYTES - pos : 0;
        if (PL_RING_BYTES - (s_pl_wr - rd) >= (uint64_t)bytes + skip + 16u) {
            if (skip) {
                PlHead *w = (PlHead *)(s_pl_ring + pos);
                w->type = PL_WRAP;
                w->bytes = skip;
                s_pl_wr += skip;
                pos = 0;
            }
            return s_pl_ring + pos;
        }
        InterlockedIncrement64(&s_pl_waits_full);
        InterlockedExchange(&s_pl_dec_sleeping, 1);
        MemoryBarrier();
        if ((uint64_t)InterlockedCompareExchange64(&s_pl_rd_pub, 0, 0) == rd)
            WaitForSingleObject(s_pl_ev_space, 20);
        InterlockedExchange(&s_pl_dec_sleeping, 0);
    }
}

/* The [PIPE] line (pipe_report, every 10 s from the decoder): what makes the
 * title wait on the executor. A semaphore the title's fence waits for is
 * written when the submit thread reaches its record, so its latency -- queued
 * by the decoder to written by the submit thread -- is the structural part of
 * D3D's BlockOnTime. A software method other than the swap drains the whole
 * pipeline and then waits for the title's interrupt handler: each one makes
 * decode and submit run one after the other. Those the title's project names
 * (nv2a_pb_set_ordered_swmethods) go through the queue instead. */
static volatile LONG64 s_ps_sem_n, s_ps_sem_us, s_ps_sem_max_us;   /* submit thread */
static volatile LONG64 s_ps_sub_sleeps;                             /* submit thread */
static uint64_t s_ps_swm_n, s_ps_drain_us, s_ps_raise_us;           /* decoder */
static uint64_t s_ps_swm_queued;                                    /* decoder: those it did not stop for */
static uint32_t s_ps_swm_by[32];                                    /* decoder: by method number */

static void pipe_report(void)
{
    static uint64_t last;
    static uint64_t rec0, full0;
    uint64_t now = xbox_HostNowNs(), rec, full, sem_n, sem_us, swm;
    char by[160];
    int i, len = 0;

    if (!last) {
        last = now;
        return;
    }
    if (now - last < 10000000000ull)
        return;
    rec = (uint64_t)s_pl_records;
    full = (uint64_t)s_pl_waits_full;
    sem_n = (uint64_t)InterlockedExchange64(&s_ps_sem_n, 0);
    sem_us = (uint64_t)InterlockedExchange64(&s_ps_sem_us, 0);
    swm = s_ps_swm_n;
    by[0] = 0;
    for (i = 0; i < 32; i++)
        if (s_ps_swm_by[i]) {
            len += snprintf(by + len, sizeof by - (size_t)len, " %d:%u", i, s_ps_swm_by[i]);
            s_ps_swm_by[i] = 0;
            if (len >= (int)sizeof by - 12)
                break;
        }
    fprintf(stderr, "  [PIPE] 10 s: %llu records, %llu ring-full waits; semaphores %llu,"
            " queued to written avg %.2f ms (max %.2f ms); software methods %llu (by number:%s),"
            " drain %.1f ms + handler %.1f ms in all, %llu more queued; submit slept %lld times\n",
            (unsigned long long)(rec - rec0), (unsigned long long)(full - full0),
            (unsigned long long)sem_n, sem_n ? sem_us / 1000.0 / (double)sem_n : 0.0,
            (double)InterlockedExchange64(&s_ps_sem_max_us, 0) / 1000.0,
            (unsigned long long)swm, by[0] ? by : " none",
            s_ps_drain_us / 1000.0, s_ps_raise_us / 1000.0, (unsigned long long)s_ps_swm_queued,
            (long long)InterlockedExchange64(&s_ps_sub_sleeps, 0));
    {
        long long n = InterlockedExchange64(&s_fw_n, 0), to = InterlockedExchange64(&s_fw_timeouts, 0),
                  us = InterlockedExchange64(&s_fw_us, 0), mx = InterlockedExchange64(&s_fw_max_us, 0);
        if (n)
            fprintf(stderr, "  [PIPE] fence waits slept: %lld (%lld past their limit), %.1f ms in all,"
                    " longest %.2f ms\n", n, to, us / 1000.0, mx / 1000.0);
    }
    {
        long long n = InterlockedExchange64(&s_pl_dd_n, 0), bl = InterlockedExchange64(&s_pl_dd_blocks, 0),
                  bad = InterlockedExchange64(&s_pl_dd_bad, 0);
        if (n)
            fprintf(stderr, "  [PIPE] draw state: %.1f of %u blocks a draw sent (%.0f bytes)%s\n",
                    (double)bl / (double)n, PL_BODY_BLKS, (double)bl * PL_BLK / (double)n,
                    pl_draw_delta() == 2 ? (bad ? ", verify: DIFFERENCES" : ", verify: same") : "");
        if (bad)
            fprintf(stderr, "  [PIPE] draw state verify: %lld draws differ\n", bad);
    }
    rec0 = rec;
    full0 = full;
    s_ps_swm_n = s_ps_drain_us = s_ps_raise_us = s_ps_swm_queued = 0;
    last = now;
}

static void pl_publish(uint32_t bytes)
{
    s_pl_wr += bytes;
    InterlockedIncrement64(&s_pl_records);
    InterlockedExchange64(&s_pl_wr_pub, (LONG64)s_pl_wr);
    if (InterlockedCompareExchange(&s_pl_sub_sleeping, 0, 0))
        SetEvent(s_pl_ev_data);
}

static uint32_t pl_round(uint32_t n)
{
    return (n + 15u) & ~15u;
}

/* The draw's indices in a record: which form, and how many bytes follow. */
static uint32_t pl_idx_form(const Nv2aGpuDraw *d, uint32_t *bytes)
{
    if (!d->indices16) {
        *bytes = d->index_count * 4u;
        return PL_IDX_WIDE;
    }
    *bytes = d->index_list ? 0 : d->index_count * 2u;
    return d->index_list ? PL_IDX_LIST : PL_IDX_NARROW;
}

/* The use that is through, for the record being written (or its own). */
static volatile uint32_t *pl_retired_take(void)
{
    volatile uint32_t *done = s_pl_retired;
    s_pl_retired = NULL;
    return done;
}

typedef struct { const uint8_t *lo, *hi; uint32_t off; } PlRange;

/* The changed registers of a draw (pl_reg_delta) into the record at q;
 * the snapshots of program, constants and (without deltas) registers. */
static void pl_draw_refs(const Nv2aGpuDraw *d, uint32_t nreg, uint32_t *q, PlSnap **prog,
                         PlSnap **cons, PlSnap **regs, PlSnap **vregs)
{
    /* A new copy when the store changed since the last one, by its
     * generation (every write that changes a value raises it), not by
     * a 2-3 KB compare on every draw. */
    uint32_t pg = nv2a_vsh_program_generation(), cg = nv2a_vsh_constant_generation();
    *prog = d->xf.program ? pl_snap(&s_pl_prog, d->xf.program, NV2A_GPU_PROGRAM_SLOTS * 16u,
                                    pg != s_pl_prog_gen) : NULL;
    *cons = d->xf.constants ? pl_snap(&s_pl_cons, d->xf.constants, NV2A_GPU_CONSTANTS * 16u,
                                      cg != s_pl_cons_gen) : NULL;
    s_pl_prog_gen = pg;
    s_pl_cons_gen = cg;
    *vregs = NULL;
    if (d->regs && pl_reg_delta()) {
        uint32_t k;
        *regs = NULL;
        for (k = 0; k < nreg; k++) {
            uint32_t j = s_reg_dirty_list[k];
            q[2 * k] = j;
            q[2 * k + 1] = s_reg[j];
            s_mark[j] &= (uint8_t)~RM_RECORD;
        }
        s_reg_ndirty = 0;
        s_xf_marked = 0;
        if (pl_reg_delta() == 2) {
            *vregs = pl_snap(&s_pl_regs, d->regs, sizeof s_reg, s_pl_regs_gen != s_reg_gen);
            s_pl_regs_gen = s_reg_gen;
        }
    } else {
        *regs = d->regs ? pl_snap(&s_pl_regs, d->regs, sizeof s_reg, s_pl_regs_gen != s_reg_gen) : NULL;
        s_pl_regs_gen = s_reg_gen;
    }
}

/* One 64-byte block of two bodies differs: eight word compares, inlined
 * (a memcmp call per block cost the decoder more than the ring writes it
 * saved; no SSE2, which an Athlon XP lacks). */
static __forceinline int pl_blk_differs(const uint8_t *a, const uint8_t *b)
{
    const uint64_t *x = (const uint64_t *)a, *y = (const uint64_t *)b;
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3])
            | (x[4] ^ y[4]) | (x[5] ^ y[5]) | (x[6] ^ y[6]) | (x[7] ^ y[7])) != 0;
}

/* pl_draw with RECOMP_PB_DRAW_DELTA: a PL_DRAWD record (see PlBody). */
static void pl_draw_d(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d, uint32_t nreg,
                      uint32_t nr, PlRange *rg, const uint8_t *in_rg)
{
    PlBodyU *c = &s_pl_body[s_pl_body_cur], *pv = &s_pl_body[s_pl_body_cur ^ 1];
    uint32_t ib, form = pl_idx_form(d, &ib), hb = pl_round(sizeof(PlDrawD)), rb = pl_round(nreg * 8u);
    uint32_t mask = 0, nb = 0, k, a, b, da = 0, bytes, ver = pl_draw_delta() == 2;
    PlDrawD *x;
    uint8_t *q;

    for (b = 0; b < nr; b++) {
        rg[b].off = da;
        da += pl_round((uint32_t)(rg[b].hi - rg[b].lo));
    }
    c->b.surf = *s;
    c->b.d = *d;
    c->b.has = 0;
    c->b.inl = 0;
    if (d->state) { c->b.rs = *d->state; c->b.has |= PL_HAS_STATE; }
    if (d->combiner) { c->b.rc = *d->combiner; c->b.has |= PL_HAS_COMBINER; }
    if (d->xf.composite) {
        memcpy(c->b.composite, d->xf.composite, sizeof c->b.composite);
        c->b.has |= PL_HAS_COMPOSITE;
    }
    if (d->regs)
        c->b.has |= PL_HAS_REGS;
    c->b.d.state = NULL;
    c->b.d.combiner = NULL;
    c->b.d.xf.composite = NULL;
    c->b.d.xf.program = NULL;
    c->b.d.xf.constants = NULL;
    c->b.d.indices = NULL;
    c->b.d.indices16 = NULL;
    c->b.d.regs = NULL;
    for (a = 0; a < NV2A_GPU_ATTRS; a++)
        if (in_rg[a] != 0xFF) {
            c->b.inl |= 1u << a;
            c->b.d.attr[a].data = (const uint8_t *)(uintptr_t)
                (rg[in_rg[a]].off + (uint32_t)(d->attr[a].data - rg[in_rg[a]].lo));
        }
    for (k = 0; k < PL_BODY_BLKS; k++)
        if (pl_blk_differs(c->raw + k * PL_BLK, pv->raw + k * PL_BLK)) {
            mask |= 1u << k;
            nb++;
        }
    bytes = hb + rb + nb * PL_BLK + (ver ? (uint32_t)sizeof c->raw : 0) + pl_round(ib) + da;
    x = (PlDrawD *)pl_alloc(bytes);
    x->h.type = PL_DRAWD;
    x->h.bytes = bytes;
    x->mask = mask;
    x->form = form;
    x->list = form == PL_IDX_LIST ? d->indices16 : NULL;
    x->done = pl_retired_take();
    x->nregs = d->regs && pl_reg_delta() ? nreg : 0;
    pl_draw_refs(d, nreg, (uint32_t *)((uint8_t *)x + hb), &x->prog, &x->cons, &x->regs, &x->vregs);
    q = (uint8_t *)x + hb + rb;
    for (k = 0; k < PL_BODY_BLKS; k++)
        if (mask & (1u << k)) {
            memcpy(q, c->raw + k * PL_BLK, PL_BLK);
            q += PL_BLK;
        }
    if (ver) {
        memcpy(q, c->raw, sizeof c->raw);
        q += sizeof c->raw;
    }
    if (ib) {
        memcpy(q, form == PL_IDX_NARROW ? (const void *)d->indices16 : d->indices, ib);
        q += pl_round(ib);
    }
    for (b = 0; b < nr; b++)
        memcpy(q + rg[b].off, rg[b].lo, (size_t)(rg[b].hi - rg[b].lo));
    s_pl_body_cur ^= 1;
    InterlockedIncrement64(&s_pl_dd_n);
    InterlockedExchangeAdd64(&s_pl_dd_blocks, nb);
    pl_publish(bytes);
}

static void pl_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    uint32_t bytes = pl_round(sizeof(PlDraw)), a, b, ib, form = pl_idx_form(d, &ib), nr = 0, nreg = 0;
    /* The bytes each inline array covers. The attributes of an interleaved
     * stream lie in the same bytes: ranges that overlap or touch share one
     * copy (copying each attribute's range on its own copied the stream once
     * per attribute). */
    PlRange rg[NV2A_GPU_ATTRS];
    uint8_t in_rg[NV2A_GPU_ATTRS];
    PlDraw *r;
    uint8_t *p;

    for (a = 0; a < NV2A_GPU_ATTRS; a++) {
        const Nv2aGpuAttr *t = &d->attr[a];
        const uint8_t *lo, *hi;
        uint32_t n;
        in_rg[a] = 0xFF;
        if (!t->data || t->guest_va)
            continue;
        n = d->vertex_count ? (d->vertex_count - 1) * t->stride + nv2a_gpu_attr_bytes(t->type, t->size) : 0;
        if (t->span && n > t->span)
            n = t->span;
        if (!n)
            continue;
        lo = t->data;
        hi = t->data + n;
        for (b = 0; b < nr; b++)
            if (lo <= rg[b].hi && hi >= rg[b].lo) {
                if (lo < rg[b].lo) rg[b].lo = lo;
                if (hi > rg[b].hi) rg[b].hi = hi;
                break;
            }
        if (b == nr) {
            rg[nr].lo = lo;
            rg[nr].hi = hi;
            nr++;
        }
        in_rg[a] = (uint8_t)b;
    }
    /* A range grown later can now reach an earlier one: merge until none
     * touch (at most NV2A_GPU_ATTRS ranges). */
    for (b = 0; b < nr; b++) {
        uint32_t c;
        for (c = b + 1; c < nr; c++)
            if (rg[c].lo <= rg[b].hi && rg[c].hi >= rg[b].lo) {
                if (rg[c].lo < rg[b].lo) rg[b].lo = rg[c].lo;
                if (rg[c].hi > rg[b].hi) rg[b].hi = rg[c].hi;
                for (a = 0; a < NV2A_GPU_ATTRS; a++)
                    if (in_rg[a] == c) in_rg[a] = (uint8_t)b;
                    else if (in_rg[a] != 0xFF && in_rg[a] > c) in_rg[a]--;
                memmove(&rg[c], &rg[c + 1], (nr - c - 1) * sizeof rg[0]);
                nr--;
                c = b;          /* look again from the start */
            }
    }
    if (d->regs && pl_reg_delta()) {
        /* Changed registers, plus the draw triggers, which are written
         * without raising the generation (a full snapshot had them too). */
        uint32_t k;
        static const uint16_t trig[] = { 0x17FC / 4, 0x1800 / 4, 0x1804 / 4, 0x1808 / 4,
                                         0x180C / 4, 0x1810 / 4, 0x1814 / 4, 0x1818 / 4,
                                         0x181C / 4 };
        if (!s_pl_regs_sent) {          /* the first record: the whole file */
            for (k = 0; k < 0x2000 / 4; k++)
                reg_changed(k);
            s_pl_regs_sent = 1;
        }
        for (k = 0; k < sizeof trig / sizeof trig[0]; k++)
            reg_changed(trig[k]);
        nreg = s_reg_ndirty;
        bytes += pl_round(nreg * 8u);
    }
    if (pl_draw_delta()) {
        pl_draw_d(s, d, nreg, nr, rg, in_rg);
        return;
    }
    bytes += pl_round(ib);
    for (b = 0; b < nr; b++) {          /* offsets after the indices */
        rg[b].off = bytes - pl_round(sizeof(PlDraw)) - pl_round(nreg * 8u) - pl_round(ib);
        bytes += pl_round((uint32_t)(rg[b].hi - rg[b].lo));
    }
    r = (PlDraw *)pl_alloc(bytes);
    r->h.type = PL_DRAW;
    r->h.bytes = bytes;
    r->done = pl_retired_take();
    r->surf = *s;
    r->d = *d;                          /* with the place of a named list */
    if (d->state) { r->rs = *d->state; r->d.state = &r->rs; }
    if (d->combiner) { r->rc = *d->combiner; r->d.combiner = &r->rc; }
    if (d->xf.composite) {
        memcpy(r->composite, d->xf.composite, sizeof r->composite);
        r->d.xf.composite = r->composite;
    }
    r->nregs = d->regs && pl_reg_delta() ? nreg : 0;
    pl_draw_refs(d, nreg, (uint32_t *)((uint8_t *)r + pl_round(sizeof(PlDraw))), &r->prog, &r->cons,
                 &r->regs, &r->vregs);
    if (r->prog) r->d.xf.program = (const uint32_t (*)[4])r->prog->data;
    if (r->cons) r->d.xf.constants = (const float (*)[4])r->cons->data;
    if (r->regs) r->d.regs = (const uint32_t *)r->regs->data;
    p = (uint8_t *)r + pl_round(sizeof(PlDraw)) + pl_round(nreg * 8u);
    if (ib) {
        memcpy(p, form == PL_IDX_NARROW ? (const void *)d->indices16 : d->indices, ib);
        if (form == PL_IDX_NARROW)
            r->d.indices16 = (const uint16_t *)p;
        else
            r->d.indices = (const uint32_t *)p;
        p += pl_round(ib);
    }
    for (b = 0; b < nr; b++)            /* p is past the indices here */
        memcpy(p + rg[b].off, rg[b].lo, (size_t)(rg[b].hi - rg[b].lo));
    for (a = 0; a < NV2A_GPU_ATTRS; a++)
        if (in_rg[a] != 0xFF)
            r->d.attr[a].data = p + rg[in_rg[a]].off + (d->attr[a].data - rg[in_rg[a]].lo);
    pl_publish(bytes);
}

static void pl_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *rs, const Nv2aGpuClear *c)
{
    uint32_t bytes = pl_round(sizeof(PlClear));
    PlClear *r = (PlClear *)pl_alloc(bytes);
    r->h.type = PL_CLEAR;
    r->h.bytes = bytes;
    r->surf = *s;
    r->rs = *rs;
    r->c = *c;
    pl_publish(bytes);
}

static void pl_op(uint32_t type, uint32_t a, uint32_t b, uint32_t c, volatile uint32_t *reg);

/* The use that is through, in a record of its own when no draw takes it. */
static void pl_give_back(void)
{
    if (s_pl_retired)
        pl_op(PL_LIST_DONE, 0, 0, 0, pl_retired_take());
}

static void pl_flip(const Nv2aGpuSurface *front)
{
    pipe_report();
    pl_give_back();
    uint32_t bytes = pl_round(sizeof(PlFlip));
    PlFlip *r = (PlFlip *)pl_alloc(bytes);
    r->h.type = PL_FLIP;
    r->h.bytes = bytes;
    r->front = *front;
    pl_publish(bytes);
}

/* A side effect the title sees, played after every record before it. */
static void pl_op(uint32_t type, uint32_t a, uint32_t b, uint32_t c, volatile uint32_t *reg)
{
    uint32_t bytes = pl_round(sizeof(PlOp));
    PlOp *r = (PlOp *)pl_alloc(bytes);
    r->h.type = type;
    r->h.bytes = bytes;
    r->a = a; r->b = b; r->c = c;
    r->reg = reg;
    pl_publish(bytes);
}

/* On the back end's thread after every record before it, and waited for. */
static void pl_drain(void);
static int pl_read(uint32_t va, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *argb)
{
    uint32_t bytes = pl_round(sizeof(PlRead));
    PlRead *r = (PlRead *)pl_alloc(bytes);
    int ok = 0;
    memset(r, 0, sizeof *r);
    r->h.type = PL_READ;
    r->h.bytes = bytes;
    r->va = va; r->x = x; r->y = y; r->w = w; r->height = h;
    r->argb = argb;
    r->ok = &ok;
    pl_publish(bytes);
    pl_drain();
    return ok;
}

static void pl_store(uint32_t va, uint32_t n)
{
    uint32_t bytes = pl_round(sizeof(PlRead));
    PlRead *r = (PlRead *)pl_alloc(bytes);
    memset(r, 0, sizeof *r);
    r->h.type = PL_READ;
    r->h.bytes = bytes;
    r->va = va;
    r->bytes = n;
    pl_publish(bytes);
    pl_drain();
}

/* The submit thread's register file after a record's (index, value) pairs;
 * with RECOMP_PB_REG_DELTA=verify compared with the full copy. */
static const uint32_t *pl_sub_regs_apply(const uint32_t *q, uint32_t n, PlSnap *vregs)
{
    uint32_t k;
    for (k = 0; k < n; k++)
        s_pl_sub_regs[q[2 * k] & 0x7FFu] = q[2 * k + 1];
    if (vregs) {
        const uint32_t *v = (const uint32_t *)vregs->data;
        uint32_t bad = 0;
        for (k = 0; k < 0x2000 / 4; k++)
            if ((k < 0x1500 / 4 || k >= 0x1B00 / 4) && v[k] != s_pl_sub_regs[k]) {
                if (bad++ < 3 && s_pl_vbad < 20)
                    fprintf(stderr, "[PIPE] register delta: 0x%04X is %08X,"
                            " the full copy %08X\n", k * 4, s_pl_sub_regs[k], v[k]);
            }
        InterlockedIncrement64(&s_pl_vdraws);
        if (bad)
            InterlockedIncrement64(&s_pl_vbad);
        if ((s_pl_vdraws & 0xFFFF) == 0)
            fprintf(stderr, "[PIPE] register delta verify: %lld draws, %lld differ\n",
                    (long long)s_pl_vdraws, (long long)s_pl_vbad);
        pl_snap_release(vregs);
    }
    return s_pl_sub_regs;
}

/* One use of a list is through: every record that names it was played. The
 * title may write the copy from here on, so nothing before may move behind. */
static __forceinline void pl_list_done(volatile uint32_t *done)
{
    if (!done)
        return;
    _ReadWriteBarrier();
    *done = *done + 1u;
}

static DWORD WINAPI pl_submit_thread(LPVOID unused)
{
    uint64_t rd = 0;
    (void)unused;
    host_thread_name(GetCurrentThread(), L"nv2a-submit");
    for (;;) {
        uint64_t wr = (uint64_t)InterlockedCompareExchange64(&s_pl_wr_pub, 0, 0);
        if (rd == wr) {
            int spin;
            /* With few cores the decoder needs this one: no spin. */
            int spin_max = xbox_HostSpinAllowed() ? 4000 : 0;
            for (spin = 0; spin < spin_max && rd == wr; spin++) {
                YieldProcessor();
                wr = (uint64_t)InterlockedCompareExchange64(&s_pl_wr_pub, 0, 0);
            }
            if (rd == wr) {
                InterlockedIncrement64(&s_ps_sub_sleeps);
                InterlockedExchange(&s_pl_sub_sleeping, 1);
                MemoryBarrier();
                if ((uint64_t)InterlockedCompareExchange64(&s_pl_wr_pub, 0, 0) == rd)
                    WaitForSingleObject(s_pl_ev_data, 20);
                InterlockedExchange(&s_pl_sub_sleeping, 0);
                continue;
            }
        }
        while (rd < wr) {
            PlHead *h = (PlHead *)(s_pl_ring + rd % PL_RING_BYTES);
            switch (h->type) {
            case PL_DRAW: {
                PlDraw *r = (PlDraw *)h;
                pl_list_done(r->done);
                if (r->d.regs && !r->regs)
                    r->d.regs = pl_sub_regs_apply((const uint32_t *)((uint8_t *)r + pl_round(sizeof(PlDraw))),
                                                  r->nregs, r->vregs);
                s_pl_real->draw(&r->surf, &r->d);
                pl_snap_release(r->prog);
                pl_snap_release(r->cons);
                pl_snap_release(r->regs);
                break;
            }
            case PL_DRAWD: {
                PlDrawD *x = (PlDrawD *)h;
                const uint8_t *q = (const uint8_t *)x + pl_round(sizeof(PlDrawD));
                const uint32_t *rq = (const uint32_t *)q;
                uint32_t m = x->mask, a;
                unsigned long k;
                Nv2aGpuDraw dd;
                pl_list_done(x->done);
                q += pl_round(x->nregs * 8u);
                while (m) {
                    _BitScanForward(&k, m);
                    m &= m - 1;
                    memcpy(s_pl_sbody.raw + k * PL_BLK, q, PL_BLK);
                    q += PL_BLK;
                }
                if (pl_draw_delta() == 2) {
                    if (memcmp(q, s_pl_sbody.raw, sizeof s_pl_sbody.raw)) {
                        if (s_pl_dd_bad < 3)
                            fprintf(stderr, "[PIPE] draw state delta differs from the full copy\n");
                        InterlockedIncrement64(&s_pl_dd_bad);
                        memcpy(s_pl_sbody.raw, q, sizeof s_pl_sbody.raw);
                    }
                    q += sizeof s_pl_sbody.raw;
                }
                dd = s_pl_sbody.b.d;
                if (s_pl_sbody.b.has & PL_HAS_STATE) dd.state = &s_pl_sbody.b.rs;
                if (s_pl_sbody.b.has & PL_HAS_COMBINER) dd.combiner = &s_pl_sbody.b.rc;
                if (s_pl_sbody.b.has & PL_HAS_COMPOSITE) dd.xf.composite = s_pl_sbody.b.composite;
                if (x->prog) dd.xf.program = (const uint32_t (*)[4])x->prog->data;
                if (x->cons) dd.xf.constants = (const float (*)[4])x->cons->data;
                if (s_pl_sbody.b.has & PL_HAS_REGS)
                    dd.regs = x->regs ? (const uint32_t *)x->regs->data
                                      : pl_sub_regs_apply(rq, x->nregs, x->vregs);
                if (x->form == PL_IDX_LIST) {
                    dd.indices16 = x->list;
                } else if (x->form == PL_IDX_NARROW) {
                    dd.indices16 = (const uint16_t *)q;
                    q += pl_round(dd.index_count * 2u);
                } else if (dd.index_count) {
                    dd.indices = (const uint32_t *)q;
                    q += pl_round(dd.index_count * 4u);
                }
                for (a = 0; a < NV2A_GPU_ATTRS; a++)
                    if (s_pl_sbody.b.inl & (1u << a))
                        dd.attr[a].data = q + (uintptr_t)dd.attr[a].data;
                s_pl_real->draw(&s_pl_sbody.b.surf, &dd);
                pl_snap_release(x->prog);
                pl_snap_release(x->cons);
                pl_snap_release(x->regs);
                break;
            }
            case PL_CLEAR: {
                PlClear *r = (PlClear *)h;
                s_pl_real->clear(&r->surf, &r->rs, &r->c);
                break;
            }
            case PL_FLIP:
                s_pl_real->flip(&((PlFlip *)h)->front);
                break;
            case PL_SEM: {
                PlOp *r = (PlOp *)h;
                LONG64 us = (LONG64)(uint32_t)((uint32_t)(xbox_HostNowNs() / 1000u) - r->c);
                *(volatile uint32_t *)pb_host(r->a) = r->b;
                sem_written();
                InterlockedIncrement64(&s_ps_sem_n);
                InterlockedExchangeAdd64(&s_ps_sem_us, us);
                if (us > s_ps_sem_max_us)
                    InterlockedExchange64(&s_ps_sem_max_us, us);
                break;
            }
            case PL_LATCH: {
                PlOp *r = (PlOp *)h;
                *r->reg = r->a;
                break;
            }
            case PL_SWM: {
                PlOp *r = (PlOp *)h;
                xbox_Nv2aSwMethodRaise(r->a, r->b, r->c, 1000);
                break;
            }
            case PL_LIST_DONE:
                pl_list_done(((PlOp *)h)->reg);
                break;
            case PL_READ: {
                PlRead *r = (PlRead *)h;
                if (r->argb)
                    *r->ok = s_pl_real->read(r->va, r->x, r->y, r->w, r->height, r->argb);
                else
                    s_pl_real->store(r->va, r->bytes);
                break;
            }
            default:
                break;                  /* PL_WRAP */
            }
            rd += h->bytes;
            InterlockedExchange64(&s_pl_rd_pub, (LONG64)rd);
            if (InterlockedCompareExchange(&s_pl_dec_sleeping, 0, 0))
                SetEvent(s_pl_ev_space);
        }
    }
}

/* The submit thread's watchdog (always on with the pipeline; RECOMP_PB_WATCH=0
 * turns it off). A rare stall held one record in the submit thread for 0.4-4 s
 * while the back end's own clocks (draws, Map, Present) showed nothing: the
 * title waits on a fence behind it and the picture freezes. Ten times a
 * second this thread compares the submit thread's published read position
 * with the decoder's write position; when the submit thread has had work and
 * not finished its record for STALL_MS, it logs the record's type and the
 * call stacks of every thread in the process (where the submit thread waits,
 * and what holds what it waits for), then the submit thread's stack again
 * each second the stall lasts, and the stall's length when it ends. The hot
 * paths are unchanged: the positions are the ones the ring already
 * publishes. */
#define PL_WATCH_STALL_MS 500u
#define PL_WATCH_STALLS   20          /* stalls logged in a run */
#define PL_WATCH_FULL     4           /* of them with every thread's stack */
#define PL_WATCH_FRAME_MS 300u
static DWORD s_pl_sub_tid;

static const char *pl_type_name(uint32_t t)
{
    static const char *const n[] = { "?", "draw", "clear", "flip", "semaphore", "latch",
                                     "software method", "wrap", "draw", "read", "list done" };
    return t < sizeof n / sizeof n[0] ? n[t] : "?";
}

static DWORD WINAPI pl_watch_thread(LPVOID unused)
{
    uint64_t last_rd = 0, since = 0, next = 0;
    uint32_t type = 0, a = 0, b = 0;
    int stalled = 0, logged = 0;
    /* Frames: a hitch with the submit thread idle (the title or the decoder
     * stopped producing) is logged too, when frames were coming at >= 50 a
     * second and none came for FRAME_STALL_MS. */
    unsigned long f_last = recomp_snapshot_frames(), f_win = f_last, f_rate = 0;
    uint64_t f_since = xbox_HostNowNs(), f_win_at = f_since;
    int f_stalled = 0, f_logged = 0;
    (void)unused;
    host_thread_name(GetCurrentThread(), L"nv2a-submit-watch");
    for (;;) {
        uint64_t rd, wr, now;
        unsigned long f;
        Sleep(100);
        rd = (uint64_t)InterlockedCompareExchange64(&s_pl_rd_pub, 0, 0);
        wr = (uint64_t)InterlockedCompareExchange64(&s_pl_wr_pub, 0, 0);
        now = xbox_HostNowNs();
        f = recomp_snapshot_frames();
        if (f != f_last) {
            if (f_stalled)
                fprintf(stderr, "  [FRAME-STALL] ended: no frame for about %.0f ms\n", (now - f_since) / 1e6);
            f_stalled = 0;
            f_last = f;
            f_since = now;
        }
        if (now - f_win_at >= 1000000000ull) {
            f_rate = (unsigned long)((f - f_win) * 1000000000ull / (now - f_win_at));
            f_win = f;
            f_win_at = now;
        }
        if (!f_stalled && !stalled && f_rate >= 50 && now - f_since >= PL_WATCH_FRAME_MS * 1000000ull) {
            f_stalled = 1;
            f_rate = 0;             /* a new stall only after a second of frames again */
            if (f_logged++ < PL_WATCH_STALLS) {
                fprintf(stderr, "  [FRAME-STALL] no frame for %.0f ms; the submit thread is %s"
                                " (%.1f KB queued); the stacks follow\n", (now - f_since) / 1e6,
                        rd == wr ? "idle" : "busy", (wr - rd) / 1024.0);
                host_stacks_log("frame-stall", 0, 1);
            }
        }
        if (rd == wr || rd != last_rd) {
            if (stalled)
                fprintf(stderr, "  [SUBMIT-STALL] ended: the %s record held the submit thread"
                                " about %.0f ms\n", pl_type_name(type), (now - since) / 1e6);
            stalled = 0;
            last_rd = rd;
            since = now;
            continue;
        }
        if (!stalled && now - since >= PL_WATCH_STALL_MS * 1000000ull) {
            /* The record cannot be reused while the submit thread is on it:
             * the decoder only writes behind the published read position. */
            const PlHead *h = (const PlHead *)(s_pl_ring + rd % PL_RING_BYTES);
            type = h->type;
            a = b = 0;
            if (type == PL_SEM || type == PL_LATCH || type == PL_SWM) {
                a = ((const PlOp *)h)->a;
                b = ((const PlOp *)h)->b;
            }
            stalled = 1;
            if (logged++ >= PL_WATCH_STALLS)
                continue;
            fprintf(stderr, "  [SUBMIT-STALL] the submit thread has held one %s record"
                            " (0x%08X 0x%08X) for %.0f ms with %.1f KB queued behind it;"
                            " the stacks follow\n", pl_type_name(type), a, b, (now - since) / 1e6,
                    (wr - rd) / 1024.0);
            host_stacks_log("submit-stall", s_pl_sub_tid, logged <= PL_WATCH_FULL);
            next = now + 1000000000ull;
        } else if (stalled && logged <= PL_WATCH_STALLS && now >= next) {
            fprintf(stderr, "  [SUBMIT-STALL] still held after %.0f ms\n", (now - since) / 1e6);
            host_stacks_log("submit-stall", s_pl_sub_tid, 0);
            next = now + 1000000000ull;
        }
    }
}

/* The pipeline may not be turned on while the title runs: this back end cannot
 * be driven from a second thread, or the pipeline could not be set up. */
static int s_pl_never;

/* The pipeline in front of `real`, when RECOMP_PB_PIPELINE=1. */
static const Nv2aGpuBackend *pl_wrap(const Nv2aGpuBackend *real)
{
    if (s_pl_on < 0) {
        const char *e = getenv("RECOMP_PB_PIPELINE");
        s_pl_on = e && (e[0] == '1' || e[0] == 'a');
    }
    if (real) {
        /* The Direct3D 9 and OpenGL back ends turn the variable off when they
         * are installed (they run vertex programs on the executor's thread);
         * the settings menu may set it again. */
        static int asked;
        if (!asked) {
            const char *e = getenv("RECOMP_NV2A_BACKEND");
            asked = 1;
            s_pl_never |= e && (!_stricmp(e, "d3d9") || !_stricmp(e, "gl"));
        }
        s_pl_never |= real->narrow_indices && !real->any_thread;
    }
    if (!s_pl_on || !real || !real->draw)
        return real;
    if (!s_pl_ring) {
        HANDLE t;
        s_pl_ring = (uint8_t *)VirtualAlloc(NULL, PL_RING_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        s_pl_ev_data = CreateEventW(NULL, FALSE, FALSE, NULL);
        s_pl_ev_space = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!s_pl_ring || !s_pl_ev_data || !s_pl_ev_space) {
            fprintf(stderr, "  [PB-PIPE] could not set up the pipeline; the executor drives the back end itself\n");
            s_pl_on = 0;
            s_pl_never = 1;
            return real;
        }
        s_pl_real = real;
        t = CreateThread(NULL, 0, pl_submit_thread, NULL, 0, &s_pl_sub_tid);
        if (!t) {
            s_pl_on = 0;
            s_pl_never = 1;
            return real;
        }
        s_pl_running = 1;
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(t);
        {
            const char *w = getenv("RECOMP_PB_WATCH");
            if (!(w && w[0] == '0') && (t = CreateThread(NULL, 0, pl_watch_thread, NULL, 0, NULL)) != NULL)
                CloseHandle(t);
        }
        fprintf(stderr, "  [PB-PIPE] on: the executor decodes, thread nv2a-submit drives the back end"
                        " (%u MB ring)\n", PL_RING_BYTES >> 20);
    }
    s_pl_real = real;
    s_pl_proxy.draw = pl_draw;
    s_pl_proxy.clear = real->clear ? pl_clear : NULL;
    s_pl_proxy.flip = real->flip ? pl_flip : NULL;
    s_pl_proxy.read = real->read ? pl_read : NULL;
    s_pl_proxy.store = real->store ? pl_store : NULL;
    return &s_pl_proxy;
}

/* For the [PB-PIPE] statistics line. */
void nv2a_pb_pipeline_stats(uint64_t *records, uint64_t *full_waits, uint64_t *snaps, uint64_t *queued_bytes)
{
    *records = (uint64_t)s_pl_records;
    *full_waits = (uint64_t)s_pl_waits_full;
    *snaps = (uint64_t)s_pl_snaps;
    *queued_bytes = (uint64_t)(s_pl_wr_pub - s_pl_rd_pub);
}

static int pl_active(void)
{
    return s_pl_on == 1 && s_pl_ring && s_gpu_backend == &s_pl_proxy;
}
#define PL_HAVE_ALT 1

/* RECOMP_PB_PIPELINE=alt (A/B): on and off by turns, two seconds each,
 * switched at a flip after the ring has drained; each switch is logged so
 * the [PERF] lines between can be told apart. Called at every flip. */
static void pl_drain(void);
static int s_pl_alt = -1;
static void backend_take(void);
static void pl_alt_tick(void)
{
    static ULONGLONG next;
    ULONGLONG now;
    if (s_pl_alt < 0) {
        const char *e = getenv("RECOMP_PB_PIPELINE");
        s_pl_alt = e && e[0] == 'a';
    }
    if (!s_pl_alt || !s_pl_running)
        return;
    now = GetTickCount64();
    if (now < next)
        return;
    next = now + 2000;
    backend_take();
    if (s_gpu_backend == &s_pl_proxy) {
        pl_drain();
        s_gpu_backend = s_pl_real;
        fprintf(stderr, "[PB-PIPE] alt: off\n");
    } else if (s_gpu_backend == s_pl_real) {
        s_gpu_backend = &s_pl_proxy;
        fprintf(stderr, "[PB-PIPE] alt: on\n");
    }
}

/* RECOMP_PB_PIPELINE set again by the settings menu: on or off from the next
 * record. At a flip, like pl_alt_tick. */
static void pl_follow_setting(void)
{
    const char *e = getenv("RECOMP_PB_PIPELINE");
    const int want = e && (e[0] == '1' || e[0] == 'a');
    const Nv2aGpuBackend *real;

    if (s_pl_never || !s_gpu_backend || !s_gpu_backend->draw)
        return;
    s_pl_alt = want && e[0] == 'a';
    if (want == pl_active())
        return;
    if (want) {
        real = s_gpu_backend;
        s_pl_on = 1;
        s_pl_regs_sent = 0;             /* the submit thread's file starts from the whole one */
        s_gpu_backend = pl_wrap(real);
        if (s_gpu_backend == real)
            return;
    } else {
        pl_drain();
        s_gpu_backend = s_pl_real;
        s_pl_on = 0;
    }
    fprintf(stderr, "[PB-PIPE] %s by the settings menu\n", want ? "on" : "off");
}

/* Waits until the submit thread has played every record, a use of a list that
 * is through among them. */
static void pl_drain(void)
{
    if (s_pl_retired)
        pl_give_back();
    while ((uint64_t)InterlockedCompareExchange64(&s_pl_rd_pub, 0, 0) != s_pl_wr) {
        InterlockedExchange(&s_pl_dec_sleeping, 1);
        MemoryBarrier();
        if ((uint64_t)InterlockedCompareExchange64(&s_pl_rd_pub, 0, 0) != s_pl_wr)
            WaitForSingleObject(s_pl_ev_space, 5);
        InterlockedExchange(&s_pl_dec_sleeping, 0);
    }
}
#else
static const Nv2aGpuBackend *pl_wrap(const Nv2aGpuBackend *real) { return real; }
static int pl_active(void) { return 0; }
static void pl_drain(void) { }
static uint32_t s_reg_gen;
static uint64_t s_ps_swm_n, s_ps_drain_us, s_ps_raise_us, s_ps_swm_queued;
static uint32_t s_ps_swm_by[32];
enum { PL_SEM = 4, PL_LATCH, PL_SWM };
static void pl_op(uint32_t type, uint32_t a, uint32_t b, uint32_t c, volatile uint32_t *reg)
{
    (void)type; (void)a; (void)b; (void)c; (void)reg;
}
#endif

/* A use of a list is through on the executor's side. With the submit thread,
 * that one alone writes the counters, for the whole run, whoever draws at the
 * moment: the use travels behind the draws it was for. */
static void list_done(volatile uint32_t *done)
{
#if defined(_WIN32)
    if (s_pl_running) {
        pl_give_back();                 /* the one before found no draw to go with */
        s_pl_retired = done;
        if (!pl_active())
            pl_give_back();
        return;
    }
#endif
    *done = *done + 1u;
}

static void backend_set(const Nv2aGpuBackend *backend)
{
    const char *e = getenv("RECOMP_NV2A_INDICES16");    /* 0: 32 bits always */

    s_gpu_backend = pl_wrap(backend);
    s_takes_narrow = backend && (s_gpu_backend == backend || backend->any_thread)
                  && backend->narrow_indices && !(e && *e == '0');
    s_takes_lists = s_takes_narrow && backend->index_lists;
    if (backend && backend->narrow_indices)
        fprintf(stderr, "[PB] index lists: %s (RECOMP_NV2A_INDICES16)\n", s_takes_narrow ? "16 bits where they fit" : "32 bits");
}

#if defined(_WIN32)
/* The back end asked for while the submit thread runs (nv2a_gpu_backend.h).
 * Only the executor changes it: a back end whose device cannot be made takes
 * itself out from inside a draw on the submit thread, with others behind it. */
static void *volatile s_be_wish;
static volatile LONG s_be_wished;

static void backend_change(void)
{
    const Nv2aGpuBackend *want;

    do {
        InterlockedExchange(&s_be_wished, 0);
        want = (const Nv2aGpuBackend *)InterlockedCompareExchangePointer(&s_be_wish, NULL, NULL);
        idx_widen();                    /* an open batch: the new one may take 32 bits only */
        pl_drain();                     /* a draw played here may ask for another */
    } while (s_be_wished);
    backend_set(want);
}

/* The executor, before it looks at s_gpu_backend for a draw, a clear or a flip. */
static __forceinline void backend_take(void)
{
    if (s_be_wished)
        backend_change();
}
#else
static void backend_take(void) { }
#endif

void nv2a_gpu_backend_register(const Nv2aGpuBackend *backend)
{
#if defined(_WIN32)
    if (s_pl_running) {
        InterlockedExchangePointer(&s_be_wish, (void *)backend);
        InterlockedExchange(&s_be_wished, 1);
        return;
    }
#endif
    backend_set(backend);
}

const Nv2aGpuBackend *nv2a_gpu_backend_current(void)
{
    return s_gpu_backend;
}

/* Defined with the GPU-level draw path, below the rasteriser. */
static void gpu_surface_from(Nv2aGpuSurface *o, uint32_t color_offset,
                             uint32_t pitch, uint32_t bpp, uint32_t cx,
                             uint32_t cy, uint32_t cw, uint32_t ch);
static void gpu_current_surface(Nv2aGpuSurface *o);

/* The observer of what the back end drew (nv2a_gpu_drawn_observer). */
static void (*s_drawn_fn)(const Nv2aGpuSurface *s, const uint32_t r[4]);
static Nv2aGpuSurface s_drawn_told;     /* the surface and clips last told */
static int s_drawn_same;                /* and nothing since that needs telling again */

void nv2a_gpu_drawn_observer(void (*fn)(const Nv2aGpuSurface *s, const uint32_t r[4]))
{
    s_drawn_fn = fn;
    s_drawn_same = 0;
}

void nv2a_gpu_drawn_again(void)
{
    s_drawn_same = 0;
}

static void gpu_drawn(const Nv2aGpuSurface *s, const Nv2aRenderState *rs)
{
    uint32_t r[4];

    if (!s_drawn_fn
        || (s_drawn_same && !memcmp(s, &s_drawn_told, offsetof(Nv2aGpuSurface, aa_sx)))
        || !(rs->color_mask & 0x01010101u) || !nv2a_gpu_surface_scissor(s, r))
        return;
    s_drawn_told = *s;
    s_drawn_same = 1;
    s_drawn_fn(s, r);
}

static int backend_draws(void)
{
    return s_backend && s_backend->draw;
}

static void current_surface(Nv2aSurface *out)
{
    out->color_va        = dma_resolve(s_gpu.color_offset);
    out->width           = s_gpu.clip_w;
    out->height          = s_gpu.clip_h;
    out->pitch           = s_gpu.pitch;
    out->bytes_per_pixel = surface_bpp();
    out->aa_sx           = s_gpu.aa_sx > 1.5f ? 2 : 1;
    out->aa_sy           = s_gpu.aa_sy > 1.5f ? 2 : 1;
}

/* Render state in the NV2A's own values, gathered from what the executor
 * tracks and from the register mirror for what it does not (culling, the
 * depth range). */
static void current_render_state(Nv2aRenderState *r)
{
    r->blend_enable      = s_gpu.blend_enable;
    r->blend_src         = s_gpu.blend_sfactor;
    r->blend_dst         = s_gpu.blend_dfactor;
    r->blend_eq          = s_gpu.blend_equation;
    r->blend_color       = s_gpu.blend_color;
    r->alpha_test_enable = s_gpu.alpha_test;
    r->alpha_func        = s_gpu.alpha_func;
    r->alpha_ref         = s_gpu.alpha_ref;
    r->depth_test_enable = s_gpu.depth_test;
    r->depth_func        = s_gpu.depth_func;
    r->depth_write       = s_gpu.depth_mask;
    r->color_mask        = s_gpu.color_mask;
    r->cull_enable       = s_reg[0x0308 / 4];        /* SET_CULL_FACE_ENABLE */
    r->cull_face         = s_reg[0x039C / 4];        /* SET_CULL_FACE */
    r->front_face        = s_reg[0x03A0 / 4];        /* SET_FRONT_FACE */
    r->zeta_va           = s_gpu.zeta_offset ? dma_resolve(s_gpu.zeta_offset) : 0;
    r->depth_min         = reg_f(0x0394);            /* SET_CLIP_MIN */
    r->depth_max         = reg_f(0x0398);            /* SET_CLIP_MAX */
    {
        /* SET_ZMIN_MAX_CONTROL: CULL_NEAR_FAR_EN in bits 0-3, ZCLAMP_EN in
         * bits 4-7 (1 = clamp). Never sent: clip, as before it was read. */
        uint32_t z = s_reg[0x1D78 / 4];
        r->depth_clip = !s_zminmax_seen || (((z >> 4) & 0xF) == 0 && (z & 0xF) != 0);
    }
    r->stencil_enable    = s_reg[0x032C / 4];        /* SET_STENCIL_TEST_ENABLE */
    r->stencil_write_mask = s_reg[0x0360 / 4];       /* SET_STENCIL_MASK */
    r->stencil_func      = s_reg[0x0364 / 4];        /* SET_STENCIL_FUNC */
    r->stencil_ref       = s_reg[0x0368 / 4];        /* SET_STENCIL_FUNC_REF */
    r->stencil_func_mask = s_reg[0x036C / 4];        /* SET_STENCIL_FUNC_MASK */
    r->stencil_fail      = s_reg[0x0370 / 4];        /* SET_STENCIL_OP_FAIL */
    r->stencil_zfail     = s_reg[0x0374 / 4];        /* SET_STENCIL_OP_ZFAIL */
    r->stencil_zpass     = s_reg[0x0378 / 4];        /* SET_STENCIL_OP_ZPASS */
    r->z_perspective     = (s_reg[0x0290 / 4] >> 16) & 1;  /* SET_CONTROL0 */
    r->poly_offset_fill  = s_reg[0x0338 / 4];        /* SET_POLY_OFFSET_FILL_ENABLE */
    r->poly_offset_factor = reg_f(0x0384);           /* SET_POLYGON_OFFSET_SCALE_FACTOR */
    r->poly_offset_units = reg_f(0x0388);            /* SET_POLYGON_OFFSET_BIAS */
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb);
static uint32_t tex_face_stride(const Texture *t);
static uint32_t tex_face_stride_raw(const Texture *t);
static int sample_tex(const Texture *t, uint32_t face_offset,
                      uint32_t u, uint32_t v, uint32_t *argb);
static uint32_t expand(uint32_t v, uint32_t bits);
static uint32_t linear_twin(uint32_t fmt);

int nv2a_gpu_decode_texture(const Nv2aGpuTexture *tex, uint32_t *argb_out)
{
    return nv2a_gpu_decode_texture_level(tex, 0, argb_out);
}

/* A whole 2D image at once, for the formats titles stream most.
 *
 * Decoding through sample_tex costs a call, a wrap, a format switch and --
 * for a swizzled image -- the swizzle masks rebuilt for every texel: about
 * 55 ms a megabyte, which put 15-40 ms hitches on the executor whenever a
 * title brought in a few textures (Forza while loading and racing). Here
 * the swizzle is separable, offset(x, y) = dx[x] | dy[y], so two small
 * tables stand for it, and each format converts a row in a tight loop.
 * Returns 0 for anything else; the caller then samples texel by texel. */
static uint8_t s_ex5[32], s_ex6[64], s_ex4[16];

static void expand_tables(void)
{
    uint32_t x;
    if (s_ex5[31])
        return;
    for (x = 0; x < 64; x++) s_ex6[x] = (uint8_t)expand(x, 6);
    for (x = 0; x < 16; x++) s_ex4[x] = (uint8_t)expand(x, 4);
    for (x = 0; x < 32; x++) s_ex5[x] = (uint8_t)expand(x, 5);
}

/* A DXT1/3/5 image or volume, whole (nv2a_dxt.h). */
static int decode_dxt(const Texture *t, uint32_t *out)
{
    return nv2a_dxt_decode(pb_host(t->offset), t->color, t->width, t->height,
                           t->depth > 1 ? t->depth : 1, out);
}

static int decode_fast(const Texture *t, uint32_t *out)
{
    static uint32_t *dx, *dy, *dz;
    static uint32_t dn;
    const uint8_t *base = pb_host(t->offset);
    uint32_t w = t->width, h = t->height, d = t->depth > 1 ? t->depth : 1;
    uint32_t fmt = t->color, x, y, z, swz;

    if (!w || !h)
        return 0;
    swz = d3d8_format_is_swizzled(fmt);
    /* A volume is swizzled in three dimensions, as separable as two: the
     * same tables plus one for Z, slice after slice. Linear volumes are
     * left to the sampler. */
    if (d > 1 && !swz)
        return 0;
    if (swz)
        fmt = linear_twin(fmt);
    switch (fmt) {
    case 0x12: case 0x1E: case 0x0B: case 0x10: case 0x1C: case 0x11: case 0x1D:
    case 0x13: case 0x1F:
        break;
    default:
        return 0;
    }
    if (fmt == 0x0B && !t->palette)
        return 0;
    expand_tables();
    if (swz) {
        uint32_t mx, my, mz, need = w > h ? w : h;
        if (d > need)
            need = d;
        if (need > dn) {
            uint32_t *a = (uint32_t *)realloc(dx, need * 4), *b, *c;
            if (!a)
                return 0;
            dx = a;
            b = (uint32_t *)realloc(dy, need * 4);
            if (!b)
                return 0;
            dy = b;
            c = (uint32_t *)realloc(dz, need * 4);
            if (!c)
                return 0;
            dz = c;
            dn = need;
        }
        if (d > 1)
            xbox_swizzle_masks_3d(w, h, d, &mx, &my, &mz);
        else
            xbox_swizzle_masks(w, h, &mx, &my), mz = 0;
        for (x = 0; x < w; x++) dx[x] = swizzle_deposit(x, mx);
        for (y = 0; y < h; y++) dy[y] = swizzle_deposit(y, my);
        for (z = 0; z < d; z++) dz[z] = swizzle_deposit(z, mz);
    }
    for (z = 0; z < d; z++)
    for (y = 0; y < h; y++) {
        uint32_t *o = out + ((size_t)z * h + y) * w;
        const uint8_t *row = swz ? base : base + (size_t)y * t->pitch;
        /* texel index of (x, y, z) within `row` */
#define IDX(x) (swz ? (dz[z] | dy[y] | dx[x]) : (x))
        switch (fmt) {
        case 0x12:
            if (!swz) {
                memcpy(o, row, (size_t)w * 4);
                break;
            }
            for (x = 0; x < w; x++) o[x] = ((const uint32_t *)row)[IDX(x)];
            break;
        case 0x1E:
            for (x = 0; x < w; x++) o[x] = ((const uint32_t *)row)[IDX(x)] | 0xFF000000u;
            break;
        case 0x0B: {
            const uint32_t *pal = (const uint32_t *)pb_host(t->palette);
            for (x = 0; x < w; x++) o[x] = pal[row[IDX(x)]];
            break;
        }
        case 0x10:
            for (x = 0; x < w; x++) {
                uint32_t v = ((const uint16_t *)row)[IDX(x)];
                o[x] = ((v & 0x8000u) ? 0xFF000000u : 0u) | ((uint32_t)s_ex5[(v >> 10) & 31] << 16)
                     | ((uint32_t)s_ex5[(v >> 5) & 31] << 8) | s_ex5[v & 31];
            }
            break;
        case 0x1C:
            for (x = 0; x < w; x++) {
                uint32_t v = ((const uint16_t *)row)[IDX(x)];
                o[x] = 0xFF000000u | ((uint32_t)s_ex5[(v >> 10) & 31] << 16)
                     | ((uint32_t)s_ex5[(v >> 5) & 31] << 8) | s_ex5[v & 31];
            }
            break;
        case 0x11:
            for (x = 0; x < w; x++) {
                uint32_t v = ((const uint16_t *)row)[IDX(x)];
                o[x] = 0xFF000000u | ((uint32_t)s_ex5[(v >> 11) & 31] << 16)
                     | ((uint32_t)s_ex6[(v >> 5) & 63] << 8) | s_ex5[v & 31];
            }
            break;
        case 0x1D:
            for (x = 0; x < w; x++) {
                uint32_t v = ((const uint16_t *)row)[IDX(x)];
                o[x] = ((uint32_t)s_ex4[(v >> 12) & 15] << 24) | ((uint32_t)s_ex4[(v >> 8) & 15] << 16)
                     | ((uint32_t)s_ex4[(v >> 4) & 15] << 8) | s_ex4[v & 15];
            }
            break;
        case 0x13:
            for (x = 0; x < w; x++) {
                uint32_t v = row[IDX(x)];
                o[x] = 0xFF000000u | (v << 16) | (v << 8) | v;
            }
            break;
        case 0x1F:
            for (x = 0; x < w; x++) o[x] = ((uint32_t)row[IDX(x)] << 24) | 0x00FFFFFFu;
            break;
        }
#undef IDX
    }
    return 1;
}

int nv2a_gpu_decode_texture_level(const Nv2aGpuTexture *tex, uint32_t level,
                                  uint32_t *argb_out)
{
    Texture t;
    uint32_t x, y, lv, w, h;

    /* A stage of its own rather than texs[0] borrowed and put back: the
     * descriptor may describe any stage, and the sampler only reads `t`. */
    memset(&t, 0, sizeof t);
    t.offset  = tex->offset;
    t.width   = tex->width;
    t.height  = tex->height;
    t.pitch   = tex->pitch;
    t.color   = tex->color;
    t.addr_u  = 3;
    t.addr_v  = 3;
    t.palette = tex->palette;
    t.levels  = 1;
    t.depth   = tex->depth > 1 ? tex->depth : 1;
    t.valid   = tex->valid && tex->width && tex->height
             && level < (tex->levels ? tex->levels : 1);
    if (!t.valid)
        return 0;
    /* Each level is an image of its own, stored right after the one before:
     * step to it and decode it as a one-level texture. */
    for (lv = 0; lv < level; lv++) {
        t.offset += tex_face_stride_raw(&t);
        t.width  = t.width  > 1 ? t.width  >> 1 : 1;
        t.height = t.height > 1 ? t.height >> 1 : 1;
        t.depth  = t.depth  > 1 ? t.depth  >> 1 : 1;
    }
    w = t.width; h = t.height;
    if (decode_dxt(&t, argb_out) || decode_fast(&t, argb_out)) {
        /* RECOMP_TEX_DECODE_VERIFY=1 (diagnosis): the per-texel path too,
         * and every texel compared. */
        static int verify = -1;
        if (verify < 0) {
            const char *e = getenv("RECOMP_TEX_DECODE_VERIFY");
            verify = e && *e == '1';
        }
        if (verify) {
            static unsigned checked, bad;
            uint32_t px, diff = 0;
            for (t.slice = 0; t.slice < t.depth; t.slice++)
                for (y = 0; y < h; y++)
                    for (x = 0; x < w; x++)
                        if (sample_tex(&t, 0, x, y, &px)
                            && px != argb_out[((size_t)t.slice * h + y) * w + x])
                            diff++;
            checked++;
            if (diff) bad++;
            if (diff || (checked & 255) == 1)
                fprintf(stderr, "[TEX-VERIFY] fmt 0x%02X %ux%ux%u: %u texels differ"
                                " (%u textures checked, %u differed)\n",
                        tex->color, w, h, t.depth, diff, checked, bad);
        }
        return 1;
    }
    {
        /* A volume decodes slice after slice: argb_out holds w*h*depth.
         * Texel by texel is the slow way: name what still takes it. */
        static unsigned slow_lines;
        uint64_t t0 = xbox_HostNowNs();
        for (t.slice = 0; t.slice < t.depth; t.slice++) {
            uint32_t *o = argb_out + (size_t)t.slice * w * h;
            for (y = 0; y < h; y++)
                for (x = 0; x < w; x++)
                    if (!sample_tex(&t, 0, x, y, &o[(size_t)y * w + x]))
                        return 0;
        }
        if (slow_lines < 32 && (uint64_t)w * h * t.depth >= 4096) {
            slow_lines++;
            fprintf(stderr, "  [TEX] fmt 0x%02X %ux%ux%u level %u decoded texel by texel: %.1f ms\n",
                    tex->color, w, h, t.depth, level, (xbox_HostNowNs() - t0) / 1e6);
        }
    }
    return 1;
}

/* Bytes from one cube face to the next, as the sampler steps them. */
uint32_t nv2a_gpu_texture_face_stride(const Nv2aGpuTexture *tex)
{
    Texture t;

    memset(&t, 0, sizeof t);
    t.width = tex->width; t.height = tex->height; t.pitch = tex->pitch;
    t.color = tex->color; t.levels = tex->levels;
    return tex_face_stride(&t);
}

/* Bytes of level 0 alone: the image as stored, without the smaller levels
 * or the cube-face alignment (what names a texture in a pack, tex_pack.h). */
uint32_t nv2a_gpu_texture_level0_bytes(const Nv2aGpuTexture *tex)
{
    Texture t;

    memset(&t, 0, sizeof t);
    t.width = tex->width; t.height = tex->height; t.pitch = tex->pitch;
    t.color = tex->color; t.levels = 1; t.depth = tex->depth;
    return tex_face_stride_raw(&t);
}

/* Face `face` (0..5: +X -X +Y -Y +Z -Z) of a cube texture, level 0. */
int nv2a_gpu_decode_texture_face(const Nv2aGpuTexture *tex, uint32_t face,
                                 uint32_t *argb_out)
{
    Texture t;
    uint32_t x, y, off;

    memset(&t, 0, sizeof t);
    t.offset  = tex->offset;
    t.width   = tex->width;
    t.height  = tex->height;
    t.pitch   = tex->pitch;
    t.color   = tex->color;
    t.addr_u  = 3;
    t.addr_v  = 3;
    t.palette = tex->palette;
    t.levels  = tex->levels;
    t.cube    = 1;
    t.valid   = tex->valid && tex->width && tex->height && face < 6;
    if (!t.valid)
        return 0;
    off = face * tex_face_stride(&t);
    {
        /* A face is a 2D image of its own at its offset: the row decoder. */
        Texture f = t;
        f.offset += off;
        f.cube = 0;
        if (decode_fast(&f, argb_out))
            return 1;
    }
    for (y = 0; y < tex->height; y++)
        for (x = 0; x < tex->width; x++)
            if (!sample_tex(&t, off, x, y, &argb_out[(size_t)y * tex->width + x]))
                return 0;
    return 1;
}

int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out)
{
    Texture saved = s_gpu.texs[0];
    uint32_t x, y;
    int ok = 1;

    s_gpu.texs[0].offset = tex->offset;
    s_gpu.texs[0].width  = tex->width;
    s_gpu.texs[0].height = tex->height;
    s_gpu.texs[0].pitch  = tex->pitch;
    s_gpu.texs[0].color  = tex->color;
    s_gpu.texs[0].addr_u = 3;
    s_gpu.texs[0].addr_v = 3;
    s_gpu.texs[0].palette = 0;          /* ponytail: no palettised formats */
    s_gpu.texs[0].levels = 1;
    s_gpu.texs[0].filter = 0;
    s_gpu.texs[0].cube   = 0;
    s_gpu.texs[0].valid  = 1;
    for (y = 0; y < tex->height && ok; y++)
        for (x = 0; x < tex->width; x++)
            if (!sample_texture(x, y, &argb_out[(size_t)y * tex->width + x])) {
                ok = 0;
                break;
            }
    s_gpu.texs[0] = saved;
    return ok;
}

/* Swizzled colour surfaces (SURFACE_FORMAT type 2, log2 width/height in bits
 * 16-19/24-27): render-to-texture. The pixel at (x, y) lives at the same
 * Morton offset a swizzled texture of that size uses, so the texture sampler
 * reads back what was drawn. Written row-major instead, every render target a
 * title samples later comes back scrambled -- SSX 3 draws six 128x128 rider
 * shadow maps per frame and projects them onto the snow. s_swz_* are set with
 * the surface, before the batch's pixels. RECOMP_SWIZZLED_RT=0 writes
 * row-major. */
static int s_swz_on;
static uint32_t s_swz_mx, s_swz_my;

static void surface_swizzle_update(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("RECOMP_SWIZZLED_RT");
        enabled = !(e && e[0] == '0');
    }
    s_swz_on = enabled && ((s_gpu.format >> 8) & 0xF) == 2;
    if (s_swz_on)
        xbox_swizzle_masks(1u << ((s_gpu.format >> 16) & 0xF),
                           1u << ((s_gpu.format >> 24) & 0xF),
                           &s_swz_mx, &s_swz_my);
}

/* What CLEAR_SURFACE covers, as r = x0, y0, x1, y1 in real pixels with
 * exclusive ends: CLEAR_RECT, which D3D sends with every clear (its rectangles
 * cut to the viewport), or the surface clip before the first one.
 *
 * On a swizzled surface the rect is not bounded by the clip: SSX 3 clears its
 * 128x128 shadow maps whole but draws them through a 124x124 clip, and samples
 * them clamped -- the ring the clip leaves must be the clear colour, or
 * everything outside a shadow is dark. A linear surface's size is only known
 * by its clip, so the rect stays within it. It is in logical pixels like the
 * clips. A title that clears a part of a frame it has already drawn (a mirror,
 * a split screen) lost the rest when the rect was ignored here.
 *
 * Returns 0 when nothing is covered. */
static int clear_area(uint32_t r[4])
{
    int sent = (s_gpu.clear_rect_set & 3) == 3;
    uint32_t x0 = s_gpu.clear_rect_h & 0xFFFF, x1 = (s_gpu.clear_rect_h >> 16) + 1;
    uint32_t y0 = s_gpu.clear_rect_v & 0xFFFF, y1 = (s_gpu.clear_rect_v >> 16) + 1;

    r[0] = s_gpu.clip_x; r[2] = s_gpu.clip_x + s_gpu.clip_w;
    r[1] = s_gpu.clip_y; r[3] = s_gpu.clip_y + s_gpu.clip_h;
    if (((s_gpu.format >> 8) & 0xF) == 2) {
        uint32_t sw = 1u << ((s_gpu.format >> 16) & 0xF);
        uint32_t sh = 1u << ((s_gpu.format >> 24) & 0xF);
        if (sent) {
            r[0] = x0; r[2] = x1;
            r[1] = y0; r[3] = y1;
        }
        if (r[2] > sw) r[2] = sw;
        if (r[3] > sh) r[3] = sh;
    } else if (sent) {
        x0 *= (uint32_t)s_gpu.aa_sx; x1 *= (uint32_t)s_gpu.aa_sx;
        y0 *= (uint32_t)s_gpu.aa_sy; y1 *= (uint32_t)s_gpu.aa_sy;
        if (x0 > r[0]) r[0] = x0;
        if (y0 > r[1]) r[1] = y0;
        if (x1 < r[2]) r[2] = x1;
        if (y1 < r[3]) r[3] = y1;
    }
    return r[0] < r[2] && r[1] < r[3];
}

static void clear_surface(uint32_t param)
{
    uint32_t area[4];
    uint32_t bpp = surface_bpp();
    uint32_t y, x;
    /* the channels it clears: 0x10 red, 0x20 green, 0x40 blue, 0x80 alpha */
    const uint32_t set = (param & 0x10 ? 0x00FF0000u : 0) | (param & 0x20 ? 0x0000FF00u : 0)
                       | (param & 0x40 ? 0x000000FFu : 0) | (param & 0x80 ? 0xFF000000u : 0);
    const uint16_t set16 = (uint16_t)((param & 0x10 ? 0xF800 : 0) | (param & 0x20 ? 0x07E0 : 0)
                                      | (param & 0x40 ? 0x001F : 0));

    backend_take();
    /* A GPU-level back end clears its own targets; guest memory is not
     * touched. The rectangle is the one the CPU path below fills. */
    if (s_gpu_backend && s_gpu_backend->clear) {
        Nv2aGpuSurface surf;
        Nv2aRenderState rs;
        Nv2aGpuClear c;

        if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0
            || !clear_area(area))
            return;
        gpu_current_surface(&surf);
        current_render_state(&rs);
        c.flags = param;
        c.argb = s_gpu.clear_color;
        c.zstencil = s_gpu.zstencil_clear;
        c.x0 = area[0]; c.y0 = area[1]; c.x1 = area[2]; c.y1 = area[3];
        s_gpu_backend->clear(&surf, &rs, &c);
        if (s_drawn_fn && (param & NV097_CLEAR_COLOR_MASK)) {
            s_drawn_same = 0;
            s_drawn_fn(&surf, area);
        }
        s_gpu.clears++;
        /* The window shows what the back end presents; it still has to be
         * opened, and this is where the CPU path opens it (see the end). */
        xbox_FramebufferWindowStart();
        return;
    }
    /* A back end clears colour and/or depth/stencil itself (flags are the
     * CLEAR_SURFACE bits: Z 0x1, stencil 0x2, colour 0xF0). */
    if (s_backend && s_backend->clear) {
        Nv2aSurface surf;
        Nv2aRenderState rs;

        if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0)
            return;
        current_surface(&surf);
        current_render_state(&rs);
        s_backend->clear(&surf, &rs, param, s_gpu.clear_color,
                         s_gpu.zstencil_clear);
        s_gpu.clears++;
        return;
    }
    if (!(param & NV097_CLEAR_COLOR_MASK))
        return;                            /* depth/stencil only */
    if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0
        || !clear_area(area))
        return;
    {
        uint32_t base = dma_resolve(s_gpu.color_offset);
        if (surface_write_refused(base,
                                  (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch,
                                  "clear"))
            return;
        s_gpu.color_base = base;
    }

    surface_swizzle_update();
    if (s_swz_on) {
        uint8_t *base = pb_host(s_gpu.color_base);
        uint16_t v16 = (uint16_t)(((s_gpu.clear_color >> 8) & 0xF800)
                                | ((s_gpu.clear_color >> 5) & 0x07E0)
                                | ((s_gpu.clear_color >> 3) & 0x001F));
        for (y = area[1]; y < area[3]; y++)
            for (x = area[0]; x < area[2]; x++) {
                size_t i = swizzle_deposit(x, s_swz_mx) | swizzle_deposit(y, s_swz_my);
                if (bpp == 4) {
                    uint32_t *p = (uint32_t *)base + i;
                    *p = (s_gpu.clear_color & set) | (*p & ~set);
                } else if (bpp == 2) {
                    uint16_t *p = (uint16_t *)base + i;
                    *p = (uint16_t)((v16 & set16) | (*p & ~set16));
                }
            }
    } else
    for (y = area[1]; y < area[3]; y++) {
        uint8_t *row = pb_host(s_gpu.color_base) + (size_t)y * s_gpu.pitch;
        if (bpp == 4) {
            uint32_t *p = (uint32_t *)row;
            for (x = area[0]; x < area[2]; x++)
                p[x] = (s_gpu.clear_color & set) | (p[x] & ~set);
        } else if (bpp == 2) {
            /* The clear value is always given as A8R8G8B8; a 16-bit surface
             * takes the same colour reduced to 5:6:5. */
            uint16_t v = (uint16_t)(((s_gpu.clear_color >> 8) & 0xF800)
                                  | ((s_gpu.clear_color >> 5) & 0x07E0)
                                  | ((s_gpu.clear_color >> 3) & 0x001F));
            uint16_t *p = (uint16_t *)row;
            for (x = area[0]; x < area[2]; x++)
                p[x] = (uint16_t)((v & set16) | (p[x] & ~set16));
        }
    }
    /* A colour clear makes this the drawn surface: a frame that only clears
     * and CPU-blits (a Bink video) otherwise flips a stale buffer. Swizzled
     * targets are textures and stay out. */
    if (!s_swz_on)
        note_drawn();
    s_gpu.clears++;
    /* Progress markers, interleaved with everything else in the log. The
     * summary says drawing stopped; only a marker next to the surrounding
     * activity says what the title was doing when it stopped. */
    if ((s_gpu.clears % 100) == 0)
        fprintf(stderr, "  [GPU] clear #%u\n", s_gpu.clears);
    /* Distinct clear colours actually used. "Cleared to black" and "the clear
     * never ran" look identical in the framebuffer, and only one of them is a
     * bug -- so record what was asked for, not just how often. */
    {
        static uint32_t seen[8];
        static int n;
        int i;
        for (i = 0; i < n; i++)
            if (seen[i] == s_gpu.clear_color) break;
        if (i == n && n < 8) {
            seen[n++] = s_gpu.clear_color;
            fprintf(stderr, "  [GPU] clear colour 0x%08X -> surface 0x%08X"
                            " (%ubpp)\n",
                    s_gpu.clear_color, s_gpu.color_offset, surface_bpp());
        }
    }

    /* Prove the pixel path end to end, independent of whether the title has
     * given us any geometry yet.
     *
     * "Nothing on screen" has three very different causes -- the surface
     * address or pitch is wrong, the rasteriser is broken, or the title's
     * vertex buffers are empty -- and they are indistinguishable from a black
     * window. RECOMP_RASTER_TEST draws one known triangle into the surface
     * just cleared, so a visible triangle rules out the first two and leaves
     * only the third. On Wreckless it is the third: attribute 0 decodes
     * correctly (float, size 2, stride 16) and the buffer it points at stays
     * zero.
     *
     * ponytail: bring-up aid, not a feature. It costs one branch per clear. */
    static int raster_test = -1;
    if (raster_test < 0)
        raster_test = getenv("RECOMP_RASTER_TEST") != NULL;
    if (raster_test) {
        static int announced;
        /* Every clear, not once: the title clears each frame and double-buffers,
         * so a triangle drawn a single time is erased before anyone sees it. */
        if (s_gpu.clip_w && s_gpu.clip_h) {
            float a[2], b[2], c[2];
            a[0] = s_gpu.clip_w * 0.5f; a[1] = s_gpu.clip_h * 0.15f;
            b[0] = s_gpu.clip_w * 0.85f; b[1] = s_gpu.clip_h * 0.85f;
            c[0] = s_gpu.clip_w * 0.15f; c[1] = s_gpu.clip_h * 0.85f;
            raster_triangle(a, b, c, 0xFFFF00FFu, NULL);  /* magenta: never a clear colour */
            if (announced++ == 0)
            fprintf(stderr, "  [GPU] raster self-test: triangle (%.0f,%.0f)"
                            " (%.0f,%.0f) (%.0f,%.0f) into 0x%08X %ubpp\n",
                    a[0], a[1], b[0], b[1], c[0], c[1],
                    s_gpu.color_offset, surface_bpp());
        }
    }

    /* Show the surface actually being drawn into. A title that double-buffers
     * renders into the back buffer, so following AvSetDisplayMode's address
     * would show the one nothing is writing. */
    /* The window has to read where the pixels actually are, which is the
     * resolved address rather than the DMA-object offset. */
    /* Only until the title flips. Following the draw surface on every scan
     * shows the buffer being written right now, half a frame at a time; past
     * the first flip the window is repointed at the finished one instead. */
    if (s_gpu.flips == 0) {
        xbox_FramebufferWindowSet(dma_resolve(s_gpu.color_offset), s_gpu.pitch);
        xbox_FramebufferWindowSetAA(s_gpu.aa_sy > 1.5f ? 2 : 1);
    }

    /* And open the window, rather than waiting for AvSetDisplayMode to do it.
     *
     * That was the only caller, so a title which draws before setting a display
     * mode -- or never sets one at all -- got no window however much it
     * rendered. The Xbox Dashboard clears a 1280x960 surface at 0x00088000 on
     * its first frame and had not called AvSetDisplayMode by then, so
     * RECOMP_FB_WINDOW=1 was set, the executor knew the address and the pitch,
     * and nothing appeared.
     *
     * Here is the better trigger anyway: this runs when a surface address is
     * known to be real, because a clear just used it. Idempotent and gated on
     * RECOMP_FB_WINDOW, so the cost is one interlocked compare per clear. */
    xbox_FramebufferWindowStart();
}


/* ── Rasteriser ──────────────────────────────────────────────────────────
 *
 * Fills triangles straight into the guest framebuffer, the same memory
 * clear_surface() writes and the framebuffer window already shows. That is the
 * whole reason it is done on the CPU rather than through D3D: nothing new has
 * to be plumbed for the result to be visible.
 *
 * ponytail: flat-shaded, no depth buffer, no texturing, no perspective
 * correction, and only batches whose attribute 0 is already in screen space.
 * A title running a vertex program hands over object-space positions that mean
 * nothing without executing the program, so those batches are counted and
 * skipped rather than drawn somewhere wrong. Upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c once vertex programs are
 * translated; this exists to get the first geometry on screen for every title,
 * which in practice is UI, HUD and 2D overlays -- all pre-transformed.
 */

/* One texel, in the title's own format.
 *
 * The codes are the NV097 colour field, which is the Xbox D3DFMT_ enum --
 * src/d3d/d3d8_xbox.h is the table, and it is the table to check against
 * rather than recollection: 0x1E is LIN_X8R8G8B8 and not, as this first read
 * it, a byte-reversed BGRA. Getting that one wrong turned an opaque black
 * render target into a screen of pure blue, which is the kind of wrong that
 * looks like content.
 *
 * Only the linear (LIN_) formats are read. A swizzled texture stores its
 * texels in Morton order rather than in rows, so reading one as if it had a
 * pitch does not give a slightly wrong colour, it gives a different image --
 * and inventing that image is exactly what this is not for. An unsupported
 * format samples nothing and the caller keeps the vertex colour, which is
 * visibly wrong rather than quietly wrong.
 *
 * Nearest texel, whatever SET_TEXTURE_FILTER asked for, unless the title opts
 * in to RECOMP_TEX_BILINEAR or RECOMP_TEX_ANISO (tex_filter_config below).
 */
/* Off the edge of the texture, the way the title asked for.
 *
 * Refusing to sample instead is not neutral: it hands the caller back the
 * vertex colour, so a pass whose coordinates reach the last texel by half a
 * texel gets a bright line down the edge of the screen. The dashboard's
 * resolve does exactly that -- its last column and last row, 1119 pixels of
 * white on a black frame, from a rounding step at the boundary.
 */
static uint32_t wrap_coord(uint32_t c, uint32_t size, uint32_t mode)
{
    /* Coordinates are signed: a bilinear tap one texel left of or above
     * texel 0 is -1, which must wrap to the far edge or clamp to 0 -- as an
     * unsigned value it clamped to the far edge instead. */
    int32_t sc = (int32_t)c, n = (int32_t)size;
    if (!size)
        return 0;
    if (mode == 1)                         /* wrap */
        return (uint32_t)(((sc % n) + n) % n);
    if (mode == 2) {                       /* mirror */
        int32_t m = ((sc % (2 * n)) + 2 * n) % (2 * n);
        return (uint32_t)(m < n ? m : 2 * n - 1 - m);
    }
    return sc < 0 ? 0u : (sc >= n ? size - 1 : c);   /* clamp, and the rest */
}

static uint32_t expand(uint32_t v, uint32_t bits)
{
    return d3d8_expand_channel(v, bits);
}

/* The linear format that decodes the same texels as a swizzled one.
 *
 * Swizzling changes where a texel lives, not what it says: A8R8G8B8 (0x06) and
 * LIN_A8R8G8B8 (0x12) are the same four bytes in the same order. So the whole
 * difference is the address calculation, and one of those lets every format
 * below serve both. Pairs read off the table in d3d8_xbox.h rather than
 * recalled -- the comment above this one is about getting exactly that wrong. */
static uint32_t linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;                /* L8        -> LIN_L8        */
    case 0x01: return 0x1B;                /* AY8       -> LIN_AY8       */
    case 0x02: return 0x10;                /* A1R5G5B5  -> LIN_A1R5G5B5  */
    case 0x03: return 0x1C;                /* X1R5G5B5  -> LIN_X1R5G5B5  */
    case 0x04: return 0x1D;                /* A4R4G4B4  -> LIN_A4R4G4B4  */
    case 0x05: return 0x11;                /* R5G6B5    -> LIN_R5G6B5    */
    case 0x06: return 0x12;                /* A8R8G8B8  -> LIN_A8R8G8B8  */
    case 0x07: return 0x1E;                /* X8R8G8B8  -> LIN_X8R8G8B8  */
    case 0x19: return 0x1F;                /* A8        -> LIN_A8        */
    default:   return fmt;                 /* already linear, or unhandled */
    }
}

static int zbuf_word(uint32_t addr, uint32_t x, uint32_t y, uint32_t *word);

/* Sample texel (u, v) of stage texture `t`; `face` offsets a cube map. */
static int sample_tex(const Texture *t, uint32_t face_offset,
                      uint32_t u, uint32_t v, uint32_t *argb)
{
    const uint8_t *p;
    uint32_t fmt, base = t->offset + face_offset;

    if (!t->valid)
        return 0;
    /* BORDER (4) with FORMAT's border source set to "colour": texels outside
     * the image read SET_TEXTURE_BORDER_COLOR. Projected shadow maps rely on
     * it -- clamped instead, everything outside the projection takes the
     * edge texel and the shadow's frustum is drawn as a dark wedge.
     * (Coordinates are signed in unsigned: a negative one is >= the size.) */
    if (t->border_color
        && ((t->addr_u == 4 && u >= t->width) || (t->addr_v == 4 && v >= t->height))) {
        *argb = t->border;
        return 1;
    }
    u = wrap_coord(u, t->width,  t->addr_u);
    v = wrap_coord(v, t->height, t->addr_v);

    fmt = t->color;
    /* A D24S8 depth buffer read as a linear 32-bit colour texture, as a title
     * copies its shadow map: its depths are on the host, not in guest memory. */
    if ((fmt == 0x12 || fmt == 0x1E) && !face_offset && zbuf_word(base, u, v, argb)) {
        if (fmt == 0x1E)                            /* LIN_X8R8G8B8 */
            *argb |= 0xFF000000u;
        return 1;
    }
    if (d3d8_format_dxt_block_bytes(fmt)) {
        /* Decoded blocks, direct-mapped by address. Every texel of a DXT
         * texture decodes its whole 4x4 block, and bilinear reads four
         * neighbours that nearly always share one -- this was a tenth of
         * the executor's time. Keyed on the block's bytes as well as its
         * address, so a texture rewritten in place (a render target reused,
         * a streamed mip) never returns stale texels.
         * ponytail: single-threaded executor, so a plain static table. */
        static NV_TLS struct { uintptr_t key; uint32_t fmt; uint64_t raw[2];
                        uint32_t px[16]; } cache[4096];
        uint32_t bb = d3d8_format_dxt_block_bytes(fmt);
        uint32_t bx = u >> 2, by = v >> 2, bw = (t->width + 3) >> 2;
        uint32_t bh = (t->height + 3) >> 2;
        /* A volume keeps up to four slices together: each block of the
         * group's first slice is followed by the same block of the others.
         * Groups of four slices follow one another. */
        uint32_t d = t->depth > 1 ? t->depth : 1, z = t->slice < d ? t->slice : 0;
        uint32_t bd = d < 4 ? d : 4;
        const uint8_t *blk = pb_host(base)
            + ((((size_t)(z / bd) * bh + by) * bw + bx) * bd + z % bd) * bb;
        uintptr_t key = (uintptr_t)blk;
        size_t slot = ((key / bb) ^ (key >> 16)) & 4095;
        uint64_t raw[2] = {0, 0};
        memcpy(raw, blk, bb);
        if (cache[slot].key != key || cache[slot].fmt != fmt
            || cache[slot].raw[0] != raw[0] || cache[slot].raw[1] != raw[1]) {
            uint32_t i;
            for (i = 0; i < 16; i++)       /* the block alone, 4 texels wide */
                d3d8_dxt_decode_texel(blk, fmt, i & 3, i >> 2, 4,
                                      &cache[slot].px[i]);
            cache[slot].key = key;
            cache[slot].fmt = fmt;
            cache[slot].raw[0] = raw[0];
            cache[slot].raw[1] = raw[1];
        }
        *argb = cache[slot].px[(v & 3) * 4 + (u & 3)];
        return 1;
    }
    if (d3d8_format_is_swizzled(fmt)) {
        /* Morton order: a texel's index is interleaved from x and y instead of
         * v*pitch + u, so index from the base of the image. The switch below
         * casts to each format's own width, which makes that index a texel
         * index for every one of them. */
        fmt = linear_twin(fmt);
        p = pb_host(base);
        u = t->depth > 1
          ? xbox_swizzle_offset_3d(u, v, t->slice, t->width, t->height, t->depth)
          : swizzle_offset(u, v, t->width, t->height);
    } else {
        p = pb_host(base) + (size_t)v * t->pitch;
    }

    switch (fmt) {

    /* 32-bit, alpha-red-green-blue in the dword. */
    case 0x12:                                      /* LIN_A8R8G8B8 */
        *argb = ((const uint32_t *)p)[u];
        return 1;
    case 0x1E:                                      /* LIN_X8R8G8B8 */
        *argb = ((const uint32_t *)p)[u] | 0xFF000000u;
        return 1;

    /* 8-bit palette index, swizzled. Burnout 3 draws its logo and frontend
     * header art this way; without a case every such quad came out as the
     * unsupported-format fill, a white box where the logo should be. */
    case 0x0B:                                      /* SZ_I8_A8R8G8B8 */
        if (!t->palette)
            return 0;
        *argb = ((const uint32_t *)pb_host(t->palette))[p[u]];
        return 1;

    /* 32-bit, other channel orders. The name gives the byte order from the
     * top of the dword down, so each is a permutation of the same four. */
    case 0x3F: {                                    /* LIN_A8B8G8R8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        return 1;
    }
    case 0x40: {                                    /* LIN_B8G8R8A8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24)                 /* A, from the bottom */
              | (((t >>  8) & 0xFFu) << 16)         /* R */
              | (((t >> 16) & 0xFFu) <<  8)         /* G */
              |  ((t >> 24) & 0xFFu);               /* B, from the top */
        return 1;
    }
    case 0x41: {                                    /* LIN_R8G8B8A8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (t >> 8);
        return 1;
    }

    /* 16-bit. */
    case 0x10: {                                    /* LIN_A1R5G5B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = ((t & 0x8000u) ? 0xFF000000u : 0u)
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1C: {                                    /* LIN_X1R5G5B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x11: {                                    /* LIN_R5G6B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (expand((t >> 11) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x3F, 6) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1D: {                                    /* LIN_A4R4G4B4 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = (expand((t >> 12) & 0x0F, 4) << 24)
              | (expand((t >>  8) & 0x0F, 4) << 16)
              | (expand((t >>  4) & 0x0F, 4) <<  8)
              |  expand( t        & 0x0F, 4);
        return 1;
    }

    /* 8-bit. */
    case 0x13: {                                    /* LIN_L8 */
        uint32_t t = p[u];
        *argb = 0xFF000000u | (t << 16) | (t << 8) | t;
        return 1;
    }
    case 0x1F:                                      /* LIN_A8 */
        *argb = ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
        return 1;
    case 0x1B:                                      /* LIN_AY8: one byte, all four */
        *argb = (uint32_t)p[u] * 0x01010101u;
        return 1;

    /* 4:2:2 packed YUV, two texels per four bytes.
     *
     * This is how a title hands over a decoded video frame, and without it
     * the frame falls through to `default` -- which returns 0, so the caller
     * paints the quad's vertex colour and the movie is a flat rectangle.
     *
     * The chroma pair is shared between an even texel and the one after it,
     * so the group is found by masking the bottom bit of the index. BT.601,
     * the same coefficients the D3D8 upload path converts with, so the two
     * paths agree rather than each having its own idea of the colour. */
    case 0x24:                                      /* LC_CR8YB8CB8YA8, YUY2 */
    case 0x25: {                                    /* LC_YB8CR8YA8CB8, UYVY */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(u & ~1u) * 2;
        int c  = (int)g[(u & 1u) ? 2 + yoff : yoff] - 16;
        int cu = (int)g[1 - yoff] - 128;
        int cv = (int)g[3 - yoff] - 128;
        int r = (298 * c + 409 * cv + 128) >> 8;
        int gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8;
        int b = (298 * c + 516 * cu + 128) >> 8;
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        if (gg < 0) gg = 0;
        if (gg > 255) gg = 255;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        *argb = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8)
              | (uint32_t)b;
        return 1;
    }

    default:
        return 0;
    }
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb)
{
    return sample_tex(&s_gpu.texs[0], 0, u, v, argb);
}

/* Write a bound texture out as a BMP, through the sampler rather than around it.
 *
 * "Which texture is this" is not answerable from an address and a format, and
 * it is the question behind most of the ones that matter -- is that a font
 * page or an icon atlas, did the swizzle decode, is the alpha inverted. Going
 * through sample_texture means the file shows exactly what the rasteriser
 * sees, so a decode bug appears here rather than only as a wrong-looking
 * triangle.
 *
 * ponytail: RGB only, alpha dropped. A glyph page is alpha and would come out
 * black, so alpha is composited onto mid-grey to stay legible; that is a
 * viewing choice, not a decode. One file per distinct texture, first use only.
 */
static void dump_texture_bmp(uint32_t seq)
{
    const char *prefix = getenv("RECOMP_TEX_DUMP");
    uint32_t w = s_gpu.texs[0].width, h = s_gpu.texs[0].height, x, y;
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    char path[512];
    FILE *f;

    if (!prefix || !w || !h || w > 4096 || h > 4096)
        return;
    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%02u_%08X_fmt%02X.bmp",
             prefix, seq, s_gpu.texs[0].offset, s_gpu.texs[0].color);
    f = fopen(path, "wb");
    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t argb = 0, a;
            uint8_t px[3];
            if (!sample_texture(x, h - 1 - y, &argb))
                argb = 0;
            a = (argb >> 24) & 0xFFu;
            /* over mid-grey, so an alpha-only page is visible either way */
            px[0] = (uint8_t)(((argb & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[1] = (uint8_t)((((argb >> 8) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[2] = (uint8_t)((((argb >> 16) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            fwrite(px, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    fprintf(stderr, "  [TEXDUMP] %s (%ux%u fmt 0x%02X)\n",
            path, w, h, s_gpu.texs[0].color);
    fflush(stderr);
}

/* The surface, resolved once per batch.
 *
 * dma_resolve consults the contiguous arena's high-water mark and
 * surface_hits_image walks the image range; both were being done per pixel
 * -- dma_resolve twice -- which cost more than the rasterisation they
 * guarded. Neither answer can change inside a batch, because the colour
 * offset arrives as a method and a method cannot arrive mid-triangle.
 *
 * This is not a micro-optimisation for its own sake: the loader's video
 * paces on frames actually presented, so the rasteriser's throughput is the
 * playback rate. */
static uint8_t *s_surface;          /* host address of surface row 0 */

/* Element index of pixel (x, y) in the current colour surface, relative to
 * the `row` it sets: the row itself, or the surface base for a swizzled one. */
static inline size_t surface_index(int x, int y, uint8_t **row)
{
    if (s_swz_on) {
        *row = s_surface;
        return swizzle_deposit((uint32_t)x, s_swz_mx)
             | swizzle_deposit((uint32_t)y, s_swz_my);
    }
    *row = s_surface + (size_t)y * s_gpu.pitch;
    return (size_t)x;
}

static int surface_begin_batch(const uint8_t *mem)
{
    uint32_t base = dma_resolve(s_gpu.color_offset);

    surface_swizzle_update();

    if (surface_hits_image(base, (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch))
        return 0;
    (void)mem;
    s_surface = pb_host(base);
    return 1;
}

static uint32_t pack_color(const float c[4]);

/* One GL blend factor, per channel (r g b a). */
static void blend_factor(uint32_t f, const float s[4], const float d[4],
                         float out[4])
{
    int k;
    for (k = 0; k < 4; k++) {
        float c = (float)((s_gpu.blend_color >> (k == 3 ? 24 : 16 - 8 * k))
                          & 0xFF) / 255.0f;
        switch (f) {
        case 0x0000: out[k] = 0.0f;            break;   /* ZERO                */
        case 0x0001: out[k] = 1.0f;            break;   /* ONE                 */
        case 0x0300: out[k] = s[k];            break;   /* SRC_COLOR           */
        case 0x0301: out[k] = 1.0f - s[k];     break;
        case 0x0302: out[k] = s[3];            break;   /* SRC_ALPHA           */
        case 0x0303: out[k] = 1.0f - s[3];     break;
        case 0x0304: out[k] = d[3];            break;   /* DST_ALPHA           */
        case 0x0305: out[k] = 1.0f - d[3];     break;
        case 0x0306: out[k] = d[k];            break;   /* DST_COLOR           */
        case 0x0307: out[k] = 1.0f - d[k];     break;
        case 0x0308: out[k] = k == 3 ? 1.0f : fminf(s[3], 1.0f - d[3]); break;
        case 0x8001: out[k] = c;               break;   /* CONSTANT_COLOR      */
        case 0x8002: out[k] = 1.0f - c;        break;
        case 0x8003: out[k] = (float)(s_gpu.blend_color >> 24) / 255.0f; break;
        case 0x8004: out[k] = 1.0f - (float)(s_gpu.blend_color >> 24) / 255.0f; break;
        default:     out[k] = f ? 1.0f : 0.0f; break;
        }
    }
}

static void put_pixel(uint8_t *mem, uint32_t bpp, int x, int y, uint32_t argb)
{
    uint8_t *row;
    size_t xi;

    (void)mem;
    if (x < (int)s_gpu.sc_x0 || x >= (int)s_gpu.sc_x1)
        return;
    if (y < (int)s_gpu.sc_y0 || y >= (int)s_gpu.sc_y1)
        return;
    /* A swizzled target is 1<<log on a side, whatever the clip says: past
     * it the swizzle index wraps onto other texels (xemu bounds it too). */
    if (s_swz_on && ((uint32_t)x >> ((s_gpu.format >> 16) & 0xF)
                     || (uint32_t)y >> ((s_gpu.format >> 24) & 0xF)))
        return;
    s_gpu.pixels++;
    if ((argb & 0x00FFFFFFu) > (s_gpu.pixel_max & 0x00FFFFFFu))
        s_gpu.pixel_max = argb;
    xi = surface_index(x, y, &row);

    /* Blending, with the GL factor set and equations the NV2A takes.
     *
     * Only SRC_ALPHA / ONE_MINUS_SRC_ALPHA used to be honoured and every other
     * pair was written opaque. Menus never noticed; a race does: Burnout 3
     * finishes its 3D frame with screen-space passes that modulate or add
     * over the scene, and written opaque they paint the whole view over. */
    if (s_gpu.blend_enable
        && !(s_gpu.blend_sfactor == 1 && s_gpu.blend_dfactor == 0)) {
        uint32_t dst = 0xFF000000u;
        float sc[4], dc[4], sf[4], df[4], out[4];
        int k;
        if (bpp == 4) {
            dst = ((const uint32_t *)row)[xi];
        } else if (bpp == 2) {
            uint32_t t = ((const uint16_t *)row)[xi];
            dst = 0xFF000000u | ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5)
                | ((t & 0x001Fu) << 3);
        }
        for (k = 0; k < 4; k++) {           /* r g b a, 0..1 */
            int sh = k == 3 ? 24 : 16 - 8 * k;
            sc[k] = (float)((argb >> sh) & 0xFF) / 255.0f;
            dc[k] = (float)((dst  >> sh) & 0xFF) / 255.0f;
        }
        blend_factor(s_gpu.blend_sfactor, sc, dc, sf);
        blend_factor(s_gpu.blend_dfactor, sc, dc, df);
        for (k = 0; k < 4; k++) {
            float a = sc[k] * sf[k], b = dc[k] * df[k];
            switch (s_gpu.blend_equation) {
            case 0x800A: out[k] = a - b; break;               /* SUBTRACT     */
            case 0x800B: out[k] = b - a; break;               /* REV_SUBTRACT */
            case 0x8007: out[k] = fminf(sc[k], dc[k]); break; /* MIN          */
            case 0x8008: out[k] = fmaxf(sc[k], dc[k]); break; /* MAX          */
            default:     out[k] = a + b; break;               /* ADD          */
            }
        }
        argb = pack_color(out);
    }

    if (s_gpu.color_mask != 0x01010101u) {
        uint32_t keep = 0, old;
        if (!(s_gpu.color_mask & 0x01000000u)) keep |= 0xFF000000u;
        if (!(s_gpu.color_mask & 0x00010000u)) keep |= 0x00FF0000u;
        if (!(s_gpu.color_mask & 0x00000100u)) keep |= 0x0000FF00u;
        if (!(s_gpu.color_mask & 0x00000001u)) keep |= 0x000000FFu;
        if (keep == 0xFFFFFFFFu)
            return;
        if (bpp == 4) {
            old = ((const uint32_t *)row)[xi];
        } else {
            uint32_t t = ((const uint16_t *)row)[xi];
            old = ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5) | ((t & 0x001Fu) << 3);
        }
        argb = (argb & ~keep) | (old & keep);
    }
    if (bpp == 4) {
        ((uint32_t *)row)[xi] = argb;
    } else if (bpp == 2) {
        ((uint16_t *)row)[xi] = (uint16_t)(((argb >> 8) & 0xF800)
                                        | ((argb >> 5) & 0x07E0)
                                        | ((argb >> 3) & 0x001F));
    }
}

/* Texture filtering for the CPU rasteriser. Both switches are per-title
 * opt-ins: off, the default, keeps the nearest texel for every title.
 *
 *   RECOMP_TEX_BILINEAR=1    four taps, blended
 *   RECOMP_TEX_ANISO=8|16    up to that many bilinear taps along the longer
 *                            texel gradient of the triangle; implies bilinear.
 *                            Any other value leaves it off.
 *
 * ponytail: no mip levels, so a minified texture is not blurred by level, only
 * averaged along its stretched axis. Add the level choice when a title needs it. */
static void tex_filter_config(int *bilinear, int *aniso)
{
    static int b = -1, n = -1;

    if (b < 0) {
        const char *e = getenv("RECOMP_TEX_BILINEAR");
        b = e && strcmp(e, "0") != 0;
    }
    if (n < 0) {
        const char *e = getenv("RECOMP_TEX_ANISO");
        int v = e ? atoi(e) : 0;
        n = v >= 16 ? 16 : v >= 8 ? 8 : 0;
    }
    *aniso = n;
    *bilinear = b || n;
}

/* Adds the bilinear blend around (su, sv), texel units, to acc[] (one sum per
 * ARGB channel, 65536 per tap). 0: a tap sampled nothing, so the caller keeps
 * the vertex colour. A tap off the edge goes through sample_tex, which wraps,
 * mirrors, clamps or reads the border colour as the title asked. */
static int bilinear_accum(float su, float sv, uint32_t acc[4])
{
    const Texture *t = &s_gpu.texs[0];
    float fx = su - 0.5f, fy = sv - 0.5f;
    int32_t x0 = (int32_t)floorf(fx), y0 = (int32_t)floorf(fy);
    uint32_t wx = (uint32_t)((fx - (float)x0) * 256.0f);
    uint32_t wy = (uint32_t)((fy - (float)y0) * 256.0f);
    uint32_t c[4], w[4], i, ch;

    if (wx > 255) wx = 255;
    if (wy > 255) wy = 255;
    if (!sample_tex(t, 0, (uint32_t)x0,       (uint32_t)y0,       &c[0])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)y0,       &c[1])
     || !sample_tex(t, 0, (uint32_t)x0,       (uint32_t)(y0 + 1), &c[2])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)(y0 + 1), &c[3]))
        return 0;
    w[0] = (256 - wx) * (256 - wy);
    w[1] = wx * (256 - wy);
    w[2] = (256 - wx) * wy;
    w[3] = wx * wy;
    for (ch = 0; ch < 4; ch++)
        for (i = 0; i < 4; i++)
            acc[ch] += ((c[i] >> (8 * ch)) & 0xFFu) * w[i];
    return 1;
}

/* The average of `taps` bilinear blends gathered in acc[]. */
static uint32_t filter_result(const uint32_t acc[4], uint32_t taps)
{
    uint32_t total = taps << 16, out = 0, ch;

    for (ch = 0; ch < 4; ch++)
        out |= ((acc[ch] + total / 2) / total) << (8 * ch);
    return out;
}

/* Taps for one pixel, from its texel gradients gx = (du, dv) per screen x and
 * gy per screen y. The longer one is the major axis and the shorter one sets
 * how stretched the footprint is. The taps spread over the major gradient,
 * centred on the pixel: start + i * step for i < the returned count. */
static uint32_t aniso_footprint(const float gx[2], const float gy[2],
                                uint32_t max_taps, float start[2], float step[2])
{
    float lx = sqrtf(gx[0] * gx[0] + gx[1] * gx[1]);
    float ly = sqrtf(gy[0] * gy[0] + gy[1] * gy[1]);
    const float *major = lx >= ly ? gx : gy;
    float longer = lx >= ly ? lx : ly, shorter = lx >= ly ? ly : lx;
    uint32_t n = 1;

    if (longer > 1e-6f) {
        float ratio = shorter > 1e-6f ? longer / shorter : (float)max_taps;
        n = ratio >= (float)max_taps ? max_taps : (uint32_t)ceilf(ratio);
        if (n < 1) n = 1;
    }
    step[0] = major[0] / (float)n;
    step[1] = major[1] / (float)n;
    start[0] = -0.5f * major[0] + 0.5f * step[0];
    start[1] = -0.5f * major[1] + 0.5f * step[1];
    return n;
}

/* The same for a triangle whose screen-to-texel mapping is affine: the
 * footprint is then the same everywhere in it, so it is worked out once.
 * `area` is the triangle's signed edge-function area. */
static uint32_t aniso_taps(const float a[2], const float b[2], const float c[2],
                           const float uv[3][2], float area, uint32_t max_taps,
                           float start[2], float step[2])
{
    float e1x = b[0] - a[0], e1y = b[1] - a[1];
    float e2x = c[0] - a[0], e2y = c[1] - a[1];
    float du1 = uv[1][0] - uv[0][0], du2 = uv[2][0] - uv[0][0];
    float dv1 = uv[1][1] - uv[0][1], dv2 = uv[2][1] - uv[0][1];
    float gx[2] = { (du1 * e2y - du2 * e1y) / area, (dv1 * e2y - dv2 * e1y) / area };
    float gy[2] = { (du2 * e1x - du1 * e2x) / area, (dv2 * e1x - dv1 * e2x) / area };

    return aniso_footprint(gx, gy, max_taps, start, step);
}

/* Half-space fill. Barycentric edge functions rather than scanline slopes:
 * the same test decides both windings, so a title that emits clockwise
 * triangles does not silently render nothing. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2])
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    float area;
    int minx, maxx, miny, maxy, x, y;
    int textured = uv && s_gpu.texs[0].valid;
    int bilinear = 0, aniso = 0;
    uint32_t taps = 1;
    float tap_start[2] = {0.0f, 0.0f}, tap_step[2] = {0.0f, 0.0f};

    if (bpp != 4 && bpp != 2)
        return;

    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f)
        return;                            /* degenerate */

    if (textured) {
        tex_filter_config(&bilinear, &aniso);
        if (aniso)
            taps = aniso_taps(a, b, c, uv, area, (uint32_t)aniso, tap_start, tap_step);
    }

    /* Where this batch writes. The same check the per-pixel path made, made
     * once: a surface address landing on the title's own image is no safer
     * one pixel at a time than 4.9 MB at once. */
    if (!surface_begin_batch(mem))
        return;

    minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));

    if (minx < (int)s_gpu.sc_x0) minx = (int)s_gpu.sc_x0;
    if (miny < (int)s_gpu.sc_y0) miny = (int)s_gpu.sc_y0;
    if (maxx > (int)s_gpu.sc_x1) maxx = (int)s_gpu.sc_x1;
    if (maxy > (int)s_gpu.sc_y1) maxy = (int)s_gpu.sc_y1;
    if (minx >= maxx || miny >= maxy) {
        s_gpu.tris_skipped_offscreen++;
        return;
    }

    for (y = miny; y < maxy; y++) {
        for (x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            if (!((w0 >= 0 && w1 >= 0 && w2 >= 0)
               || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
                continue;
            if (textured) {
                /* Barycentric, straight from the edge functions already
                 * computed: w1 is the area opposite a, w2 opposite b, w0
                 * opposite c, and the three sum to the whole triangle.
                 *
                 * No perspective divide. These are screen-space vertices with
                 * no w to divide by -- which is exactly the case a full-screen
                 * pass is, and the only case that reaches here. */
                uint32_t texel;
                float su = (w1 * uv[0][0] + w2 * uv[1][0] + w0 * uv[2][0]) / area;
                float sv = (w1 * uv[0][1] + w2 * uv[1][1] + w0 * uv[2][1]) / area;
                if (bilinear) {
                    /* Filtered: a negative coordinate is a tap off the edge
                     * and must reach sample_tex's addressing, not be clamped. */
                    uint32_t acc[4] = {0, 0, 0, 0}, i;
                    for (i = 0; i < taps; i++)
                        if (!bilinear_accum(su + tap_start[0] + (float)i * tap_step[0],
                                            sv + tap_start[1] + (float)i * tap_step[1], acc))
                            break;
                    if (i == taps) {
                        put_pixel(mem, bpp, x, y, filter_result(acc, taps));
                        continue;
                    }
                    put_pixel(mem, bpp, x, y, argb);
                    continue;
                }
                if (su < 0.0f) su = 0.0f;
                if (sv < 0.0f) sv = 0.0f;
                if (sample_texture((uint32_t)su, (uint32_t)sv, &texel)) {
                    put_pixel(mem, bpp, x, y, texel);
                    continue;
                }
            }
            put_pixel(mem, bpp, x, y, argb);
        }
    }
    s_gpu.tris_drawn++;
    note_drawn();
}

/* Attribute 3 is diffuse colour in every NV2A layout that sets one. Absent it,
 * white -- a visible wrong colour beats an invisible correct one during
 * bring-up. */
/* Which attribute carries the colour.
 *
 * Slot 3 is diffuse by convention and titles that follow it are read straight
 * from there. Half-Life 2 does not: its vertex is position, colour, texcoord
 * at stride 24, and the colour arrives in slot 5. So fall back to the format
 * rather than the slot number -- D3DCOLOR is the one attribute type that is
 * only ever a colour, which makes it a stronger signal than the convention. */
static const VertexAttr *color_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[3].offset && s_gpu.attr[3].stride)
        return &s_gpu.attr[3];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 0 && s_gpu.attr[a].size == 4
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[3];
}

/* Attribute 9 is texture coordinate 0 in the NV2A vertex layout, the same way
 * 0 is position and 3 is diffuse -- for a title that follows the convention.
 *
 * Half-Life 2 does not, in either place. Its menu and HUD vertex is position,
 * colour, texcoord at stride 24, with the colour in slot 5 and the texcoords
 * in slot 7, so reading slot 9 found nothing and every batch drew untextured.
 * That is invisible rather than wrong-looking: the menu paints a full-screen
 * quad and then draws its text over it, and with no sampling both come out
 * white, so the screen is blank white and nothing suggests the text was ever
 * drawn.
 *
 * Falling back to the format works because the three attributes of such a
 * vertex are distinguishable: position is float3, colour is D3DCOLOR, and a
 * float2 is a texture coordinate and nothing else.
 *
 * ponytail: takes the first float2 it finds, so a title with two texcoord sets
 * gets stage 0's -- which is what this single-texture rasteriser samples
 * anyway. Multi-texture wants the D3D11 translator, not another heuristic. */
static const VertexAttr *texcoord_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[9].offset && s_gpu.attr[9].stride)
        return &s_gpu.attr[9];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 2 && s_gpu.attr[a].size == 2
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[9];
}

/* Texel coordinates, whichever convention the title used.
 *
 * The two are not interchangeable and the format decides which is in force: a
 * swizzled texture is addressed in [0,1], a linear one in texels. Both are
 * scaled to texels here so that everything downstream -- the barycentric
 * interpolation and the sampler -- works in one unit.
 *
 * This mattered the moment swizzled formats became samplable. Normalised
 * coordinates truncated to a texel index land on texel 0 for any coordinate
 * below 1.0, so a whole quad sampled a single texel and came out flat: the
 * background painted one near-black colour, which looks like a texture that
 * decoded wrong rather than one that was never indexed. */
static int fetch_texcoord(uint32_t index, float out[2])
{
    float t[4];

    if (!fetch_attr(texcoord_attr(), index, t))
        return 0;
    out[0] = t[0];
    out[1] = t[1];
    if (tex_size_from_format(s_gpu.texs[0].color)) {
        out[0] *= (float)s_gpu.texs[0].width;
        out[1] *= (float)s_gpu.texs[0].height;
    }
    return 1;
}

static uint32_t vertex_color(uint32_t index)
{
    float c[4];

    if (!fetch_attr(color_attr(), index, c))
        return 0xFFFFFFFFu;
    return ((uint32_t)(c[3] * 255.0f) << 24)
         | ((uint32_t)(c[0] * 255.0f) << 16)
         | ((uint32_t)(c[1] * 255.0f) <<  8)
         |  (uint32_t)(c[2] * 255.0f);
}

/* ---- Fixed-function transform and lighting --------------------------------
 *
 * With TRANSFORM_EXECUTION_MODE on "fixed" (not "program") and a composite
 * matrix uploaded, attribute 0 is an object-space position and the hardware
 * computes
 *     clip[i] = sum_j M[4i+j] * pos[j]
 * with the 16 floats in the order the methods deliver them (translation in
 * M[3], M[7], M[11]; X-Men Legends' menu matrix ends in the row 0 0 0 1), then
 *     screen = clip.xyz / clip.w + viewport offset (c[59]).
 * The composite matrix carries the viewport scale for the *logical* surface;
 * with anti-aliasing the result is scaled up to the real surface.
 *
 * The result is handed on in the same shape a vertex program produces
 * (Nv2aVshOutput, position already in screen space, w the clip w), so a
 * fixed-function batch shares the program path's near-plane clipping,
 * texturing, combiners and depth buffer.
 *
 * ponytail: of the texture-coordinate generation no linear modes (the stream's
 * coordinates stay), no fog coordinate, no specular, no point sprites. */

/* Is this batch transformed by the fixed-function unit? Where its vertices
 * come from (arrays, INLINE_ARRAY, SET_VERTEX) makes no difference. */
static int batch_is_ffp(void)
{
    return s_gpu.composite_set && (s_gpu.xf_mode & 3) != 2;
}

/* Fixed-function vertex lighting (SET_LIGHTING_ENABLE).
 *
 * With lighting on, the diffuse colour the combiners see is computed per
 * vertex from the normal and up to eight lights; the vertex's own colour
 * stream is ignored unless SET_COLOR_MATERIAL routes it in. Using the colour
 * stream anyway is what drew every lit mesh -- characters, streets -- black.
 *
 * XDK D3D pre-multiplies material into the light colours and folds
 * emission + material ambient * global ambient into SCENE_AMBIENT_COLOR, so
 * the hardware sum is simply
 *   colour = scene_ambient + sum_i atten_i * (ambient_i + diffuse_i * max(0, N.L_i))
 * with alpha from SET_MATERIAL_ALPHA. With emission or ambient taken from the
 * vertex, D3D puts what its colour is multiplied by into SET_MATERIAL_EMISSION
 * instead: 1, or the global ambient. Everything is in eye space.
 *
 * ponytail: normals go through the model-view matrix itself rather than the
 * inverse transpose (exact for rotations and uniform scale), no specular, no
 * spot cones, no back-face colours, no skinning. Add them when a mesh looks
 * wrong rather than dark. */
#define NV_LIGHTS 8

/* RECOMP_STRIP_ALT_WINDING, off by default: emit every odd triangle of a
 * triangle strip with its first two vertices swapped, so all of a strip's
 * triangles wind the same way, as a strip does on hardware. Left alone the
 * executor emits (i, i+1, i+2) for every i, so a back end that culls or lights
 * two-sided from the winding drops or back-lights every second triangle. */
static int strip_alt_winding(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_STRIP_ALT_WINDING");
        on = e && strcmp(e, "0") != 0;
    }
    return on;
}

/* RECOMP_FFP_FLIP_NORMALS: a compatibility option, off by default. See
 * lit_color(). */
static int ffp_flip_normals(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("RECOMP_FFP_FLIP_NORMALS") != NULL;
    return on;
}

static int lit_color(uint32_t index, float out[4])
{
    const float *mv = (const float *)&s_reg[0x0480 / 4];
    float pos[4], nrm[4], vc[4], e[3], n[3], len;
    uint32_t mask = s_reg[0x03BC / 4], colmat = s_reg[0x0298 / 4], from;
    int i, have_vc;

    if (!s_reg[0x0314 / 4] || !s_gpu.attr[2].size)
        return 0;
    if (!fetch_attr(&s_gpu.attr[0], index, pos)
     || !fetch_attr(&s_gpu.attr[2], index, nrm))
        return 0;
    have_vc = fetch_attr(color_attr(), index, vc);

    for (i = 0; i < 3; i++) {
        e[i] = mv[4 * i] * pos[0] + mv[4 * i + 1] * pos[1]
             + mv[4 * i + 2] * pos[2] + mv[4 * i + 3];
        n[i] = mv[4 * i] * nrm[0] + mv[4 * i + 1] * nrm[1]
             + mv[4 * i + 2] * nrm[2];
    }
    len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 1e-8f) { n[0] /= len; n[1] /= len; n[2] /= len; }
    /* Optional (RECOMP_FFP_FLIP_NORMALS): light the side the viewer sees.
     * Some meshes carry normals that face away from the camera (X-Men
     * Legends' streets and sidewalks: authentic file data, drawn with culling
     * off), and lighting them as stored leaves only the light's ambient term
     * -- black ground. Flipping a normal that points away from the eye is
     * two-sided lighting with the back material equal to the front one.
     * This is NOT hardware behaviour: it applies even when the title left
     * two-sided lighting off (NV097_SET_TWO_SIDE_LIGHT_EN, method 0x17C4,
     * which X-Men Legends writes as 0), and how the hardware makes such a mesh
     * look right is not established. So it is a compatibility option a game
     * project turns on for meshes it has seen need it, and off otherwise, so
     * it cannot change how any other title is lit.
     * ponytail: per vertex, not per face; exact for flat ground, a vertex on
     * a silhouette may pick the other side. */
    if (ffp_flip_normals() && n[0] * e[0] + n[1] * e[1] + n[2] * e[2] > 0.0f) {
        n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
    }

    out[0] = reg_f(0x0A10); out[1] = reg_f(0x0A14); out[2] = reg_f(0x0A18);
    /* COLOR_MATERIAL, emission (bits 0-1) and ambient (2-3): 1 is the vertex's
     * diffuse colour, 2 its specular one. */
    from = (colmat >> 2) & 3 ? (colmat >> 2) & 3 : colmat & 3;
    if (from) {
        float c[4];

        if (from == 1 ? have_vc : fetch_attr(&s_gpu.attr[4], index, c))
            for (i = 0; i < 3; i++)
                out[i] += reg_f(0x03A8u + 4 * (uint32_t)i) * (from == 1 ? vc[i] : c[i]);
    }
    for (i = 0; i < NV_LIGHTS; i++) {
        uint32_t kind = (mask >> (2 * i)) & 3, b = 0x1000 + (uint32_t)i * 0x80;
        float l[3], att = 1.0f, ndl, amb[3], dif[3];
        int k;

        if (!kind)
            continue;
        if (kind == 1) {                                    /* infinite */
            l[0] = reg_f(b + 0x34); l[1] = reg_f(b + 0x38); l[2] = reg_f(b + 0x3C);
        } else {                                            /* local / spot */
            float d;
            l[0] = reg_f(b + 0x5C) - e[0];
            l[1] = reg_f(b + 0x60) - e[1];
            l[2] = reg_f(b + 0x64) - e[2];
            d = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            if (d > reg_f(b + 0x24) && reg_f(b + 0x24) > 0.0f)
                continue;                                   /* out of range */
            if (d > 1e-8f) { l[0] /= d; l[1] /= d; l[2] /= d; }
            att = reg_f(b + 0x68) + reg_f(b + 0x6C) * d + reg_f(b + 0x70) * d * d;
            att = att > 1e-8f ? 1.0f / att : 1.0f;
        }
        ndl = n[0] * l[0] + n[1] * l[1] + n[2] * l[2];
        if (ndl < 0.0f) ndl = 0.0f;
        for (k = 0; k < 3; k++) {
            amb[k] = reg_f(b + 0x00 + 4 * k);
            dif[k] = reg_f(b + 0x0C + 4 * k);
            /* COLOR_MATERIAL: 1 in the ambient (bits 2-3) or diffuse (bits
             * 4-5) field takes that material colour from the vertex. */
            if (have_vc && ((colmat >> 2) & 3) == 1) amb[k] *= vc[k];
            if (have_vc && ((colmat >> 4) & 3) == 1) dif[k] *= vc[k];
            out[k] += att * (amb[k] + dif[k] * ndl);
        }
    }
    out[3] = (have_vc && ((colmat >> 4) & 3) == 1) ? vc[3] : reg_f(0x03B4);
    for (i = 0; i < 4; i++)
        out[i] = out[i] < 0.0f ? 0.0f : out[i] > 1.0f ? 1.0f : out[i];
    return 1;
}

#define TEXGEN_SPHERE      0x2402u
#define TEXGEN_NORMAL      0x8511u
#define TEXGEN_REFLECTION  0x8512u

/* SET_TEXGEN_S, T and R, which take OpenGL's values: what the normal and the
 * view direction in eye space make of a coordinate, in place of the stream's.
 *
 * ponytail: always the local viewer (SET_TEXGEN_VIEW_MODEL). */
static void texture_generation(uint32_t index, Nv2aVshOutput *out)
{
    const float *mv = (const float *)&s_reg[0x0480 / 4];
    const float *inv = (const float *)&s_reg[0x0580 / 4];    /* the normals' matrix */
    float n[3] = { 0 }, r[3] = { 0 }, s[3] = { 0 };
    uint32_t st, i, known = 0;

    for (st = 0; st < 4; st++) {
        const uint32_t *mode = &s_reg[(0x03C0 + 16 * st) / 4];

        for (i = 0; i < 3; i++) {
            if (mode[i] != TEXGEN_NORMAL && mode[i] != TEXGEN_REFLECTION
                && (mode[i] != TEXGEN_SPHERE || i == 2))
                continue;
            if (!known) {
                float pos[4], nrm[4], u[3], len, d;
                int k;

                if (!fetch_attr(&s_gpu.attr[0], index, pos)
                    || !fetch_attr(&s_gpu.attr[2], index, nrm))
                    return;
                for (k = 0; k < 3; k++) {
                    u[k] = mv[4 * k] * pos[0] + mv[4 * k + 1] * pos[1]
                         + mv[4 * k + 2] * pos[2] + mv[4 * k + 3] * pos[3];
                    n[k] = inv[4 * k] * nrm[0] + inv[4 * k + 1] * nrm[1]
                         + inv[4 * k + 2] * nrm[2];
                }
                len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (s_reg[0x03A4 / 4] && len > 1e-8f)    /* SET_NORMALIZATION_ENABLE */
                    for (k = 0; k < 3; k++)
                        n[k] /= len;
                len = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
                if (len > 1e-8f)
                    for (k = 0; k < 3; k++)
                        u[k] /= len;
                d = 2.0f * (n[0] * u[0] + n[1] * u[1] + n[2] * u[2]);
                for (k = 0; k < 3; k++)
                    r[k] = u[k] - d * n[k];
                len = 2.0f * sqrtf(r[0] * r[0] + r[1] * r[1] + (r[2] + 1.0f) * (r[2] + 1.0f));
                for (k = 0; k < 2; k++)
                    s[k] = (len > 1e-8f ? r[k] / len : 0.0f) + 0.5f;
                known = 1;
            }
            out->tex[st][i] = mode[i] == TEXGEN_NORMAL ? n[i]
                            : mode[i] == TEXGEN_REFLECTION ? r[i] : s[i];
        }
    }
}

/* Whether texture_generation() makes stage 0's S or T: the stage is then
 * sampled although the mesh brings no coordinates. */
static int texgen_stage0(void)
{
    uint32_t i;

    if (!s_gpu.attr[2].offset || !s_gpu.attr[2].stride)
        return 0;
    for (i = 0; i < 2; i++) {
        uint32_t mode = s_reg[0x03C0 / 4 + i];

        if (mode == TEXGEN_NORMAL || mode == TEXGEN_REFLECTION || mode == TEXGEN_SPHERE)
            return 1;
    }
    return 0;
}

/* SET_TEXTURE_MATRIX_ENABLE and SET_TEXTURE_MATRIX, laid out as the composite. */
static void texture_matrix(uint32_t st, float tc[4])
{
    uint32_t at = 0x06C0 + 64 * st, i;
    float in[4];

    if (!s_reg[(0x0420 + 4 * st) / 4])
        return;
    memcpy(in, tc, sizeof in);
    for (i = 0; i < 4; i++)
        tc[i] = reg_f(at + 16 * i) * in[0] + reg_f(at + 16 * i + 4) * in[1]
              + reg_f(at + 16 * i + 8) * in[2] + reg_f(at + 16 * i + 12) * in[3];
}

/* One fixed-function vertex, in the shape a vertex program produces. */
static int ffp_vertex(uint32_t index, Nv2aVshOutput *out)
{
    const float *m = s_gpu.composite, *off = nv2a_vsh_constant(59);
    float in[4], clip[4], c[4], w;
    uint32_t st;
    int i;

    if (!fetch_attr(&s_gpu.attr[0], index, in))
        return 0;
    for (i = 0; i < 4; i++)
        clip[i] = m[4 * i] * in[0] + m[4 * i + 1] * in[1]
                + m[4 * i + 2] * in[2] + m[4 * i + 3] * in[3];
    /* A vertex behind the camera (w < 0) is kept: the clipper cuts it at the
     * near plane, and rejecting it dropped every batch that reached behind
     * the eye -- X-Men Legends' street and sidewalk meshes, which extend past
     * a top-down camera. Only w = 0 has no image. */
    w = clip[3];
    if (fabsf(w) <= 1e-6f)
        return 0;

    /* Divided as D3D's vertex programs end (RCC of w, then a MAD with the
     * offset), not by w: a title may draw a light over a fixed-function pass
     * with a program and a depth test of EQUAL, and a quotient differs from
     * the program's product in the last bit at a part of the pixels. */
    memset(out, 0, sizeof *out);
    {
        float r = nv2a_vsh_rcc(w);

        for (i = 0; i < 3; i++)
            out->pos[i] = clip[i] * r + off[i];
    }
    out->pos[0] *= s_gpu.aa_sx;
    out->pos[1] *= s_gpu.aa_sy;
    out->pos[3] = w;

    if (!lit_color(index, c) && !fetch_attr(color_attr(), index, c))
        c[0] = c[1] = c[2] = c[3] = 1.0f;
    for (i = 0; i < 4; i++)
        out->d0[i] = c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];

    fetch_attr(texcoord_attr(), index, out->tex[0]);
    for (st = 1; st < 4; st++)
        fetch_attr(&s_gpu.attr[9 + st], index, out->tex[st]);
    texture_generation(index, out);
    for (st = 0; st < 4; st++)
        texture_matrix(st, out->tex[st]);
    return 1;
}

/* An untransformed batch drawn as if it were screen space smears a few pixels
 * into the corner, so the batch has to be classified before it is rasterised.
 *
 * This used to demand that every vertex land inside the surface, which is a
 * different question and the wrong one: geometry that extends past the
 * viewport is ordinary, and clipping it is raster_triangle's job (it clamps
 * its span to the clip rect). The dashboard is exactly the case that exposed
 * it -- a full-screen pass drawn as one oversized triangle, vertices at
 * (-0.5,-0.5), (2*w,-0.5), (-0.5,2*h), all correct and all rejected.
 *
 * What actually separates the two is scale. Object-space positions are model
 * units, a handful either side of the origin; screen-space ones are measured
 * in pixels of a surface hundreds of pixels wide. So: the batch has to be able
 * to touch the surface at all, and it has to be bigger than object space.
 *
 * ponytail: a genuinely tiny screen-space sprite reads as object space and is
 * skipped. It is counted as skipped rather than silently dropped, and the
 * unambiguous answer needs the vertex-program state, which is not tracked yet.
 */
#define OBJECT_SPACE_SPAN 8.0f

/* The surface's anti-aliasing scale, never below 1, for positions that arrive
 * in logical pixels (pre-transformed vertices) and must land in real ones. */
static float aa_scale_x(void) { return s_gpu.aa_sx > 1.0f ? s_gpu.aa_sx : 1.0f; }
static float aa_scale_y(void) { return s_gpu.aa_sy > 1.0f ? s_gpu.aa_sy : 1.0f; }

static int batch_is_screen_space(void)
{
    float p[4], lo_x, hi_x, lo_y, hi_y;
    uint32_t i;

    if (!s_gpu.clip_w || !s_gpu.clip_h || !s_gpu.idx_count)
        return 0;
    if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[0], p))
        return 0;
    lo_x = hi_x = p[0];
    lo_y = hi_y = p[1];
    for (i = 1; i < s_gpu.idx_count; i++) {
        if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], p))
            return 0;
        if (p[0] < lo_x) lo_x = p[0];
        if (p[0] > hi_x) hi_x = p[0];
        if (p[1] < lo_y) lo_y = p[1];
        if (p[1] > hi_y) hi_y = p[1];
    }

    /* Entirely off the surface: nothing to draw under either reading. The
     * positions are in logical pixels and the clip rect is in real ones. */
    if (hi_x * aa_scale_x() < (float)s_gpu.clip_x
     || lo_x * aa_scale_x() > (float)(s_gpu.clip_x + s_gpu.clip_w)
     || hi_y * aa_scale_y() < (float)s_gpu.clip_y
     || lo_y * aa_scale_y() > (float)(s_gpu.clip_y + s_gpu.clip_h))
        return 0;

    /* Small enough to be model units rather than pixels. */
    if (hi_x - lo_x < OBJECT_SPACE_SPAN && hi_y - lo_y < OBJECT_SPACE_SPAN)
        return 0;

    return 1;
}

/* NV097 primitive types.
 *
 * These are the operand of SET_BEGIN_END, where 0 is END and the list starts
 * at 1. They were each one too low, so every title's geometry was decomposed
 * as the primitive below the one it asked for -- a strip as a fan, a fan as
 * quads, and TRIANGLES, the one case whose vertex count must be a multiple
 * of three, as a strip.
 *
 * The vertex order says which numbering is right without taking a table on
 * trust: a strip arrives in Z order and a fan in cyclic order, and they only
 * line up with the primitive under this one. */
#define NV_PRIM_POINTS         1
#define NV_PRIM_LINES          2
#define NV_PRIM_LINE_LOOP      3
#define NV_PRIM_LINE_STRIP     4
#define NV_PRIM_TRIANGLES      5
#define NV_PRIM_TRIANGLE_STRIP 6
#define NV_PRIM_TRIANGLE_FAN   7
#define NV_PRIM_QUADS          8
#define NV_PRIM_QUAD_STRIP     9
#define NV_PRIM_POLYGON        10

/* How many post-draw captures to keep: enough to see whether the geometry
 * is stable from frame to frame, few enough not to fill a directory. */
#define FB_DUMP_AFTER_DRAW 8
static int s_drawn_dumps;

static void dump_surface_bmp(void);

/* A fixed-function batch without texture coordinates, of its own or made by
 * the hardware, is drawn untextured, as the screen-space path does, whatever
 * stale texture the stage still holds. */
static int s_xf_no_tex;

/* Triangles bound for a back end: collected for the whole batch, handed over
 * in one draw() call by backend_flush(). Whatever feeds them -- the program
 * and fixed-function paths here, or the screen-space path below -- the back
 * end only ever sees surface pixels. Past the cap the rest of the batch is
 * dropped. */
#define NV_BACKEND_MAX_VERTS (NV_MAX_INDICES * 3)
static Nv2aVertex *s_bverts;     /* about 5.5 MB: allocated by the first vertex */
static uint32_t   s_bcount;

static Nv2aVertex *backend_slot(void)
{
    if (!s_bverts
        && !(s_bverts = (Nv2aVertex *)calloc(NV_BACKEND_MAX_VERTS, sizeof *s_bverts)))
        return NULL;
    if (s_bcount + 3 > NV_BACKEND_MAX_VERTS)
        return NULL;
    return &s_bverts[s_bcount];
}

static void backend_from_xf(const Nv2aVshOutput *v, Nv2aVertex *o)
{
    float su = 1.0f, sv = 1.0f;

    if (tex_size_from_format(s_gpu.texs[0].color)) {
        su = (float)s_gpu.texs[0].width;
        sv = (float)s_gpu.texs[0].height;
    }
    o->x = v->pos[0];
    o->y = v->pos[1];
    o->z = v->pos[2];
    o->rhw = 1.0f / v->pos[3];
    o->diffuse = pack_color(v->d0);
    o->u = v->tex[0][0] * su;
    o->v = v->tex[0][1] * sv;
}

/* `textured`: the batch carried texture coordinates, so the bound texture is
 * part of it. */
static void backend_flush(int textured)
{
    Nv2aSurface surf;
    Nv2aRenderState rs;
    Nv2aTexture tex;
    Nv2aBatch batch;

    if (!s_bcount)
        return;
    current_surface(&surf);
    current_render_state(&rs);
    batch.vertices = s_bverts;
    batch.count = s_bcount;
    batch.texture = NULL;
    batch.state = &rs;
    if (textured && s_gpu.texs[0].valid) {
        tex.offset = s_gpu.texs[0].offset;
        tex.width  = s_gpu.texs[0].width;
        tex.height = s_gpu.texs[0].height;
        tex.pitch  = s_gpu.texs[0].pitch;
        tex.color  = s_gpu.texs[0].color;
        tex.addr_u = s_gpu.texs[0].addr_u;
        tex.addr_v = s_gpu.texs[0].addr_v;
        tex.levels = s_gpu.texs[0].pitch ? 1 : s_gpu.texs[0].levels;
        tex.filter = s_gpu.texs[0].filter;
        batch.texture = &tex;
    }
    s_backend->draw(&surf, &batch);
    s_gpu.tris_drawn += s_bcount / 3;
    s_bcount = 0;
    note_drawn();
}

/* One triangle by vertex index: gather position and, if the batch has one,
 * texture coordinate 0. A vertex whose position cannot be read is not drawn;
 * a batch whose texcoords cannot be read is drawn untextured rather than not
 * at all, so a missing coordinate stream costs the colour and not the shape.
 */
static void raster_indexed(uint32_t i0, uint32_t i1, uint32_t i2, uint32_t argb)
{
    float p[3][4], uv[3][2];
    int textured, j;

    if (!fetch_attr(&s_gpu.attr[0], i0, p[0])
     || !fetch_attr(&s_gpu.attr[0], i1, p[1])
     || !fetch_attr(&s_gpu.attr[0], i2, p[2]))
        return;
    for (j = 0; j < 3; j++) {                        /* logical -> real pixels */
        p[j][0] *= aa_scale_x();
        p[j][1] *= aa_scale_y();
    }

    textured = fetch_texcoord(i0, uv[0])
            && fetch_texcoord(i1, uv[1])
            && fetch_texcoord(i2, uv[2]);

    if (backend_draws()) {                 /* a back end rasterises */
        Nv2aVertex *o = backend_slot();
        const uint32_t ix[3] = { i0, i1, i2 };
        int k;

        if (!o)
            return;
        for (k = 0; k < 3; k++) {
            o[k].x = p[k][0];
            o[k].y = p[k][1];
            o[k].z = p[k][2];
            o[k].rhw = p[k][3];
            o[k].diffuse = vertex_color(ix[k]);
            o[k].u = textured ? uv[k][0] : 0.0f;
            o[k].v = textured ? uv[k][1] : 0.0f;
        }
        s_bcount += 3;
        return;
    }
    raster_triangle(p[0], p[1], p[2], argb,
                    textured ? (const float (*)[2])uv : NULL);
}

/* ---- 3D: vertex programs and depth -------------------------------------
 *
 * A batch drawn while TRANSFORM_EXECUTION_MODE says "program" carries
 * model-space positions. Each vertex is run through the title's own vertex
 * program (nv2a_vsh_interp.c), whose oPos output on Xbox D3D is already
 * screen space -- the runtime appends the viewport transform and the divide
 * by w -- with the clip-space w left in oPos.w. So the rasteriser gets pixel
 * coordinates and a depth, and w for perspective-correct texturing.
 *
 * ponytail: no clipping. A triangle with any vertex behind the eye (w <= 0)
 * is dropped rather than clipped, which loses the slivers that cross the near
 * plane; road right under the camera is where that shows. Clip in
 * homogeneous space if it matters. */

/* Depth buffers, host-side, one per zeta surface the title uses. The real one
 * lives in guest memory in a tiled format nothing here decodes, and nothing
 * the title does reads it back, so a float buffer per zeta offset is enough. */
#define NV_ZBUF_W 1280   /* 640x480 at 2x2 anti-aliasing */
#define NV_ZBUF_H 1024
static struct { uint32_t offset, addr, bits; float *z; } s_zbufs[4];
static int s_ftrace;            /* frame trace: 0 idle, 2 tracing, 3 done */
#define NV2A_PB_CAPTURE_IMPLEMENTATION
#include "nv2a_pb_capture.h"
static int s_zbuf_next;

/* The depth at (x, y) of the depth buffer at `addr` (resolved), and its bits,
 * if the rasteriser has one there: a title reading its depth buffer as a
 * texture reads it here, not in guest memory. */
static int zbuf_read(uint32_t addr, uint32_t x, uint32_t y, float *z, uint32_t *bits)
{
    int i;

    if (x >= NV_ZBUF_W || y >= NV_ZBUF_H)
        return 0;
    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].addr == addr) {
            *z = s_zbufs[i].z[(size_t)y * NV_ZBUF_W + x];
            *bits = s_zbufs[i].bits;
            return 1;
        }
    return 0;
}

/* Texel (x, y) of a 32-bit colour texture at `addr` when that is a D24S8
 * depth buffer: the word the hardware keeps, depth in the top 24 bits. The
 * stencil is not kept, so its byte reads 0. */
static int zbuf_word(uint32_t addr, uint32_t x, uint32_t y, uint32_t *word)
{
    float z;
    uint32_t bits;

    if (!zbuf_read(addr, x, y, &z, &bits) || bits != 24)
        return 0;
    /* Rounded before it is clamped: 16777215 + 0.5 is 16777216 in a float,
     * which shifts out of the word and reads as the nearest depth. */
    z = rintf(z);
    z = z < 0.0f ? 0.0f : (z > 16777215.0f ? 16777215.0f : z);
    *word = (uint32_t)z << 8;
    return 1;
}

static float zclear_value(void)
{
    /* Zeta format in SURFACE_FORMAT bits 4-7: 1 is Z16, 2 is Z24S8. */
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    return zf == 1 ? (float)(s_gpu.zstencil_clear & 0xFFFF)
                   : (float)(s_gpu.zstencil_clear >> 8);
}

static float *zbuf_current(int create)
{
    int i;
    size_t k;

    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].offset == s_gpu.zeta_offset)
            return s_zbufs[i].z;
    if (!create)
        return NULL;
    i = s_zbuf_next++ & 3;
    if (!s_zbufs[i].z)
        s_zbufs[i].z = (float *)malloc(sizeof(float) * NV_ZBUF_W * NV_ZBUF_H);
    if (!s_zbufs[i].z)
        return NULL;
    s_zbufs[i].offset = s_gpu.zeta_offset;
    s_zbufs[i].addr = dma_resolve(s_gpu.zeta_offset);   /* once, not per texel */
    s_zbufs[i].bits = ((s_gpu.format >> 4) & 0xF) == 1 ? 16 : 24;   /* Z16, else Z24S8 */
    for (k = 0; k < (size_t)NV_ZBUF_W * NV_ZBUF_H; k++)
        s_zbufs[i].z[k] = 3.4e38f;
    return s_zbufs[i].z;
}

static void zbuf_clear(void)
{
    float *z = zbuf_current(1), v = zclear_value();
    uint32_t r[4], x, y;

    if (!z)
        return;
    /* Before the first CLEAR_RECT the whole buffer, whatever the clip. */
    if ((s_gpu.clear_rect_set & 3) != 3) {
        r[0] = r[1] = 0;
        r[2] = NV_ZBUF_W;
        r[3] = NV_ZBUF_H;
    } else if (!clear_area(r)) {
        return;
    }
    if (r[2] > NV_ZBUF_W) r[2] = NV_ZBUF_W;
    if (r[3] > NV_ZBUF_H) r[3] = NV_ZBUF_H;
    for (y = r[1]; y < r[3]; y++)
        for (x = r[0]; x < r[2]; x++)
            z[(size_t)y * NV_ZBUF_W + x] = v;
}

static int depth_pass(float z, float stored)
{
    switch (s_gpu.depth_func) {                   /* GL enums, as the NV2A */
    case 0x200: return 0;
    case 0x201: return z <  stored;
    case 0x202: return z == stored;
    case 0x203: return z <= stored;
    case 0x204: return z >  stored;
    case 0x205: return z != stored;
    case 0x206: return z >= stored;
    default:    return 1;
    }
}

static uint32_t pack_color(const float c[4])
{
    int i;
    uint32_t b[4];
    for (i = 0; i < 4; i++) {
        float f = c[i] < 0.0f ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);
        b[i] = (uint32_t)(f * 255.0f + 0.5f);
    }
    return (b[3] << 24) | (b[0] << 16) | (b[1] << 8) | b[2];
}

static uint32_t modulate(uint32_t t, const float c[4])
{
    float f[4];
    f[0] = (float)((t >> 16) & 0xFF) / 255.0f * c[0];
    f[1] = (float)((t >> 8) & 0xFF) / 255.0f * c[1];
    f[2] = (float)(t & 0xFF) / 255.0f * c[2];
    f[3] = (float)(t >> 24) / 255.0f * c[3];
    return pack_color(f);
}

/* Bytes one texel of a (non-DXT) format takes, for cube-face strides. */
static uint32_t tex_texel_bytes(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1F:
        return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
    case 0x1C: case 0x1D:
        return 2;
    default:
        return 4;
    }
}

/* Bytes between cube faces: one face with all its mip levels, rounded up to
 * the NV2A's 128-byte face alignment (xemu texture.c). */
static uint32_t tex_face_stride(const Texture *t)
{
    return (tex_face_stride_raw(t) + 127u) & ~127u;
}

/* The same without the face alignment: the bytes of all of t's levels. With
 * levels 1 it is the step from one mip level to the next. */
static uint32_t tex_face_stride_raw_calc(const Texture *t);
/* The last answers per thread: a draw asks the same few textures' sizes again
 * and again (2.7% of the executor in a busy scene). RECOMP_TEX_STRIDE_MEMO=0
 * computes every time. */
static uint32_t tex_face_stride_raw(const Texture *t)
{
    static __declspec(thread) struct { uint32_t key[6], val, have; } memo[16], *e;
    static int on = -1;
    uint32_t k[6];
    if (on < 0) {
        const char *v = getenv("RECOMP_TEX_STRIDE_MEMO");
        on = !(v && v[0] == '0');
    }
    if (!on)
        return tex_face_stride_raw_calc(t);
    k[0] = t->width; k[1] = t->height; k[2] = t->levels; k[3] = t->color;
    k[4] = t->depth; k[5] = t->pitch;
    e = &memo[((k[0] >> 5) ^ (k[1] >> 6) ^ k[2] ^ (k[3] << 2)) & 15u];
    if (e->have && !((k[0] ^ e->key[0]) | (k[1] ^ e->key[1]) | (k[2] ^ e->key[2])
                     | (k[3] ^ e->key[3]) | (k[4] ^ e->key[4]) | (k[5] ^ e->key[5])))
        return e->val;
    memcpy(e->key, k, sizeof k);
    e->val = tex_face_stride_raw_calc(t);
    e->have = 1;
    return e->val;
}

static uint32_t tex_face_stride_raw_calc(const Texture *t)
{
    uint32_t w = t->width, h = t->height, lv, total = 0;
    uint32_t block = d3d8_format_dxt_block_bytes(t->color);
    uint32_t levels = t->levels ? t->levels : 1;

    if (!tex_size_from_format(t->color))
        return t->pitch * t->height;
    for (lv = 0; lv < levels; lv++) {
        uint32_t lw = (w >> lv) ? (w >> lv) : 1, lh = (h >> lv) ? (h >> lv) : 1;
        uint32_t d = t->depth > 1 ? t->depth : 1, ld = (d >> lv) ? (d >> lv) : 1;
        total += (block ? ((lw + 3) / 4) * ((lh + 3) / 4) * block
                        : lw * lh * tex_texel_bytes(t->color)) * ld;
    }
    return total;
}

/* One texel at normalised (swizzled/DXT) or texel (linear) coordinates, as
 * floats. An unusable stage reads white, so a missing texture multiplies
 * through instead of blacking the pixel out. */
static void rc_tent(const Texture *t, uint32_t face, float u, float v,
                    float out[4])
{
    uint32_t texel;
    float fu = u - 0.5f, fv = v - 0.5f, wu, wv, c[4][4];
    int32_t iu = (int32_t)floorf(fu), iv = (int32_t)floorf(fv), k, j;

    wu = fu - (float)iu;
    wv = fv - (float)iv;
    for (k = 0; k < 4; k++) {
        if (sample_tex(t, face, (uint32_t)(iu + (k & 1)),
                       (uint32_t)(iv + (k >> 1)), &texel))
            nv2a_rc_unpack(texel, c[k]);
        else
            c[k][0] = c[k][1] = c[k][2] = c[k][3] = 1.0f;
    }
    for (j = 0; j < 4; j++)
        out[j] = (c[0][j] * (1.0f - wu) + c[1][j] * wu) * (1.0f - wv)
               + (c[2][j] * (1.0f - wu) + c[3][j] * wu) * wv;
}

/* `g`, when not NULL, is this pixel's gradient of (u, v): du/dx, dv/dx, du/dy,
 * dv/dy, in the units u and v are given in. RECOMP_TEX_ANISO uses it. */
static void rc_texel(const Texture *t, uint32_t face, float u, float v,
                     const float *g, float out[4])
{
    uint32_t texel, mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int bilinear, aniso;
    float gs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    tex_filter_config(&bilinear, &aniso);
    if (tex_size_from_format(t->color)) {
        u *= (float)t->width;
        v *= (float)t->height;
        if (g) {
            gs[0] = g[0] * (float)t->width;  gs[1] = g[1] * (float)t->height;
            gs[2] = g[2] * (float)t->width;  gs[3] = g[3] * (float)t->height;
            g = gs;
        }
    }
    /* RECOMP_TEX_ANISO (per-title opt-in): bilinear taps along the footprint,
     * whatever filter the title asked for. */
    if (aniso && g) {
        float gx[2] = { g[0], g[1] }, gy[2] = { g[2], g[3] }, start[2], step[2];
        float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f}, tap[4];
        uint32_t n = aniso_footprint(gx, gy, (uint32_t)aniso, start, step), i;
        int j;
        for (i = 0; i < n; i++) {
            rc_tent(t, face, u + start[0] + (float)i * step[0],
                    v + start[1] + (float)i * step[1], tap);
            for (j = 0; j < 4; j++)
                sum[j] += tap[j];
        }
        for (j = 0; j < 4; j++)
            out[j] = sum[j] / (float)n;
        return;
    }
    /* TENT (bilinear) when the title asks for it, magnifying or minifying:
     * a 64x32 sky gradient stretched over the screen is blocks with nearest
     * texels and a gradient with four. MAG 2 is tent; MIN 2 is tent at LOD 0
     * and 4/6 the tent mip modes. RECOMP_TEX_BILINEAR (per-title opt-in)
     * asks for it for every texture.
     * ponytail: level 0 only, no mip selection -- minified textures shimmer.
     * Add LOD from the screen-space derivative when that shows. */
    if (bilinear || mag == 2 || min == 2 || min == 4 || min == 6) {
        rc_tent(t, face, u, v, out);
        return;
    }
    if (sample_tex(t, face, (uint32_t)(int32_t)floorf(u),
                   (uint32_t)(int32_t)floorf(v), &texel))
        nv2a_rc_unpack(texel, out);
    else
        out[0] = out[1] = out[2] = out[3] = 1.0f;
}

/* Bits of depth in a texture of a depth buffer's format (D24S8, D16, swizzled
 * or linear), 0 for any other format. Float depths are not read. */
static uint32_t depth_texel_bits(uint32_t fmt)
{
    switch (fmt) {
    case 0x2A: case 0x2E: return 24;              /* D24S8, LIN_D24S8 */
    case 0x2C: case 0x30: return 16;              /* D16, LIN_D16     */
    default:              return 0;
    }
}

/* The depth at texel (u, v) of a depth texture. A title samples the depth
 * buffer it drew (shadow maps): the rasteriser keeps that one on the host,
 * not in guest memory, so it is read from there when the texture's address is
 * a depth buffer's; otherwise from the texture's own memory. */
static float depth_texel(const Texture *t, int32_t u, int32_t v, uint32_t bits)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = bits == 24 ? 4 : 2, word = 0;  /* D24S8: depth and stencil in a word */

    if (t->border_color
        && ((t->addr_u == 4 && (u < 0 || u >= (int32_t)t->width))
         || (t->addr_v == 4 && (v < 0 || v >= (int32_t)t->height))))
        word = t->border;
    else {
        uint32_t x = wrap_coord((uint32_t)u, t->width, t->addr_u);
        uint32_t y = wrap_coord((uint32_t)v, t->height, t->addr_v), zbits;
        float z;
        if (zbuf_read(t->offset, x, y, &z, &zbits))
            return z;
        if (d3d8_format_is_swizzled(t->color))
            memcpy(&word, mem + t->offset
                   + (size_t)swizzle_offset(x, y, t->width, t->height) * bpp, bpp);
        else
            memcpy(&word, mem + t->offset + (size_t)y * t->pitch + (size_t)x * bpp, bpp);
    }
    return bits == 24 ? (float)(word >> 8) : (float)(word & 0xFFFFu);
}

/* SET_SHADOW_COMPARE_FUNC: does the coordinate compare so with the depth? */
static float shadow_compared(float ref, float z)
{
    switch (s_reg[0x1E6C / 4] & 7) {
    case 0:  return 0.0f;
    case 1:  return ref >  z ? 1.0f : 0.0f;
    case 2:  return ref == z ? 1.0f : 0.0f;
    case 3:  return ref >= z ? 1.0f : 0.0f;
    case 4:  return ref <  z ? 1.0f : 0.0f;
    case 5:  return ref != z ? 1.0f : 0.0f;
    case 6:  return ref <= z ? 1.0f : 0.0f;
    default: return 1.0f;
    }
}

/* A depth texture sampled at (u, v) with r = `ref`, both divided by q: how
 * many of the texels pass the compare, all four channels alike. With a
 * linear filter, the four around the point weighted as a bilinear tap. */
static void rc_shadow(const Texture *t, float u, float v, float ref,
                      uint32_t bits, float out[4])
{
    float most = bits == 24 ? 16777215.0f : 65535.0f, r;
    int j;

    if (tex_size_from_format(t->color)) {
        u *= (float)t->width;
        v *= (float)t->height;
    }
    ref = ref < 0.0f ? 0.0f : (ref > most ? most : ref);
    if (((t->filter >> 24) & 0xF) == 1) {         /* MAG nearest */
        r = shadow_compared(ref, depth_texel(t, (int32_t)floorf(u),
                                             (int32_t)floorf(v), bits));
    } else {
        float fu = u - 0.5f, fv = v - 0.5f;
        int32_t iu = (int32_t)floorf(fu), iv = (int32_t)floorf(fv);
        float wu = fu - (float)iu, wv = fv - (float)iv;
        float p00 = shadow_compared(ref, depth_texel(t, iu,     iv,     bits));
        float p10 = shadow_compared(ref, depth_texel(t, iu + 1, iv,     bits));
        float p01 = shadow_compared(ref, depth_texel(t, iu,     iv + 1, bits));
        float p11 = shadow_compared(ref, depth_texel(t, iu + 1, iv + 1, bits));
        r = (p00 * (1.0f - wu) + p10 * wu) * (1.0f - wv)
          + (p01 * (1.0f - wu) + p11 * wu) * wv;
    }
    for (j = 0; j < 4; j++)
        out[j] = r;
}

/* What texture stage `st` contributes, by its SHADER_STAGE_PROGRAM mode
 * (xemu psh.c). Returns 0 when a clip-plane stage kills the pixel. */
static int rc_stage_fetch(int st, const float c[4], const float *cx,
                          const float *cy, float out[4])
{
    const Texture *t = &s_gpu.texs[st];
    uint32_t mode = (s_gpu.rc.stage_program >> (st * 5)) & 0x1F, j;
    float q = c[3] != 0.0f ? c[3] : 1.0f;

    switch (mode) {
    case 0:                                       /* NONE */
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
        return 1;
    case 1: case 2:                               /* PROJECT2D / 3D */
        if (depth_texel_bits(t->color) && t->valid) {
            rc_shadow(t, c[0] / q, c[1] / q, c[2] / q, depth_texel_bits(t->color), out);
            return 1;
        }
        if (cx && cy) {                           /* neighbours: the gradient */
            float qx = cx[3] != 0.0f ? cx[3] : 1.0f, qy = cy[3] != 0.0f ? cy[3] : 1.0f;
            float u = c[0] / q, v = c[1] / q;
            float g[4] = { cx[0] / qx - u, cx[1] / qx - v,
                           cy[0] / qy - u, cy[1] / qy - v };
            rc_texel(t, 0, u, v, g, out);
            return 1;
        }
        rc_texel(t, 0, c[0] / q, c[1] / q, NULL, out);
        return 1;
    case 3: {                                     /* CUBEMAP */
        float x = c[0], y = c[1], z = c[2];
        float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
        uint32_t face;
        if (!t->cube) {
            rc_texel(t, 0, c[0], c[1], NULL, out);
            return 1;
        }
        if (ax >= ay && ax >= az) {
            face = x > 0 ? 0 : 1; ma = ax; sc = x > 0 ? -z : z; tc = -y;
        } else if (ay >= az) {
            face = y > 0 ? 2 : 3; ma = ay; sc = x; tc = y > 0 ? z : -z;
        } else {
            face = z > 0 ? 4 : 5; ma = az; sc = z > 0 ? x : -x; tc = -y;
        }
        if (ma == 0.0f)
            ma = 1.0f;
        rc_texel(t, face * tex_face_stride(t), (sc / ma + 1.0f) * 0.5f,
                 (tc / ma + 1.0f) * 0.5f, NULL, out);
        return 1;
    }
    case 4:                                       /* PASSTHRU */
        for (j = 0; j < 4; j++)
            out[j] = c[j] < 0.0f ? 0.0f : (c[j] > 1.0f ? 1.0f : c[j]);
        return 1;
    case 5:                                       /* CLIPPLANE */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        for (j = 0; j < 4; j++) {
            int ge = (s_gpu.clip_plane_mode >> (st * 4 + j)) & 1;
            if (ge ? c[j] >= 0.0f : c[j] < 0.0f)
                return 0;
        }
        return 1;
    default:
        /* ponytail: bump-env and dot-product modes read zero; they are water
         * and bump effects -- add them when a title's look depends on one. */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return 1;
    }
}

/* The fixed-function fog unit, per vertex, from the program's oFog.x
 * (xemu vsh.c). Fog disabled reads as factor 1: no fog. */
static float fog_factor(float d)
{
    float f, px = s_gpu.fog_param[0], py = s_gpu.fog_param[1];
    if (!s_gpu.fog_enable)
        return 1.0f;
    /* An infinite distance -- W fog on a pre-transformed vertex whose RHW is
     * 0, as 2D quads and movies send -- means no fog in LINEAR and EXP and
     * full fog in the others (xemu vsh.c). */
    if (isinf(d))
        return s_gpu.fog_mode == 0x801 || s_gpu.fog_mode == 0x802
               || s_gpu.fog_mode == 0x803 ? 0.0f : 1.0f;
    switch (s_gpu.fog_mode) {
    case 0x800: case 0x802:                       /* EXP, EXP_ABS */
        f = px + exp2f(d * py * 16.0f) - 1.5f;
        break;
    case 0x801: case 0x803:                       /* EXP2, EXP2_ABS */
        f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f;
        break;
    default:                                      /* LINEAR, LINEAR_ABS */
        f = px + d * py - 1.0f;
        break;
    }
    if (s_gpu.fog_mode == 0x802 || s_gpu.fog_mode == 0x803
        || s_gpu.fog_mode == 0x804)
        f = fabsf(f);
    if (f != f)
        f = 1.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

static int alpha_test_pass(float a)
{
    int v = (int)(a * 255.0f + 0.5f), r = (int)(s_gpu.alpha_ref & 0xFF);
    switch (s_gpu.alpha_func) {
    case 0x200: return 0;                         /* NEVER    */
    case 0x201: return v <  r;                    /* LESS     */
    case 0x202: return v == r;                    /* EQUAL    */
    case 0x203: return v <= r;                    /* LEQUAL   */
    case 0x204: return v >  r;                    /* GREATER  */
    case 0x205: return v != r;                    /* NOTEQUAL */
    case 0x206: return v >= r;                    /* GEQUAL   */
    default:    return 1;                         /* ALWAYS   */
    }
}

/* Everything a triangle's pixels need, computed once per triangle, so the
 * pixel loop can run over any subset of rows on any thread. */
typedef struct {
    uint8_t *mem;
    uint32_t bpp;
    const Nv2aVshOutput *va, *vb, *vc;
    const float *a, *b, *c;
    float iw[3], uv[3][2], stc[3][4][4], vfog[3], fogc[4], inv_area;
    float dl[3][2];                  /* d(l0,l1,l2)/dx and /dy, for texel gradients */
    float zlo, zhi;                  /* the corners' depth range */
    float zmax;                      /* largest depth the zeta format holds */
    float *zb;
    int minx, maxx, miny, maxy, use_rc, textured;
    float zoff;                      /* polygon offset; stays in [0, zmax] */
} XfTri;

typedef struct { uint64_t depth_fail, pixels; uint32_t zpass; } XfCount;

/* Perspective-correct 1/w at the barycentrics (l0, l1, l2) moved one pixel
 * right (axis 0) or down (axis 1), and the matching barycentrics. */
static float xf_step_l(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *m0, float *m1, float *m2)
{
    *m0 = l0 + T->dl[0][axis];
    *m1 = l1 + T->dl[1][axis];
    *m2 = l2 + T->dl[2][axis];
    return *m0 * T->iw[0] + *m1 * T->iw[1] + *m2 * T->iw[2];
}

/* Texture coordinate of stage `st` one pixel over, as the pixel loop makes it. */
static void xf_tc_step(const XfTri *T, int st, float l0, float l1, float l2,
                       int axis, float out[4])
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);
    int j;

    for (j = 0; j < 4; j++)
        out[j] = (m0 * T->stc[0][st][j] + m1 * T->stc[1][st][j]
                + m2 * T->stc[2][st][j]) / pw;
}

/* The same for the fixed-function uv. */
static void xf_uv_step(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *u, float *v)
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);

    *u = (m0 * T->uv[0][0] + m1 * T->uv[1][0] + m2 * T->uv[2][0]) / pw;
    *v = (m0 * T->uv[0][1] + m1 * T->uv[1][1] + m2 * T->uv[2][1]) / pw;
}

/* Rows y0, y0+step, ... < maxy of triangle T. */
static void xf_rows(const XfTri *T, int y0, int step, XfCount *cnt)
{
    const float *a = T->a, *b = T->b, *c = T->c;
    const Nv2aVshOutput *va = T->va, *vb = T->vb, *vc = T->vc;
    int x, y, k, bilinear, aniso;

    tex_filter_config(&bilinear, &aniso);
    for (y = y0; y < T->maxy; y += step) {
        for (x = T->minx; x < T->maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            float l0, l1, l2, z, col[4], pw;
            uint32_t argb;
            if (!((w0 >= 0 && w1 >= 0 && w2 >= 0)
               || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
                continue;
            /* w1 is opposite a, w2 opposite b, w0 opposite c. */
            l0 = w1 * T->inv_area; l1 = w2 * T->inv_area; l2 = w0 * T->inv_area;
            z = l0 * a[2] + l1 * b[2] + l2 * c[2];
            /* Interpolated in float, a quad drawn exactly at the far plane
             * (z = 0xFFFFFF, as 2D movie backdrops are) rounds to 0x1000000
             * in scattered pixels and then fails LEQUAL against the cleared
             * buffer: vertical streaks through every movie. Interpolation
             * can never leave the corners' own range, so clamp to that, not
             * to the zeta range: a triangle wholly beyond the far plane must
             * still fail the test against a cleared buffer. */
            if (z > T->zhi) z = T->zhi;
            else if (z < T->zlo) z = T->zlo;
            if (T->zoff != 0.0f) {        /* polygon offset, see raster_xf_triangle */
                z += T->zoff;
                z = z < 0.0f ? 0.0f : (z > T->zmax ? T->zmax : z);
            }
            {
                float *zp = T->zb ? &T->zb[(size_t)y * NV_ZBUF_W + x] : NULL;
                int shade = (s_gpu.color_mask & 0x01010101u) || s_gpu.alpha_test;
                /* Depth test, then shade, then alpha test, and only then the
                 * depth write: an alpha-tested texel that is cut away must
                 * not leave its depth behind (foliage, fences). */
                if (zp && s_gpu.depth_test && !depth_pass(z, *zp)) {
                    cnt->depth_fail++;
                    continue;
                }
                argb = 0;
                if (shade) {
                    /* Colours and fog as the texture coordinates: across the
                     * triangle in the eye's space, weighted by 1 / w. Linear on
                     * the screen, a triangle whose near corners lie far off
                     * the surface takes the far corner's colour alone. */
                    float m0 = l0 * T->iw[0], m1 = l1 * T->iw[1], m2 = l2 * T->iw[2];
                    pw = m0 + m1 + m2;
                    for (k = 0; k < 4; k++)
                        col[k] = (m0 * va->d0[k] + m1 * vb->d0[k] + m2 * vc->d0[k]) / pw;
                    if (T->use_rc) {
                        float d1[4], fog[4], t[4][4], out[4], tc[4];
                        int st, j, keep = 1;
                        for (k = 0; k < 4; k++)
                            d1[k] = (m0 * va->d1[k] + m1 * vb->d1[k] + m2 * vc->d1[k]) / pw;
                        fog[0] = T->fogc[0]; fog[1] = T->fogc[1]; fog[2] = T->fogc[2];
                        fog[3] = (m0 * T->vfog[0] + m1 * T->vfog[1] + m2 * T->vfog[2]) / pw;
                        for (st = 0; st < 4 && keep; st++) {
                            if (!((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)) {
                                t[st][0] = t[st][1] = t[st][2] = 0.0f;
                                t[st][3] = 1.0f;
                                continue;
                            }
                            for (j = 0; j < 4; j++)
                                tc[j] = (l0 * T->stc[0][st][j] + l1 * T->stc[1][st][j]
                                       + l2 * T->stc[2][st][j]) / pw;
                            if (aniso) {
                                /* The same coordinate one pixel right and one
                                 * down: the difference is the gradient. */
                                float tcx[4], tcy[4];
                                xf_tc_step(T, st, l0, l1, l2, 0, tcx);
                                xf_tc_step(T, st, l0, l1, l2, 1, tcy);
                                keep = rc_stage_fetch(st, tc, tcx, tcy, t[st]);
                            } else {
                                keep = rc_stage_fetch(st, tc, NULL, NULL, t[st]);
                            }
                        }
                        if (!keep)
                            continue;
                        nv2a_rc_eval(&s_gpu.rc, col, d1, fog,
                                     (const float (*)[4])t, out);
                        if (s_gpu.alpha_test && !alpha_test_pass(out[3]))
                            continue;
                        argb = pack_color(out);
                    } else {
                        argb = pack_color(col);
                        if (T->textured) {
                            uint32_t texel;
                            float tu, tv;
                            tu = (l0 * T->uv[0][0] + l1 * T->uv[1][0] + l2 * T->uv[2][0]) / pw;
                            tv = (l0 * T->uv[0][1] + l1 * T->uv[1][1] + l2 * T->uv[2][1]) / pw;
                            if (bilinear) {
                                uint32_t acc[4] = {0, 0, 0, 0}, n = 1, i;
                                float tap0[2] = {0.0f, 0.0f}, dtap[2] = {0.0f, 0.0f};
                                if (aniso) {
                                    float ux, vx, uy, vy, gx[2], gy[2];
                                    xf_uv_step(T, l0, l1, l2, 0, &ux, &vx);
                                    xf_uv_step(T, l0, l1, l2, 1, &uy, &vy);
                                    gx[0] = ux - tu; gx[1] = vx - tv;
                                    gy[0] = uy - tu; gy[1] = vy - tv;
                                    n = aniso_footprint(gx, gy, (uint32_t)aniso, tap0, dtap);
                                }
                                for (i = 0; i < n; i++)
                                    if (!bilinear_accum(tu + tap0[0] + (float)i * dtap[0],
                                                        tv + tap0[1] + (float)i * dtap[1], acc))
                                        break;
                                if (i == n)
                                    argb = modulate(filter_result(acc, n), col);
                            } else if (sample_texture((uint32_t)(int32_t)floorf(tu),
                                                      (uint32_t)(int32_t)floorf(tv), &texel))
                                argb = modulate(texel, col);
                        }
                        if (s_gpu.alpha_test
                            && !alpha_test_pass((float)(argb >> 24) / 255.0f))
                            continue;
                    }
                }
                if (zp && s_gpu.depth_mask)
                    *zp = z;
                if (s_gpu.zpass_enable)
                    cnt->zpass++;
                if (!(s_gpu.color_mask & 0x01010101u))
                    continue;              /* colour writes off: depth only */
                cnt->pixels++;
            }
            put_pixel(T->mem, T->bpp, x, y, argb);
        }
    }
}

/* Worker threads for big triangles.
 *
 * The rasteriser is a software GPU, and a Burnout 3 frame is dominated by a
 * handful of full-screen passes -- composites, blurs, the menu backdrops --
 * each two triangles of 300,000 pixels through the register combiners. Those
 * split cleanly by row: every pixel reads only its own depth and colour, so
 * interleaved rows on N threads need no locking. Small triangles stay on the
 * executor thread, where waking workers would cost more than it saves.
 * RECOMP_RASTER_THREADS=<n> sets the count (1 = off); the default leaves a
 * few cores for the title and the host.
 * ponytail: s_gpu.pixels/pixel_max in put_pixel are unsynchronised stats and
 * may undercount; nothing depends on them. */
#define NV_RASTER_MAX_THREADS 16
#define NV_RASTER_MT_MIN_PIXELS 8192

/* Worker k owns the rows y with y % n == k, for every triangle of the run,
 * in submission order. Each pixel therefore sees its triangles in the order
 * the title drew them, whichever thread draws it. */
static void xf_rows_owned(const XfTri *tris, int ntris, int k, int n,
                          XfCount *cnt)
{
    int i;
    for (i = 0; i < ntris; i++) {
        int y0 = tris[i].miny + ((k - tris[i].miny) % n + n) % n;
        xf_rows(&tris[i], y0, n, cnt);
    }
}

/* Workers that actually drew in the most recent batch, and the configured
 * pool size. Diagnostics, and the only way a test can tell a pool that ran
 * from a pool that was merely created -- tests/nv2a_raster_posix_pool. */
static int s_raster_last_workers = 1;
int nv2a_raster_last_workers(void) { return s_raster_last_workers; }

#if defined(_WIN32)
static struct {
    int n;                                  /* threads incl. the caller */
    HANDLE start[NV_RASTER_MAX_THREADS], done;
    volatile LONG pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static DWORD WINAPI raster_worker(LPVOID arg)
{
    host_thread_name(GetCurrentThread(), L"raster-worker");
    int k = (int)(intptr_t)arg;
    for (;;) {
        WaitForSingleObject(s_pool.start[k], INFINITE);
        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);
        if (InterlockedDecrement(&s_pool.pending) == 0)
            SetEvent(s_pool.done);
    }
    return 0;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        SYSTEM_INFO si;
        int n, k;
        init = 1;
        GetSystemInfo(&si);
        n = e ? atoi(e) : (int)si.dwNumberOfProcessors - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            s_pool.done = CreateEventA(NULL, FALSE, FALSE, NULL);
            for (k = 0; k < n - 1; k++) {
                s_pool.start[k] = CreateEventA(NULL, FALSE, FALSE, NULL);
                CloseHandle(CreateThread(NULL, 0, raster_worker,
                                         (LPVOID)(intptr_t)k, 0, NULL));
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    for (k = 0; k < n - 1; k++)
        SetEvent(s_pool.start[k]);
    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);
        WaitForSingleObject(s_pool.done, INFINITE);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }
    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#else
/* The same pool on pthreads. One mutex and two conditions rather than a
 * per-worker event: a generation counter, bumped under the lock, is what a
 * worker waits on, so a batch that starts and finishes before a worker reaches
 * its wait is still seen -- a plain signal there would be lost and the batch
 * would hang on the join. */
static struct {
    int n;                                  /* threads incl. the caller */
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    unsigned long generation;
    int pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static void *raster_worker(void *arg)
{
    int k = (int)(intptr_t)arg;
    unsigned long seen = 0;
    for (;;) {
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.generation == seen)
            pthread_cond_wait(&s_pool.start, &s_pool.lock);
        seen = s_pool.generation;
        pthread_mutex_unlock(&s_pool.lock);

        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);

        pthread_mutex_lock(&s_pool.lock);
        if (--s_pool.pending == 0)
            pthread_cond_signal(&s_pool.done);
        pthread_mutex_unlock(&s_pool.lock);
    }
    return NULL;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        int n, k;
        init = 1;
        /* Same policy as the Windows branch: leave a few cores for the title
         * and the host unless the variable says otherwise. */
        n = e ? atoi(e) : (int)(cpus > 0 ? cpus : 1) - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            pthread_mutex_init(&s_pool.lock, NULL);
            pthread_cond_init(&s_pool.start, NULL);
            pthread_cond_init(&s_pool.done, NULL);
            for (k = 0; k < n - 1; k++) {
                pthread_t t;
                if (pthread_create(&t, NULL, raster_worker,
                                   (void *)(intptr_t)k) != 0) {
                    /* Short pool rather than no drawing: the rows this worker
                     * would have owned must still be drawn by someone, so fall
                     * back to the size that did start. */
                    s_pool.n = k + 1;
                    break;
                }
                pthread_detach(t);
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }

    pthread_mutex_lock(&s_pool.lock);
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    s_pool.generation++;
    pthread_cond_broadcast(&s_pool.start);
    pthread_mutex_unlock(&s_pool.lock);

    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);   /* the caller's share */
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.pending != 0)
            pthread_cond_wait(&s_pool.done, &s_pool.lock);
        pthread_mutex_unlock(&s_pool.lock);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }

    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#endif

int nv2a_raster_pool_size(void) { return raster_pool_size(); }

/* Triangles waiting for the end of their batch.
 *
 * A level is thousands of small triangles, each far below the size worth
 * waking the pool for, so they all drew on the executor thread while the
 * workers slept: Fallout: Brotherhood of Steel's first level ran at 5 fps
 * with the executor at 100% and every worker idle. Queuing a batch's
 * triangles and handing the whole run over at once costs one wake per batch.
 * GPU state cannot change inside a batch, so drawing later reads the same
 * state. The vertices are copied: near-plane clipping passes stack locals.
 * ponytail: a fixed-size queue flushed when full; 2048 covers a typical
 * batch, and a bigger one just splits into several runs. */
#define XF_QUEUE_MAX 2048
typedef struct { XfTri t; Nv2aVshOutput v[3]; } XfQueued;
static XfQueued *s_xfq;
static XfTri s_xfq_tris[XF_QUEUE_MAX];
static int s_xfq_n;
static long s_xfq_px;

static void xf_queue_flush(void)
{
    XfCount cnt = {0, 0, 0};
    int i;

    if (!s_xfq_n)
        return;
    for (i = 0; i < s_xfq_n; i++)
        s_xfq_tris[i] = s_xfq[i].t;
    xf_rows_parallel(s_xfq_tris, s_xfq_n, s_xfq_px, &cnt);
    s_gpu.xf_depth_fail += cnt.depth_fail;
    s_gpu.xf_pixels += cnt.pixels;
    s_gpu.zpass_count += cnt.zpass;
    s_xfq_n = 0;
    s_xfq_px = 0;
}

static void xf_queue_push(const XfTri *T)
{
    XfQueued *q;

    if (!s_xfq && !(s_xfq = (XfQueued *)malloc(XF_QUEUE_MAX * sizeof *s_xfq))) {
        XfCount cnt = {0, 0, 0};
        xf_rows_parallel(T, 1, 0, &cnt);
        return;
    }
    if (s_xfq_n == XF_QUEUE_MAX)
        xf_queue_flush();
    q = &s_xfq[s_xfq_n++];
    q->t = *T;
    q->v[0] = *T->va; q->v[1] = *T->vb; q->v[2] = *T->vc;
    q->t.va = &q->v[0]; q->t.vb = &q->v[1]; q->t.vc = &q->v[2];
    q->t.a = q->v[0].pos; q->t.b = q->v[1].pos; q->t.c = q->v[2].pos;
    s_xfq_px += (long)(T->maxx - T->minx) * (T->maxy - T->miny);
}

static void raster_xf_triangle(const Nv2aVshOutput *va, const Nv2aVshOutput *vb,
                               const Nv2aVshOutput *vc)
{
    XfTri T;
    XfCount cnt = {0, 0, 0};
    const Nv2aVshOutput *v[3];
    const float *a, *b, *c;
    float area, su = 1.0f, sv = 1.0f;
    int k;
    static int no_rc = -1;

    if (no_rc < 0)
        no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    memset(&T, 0, sizeof T);
    T.mem = (uint8_t *)xbox_GetMemoryOffset();
    T.bpp = surface_bpp();
    T.textured = s_gpu.texs[0].valid && !s_xf_no_tex;
    T.use_rc = s_gpu.rc_seen && !no_rc;
    T.zmax = ((s_gpu.format >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f;
    T.va = va; T.vb = vb; T.vc = vc;

    v[0] = va; v[1] = vb; v[2] = vc;
    a = va->pos; b = vb->pos; c = vc->pos;
    T.a = a; T.b = b; T.c = c;
    T.zlo = fminf(a[2], fminf(b[2], c[2]));
    T.zhi = fmaxf(a[2], fmaxf(b[2], c[2]));
    if (T.bpp != 4 && T.bpp != 2)
        return;
    if (a[3] <= 0.0f || b[3] <= 0.0f || c[3] <= 0.0f) {
        s_gpu.tris_behind++;
        return;
    }
    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f || area != area) {
        s_gpu.xf_degenerate++;
        return;
    }
    if (backend_draws()) {                     /* a back end rasterises */
        Nv2aVertex *o = backend_slot();
        if (o) {
            backend_from_xf(va, &o[0]);
            backend_from_xf(vb, &o[1]);
            backend_from_xf(vc, &o[2]);
            s_bcount += 3;
        }
        return;
    }
    for (k = 0; k < 3; k++) {
        if (!s_gpu.xf_seeded)
            s_gpu.xf_min[k] = s_gpu.xf_max[k] = a[k];
        if (a[k] < s_gpu.xf_min[k]) s_gpu.xf_min[k] = a[k];
        if (a[k] > s_gpu.xf_max[k]) s_gpu.xf_max[k] = a[k];
    }
    s_gpu.xf_seeded = 1;
    if (!surface_begin_batch(T.mem))
        return;
    if (s_gpu.depth_test || s_gpu.depth_mask)
        T.zb = zbuf_current(1);
    if (tex_size_from_format(s_gpu.texs[0].color)) {
        su = (float)s_gpu.texs[0].width;
        sv = (float)s_gpu.texs[0].height;
    }
    for (k = 0; k < 3; k++) {
        T.iw[k] = 1.0f / v[k]->pos[3];
        T.uv[k][0] = v[k]->tex[0][0] * su * T.iw[k];
        T.uv[k][1] = v[k]->tex[0][1] * sv * T.iw[k];
    }
    if (T.use_rc) {
        int st, j;
        for (k = 0; k < 3; k++) {
            for (st = 0; st < 4; st++)
                for (j = 0; j < 4; j++)
                    T.stc[k][st][j] = v[k]->tex[st][j] * T.iw[k];
            T.vfog[k] = fog_factor(v[k]->fog[0]);
        }
        /* FOG_COLOR is R in bits 0-7, the reverse of a D3DCOLOR. */
        nv2a_rc_unpack(s_gpu.fog_color, T.fogc);
        { float r = T.fogc[2]; T.fogc[2] = T.fogc[0]; T.fogc[0] = r; }
    }

    T.minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    T.maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    T.miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    T.maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));
    if (T.minx < (int)s_gpu.sc_x0) T.minx = (int)s_gpu.sc_x0;
    if (T.miny < (int)s_gpu.sc_y0) T.miny = (int)s_gpu.sc_y0;
    if (T.maxx > (int)s_gpu.sc_x1) T.maxx = (int)s_gpu.sc_x1;
    if (T.maxy > (int)s_gpu.sc_y1) T.maxy = (int)s_gpu.sc_y1;
    if (T.maxx > NV_ZBUF_W) T.maxx = NV_ZBUF_W;
    if (T.maxy > NV_ZBUF_H) T.maxy = NV_ZBUF_H;
    if (T.minx >= T.maxx || T.miny >= T.maxy) {
        s_gpu.tris_skipped_offscreen++;
        s_gpu.xf_offscreen++;
        return;
    }
    s_gpu.xf_drawn++;
    T.inv_area = 1.0f / area;
    /* The edge functions are linear, so a barycentric moves by a constant per
     * pixel step. l0 = w1/area, l1 = w2/area, l2 = w0/area as in xf_rows. */
    T.dl[0][0] = -(c[1] - b[1]) * T.inv_area;  T.dl[0][1] = (c[0] - b[0]) * T.inv_area;
    T.dl[1][0] = -(a[1] - c[1]) * T.inv_area;  T.dl[1][1] = (a[0] - c[0]) * T.inv_area;
    T.dl[2][0] = -(b[1] - a[1]) * T.inv_area;  T.dl[2][1] = (b[0] - a[0]) * T.inv_area;
    /* Polygon offset for filled triangles (shadow maps use it so a surface
     * does not shadow itself): SCALE_FACTOR times the steeper of the depth
     * slopes per pixel, plus BIAS depth steps. Depth here is in the buffer's
     * own units, so one step is 1 for Z16 and Z24 alike. */
    if (s_reg[0x0338 / 4] & 1) {             /* SET_POLY_OFFSET_FILL_ENABLE */
        double dzdx = T.dl[0][0] * (double)a[2] + T.dl[1][0] * (double)b[2]
                    + T.dl[2][0] * (double)c[2];
        double dzdy = T.dl[0][1] * (double)a[2] + T.dl[1][1] * (double)b[2]
                    + T.dl[2][1] * (double)c[2];
        double m = fmax(fabs(dzdx), fabs(dzdy));
        T.zoff = (float)(reg_f(0x0384) * m + reg_f(0x0388));  /* SCALE_FACTOR, BIAS */
    }

    xf_queue_push(&T);
    (void)cnt;
    s_gpu.tris_drawn++;
    note_drawn();
}


/* Near-plane clipping.
 *
 * A triangle with a vertex behind the eye (w <= 0) used to be dropped whole.
 * That is invisible for distant geometry and ruinous close up: in a chase
 * view the road under the camera is exactly the set of triangles that reach
 * behind it, so the bottom of the frame showed a hole -- a quarter of every
 * race frame's triangles went this way.
 *
 * Clipping has to happen in clip space, but the D3D epilogue has already
 * divided x, y and z by w and applied the viewport, leaving w alone. Each
 * vertex is taken to (x*w, y*w, z*w, w): screen = clip / w * scale + offset
 * makes that an affine image of clip space, so clipping and interpolating
 * there is exact without knowing the scale. That matters: the viewport is
 * the title's own business -- c[58]/c[59] for most, but SSX 3's programs
 * keep it elsewhere and c[58] reads 0, which turned every clipped triangle
 * into a point. Everything else the vertex carries -- colours, fog, texture
 * coordinates -- is linear in clip space and is interpolated directly.
 *
 * The polygon is clipped against w = NV_CLIP_W and then the near plane
 * z = 0 (Sutherland-Hodgman), divided back by w, and fanned. The near plane
 * is screen z = the viewport's z offset (s_xf_o[2], 0 for D3D). Clipping at
 * w alone let geometry between the eye and the near plane through at huge
 * screen coordinates: torn streaks at the frame's edges. RECOMP_CLIP_NEAR_Z=0
 * clips at w only.
 * ponytail: near planes only; x/y/far fall to the rasteriser's bounds
 * check, which is correct, just slower for huge off-screen triangles. */
#define NV_CLIP_W 1e-3f

/* The z offset of the current batch's screen-space transform (the near
 * plane, see above), scaled like the vertices. Set by xf_set_viewport(). */
static float s_xf_o[3];

/* a * s + b * t, each weight computed on its own: with a vertex at 1e26 and
 * t a hair under 1, a + (b - a) * t rounds t to 1 and cancels to 0, which put
 * a clipped corner at the screen's origin. */
static void xf_lerp(const Nv2aVshOutput *a, const Nv2aVshOutput *b, float s,
                    float t, Nv2aVshOutput *out)
{
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)out;
    size_t i, n = sizeof(Nv2aVshOutput) / sizeof(float);
    for (i = 0; i < n; i++)
        po[i] = pa[i] * s + pb[i] * t;
}

/* Signed distance of a vertex in (x*w, y*w, z*w, w) to clip plane `pl`:
 * 0 is w = NV_CLIP_W, 1 the near plane. */
static float xf_clip_dist(const Nv2aVshOutput *v, int pl)
{
    return pl == 0 ? v->pos[3] - NV_CLIP_W : v->pos[2] - s_xf_o[2] * v->pos[3];
}

/* Sutherland-Hodgman: clip polygon in[0..n) against plane pl into out. */
static int xf_clip_poly(const Nv2aVshOutput *in, int n, int pl,
                        Nv2aVshOutput *out)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        const Nv2aVshOutput *p = &in[i], *q = &in[(i + 1) % n];
        float dp = xf_clip_dist(p, pl), dq = xf_clip_dist(q, pl);
        if (dp >= 0.0f)
            out[m++] = *p;
        if ((dp >= 0.0f) != (dq >= 0.0f)) {
            Nv2aVshOutput *v = &out[m++];
            xf_lerp(p, q, dq / (dq - dp), dp / (dp - dq), v);
            /* Exactly on the plane: at w in the 1e4s the lerp's rounding is
             * bigger than NV_CLIP_W, and a w <= 0 divides to inf/NaN. */
            if (pl == 0)
                v->pos[3] = NV_CLIP_W;
            else
                v->pos[2] = s_xf_o[2] * v->pos[3];
        }
    }
    return m;
}

static void raster_xf_clipped(const Nv2aVshOutput *a, const Nv2aVshOutput *b,
                              const Nv2aVshOutput *c)
{
    static int near_z = -1;
    const Nv2aVshOutput *in[3];
    Nv2aVshOutput p0[8], p1[8];
    int n = 3, i, j, pl, planes, inside = 1;

    if (near_z < 0) {
        const char *e = getenv("RECOMP_CLIP_NEAR_Z");
        near_z = !(e && e[0] == '0');
    }
    planes = near_z ? 2 : 1;
    in[0] = a; in[1] = b; in[2] = c;
    for (i = 0; i < 3; i++) {
        p0[i] = *in[i];
        for (j = 0; j < 3; j++)
            p0[i].pos[j] = in[i]->pos[j] * in[i]->pos[3];
        for (pl = 0; pl < planes; pl++) {
            float d = xf_clip_dist(&p0[i], pl);
            if (d != d || d - d != 0.0f)
                return;                       /* not finite: no position at all */
            if (d < 0.0f)
                inside = 0;
        }
    }
    if (inside) {
        raster_xf_triangle(a, b, c);
        return;
    }
    n = xf_clip_poly(p0, n, 0, p1);
    if (planes > 1 && n)
        n = xf_clip_poly(p1, n, 1, p0);
    else
        memcpy(p0, p1, sizeof p1);
    if (n < 3) {
        s_gpu.tris_behind++;                  /* wholly clipped away */
        return;
    }
    /* Back to screen space: divide by the (now positive) w. */
    for (i = 0; i < n; i++)
        for (j = 0; j < 3; j++)
            p0[i].pos[j] /= p0[i].pos[3];
    for (i = 1; i + 1 < n; i++)
        raster_xf_triangle(&p0[0], &p0[i], &p0[i + 1]);
}

/* About 7 MB, so allocated by the first batch that transforms rather than
 * carried in every build that never turns the executor on. */
static Nv2aVshOutput *s_xf;

/* Does this batch run the title's vertex program? RECOMP_NO_VSH turns the
 * interpreter off (the batch then falls to the screen-space heuristics). */
static int batch_uses_program(void)
{
    static int no_vsh = -1;

    if (no_vsh < 0)
        no_vsh = getenv("RECOMP_NO_VSH") != NULL;
    return (s_gpu.xf_mode & 3) == 2 && !no_vsh;
}

static int transform_vertex(uint32_t index, Nv2aVshOutput *out)
{
    float in[NV2A_VSH_INPUTS][4];
    uint32_t a;

    if (!batch_uses_program())
        return ffp_vertex(index, out);
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        /* An attribute with no array (size 0) reads its current value, the
         * one the SET_VERTEX_DATA* methods left -- as the hardware does --
         * not a fixed 0,0,0,1. SSX 3's sprite program passes its 4x4
         * transforms in v8..v15 this way, set per batch with
         * SET_VERTEX_DATA4F; reading 0,0,0,1 there sent every vertex of
         * its front end to the viewport offset. imm_attr starts at 0,0,0,1,
         * so an attribute nobody set still reads the old default. */
        if (!s_gpu.attr[a].size && a < NV_VERTEX_ATTRS)
            memcpy(in[a], s_gpu.imm_attr[a], sizeof in[a]);
        else
            fetch_attr(&s_gpu.attr[a], index, in[a]);   /* absent: 0,0,0,1 */
    }
    if (!nv2a_vsh_run((const float (*)[4])in, out))
        return 0;
    /* oPos.w == 0 comes from a program that never divided by w: x, y and z
     * are already surface units. The hardware draws such a vertex (xemu
     * clamps w away from zero, in front of the eye), but raster_xf_clipped
     * would count it behind the eye. w = 1 draws it at the same place and
     * keeps 1/w finite. -0 stays behind the eye and is clipped, as on xemu.
     * +inf is the reciprocal of a pre-transformed vertex's 0 RHW (2D quads,
     * movies) and is drawn at w = 1 too; xemu clamps it to 2^64, the same
     * result when a triangle's corners share one w. */
    if ((out->pos[3] == 0.0f || isinf(out->pos[3])) && !signbit(out->pos[3]))
        out->pos[3] = 1.0f;
    /* The program's viewport is in logical pixels; the surface may be larger
     * (anti-aliasing). */
    out->pos[0] *= s_gpu.aa_sx;
    out->pos[1] *= s_gpu.aa_sy;
    return 1;
}

static void xf_set_viewport(void)
{
    const float *of = nv2a_vsh_constant(59);

    s_xf_o[0] = of[0] * s_gpu.aa_sx;
    s_xf_o[1] = of[1] * s_gpu.aa_sy;
    s_xf_o[2] = of[2];
}

static void raster_batch_program(void)
{
    uint32_t i, n = s_gpu.idx_count;

    if (!s_xf && !(s_xf = (Nv2aVshOutput *)calloc(NV_MAX_INDICES, sizeof *s_xf)))
        return;
    for (i = 0; i < n; i++)
        if (!transform_vertex(s_gpu.idx[i], &s_xf[i]))
            return;                                    /* no program loaded */
    xf_set_viewport();
    {
        const VertexAttr *tc = texcoord_attr();
        s_xf_no_tex = !batch_uses_program() && !(tc->offset && tc->stride) && !texgen_stage0();
    }
    if (batch_uses_program()) {
        s_gpu.batches_program++;
        s_gpu.verts_program += n;
    } else {
        static int ftrace = -1;

        s_gpu.batches_ffp++;
        /* RECOMP_FFP_TRACE: the matrix and the first vertices of the first few
         * fixed-function batches, raw and transformed -- the one view that
         * tells a wrong matrix layout from wrong vertex data. */
        if (ftrace < 0)
            ftrace = getenv("RECOMP_FFP_TRACE") != NULL;
        if (ftrace && s_gpu.batches_ffp <= 4) {
            const float *m = s_gpu.composite;
            float in[4];

            fprintf(stderr, "  [FFP] batch %u prim %u n %u mode 0x%X"
                            " clip %ux%u+%u+%u aa %gx%g\n"
                            "  [FFP]   M = %g %g %g %g | %g %g %g %g |"
                            " %g %g %g %g | %g %g %g %g\n",
                    s_gpu.batches_ffp, s_gpu.prim, n, s_gpu.xf_mode,
                    s_gpu.clip_w, s_gpu.clip_h, s_gpu.clip_x, s_gpu.clip_y,
                    s_gpu.aa_sx, s_gpu.aa_sy,
                    m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                    m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
            for (i = 0; i < n && i < 4; i++) {
                fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], in);
                fprintf(stderr, "  [FFP]   v%u (%g %g %g %g) -> (%g %g %g, w %g)\n",
                        s_gpu.idx[i], in[0], in[1], in[2], in[3],
                        s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                        s_xf[i].pos[3]);
            }
        }
    }
    if (s_gpu.blend_enable) {
        uint32_t pair = s_gpu.blend_sfactor << 16 | (s_gpu.blend_dfactor & 0xFFFF);
        int j;
        for (j = 0; j < s_gpu.blend_npairs && s_gpu.blend_pairs[j] != pair; j++)
            ;
        if (j == s_gpu.blend_npairs && j < 16)
            s_gpu.blend_pairs[s_gpu.blend_npairs++] = pair;
    }
    {
        /* RECOMP_VSH_TRACE=<n>: print n program batches -- attribute setup,
         * raw inputs, key constants, and what came out. */
        static int left = -1;
        if (left < 0) {
            const char *t = getenv("RECOMP_VSH_TRACE");
            left = t ? atoi(t) : 0;
        }
        /* Spread out: one every 20000 program batches, so a run that spends
         * its first half in menus still traces the 3D scene. */
        if (left > 0 && n >= 3 && s_gpu.batches_program % 20000 == 0) {
            float in[4];
            left--;
            fprintf(stderr, "[VTRACE] prim %u n %u idx %u %u %u\n", s_gpu.prim,
                    n, s_gpu.idx[0], s_gpu.idx[1], s_gpu.idx[2]);
            for (i = 0; i < NV_VERTEX_ATTRS; i++) {
                const VertexAttr *at = &s_gpu.attr[i];
                if (!at->size)
                    continue;
                fetch_attr(at, s_gpu.idx[0], in);
                fprintf(stderr, "[VTRACE]   v%u off %08X type %u size %u"
                        " stride %u = %g %g %g %g\n", i, at->offset, at->type,
                        at->size, at->stride, in[0], in[1], in[2], in[3]);
            }
            {
                static const uint32_t cs[] = {58, 59, 96, 97, 112, 113, 114, 115};
                for (i = 0; i < 8; i++) {
                    const float *c = nv2a_vsh_constant(cs[i]);
                    fprintf(stderr, "[VTRACE]   c[%u] %g %g %g %g%c", cs[i],
                            c[0], c[1], c[2], c[3], 10);
                }
            }
            for (i = 0; i < 3; i++)
                fprintf(stderr, "[VTRACE]   out%u pos %g %g %g %g\n", i,
                        s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                        s_xf[i].pos[3]);
        }
    }
    for (i = 0; i < NV2A_VSH_INPUTS; i++) {
        const VertexAttr *at = &s_gpu.attr[i];
        uint32_t f = at->type | (at->size << 4) | (i << 8), j;
        if (!at->size || !at->stride)
            continue;
        for (j = 0; j < (uint32_t)s_gpu.xf_nfmt && s_gpu.xf_fmt[j] != f; j++)
            ;
        if (j == (uint32_t)s_gpu.xf_nfmt && s_gpu.xf_nfmt < 16)
            s_gpu.xf_fmt[s_gpu.xf_nfmt++] = f;
    }
    if (s_gpu.texs[0].valid)
        note_texture_use();

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3)
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if ((i & 1) && strip_alt_winding())
                raster_xf_clipped(&s_xf[i+1], &s_xf[i], &s_xf[i+2]);
            else
                raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++)
            raster_xf_clipped(&s_xf[0], &s_xf[i], &s_xf[i+1]);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+2], &s_xf[i+3]);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+3]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+3], &s_xf[i+2]);
        }
        break;
    default:
        break;
    }
    /* The batch's triangles, all at once (see xf_queue_push). */
    xf_queue_flush();
    if (backend_draws())
        backend_flush(!s_xf_no_tex);
}

/* ---- GPU-level back end (nv2a_gpu_backend.h) ------------------------
 *
 * The batch as the title described it, rather than as the CPU path reduces
 * it: the executor still decides *what* a batch is (program, fixed function
 * or screen space -- the same tests raster_batch applies, so both paths
 * agree on which batches draw at all) and validates every guest span it
 * hands over, but transforms and rasterises nothing itself. */

/* A batch whose indices span more vertices than this is a desynchronised
 * pushbuffer, not geometry: dropped rather than converted. */
#define NV_GPU_MAX_SPAN (1u << 20)

static Nv2aGpuDraw s_gdraw;     /* static: 1 KB of descriptors, filled per batch */

static void gpu_surface_from(Nv2aGpuSurface *o, uint32_t color_offset,
                             uint32_t pitch, uint32_t bpp, uint32_t cx,
                             uint32_t cy, uint32_t cw, uint32_t ch)
{
    memset(o, 0, sizeof *o);
    o->color_va        = dma_resolve(color_offset);
    o->pitch           = pitch;
    o->format          = s_gpu.format;
    o->bytes_per_pixel = bpp;
    o->clip_x = cx; o->clip_y = cy; o->clip_w = cw; o->clip_h = ch;
    o->width           = cx + cw;
    o->height          = cy + ch;
    o->aa_sx           = s_gpu.aa_sx > 1.5f ? 2 : 1;
    o->aa_sy           = s_gpu.aa_sy > 1.5f ? 2 : 1;
    if (((s_gpu.format >> 8) & 0xF) == 2) {
        o->swizzled   = 1;
        o->swz_width  = 1u << ((s_gpu.format >> 16) & 0xF);
        o->swz_height = 1u << ((s_gpu.format >> 24) & 0xF);
    }
    o->zeta_va     = s_gpu.zeta_offset ? dma_resolve(s_gpu.zeta_offset) : 0;
    o->zeta_pitch  = s_reg[NV097_SET_SURFACE_PITCH / 4] >> 16;
    o->zeta_format = (s_gpu.format >> 4) & 0xF;
}

static void gpu_current_surface(Nv2aGpuSurface *o)
{
    gpu_surface_from(o, s_gpu.color_offset, s_gpu.pitch, surface_bpp(),
                     s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h);
    if (s_gpu.win_set) {
        static int said;
        if (s_gpu.win_set == 2 && !said++)
            fprintf(stderr, "  [GPU] several window clip rectangles: their bounding box is used\n");
        o->win_set = 1;
        o->win_x0 = s_gpu.win_x0; o->win_y0 = s_gpu.win_y0;
        o->win_x1 = s_gpu.win_x1; o->win_y1 = s_gpu.win_y1;
    }
}

static void gpu_texture(int st, Nv2aGpuTexture *o)
{
    const Texture *t = &s_gpu.texs[st];
    uint32_t base = NV_TEX_FIRST + (uint32_t)st * 0x40;

    o->bytes        = 0;            /* the only field not set for every stage below */
    o->offset       = t->offset;
    o->width        = t->width;
    o->height       = t->height;
    o->pitch        = t->pitch;
    o->color        = t->color;
    o->normalized   = (uint32_t)tex_size_from_format(t->color);
    /* Linear textures have one level; CONTROL1 may leave a stale pitch on a
     * swizzled one, so the format decides, not the pitch. */
    o->levels       = o->normalized && t->levels ? t->levels : 1;
    o->cube         = (uint32_t)t->cube;
    o->depth        = t->depth > 1 && tex_size_from_format(t->color) ? t->depth : 1u;
    o->addr_u       = t->addr_u;
    o->addr_v       = t->addr_v;
    o->addr_p       = (s_reg[(base + 0x08) / 4] >> 16) & 0xF;
    o->filter       = t->filter;
    o->border       = t->border;
    o->border_color = (uint32_t)t->border_color;
    o->palette      = t->palette;
    o->format_raw   = s_reg[(base + 0x04) / 4];
    o->control0     = s_reg[(base + 0x0C) / 4];
    o->control1     = s_reg[(base + 0x10) / 4];
    o->enabled      = (o->control0 >> 30) & 1;
    o->valid        = (uint32_t)t->valid;
    if (o->valid) {
        /* A back end hashes and uploads these bytes, so they must all be
         * guest memory; a stage whose image runs off the end is unusable. */
        o->bytes = tex_face_stride(t) * (t->cube ? 6u : 1u);
        if (!guest_span_ok(t->offset, o->bytes))
            o->valid = 0;
    }
}

/* Describe attribute `a` over vertices first..first+n-1. */
static void gpu_attr(uint32_t a, uint32_t first, uint32_t n, Nv2aGpuAttr *o,
                     int fast)
{
    const VertexAttr *at = &s_gpu.attr[a];
    uint32_t elem = fast ? 0 : nv2a_gpu_attr_bytes(at->type, at->size);

    if (fast) {
        /* The caller reuses the draw descriptor. Reset the address fields
         * before describing either an array or a current attribute. */
        o->data = NULL;
        o->span = 0;
        o->guest_va = 0;
    } else {
        memset(o, 0, sizeof *o);
        memcpy(o->current, s_gpu.imm_attr[a], sizeof o->current);
    }
    o->type = at->type;
    o->size = at->size;
    o->stride = at->stride;
    /* An attribute with no array reads its current value, as
     * transform_vertex does. */
    if (!at->size || !at->stride) {
        if (fast)
            memcpy(o->current, s_gpu.imm_attr[a], sizeof o->current);
        return;
    }
    if (fast)
        elem = nv2a_gpu_attr_bytes(at->type, at->size);
    /* An array that is there but cannot be read gives 0,0,0,1 -- what
     * fetch_attr leaves for a vertex it cannot fetch. */
    o->current[0] = o->current[1] = o->current[2] = 0.0f;
    o->current[3] = 1.0f;
    if (s_gpu.inline_active) {
        size_t at0 = (size_t)at->offset + (size_t)first * at->stride;
        size_t end = at0 + (size_t)(n - 1) * at->stride + elem;
        if (end > (size_t)s_gpu.inline_count * 4)
            return;
        o->data = (const uint8_t *)s_gpu.inline_buf + at0;
        o->span = (uint32_t)(end - at0);
    } else {
        uint64_t at0 = (uint64_t)at->offset + (uint64_t)first * at->stride;
        uint64_t len = (uint64_t)(n - 1) * at->stride + elem;
        if (!at->offset || !guest_span_ok(at0, (uint32_t)len) || len > 0xFFFFFFFFull)
            return;
        o->data = pb_host((uint32_t)at0);
        o->span = (uint32_t)len;
        o->guest_va = (uint32_t)at0;
    }
}

static void gpu_draw_batch(void)
{
    static Nv2aRenderState rs;
    Nv2aGpuDraw *d = &s_gdraw;
    Nv2aGpuSurface surf;
    static int by_regs = -1;            /* RECOMP_NV2A_REGS_GEN=0: regs_gen stays unknown */
    static uint32_t tex_gen;            /* the registers d->tex was filled from */
    static int index_range_fast = -1;
    static int attr_fast = -1;
    uint32_t i, lo, hi, mode, gen;
    int st;

    if (by_regs < 0) {
        const char *e = getenv("RECOMP_NV2A_REGS_GEN");
        by_regs = !(e && e[0] == '0');
    }
    if (attr_fast < 0) {
        const char *e = getenv("RECOMP_PB_ATTR_FAST");
        attr_fast = !(e && e[0] == '0');
    }
    idx_widen();
    if (batch_uses_program())
        mode = NV2A_GPU_XF_PROGRAM;
    else if (batch_is_ffp())
        mode = NV2A_GPU_XF_FIXED;
    else if (batch_is_screen_space())
        mode = NV2A_GPU_XF_SCREEN;
    else {
        s_gpu.batches_untransformed++;
        return;
    }
    if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_w || !s_gpu.clip_h)
        return;

    if (index_range_fast < 0) {
        const char *e = getenv("RECOMP_PB_INDEX_RANGE_SIMD");
        index_range_fast = !(e && e[0] == '0');
    }
    if (index_range_fast)
        nv2a_index_range(s_gpu.idx, s_gpu.idx_count, &lo, &hi);
    else
        nv2a_index_range_scalar(s_gpu.idx, s_gpu.idx_count, &lo, &hi);
    if (hi - lo >= NV_GPU_MAX_SPAN)
        return;

    gen = state_gen_at_draw();
    /* every field outside attr and tex is set below; gpu_attr clears its own */
    memset(&d->xf, 0, sizeof d->xf);
    d->primitive    = s_gpu.prim;
    d->indices      = s_gpu.idx;
    d->indices16    = NULL;
    d->index_list   = d->index_gen = 0;
    d->index_count  = s_gpu.idx_count;
    d->first        = lo;
    d->vertex_count = hi - lo + 1;
    for (i = 0; i < NV2A_GPU_ATTRS; i++)
        gpu_attr(i, lo, d->vertex_count, &d->attr[i], attr_fast);
    /* Without a readable position nothing can be drawn; the CPU path drops
     * such vertices one by one, which comes to the same for a whole array. */
    if (mode != NV2A_GPU_XF_PROGRAM && !d->attr[0].data)
        return;

    d->xf.mode          = mode;
    d->xf.program       = nv2a_vsh_program_memory();
    d->xf.program_start = nv2a_vsh_start_slot();
    d->xf.constants     = nv2a_vsh_constants();
    d->xf.program_writes_constants = nv2a_vsh_cxt_write();
    d->xf.constants_gen = nv2a_vsh_constant_generation();
    d->xf.constants_gen_ok = 1;
    d->xf.program_gen   = by_regs ? nv2a_vsh_program_generation() + 1u : 0;
    d->xf.composite     = s_gpu.composite;
    memcpy(d->xf.viewport_offset, nv2a_vsh_constant(59), sizeof d->xf.viewport_offset);
    d->xf.color_attr    = (uint32_t)(color_attr() - s_gpu.attr);
    d->xf.texcoord_attr = (uint32_t)(texcoord_attr() - s_gpu.attr);
    d->xf.lighting      = mode == NV2A_GPU_XF_FIXED && s_reg[0x0314 / 4]
                       && s_gpu.attr[2].size;
    d->xf.flip_normals  = (uint32_t)ffp_flip_normals();

    if (!by_regs || gen != tex_gen)
        for (st = 0; st < NV2A_GPU_STAGES; st++)
            gpu_texture(st, &d->tex[st]);
    tex_gen = gen;
    /* Stage 0 is sampled when the CPU path would sample it: a usable image,
     * and, outside vertex programs, texture coordinates to sample it with. */
    d->textured = d->tex[0].valid
               && (mode == NV2A_GPU_XF_PROGRAM || d->attr[d->xf.texcoord_attr].data
                   || (mode == NV2A_GPU_XF_FIXED && texgen_stage0()));
    d->combiner        = &s_gpu.rc;
    d->combiner_active = (uint32_t)s_gpu.rc_seen;
    current_render_state(&rs);
    d->state = &rs;
    d->regs  = s_reg;
    d->state_gen = gen + nv2a_vsh_generation();
    if (!d->state_gen)
        d->state_gen = 1;               /* 0 means unknown to a back end */
    d->regs_gen = by_regs ? gen : 0;

    if (mode == NV2A_GPU_XF_PROGRAM) {
        s_gpu.batches_program++;
        s_gpu.verts_program += s_gpu.idx_count;
    } else if (mode == NV2A_GPU_XF_FIXED) {
        s_gpu.batches_ffp++;
    }
    if (d->tex[0].valid)
        note_texture_use();
    gpu_current_surface(&surf);
    s_gpu_backend->draw(&surf, d);
    gpu_drawn(&surf, &rs);
    note_drawn();
}

/* RECOMP_PB_PACKETS=0: every word through nv2a_pb_exec_method and its short
 * paths, and every draw described from nothing (gpu_draw_batch). Also without
 * the register generations, which the kept description is built on. */
static int packets_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PB_PACKETS"), *g = getenv("RECOMP_NV2A_REGS_GEN");
        on = !(e && e[0] == '0') && !(g && g[0] == '0');
    }
    return on;
}

/* How much contiguous memory is handed out, as last looked at. An offset
 * decoded with less of it may mean another address now (dma_resolve). */
static uint32_t s_contig_bytes;

static void contig_look(void)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);
    uint32_t now = xbox_ContiguousAllocatedBytes(), i;

    if (now == s_contig_bytes)
        return;
    s_contig_bytes = now;
    for (i = 0; i < NV_VERTEX_ATTRS; i++)
        s_mark[NV097_SET_VERTEX_DATA_ARRAY_OFFSET / 4 + i] &= (uint8_t)~RM_DECODED;
    for (i = 0; i < 4; i++) {
        s_mark[(NV097_SET_TEXTURE_OFFSET + i * 0x40) / 4] &= (uint8_t)~RM_DECODED;
        s_mark[(NV097_SET_TEXTURE_PALETTE + i * 0x40) / 4] &= (uint8_t)~RM_DECODED;
    }
    s_rs_stale = s_surf_stale = 1;
}

static inline uint32_t lowest_bit(uint32_t m)       /* m is not 0 */
{
#if defined(_MSC_VER)
    unsigned long i;
    _BitScanForward(&i, m);
    return i;
#else
    return (uint32_t)__builtin_ctz(m);
#endif
}

/* gpu_draw_batch with the last description kept: only what the title changed
 * since is described again, and the arrays' places, which follow the lowest
 * index. The same numbers reach the back end. */
static void gpu_draw_kept(void)
{
    static Nv2aRenderState rs;
    static Nv2aGpuSurface surf;
    static uint32_t tex_gen;            /* the registers d->tex was filled from */
    static uint32_t arrays, array_n, array_first, array_verts;
    static struct { uint32_t attr, bytes; } array[NV_VERTEX_ATTRS];
    static const float absent[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    static int noted;                   /* note_drawn has seen this surface */
    Nv2aGpuDraw *d = &s_gdraw;
    const float *c59;
    uint32_t i, m, lo, hi, n, mode, gen;

    if (batch_uses_program())
        mode = NV2A_GPU_XF_PROGRAM;
    else if (batch_is_ffp())
        mode = NV2A_GPU_XF_FIXED;
    else if (idx_widen(), batch_is_screen_space())
        mode = NV2A_GPU_XF_SCREEN;
    else {
        s_gpu.batches_untransformed++;
        return;
    }
    if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_w || !s_gpu.clip_h)
        return;

    if (s_gpu.idx_known == s_gpu.idx_count) {
        lo = s_gpu.idx_lo;
        hi = s_gpu.idx_hi;
    } else {
        nv2a_index_range(s_gpu.idx, s_gpu.idx_count, &lo, &hi);
    }
    if (hi - lo >= NV_GPU_MAX_SPAN)
        return;
    n = hi - lo + 1;

    contig_look();
    gen = state_gen_at_draw();
    d->primitive    = s_gpu.prim;
    d->indices      = s_idx_narrow ? NULL : s_gpu.idx;
    d->indices16    = s_idx_narrow ? s_idx16_at : NULL;
    d->index_list   = s_idx_narrow ? s_idx_list : 0;
    d->index_gen    = d->index_list ? s_idx_gen : 0;
    d->index_count  = s_gpu.idx_count;
    d->first        = lo;
    d->vertex_count = n;

    m = s_attr_stale | (s_attr_value & ~arrays);
    if (m) {
        uint32_t layout = s_attr_stale;
        for (; m; m &= m - 1) {
            i = lowest_bit(m);
            const VertexAttr *at = &s_gpu.attr[i];
            const float *v = at->size && at->stride ? absent : s_gpu.imm_attr[i];
            Nv2aGpuAttr *o = &d->attr[i];
            /* as gpu_attr; the arrays' places come below */
            if (layout >> i & 1) {
                o->type = at->type;
                o->size = at->size;
                o->stride = at->stride;
                o->data = NULL;
                o->span = o->guest_va = 0;
            }
            o->current[0] = v[0];
            o->current[1] = v[1];
            o->current[2] = v[2];
            o->current[3] = v[3];
        }
        if (layout) {
            for (i = array_n = arrays = 0; i < NV_VERTEX_ATTRS; i++) {
                const VertexAttr *at = &s_gpu.attr[i];
                if (!at->size || !at->stride)
                    continue;
                arrays |= 1u << i;
                array[array_n].attr = i;
                array[array_n++].bytes = nv2a_gpu_attr_bytes(at->type, at->size);
            }
            s_attr_moved = 1;
        }
    }
    s_attr_stale = s_attr_value = 0;
    if (s_attr_moved || lo != array_first || n != array_verts) {
        const uint8_t *window = pb_host(XBOX_CONTIG_BASE);
        for (i = 0; i < array_n; i++) {
            uint32_t a = array[i].attr, off = s_gpu.attr[a].offset, stride = s_gpu.attr[a].stride;
            uint32_t at = off - XBOX_CONTIG_BASE + lo * stride, len = (n - 1) * stride + array[i].bytes;
            /* An array in the contiguous window, as nearly all are. The rest,
             * and one that ends outside it, as before. A first vertex below
             * 2^20 keeps the sums in 32 bits. */
            if (off >= XBOX_CONTIG_BASE && lo < NV_GPU_MAX_SPAN && !s_gpu.inline_active
                    && at < XBOX_CONTIG_SIZE && len <= XBOX_CONTIG_SIZE - at) {
                d->attr[a].data     = window + at;
                d->attr[a].span     = len;
                d->attr[a].guest_va = XBOX_CONTIG_BASE + at;
            } else {
                gpu_attr(a, lo, n, &d->attr[a], 1);
            }
        }
        if (s_attr_moved) {             /* which attributes these are follows formats and offsets */
            d->xf.color_attr    = (uint32_t)(color_attr() - s_gpu.attr);
            d->xf.texcoord_attr = (uint32_t)(texcoord_attr() - s_gpu.attr);
            s_attr_moved = 0;
        }
        array_first = lo;
        array_verts = n;
    }
    /* Without a readable position nothing can be drawn (gpu_draw_batch). */
    if (mode != NV2A_GPU_XF_PROGRAM && !d->attr[0].data)
        return;

    d->xf.mode          = mode;
    d->xf.program       = nv2a_vsh_program_memory();
    d->xf.program_start = nv2a_vsh_start_slot();
    d->xf.constants     = nv2a_vsh_constants();
    d->xf.program_writes_constants = nv2a_vsh_cxt_write();
    d->xf.constants_gen = nv2a_vsh_constant_generation();
    d->xf.constants_gen_ok = 1;
    d->xf.program_gen   = nv2a_vsh_program_generation() + 1u;
    d->xf.composite     = s_gpu.composite;
    c59 = d->xf.constants[59];
    d->xf.viewport_offset[0] = c59[0];
    d->xf.viewport_offset[1] = c59[1];
    d->xf.viewport_offset[2] = c59[2];
    d->xf.viewport_offset[3] = c59[3];
    d->xf.lighting      = mode == NV2A_GPU_XF_FIXED && s_reg[0x0314 / 4]
                       && s_gpu.attr[2].size;
    d->xf.flip_normals  = (uint32_t)ffp_flip_normals();

    if (gen != tex_gen) {
        for (m = s_tex_stale; m; m &= m - 1) {
            i = lowest_bit(m);
            gpu_texture((int)i, &d->tex[i]);
        }
        s_tex_stale = 0;
        tex_gen = gen;
    }
    d->textured = d->tex[0].valid
               && (mode == NV2A_GPU_XF_PROGRAM || d->attr[d->xf.texcoord_attr].data
                   || (mode == NV2A_GPU_XF_FIXED && texgen_stage0()));
    d->combiner        = &s_gpu.rc;
    d->combiner_active = (uint32_t)s_gpu.rc_seen;
    if (s_rs_stale) {
        current_render_state(&rs);
        s_rs_stale = 0;
    }
    d->state = &rs;
    d->regs  = s_reg;
    d->state_gen = gen + nv2a_vsh_generation();
    if (!d->state_gen)
        d->state_gen = 1;               /* 0 means unknown to a back end */
    d->regs_gen = gen;

    if (mode == NV2A_GPU_XF_PROGRAM) {
        s_gpu.batches_program++;
        s_gpu.verts_program += s_gpu.idx_count;
    } else if (mode == NV2A_GPU_XF_FIXED) {
        s_gpu.batches_ffp++;
    }
    if (d->tex[0].valid)
        note_texture_use();
    if (s_surf_stale) {
        gpu_current_surface(&surf);
        s_surf_stale = noted = 0;
    }
    s_gpu_backend->draw(&surf, d);
    if (!noted || s_gpu.drawn_stale) {
        note_drawn();
        noted = 1;
    }
}

static void raster_batch(void)
{
    uint32_t i;
    uint32_t before = s_gpu.tris_drawn;
    int textured = 0;

    if (s_gpu.idx_count < 3)
        return;
    if (!s_gpu.imm_drawing)             /* its layout was chosen for this back end */
        backend_take();
    if (s_gpu_backend && s_gpu_backend->draw) {   /* the GPU does the rest */
        if (packets_on())
            gpu_draw_kept();
        else
            gpu_draw_batch();
        return;
    }
    idx_widen();
    if (batch_uses_program() || batch_is_ffp()) {
        raster_batch_program();
        return;
    }
    if (!batch_is_screen_space()) {
        s_gpu.batches_untransformed++;
        return;
    }

    /* Count why, once per batch: the texture stage cannot change inside one. */
    {
        const VertexAttr *tc = texcoord_attr();

        if (!(tc->offset && tc->stride))
            s_gpu.batches_no_uv++;
        else if (!s_gpu.texs[0].valid)
            s_gpu.batches_no_tex++;
        else {
            s_gpu.batches_textured++;
            textured = 1;
            note_texture_use();
        }
    }

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < s_gpu.idx_count; i += 3)
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < s_gpu.idx_count; i++) {
            if ((i & 1) && strip_alt_winding())
                raster_indexed(s_gpu.idx[i+1], s_gpu.idx[i], s_gpu.idx[i+2],
                               vertex_color(s_gpu.idx[i]));
            else
                raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                               vertex_color(s_gpu.idx[i]));
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < s_gpu.idx_count; i++)
            raster_indexed(s_gpu.idx[0], s_gpu.idx[i], s_gpu.idx[i+1],
                           vertex_color(s_gpu.idx[0]));
        break;
    case NV_PRIM_QUADS:
        /* Independent quads, four vertices each. A batch of eight is two
         * quads, not one six-triangle fan around the first vertex; with
         * exactly four the two agreed, which is why sharing the fan arm
         * looked right. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 4) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+2], s_gpu.idx[i+3],
                           vertex_color(s_gpu.idx[i]));
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        /* Each vertex pair past the first closes another quad against the
         * pair before it. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 2) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+3],
                           vertex_color(s_gpu.idx[i]));
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+3], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
        }
        break;
    default:
        break;                             /* points and lines: not yet */
    }
    if (backend_draws())
        backend_flush(textured);

    if (s_gpu.tris_drawn && (s_gpu.tris_drawn % 500) == 0)
        fprintf(stderr, "  [GPU] %u triangles rasterised\n", s_gpu.tris_drawn);

    /* Capture the surface while the geometry is still on it.
     *
     * The periodic report dumps too, but a title clears every frame and draws
     * in only some of them, so a report almost always lands on a surface that
     * was wiped a moment ago -- which reads as "nothing was drawn" when the
     * triangles went down correctly just before it. A few frames that actually
     * contain geometry are worth more than any number of clears. */
    if (s_gpu.tris_drawn != before && s_drawn_dumps < FB_DUMP_AFTER_DRAW
        && !s_flip_dumping) {
        s_drawn_dumps++;
        dump_surface_bmp();
    }
}

/* What a batch actually contains. Before anything can be rasterised, the
 * question is what space attribute 0 arrives in: a title running a vertex
 * program hands over object-space positions that mean nothing without running
 * it, while pre-transformed screen-space coordinates can be drawn directly. */
/* RECOMP_FRAME_TRACE=<flag file>: once the file exists, log every batch of
 * the next whole frame (flip to flip) -- where it drew, with what texture,
 * blend and depth state, and how many pixels it actually wrote. "The frame
 * is black" has many causes and this is what tells them apart. */

static void frame_trace_flip(void)
{
    static const char *flag = (const char *)-1;
    if (flag == (const char *)-1)
        flag = getenv("RECOMP_FRAME_TRACE");
    if (!flag)
        return;
    if (s_ftrace == 3) {
        /* Deleting the flag file re-arms the trace for the next time it
         * appears, so one run can trace several moments. */
        FILE *f = fopen(flag, "rb");
        if (f)
            fclose(f);
        else
            s_ftrace = 0;
        return;
    }
    if (s_ftrace == 2) {
        s_ftrace = 3;
        fprintf(stderr, "[FTRACE] end of frame\n");
        return;
    }
    if (s_ftrace == 0) {
        FILE *f = fopen(flag, "rb");
        if (!f)
            return;
        fclose(f);
        s_ftrace = 2;
        fprintf(stderr, "[FTRACE] frame begins (flip %u)\n", s_gpu.flips);
    }
}

/* Milliseconds the GPU thread spent walking and executing pushbuffer
 * segments (the ack thread adds them up): what a back end's statistics
 * compare with the flip interval to tell work from waiting. */
double g_nv2a_pb_busy_ms;

/* Read once: asked for every method and every draw, and a getenv searches the
 * whole environment. */
static int exec_verbose(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("RECOMP_PB_EXEC_VERBOSE") != NULL;
    return on;
}

static void draw_primitive(void)
{
    float v[4];
    uint32_t i;

    if (!s_gpu.prim || !s_gpu.idx_count)
        return;
    s_gpu.draws++;
    /* A progress line, under RECOMP_PB_EXEC_VERBOSE only: at the default it
     * was five lines a frame, and the unbuffered stderr writes took a fifth
     * of the executor thread at 150 frames a second. */
    if (exec_verbose() && (s_gpu.draws % 200) == 0)
        fprintf(stderr, "  [GPU] draw #%u\n", s_gpu.draws);
    s_gpu.verts += s_gpu.idx_count;
    if (exec_verbose())                 /* it prints them */
        idx_widen();

    /* How many batches carry coordinates at all, and what range they span.
     * A pipeline that decodes perfectly and draws nothing is indistinguishable
     * from one that never ran, unless the vertices themselves are measured.
     * With the packet path one draw in 64: nothing else reads the vertices
     * here, and they are a cache miss a draw. */
    if (!packets_on() || (s_gpu.draws & 63) == 1) {
        float p[4];
        s_gpu.looked++;
        if (fetch_attr(&s_gpu.attr[0], s_idx_narrow ? s_idx16_at[0] : s_gpu.idx[0], p)) {
            if (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f) {
                s_gpu.nonzero_draws++;
                if (p[0] < s_gpu.min_x) s_gpu.min_x = p[0];
                if (p[0] > s_gpu.max_x) s_gpu.max_x = p[0];
                if (p[1] < s_gpu.min_y) s_gpu.min_y = p[1];
                if (p[1] > s_gpu.max_y) s_gpu.max_y = p[1];
            }
        }
    }

    {
        uint32_t t0 = s_gpu.tris_drawn;
        uint64_t p0 = s_gpu.pixels;
        raster_batch();
        if (s_ftrace == 2) {
            fprintf(stderr, "[FTRACE] %s prim %u n %u surf %08X %ux%u+%u+%u"
                    " pitch %u | tex %s %08X %ux%u fmt %02X | blend %u %X/%X"
                    " eq %X | z test %u func %X mask %u | tris %u px %llu\n",
                    (s_gpu.xf_mode & 3) == 2 ? "PRG" : "FIX", s_gpu.prim,
                    s_gpu.idx_count, s_gpu.color_offset, s_gpu.clip_w,
                    s_gpu.clip_h, s_gpu.clip_x, s_gpu.clip_y, s_gpu.pitch,
                    s_gpu.texs[0].valid ? "on" : "off", s_gpu.texs[0].offset,
                    s_gpu.texs[0].width, s_gpu.texs[0].height, s_gpu.texs[0].color,
                    s_gpu.blend_enable, s_gpu.blend_sfactor,
                    s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask,
                    s_gpu.tris_drawn - t0,
                    (unsigned long long)(s_gpu.pixels - p0));
            if ((s_gpu.xf_mode & 3) == 2 && s_xf)
                fprintf(stderr, "[FTRACE]     v0 %g %g %g %g  v1 %g %g  v2 %g %g%c",
                        s_xf[0].pos[0], s_xf[0].pos[1], s_xf[0].pos[2],
                        s_xf[0].pos[3], s_xf[1].pos[0], s_xf[1].pos[1],
                        s_xf[2].pos[0], s_xf[2].pos[1], 10);
            if (s_gpu.rc_seen) {
                int st;
                fprintf(stderr, "[FTRACE]     rc stages %u ctl %08X prog %05X fin %08X %08X",
                        s_gpu.rc.control & 0xFF, s_gpu.rc.control,
                        s_gpu.rc.stage_program, s_gpu.rc.final0, s_gpu.rc.final1);
                for (st = 0; st < 4; st++)
                    if ((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)
                        fprintf(stderr, " | t%d %08X %ux%u fmt %02X%s", st,
                                s_gpu.texs[st].offset, s_gpu.texs[st].width,
                                s_gpu.texs[st].height, s_gpu.texs[st].color,
                                s_gpu.texs[st].valid ? "" : " (invalid)");
                fputc(10, stderr);
                for (st = 0; st < (int)(s_gpu.rc.control & 0xFF) && st < 8; st++)
                    fprintf(stderr, "[FTRACE]       s%d icw %08X %08X ocw %08X %08X c %08X %08X%c",
                            st, s_gpu.rc.color_icw[st], s_gpu.rc.alpha_icw[st],
                            s_gpu.rc.color_ocw[st], s_gpu.rc.alpha_ocw[st],
                            s_gpu.rc.factor0[st], s_gpu.rc.factor1[st], 10);
            }
            if ((s_gpu.xf_mode & 3) == 2) {
                uint32_t r;
                for (r = 112; r < 116; r++) {
                    const float *c = nv2a_vsh_constant(r);
                    fprintf(stderr, "[FTRACE]     c[%u] %g %g %g %g%c", r,
                            c[0], c[1], c[2], c[3], 10);
                }
            }
        }
    }

    if (exec_verbose()) {
        static int shown;
        if (shown++ < 6) {
            fprintf(stderr, "  [GPU] prim %u, %u indices, pos attr:"
                            " off 0x%08X type %u size %u stride %u\n",
                    s_gpu.prim, s_gpu.idx_count, s_gpu.attr[0].offset,
                    s_gpu.attr[0].type, s_gpu.attr[0].size, s_gpu.attr[0].stride);
            /* The texture stage, for either kind of batch. This used to print
             * only for inline batches, which meant a title drawing through
             * vertex arrays -- Half-Life 2's menu, for one -- showed no
             * texture state at all, and the reason a quad sampled flat was
             * invisible. */
            fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                            " colour 0x%02X swizzled %d valid %d\n",
                    s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                    s_gpu.texs[0].pitch, s_gpu.texs[0].color,
                    d3d8_format_is_swizzled(s_gpu.texs[0].color), s_gpu.texs[0].valid);
            {
                uint32_t k;
                for (k = 0; k < s_gpu.idx_count && k < 3; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
            }
            /* An inline batch has no guest buffer to go and look at -- the
             * vertices are the payload -- so print the payload too. */
            if (s_gpu.inline_active) {
                uint32_t k;
                fprintf(stderr, "  [GPU]   inline %u dwords:", s_gpu.inline_count);
                for (k = 0; k < s_gpu.inline_count && k < 16; k++)
                    fprintf(stderr, " %08X", s_gpu.inline_buf[k]);
                fprintf(stderr, "\n");
                for (k = 0; k < s_gpu.idx_count && k < 4; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
                fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                                " colour 0x%02X valid %d\n",
                        s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                        s_gpu.texs[0].pitch, s_gpu.texs[0].color, s_gpu.texs[0].valid);
            }
            {
                /* Every attribute the batch has, not just position. If the
                 * other streams carry data and position does not, the problem
                 * is one buffer rather than the whole vertex path. */
                uint32_t a, k;
                for (a = 0; a < NV_VERTEX_ATTRS; a++) {
                    const VertexAttr *at = &s_gpu.attr[a];
                    uint32_t nz = 0;
                    if (!at->offset || !at->size)
                        continue;
                    for (k = 0; k < 64; k++)
                        if (pb_host(at->offset + k)[0]) nz++;
                    fprintf(stderr, "  [GPU]   attr%-2u off 0x%08X type %u"
                                    " size %u stride %-3u  %u/64 bytes set\n",
                            a, at->offset, at->type, at->size, at->stride, nz);
                }
            }
            {
                /* Raw bytes at the array, in case the values read as zero:
                 * that looks the same whether the offset is wrong or the
                 * buffer genuinely has not been filled yet. */
                uint32_t k;
                fprintf(stderr, "  [GPU]   bytes @0x%08X:", s_gpu.attr[0].offset);
                for (k = 0; k < 32; k++)
                    fprintf(stderr, " %02X", pb_host(s_gpu.attr[0].offset + k)[0]);
                fprintf(stderr, "\n");
                fprintf(stderr, "  [GPU]   indices:");
                for (k = 0; k < s_gpu.idx_count && k < 8; k++)
                    fprintf(stderr, " %u", s_gpu.idx[k]);
                fprintf(stderr, "\n");
            }
            for (i = 0; i < s_gpu.idx_count && i < 3; i++) {
                if (fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], v))
                    fprintf(stderr, "  [GPU]   v[%u] = %.3f %.3f %.3f %.3f\n",
                            s_gpu.idx[i], v[0], v[1], v[2], v[3]);
            }
        }
    }
}

/* Draw the vertices the title wrote straight into the pushbuffer.
 *
 * INLINE_ARRAY carries no offsets and no indices: the dwords between BEGIN and
 * END *are* the vertex buffer, packed in attribute order using the same
 * SET_VERTEX_DATA_ARRAY_FORMAT registers an ordinary array would use. So the
 * whole batch is describable as a vertex array whose base happens to be that
 * payload, which means synthesising the layout and handing it to the existing
 * path -- rather than a second copy of the topology and rasterisation code.
 *
 * The title's own attribute table is saved and put back: these offsets and
 * strides are ours, and it has not stopped using its.
 *
 * Each attribute takes the bytes its format stores (nv2a_gpu_attr_bytes:
 * shorts are 2 bytes a component, so a short2 texture coordinate is one
 * dword) padded to a whole dword. Counting 4 bytes per short component gave
 * a vertex 4 bytes too long, and every vertex after the first was read from
 * the wrong place: Forza's tyre smoke (float3 position, D3DCOLOR, short2
 * texture coordinate) came out as screen-wide streaks.
 */
static void draw_inline_array(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t off = 0, a, i, vsize, count;

    memcpy(saved, s_gpu.attr, sizeof saved);

    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        uint32_t bytes;
        if (!s_gpu.attr[a].size)
            continue;
        bytes = attr_elem_bytes(&s_gpu.attr[a]);
        s_gpu.attr[a].offset = off;
        off += (bytes + 3u) & ~3u;
    }
    vsize = off;
    if (!vsize)
        goto out;

    count = (s_gpu.inline_count * 4) / vsize;
    if (count < 3 || count > NV_MAX_INDICES)
        goto out;
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].size)
            s_gpu.attr[a].stride = vsize;

    for (i = 0; i < count; i++)
        s_gpu.idx[i] = i;
    s_gpu.idx_count = s_gpu.idx_known = count;
    s_idx_narrow = 0;
    s_gpu.idx_lo = 0;
    s_gpu.idx_hi = count - 1;

    s_attr_stale = 0xFFFF;
    s_gpu.inline_active = 1;
    draw_primitive();
    s_gpu.inline_active = 0;

out:
    memcpy(s_gpu.attr, saved, sizeof saved);
    s_attr_stale = 0xFFFF;
    s_gpu.idx_count = 0;
}

/* Draw the vertices SET_VERTEX3F/4F completed.
 *
 * Same trick as draw_inline_array: rather than a second copy of the topology
 * and rasterisation code, describe what was accumulated as an ordinary vertex
 * array and hand it to the existing path. The layout is ours and fixed, so
 * the attribute table is written out here rather than derived from the
 * title's format registers.
 *
 * The title's own table is saved and put back -- it has not stopped using it.
 *
 * ponytail: position, diffuse and texcoord0 only. That is what a 2D quad
 * carries and what this rasteriser samples; a second texcoord set or a normal
 * would need the D3D11 translator, not more slots here.
 */
static void draw_immediate(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t i, at;

    if (s_gpu.imm_count < 3)
        return;

    memcpy(saved, s_gpu.attr, sizeof saved);
    memset(s_gpu.attr, 0, sizeof s_gpu.attr);
    /* Offsets are byte offsets into inline_buf here, not guest addresses --
     * fetch_attr reads them that way while inline_active is set, which is
     * also why 0 is a legal offset for position. Every attribute a vertex
     * carries is a float4, in attribute order; the others have no size, so
     * the back end takes their current value, which no vertex of the batch
     * changed. */
    for (i = 0, at = 0; i < NV_VERTEX_ATTRS; i++) {
        if (!(s_gpu.imm_lay >> i & 1))
            continue;
        s_gpu.attr[i].type = 2;
        s_gpu.attr[i].size = 4;
        s_gpu.attr[i].offset = at;
        s_gpu.attr[i].stride = s_gpu.imm_stride * 4;
        at += 16;
    }

    for (i = 0; i < s_gpu.imm_count && i < NV_MAX_INDICES; i++)
        s_gpu.idx[i] = i;
    s_gpu.idx_count = s_gpu.idx_known = i;
    s_idx_narrow = 0;
    s_gpu.idx_lo = 0;
    s_gpu.idx_hi = i - 1;
    s_attr_stale = 0xFFFF;

    /* fetch_attr bounds-checks against inline_count dwords. */
    s_gpu.inline_count = s_gpu.imm_count * s_gpu.imm_stride;
    s_gpu.inline_active = 1;
    s_gpu.imm_drawing = 1;
    draw_primitive();
    s_gpu.imm_drawing = 0;
    s_gpu.inline_active = 0;

    memcpy(s_gpu.attr, saved, sizeof saved);
    s_attr_stale = 0xFFFF;
    s_gpu.idx_count = 0;
    s_gpu.inline_count = 0;
}

/* The attributes each vertex carries from now on. */
static void imm_layout(uint16_t lay)
{
    uint32_t i, n = 0;

    for (i = 0; i < NV_VERTEX_ATTRS; i++)
        if (lay >> i & 1)
            s_gpu.imm_list[n++] = (uint8_t)i;
    s_gpu.imm_lay = lay;
    s_gpu.imm_stride = 4u * n;
}

/* RECOMP_PB_IMM_COMPACT=0: every immediate vertex carries all 16 attributes. */
static int imm_compact(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PB_IMM_COMPACT");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* A vertex is complete: append its attributes in the layout draw_immediate
 * describes. A GPU back end gets those written since BEGIN when the first
 * vertex came, and IMM_ALWAYS; the rest are one value for the batch. Any
 * other back end reads all 16. */
static void imm_emit_vertex(void)
{
    uint32_t at, i, n;
    uint32_t *out;

    if (!s_gpu.prim)
        return;
    if (!s_gpu.imm_count)
        imm_layout(s_gpu_backend && s_ftrace != 2 && imm_compact()
                   ? (uint16_t)(s_gpu.imm_used | IMM_ALWAYS) : 0xFFFFu);
    at = s_gpu.imm_count * s_gpu.imm_stride;
    if (at + s_gpu.imm_stride > NV_MAX_INLINE)
        return;
    out = &s_gpu.inline_buf[at];
    if (s_gpu.imm_lay == 0xFFFFu) {
        memcpy(out, s_gpu.imm_attr, sizeof s_gpu.imm_attr);
    } else {
        for (i = 0, n = s_gpu.imm_stride / 4; i < n; i++, out += 4)
            memcpy(out, s_gpu.imm_attr[s_gpu.imm_list[i]], 16);
    }
    s_gpu.imm_count++;
}

/* Attribute `attr` is about to be written. One the vertices so far do not
 * carry had one value for all of them, which they now get. Rare: a title
 * sets each vertex's attributes alike. */
static void imm_widen(uint32_t attr)
{
    uint16_t lay = (uint16_t)(s_gpu.imm_lay | 1u << attr);
    uint32_t stride = s_gpu.imm_stride + 4, n = s_gpu.imm_count, v, i, from, to;

    if (n * stride > NV_MAX_INLINE)             /* the last ones go */
        n = NV_MAX_INLINE / stride;
    for (v = n; v-- > 0;) {                     /* in place, from the last */
        from = v * s_gpu.imm_stride + s_gpu.imm_stride;
        to = v * stride + stride;
        for (i = NV_VERTEX_ATTRS; i-- > 0;) {
            if (!(lay >> i & 1))
                continue;
            to -= 4;
            if (i == attr) {
                memcpy(&s_gpu.inline_buf[to], s_gpu.imm_attr[i], 16);
            } else {
                from -= 4;
                memmove(&s_gpu.inline_buf[to], &s_gpu.inline_buf[from], 16);
            }
        }
    }
    s_gpu.imm_count = n;
    imm_layout(lay);
}

/* Before attribute `attr`'s value changes. */
static inline void imm_written(uint32_t attr)
{
    if (s_gpu.imm_count && !(s_gpu.imm_lay >> attr & 1))
        imm_widen(attr);
    s_gpu.imm_used |= (uint16_t)(1u << attr);
    s_attr_value |= 1u << attr;
}

/* The immediate-mode writes. Returns 1 if `method` was one of them.
 *
 * Split out because it is a range test against five separate bases, and that
 * reads better than five more cases in an already long switch.
 */
/* The immediate-mode attribute methods (xemu pgraph.c SET_VERTEX_DATA*).
 * Each sets an attribute's current value; completing attribute 0 -- the
 * position -- emits a vertex carrying every attribute as it stands. This used
 * to keep position, diffuse and texcoord 0 only, which dropped any quad with
 * a second texture coordinate: Burnout 3 composites its whole 3D scene into
 * the frame with exactly such a quad, and the frame never got the scene. */
static int imm_vertex_method(uint32_t method, uint32_t param)
{
    union { uint32_t u; float f; } v;
    uint32_t attr, c;
    float *a;
    v.u = param;

    if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16) {
        c = (method - NV097_SET_VERTEX4F) / 4;
        imm_written(0);
        s_gpu.imm_attr[0][c] = v.f;
        if (c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12) {
        c = (method - NV097_SET_VERTEX3F) / 4;
        imm_written(0);
        s_gpu.imm_attr[0][c] = v.f;
        if (c == 2) {
            s_gpu.imm_attr[0][3] = 1.0f;
            imm_emit_vertex();
        }
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA2F_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA2F_M) % 8) / 4;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        a[c] = v.f;
        if (c == 1) {
            a[2] = 0.0f; a[3] = 1.0f;
        }
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        attr = (method - NV097_SET_VERTEX_DATA4F_M) / 16;
        c = ((method - NV097_SET_VERTEX_DATA4F_M) % 16) / 4;
        imm_written(attr);
        s_gpu.imm_attr[attr][c] = v.f;
        if (attr == 0 && c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2S
            && method < NV097_SET_VERTEX_DATA2S + NV_VERTEX_ATTRS * 4) {
        attr = (method - NV097_SET_VERTEX_DATA2S) / 4;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(param & 0xFFFF);
        a[1] = (float)(int16_t)(param >> 16);
        a[2] = 0.0f; a[3] = 1.0f;
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4UB
            && method < NV097_SET_VERTEX_DATA4UB + NV_VERTEX_ATTRS * 4) {
        /* Bytes in register order, x from the low byte (xemu). */
        attr = (method - NV097_SET_VERTEX_DATA4UB) / 4;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        a[0] = (float)( param        & 0xFF) / 255.0f;
        a[1] = (float)((param >>  8) & 0xFF) / 255.0f;
        a[2] = (float)((param >> 16) & 0xFF) / 255.0f;
        a[3] = (float)( param >> 24        ) / 255.0f;
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4S_M
            && method < NV097_SET_VERTEX_DATA4S_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA4S_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA4S_M) % 8) / 4;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        a[c * 2]     = (float)(int16_t)(param & 0xFFFF);
        a[c * 2 + 1] = (float)(int16_t)(param >> 16);
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    return 0;
}

/* A packet that is one whole attribute of two words or more, from its first
 * component: decided once, then as imm_vertex_method does its words one by
 * one. Returns 0 for any other packet, which is left to that. */
static int imm_whole(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t attr = 0, off;
    float *a;

    if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        off = method - NV097_SET_VERTEX_DATA4F_M;
        if (n != 4 || (off & 15u))
            return 0;
        attr = off >> 4;
        imm_written(attr);
        memcpy(s_gpu.imm_attr[attr], p, 16);
    } else if (method >= NV097_SET_VERTEX_DATA4S_M
            && method < NV097_SET_VERTEX_DATA4S_M + NV_VERTEX_ATTRS * 8) {
        off = method - NV097_SET_VERTEX_DATA4S_M;
        if (n != 2 || (off & 7u))
            return 0;
        attr = off >> 3;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(p[0] & 0xFFFF);
        a[1] = (float)(int16_t)(p[0] >> 16);
        a[2] = (float)(int16_t)(p[1] & 0xFFFF);
        a[3] = (float)(int16_t)(p[1] >> 16);
    } else if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        off = method - NV097_SET_VERTEX_DATA2F_M;
        if (n != 2 || (off & 7u))
            return 0;
        attr = off >> 3;
        imm_written(attr);
        a = s_gpu.imm_attr[attr];
        memcpy(a, p, 8);
        a[2] = 0.0f; a[3] = 1.0f;
    } else if (method == NV097_SET_VERTEX4F && n == 4) {
        imm_written(0);
        memcpy(s_gpu.imm_attr[0], p, 16);
    } else if (method == NV097_SET_VERTEX3F && n == 3) {
        imm_written(0);
        memcpy(s_gpu.imm_attr[0], p, 12);
        s_gpu.imm_attr[0][3] = 1.0f;
    } else {
        return 0;
    }
    for (off = 0; off < n; off++) {
        uint32_t k = method / 4 + off;
        if (s_reg[k] != p[off]) {
            s_reg[k] = p[off];
            reg_changed(k);
            s_reg_gen++;
        }
    }
    if (attr == 0)
        imm_emit_vertex();
    return 1;
}

/* The texture stage registers, all four stages. Stage i's registers are
 * 0x1B00 + 0x40*i onwards; only stage 0 used to be decoded, which was
 * enough for menus drawn one texture at a time and not for a 3D frame that
 * composites its scene through a second stage. */
static void tex_stage_method(uint32_t method, uint32_t param)
{
    uint32_t stage = (method - NV_TEX_FIRST) / 0x40;
    uint32_t reg = NV_TEX_FIRST + ((method - NV_TEX_FIRST) & 0x3F);
    Texture *t = &s_gpu.texs[stage];

    s_tex_stale |= 1u << stage;
    /* These two set the same size: after one, the other is not what counts. */
    if (reg == NV097_SET_TEXTURE_FORMAT)
        s_mark[(method + NV097_SET_TEXTURE_IMAGE_RECT - NV097_SET_TEXTURE_FORMAT) / 4] &= (uint8_t)~RM_DECODED;
    else if (reg == NV097_SET_TEXTURE_IMAGE_RECT)
        s_mark[(method - NV097_SET_TEXTURE_IMAGE_RECT + NV097_SET_TEXTURE_FORMAT) / 4] &= (uint8_t)~RM_DECODED;
    switch (reg) {
    case NV097_SET_TEXTURE_OFFSET:
        /* A DMA-object offset like a surface's: physical, reached through
         * the contiguous window when it names contiguous memory. */
        t->offset = dma_resolve(param);
        break;
    case NV097_SET_TEXTURE_FORMAT:
        t->color = (param >> 8) & 0xFF;
        t->cube = (param >> 2) & 1;
        t->border_color = (param >> 3) & 1;    /* BORDER_SOURCE: colour */
        t->levels = (param >> 16) & 0xF;
        /* A swizzled texture carries its own dimensions here, as log2 in
         * BASE_SIZE_U/V. It has to: IMAGE_RECT describes a linear image, and
         * a title that only uses swizzled textures never sends one. */
        if (tex_size_from_format(t->color)) {
            t->width  = 1u << ((param >> 20) & 0xF);
            t->height = 1u << ((param >> 24) & 0xF);
        }
        /* DIMENSIONALITY (bits 4-7) 3 is a volume, BASE_SIZE_P slices deep.
         * Read as 2D, a volume's slices show through each other in stripes. */
        t->depth = ((param >> 4) & 0xF) == 3 ? 1u << ((param >> 28) & 0xF) : 1u;
        break;
    case NV097_SET_TEXTURE_PALETTE:
        /* The low six bits carry the DMA context and the entry count. */
        t->palette = dma_resolve(param & ~0x3Fu);
        break;
    case NV097_SET_TEXTURE_ADDRESS:
        /* Four bits per axis: 1 wrap, 2 mirror, 3 clamp-to-edge, 4 border
         * (the border colour when FORMAT selects it, else clamped). */
        t->addr_u =  param        & 0xF;
        t->addr_v = (param >>  8) & 0xF;
        break;
    case NV097_SET_TEXTURE_CONTROL1:
        t->pitch = param >> 16;          /* linear formats only */
        break;
    case NV097_SET_TEXTURE_IMAGE_RECT:
        t->width  = param >> 16;
        t->height = param & 0xFFFF;
        break;
    case 0x1B14:                                  /* SET_TEXTURE_FILTER */
        t->filter = param;
        break;
    case 0x1B24:                                  /* SET_TEXTURE_BORDER_COLOR */
        t->border = param;
        break;
    default:
        break;
    }
    tex_update_valid(t);
    if (stage == 0)
        record_tex_reg(method, param);
}

/* The flip hold (nv2a_flip_hold.h). The executor arms it at FLIP_STALL; the
 * ack loop in xbox_memory_layout.c polls it each pass and, while it holds,
 * walks nothing, leaves DMA_GET behind PUT and the PFB flush unacknowledged.
 * Both run on the ack thread, so the state needs no lock. */
static XboxFlipHold s_flip_hold;
static uint32_t s_vbl_count;        /* the vblank count last seen to move */
static uint64_t s_vbl_moved_ns;
/* The vblank count when the walk that reaches a FLIP_STALL began, which is
 * close to when the title submitted the segment holding its Swap. Sampled
 * at the FLIP_STALL instead, the segment's own draw time (several ms) moved
 * a frame the title swapped just before a vblank past it; the title's next
 * frame then counted as a second flip in the same vblank and was held for
 * most of a frame. */
static uint32_t s_walk_vbl;

void nv2a_pb_exec_walk_begin(void)
{
    s_walk_vbl = xbox_VblankCount();
}

/* Flips the title has made: its own frame count, which a pad movie
 * (usb_gamepad.c) is keyed by. Read without a lock from another thread; a
 * stale read is a frame late, which the movie tolerates anyway. */
uint32_t nv2a_pb_exec_flip_count(void)
{
    return *(volatile uint32_t *)&s_gpu.flips;
}

/* RECOMP_FLIP_PACING: unset or 0 off (flips complete at once and frame
 * counters are bumped on every flip, as before), edge (D3D's rule: a late
 * frame waits for the next vblank), anything else on. Opt-in: it holds the
 * title's GPU on the guest vblank clock, which only runs under RECOMP_VBLANK,
 * and a held flip is a stall a title's own pacing has never seen here.
 * The first caller can be the timer thread, a KeSetTimer caller (through
 * the vblank mode) or the ack thread. Two first callers read the same
 * variable and store the same values, the edge flag before the mode, so the
 * race costs at most a second log line. No Interlocked: tests link the
 * executor without the platform layer (tests/nv2a_ffp_backend). */
static volatile int s_pacing = -1;

static int flip_pacing_asked(void)
{
    const char *e = getenv("RECOMP_FLIP_PACING");
    return (!e || !*e || !strcmp(e, "0")) ? 0 : !strcmp(e, "edge") ? 2 : 1;
}

int nv2a_pb_exec_flip_pacing(void)
{
    if (s_pacing < 0) {
        const char *e = getenv("RECOMP_FLIP_PACING");
        int m = flip_pacing_asked();
        s_flip_hold.edge = m == 2;
        s_pacing = m;
        if (e)
            fprintf(stderr, "  [GPU] flip pacing %s (RECOMP_FLIP_PACING=%s)\n",
                    m == 0 ? "off" : m == 2 ? "edge" : "on", e);
    }
    return s_pacing;
}

/* RECOMP_PB_UPLOAD_RUN=0: program and constant words one at a time
 * (nv2a_pb_exec_fast_run). -1: not read yet. */
static int s_upload_run = -1;

/* The settings menu set the environment again (recomp_settings.h). Told by
 * the ack loop, on the executor's thread; what cannot change in the middle of
 * a frame waits for the next FLIP_STALL. */
static int s_settings_new;

void nv2a_pb_exec_settings_changed(void)
{
    s_settings_new = 1;
}

static void settings_at_flip(void)
{
    const int was = nv2a_pb_exec_flip_pacing(), m = flip_pacing_asked();

    s_upload_run = -1;
    if (m == was)
        return;
    if (m && !was) {
        /* The hold needs the vblanks' 60 Hz schedule, chosen once at the
         * start (kernel_vblank_mode): the older tick runs at about 50. */
        const char *v = getenv("RECOMP_VBLANK");
        if (v && *v && strcmp(v, "0") && strcmp(v, "paced")) {
            fprintf(stderr, "  [GPU] flip pacing stays off until the next start:"
                            " the vblanks run without the 60 Hz schedule\n");
            return;
        }
        s_flip_hold.have_last = 0;      /* measured from the next flip on */
        s_flip_hold.have_swap = 0;
    }
    s_flip_hold.edge = m == 2;
    s_pacing = m;
    fprintf(stderr, "  [GPU] flip pacing %s by the settings menu\n", m == 0 ? "off" : m == 2 ? "edge" : "on");
}

/* The guest vblank count, and whether it is a running clock: vblanks are on
 * and the count moved within XBOX_FLIP_CLOCK_STALE_NS. Without it a hold
 * would only ever end on its timeout. */
static uint32_t flip_clock(uint64_t now_ns, int *ok)
{
    uint32_t c = xbox_VblankCount();
    if (c != s_vbl_count) {
        s_vbl_count = c;
        s_vbl_moved_ns = now_ns;
    }
    *ok = s_vbl_moved_ns && now_ns - s_vbl_moved_ns < XBOX_FLIP_CLOCK_STALE_NS;
    return c;
}

/* Once per pass of the ack loop: 1 while a flip is held. */
int nv2a_pb_exec_flip_poll(void)
{
    uint64_t now;
    uint32_t c;
    int ok;

    if (!s_flip_hold.held)
        return 0;
    now = xbox_HostNowNs();
    c = flip_clock(now, &ok);
    return xbox_FlipHoldPoll(&s_flip_hold, c, now, ok);
}

/* The hold's line in the periodic [GPU] report, then reset. */
static void flip_hold_report(void)
{
    XboxFlipHold *h = &s_flip_hold;
    if (nv2a_pb_exec_flip_pacing() == 0)
        return;
    fprintf(stderr, "[GPU] flip hold: holds %u held_ms %.1f hold_timeouts %u"
            " clock_stops %u iv0 %u iv1 %u iv2 %u iv3 %u nonop %u"
            " counters_owned %u\n", h->holds, h->held_ns / 1e6, h->timeouts,
            h->clock_stops, h->iv[0], h->iv[1], h->iv[2], h->iv[3], h->nonop,
            xbox_Nv2aFrameCountersOwned());
    h->holds = h->timeouts = h->clock_stops = h->nonop = 0;
    h->iv[0] = h->iv[1] = h->iv[2] = h->iv[3] = 0;
    h->held_ns = 0;
}

static int s_exec_inited;
static void append_list(uint32_t name);

/* SET_TRANSFORM_CONSTANT(i), 0x0B80..0x0BFC on the 3D subchannel, without
 * the general dispatch. A title that skins or animates on the GPU uploads
 * these by the hundred thousand a frame -- most of its pushbuffer words --
 * and each one went through every early check in nv2a_pb_exec_method and the
 * whole range ladder of its default case before reaching the constant store.
 * The dispatcher does exactly three things with such a word: its one-time
 * setup, the register file, and nv2a_vsh_constant_word. This does the last
 * two, and leaves the word to the dispatcher (returns 0) until the setup has
 * run. RECOMP_PB_CONST_FAST=0 sends every word through the dispatcher. */
static int constant_fast_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PB_CONST_FAST");
        on = !(e && e[0] == '0');
    }
    return on && s_exec_inited;
}

int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param)
{
    if (!constant_fast_enabled())
        return 0;
    if (s_reg[(method & 0x1FFCu) / 4] != param) {
        s_reg[(method & 0x1FFCu) / 4] = param;
        reg_changed((method & 0x1FFCu) / 4);
        s_reg_gen++;
    }
    nv2a_vsh_constant_word(param);
    return 1;
}

/* A run of one method's words, without the general dispatch: the indices and
 * inline vertices of a draw, most of what a title sends. The same is done with
 * each of them as below. 0: not such a method, nothing done. */
int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t i;
    static int bulk = -1;

    if (!s_exec_inited || !n || s_capture
            || (method != NV097_ARRAY_ELEMENT16 && method != 0x1808
                && method != NV097_INLINE_ARRAY))
        return 0;
    s_reg[method / 4] = p[n - 1];
    if (!s_gpu.prim)
        return 1;
    idx_widen();
    if (bulk < 0) {
        const char *e = getenv("RECOMP_PB_BULK_COPY");
        bulk = !(e && e[0] == '0');
    }
    if (bulk) {
        uint32_t room, *dst;
        if (method == NV097_ARRAY_ELEMENT16) {
            room = (NV_MAX_INDICES - s_gpu.idx_count) / 2;
            if (n > room) n = room;
            dst = s_gpu.idx + s_gpu.idx_count;
            for (i = 0; i < n; i++) {
                uint32_t pair = p[i];
                dst[i * 2] = pair & 0xFFFFu;
                dst[i * 2 + 1] = pair >> 16;
            }
            s_gpu.idx_count += n * 2;
        } else if (method == 0x1808) {
            room = NV_MAX_INDICES - s_gpu.idx_count;
            if (n > room) n = room;
            memcpy(s_gpu.idx + s_gpu.idx_count, p, (size_t)n * sizeof *p);
            s_gpu.idx_count += n;
        } else {
            room = NV_MAX_INLINE - s_gpu.inline_count;
            if (n > room) n = room;
            memcpy(s_gpu.inline_buf + s_gpu.inline_count, p, (size_t)n * sizeof *p);
            s_gpu.inline_count += n;
        }
        return 1;
    }
    switch (method) {
    case NV097_ARRAY_ELEMENT16:
        for (i = 0; i < n && s_gpu.idx_count + 2 <= NV_MAX_INDICES; i++) {
            s_gpu.idx[s_gpu.idx_count++] = p[i] & 0xFFFF;
            s_gpu.idx[s_gpu.idx_count++] = p[i] >> 16;
        }
        break;
    case 0x1808:                            /* ARRAY_ELEMENT32 */
        for (i = 0; i < n && s_gpu.idx_count < NV_MAX_INDICES; i++)
            s_gpu.idx[s_gpu.idx_count++] = p[i];
        break;
    default:
        for (i = 0; i < n && s_gpu.inline_count < NV_MAX_INLINE; i++)
            s_gpu.inline_buf[s_gpu.inline_count++] = p[i];
        break;
    }
    return 1;
}

/* Method words with no case of their own in nv2a_pb_exec_method, the bulk
 * of the words that are not indices: vertex-program words (0x0B00-0x0B7C),
 * immediate vertex data (0x1500-0x16FC, 0x1880-0x1AFC), the register
 * combiners' per-stage words (0x0260, 0x0A60-0x0ADC, 0x1E40) and the vertex
 * array offsets and formats (0x1720-0x179C); with the constants about 75 000
 * a frame in a busy race. Each went through every early check of the
 * dispatcher and the range ladder of its default case. This does what that
 * default case does: the register store with its change marking (and, for
 * a state method, the draw-state mark), then the handler. Back to the
 * dispatcher (0) before its one-time setup, while a frame trace prints every
 * method, and with the same-value statistics on. RECOMP_PB_METHOD_FAST=0
 * sends every word through the dispatcher; =1 leaves the combiner and
 * vertex array words to it. */
enum { FW_NONE, FW_CONST, FW_PROG, FW_IMM, FW_RC, FW_AOFF, FW_AFMT };
static uint8_t s_fw_class[0x2000 / 4];
static int s_fw_on = -1;

static void fw_init(void)
{
    const char *e = getenv("RECOMP_PB_METHOD_FAST");
    uint32_t m;
    for (m = 0; m < 0x2000; m += 4) {
        uint8_t c = FW_NONE;
        if (m >= 0x0B80 && m < 0x0C00) c = FW_CONST;
        else if (m >= 0x0B00 && m < 0x0B80) c = FW_PROG;
        else if ((m >= 0x1500 && m < 0x1700) || (m >= 0x1880 && m < 0x1B00)) c = FW_IMM;
        else if ((m >= 0x0260 && m < 0x0280) || (m >= 0x0A60 && m < 0x0AE0)
                 || (m >= 0x1E40 && m < 0x1E60)) c = FW_RC;
        else if (m >= NV097_SET_VERTEX_DATA_ARRAY_OFFSET
                 && m < NV097_SET_VERTEX_DATA_ARRAY_OFFSET + NV_VERTEX_ATTRS * 4) c = FW_AOFF;
        else if (m >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT
                 && m < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + NV_VERTEX_ATTRS * 4) c = FW_AFMT;
        if (e && e[0] == '1' && c >= FW_RC)     /* =1: program and immediate data only */
            c = FW_NONE;
        s_fw_class[m / 4] = c;
    }
    s_fw_on = !(e && e[0] == '0');
}

extern int g_nv2a_pb_same_stats;
static inline void fw_apply(uint32_t method, uint32_t k, uint32_t c, uint32_t param)
{
    if (s_reg[k] != param) {
        if (c == FW_RC || c == FW_AFMT)        /* state_method() of these */
            state_dirty(k);
        s_reg[k] = param;
        reg_changed(k);
        s_reg_gen++;
    }
    switch (c) {
    case FW_PROG:
        nv2a_vsh_program_word(param);
        break;
    case FW_IMM:
        if (!imm_vertex_method(method, param))
            note_unhandled(method, param);
        break;
    case FW_RC:
        if (method < 0x0280u)
            s_gpu.rc.alpha_icw[(method - 0x0260u) / 4] = param;
        else if (method < 0x0A80u)
            s_gpu.rc.factor0[(method - 0x0A60u) / 4] = param;
        else if (method < 0x0AA0u)
            s_gpu.rc.factor1[(method - 0x0A80u) / 4] = param;
        else if (method < 0x0AC0u)
            s_gpu.rc.alpha_ocw[(method - 0x0AA0u) / 4] = param;
        else if (method < 0x0AE0u)
            s_gpu.rc.color_icw[(method - 0x0AC0u) / 4] = param;
        else
            s_gpu.rc.color_ocw[(method - 0x1E40u) / 4] = param;
        break;
    case FW_AOFF:
        s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4].offset = dma_resolve(param);
        s_attr_moved = 1;
        break;
    default: {                                 /* FW_AFMT */
        VertexAttr *a = &s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4];
        a->type = param & 0x0F;
        a->size = (param >> 4) & 0x0F;
        if (a->size == 7)                      /* SIZE_3W */
            a->size = 3;
        a->stride = (param >> 8) & 0xFF;
        s_attr_stale |= 1u << (method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        break;
    }
    }
}

int nv2a_pb_exec_fast_word(uint32_t method, uint32_t param)
{
    uint32_t k, c;
    if (s_fw_on < 0)
        fw_init();
    if (method >= 0x2000u)
        return 0;
    k = method / 4;
    c = s_fw_class[k];
    if (c == FW_NONE || s_capture)
        return 0;
    if (c == FW_CONST)
        return nv2a_pb_exec_constant_word(method, param);
    if (!s_fw_on || !s_exec_inited || s_ftrace == 2 || g_nv2a_pb_same_stats > 0)
        return 0;
    fw_apply(method, k, c, param);
    return 1;
}

/* Consume a prefix of a packet without re-entering the dispatcher for every
 * word. The caller advances GET only by the returned length. Shader methods
 * have no intervening side effects: mirror their register writes in order,
 * then upload the same words with one load-cursor update. */
uint32_t nv2a_pb_exec_fast_run(uint32_t method, uint32_t step,
                               const uint32_t *p, uint32_t n)
{
    uint32_t k, c, i;

    if (s_upload_run < 0) {
        const char *e = getenv("RECOMP_PB_UPLOAD_RUN");
        s_upload_run = !(e && e[0] == '0');
    }
    if (!s_upload_run || n < 2) {
        for (i = 0; i < n && nv2a_pb_exec_fast_word(method, p[i]); i++, method += step)
            ;
        return i;
    }
    if (method >= 0x2000u || !s_exec_inited || s_capture)
        return 0;
    if (s_fw_on < 0)
        fw_init();
    k = method / 4;
    c = s_fw_class[k];
    if (c == FW_CONST) {
        if (!constant_fast_enabled())
            return 0;
    } else if (!s_fw_on || s_ftrace == 2 || g_nv2a_pb_same_stats > 0 || c == FW_NONE) {
        return 0;
    }
    if (c == FW_PROG || c == FW_CONST) {
        uint32_t limit = ((c == FW_PROG ? 0x0B80u : 0x0C00u) - method) / 4;
        if (step && n > limit)
            n = limit;
        for (i = 0; i < n; i++, k += step / 4) {
            if (s_reg[k] != p[i]) {
                s_reg[k] = p[i];
                reg_changed(k);
                s_reg_gen++;
            }
        }
        if (c == FW_PROG)
            nv2a_vsh_program_words(p, n);
        else
            nv2a_vsh_constant_words(p, n);
        return n;
    }

    if (c == FW_IMM && step == 4 && imm_compact() && imm_whole(method, p, n))
        return n;

    /* Other fast methods may have per-word side effects. Keep their order
     * and stop before any method that needs separate handling. */
    for (i = 0; i < n && method < 0x2000u; i++, method += step) {
        k = method / 4;
        c = s_fw_class[k];
        if (c < FW_IMM)
            break;
        fw_apply(method, k, c, p[i]);
    }
    return i;
}

int g_nv2a_pb_same_stats = -1;          /* -1 unknown, then RECOMP_NV2A_D3D11_STATS > 0 */
uint64_t g_nv2a_pb_methods, g_nv2a_pb_same;
uint32_t g_nv2a_pb_same_by[0x800];

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (g_nv2a_pb_same_stats < 0) {
        const char *e = getenv("RECOMP_NV2A_D3D11_STATS");
        g_nv2a_pb_same_stats = e && atoi(e) > 0;
    }
    if (s_capture)
        capture_word(subch, method, param);
    if (subch == 0 && method == NV097_FLIP_STALL)
        capture_flip(s_reg);
    /* BACK_END_WRITE_SEMAPHORE_RELEASE. The title's pointer already names the
     * semaphore word; SET_SEMAPHORE_OFFSET is not added (in X-Men Legends it
     * held 0xFF000000 at times, which put the write outside guest memory). */
    if (subch == 0 && method == 0x1D70 && sem_va()) {
        s_sem_walked = (long)param;
        s_sem_walked_any = 1;
        if (pl_active()) {             /* after the batches before it are drawn */
            /* c: the time it was queued, in microseconds (pipe_report). */
            pl_op(PL_SEM, s_sem_va, param, (uint32_t)(xbox_HostNowNs() / 1000u), NULL);
            return;
        }
        *(volatile uint32_t *)pb_host(s_sem_va) = param;
        sem_written();
        return;
    }
    if (!s_exec_inited) {
        s_exec_inited = 1;
        s_gpu.aa_sx = s_gpu.aa_sy = 1.0f;
        /* Stencil state as the hardware resets it: GL_ALWAYS, masks 0xFF,
         * GL_KEEP, until the title says otherwise. */
        s_reg[0x0364 / 4] = 0x207u;                            /* FUNC */
        s_reg[0x0360 / 4] = s_reg[0x036C / 4] = 0xFFu;         /* MASK, FUNC_MASK */
        s_reg[0x0370 / 4] = s_reg[0x0374 / 4] = s_reg[0x0378 / 4] = 0x1E00u;
        reg_changed(0x0364 / 4);
        reg_changed(0x0360 / 4);
        reg_changed(0x036C / 4);
        reg_changed(0x0370 / 4);
        reg_changed(0x0374 / 4);
        reg_changed(0x0378 / 4);
        s_reg_gen++;
        s_state_gen++;
        s_gpu.color_mask = 0x01010101u;           /* all channels, as reset */
        {
            int i;
            for (i = 0; i < NV_VERTEX_ATTRS; i++)
                s_gpu.imm_attr[i][3] = 1.0f;
        }
        s_gpu.min_x = s_gpu.min_y = 1e30f;
        s_gpu.max_x = s_gpu.max_y = -1e30f;
    }
    if (subch == 0 && method == NV2A_INDEX_LIST_METHOD) {   /* no register of the class */
        append_list(param);
        return;
    }
    s_rs_stale = s_surf_stale = 1;
    if (subch == 0) {                      /* the 3D class's register file */
        if (method >= 0x2000u) {
            /* Past the class: the write lands in the register of the low bits
             * and is decoded as nothing. */
            s_mark[(method & 0x1FFCu) / 4] &= (uint8_t)~RM_DECODED;
            s_tex_stale = 0xF;
        }
        if (g_nv2a_pb_same_stats && !((method & 0x1FFCu) >= 0x1500u && (method & 0x1FFCu) < 0x1B00u)) {
            /* RECOMP_NV2A_D3D11_STATS: state methods that write what the
             * register already holds (the STATS line lists the most
             * frequent). 0x1500-0x1AFF are left out: immediate vertex data
             * and draw triggers, where the same value is a new vertex. */
            uint32_t k = (method & 0x1FFCu) / 4;
            g_nv2a_pb_methods++;
            if (s_reg[k] == param) {
                g_nv2a_pb_same++;
                g_nv2a_pb_same_by[k]++;
            }
        }
        if (s_reg[(method & 0x1FFCu) / 4] != param && state_method(method & 0x1FFCu)) {
            state_dirty((method & 0x1FFCu) / 4);
        }
        /* The generation names the register file's contents (the draw
         * records' snapshot, pl_snap): a write of the value already there
         * leaves it as it was. Raised on every write, it made an 8 KB copy
         * for nearly every draw. */
        /* BEGIN_END (0x17FC) and the array and element triggers
         * (0x1800-0x181C) start a draw rather than set state: they change
         * on every draw, and the snapshot's readers take a draw's primitive
         * and indices from the draw record, not from these words (the
         * same-state check leaves them out for the same reason,
         * nv2a_d3d11.c same_verify). They are stored, but do not make a new
         * snapshot; the snapshot can hold an older value of these alone. */
        if (s_reg[(method & 0x1FFCu) / 4] != param) {
            uint32_t m = method & 0x1FFCu;
            s_reg[m / 4] = param;
            if (m != 0x17FCu && (m < 0x1800u || m > 0x181Cu)) {
                reg_changed(m / 4);
                s_reg_gen++;
            }
        }
        if ((method & 0x1FFCu) == 0x1D78)
            s_zminmax_seen = 1;
    } else {
        /* Another class (a blit, a clear) may change what draws read; the
         * kick marker (subchannel 5, 0x0310) only latches a fence. */
        if (!(subch == 5 && method == 0x0310))
            s_state_gen++;
    }
    /* Bring-up: the first parameters each surface method carries. A wrong
     * pitch or clip is indistinguishable from a method never arriving unless
     * the values are visible. */
    if (exec_verbose()) {
        static int shown[8];
        int slot = -1;
        switch (method) {
        case NV097_SET_SURFACE_CLIP_HORIZONTAL: slot = 0; break;
        case NV097_SET_SURFACE_CLIP_VERTICAL:   slot = 1; break;
        case NV097_SET_SURFACE_FORMAT:          slot = 2; break;
        case NV097_SET_SURFACE_PITCH:           slot = 3; break;
        case NV097_SET_SURFACE_COLOR_OFFSET:    slot = 4; break;
        case NV097_SET_COLOR_CLEAR_VALUE:       slot = 5; break;
        case NV097_CLEAR_SURFACE:               slot = 6; break;
        default: break;
        }
        if (slot >= 0 && shown[slot]++ < 4)
            fprintf(stderr, "  [GPU] subch %u method 0x%04X param 0x%08X\n",
                    subch, method, param);
    }

    if (s_ftrace == 2) {
        /* RECOMP_FRAME_TRACE_METHODS: every method of the traced frame,
         * less the bulk (vertex data, program and constant uploads). */
        static int all = -1;
        if (all < 0)
            all = getenv("RECOMP_FRAME_TRACE_METHODS") != NULL;
        if (all && !(method >= 0x1800 && method < 0x1A00)
            && !(method >= 0x0B00 && method < 0x0C00))
            fprintf(stderr, "[FTRACE]   m %u:%04X = %08X%c", subch, method,
                    param, 10);
    }
    if (subch == 0 && method >= NV_TEX_FIRST && method <= NV_TEX_LAST) {
        tex_stage_method(method, param);
        return;
    }
    /* XDK D3D's KickOff (found in a title's statically linked D3D, which
     * reads it back; see d3d8ltcg-device-context.md) ends every kick with
     * method 0x0310 on subchannel 5:
     *
     *     ((pushbuffer_address * 8 | (fence & 0x1F)) << 2) | (wrap & 3)
     *
     * The GPU latches it into PGRAPH 0x400B10, and D3D waits there for the
     * kick's fence bits. Unmodelled, 0x400B10 read 0 and the wait ended only
     * when the semaphore happened to be a multiple of 32. (DMA_GET, which D3D
     * reads next, is published by the walk itself; see nv2a_pb_scan.c. The
     * marker's own address is behind the executor's read position, so it is
     * not used for that.)
     *
     * D3D compares the latch's fence bits with the semaphore, so the two have
     * to tell the same story. When a back end names the semaphore the
     * executor writes it from the title's own releases, and the marker agrees
     * with it. A project that mirrors the title's fence instead (the runtime
     * writes "everything submitted is consumed" into the word,
     * xbox_Nv2aMirrorFence) holds D3D's own submitted counter there, which
     * the marker's fence bits do not match, and D3D's wait then lasts for
     * ever: the title froze at the first screen whose walk was long enough to
     * enter it. So for a mirrored fence the latch carries the mirror's fence
     * bits and the marker's address, which is what a GPU that had consumed
     * everything would report. */
    if (method == 0x0310 && subch == 5 && nv2a_pb_dma_walk()) {
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x400B10);

        if (!r)
            return;
        if (!sem_va()) {
            uint32_t va = xbox_Nv2aFenceWordVa();

            if (va) {
                uint32_t sem = *(volatile uint32_t *)pb_host(va);
                param = (param & ~0x7Cu) | ((sem & 0x1Fu) << 2);
            }
        }
        if (pl_active()) {
            pl_op(PL_LATCH, param, 0, 0, r);
            return;
        }
        *r = param;
        return;
    }
    if (subch != 0) {                      /* 3D class lives on subchannel 0 */
        note_unhandled(method, param);
        return;
    }
    if (method >= NV097_SET_WINDOW_CLIP_HORIZONTAL
        && method < NV097_SET_WINDOW_CLIP_VERTICAL + 0x20) {
        uint32_t slot = (method & 0x1C) / 4;
        if (method < NV097_SET_WINDOW_CLIP_VERTICAL)
            window_clip_write(s_gpu.win_h, slot, param, 1);
        else
            window_clip_write(s_gpu.win_v, slot, param, 2);
        return;
    }
    switch (method) {
    case NV097_SET_WINDOW_CLIP_TYPE:
        s_gpu.win_type = param;
        window_clip_update();
        break;
    case NV097_SET_SURFACE_CLIP_HORIZONTAL:
        s_gpu.clip_raw_h = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_CLIP_VERTICAL:
        s_gpu.clip_raw_v = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_FORMAT:
        s_gpu.format = param;
        surface_apply_clip();
        break;
    case 0x1D98:                       /* SET_CLEAR_RECT_HORIZONTAL */
        s_gpu.clear_rect_h = param;
        s_gpu.clear_rect_set |= 1;
        break;
    case 0x1D9C:                       /* SET_CLEAR_RECT_VERTICAL */
        s_gpu.clear_rect_v = param;
        s_gpu.clear_rect_set |= 2;
        break;
    case NV097_SET_SURFACE_PITCH:
        s_gpu.pitch = param & 0xFFFF;      /* colour pitch; zeta is the top half */
        break;
    case NV097_SET_SURFACE_COLOR_OFFSET:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] color offset -> %08X%c", param, 10);
        s_gpu.color_offset = param;
        break;
    case NV097_SET_COLOR_CLEAR_VALUE: {
        /* Latched in PGRAPH 0x40186C: D3D's software-method handler takes a
         * register's value from it (its offset from ZSTENCIL_CLEAR_VALUE's). */
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x40186C);
        s_gpu.clear_color = param;
        if (r)
            *r = param;
        break;
    }
    case NV097_SET_BLEND_ENABLE:
        s_gpu.blend_enable = param;
        break;
    case NV097_SET_BLEND_EQUATION:
        s_gpu.blend_equation = param;
        break;
    case 0x0358:                                  /* SET_COLOR_MASK */
        s_gpu.color_mask = param;
        break;

    /* Register combiners. */
    case 0x0288: s_gpu.rc.final0 = param; break;  /* SPECULAR_FOG_CW0 */
    case 0x028C: s_gpu.rc.final1 = param; break;  /* SPECULAR_FOG_CW1 */
    case 0x1E20: s_gpu.rc.final_c0 = param; break;/* SPECULAR_FOG_FACTOR */
    case 0x1E24: s_gpu.rc.final_c1 = param; break;
    case 0x1E60:                                  /* COMBINER_CONTROL */
        s_gpu.rc.control = param;
        s_gpu.rc_seen = 1;
        break;
    case 0x1E70: s_gpu.rc.stage_program = param; break;
    case 0x17F8: s_gpu.clip_plane_mode = param; break;
    /* Polygon offset: read from the register file (render_state). */
    case 0x0338: case 0x0384: case 0x0388: break;

    /* Alpha test and fog. */
    case 0x0300: s_gpu.alpha_test = param; break;
    case 0x033C: s_gpu.alpha_func = param; break;
    case 0x0340: s_gpu.alpha_ref = param; break;
    case 0x02A4: s_gpu.fog_enable = param; break;
    case 0x02A8: s_gpu.fog_color = param; break;  /* R in bits 0-7 */
    case 0x029C: s_gpu.fog_mode = param; break;
    case 0x09C0: memcpy(&s_gpu.fog_param[0], &param, 4); break;
    case 0x09C4: memcpy(&s_gpu.fog_param[1], &param, 4); break;
    case 0x17C8:                                  /* CLEAR_REPORT_VALUE */
        s_gpu.zpass_count = 0;
        break;
    case 0x17CC:                                  /* SET_ZPASS_PIXEL_COUNT_ENABLE */
        s_gpu.zpass_enable = param;
        break;
    case 0x17D0: {                                /* GET_REPORT */
        /* The GPU's answer to a visibility test: 16 bytes at the report
         * DMA offset -- a timestamp, the pixel count, and 0 for "done".
         * Never written, a title polling it (D3D's GetVisibilityTestResult
         * starts the slot at 0xFFFFFFFF) sees every test incomplete. Burnout
         * 3 culls its world with these, so the race's main view drew only
         * the sky while the cube-map passes, which do not test, drew it all.
         * The report DMA object starts at physical 0 here, as D3D sets it. */
        uint8_t *mem;
        uint32_t at = dma_resolve(param & 0x00FFFFFFu);
        uint64_t stamp = (uint64_t)s_gpu.reports++ * 1000u;
        mem = pb_host(at);
        memcpy(mem, &stamp, 8);
        memcpy(mem + 8, &s_gpu.zpass_count, 4);
        memset(mem + 12, 0, 4);
        break;
    }
    case NV097_SET_BLEND_COLOR:
        s_gpu.blend_color = param;
        break;
    case NV097_SET_BLEND_FUNC_SFACTOR:
        s_gpu.blend_sfactor = param;
        break;
    case NV097_SET_BLEND_FUNC_DFACTOR:
        s_gpu.blend_dfactor = param;
        break;
    case NV097_CLEAR_SURFACE:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] clear %X surf %08X %ux%u colour %08X%c",
                    param, s_gpu.color_offset, s_gpu.clip_w, s_gpu.clip_h,
                    s_gpu.clear_color, 10);
        clear_surface(param);
        if ((param & 0x01) && !s_gpu_backend)     /* Z; a GPU back end has its own */
            zbuf_clear();
        break;

    case NV097_SET_BEGIN_END:
        if (param) {
            s_gpu.prim = param;
            s_gpu.idx_count = s_gpu.idx_known = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
            s_gpu.imm_used = 0;
        } else {
            /* Three ways a batch can have arrived, and only one is in use at
             * a time: vertices completed by SET_VERTEX4F, a payload written
             * with INLINE_ARRAY, or indices into the title's own arrays. */
            if (s_gpu.imm_count)
                draw_immediate();
            else if (s_gpu.inline_count)
                draw_inline_array();
            else
                draw_primitive();
            s_gpu.prim = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
        }
        break;

    case NV097_INLINE_ARRAY:
        /* Vertex data, not a pointer to it. Buffered rather than decoded here
         * because the format is only fully known at END. */
        if (s_gpu.prim && s_gpu.inline_count < NV_MAX_INLINE)
            s_gpu.inline_buf[s_gpu.inline_count++] = param;
        break;

    case NV097_DRAW_ARRAYS: {
        /* The method this title actually draws with, and the reason the
         * executor reported zero draws while geometry was being submitted the
         * whole time: BEGIN_END arrived, END arrived, and in between came a
         * run description rather than the index list the draw path wanted, so
         * every batch ended with idx_count == 0 and was dropped in silence.
         *
         * Expanded into indices because that is what the rasteriser consumes,
         * and an implicit run is just the indices start..start+count-1. */
        uint32_t start = param & 0x00FFFFFFu;
        uint32_t count = ((param >> 24) & 0xFFu) + 1u;
        uint32_t i;

        if (!s_gpu.prim)
            break;
        idx_widen();
        for (i = 0; i < count && s_gpu.idx_count < NV_MAX_INDICES; i++)
            s_gpu.idx[s_gpu.idx_count++] = start + i;
        break;
    }

    case NV097_ARRAY_ELEMENT16:
        /* Two 16-bit indices per parameter word. */
        idx_widen();
        if (s_gpu.prim && s_gpu.idx_count + 2 <= NV_MAX_INDICES) {
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param & 0xFFFF);
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param >> 16);
        }
        break;

    case 0x1808:                            /* ARRAY_ELEMENT32: one index */
        idx_widen();
        if (s_gpu.prim && s_gpu.idx_count < NV_MAX_INDICES)
            s_gpu.idx[s_gpu.idx_count++] = param;
        break;
    case NV097_NO_OPERATION:
        /* Non-zero, it is one of D3D's software methods, which the GPU traps
         * to D3D's interrupt handler on the console. The swap's interval
         * (software method 1) has its own path (nv2a_flip_hold.h). The rest
         * are trapped to the title's handler with RECOMP_NV2A_SWMETHOD
         * (or, failing that, upstream's RECOMP_PGRAPH_TRAP=1)
         * (nv2a_swmethod.c) -- the fence wait sleeps until it sees method 5
         * -- and stay a no-op without it. The executor waits here while the
         * trap is pending, as the GPU's FIFO does. */
        if ((param & 0x1Fu) == 1u) {
            /* The swap: the framebuffer's physical address with the swap
             * flags in its low four bits, shifted past the method number. */
            static unsigned named;
            uint32_t phys = (param >> 5) & 0x07FFFFF0u;
            if (phys && phys != (s_gpu.scanout_va & 0x07FFFFFFu) && named++ < 8)
                fprintf(stderr, "  [NV2A] swap names framebuffer 0x%08X\n",
                        0x80000000u | phys);
            s_gpu.scanout_va = phys ? 0x80000000u | phys : 0;
        }
        if (param && (param & 0x1Fu) != 1u && xbox_Nv2aSwMethodEnabled()) {
            /* The FIFO stops here until the title's handler has run, and the
             * handler may rewrite what follows: with the pipeline every record
             * before it is played first, then the decoder raises it itself. */
            /* Raising the fence wait (method 5) from the submit thread instead,
             * with the decoder going on, was measured on a race replay
             * (2026-11-24): fps and audio level, 4.5 % more CPU (3.30 against
             * 3.16 cores). The drain is where the decoder sleeps. */
            uint64_t t0, t1;
            if (pl_active() && (s_swm_ordered >> (param & 0x1Fu) & 1u)) {
                pl_op(PL_SWM, subch, method, param, NULL);
                s_ps_swm_queued++;
                return;
            }
            t0 = xbox_HostNowNs();
            if (pl_active())
                pl_drain();
            t1 = xbox_HostNowNs();
            xbox_Nv2aSwMethodRaise(subch, method, param, 1000);
            s_ps_swm_n++;
            s_ps_swm_by[param & 0x1Fu]++;
            s_ps_drain_us += (t1 - t0) / 1000u;
            s_ps_raise_us += (xbox_HostNowNs() - t1) / 1000u;
            return;
        }
        if (param && xbox_Nv2aPgraphRaise((subch << 16) | method, param))
            xbox_Nv2aPgraphWaitAck(100);
        if (!nv2a_pb_exec_flip_pacing()) {
            if (!imm_vertex_method(method, param))
                note_unhandled(method, param);   /* as before the hold */
            break;
        }
        if (param)
            xbox_FlipHoldSwap(&s_flip_hold, param);
        return;

    case NV097_SET_FLIP_READ:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] P_READ %u%c", param, 10);
        s_gpu.flip_read = param;
        return;

    case NV097_SET_FLIP_WRITE:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] P_WRITE %u%c", param, 10);
        s_gpu.flip_write = param;
        return;

    case NV097_SET_FLIP_MODULO:
        s_gpu.flip_modulo = param;
        return;

    case NV097_FLIP_INCREMENT_WRITE:
        s_gpu.flip_write = s_gpu.flip_modulo
                         ? (s_gpu.flip_write + 1) % s_gpu.flip_modulo
                         : s_gpu.flip_write + 1;
        s_gpu.flips++;
        frame_trace_flip();
        recomp_snapshot_note_frame();   /* progress, for the stall snapshot */
        return;

    case NV097_FLIP_STALL: {
        /* The flip is measured from the vblank the title swapped in (the
         * walk's start, s_walk_vbl); the hold's clock starts here, before
         * the present below: a vsynced present can hold this thread for a
         * host frame, and that time counts against the hold. */
        uint64_t stall_ns = xbox_HostNowNs();
        int clock_ok;
        uint32_t stall_vbl;
        backend_take();
        const int settings_new = s_settings_new;
        if (settings_new) {
            s_settings_new = 0;
            settings_at_flip();
        }
        (void)flip_clock(stall_ns, &clock_ok);
        stall_vbl = s_walk_vbl;
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] FLIP_STALL presenting %08X (color now %08X)%c",
                    s_gpu.drawn_offset, s_gpu.color_offset, 10);
        /* The stall ends when the buffer being read is the one just finished.
         * There is no scanout here to wait for, so that is now; when the
         * title may go on is the flip hold's (below). */
        s_gpu.flip_read = s_gpu.flip_write;
        /* And this is a completed swap, which is what a title's own swap
         * counter counts -- see xbox_Nv2aFrameCounterFlip. */
        xbox_Nv2aFrameCounterFlip();
        if (s_backend_present_sync)
            s_backend_present_sync();
        /* Hand the window a copy of the frame just finished.
         *
         * The buffer the title has finished is the one the last batch drew
         * into, which is what drawn_offset holds and why it exists: by the
         * flip, color_offset has already moved to the next buffer. Copying
         * here, rather than letting the window read guest memory on its own
         * clock, is what stops it showing a surface the rasteriser is still
         * writing. */
        {
            extern void xbox_FramebufferWindowFrameStats(uint32_t);
            static uint32_t draws_at_flip;
            xbox_FramebufferWindowFrameStats(s_gpu.draws - draws_at_flip);
            draws_at_flip = s_gpu.draws;
        }
        if (s_gpu.pitch && !s_gpu_backend) {     /* a GPU back end presents itself */
            extern void xbox_FramebufferWindowPresent(uint32_t, uint32_t);
            uint32_t done = s_gpu.drawn_offset ? s_gpu.drawn_offset
                                               : s_gpu.color_offset;
            uint32_t pitch = s_gpu.drawn_offset ? s_gpu.drawn_pitch
                                                : s_gpu.pitch;
            if (done) {
                xbox_FramebufferWindowSet(dma_resolve(done), pitch);
                xbox_FramebufferWindowSetAA(s_gpu.aa_sy > 1.5f ? 2 : 1);
                xbox_FramebufferWindowPresent(dma_resolve(done), pitch);
            }
        }
        {
            /* RECOMP_FB_DUMP_FLIPS: dump every presented frame, not one per
             * report -- a consecutive sequence, which is what a headless
             * recording (frames -> ffmpeg) needs. "1" dumps from boot; any
             * other value names a file, and frames are dumped while it
             * exists, so a capture can start mid-game without writing
             * gigabytes of menus first. */
            static const char *spec = (const char *)-1;
            if (spec == (const char *)-1)
                spec = getenv("RECOMP_FB_DUMP_FLIPS");
            if (spec) {
                int on = strcmp(spec, "1") == 0;
                if (!on) {
                    FILE *f = fopen(spec, "rb");
                    if (f) { fclose(f); on = 1; }
                }
                s_flip_dumping = on;
                if (on)
                    dump_surface_bmp();
            }
        }
        if (s_gpu_backend && s_gpu_backend->flip) {
            /* The frame just finished: the largest surface drawn since the
             * last flip (note_drawn), as the window present above uses. */
            Nv2aGpuSurface front;
            if (s_gpu.drawn_offset)
                gpu_surface_from(&front, s_gpu.drawn_offset, s_gpu.drawn_pitch,
                                 s_gpu.drawn_bpp, s_gpu.drawn_x, s_gpu.drawn_y,
                                 s_gpu.drawn_w, s_gpu.drawn_h);
            else
                gpu_current_surface(&front);
            front.scanout_va = s_gpu.scanout_va;
            s_gpu_backend->flip(&front);
#ifdef PL_HAVE_ALT
            if (settings_new)
                pl_follow_setting();
            pl_alt_tick();
#endif
        }
        s_gpu.drawn_stale = 1;
        if (s_backend && s_backend->flip && !s_gpu_backend)
            s_backend->flip();

        if (exec_verbose()) {
            static unsigned n;
            if (n++ < 8) {
                fprintf(stderr, "  [GPU] flip %u: read=%u write=%u\n",
                        s_gpu.flips, s_gpu.flip_read, s_gpu.flip_write);
                fflush(stderr);
            }
        }
        /* Arm the hold. Not inside a pushbuffer CALL: the subroutine's
         * return lives in this walk alone, so the hold could not resume
         * there; that flip completes at once and still sets the count the
         * next one is measured from. The swap above (frame counter,
         * present) is counted now, when the hold is armed, not at its
         * release: what the title waits on is GET and the PFB flush, and
         * a title polling its swap counter sees the flip up to a vblank
         * early. */
        if (nv2a_pb_exec_flip_pacing()) {
            extern int nv2a_pb_scan_in_call(void);
            xbox_FlipHoldStall(&s_flip_hold, stall_vbl, stall_ns,
                               clock_ok && !nv2a_pb_scan_in_call());
        }
        return;
    }

    /* Vertex programs and their constants: forwarded as they arrive. */
    case 0x1E94:                                  /* TRANSFORM_EXECUTION_MODE */
        s_gpu.xf_mode = param;
        break;
    case 0x1E98:                                  /* _PROGRAM_CXT_WRITE_EN */
        nv2a_vsh_set_cxt_write(param);
        break;
    case 0x1E9C:                                  /* _PROGRAM_LOAD */
        nv2a_vsh_set_load_slot(param);
        break;
    case 0x1EA0:                                  /* _PROGRAM_START */
        nv2a_vsh_set_start_slot(param);
        break;
    case 0x1EA4:                                  /* _CONSTANT_LOAD */
        nv2a_vsh_set_constant_load(param);
        break;

    /* Fixed-function transform: the composite matrix, 16 floats. The viewport
     * offset arrives in the constant file, above. */
    case 0x0680: case 0x0684: case 0x0688: case 0x068C:
    case 0x0690: case 0x0694: case 0x0698: case 0x069C:
    case 0x06A0: case 0x06A4: case 0x06A8: case 0x06AC:
    case 0x06B0: case 0x06B4: case 0x06B8: case 0x06BC:
        memcpy(&s_gpu.composite[(method - 0x0680) / 4], &param, 4);
        s_gpu.composite_set = 1;
        break;

    /* Depth. */
    case 0x030C: s_gpu.depth_test = param; break; /* DEPTH_TEST_ENABLE */
    case 0x0354: s_gpu.depth_func = param; break; /* DEPTH_FUNC */
    case 0x035C: s_gpu.depth_mask = param; break; /* DEPTH_MASK */
    case 0x0214: s_gpu.zeta_offset = param; break;/* SURFACE_ZETA_OFFSET */
    case 0x1D8C: {                        /* ZSTENCIL_CLEAR_VALUE */
        /* Latched in PGRAPH 0x401A88, where XDK 3925's software-method
         * handler reads the address of the buffer to flip to. */
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x401A88);
        s_gpu.zstencil_clear = param;
        if (r)
            *r = param;
        break;
    }

    default:
        if (method >= 0x0260 && method < 0x0280) {         /* ALPHA_ICW(i) */
            s_gpu.rc.alpha_icw[(method - 0x0260) / 4] = param;
            break;
        }
        if (method >= 0x0AC0 && method < 0x0AE0) {         /* COLOR_ICW(i) */
            s_gpu.rc.color_icw[(method - 0x0AC0) / 4] = param;
            break;
        }
        if (method >= 0x1E40 && method < 0x1E60) {         /* COLOR_OCW(i) */
            s_gpu.rc.color_ocw[(method - 0x1E40) / 4] = param;
            break;
        }
        if (method >= 0x0AA0 && method < 0x0AC0) {         /* ALPHA_OCW(i) */
            s_gpu.rc.alpha_ocw[(method - 0x0AA0) / 4] = param;
            break;
        }
        if (method >= 0x0A60 && method < 0x0A80) {         /* FACTOR0(i) */
            s_gpu.rc.factor0[(method - 0x0A60) / 4] = param;
            break;
        }
        if (method >= 0x0A80 && method < 0x0AA0) {         /* FACTOR1(i) */
            s_gpu.rc.factor1[(method - 0x0A80) / 4] = param;
            break;
        }
        /* SET_VIEWPORT_OFFSET / _SCALE. The GPU keeps these in the constant
         * file, at c[59] and c[58] -- exactly where the D3D epilogue reads
         * them -- so they are constants that happen to arrive by method.
         * Dropped, every vertex program put its whole batch at the origin:
         * no 3D anywhere, and a black car on the garage screen. */
        if (method >= 0x0A20 && method < 0x0A30) {
            nv2a_vsh_constant_component(59, (method - 0x0A20) / 4, param);
            break;
        }
        if (method >= 0x0AF0 && method < 0x0B00) {
            nv2a_vsh_constant_component(58, (method - 0x0AF0) / 4, param);
            break;
        }
        /* The rest of the transform context that shares the constant file:
         * SET_FOG_PLANE is c[57] and SET_EYE_POSITION c[56]. Vertex programs
         * read them like any constant -- SSX 3's shadow-caster program takes
         * its colour from c[57] -- and dropped, they read whatever an earlier
         * constant upload left there: half its shadow maps came out opaque. */
        if (method >= 0x09D0 && method < 0x09E0) {         /* SET_FOG_PLANE */
            nv2a_vsh_constant_component(57, (method - 0x09D0) / 4, param);
            break;
        }
        if (method >= 0x0A50 && method < 0x0A60) {         /* SET_EYE_POSITION */
            nv2a_vsh_constant_component(56, (method - 0x0A50) / 4, param);
            break;
        }
        if (method >= 0x0B00 && method < 0x0B80) {    /* TRANSFORM_PROGRAM(i) */
            nv2a_vsh_program_word(param);
            break;
        }
        if (method >= 0x0B80 && method < 0x0C00) {    /* TRANSFORM_CONSTANT(i) */
            nv2a_vsh_constant_word(param);
            break;
        }
        if (method >= NV_TEX_FIRST && method <= NV_TEX_LAST)
            record_tex_reg(method, param);
        if (method >= NV097_SET_VERTEX_DATA_ARRAY_OFFSET
                && method < NV097_SET_VERTEX_DATA_ARRAY_OFFSET + NV_VERTEX_ATTRS * 4) {
            /* Resolved here, once, so every consumer -- the rasteriser's
             * attribute reads and the diagnostics alike -- sees the same
             * address. A vertex array offset is a DMA-object offset exactly
             * like a surface offset: physical, and addressable only through
             * the window when it names contiguous memory. */
            s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4].offset =
                dma_resolve(param);
            s_attr_moved = 1;
        } else if (method >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT
                && method < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + NV_VERTEX_ATTRS * 4) {
            VertexAttr *a = &s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4];
            a->type   =  param        & 0x0F;
            a->size   = (param >> 4)  & 0x0F;
            if (a->size == 7)                   /* SIZE_3W */
                a->size = 3;
            a->stride = (param >> 8)  & 0xFF;
            s_attr_stale |= 1u << (method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        } else if (!imm_vertex_method(method, param)) {
            note_unhandled(method, param);
        }
        break;
    }
}

/* ---- Whole commands -------------------------------------------------------
 *
 * The walk used to hand each command over by itself, and most commands word by
 * word: a look at GET, the kickoff's answer, up to four calls to find who takes
 * the word, and the marks. A race makes 26 commands a draw, nearly all of them
 * one or two words for a register that nothing but the next draw reads.
 *
 * nv2a_pb_exec_packets takes as many commands as follow each other whole and
 * are of that kind, by one table look-up a command. It leaves alone, and
 * returns before, everything that the title can see or that ends a frame
 * (software methods, flips, semaphore releases, reports, clears), another
 * class's methods, a command PUT has cut, and calls and jumps: the walk
 * publishes GET and does those the old way. */
enum {
    PK_SLOW,                /* not here */
    PK_NOP,                 /* NO_OPERATION: here while it has no value */
    PK_OLD,                 /* rare: nv2a_pb_exec_method, without leaving */
    PK_STORE,               /* one word of s_gpu, s_pk_at */
    PK_STORE_RC,            /* the same, one the render state has not in it */
    PK_ONCE,                /* rare: skipped when it changes nothing, else the old way */
    PK_NOTE,                /* the register file and the count of methods without a decoder */
    PK_TEXTURE, PK_WINDOW, PK_ARRAY_AT, PK_ARRAY_FORMAT, PK_VERTEX, PK_VSH, PK_BEGIN_END,
    PK_LIST,                /* an index list by name (nv2a_index_lists.h) */
    /* those whose command may repeat the one method */
    PK_PROGRAM, PK_CONSTANT, PK_INDEX16, PK_INDEX32, PK_ARRAYS, PK_INLINE
};
static uint8_t s_pk_class[0x2000 / 4];
static uint8_t s_pk_run[0x2000 / 4];    /* registers of the same class from here on */
static uint8_t s_pk_known[0x2000 / 4];  /* registers from here on before a PK_SLOW or PK_NOP */
static uint8_t s_pk_marks[0x2000 / 4];  /* the lists a change goes on */
static uint16_t s_pk_at[0x2000 / 4];

/* Words a call takes at most: the title reads GET, which stays where the call
 * began. D3D patches the ring from 0x2000 bytes past GET on, so what GET is
 * behind has to stay well below that. (One command alone may be longer, as
 * ever.) It is also how long a kickoff waits for its answer. */
#define PK_WORDS 512u

static void pk_store(uint32_t method, const void *field, uint32_t cls)
{
    s_pk_class[method / 4] = (uint8_t)cls;
    s_pk_at[method / 4] = (uint16_t)((const uint8_t *)field - (const uint8_t *)&s_gpu);
}

static void pk_init(void)
{
    static const uint16_t slow[][2] = {
        { 0x0120, 0x0140 }, { 0x17D0, 0x17D4 }, { 0x1800, 0x1820 }, { 0x1D70, 0x1D74 },
        { NV097_CLEAR_SURFACE, NV097_CLEAR_SURFACE + 4 } };
    uint32_t m, i;
    int k;

    memset(s_pk_class, PK_NOTE, sizeof s_pk_class);
    for (i = 0; i < sizeof slow / sizeof slow[0]; i++)
        for (m = slow[i][0]; m < slow[i][1]; m += 4)
            s_pk_class[m / 4] = PK_SLOW;
    s_pk_class[NV097_NO_OPERATION / 4] = PK_NOP;
    s_pk_class[NV097_SET_WINDOW_CLIP_TYPE / 4] = s_pk_class[0x17C8 / 4] = s_pk_class[0x1D8C / 4]
        = s_pk_class[NV097_SET_COLOR_CLEAR_VALUE / 4] = PK_OLD;
    for (m = NV097_SET_SURFACE_CLIP_HORIZONTAL; m <= 0x0214; m += 4)
        s_pk_class[m / 4] = PK_ONCE;
    for (m = NV097_SET_WINDOW_CLIP_HORIZONTAL; m < NV097_SET_WINDOW_CLIP_VERTICAL + 0x20; m += 4)
        s_pk_class[m / 4] = PK_WINDOW;
    for (m = 0x0B00; m < 0x0B80; m += 4)
        s_pk_class[m / 4] = PK_PROGRAM;
    for (; m < 0x0C00; m += 4)
        s_pk_class[m / 4] = PK_CONSTANT;
    for (m = 0x1500; m < 0x1700; m += 4)
        s_pk_class[m / 4] = PK_VERTEX;
    for (m = 0x1880; m < 0x1B00; m += 4)
        s_pk_class[m / 4] = PK_VERTEX;
    for (i = 0; i < NV_VERTEX_ATTRS; i++) {
        s_pk_class[NV097_SET_VERTEX_DATA_ARRAY_OFFSET / 4 + i] = PK_ARRAY_AT;
        s_pk_class[NV097_SET_VERTEX_DATA_ARRAY_FORMAT / 4 + i] = PK_ARRAY_FORMAT;
    }
    for (m = NV_TEX_FIRST; m <= NV_TEX_LAST; m += 4)
        s_pk_class[m / 4] = PK_TEXTURE;
    for (i = 0; i < 4; i++)                     /* fog plane, viewport, eye: constants */
        s_pk_class[0x09D0 / 4 + i] = s_pk_class[0x0A20 / 4 + i] = s_pk_class[0x0A50 / 4 + i]
            = s_pk_class[0x0AF0 / 4 + i] = PK_VSH;
    for (m = 0x1E98; m <= 0x1EA4; m += 4)
        s_pk_class[m / 4] = PK_VSH;
    s_pk_class[NV097_SET_BEGIN_END / 4] = PK_BEGIN_END;
    s_pk_class[NV097_ARRAY_ELEMENT16 / 4] = PK_INDEX16;
    s_pk_class[0x1808 / 4] = PK_INDEX32;
    s_pk_class[NV097_DRAW_ARRAYS / 4] = PK_ARRAYS;
    s_pk_class[NV097_INLINE_ARRAY / 4] = PK_INLINE;
    s_pk_class[NV2A_INDEX_LIST_METHOD / 4] = PK_LIST;

    for (i = 0; i < 8; i++) {
        pk_store(0x0260 + 4 * i, &s_gpu.rc.alpha_icw[i], PK_STORE_RC);
        pk_store(0x0A60 + 4 * i, &s_gpu.rc.factor0[i], PK_STORE_RC);
        pk_store(0x0A80 + 4 * i, &s_gpu.rc.factor1[i], PK_STORE_RC);
        pk_store(0x0AA0 + 4 * i, &s_gpu.rc.alpha_ocw[i], PK_STORE_RC);
        pk_store(0x0AC0 + 4 * i, &s_gpu.rc.color_icw[i], PK_STORE_RC);
        pk_store(0x1E40 + 4 * i, &s_gpu.rc.color_ocw[i], PK_STORE_RC);
    }
    pk_store(0x0288, &s_gpu.rc.final0, PK_STORE_RC);
    pk_store(0x028C, &s_gpu.rc.final1, PK_STORE_RC);
    pk_store(0x1E20, &s_gpu.rc.final_c0, PK_STORE_RC);
    pk_store(0x1E24, &s_gpu.rc.final_c1, PK_STORE_RC);
    pk_store(0x1E60, &s_gpu.rc.control, PK_STORE_RC);
    pk_store(0x1E70, &s_gpu.rc.stage_program, PK_STORE_RC);
    pk_store(0x17F8, &s_gpu.clip_plane_mode, PK_STORE_RC);
    pk_store(0x02A4, &s_gpu.fog_enable, PK_STORE_RC);
    pk_store(0x02A8, &s_gpu.fog_color, PK_STORE_RC);
    pk_store(0x029C, &s_gpu.fog_mode, PK_STORE_RC);
    pk_store(0x09C0, &s_gpu.fog_param[0], PK_STORE_RC);
    pk_store(0x09C4, &s_gpu.fog_param[1], PK_STORE_RC);
    pk_store(0x17CC, &s_gpu.zpass_enable, PK_STORE_RC);
    pk_store(0x1D98, &s_gpu.clear_rect_h, PK_STORE_RC);
    pk_store(0x1D9C, &s_gpu.clear_rect_v, PK_STORE_RC);
    pk_store(0x1E94, &s_gpu.xf_mode, PK_STORE_RC);
    for (i = 0; i < 16; i++)
        pk_store(0x0680 + 4 * i, &s_gpu.composite[i], PK_STORE_RC);
    pk_store(0x0300, &s_gpu.alpha_test, PK_STORE);
    pk_store(0x033C, &s_gpu.alpha_func, PK_STORE);
    pk_store(0x0340, &s_gpu.alpha_ref, PK_STORE);
    pk_store(NV097_SET_BLEND_ENABLE, &s_gpu.blend_enable, PK_STORE);
    pk_store(NV097_SET_BLEND_FUNC_SFACTOR, &s_gpu.blend_sfactor, PK_STORE);
    pk_store(NV097_SET_BLEND_FUNC_DFACTOR, &s_gpu.blend_dfactor, PK_STORE);
    pk_store(NV097_SET_BLEND_COLOR, &s_gpu.blend_color, PK_STORE);
    pk_store(NV097_SET_BLEND_EQUATION, &s_gpu.blend_equation, PK_STORE);
    pk_store(0x0358, &s_gpu.color_mask, PK_STORE);
    pk_store(0x030C, &s_gpu.depth_test, PK_STORE);
    pk_store(0x0354, &s_gpu.depth_func, PK_STORE);
    pk_store(0x035C, &s_gpu.depth_mask, PK_STORE);
    /* read from the register file alone (current_render_state), not counted */
    pk_store(0x0338, &s_gpu.unread, PK_STORE);
    pk_store(0x0384, &s_gpu.unread, PK_STORE);
    pk_store(0x0388, &s_gpu.unread, PK_STORE);

    for (k = 0x2000 / 4 - 1; k >= 0; k--) {
        uint32_t next = k + 1 < 0x2000 / 4 ? s_pk_known[k + 1] : 0;
        uint32_t same = next && s_pk_class[k + 1] == s_pk_class[k] ? s_pk_run[k + 1] : 0;
        s_pk_run[k] = (uint8_t)(same < 255 ? same + 1 : 255);
        s_pk_known[k] = (uint8_t)(s_pk_class[k] <= PK_NOP ? 0 : next < 255 ? next + 1 : 255);
        s_pk_marks[k] = (uint8_t)(RM_RECORD | (state_method((uint32_t)k * 4) ? RM_STATE : 0));
    }
}

#if defined(_MSC_VER)
#define PK_FORCE static __forceinline
#else
#define PK_FORCE static inline
#endif

PK_FORCE void pk_reg(uint32_t k, uint32_t v)
{
    if (s_reg[k] != v) {
        uint32_t on = s_mark[k], marks = s_pk_marks[k] & ~on;
        s_reg[k] = v;
        s_reg_gen++;
        if (marks) {
            s_mark[k] = (uint8_t)(on | marks);
            if (marks & RM_STATE)
                s_dirty[s_ndirty++] = (uint16_t)k;
            if (marks & RM_RECORD)
                s_reg_dirty_list[s_reg_ndirty++] = (uint16_t)k;
        }
    }
}

/* Program and constant words into the register file: all of them marked at
 * once, as nearly every record has some. */
static void pk_upload_regs(uint32_t k, uint32_t same, const uint32_t *p, uint32_t n)
{
    uint32_t i;

    if (!s_xf_marked) {
        for (i = 0x0B00 / 4; i < 0x0C00 / 4; i++)
            reg_changed(i);
        s_xf_marked = 1;
    }
    s_reg_gen++;
    if (same) {                         /* one method for all */
        s_reg[k] = p[n - 1];
        return;
    }
    for (i = 0; i + 4 <= n; i += 4) {
        uint32_t *d = &s_reg[k + i], a = p[i], b = p[i + 1];
        d[0] = a;
        d[1] = b;
        a = p[i + 2];
        b = p[i + 3];
        d[2] = a;
        d[3] = b;
    }
    for (; i < n; i++)
        s_reg[k + i] = p[i];
}

/* ARRAY_ELEMENT16's pairs behind the batch's indices, with the lowest and the
 * highest kept as they pass: asking for them afterwards read the list again. */
#if defined(_MSC_VER) && defined(_M_IX86) && defined(_M_IX86_FP) && _M_IX86_FP >= 1
#define PK_MMX 1
/* `pairs` times 4 indices, at least one. In assembler: from the intrinsics the
 * compiler makes half as many instructions again, storing the values it still
 * needs. Signed is what SSE1 compares: an index with the top bit leaves a
 * least one below 0. */
static void unpack16_mmx(const uint32_t *p, uint32_t *d, uint32_t pairs, int16_t least[4], int16_t most[4])
{
    __asm {
        mov     esi, p
        mov     edi, d
        mov     ecx, pairs
        pxor    mm7, mm7
        pcmpeqw mm6, mm6
        psrlw   mm6, 1
        pxor    mm5, mm5
        sub     ecx, 8
        jb      rest
    again:
        prefetchnta [esi + 256]
#define PK_TWO(from, to) \
        __asm movq      mm0, [esi + from] \
        __asm movq      mm2, [esi + from + 8] \
        __asm movq      mm1, mm0 \
        __asm movq      mm3, mm2 \
        __asm pminsw    mm6, mm0 \
        __asm pmaxsw    mm5, mm0 \
        __asm punpcklwd mm0, mm7 \
        __asm punpckhwd mm1, mm7 \
        __asm pminsw    mm6, mm2 \
        __asm pmaxsw    mm5, mm2 \
        __asm punpcklwd mm2, mm7 \
        __asm punpckhwd mm3, mm7 \
        __asm movq      [edi + to], mm0 \
        __asm movq      [edi + to + 8], mm1 \
        __asm movq      [edi + to + 16], mm2 \
        __asm movq      [edi + to + 24], mm3
        PK_TWO(0, 0)
        PK_TWO(16, 32)
        PK_TWO(32, 64)
        PK_TWO(48, 96)
#undef PK_TWO
        add     esi, 64
        add     edi, 128
        sub     ecx, 8
        jae     again
    rest:
        add     ecx, 8
        jz      done
    pair:
        movq    mm0, [esi]
        add     esi, 8
        movq    mm1, mm0
        pminsw  mm6, mm0
        pmaxsw  mm5, mm0
        punpcklwd mm0, mm7
        punpckhwd mm1, mm7
        movq    [edi], mm0
        movq    [edi + 8], mm1
        add     edi, 16
        dec     ecx
        jnz     pair
    done:
        mov     esi, least
        mov     edi, most
        movq    [esi], mm6
        movq    [edi], mm5
        emms
    }
}
/* The same with the indices left in 16 bits. */
static void copy16_mmx(const uint32_t *p, uint16_t *d, uint32_t pairs, int16_t least[4], int16_t most[4])
{
    __asm {
        mov     esi, p
        mov     edi, d
        mov     ecx, pairs
        pcmpeqw mm6, mm6
        psrlw   mm6, 1
        pxor    mm5, mm5
        sub     ecx, 8
        jb      rest
    again:
        prefetchnta [esi + 256]
#define PK_FOUR(at) \
        __asm movq      mm0, [esi + at] \
        __asm movq      mm1, [esi + at + 8] \
        __asm movq      mm2, [esi + at + 16] \
        __asm movq      mm3, [esi + at + 24] \
        __asm movq      [edi + at], mm0 \
        __asm movq      [edi + at + 8], mm1 \
        __asm movq      [edi + at + 16], mm2 \
        __asm movq      [edi + at + 24], mm3 \
        __asm pminsw    mm6, mm0 \
        __asm pmaxsw    mm5, mm0 \
        __asm pminsw    mm6, mm1 \
        __asm pmaxsw    mm5, mm1 \
        __asm pminsw    mm6, mm2 \
        __asm pmaxsw    mm5, mm2 \
        __asm pminsw    mm6, mm3 \
        __asm pmaxsw    mm5, mm3
        PK_FOUR(0)
        PK_FOUR(32)
#undef PK_FOUR
        add     esi, 64
        add     edi, 64
        sub     ecx, 8
        jae     again
    rest:
        add     ecx, 8
        jz      done
    pair:
        movq    mm0, [esi]
        add     esi, 8
        pminsw  mm6, mm0
        pmaxsw  mm5, mm0
        movq    [edi], mm0
        add     edi, 8
        dec     ecx
        jnz     pair
    done:
        mov     esi, least
        mov     edi, most
        movq    [esi], mm6
        movq    [edi], mm5
        emms
    }
}
#elif defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define PK_SSE2 1
#endif

/* The lowest and highest of n indices just put behind the batch's others. */
PK_FORCE void indices_added(uint32_t n, uint32_t lo, uint32_t hi)
{
    if (s_gpu.idx_known == s_gpu.idx_count) {
        if (!s_gpu.idx_count || lo < s_gpu.idx_lo) s_gpu.idx_lo = lo;
        if (!s_gpu.idx_count || hi > s_gpu.idx_hi) s_gpu.idx_hi = hi;
        s_gpu.idx_known += n;
    }
    s_gpu.idx_count += n;
}

/* May more 16-bit indices go behind the batch's others in s_idx16? An empty
 * batch starts there when the back end takes such lists; a kept list in their
 * place is copied there first. */
PK_FORCE int batch_narrow(void)
{
    if (!s_gpu.idx_count)
        s_idx_narrow = s_takes_narrow;
    else if (s_idx_narrow && s_idx_list)
        memcpy(s_idx16, s_idx16_at, (size_t)s_gpu.idx_count * 2);
    s_idx16_at = s_idx16;
    s_idx_list = 0;
    return s_idx_narrow;
}

static void append_indices16(const uint32_t *p, uint32_t n)
{
    uint32_t *d = s_gpu.idx + s_gpu.idx_count;
    uint16_t *d16 = NULL;               /* there instead */
    uint32_t i = 0, lo = 0xFFFFFFFFu, hi = 0, room = (NV_MAX_INDICES - s_gpu.idx_count) / 2;

    if (n > room)
        n = room;
    if (!n)
        return;
    if (batch_narrow())
        d16 = s_idx16 + s_gpu.idx_count;
#if defined(PK_MMX)
    if (n >= 4) {
        int16_t a[4], b[4];
        if (d16)
            copy16_mmx(p, d16, n / 2, a, b);
        else
            unpack16_mmx(p, d, n / 2, a, b);
        if (a[1] < a[0]) a[0] = a[1];
        if (a[3] < a[2]) a[2] = a[3];
        if (a[2] < a[0]) a[0] = a[2];
        if (b[1] > b[0]) b[0] = b[1];
        if (b[3] > b[2]) b[2] = b[3];
        if (b[2] > b[0]) b[0] = b[2];
        if (a[0] >= 0) {
            i = n & ~1u;
            lo = (uint32_t)a[0];
            hi = (uint32_t)b[0];
        }                               /* else all of them below, one by one */
    }
#elif defined(PK_SSE2)
    if (n >= 4) {
        const __m128i zero = _mm_setzero_si128(), flip = _mm_set1_epi16((short)0x8000);
        __m128i low = _mm_set1_epi16(0x7FFF), high = flip;
        uint16_t a[8], b[8];
        uint32_t k;
        for (; i + 4 <= n; i += 4) {
            __m128i x = _mm_loadu_si128((const __m128i *)(const void *)(p + i)), s = _mm_xor_si128(x, flip);
            low = _mm_min_epi16(low, s);
            high = _mm_max_epi16(high, s);
            if (d16) {
                _mm_storeu_si128((__m128i *)(void *)(d16 + 2 * i), x);
                continue;
            }
            _mm_storeu_si128((__m128i *)(void *)(d + 2 * i), _mm_unpacklo_epi16(x, zero));
            _mm_storeu_si128((__m128i *)(void *)(d + 2 * i + 4), _mm_unpackhi_epi16(x, zero));
        }
        _mm_storeu_si128((__m128i *)(void *)a, _mm_xor_si128(low, flip));
        _mm_storeu_si128((__m128i *)(void *)b, _mm_xor_si128(high, flip));
        for (k = 0; k < 8; k++) {
            if (a[k] < lo) lo = a[k];
            if (b[k] > hi) hi = b[k];
        }
    }
#endif
    for (; i < n; i++) {
        uint32_t x = p[i] & 0xFFFFu, y = p[i] >> 16;
        if (d16) {
            d16[2 * i] = (uint16_t)x;
            d16[2 * i + 1] = (uint16_t)y;
        } else {
            d[2 * i] = x;
            d[2 * i + 1] = y;
        }
        if (x < lo) lo = x;
        if (y < lo) lo = y;
        if (x > hi) hi = x;
        if (y > hi) hi = y;
    }
    indices_added(2 * n, lo, hi);
}

/* ARRAY_ELEMENT32: D3D sends the last index of an odd number by it. */
static void append_indices32(const uint32_t *p, uint32_t n)
{
    uint32_t *d = s_gpu.idx + s_gpu.idx_count;
    uint32_t lo, hi, room = NV_MAX_INDICES - s_gpu.idx_count;

    if (n > room)
        n = room;
    if (!n)
        return;
    if (n == 1) {
        lo = hi = p[0];
        if (lo <= 0xFFFFu && batch_narrow()) {
            s_idx16[s_gpu.idx_count] = (uint16_t)lo;
        } else {
            idx_widen();
            d[0] = lo;
        }
    } else {
        idx_widen();
        memcpy(d, p, (size_t)n * 4);
        nv2a_index_range(d, n, &lo, &hi);
    }
    indices_added(n, lo, hi);
}

/* DRAW_ARRAYS: `count` indices from `first` on. */
static void append_run(uint32_t first, uint32_t count)
{
    uint32_t *d = s_gpu.idx + s_gpu.idx_count;
    uint32_t i, room = NV_MAX_INDICES - s_gpu.idx_count;

    if (count > room)
        count = room;
    if (!count)
        return;
    if (first + count <= 0x10000u && batch_narrow()) {
        uint16_t *d16 = s_idx16 + s_gpu.idx_count;
        for (i = 0; i < count; i++)
            d16[i] = (uint16_t)(first + i);
    } else {
        idx_widen();
        for (i = 0; i < count; i++)
            d[i] = first + i;
    }
    indices_added(count, first, first + count - 1);
}

/* NV2A_INDEX_LIST_METHOD: the indices of the list `name`, as if the title had
 * sent them here. The batch reads the list itself while it is all it has; the
 * list is given back when the next one comes. */
static int (*s_list_get)(uint32_t name, Nv2aIndexList *out);

int nv2a_pb_exec_index_lists(int (*get)(uint32_t name, Nv2aIndexList *out))
{
    if (s_list_get != get)              /* before the first word that names a list, then never */
        s_list_get = get;
    return s_takes_lists && s_exec_inited && packets_on();
}

static void append_list(uint32_t name)
{
    static volatile uint32_t *held;
    Nv2aIndexList l;

    if (!s_list_get || !s_list_get(name, &l))
        return;
    if (s_idx_narrow && s_idx_list && s_gpu.idx_count)
        batch_narrow();                         /* the batch lies in the one before */
    if (held)
        list_done(held);
    held = l.done;
    if (!s_gpu.prim)
        return;
    if (!s_gpu.idx_count && s_takes_lists && packets_on()) {
        s_idx_narrow = 1;
        s_idx16_at = l.indices;
        s_idx_list = name;
        s_idx_gen = l.gen;
        s_gpu.idx_lo = l.lo;
        s_gpu.idx_hi = l.hi;
        s_gpu.idx_known = s_gpu.idx_count = l.count;
        return;
    }
    append_indices16((const uint32_t *)(const void *)l.indices, l.count / 2);
    if (l.count & 1u) {
        uint32_t last = l.indices[l.count - 1];
        append_indices32(&last, 1);
    }
}

/* One word for register k, of class c. The class is a constant where this is
 * inlined, but for the walk's own switch. */
PK_FORCE void pk_word(uint32_t c, uint32_t k, uint32_t v)
{
    switch (c) {
    case PK_STORE:
    case PK_STORE_RC:
        if (s_reg[k] == v && (s_mark[k] & RM_DECODED))
            break;
        if (!(s_mark[k] & RM_DECODED)) {        /* the first: it may set more than the word */
            nv2a_pb_exec_method(0, k * 4, v);
            s_mark[k] |= RM_DECODED;
            break;
        }
        pk_reg(k, v);
        *(uint32_t *)((uint8_t *)&s_gpu + s_pk_at[k]) = v;
        if (c == PK_STORE)
            s_rs_stale = 1;
        break;
    case PK_OLD:
        nv2a_pb_exec_method(0, k * 4, v);
        break;
    case PK_ONCE:
        if (s_reg[k] != v || !(s_mark[k] & RM_DECODED)) {
            nv2a_pb_exec_method(0, k * 4, v);
            s_mark[k] |= RM_DECODED;
        }
        break;
    case PK_NOTE:
        if (!(s_mark[k] & RM_DECODED)) {        /* the first depth range control counts */
            nv2a_pb_exec_method(0, k * 4, v);
            s_mark[k] |= RM_DECODED;
            break;
        }
        if (s_reg[k] != v) {
            pk_reg(k, v);
            s_rs_stale = 1;
        }
        note_unhandled(k * 4, v);
        break;
    case PK_TEXTURE:
        if (s_reg[k] != v || !(s_mark[k] & RM_DECODED)) {
            pk_reg(k, v);
            tex_stage_method(k * 4, v);
            s_mark[k] |= RM_DECODED;
        }
        break;
    case PK_WINDOW:
        pk_reg(k, v);
        if (k < NV097_SET_WINDOW_CLIP_VERTICAL / 4)
            window_clip_write(s_gpu.win_h, k & 7, v, 1);
        else
            window_clip_write(s_gpu.win_v, k & 7, v, 2);
        break;
    case PK_ARRAY_AT:
        if (s_reg[k] != v || !(s_mark[k] & RM_DECODED)) {
            pk_reg(k, v);
            s_gpu.attr[k - NV097_SET_VERTEX_DATA_ARRAY_OFFSET / 4].offset =
                v < s_contig_bytes ? XBOX_CONTIG_BASE + v : dma_resolve(v);
            s_attr_moved = 1;
            s_mark[k] |= RM_DECODED;
        }
        break;
    case PK_ARRAY_FORMAT:
        if (s_reg[k] != v || !(s_mark[k] & RM_DECODED)) {
            uint32_t i = k - NV097_SET_VERTEX_DATA_ARRAY_FORMAT / 4, size = (v >> 4) & 0x0F;
            pk_reg(k, v);
            s_gpu.attr[i].type = v & 0x0F;
            s_gpu.attr[i].size = size == 7 ? 3 : size;      /* SIZE_3W */
            s_gpu.attr[i].stride = (v >> 8) & 0xFF;
            s_attr_stale |= 1u << i;
            s_mark[k] |= RM_DECODED;
        }
        break;
    case PK_VERTEX:
        pk_reg(k, v);
        if (!imm_vertex_method(k * 4, v))
            note_unhandled(k * 4, v);
        break;
    case PK_VSH:
        pk_reg(k, v);
        if (k == 0x1E9C / 4)
            nv2a_vsh_set_load_slot(v);
        else if (k == 0x1EA4 / 4)
            nv2a_vsh_set_constant_load(v);
        else if (k == 0x1EA0 / 4)
            nv2a_vsh_set_start_slot(v);
        else if (k == 0x1E98 / 4)
            nv2a_vsh_set_cxt_write(v);
        else
            nv2a_vsh_constant_component(k < 0x0A20 / 4 ? 57 : k < 0x0A50 / 4 ? 59
                                        : k < 0x0AF0 / 4 ? 56 : 58, k & 3, v);
        break;
    case PK_LIST:
        append_list(v);
        break;
    default:                                    /* PK_BEGIN_END */
        s_reg[k] = v;
        if (v) {
            s_gpu.prim = v;
            s_gpu.idx_count = s_gpu.idx_known = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
            s_gpu.imm_used = 0;
            break;
        }
        if (s_gpu.imm_count)
            draw_immediate();
        else if (s_gpu.inline_count)
            draw_inline_array();
        else
            draw_primitive();
        s_gpu.prim = 0;
        s_gpu.inline_count = 0;
        s_gpu.imm_count = 0;
        break;
    }
}

/* The n (at least one) words p for register k and, unless header w says one
 * method, those after it, which are all of k's class. */
static void pk_words(uint32_t w, uint32_t k, const uint32_t *p, uint32_t n)
{
    const uint32_t *end = p + n;

#define PK_EACH(cls) case cls: do pk_word(cls, k++, *p++); while (p < end); break
    switch (s_pk_class[k]) {
    PK_EACH(PK_STORE);
    PK_EACH(PK_STORE_RC);
    PK_EACH(PK_OLD);
    PK_EACH(PK_ONCE);
    PK_EACH(PK_NOTE);
    PK_EACH(PK_TEXTURE);
    PK_EACH(PK_WINDOW);
    PK_EACH(PK_ARRAY_AT);
    PK_EACH(PK_ARRAY_FORMAT);
    PK_EACH(PK_VSH);
    PK_EACH(PK_BEGIN_END);
    PK_EACH(PK_LIST);
#undef PK_EACH
    case PK_VERTEX:
        if (n > 1 && imm_compact() && imm_whole(k * 4, p, n))
            break;
        do pk_word(PK_VERTEX, k++, *p++); while (p < end);
        break;
    case PK_PROGRAM:
        pk_upload_regs(k, w & 0x40000000u, p, n);
        nv2a_vsh_program_words(p, n);
        break;
    case PK_CONSTANT:
        pk_upload_regs(k, w & 0x40000000u, p, n);
        nv2a_vsh_constant_words(p, n);
        break;
    case PK_INDEX16:
        s_reg[k] = p[n - 1];
        if (s_gpu.prim)
            append_indices16(p, n);
        break;
    case PK_INDEX32:
        s_reg[k] = p[n - 1];
        if (s_gpu.prim)
            append_indices32(p, n);
        break;
    case PK_ARRAYS:
        s_reg[k] = p[n - 1];
        if (s_gpu.prim)
            for (; p < end; p++)
                append_run(*p & 0x00FFFFFFu, (*p >> 24) + 1u);
        break;
    default:                                    /* PK_INLINE */
        s_reg[k] = p[n - 1];
        if (s_gpu.prim) {
            uint32_t room = NV_MAX_INLINE - s_gpu.inline_count;
            if (n > room)
                n = room;
            memcpy(s_gpu.inline_buf + s_gpu.inline_count, p, (size_t)n * 4);
            s_gpu.inline_count += n;
        }
        break;
    }
}

/* Executes the commands at p that are whole within `avail` words, up to the
 * first one that is not for here (see above). Returns the words they took;
 * 0: the first is not, nothing done. */
uint32_t nv2a_pb_exec_packets(const uint32_t *p, uint32_t avail)
{
    static int ready;
    const uint32_t *start = p, *stop = p + (avail < PK_WORDS ? avail : PK_WORDS);

    if (!packets_on() || !s_exec_inited || s_capture || s_ftrace == 2
            || g_nv2a_pb_same_stats > 0 || exec_verbose())
        return 0;
    if (!ready) {
        pk_init();
        ready = 1;
    }
    contig_look();
    while (p < stop) {
        uint32_t w = *p, k = (w >> 2) & 0x7FFu, c = s_pk_class[k], n;
        const uint32_t *next;

        if (w & 0xA003E003u)                    /* not a method of the 3D class */
            break;
        n = w >> 18;
        if (n == 1 && c < PK_PROGRAM) {         /* most commands: one register */
            uint32_t v;
            if (p + 2 > stop)
                break;
            v = p[1];                           /* once: the title may change a PK_NOP */
            if (c <= PK_NOP) {
                if (c == PK_SLOW || v)
                    break;
                pk_reg(k, 0);
                if (!nv2a_pb_exec_flip_pacing())
                    note_unhandled(NV097_NO_OPERATION, 0);
            } else {
                pk_word(c, k, v);
            }
            p += 2;
            continue;
        }
        n &= 0x7FFu;
        next = p + 1 + n;
        if (next > stop && (p != start || n >= avail))
            break;                              /* PUT has cut it, or it is for the next call */
        if (w & 0x40000000u) {
            if (n && c < PK_PROGRAM)
                break;
        } else if (n > s_pk_known[k]) {
            break;
        } else {
            while (n > s_pk_run[k]) {           /* over into other classes */
                uint32_t run = s_pk_run[k];
                pk_words(w, k, next - n, run);
                k += run;
                n -= run;
            }
        }
        if (n)
            pk_words(w, k, next - n, n);
        p = next;
    }
    return (uint32_t)(p - start);
}

/* Find where the title actually wrote its quad.
 *
 * The GPU is pointed at a buffer that stays zero, which says the data went
 * somewhere else -- and the only way to find somewhere else is to look for the
 * data. A screen-space quad for a 640x480 target contains 640.0f and 480.0f as
 * floats, which is a distinctive enough pair to search guest RAM for. Whatever
 * address that turns up is where the title's writes are landing, and the
 * difference from the programmed offset is the bug. */
static void find_quad_vertices(void)
{
    const uint32_t W = 0x44200000u;   /* 640.0f */
    const uint32_t H = 0x43F00000u;   /* 480.0f */
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for 640.0f/480.0f pairs...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 8 && hits < 12; i++) {
        if (ram[i] != W && ram[i] != H)
            continue;
        /* Both values within a few words of each other: a lone 640.0f is
         * common, the pair much less so. */
        {
            int has_w = 0, has_h = 0;
            uint32_t k;
            for (k = 0; k < 8; k++) {
                if (ram[i + k] == W) has_w = 1;
                if (ram[i + k] == H) has_h = 1;
            }
            if (!has_w || !has_h)
                continue;
        }
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 8; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 8;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none found -- the quad is not in RAM in"
                        " that form\n");
    fflush(stderr);
}

/* Locate NaN-filled transform matrices in guest RAM.
 *
 * A matrix arriving as NaN says the maths went wrong somewhere upstream, and
 * the only way to find where is to find the matrix and watch who writes it.
 * Three consecutive real-indefinite values is a distinctive enough signature:
 * ordinary data does not contain runs of 0xFFC00000. */
static void find_nan_matrices(void)
{
    const uint32_t NAN_NEG = 0xFFC00000u;
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for NaN matrices...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 20 && hits < 10; i++) {
        if (ram[i] != NAN_NEG || ram[i + 1] != NAN_NEG || ram[i + 2] != NAN_NEG)
            continue;
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 16;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none in RAM -- the NaNs are computed into"
                        " registers, not stored\n");
    fflush(stderr);
}

/* Print guest dwords named by RECOMP_PEEK, as hex and as float.
 *
 * Chasing a value backwards means reading it, and a value that is only wrong
 * for one frame in a thousand cannot be caught by stopping. Both
 * interpretations are printed because the question is usually "is this a
 * pointer or a number", and guessing wrong costs a run. */
static void peek_addresses(void)
{
    const char *spec = getenv("RECOMP_PEEK");
    char buf[256];
    char *tok, *ctx = NULL;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t va = (uint32_t)strtoul(tok, NULL, 0);
        uint32_t v;
        float f;
        if (va < 0x1000u || va >= 0x04000000u)
            continue;
        v = *(const uint32_t *)pb_host(va);
        memcpy(&f, &v, 4);
        fprintf(stderr, "  [PEEK] 0x%08X = %08X  (%g)\n", va, v, f);
    }
    fflush(stderr);
}

/* Walk a pointer chain and print every step.
 *
 * RECOMP_PEEK_CHAIN="0x1315A8,8,0x10,0" starts at that address, and for each
 * offset dereferences the current pointer and adds it. Following a chain by
 * hand costs one run per level; this costs one run for the whole chain, and
 * prints where it goes wrong when a level is null.
 */
static void peek_chain(void)
{
    const char *spec = getenv("RECOMP_PEEK_CHAIN");
    char buf[256], *tok, *ctx = NULL;
    uint32_t cur = 0;
    int step = 0;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;

    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t off = (uint32_t)strtoul(tok, NULL, 0);
        if (step == 0) {
            cur = off;
            fprintf(stderr, "  [CHAIN] start 0x%08X\n", cur);
        } else {
            if (cur < 0x1000u || cur + 4 >= 0x04000000u) {
                fprintf(stderr, "  [CHAIN] step %d: 0x%08X is not a guest"
                                " pointer -- chain ends\n", step, cur);
                return;
            }
            cur = *(const uint32_t *)pb_host(cur) + off;
            fprintf(stderr, "  [CHAIN] step %d: deref +0x%X -> 0x%08X\n",
                    step, off, cur);
        }
        step++;
    }
    if (cur >= 0x1000u && cur + 4 < 0x04000000u)
        fprintf(stderr, "  [CHAIN] final value at 0x%08X = 0x%08X\n",
                cur, *(const uint32_t *)pb_host(cur));
    fflush(stderr);
}

void nv2a_pb_exec_report(void)
{
    peek_addresses();
    peek_chain();
    if (getenv("RECOMP_FIND_NAN")) {
        /* Every report, not once: the matrix is fine early on and only turns
         * to NaN later, so a single scan at startup finds nothing and says
         * nothing. */
        find_nan_matrices();
    }
    if (getenv("RECOMP_FIND_QUAD")) {
        static int done;
        if (!done) { done = 1; find_quad_vertices(); }
    }
    int i, j;

    {
        /* Frames per second of guest time, from flips between reports. */
        static uint32_t last_flips;
        static unsigned long last_ms;
        unsigned long now = (unsigned long)(clock() * 1000.0 / CLOCKS_PER_SEC);
        if (last_ms && now > last_ms)
            fprintf(stderr, "[GPU] %.2f fps (%u flips)%c",
                    (s_gpu.flips - last_flips) * 1000.0 / (now - last_ms),
                    s_gpu.flips, 10);
        last_flips = s_gpu.flips;
        last_ms = now;
    }
    flip_hold_report();
    fprintf(stderr, "[GPU] surface 0x%08X pitch %u clip %ux%u+%u+%u"
                    " clears %u | %u unhandled methods (%d distinct)\n",
            s_gpu.color_offset, s_gpu.pitch, s_gpu.clip_w, s_gpu.clip_h,
            s_gpu.clip_x, s_gpu.clip_y, s_gpu.clears,
            s_gpu.unhandled_total, s_unhandled_count);
    fprintf(stderr, "[GPU] draws %u (%u of %u looked at with coordinates), %u indices;"
                    " x %.1f..%.1f  y %.1f..%.1f\n",
            s_gpu.draws, s_gpu.nonzero_draws, s_gpu.looked, s_gpu.verts,
            s_gpu.min_x, s_gpu.max_x, s_gpu.min_y, s_gpu.max_y);
    /* One picture per report rather than per clear: a title clears hundreds of
     * times a second and nobody wants that many files. */
    if (!s_flip_dumping)
        dump_surface_bmp();

    /* Drawn and skipped separately: "nothing appeared" and "every batch needed
     * a vertex program we do not run" look identical on screen, and only one
     * of them means the rasteriser is broken. */
    fprintf(stderr, "[GPU] brightest pixel written 0x%08X\n", s_gpu.pixel_max);
    fprintf(stderr, "[GPU] %llu pixels written; draw surface 0x%08X"
                    " -> 0x%08X, clear surface 0x%08X -> 0x%08X\n",
            (unsigned long long)s_gpu.pixels, s_gpu.drawn_offset,
            dma_resolve(s_gpu.drawn_offset), s_gpu.color_offset,
            dma_resolve(s_gpu.color_offset));
    fprintf(stderr, "[GPU] rasterised %u triangles; %u batches skipped as not"
                    " screen-space, %u triangles fully off-surface\n",
            s_gpu.tris_drawn, s_gpu.batches_untransformed,
            s_gpu.tris_skipped_offscreen);
    fprintf(stderr, "[GPU] vertex programs: %u batches, %u vertices;"
                    " %u triangles dropped behind the eye\n",
            s_gpu.batches_program, s_gpu.verts_program, s_gpu.tris_behind);
    if (s_gpu.batches_ffp)
        fprintf(stderr, "[GPU] fixed-function transform: %u batches\n",
                s_gpu.batches_ffp);
    fprintf(stderr, "[GPU]   of the rest: %u degenerate/NaN, %u off-surface,"
                    " %u drawn; pixels %llu written, %llu depth-failed;"
                    " x %.0f..%.0f y %.0f..%.0f z %g..%g\n",
            s_gpu.xf_degenerate, s_gpu.xf_offscreen, s_gpu.xf_drawn,
            (unsigned long long)s_gpu.xf_pixels,
            (unsigned long long)s_gpu.xf_depth_fail,
            s_gpu.xf_min[0], s_gpu.xf_max[0], s_gpu.xf_min[1], s_gpu.xf_max[1],
            s_gpu.xf_min[2], s_gpu.xf_max[2]);
    {
        fprintf(stderr, "[GPU]   blend pairs (src/dst):");
        for (j = 0; j < s_gpu.blend_npairs; j++)
            fprintf(stderr, " %X/%X", s_gpu.blend_pairs[j] >> 16,
                    s_gpu.blend_pairs[j] & 0xFFFF);
        fputc(10, stderr);
        fprintf(stderr, "[GPU]   program attribute formats (slot:type/size):");
        for (j = 0; j < s_gpu.xf_nfmt; j++)
            fprintf(stderr, " v%u:%u/%u", s_gpu.xf_fmt[j] >> 8,
                    s_gpu.xf_fmt[j] & 15, (s_gpu.xf_fmt[j] >> 4) & 15);
        fprintf(stderr, "\n");
    }

    /* And of the batches that did rasterise, how many sampled anything. A menu
     * that draws its background from one texture and its text from another
     * shows both as flat colour if either half is missing, so the split is
     * what says which half. */
    fprintf(stderr, "[GPU] batches: %u textured, %u with no texcoords,"
                    " %u with texcoords but no usable stage\n",
            s_gpu.batches_textured, s_gpu.batches_no_uv, s_gpu.batches_no_tex);
    /* Each texture once, in the report after its first use: the whole list was
     * half of the report's lines, printed on the thread that draws. */
    for (i = s_tex_use_told; i < s_tex_use_count; i++)
        fprintf(stderr, "  [TEXUSE] 0x%08X %ux%u fmt 0x%02X%s: %u batches\n",
                s_tex_use[i].offset, s_tex_use[i].width, s_tex_use[i].height,
                s_tex_use[i].color,
                d3d8_format_dxt_block_bytes(s_tex_use[i].color) ? " dxt"
                    : d3d8_format_is_swizzled(s_tex_use[i].color) ? " swz" : " lin",
                s_tex_use[i].batches);
    s_tex_use_told = s_tex_use_count;

    if (getenv("RECOMP_TEX_STATE")) {
        uint32_t k;
        for (k = 0; k < sizeof s_tex_set / sizeof s_tex_set[0]; k++)
            if (s_tex_set[k])
                fprintf(stderr, "  [TEX] 0x%04X = 0x%08X\n",
                        (unsigned)(NV_TEX_FIRST + k * 4), s_tex_reg[k]);
    }

    /* Top ten by frequency: selection sort over a small table, once every few
     * seconds, is not worth a better algorithm.
     *
     * RECOMP_PB_UNHANDLED_ALL lists every one instead. Ten is the right
     * default -- the tail is a long list of state registers nobody needs to
     * read -- but when a title stops and the question is which method it
     * stopped on, the answer is as likely to be the one seen twice as the
     * one seen a thousand times, and ten hides it. */
    {
        int shown = getenv("RECOMP_PB_UNHANDLED_ALL") ? s_unhandled_count : 10;
    for (i = 0; i < shown && i < s_unhandled_count; i++) {
        int best = i;
        for (j = i + 1; j < s_unhandled_count; j++)
            if (s_unhandled[j].count > s_unhandled[best].count)
                best = j;
        if (best != i) {
            PbUnhandled t = s_unhandled[i];
            s_unhandled[i] = s_unhandled[best];
            s_unhandled[best] = t;
        }
        {
            /* The value as well as the count. A method nobody decoded is
             * a guess until you see what it carried: screen coordinates,
             * a 0..1 texcoord and a packed colour are told apart at a
             * glance, and that is what says which vertex encoding a title
             * is using. */
            union { uint32_t u; float f; } v;
            v.u = s_unhandled[i].last_param;
            fprintf(stderr, "  [GPU]   0x%04X x%-8u last=0x%08X (%.4f)\n",
                    s_unhandled[i].method, s_unhandled[i].count,
                    v.u, v.f);
        }
    }
    }
    for (i = 0; i < s_unhandled_count; i++)       /* the sort moved them */
        s_unhandled_slot[(s_unhandled[i].method & 0x1FFC) / 4] = (uint16_t)(i + 1);
    fflush(stderr);
}
