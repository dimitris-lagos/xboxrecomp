/*
 * The NV2A executor's OpenGL back end (nv2a_gpu_backend.h). See nv2a_gl.h.
 *
 * Phase G1: render targets, clear, flip, render state, textures and the CPU
 * vertex path.
 *
 * Targets. One framebuffer object per guest colour surface where the card has
 * them (EXT_framebuffer_object with packed depth and stencil), all in one
 * context, so a change of target does not leave it. Older cards get pbuffers,
 * as follows.
 *
 * One pbuffer per guest colour surface (with depth and stencil when
 * the surface has a zeta buffer), power-of-two sized, all drawn with one
 * context (they share a pixel format), which shares its objects with the
 * window's context. A target is sampled in place through
 * WGL_ARB_render_texture; its image is released before the next draw into it.
 *
 * Orientation. Guest row y is GL row y (row 0 at the bottom of the pbuffer),
 * so a target sampled as a texture and a decoded texture (row 0 uploaded
 * first) agree with the guest's coordinates; the flip shows the image upside
 * down onto the window, which puts row 0 at the top. The winding a guest
 * triangle has on screen is therefore mirrored in GL's frame.
 *
 * Vertices. Phase G1 draws what the CPU path computes (nv2a_d3d9_verts.c:
 * surface pixels, depth / zmax, 1/w), as (x w, y w, z w, w) under an
 * orthographic projection, so attributes interpolate perspective-correctly.
 * Depth outside [0, 1] is clamped when the title asked for clamping
 * (GL_DEPTH_CLAMP, NV_depth_clamp / OpenGL 3.2) instead of clipped.
 *
 * Combiners. Phase G1: stage 0 times the diffuse colour (GL_MODULATE), or the
 * diffuse colour alone. A stage in a depth format (a shadow map) reads lit.
 */
#if defined(_WIN32)
#include <windows.h>
#include <ddraw.h>
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_gl.h"
#include "frame_times.h"
#include "settings_menu.h"
#include "platform/host_time.h"
#include "platform/recomp_log.h"     /* recomp_log_on: who reads the timing */
#include "platform/recomp_settings.h"
#include "nv2a_d3d9_verts.h"     /* the CPU vertex path (API independent) */
#include "nv2a_combiner.h"       /* nv2a_rc_eval: stage 0 from the combiners */
#include "nv2a_ffp_vsh.h"       /* the fixed-function unit as one of them */
#include "nv2a_d3d9_vs11.h"      /* the vertex programs, translated once for both APIs */
#include "nv2a_res_scale.h"
#include "nv2a_index_pack.h"
#include "nv2a_gl_rcfp.h"        /* the combiners as ARB fragment programs */
#include "nv2a_gl_nvemu.h"       /* NV_register_combiners on a PC without them */
#include "pvideo_scanout.h"      /* the video overlay, composed on the CPU */
#include "guest_dirty.h"         /* texture cache: re-decode what the title wrote */
#include "../nv2a/nv2a_mmio_hook.h"   /* nv2a_hook_pvideo_snapshot / _consume */
#include "xbox_memory_layout.h"  /* xbox_GuestHostAddress */
extern uint32_t g_xbox_contig_size;
extern ptrdiff_t xbox_GetMemoryOffset(void);
#include <math.h>
#include <xmmintrin.h>

/* ---- OpenGL and WGL names beyond OpenGL 1.1 ------------------------------ */

#define GL_CLAMP_TO_EDGE            0x812F
#define GL_CLAMP_TO_BORDER          0x812D
#define GL_MIRRORED_REPEAT          0x8370
#define GL_TEXTURE_RECTANGLE        0x84F5
#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP         0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#endif
#ifndef GL_TEXTURE_3D
#define GL_TEXTURE_3D               0x806F
#define GL_TEXTURE_WRAP_R           0x8072
#endif
#define GL_TEXTURE_BINDING_3D       0x806A
#define GL_TEXTURE_DEPTH            0x8071
#define GL_MAX_3D_TEXTURE_SIZE      0x8073
#define GL_DEPTH_CLAMP              0x864F
#define GL_BGRA                     0x80E1
#define GL_FUNC_ADD                 0x8006
#define GL_COMBINE                  0x8570
#define GL_COMBINE_RGB              0x8571
#define GL_COMBINE_ALPHA            0x8572
#define GL_SOURCE0_RGB              0x8580
#define GL_SOURCE1_RGB              0x8581
#define GL_SOURCE0_ALPHA            0x8588
#define GL_SOURCE1_ALPHA            0x8589
#define GL_OPERAND0_RGB             0x8590
#define GL_OPERAND1_RGB             0x8591
#define GL_OPERAND0_ALPHA           0x8598
#define GL_OPERAND1_ALPHA           0x8599
#define GL_CONSTANT                 0x8576
#define GL_PRIMARY_COLOR            0x8577
#define GL_VERTEX_PROGRAM_ARB       0x8620
#define GL_FRAGMENT_PROGRAM_ARB     0x8804
#define GL_TEXTURE0_ARB             0x84C0
#define GL_PROGRAM_FORMAT_ASCII_ARB 0x8875
#define GL_PROGRAM_ERROR_POSITION_ARB 0x864B
#define GL_PROGRAM_ERROR_STRING_ARB 0x8874

#define WGL_DRAW_TO_PBUFFER_ARB     0x202D
#define WGL_SUPPORT_OPENGL_ARB      0x2010
#define WGL_ACCELERATION_ARB        0x2003
#define WGL_FULL_ACCELERATION_ARB   0x2027
#define WGL_PIXEL_TYPE_ARB          0x2013
#define WGL_TYPE_RGBA_ARB           0x202B
#define WGL_RED_BITS_ARB            0x2015
#define WGL_GREEN_BITS_ARB          0x2017
#define WGL_BLUE_BITS_ARB           0x2019
#define WGL_ALPHA_BITS_ARB          0x201B
#define WGL_DEPTH_BITS_ARB          0x2022
#define WGL_STENCIL_BITS_ARB        0x2023
#define WGL_DOUBLE_BUFFER_ARB       0x2011
#define WGL_BIND_TO_TEXTURE_RGBA_ARB 0x2071
#define WGL_TEXTURE_FORMAT_ARB      0x2072
#define WGL_TEXTURE_TARGET_ARB      0x2073
#define WGL_TEXTURE_RGBA_ARB        0x2076
#define WGL_TEXTURE_2D_ARB          0x207A
#define WGL_FRONT_LEFT_ARB          0x2083
#define WGL_TEXTURE_CUBE_MAP_ARB    0x2078
#define WGL_CUBE_MAP_FACE_ARB       0x207C
#define WGL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB 0x207D
#define GL_ARRAY_BUFFER_ARB         0x8892
#define GL_STATIC_DRAW_ARB          0x88E4
#define GL_ELEMENT_ARRAY_BUFFER_ARB 0x8893
#define GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB 0x88B6

DECLARE_HANDLE(HPBUFFERARB);
typedef BOOL (WINAPI *PFNCHOOSEPF)(HDC, const int *, const FLOAT *, UINT, int *, UINT *);
typedef HPBUFFERARB (WINAPI *PFNCREATEPB)(HDC, int, int, int, const int *);
typedef HDC (WINAPI *PFNGETPBDC)(HPBUFFERARB);
typedef int (WINAPI *PFNRELEASEPBDC)(HPBUFFERARB, HDC);
typedef BOOL (WINAPI *PFNDESTROYPB)(HPBUFFERARB);
typedef BOOL (WINAPI *PFNBINDTEXIMAGE)(HPBUFFERARB, int);
typedef BOOL (WINAPI *PFNRELEASETEXIMAGE)(HPBUFFERARB, int);
typedef BOOL (WINAPI *PFNSETPBATTRIB)(HPBUFFERARB, const int *);
typedef void (APIENTRY *PFNBUFFERDATA)(GLenum, ptrdiff_t, const void *, GLenum);
typedef void (APIENTRY *PFNDRAWRANGE)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *);
typedef void (APIENTRY *PFNPROGRAMIV)(GLenum, GLenum, GLint *);
typedef void (APIENTRY *PFNBLENDEQ)(GLenum);
typedef void (APIENTRY *PFNBLENDCOLOR)(GLclampf, GLclampf, GLclampf, GLclampf);
typedef void (APIENTRY *PFNGENPROGRAMS)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNDELPROGRAMS)(GLsizei, const GLuint *);
typedef void (APIENTRY *PFNBINDPROGRAM)(GLenum, GLuint);
typedef void (APIENTRY *PFNPROGRAMSTRING)(GLenum, GLenum, GLsizei, const void *);
typedef void (APIENTRY *PFNPROGRAMLOCAL4FV)(GLenum, GLuint, const GLfloat *);
typedef void (APIENTRY *PFNATTRIBPOINTER)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (APIENTRY *PFNATTRIBARRAY)(GLuint);
typedef void (APIENTRY *PFNATTRIB4FV)(GLuint, const GLfloat *);
typedef void (APIENTRY *PFNACTIVETEX)(GLenum);

static PFNCHOOSEPF        p_wglChoosePixelFormatARB;
static PFNCREATEPB        p_wglCreatePbufferARB;
static PFNGETPBDC         p_wglGetPbufferDCARB;
static PFNRELEASEPBDC     p_wglReleasePbufferDCARB;
static PFNDESTROYPB       p_wglDestroyPbufferARB;
static PFNBINDTEXIMAGE    p_wglBindTexImageARB;
static PFNRELEASETEXIMAGE p_wglReleaseTexImageARB;
static PFNSETPBATTRIB     p_wglSetPbufferAttribARB;
static PFNDRAWRANGE       p_glDrawRangeElements;
static PFNPROGRAMIV       p_glGetProgramivARB;
static PFNBLENDEQ         p_glBlendEquation;
static PFNBLENDCOLOR      p_glBlendColor;
static PFNGENPROGRAMS     p_glGenProgramsARB;
static PFNDELPROGRAMS     p_glDeleteProgramsARB;
static PFNBINDPROGRAM     p_glBindProgramARB;
static PFNPROGRAMSTRING   p_glProgramStringARB;
static PFNPROGRAMLOCAL4FV p_glProgramLocalParameter4fvARB;
static PFNATTRIBPOINTER   p_glVertexAttribPointerARB;
static PFNATTRIBARRAY     p_glEnableVertexAttribArrayARB;
static PFNATTRIBARRAY     p_glDisableVertexAttribArrayARB;
static PFNATTRIB4FV      p_glVertexAttrib4fvARB;
static int s_attr_bgra;                 /* EXT/ARB_vertex_array_bgra: D3DCOLOR read as it is */
static int s_vp;                        /* ARB_vertex_program usable */
static PFNACTIVETEX       p_glActiveTextureARB;
typedef void (APIENTRY *PFNGENOBJ)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNDELOBJ)(GLsizei, const GLuint *);
typedef void (APIENTRY *PFNBINDOBJ)(GLenum, GLuint);
typedef void (APIENTRY *PFNFBOTEX)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (APIENTRY *PFNFBORB)(GLenum, GLenum, GLenum, GLuint);
typedef void (APIENTRY *PFNRBSTORAGE)(GLenum, GLenum, GLsizei, GLsizei);
typedef GLenum (APIENTRY *PFNFBOSTATUS)(GLenum);
static PFNGENOBJ    p_glGenFramebuffers, p_glGenRenderbuffers;
static PFNDELOBJ    p_glDeleteFramebuffers, p_glDeleteRenderbuffers;
static PFNBINDOBJ   p_glBindFramebuffer, p_glBindRenderbuffer;
static PFNGENOBJ    p_glGenBuffersARB;
static PFNDELOBJ    p_glDeleteBuffersARB;
static PFNBINDOBJ   p_glBindBufferARB;
static PFNBUFFERDATA p_glBufferDataARB;
static int s_vbo;                       /* vertices kept in the card's buffers */
static PFNFBOTEX    p_glFramebufferTexture2D;
static PFNFBORB     p_glFramebufferRenderbuffer;
static PFNRBSTORAGE p_glRenderbufferStorage;
static PFNFBOSTATUS p_glCheckFramebufferStatus;
static int s_fbo;                       /* targets are framebuffer objects, not pbuffers */
#define FBO_FRAMEBUFFER       0x8D40
#define FBO_RENDERBUFFER      0x8D41
#define FBO_COLOR0            0x8CE0
#define FBO_DEPTH             0x8D00
#define FBO_STENCIL           0x8D20
#define FBO_COMPLETE          0x8CD5
#define FBO_DEPTH24_STENCIL8  0x88F0
static int s_fp;                        /* ARB_fragment_program usable */
static int s_nvrc;                      /* NV_register_combiners + 2 usable */
static int s_nvemu;                     /* those emulated (RECOMP_NV2A_GL_NVRC=emu) */
static void nvrc_load(const char *ext);
/* NV_texture_shader: the stages' lookups as the NV2A's texture shader
 * (pass-through of the coordinates; later the dot-product modes) */
static int s_nvts;
/* RECOMP_NV2A_GL_ALT=<seconds>[:<vertex program hash>] (diagnosis on a PC
 * that cannot be tested here): in turn for that long each, 0 as usual, 1 that
 * vertex program on the CPU, 2 that program with oPos.z = 0 and oPos.w = 1
 * (no near-plane clipping), 3 that program with a white opaque colour. The
 * phase is in the screenshot's name. -1: off. */
static int s_alt = -1;
static unsigned long s_alt_vp;
static void alt_update(void)
{
    static DWORD ms, t0;
    static int init;
    if (!init) {
        const char *v = getenv("RECOMP_NV2A_GL_ALT");
        init = 1;
        if (v && atoi(v) > 0) {
            const char *c = strchr(v, ':');
            ms = (DWORD)atoi(v) * 1000u;
            s_alt_vp = c ? strtoul(c + 1, NULL, 16) : 0;
            t0 = GetTickCount();
        }
    }
    if (ms)
        s_alt = (int)(((GetTickCount() - t0) / ms) & 3);
}

/* ---- state --------------------------------------------------------------- */

typedef struct {
    uint32_t    color_va, zeta_va, zeta_format;
    uint32_t    width, height;          /* the guest surface */
    uint32_t    pw, ph;                 /* the drawable (powers of two), in guest pixels */
    uint32_t    tw, th;                 /* its real size: pw, ph at the internal resolution */
    uint32_t    aax, aay;               /* the title's anti-aliasing that size allows for */
    GLuint      fbo, rb;                /* framebuffer object, its depth and stencil */
    HPBUFFERARB pb;                     /* or the pbuffer */
    HDC         dc;
    GLuint      tex;                    /* the texture its image binds to */
    int         bound;                  /* its image is bound to tex */
    uint64_t    last_used;
    uint64_t    drawn;                  /* when it was last drawn or cleared (s_clock) */
    uint32_t    drawn_frame;            /* and in which frame */
    struct GlCube *cube;                /* a face of a cube map pbuffer (its pb, dc, tex) */
    uint32_t    face;
    uint32_t    tparm, tborder;         /* tex's parameters as set last (tex_params) */
    uint32_t    draws, indices;         /* drawn into it since the last cost lines */
} GlTarget;

/* The six surfaces a title draws a cube map's faces into, as one pbuffer whose
 * image is the cube map: no copies (33 ms a face on a GeForce4). */
typedef struct GlCube {
    uint32_t    va, stride, size;       /* face 0, the next face, the edge */
    HPBUFFERARB pb;
    HDC         dc;
    GLuint      tex;
    int         bound, face;            /* image bound to tex; face drawn into */
    uint32_t    faces, drawn_frame;     /* targets that are its faces; last drawn in */
    uint32_t    tparm, tborder;
} GlCube;
#define MAX_CUBES 4
static GlCube s_cubes[MAX_CUBES];

#define MAX_TARGETS 64
static GlTarget s_targets[MAX_TARGETS];
static uint32_t s_num_targets;
static GlTarget *s_current;             /* drawable the targets' context is on */
static uint64_t s_clock;
static uint32_t s_geom_bytes, s_vb_hits, s_vb_uploads, s_vb_clients;   /* per 10 s */
static uint32_t s_vb_total, s_same_state, s_cube_binds;

/* What the targets' context holds, so that nothing is set twice: every call a
 * GeForce4's driver is spared counts at two thousand draws a frame. Whoever
 * sets something behind these says so (ctx_forget). */
static struct {
    int      unit;                      /* the active texture unit */
    GLenum   target[4];
    GLuint   tex[4];
    int      state_ok;                  /* apply_state's work still stands ... */
    int      state_known;               /* and it came from a render state */
    uint32_t state_gen, zeta_va, zeta_format;       /* ... for these */
    const GlTarget *state_t;
    int      scissor;                   /* -1 unknown, 0 off, 1 the rectangle below */
    uint32_t sx, sy, sw, sh;
    int      vp_on;
    GLuint   vp, vbo;
    uint32_t arrays;                    /* vertex attribute arrays enabled */
    struct {
        const void *p;
        GLuint   vbo;
        GLint    size;
        GLenum   type;
        GLsizei  stride;
        int      norm, ok;
    } ptr[16];                          /* where each attribute's array is */
    int      rc_on;                     /* the register combiners are in use */
    GLint    shader_op[4];
    uint32_t stages_gen, stages_epoch, stages_frame;    /* textures bound for these */
    const GlTarget *stages_t;
} s_ctx;

static void ctx_forget(void)
{
    s_ctx.unit = -1;
    memset(s_ctx.target, 0, sizeof s_ctx.target);
    memset(s_ctx.tex, 0, sizeof s_ctx.tex);
    s_ctx.state_ok = 0;
    s_ctx.scissor = -1;
    s_ctx.stages_gen = 0;
}

static void ctx_forget_textures(void)
{
    memset(s_ctx.target, 0, sizeof s_ctx.target);
    memset(s_ctx.tex, 0, sizeof s_ctx.tex);
    s_ctx.stages_gen = 0;
}

static int s_rc_diff = -1;      /* RECOMP_NV2A_GL_NVRC_DIFF: send only what changed */
static uint32_t s_unit_sets, s_tex_binds, s_tex_parms, s_shader_ops;    /* calls of a 10 s report */

static void unit_set(int i)
{
    if (s_ctx.unit != i && p_glActiveTextureARB)
        p_glActiveTextureARB(GL_TEXTURE0_ARB + i), s_unit_sets++;
    s_ctx.unit = i;
}

static void tex_bind(GLenum target, GLuint tex)
{
    int u = s_ctx.unit;
    if (u < 0) {
        unit_set(0);
        u = 0;
    }
    if (s_ctx.target[u] == target && s_ctx.tex[u] == tex)
        return;
    glBindTexture(target, tex);
    s_tex_binds++;
    s_ctx.target[u] = target;
    s_ctx.tex[u] = tex;
}

static void scissor_off(void)
{
    if (s_ctx.scissor != 0)
        glDisable(GL_SCISSOR_TEST);
    s_ctx.scissor = 0;
}

/* In guest pixels of the current drawable. */
static void scissor_on(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (s_current && (s_current->tw != s_current->pw || s_current->th != s_current->ph)) {
        const float rx = (float)s_current->tw / (float)s_current->pw;
        const float ry = (float)s_current->th / (float)s_current->ph;
        const uint32_t x1 = (uint32_t)((float)(x + w) * rx + 0.5f);
        const uint32_t y1 = (uint32_t)((float)(y + h) * ry + 0.5f);
        x = (uint32_t)((float)x * rx + 0.5f);
        y = (uint32_t)((float)y * ry + 0.5f);
        w = x1 - x;
        h = y1 - y;
    }
    if (s_ctx.scissor == 1 && s_ctx.sx == x && s_ctx.sy == y && s_ctx.sw == w && s_ctx.sh == h)
        return;
    if (s_ctx.scissor != 1)
        glEnable(GL_SCISSOR_TEST);
    glScissor((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h);
    s_ctx.scissor = 1;
    s_ctx.sx = x; s_ctx.sy = y; s_ctx.sw = w; s_ctx.sh = h;
}
static void fixed_function(void);       /* programs, combiners and arrays off */
static void arrays_set(uint32_t want);

static HWND  s_window_req, s_window, s_hidden;
static HDC   s_wdc;                     /* the window's (or hidden window's) DC */
static HGLRC s_wrc;                     /* its context: present, object root */
static HGLRC s_prc;                     /* the targets' context */
static int   s_pbuf_pf;                 /* the pbuffers' pixel format */
static int   s_inited, s_failed, s_registered, s_presenting;
static int   s_depth_clamp, s_rect_tex;
static int   s_s3tc;                    /* the card takes DXT blocks as they are */
static int   s_cube_tex;                /* cube maps; without them, face 0 as a 2D image */
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
typedef void (APIENTRY *PFNCTEXIMAGE)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
typedef void (APIENTRY *PFNCTEXSUBIMAGE)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void *);
static PFNCTEXIMAGE p_glCompressedTexImage2D;
static PFNCTEXSUBIMAGE p_glCompressedTexSubImage2D;
typedef void (APIENTRY *PFNTEXIMAGE3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
typedef void (APIENTRY *PFNTEXSUBIMAGE3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *);
static PFNTEXIMAGE3D p_glTexImage3D;
static PFNTEXSUBIMAGE3D p_glTexSubImage3D;
static int   s_vol_tex;                 /* volumes; without them, the first slice as a 2D image */
static int   s_vol_npot;                /* of any size, not only powers of two */
static GLint s_vol_max;                 /* the longest side */
static GLuint s_lit_tex;
static Nv2aGlTexDecoder s_tex_decoder;
static uint32_t s_last_draw_va;

/* statistics, every 10 s */
static DWORD    s_stats_tick;
static uint32_t s_dxt_uploads, s_cube_uploads, s_vol_uploads;
static uint32_t s_draws, s_tris, s_clears, s_flips, s_decodes, s_tex_draws, s_rt_samples;
static uint32_t s_shadow_lit, s_frame_no;

/* ---- the card's memory ----------------------------------------------------
 * OpenGL 1.5 does not tell how much there is; DirectDraw does, and on
 * Windows XP also how much is free. RECOMP_NV2A_GL_VIDMEM_MB=<n>: take it
 * as n MB. */
static uint32_t s_vidmem_mb;

static int vidmem_read(DWORD caps, DWORD *total, DWORD *avail)
{
    typedef HRESULT (WINAPI *PFNDDCREATE)(GUID *, void **, REFIID, IUnknown *);
    static const GUID iid7 = { 0x15e65ec0, 0x3b9c, 0x11d2, { 0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b } };
    static IDirectDraw7 *dd;
    static int asked;
    DDSCAPS2 c;

    if (!asked) {
        HMODULE m = LoadLibraryA("ddraw.dll");
        PFNDDCREATE make = m ? (PFNDDCREATE)GetProcAddress(m, "DirectDrawCreateEx") : NULL;
        asked = 1;
        if (!make || FAILED(make(NULL, (void **)&dd, &iid7, NULL)))
            dd = NULL;
        else
            dd->lpVtbl->SetCooperativeLevel(dd, NULL, DDSCL_NORMAL);
    }
    memset(&c, 0, sizeof c);
    c.dwCaps = DDSCAPS_VIDEOMEMORY | caps;
    *total = *avail = 0;
    return dd && SUCCEEDED(dd->lpVtbl->GetAvailableVidMem(dd, &c, total, avail));
}

static void vidmem_report(void)
{
    DWORD lt, lf, at, af;
    if (vidmem_read(DDSCAPS_LOCALVIDMEM, &lt, &lf) && vidmem_read(DDSCAPS_NONLOCALVIDMEM, &at, &af))
        fprintf(stderr, "  [NV2A-GL] the card's memory: %lu KB free of %lu; AGP %lu KB free of %lu\n",
                (unsigned long)(lf >> 10), (unsigned long)(lt >> 10), (unsigned long)(af >> 10),
                (unsigned long)(at >> 10));
}

static void vidmem_init(void)
{
    const char *e = getenv("RECOMP_NV2A_GL_VIDMEM_MB");
    DWORD total, avail;
    vidmem_report();
    if (e && atoi(e) > 0)
        s_vidmem_mb = (uint32_t)atoi(e);
    else if (vidmem_read(DDSCAPS_LOCALVIDMEM, &total, &avail))
        s_vidmem_mb = (uint32_t)(total >> 20);
}

/* A card of 64 MB (the desktop's share is missing from the total). */
static int vidmem_small(void)
{
    return s_vidmem_mb && s_vidmem_mb <= 80;
}


/* ---- context ------------------------------------------------------------- */

static LRESULT CALLBACK hidden_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcA(h, m, w, l);
}

static int window_pixel_format(HDC dc)
{
    PIXELFORMATDESCRIPTOR pfd;
    int pf;
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pf = ChoosePixelFormat(dc, &pfd);
    {
        /* The driver's choice (a depth-less format of a GeForce4 under
         * Windows XP took 7-10 s a swap there): logged, for a window that
         * is slow or full screen. */
        DescribePixelFormat(dc, pf, sizeof pfd, &pfd);
        fprintf(stderr, "  [NV2A-GL] window pixel format %d: colour %d, alpha %d, depth %d, stencil %d%s\n",
                pf, pfd.cColorBits, pfd.cAlphaBits, pfd.cDepthBits, pfd.cStencilBits,
                (pfd.dwFlags & PFD_GENERIC_FORMAT) ? ", in software" : "");
    }
    if (!pf || !SetPixelFormat(dc, pf, &pfd))
        return 0;
    return pf;
}

static int has_ext(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *p = list;
    while (p && (p = strstr(p, name)) != NULL) {
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0))
            return 1;
        p += n;
    }
    return 0;
}

/* Volume textures: OpenGL 1.2 or GL_EXT_texture3D. The register combiners'
 * path chooses each unit's lookup through the texture shader, which has 3D
 * ones only with NV_texture_shader2: without it a volume there stays its
 * first slice. RECOMP_NV2A_GL_VOLUME=0: the first slice (comparison). */
static void volume_load(const char *ext, int shader, int shader2)
{
    const char *e = getenv("RECOMP_NV2A_GL_VOLUME"), *v = (const char *)glGetString(GL_VERSION);
    const double version = v ? atof(v) : 0.0;

    p_glTexImage3D = (PFNTEXIMAGE3D)wglGetProcAddress("glTexImage3D");
    if (!p_glTexImage3D)
        p_glTexImage3D = (PFNTEXIMAGE3D)wglGetProcAddress("glTexImage3DEXT");
    p_glTexSubImage3D = (PFNTEXSUBIMAGE3D)wglGetProcAddress("glTexSubImage3D");
    if (!p_glTexSubImage3D)
        p_glTexSubImage3D = (PFNTEXSUBIMAGE3D)wglGetProcAddress("glTexSubImage3DEXT");
    s_vol_tex = !(e && e[0] == '0') && p_glTexImage3D && p_glTexSubImage3D
                && (version >= 1.2 || has_ext(ext, "GL_EXT_texture3D")) && (!shader || shader2);
    s_vol_npot = version >= 2.0 || has_ext(ext, "GL_ARB_texture_non_power_of_two");
    if (s_vol_tex)
        glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &s_vol_max);
}

/* The stage's image goes to the card with all its slices. */
static int volume_whole(const Nv2aGpuTexture *tx)
{
    const uint32_t w = tx->width, h = tx->height, d = tx->depth, max = (uint32_t)s_vol_max;

    return s_vol_tex && d > 1 && !tx->cube && tx->normalized && w <= max && h <= max && d <= max
           && (s_vol_npot || !((w & (w - 1)) | (h & (h - 1)) | (d & (d - 1))));
}

/* The internal resolution (nv2a_res_scale.h). Coordinates stay in guest pixels
 * everywhere (the projection, the vertex programs' conversion, the texture
 * scales use pw, ph); only the viewport, scissors, copies and reads know the
 * real size. Needs framebuffer objects and their blit: cards with pbuffers
 * draw at the guest's size. */
static Nv2aResScale s_res = { 1.0f, 1.0f, 2048 };
typedef void (APIENTRY *PFNBLITFB)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
static PFNBLITFB p_glBlitFramebuffer;
#define FBO_READ 0x8CA8
#define FBO_DRAW 0x8CA9

static void res_init(const char *ext)
{
    GLint max_tex = 2048;

    if (s_fbo && has_ext(ext, "GL_EXT_framebuffer_blit"))
        p_glBlitFramebuffer = (PFNBLITFB)wglGetProcAddress("glBlitFramebufferEXT");
    if (!nv2a_res_scale_env(&s_res))
        return;
    if (!p_glBlitFramebuffer) {
        s_res.x = s_res.y = 1.0f;
        fprintf(stderr, "  [NV2A-GL] no internal resolution without framebuffer objects and their blit:"
                " the title's own sizes\n");
        return;
    }
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    s_res.max = (uint32_t)max_tex;
    fprintf(stderr, "  [NV2A-GL] internal resolution: guest sizes x %.3f wide, x %.3f high, less on an axis"
            " the title anti-aliases itself\n", s_res.x, s_res.y);
}

/* The window context (on a hidden window until the real one arrives), the
 * WGL entry points and the pbuffers' pixel format. */
static void fbo_load(const char *ext)
{
    /* RECOMP_NV2A_GL_FBO=0: pbuffers even where the card has framebuffer
     * objects (comparison; what a GeForce3 or 4 runs) */
    const char *e = getenv("RECOMP_NV2A_GL_FBO");
    if ((e && e[0] == '0') || !has_ext(ext, "GL_EXT_framebuffer_object")
        || !has_ext(ext, "GL_EXT_packed_depth_stencil"))
        return;
    p_glGenFramebuffers = (PFNGENOBJ)wglGetProcAddress("glGenFramebuffersEXT");
    p_glDeleteFramebuffers = (PFNDELOBJ)wglGetProcAddress("glDeleteFramebuffersEXT");
    p_glBindFramebuffer = (PFNBINDOBJ)wglGetProcAddress("glBindFramebufferEXT");
    p_glGenRenderbuffers = (PFNGENOBJ)wglGetProcAddress("glGenRenderbuffersEXT");
    p_glDeleteRenderbuffers = (PFNDELOBJ)wglGetProcAddress("glDeleteRenderbuffersEXT");
    p_glBindRenderbuffer = (PFNBINDOBJ)wglGetProcAddress("glBindRenderbufferEXT");
    p_glRenderbufferStorage = (PFNRBSTORAGE)wglGetProcAddress("glRenderbufferStorageEXT");
    p_glFramebufferTexture2D = (PFNFBOTEX)wglGetProcAddress("glFramebufferTexture2DEXT");
    p_glFramebufferRenderbuffer = (PFNFBORB)wglGetProcAddress("glFramebufferRenderbufferEXT");
    p_glCheckFramebufferStatus = (PFNFBOSTATUS)wglGetProcAddress("glCheckFramebufferStatusEXT");
    s_fbo = p_glGenFramebuffers && p_glDeleteFramebuffers && p_glBindFramebuffer && p_glGenRenderbuffers
            && p_glDeleteRenderbuffers && p_glBindRenderbuffer && p_glRenderbufferStorage
            && p_glFramebufferTexture2D && p_glFramebufferRenderbuffer && p_glCheckFramebufferStatus;
}

static int gl_init(void)
{
    WNDCLASSA wc;
    const char *ext;
    typedef const char *(WINAPI *PFNGETEXT)(HDC);
    PFNGETEXT get_wgl_ext;
    const char *wext;
    int attr[32], n = 0;
    UINT count = 0;

    if (s_inited || s_failed)
        return s_inited;
    s_failed = 1;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = hidden_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "nv2a_gl_hidden";
    wc.style = CS_OWNDC;
    RegisterClassA(&wc);
    s_hidden = CreateWindowA("nv2a_gl_hidden", "nv2a_gl", WS_POPUP, 0, 0, 16, 16, NULL, NULL,
                             wc.hInstance, NULL);
    s_wdc = s_hidden ? GetDC(s_hidden) : NULL;
    if (!s_wdc || !window_pixel_format(s_wdc) || (s_wrc = wglCreateContext(s_wdc)) == NULL
        || !wglMakeCurrent(s_wdc, s_wrc)) {
        fprintf(stderr, "  [NV2A-GL] no OpenGL context\n");
        return 0;
    }
    ext = (const char *)glGetString(GL_EXTENSIONS);
    fprintf(stderr, "  [NV2A-GL] %s / %s / OpenGL %s\n", (const char *)glGetString(GL_VENDOR),
            (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    get_wgl_ext = (PFNGETEXT)wglGetProcAddress("wglGetExtensionsStringARB");
    wext = get_wgl_ext ? get_wgl_ext(s_wdc) : "";
    p_wglChoosePixelFormatARB = (PFNCHOOSEPF)wglGetProcAddress("wglChoosePixelFormatARB");
    p_wglCreatePbufferARB = (PFNCREATEPB)wglGetProcAddress("wglCreatePbufferARB");
    p_wglGetPbufferDCARB = (PFNGETPBDC)wglGetProcAddress("wglGetPbufferDCARB");
    p_wglReleasePbufferDCARB = (PFNRELEASEPBDC)wglGetProcAddress("wglReleasePbufferDCARB");
    p_wglDestroyPbufferARB = (PFNDESTROYPB)wglGetProcAddress("wglDestroyPbufferARB");
    p_wglBindTexImageARB = (PFNBINDTEXIMAGE)wglGetProcAddress("wglBindTexImageARB");
    p_wglReleaseTexImageARB = (PFNRELEASETEXIMAGE)wglGetProcAddress("wglReleaseTexImageARB");
    p_wglSetPbufferAttribARB = (PFNSETPBATTRIB)wglGetProcAddress("wglSetPbufferAttribARB");
    p_glDrawRangeElements = (PFNDRAWRANGE)wglGetProcAddress("glDrawRangeElements");
    p_glGetProgramivARB = (PFNPROGRAMIV)wglGetProcAddress("glGetProgramivARB");
    p_glGenBuffersARB = (PFNGENOBJ)wglGetProcAddress("glGenBuffersARB");
    p_glDeleteBuffersARB = (PFNDELOBJ)wglGetProcAddress("glDeleteBuffersARB");
    p_glBindBufferARB = (PFNBINDOBJ)wglGetProcAddress("glBindBufferARB");
    p_glBufferDataARB = (PFNBUFFERDATA)wglGetProcAddress("glBufferDataARB");
    {
        /* RECOMP_NV2A_GL_VBO=0: every draw's vertices from memory (comparison) */
        const char *e = getenv("RECOMP_NV2A_GL_VBO");
        s_vbo = !(e && e[0] == '0') && has_ext(ext, "GL_ARB_vertex_buffer_object")
                && p_glGenBuffersARB && p_glDeleteBuffersARB && p_glBindBufferARB && p_glBufferDataARB;
    }
    ctx_forget();
    p_glBlendEquation = (PFNBLENDEQ)wglGetProcAddress("glBlendEquation");
    if (!p_glBlendEquation)
        p_glBlendEquation = (PFNBLENDEQ)wglGetProcAddress("glBlendEquationEXT");
    p_glBlendColor = (PFNBLENDCOLOR)wglGetProcAddress("glBlendColor");
    if (!p_glBlendColor)
        p_glBlendColor = (PFNBLENDCOLOR)wglGetProcAddress("glBlendColorEXT");
    fbo_load(ext);
    res_init(ext);
    if (s_fbo) {
        /* no pbuffers needed */
    } else if (!p_wglChoosePixelFormatARB || !p_wglCreatePbufferARB || !p_wglBindTexImageARB
        || !has_ext(wext, "WGL_ARB_pbuffer") || !has_ext(wext, "WGL_ARB_render_texture")) {
        fprintf(stderr, "  [NV2A-GL] needs WGL_ARB_pbuffer and WGL_ARB_render_texture\n");
        return 0;
    }
    p_glGenProgramsARB = (PFNGENPROGRAMS)wglGetProcAddress("glGenProgramsARB");
    p_glDeleteProgramsARB = (PFNDELPROGRAMS)wglGetProcAddress("glDeleteProgramsARB");
    p_glBindProgramARB = (PFNBINDPROGRAM)wglGetProcAddress("glBindProgramARB");
    p_glProgramStringARB = (PFNPROGRAMSTRING)wglGetProcAddress("glProgramStringARB");
    p_glProgramLocalParameter4fvARB =
        (PFNPROGRAMLOCAL4FV)wglGetProcAddress("glProgramLocalParameter4fvARB");
    p_glVertexAttribPointerARB = (PFNATTRIBPOINTER)wglGetProcAddress("glVertexAttribPointerARB");
    p_glEnableVertexAttribArrayARB =
        (PFNATTRIBARRAY)wglGetProcAddress("glEnableVertexAttribArrayARB");
    p_glDisableVertexAttribArrayARB =
        (PFNATTRIBARRAY)wglGetProcAddress("glDisableVertexAttribArrayARB");
    p_glVertexAttrib4fvARB = (PFNATTRIB4FV)wglGetProcAddress("glVertexAttrib4fvARB");
    s_attr_bgra = has_ext(ext, "GL_EXT_vertex_array_bgra") || has_ext(ext, "GL_ARB_vertex_array_bgra");
    /* RECOMP_NV2A_GL_NO_BGRA_EXT=1: force the no-extension path (diagnosis on a GPU that
     * does have the extension) */
    {
        const char *e = getenv("RECOMP_NV2A_GL_NO_BGRA_EXT");
        if (e && e[0] == '1')
            s_attr_bgra = 0;
    }
    s_vp = has_ext(ext, "GL_ARB_vertex_program") && p_glGenProgramsARB && p_glBindProgramARB
           && p_glProgramStringARB && p_glProgramLocalParameter4fvARB && p_glVertexAttribPointerARB
           && p_glEnableVertexAttribArrayARB && p_glDisableVertexAttribArrayARB
           && p_glVertexAttrib4fvARB;
    p_glActiveTextureARB = (PFNACTIVETEX)wglGetProcAddress("glActiveTextureARB");
    s_fp = s_vp && p_glActiveTextureARB && has_ext(ext, "GL_ARB_fragment_program");
    nvrc_load(ext);
    /* RECOMP_NV2A_GL_S3TC=0: decode DXT images on the CPU (comparison) */
    p_glCompressedTexImage2D = (PFNCTEXIMAGE)wglGetProcAddress("glCompressedTexImage2D");
    if (!p_glCompressedTexImage2D)
        p_glCompressedTexImage2D = (PFNCTEXIMAGE)wglGetProcAddress("glCompressedTexImage2DARB");
    p_glCompressedTexSubImage2D = (PFNCTEXSUBIMAGE)wglGetProcAddress("glCompressedTexSubImage2D");
    if (!p_glCompressedTexSubImage2D)
        p_glCompressedTexSubImage2D = (PFNCTEXSUBIMAGE)wglGetProcAddress("glCompressedTexSubImage2DARB");
    {
        const char *e = getenv("RECOMP_NV2A_GL_S3TC");
        s_s3tc = !(e && e[0] == '0') && p_glCompressedTexImage2D && p_glCompressedTexSubImage2D
                 && has_ext(ext, "GL_EXT_texture_compression_s3tc");
    }
    s_depth_clamp = has_ext(ext, "GL_NV_depth_clamp") || has_ext(ext, "GL_ARB_depth_clamp");
    s_cube_tex = has_ext(ext, "GL_ARB_texture_cube_map") || has_ext(ext, "GL_EXT_texture_cube_map");
    volume_load(ext, s_nvts && !s_nvemu, has_ext(ext, "GL_NV_texture_shader2"));
    s_rect_tex = has_ext(ext, "GL_NV_texture_rectangle") || has_ext(ext, "GL_ARB_texture_rectangle")
                 || has_ext(ext, "GL_EXT_texture_rectangle");

    attr[n++] = WGL_DRAW_TO_PBUFFER_ARB;      attr[n++] = TRUE;
    attr[n++] = WGL_BIND_TO_TEXTURE_RGBA_ARB; attr[n++] = TRUE;
    attr[n++] = WGL_SUPPORT_OPENGL_ARB;       attr[n++] = TRUE;
    attr[n++] = WGL_ACCELERATION_ARB;         attr[n++] = WGL_FULL_ACCELERATION_ARB;
    attr[n++] = WGL_PIXEL_TYPE_ARB;           attr[n++] = WGL_TYPE_RGBA_ARB;
    attr[n++] = WGL_RED_BITS_ARB;             attr[n++] = 8;
    attr[n++] = WGL_GREEN_BITS_ARB;           attr[n++] = 8;
    attr[n++] = WGL_BLUE_BITS_ARB;            attr[n++] = 8;
    attr[n++] = WGL_ALPHA_BITS_ARB;           attr[n++] = 8;
    attr[n++] = WGL_DEPTH_BITS_ARB;           attr[n++] = 24;
    attr[n++] = WGL_STENCIL_BITS_ARB;         attr[n++] = 8;
    attr[n++] = WGL_DOUBLE_BUFFER_ARB;        attr[n++] = FALSE;
    attr[n] = 0;
    if (!s_fbo && (!p_wglChoosePixelFormatARB(s_wdc, attr, NULL, 1, &s_pbuf_pf, &count) || !count)) {
        fprintf(stderr, "  [NV2A-GL] no pbuffer pixel format (RGBA8, D24S8, bind to texture)\n");
        return 0;
    }
    fprintf(stderr, "  [NV2A-GL] %s targets (format %d), depth clamp %s, rectangle "
            "textures %s, volume textures %s, DXT images %s, vertex programs %s, combiners %s\n", s_fbo ? "framebuffer object" : "pbuffer", s_pbuf_pf,
            s_depth_clamp ? "yes" : "no", s_rect_tex ? "yes" : "no", s_vol_tex ? "yes" : "no", s_s3tc ? "as stored" : "decoded", s_vp ? "ARB" : "CPU",
            s_nvemu ? "NV register combiners, emulated" : s_fp ? "ARB fragment programs"
                 : s_nvrc ? "NV register combiners" : "stage-0 stand-in");
    vidmem_init();
    fprintf(stderr, "  [NV2A-GL] vertex buffers %s\n", s_vbo ? "on" : "off");
    s_failed = 0;
    s_inited = 1;
    s_stats_tick = GetTickCount();
    return 1;
}

/* ---- targets ------------------------------------------------------------- */

static uint32_t pow2(uint32_t v)
{
    uint32_t p = 1;
    while (p < v)
        p <<= 1;
    return p;
}

/* The targets' context, on the window's device: framebuffer objects live in
 * it alone (contexts share textures, not those). Kept apart from the window's
 * context, so what the flip sets does not reach the title's draws. */
static int fbo_context(void)
{
    if (!s_prc) {
        s_prc = wglCreateContext(s_wdc);
        if (!s_prc || !wglShareLists(s_wrc, s_prc)) {
            fprintf(stderr, "  [NV2A-GL] target context failed\n");
            return 0;
        }
    }
    if (wglGetCurrentContext() == s_prc && wglGetCurrentDC() == s_wdc)
        return 1;
    return wglMakeCurrent(s_wdc, s_prc) != 0;
}

static void fbo_release(GlTarget *t)
{
    if (s_current == t)
        s_current = NULL;
    if (fbo_context()) {
        p_glBindFramebuffer(FBO_FRAMEBUFFER, 0);
        s_current = NULL;
        if (t->fbo) p_glDeleteFramebuffers(1, &t->fbo);
        if (t->rb) p_glDeleteRenderbuffers(1, &t->rb);
        if (t->tex) glDeleteTextures(1, &t->tex);
        ctx_forget();
    }
    memset(t, 0, sizeof *t);
}

static int fbo_create(GlTarget *t, uint32_t w, uint32_t h, uint32_t aax, uint32_t aay)
{
    GLenum st;
    if (!fbo_context())
        return 0;
    s_current = NULL;
    ctx_forget();
    t->pw = pow2(w);
    t->ph = pow2(h);
    t->aax = aax;
    t->aay = aay;
    t->tw = nv2a_res_len(&s_res, t->pw, s_res.x, aax);
    t->th = nv2a_res_len(&s_res, t->ph, s_res.y, aay);
    glGenTextures(1, &t->tex);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)t->tw, (GLsizei)t->th, 0, GL_BGRA,
                 GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glGenRenderbuffers(1, &t->rb);
    p_glBindRenderbuffer(FBO_RENDERBUFFER, t->rb);
    p_glRenderbufferStorage(FBO_RENDERBUFFER, FBO_DEPTH24_STENCIL8, (GLsizei)t->tw, (GLsizei)t->th);
    p_glGenFramebuffers(1, &t->fbo);
    p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
    p_glFramebufferTexture2D(FBO_FRAMEBUFFER, FBO_COLOR0, GL_TEXTURE_2D, t->tex, 0);
    p_glFramebufferRenderbuffer(FBO_FRAMEBUFFER, FBO_DEPTH, FBO_RENDERBUFFER, t->rb);
    p_glFramebufferRenderbuffer(FBO_FRAMEBUFFER, FBO_STENCIL, FBO_RENDERBUFFER, t->rb);
    st = p_glCheckFramebufferStatus(FBO_FRAMEBUFFER);
    if (st != FBO_COMPLETE) {
        fprintf(stderr, "  [NV2A-GL] framebuffer object %ux%u incomplete (%04X); "
                "RECOMP_NV2A_GL_FBO=0 uses pbuffers\n", t->tw, t->th, st);
        fbo_release(t);
        return 0;
    }
    /* new memory: black, the far plane */
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClearColor(0, 0, 0, 0);
    glClearDepth(1.0);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    t->width = w;
    t->height = h;
    return 1;
}

/* The blits below ignore the draw's scissor, which stays as it was. */
static void blit(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx1, GLint dy1, GLbitfield bits, GLenum filter)
{
    if (s_ctx.scissor != 0)
        glDisable(GL_SCISSOR_TEST);
    p_glBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, dx1, dy1, bits, filter);
    if (s_ctx.scissor == 1)
        glEnable(GL_SCISSOR_TEST);
}

/* `t` again, at least w x h and with the resolution aax x aay asks for,
 * keeping what it holds. */
static int fbo_remake(GlTarget *t, uint32_t w, uint32_t h, uint32_t aax, uint32_t aay)
{
    GlTarget n = *t;
    GLint dx, dy;

    if (t->width > w) w = t->width;
    if (t->height > h) h = t->height;
    if (t->aax < aax) aax = t->aax;
    if (t->aay < aay) aay = t->aay;
    n.fbo = n.rb = n.tex = 0;
    n.tparm = n.tborder = 0;
    if (!fbo_create(&n, w, h, aax, aay))
        return 0;
    dx = (GLint)((float)t->pw * (float)n.tw / (float)n.pw + 0.5f);
    dy = (GLint)((float)t->ph * (float)n.th / (float)n.ph + 0.5f);
    p_glBindFramebuffer(FBO_READ, t->fbo);
    p_glBindFramebuffer(FBO_DRAW, n.fbo);
    blit(0, 0, (GLint)t->tw, (GLint)t->th, dx, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    blit(0, 0, (GLint)t->tw, (GLint)t->th, dx, dy, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    fbo_release(t);
    *t = n;
    return 1;
}

static void cube_free(GlCube *c);

static void target_release(GlTarget *t)
{
    if (s_fbo) {
        fbo_release(t);
        return;
    }
    ctx_forget();
    if (t->cube) {                              /* the cube's pbuffer stays */
        GlCube *c = t->cube;
        if (s_current == t)
            s_current = NULL;
        memset(t, 0, sizeof *t);
        if (--c->faces == 0)
            cube_free(c);
        return;
    }
    if (s_current == t) {
        wglMakeCurrent(NULL, NULL);
        s_current = NULL;
    }
    if (t->bound && p_wglReleaseTexImageARB)
        p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
    if (t->tex) {
        if (wglMakeCurrent(s_wdc, s_wrc))
            glDeleteTextures(1, &t->tex);
    }
    if (t->dc)
        p_wglReleasePbufferDCARB(t->pb, t->dc);
    if (t->pb)
        p_wglDestroyPbufferARB(t->pb);
    memset(t, 0, sizeof *t);
}

static int target_create(GlTarget *t, uint32_t w, uint32_t h, uint32_t aax, uint32_t aay)
{
    int attr[8], n = 0;
    if (s_fbo)
        return fbo_create(t, w, h, aax, aay);
    t->pw = t->tw = pow2(w);
    t->ph = t->th = pow2(h);
    t->aax = aax;
    t->aay = aay;
    attr[n++] = WGL_TEXTURE_FORMAT_ARB; attr[n++] = WGL_TEXTURE_RGBA_ARB;
    attr[n++] = WGL_TEXTURE_TARGET_ARB; attr[n++] = WGL_TEXTURE_2D_ARB;
    attr[n] = 0;
    t->pb = p_wglCreatePbufferARB(s_wdc, s_pbuf_pf, (int)t->pw, (int)t->ph, attr);
    if (!t->pb)
        return 0;
    t->dc = p_wglGetPbufferDCARB(t->pb);
    if (!s_prc) {
        s_prc = wglCreateContext(t->dc);
        if (!s_prc || !wglShareLists(s_wrc, s_prc)) {
            fprintf(stderr, "  [NV2A-GL] pbuffer context failed\n");
            return 0;
        }
    }
    if (wglMakeCurrent(s_wdc, s_wrc)) {
        glGenTextures(1, &t->tex);
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
    s_current = NULL;
    t->width = w;
    t->height = h;
    return 1;
}

/* Where the back end's time goes, by kind of call (the [NV2A-GL] cost
 * line every 10 s): QPC ticks and counts. A driver call that enters the
 * kernel (a context switch, a pbuffer bind, an upload, a read back) costs
 * far more on an old card's driver than a draw that stays in user mode.
 * Without the graphics log nobody reads that line, so no clock is read
 * either: decided at the first call, for the run. */
enum { GLC_DRAW, GLC_MAKECURRENT, GLC_BIND, GLC_RELEASE, GLC_UPLOAD, GLC_READBACK, GLC_SWAP, GLC_FBO,
       GLC_CLEAR, GLC_CUBE, GLC_ALL_DRAW, GLC_ALL_FLIP, /* the last two hold the others inside them */
       GLC_COUNT };
static const char *const s_glc_name[GLC_COUNT] = {
    "draws", "context switches", "pbuffer binds", "pbuffer releases", "texture uploads",
    "read backs", "swaps", "framebuffer binds", "clears", "cube faces copied or chosen", "draw calls in all", "flips in all" };
static uint64_t s_glc_ticks[GLC_COUNT];
static uint64_t s_glc_cpu[GLC_COUNT];   /* the thread's own CPU time in them, 100 ns */
static uint32_t s_glc_n[GLC_COUNT];
static uint32_t s_ov_frames;            /* (defined with the overlay below) */

static int s_glc_tick_clock = -1;
static double s_glc_frequency;
static int s_glc_off;

static uint64_t glc_now(void)
{
    LARGE_INTEGER t;
    if (s_glc_off)
        return 0;
    if (s_glc_tick_clock < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_FAST_CLOCK");
        if (!recomp_log_on(RECOMP_LOG_GRAPHICS)) {
            s_glc_off = 1;
            s_glc_frequency = 1.0;      /* the reports divide by it */
            return 0;
        }
        s_glc_tick_clock = !(e && *e == '0') && xbox_HostClockUsesTick();
        if (s_glc_tick_clock) {
            s_glc_frequency = 1000000000.0;
        } else {
            QueryPerformanceFrequency(&t);
            s_glc_frequency = (double)t.QuadPart;
        }
        fprintf(stderr, "  [NV2A-GL] draw cost clock: %s\n",
                s_glc_tick_clock ? "host tick interpolation" : "QueryPerformanceCounter");
    }
    if (s_glc_tick_clock)
        return xbox_HostNowNs();
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
/* CPU time of this thread (user + kernel), 100 ns units: the part of a
 * call's wall time the driver spent working rather than waiting. */
static uint64_t glc_cpu(void)
{
    FILETIME c, e, k, u;
    if (s_glc_off || !GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
        return 0;
    return ((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime)
         + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime);
}
/* RECOMP_NV2A_GL_PERF_PHASES=<seconds> (diagnosis: what limits the GPU):
 * in turn for that long each, 0 as usual, 1 every draw scissored to one
 * pixel (no pixels: what the vertices alone cost), 2 no draws at all (what
 * everything but the GPU's drawing costs). Flips per second by phase on the
 * cost line. -1: off. <seconds>,<draws>: the phases start at the first frame
 * with at least that many draws (the race, not the menus, whose blank
 * pictures would also stop a scripted route). Called once a flip. */
static int s_perf_phase = -1;
static uint32_t s_perf_flips[3];
static uint64_t s_perf_ms[3];

static void perf_phase_update(void)
{
    static DWORD ms, t0, last;
    static uint32_t gate, drawn;
    static int init;
    DWORD now = GetTickCount();
    if (!init) {
        const char *v = getenv("RECOMP_NV2A_GL_PERF_PHASES");
        const char *c = v ? strchr(v, ',') : NULL;
        init = 1;
        if (v && atoi(v) > 0) {
            ms = (DWORD)atoi(v) * 1000u;
            gate = c ? (uint32_t)atoi(c + 1) : 0;
            drawn = s_draws;
            t0 = last = now;
        }
    }
    if (!ms)
        return;
    if (gate) {
        /* s_draws restarts every 10 s: a smaller value is a new period */
        uint32_t frame = s_draws >= drawn ? s_draws - drawn : s_draws;
        drawn = s_draws;
        if (frame < gate)
            return;
        gate = 0;
        fprintf(stderr, "  [NV2A-GL] perf phases start: %u draws in this frame\n", frame);
        t0 = last = now;
    }
    if (s_perf_phase >= 0)
        s_perf_ms[s_perf_phase] += now - last;
    last = now;
    s_perf_phase = (int)(((now - t0) / ms) % 3u);
}

/* Draws: wall time only. Reading the thread's CPU time enters the kernel, and
 * twice for each of 70000 draws a second that was a cost of its own. */
#define GLC_BEGIN_DRAW() uint64_t glc_t0_ = glc_now()
#define GLC_END_DRAW() (s_glc_ticks[GLC_DRAW] += glc_now() - glc_t0_, s_glc_n[GLC_DRAW]++)
/* Any kind, wall time only: the thread's CPU time is a kernel call. */
#define GLC_END_WALL(k) (s_glc_ticks[k] += glc_now() - glc_t0_, s_glc_n[k]++)
#define GLC_BEGIN() uint64_t glc_t0_ = glc_now(), glc_c0_ = glc_cpu()
#define GLC_END(k) (s_glc_ticks[k] += glc_now() - glc_t0_, s_glc_cpu[k] += glc_cpu() - glc_c0_, \
                    s_glc_n[k]++)

/* The parts of a draw, timed in one draw of 16 (a clock read can cost a
 * microsecond on an old PC); the cost line gives them times 16. */
enum { PART_TARGET, PART_STATE, PART_STAGES, PART_VERTICES, PART_PROGRAM, PART_DRIVER, PART_COUNT };
static const char *const s_part_name[PART_COUNT] = {
    "target", "render state", "textures and combiners", "vertices and indices",
    "vertex program and pointers", "glDrawElements" };
static uint64_t s_part_ticks[PART_COUNT], s_part_t;
static int s_part_on;

static void part_done(int k)
{
    uint64_t now;
    if (!s_part_on)
        return;
    now = glc_now();
    s_part_ticks[k] += now - s_part_t;
    s_part_t = now;
}

/* Make `t` the drawable, its image released from any texture, with the
 * projection that maps surface pixels to it. */
static int target_draw_on(GlTarget *t)
{
    if (t->bound) {
        GLC_BEGIN();
        p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
        GLC_END(GLC_RELEASE);
        t->bound = 0;
        s_ctx.stages_gen = 0;                   /* a stage may have shown it */
    }
    if (t->cube && t->cube->bound) {
        GLC_BEGIN();
        p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
        GLC_END(GLC_RELEASE);
        t->cube->bound = 0;
        s_ctx.stages_gen = 0;
    }
    if (t->cube && t->cube->face != (int)t->face) {
        const int attr[3] = { WGL_CUBE_MAP_FACE_ARB,
                              WGL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB + (int)t->face, 0 };
        GLC_BEGIN();
        if (s_current && s_current->cube == t->cube) {
            /* Chosen while the pbuffer is not current: AMD's driver puts what
             * was drawn before into the new face otherwise, flushed or not. */
            wglMakeCurrent(NULL, NULL);
            s_current = NULL;
        }
        p_wglSetPbufferAttribARB(t->pb, attr);
        GLC_END(GLC_CUBE);
        t->cube->face = (int)t->face;
    }
    if (s_current != t) {
        BOOL ok = TRUE;
        if (!s_fbo || wglGetCurrentContext() != s_prc || wglGetCurrentDC() != s_wdc) {
            GLC_BEGIN();
            ok = s_fbo ? fbo_context() : wglMakeCurrent(t->dc, s_prc);
            GLC_END(GLC_MAKECURRENT);
        }
        if (!ok)
            return 0;
        if (s_fbo) {
            GLC_BEGIN();
            p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
            GLC_END(GLC_FBO);
        }
        s_current = t;
        glViewport(0, 0, (GLsizei)t->tw, (GLsizei)t->th);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, (double)t->pw, 0.0, (double)t->ph, 0.0, -1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glDisable(GL_LIGHTING);
        glDisable(GL_DITHER);
    }
    t->last_used = ++s_clock;
    return 1;
}

static GlTarget *target_get(const Nv2aGpuSurface *s)
{
    uint32_t i, w, h, aax, aay, victim = 0;
    uint64_t oldest = ~0ull;
    GlTarget *t;

    if (!gl_init())
        return NULL;
    w = s->width ? s->width : 64;
    h = s->height ? s->height : 64;
    aax = s->aa_sx ? s->aa_sx : 1;
    aay = s->aa_sy ? s->aa_sy : 1;
    for (i = 0; i < s_num_targets; i++) {
        t = &s_targets[i];
        if (t->color_va != s->color_va)
            continue;
        /* Used with less anti-aliasing than it was made for, it needs more of
         * the internal resolution: made again once, for the least seen (a
         * title that switches modes on one surface would remake it all the
         * time otherwise). */
        if (p_glBlitFramebuffer
            && (t->pw < w || t->ph < h || nv2a_res_len(&s_res, t->pw, s_res.x, aax) > t->tw
                || nv2a_res_len(&s_res, t->ph, s_res.y, aay) > t->th)
            && !fbo_remake(t, w, h, aax, aay) && t->pw >= w && t->ph >= h)
            return t;                           /* no memory for it: as it was */
        if (t->pw >= w && t->ph >= h) {
            /* Every pbuffer has depth and stencil: a title that points the
             * same colour surface at another (or no) zeta buffer, or draws a
             * smaller part of it, keeps its pixels. The zeta address only
             * says whether depth applies now. */
            if (w > t->width) t->width = w;
            if (h > t->height) t->height = h;
            t->zeta_va = s->zeta_va;
            t->zeta_format = s->zeta_format;
            return t;
        }
        {
            static uint32_t told;
            if (told++ < 12)
                fprintf(stderr, "  [NV2A-GL] target %08X recreated: %ux%u zeta %08X/%u -> %ux%u "
                        "zeta %08X/%u (pixels lost)\n", t->color_va, t->pw, t->ph, t->zeta_va,
                        t->zeta_format, w, h, s->zeta_va, s->zeta_format);
        }
        target_release(t);                      /* grown: pixels are lost */
        if (!target_create(t, w, h, aax, aay))
            return NULL;
        t->color_va = s->color_va;
        t->zeta_va = s->zeta_va;
        t->zeta_format = s->zeta_format;
        return t;
    }
    if (s_num_targets < MAX_TARGETS) {
        victim = s_num_targets++;
    } else {
        for (i = 0; i < MAX_TARGETS; i++)
            if (s_targets[i].last_used < oldest) {
                oldest = s_targets[i].last_used;
                victim = i;
            }
        target_release(&s_targets[victim]);
    }
    t = &s_targets[victim];
    if (!target_create(t, w, h, aax, aay))
        return NULL;
    t->color_va = s->color_va;
    t->zeta_va = s->zeta_va;
    t->zeta_format = s->zeta_format;
    return t;
}

static int check_now(void);         /* RECOMP_NV2A_GL_CHECK, below */
static void check_after(const GlTarget *t, const Nv2aGpuDraw *d, const char *how);

/* ---- what the card refused ------------------------------------------------
 * A texture or buffer the driver has no room for is an error and nothing
 * else: the texture then reads black and the buffer draws nothing. */
static uint32_t s_gl_refused, s_gl_stray;

/* Errors nobody asked about, before a call whose own error matters. */
static void gl_error_clear(const char *before)
{
    GLenum e;
    int n = 0;
    while (n++ < 16 && (e = glGetError()) != GL_NO_ERROR)
        if (s_gl_stray++ < 20)
            fprintf(stderr, "  [NV2A-GL] GL error %04X from an earlier call (found before %s)\n", e, before);
}

static int gl_refused(const char *what, uint32_t va, uint32_t w, uint32_t h, uint32_t bytes)
{
    const GLenum e = glGetError();
    if (e == GL_NO_ERROR)
        return 0;
    if (s_gl_refused++ < 40)
        fprintf(stderr, "  [NV2A-GL] the driver refused %s %08X %ux%u (%u KB): GL error %04X, frame %u\n",
                what, va, w, h, bytes >> 10, e, s_frame_no);
    return 1;
}

/* ---- textures -------------------------------------------------------------
 * Decoded textures by key, decoded again on their first use in a frame (the
 * guest may rewrite one in place) unless RECOMP_NV2A_GL_TEXCACHE=static. */

typedef struct {
    uint32_t key[7];
    GLuint   tex;
    GLenum   target;
    int      filled;
    int      failed;                    /* not decoded or refused, in `frame`: nothing to show */
    uint32_t frame;                     /* last decoded in */
    uint32_t wait;                      /* failed: frames from `frame` to the next try */
    uint64_t last_used;
    uint64_t sig, psig;                 /* guest_dirty signatures at the decode */
    int      watched;                   /* sig/psig are live */
    uint64_t face_drawn[6];             /* a cube's faces taken from a target: its `drawn` then */
    uint32_t epoch;                     /* guest_dirty_epoch when last found unchanged */
    uint32_t tparm, tborder;            /* its parameters as set last (tex_params) */
    uint32_t used_frame, bytes;         /* bound last in; on the card */
    uint32_t span;                      /* the guest's bytes sig stands for */
    uint32_t checked;                   /* frame of its last comparison (RECOMP_NV2A_GL_CHECK) */
} GlTex;

#define TEXCACHE 4096
#define TEXPROBE 16
static GlTex s_tc[TEXCACHE];
static uint32_t s_tc_bytes;

#define TEX_SMALL_BYTES (20u << 20)

/* Textures not bound for `frames` go; the number of bytes freed. */
static uint32_t textures_free(uint32_t frames)
{
    uint32_t i, had = s_tc_bytes;
    for (i = 0; i < TEXCACHE; i++) {
        GlTex *e = &s_tc[i];
        if (!e->tex || s_frame_no - e->used_frame <= frames)
            continue;
        glDeleteTextures(1, &e->tex);
        s_tc_bytes -= e->bytes;
        memset(e, 0, sizeof *e);
    }
    ctx_forget_textures();
    return had - s_tc_bytes;
}
/* RECOMP_NV2A_GL_TEXCACHE: unset or "dirty", a texture is decoded again
 * when the title wrote its bytes (or palette) since the last decode, found
 * from the pages (guest_dirty.h; where they are not tracked, on its first use
 * in each frame); "frame" decodes on the first use in every frame; "static"
 * decodes once (benchmarks: in-place rewrites, a menu reusing a texture's
 * memory for the next image, then show the old one). */
static int s_tc_static = -1;            /* 0 dirty, 1 static, 2 frame */

static uint32_t s_vol_units;            /* units whose fixed function has 3D textures on, a bit each */

/* No fixed-function texture on the active unit. */
static void unit_off(void)
{
    glDisable(GL_TEXTURE_2D);
    if (s_rect_tex)
        glDisable(GL_TEXTURE_RECTANGLE);
    if (s_ctx.unit < 0 ? s_vol_units != 0 : (s_vol_units >> s_ctx.unit & 1) != 0) {
        glDisable(GL_TEXTURE_3D);
        if (s_ctx.unit >= 0)
            s_vol_units &= ~(1u << s_ctx.unit);
    }
    if (s_cube_tex)
        glDisable(GL_TEXTURE_CUBE_MAP);
}

/* `target` on the active unit, after unit_off(). */
static void unit_on(GLenum target)
{
    glEnable(target);
    if (target == GL_TEXTURE_3D)
        s_vol_units |= 1u << s_ctx.unit;
}

/* A cube map's six faces (+X -X +Y -Y +Z -Z, GL's order too), each decoded as
 * the image it is. One face looked up as a 2D image gave a reflection that
 * jumped between sky and ground as the surface turned. Returns 1, 0 when a
 * face cannot be decoded, -1 when the driver refused one. */
static int upload_cube(const Nv2aGpuTexture *tx, uint32_t *scratch, int filled)
{
    uint32_t f;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl_error_clear("a cube map");
    for (f = 0; f < 6; f++) {
        GLenum face = GL_TEXTURE_CUBE_MAP_POSITIVE_X + f;
        if (!nv2a_gpu_decode_texture_face(tx, f, scratch))
            return 0;
        {
            GLC_BEGIN();
            if (filled)
                glTexSubImage2D(face, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height, GL_BGRA,
                                GL_UNSIGNED_BYTE, scratch);
            else
                glTexImage2D(face, 0, GL_RGBA8, (GLsizei)tx->width, (GLsizei)tx->height, 0, GL_BGRA,
                             GL_UNSIGNED_BYTE, scratch);
            GLC_END(GLC_UPLOAD);
        }
    }
    return gl_refused("cube map", tx->offset, tx->width, tx->height, tx->width * tx->height * 4 * 6) ? -1 : 1;
}

/* The target a title draws face `f` of the cube into (a car's reflections are
 * six small views around it, at the faces' addresses), NULL when there is
 * none. The card holds those pixels and guest memory never sees them. One not
 * drawn for CUBE_FACE_FRAMES is left over from another scene: the memory may
 * hold a plain texture by then. */
#define CUBE_FACE_FRAMES 120
static GlTarget *cube_face_target(const Nv2aGpuTexture *tx, uint32_t f, const GlTarget *cur)
{
    uint32_t k, va = tx->offset + f * nv2a_gpu_texture_face_stride(tx);
    for (k = 0; k < s_num_targets; k++) {
        GlTarget *t = &s_targets[k];
        if (t->color_va == va && t != cur && t->tex && !t->cube && t->drawn && t->width == tx->width
            && t->height == tx->height && s_frame_no - t->drawn_frame <= CUBE_FACE_FRAMES)
            return t;
    }
    return NULL;
}

/* A target at the internal resolution into face `f` of a cube map, which has
 * the guest's size: its other faces may come from guest memory. */
static void blit_face(const GlTarget *t, GLuint cube, uint32_t f)
{
    static GLuint fbo;
    if (!fbo)
        p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(FBO_DRAW, fbo);
    p_glFramebufferTexture2D(FBO_DRAW, FBO_COLOR0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, cube, 0);
    blit(0, 0, (GLint)((uint64_t)t->width * t->tw / t->pw), (GLint)((uint64_t)t->height * t->th / t->ph),
         (GLint)t->width, (GLint)t->height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
}

/* Copy the faces drawn since the last time into the bound cube map. The
 * targets share one context, so only the drawable changes, and back. */
static void cube_faces_from_targets(const Nv2aGpuTexture *tx, GlTex *e, const GlTarget *cur)
{
    uint32_t f;
    int moved = 0;
    for (f = 0; f < 6; f++) {
        GlTarget *t = cube_face_target(tx, f, cur);
        if (!t || t->drawn == e->face_drawn[f])
            continue;
        {
            GLC_BEGIN();
            if (t->bound) {
                p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
                t->bound = 0;
                s_ctx.stages_gen = 0;
            }
            if (s_fbo)
                p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
            else if (!wglMakeCurrent(t->dc, s_prc))
                continue;
            moved = 1;
            if (t->tw != t->pw || t->th != t->ph)
                blit_face(t, e->tex, f);
            else
                glCopyTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 0, 0, (GLsizei)tx->width,
                                    (GLsizei)tx->height);
            GLC_END(GLC_CUBE);
        }
        e->face_drawn[f] = t->drawn;
    }
    if (moved) {
        if (s_fbo)
            p_glBindFramebuffer(FBO_FRAMEBUFFER, cur->fbo);
        else
            wglMakeCurrent(cur->dc, s_prc);
    }
}

/* Where the texture bound last keeps its parameters (tparm, tborder). */
static uint32_t *s_parm_of;

/* ---- a cube map the title draws, as one pbuffer ---------------------------
 * glCopyTexSubImage2D from a pbuffer took 33 ms a face on a GeForce4, most of
 * it CPU. Once all six faces are targets, they move into a cube map pbuffer:
 * drawing a face chooses it (WGL_CUBE_MAP_FACE_ARB), sampling binds the
 * pbuffer's image. Made between draws (cube_make_pending), since it draws.
 * RECOMP_NV2A_GL_CUBE=copy keeps the copies (comparison). */
static struct { uint32_t va, stride, size; } s_cube_want;
static int s_cube_pb = -1;

static void cube_free(GlCube *c)
{
    if (c->bound)
        p_wglReleaseTexImageARB(c->pb, WGL_FRONT_LEFT_ARB);
    if (wglMakeCurrent(s_wdc, s_wrc) && c->tex)
        glDeleteTextures(1, &c->tex);
    s_current = NULL;
    if (c->dc)
        p_wglReleasePbufferDCARB(c->pb, c->dc);
    if (c->pb)
        p_wglDestroyPbufferARB(c->pb);
    memset(c, 0, sizeof *c);
    ctx_forget();
}

/* The cube the title draws at tx's address, bound; 0 when there is none (one
 * is asked for when its six faces are targets). */
static GLenum cube_bind(const Nv2aGpuTexture *tx, const GlTarget *cur)
{
    uint32_t i, f;
    if (s_cube_pb < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_CUBE");
        s_cube_pb = !(e && e[0] == 'c') && p_wglSetPbufferAttribARB != NULL;
    }
    if (!s_cube_pb)
        return 0;
    for (i = 0; i < MAX_CUBES; i++) {
        GlCube *c = &s_cubes[i];
        if (!c->pb || c->va != tx->offset || c->size != tx->width)
            continue;
        if (c->faces < 6 || (cur && cur->cube == c) || s_frame_no - c->drawn_frame > CUBE_FACE_FRAMES)
            return 0;
        tex_bind(GL_TEXTURE_CUBE_MAP, c->tex);
        if (!c->bound) {
            GLC_BEGIN();
            p_wglBindTexImageARB(c->pb, WGL_FRONT_LEFT_ARB);
            GLC_END(GLC_BIND);
            c->bound = 1;
        }
        s_parm_of = &c->tparm;
        s_cube_binds++;
        return GL_TEXTURE_CUBE_MAP;
    }
    for (f = 0; f < 6; f++)
        if (!cube_face_target(tx, f, cur))
            return 0;
    s_cube_want.va = tx->offset;
    s_cube_want.stride = nv2a_gpu_texture_face_stride(tx);
    s_cube_want.size = tx->width;
    return 0;
}

static void cube_make_pending(void)
{
    const int attr[] = { WGL_TEXTURE_FORMAT_ARB, WGL_TEXTURE_RGBA_ARB,
                         WGL_TEXTURE_TARGET_ARB, WGL_TEXTURE_CUBE_MAP_ARB, 0 };
    GlTarget *face[6] = { 0 };
    GlCube *c = NULL;
    uint32_t i, f, size = s_cube_want.size;

    if (!size)
        return;
    s_cube_want.size = 0;
    for (i = 0; i < s_num_targets; i++)
        for (f = 0; f < 6; f++)
            if (s_targets[i].tex && !s_targets[i].cube && s_targets[i].width == size
                && s_targets[i].color_va == s_cube_want.va + f * s_cube_want.stride)
                face[f] = &s_targets[i];
    for (f = 0; f < 6; f++)
        if (!face[f] || face[f]->pw != size)
            return;
    for (i = 0; i < MAX_CUBES && !c; i++)
        if (!s_cubes[i].pb)
            c = &s_cubes[i];
    if (!c)
        return;
    c->pb = p_wglCreatePbufferARB(s_wdc, s_pbuf_pf, (int)size, (int)size, attr);
    c->dc = c->pb ? p_wglGetPbufferDCARB(c->pb) : NULL;
    if (!c->dc || !wglMakeCurrent(c->dc, s_prc)) {
        fprintf(stderr, "  [NV2A-GL] no cube map pbuffer (error %lu): reflections are copied\n", GetLastError());
        cube_free(c);
        s_cube_pb = 0;
        return;
    }
    c->va = s_cube_want.va;
    c->stride = s_cube_want.stride;
    c->size = size;
    c->face = -1;
    c->drawn_frame = s_frame_no;
    s_current = NULL;
    glGenTextures(1, &c->tex);
    /* what the faces show now, drawn over */
    fixed_function();
    ctx_forget();
    scissor_off();
    unit_set(0);
    unit_off();
    glEnable(GL_TEXTURE_2D);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glViewport(0, 0, (GLsizei)size, (GLsizei)size);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    for (f = 0; f < 6; f++) {
        const int at[3] = { WGL_CUBE_MAP_FACE_ARB, WGL_TEXTURE_CUBE_MAP_POSITIVE_X_ARB + (int)f, 0 };
        GlTarget *t = face[f];
        wglMakeCurrent(NULL, NULL);             /* (see target_draw_on) */
        p_wglSetPbufferAttribARB(c->pb, at);
        wglMakeCurrent(c->dc, s_prc);
        c->face = (int)f;
        tex_bind(GL_TEXTURE_2D, t->tex);
        if (!t->bound)
            p_wglBindTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
        t->bound = 1;
        glBegin(GL_QUADS);
        glTexCoord2f(0, 0); glVertex2f(-1, -1);
        glTexCoord2f(1, 0); glVertex2f(1, -1);
        glTexCoord2f(1, 1); glVertex2f(1, 1);
        glTexCoord2f(0, 1); glVertex2f(-1, 1);
        glEnd();
    }
    glDisable(GL_TEXTURE_2D);
    for (f = 0; f < 6; f++) {
        GlTarget *t = face[f], was = *t;
        target_release(t);
        t->color_va = was.color_va;
        t->zeta_va = was.zeta_va;
        t->zeta_format = was.zeta_format;
        t->width = t->height = t->pw = t->ph = t->tw = t->th = size;
        t->aax = t->aay = 1;
        t->last_used = was.last_used;
        t->drawn = was.drawn;
        t->drawn_frame = was.drawn_frame;
        t->pb = c->pb;
        t->dc = c->dc;
        t->tex = c->tex;
        t->cube = c;
        t->face = f;
        c->faces++;
    }
    s_current = NULL;
    ctx_forget();
    fprintf(stderr, "  [NV2A-GL] cube map %08X %ux%u: its faces drawn in place (a cube map pbuffer)\n",
            c->va, size, size);
}

static GLuint lit_texture(void)
{
    static const uint32_t white = 0xFFFFFFFFu;
    if (!s_lit_tex) {
        glGenTextures(1, &s_lit_tex);
        tex_bind(GL_TEXTURE_2D, s_lit_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_BGRA, GL_UNSIGNED_BYTE, &white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return s_lit_tex;
}

/* Bind the texture for stage `tx`; returns its GL target (GL_TEXTURE_2D,
 * GL_TEXTURE_RECTANGLE for a linear texture, which addresses texels and may
 * be any size, GL_TEXTURE_3D for a volume, GL_TEXTURE_CUBE_MAP), 0 when it
 * cannot be decoded. `slot`: see stage_slots. */
static GLenum texcache_bind(const Nv2aGpuTexture *tx, uint32_t slot, const GlTarget *cur)
{
    static uint32_t *scratch;
    static size_t scratch_n;
    uint32_t key[7], h = 2166136261u, i;
    GlTex *e = NULL, *victim = NULL;
    GLenum dxt = 0;
    int cube = tx->cube && s_cube_tex && tx->width == tx->height;
    int vol = volume_whole(tx);
    size_t texels = (size_t)tx->width * tx->height;
    /* level 0 of a volume texture decodes every slice, also where only the
     * first can go to the card */
    size_t decoded = texels * (tx->depth > 1 && !tx->cube ? tx->depth : 1u);
    size_t sent = vol ? decoded : texels;

    if (s_tc_static < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_TEXCACHE");
        s_tc_static = v && *v == 's' ? 1 : v && *v == 'f' ? 2 : 0;
    }
    if (!texels)
        return 0;
    if (cube && !s_fbo && cube_bind(tx, cur))
        return GL_TEXTURE_CUBE_MAP;
    /* DXT images go to the card as stored: no decoding on the CPU (which
     * stopped the frame, 11 ms for one 512x512 image) and a quarter or an
     * eighth of the video memory. */
    if (s_s3tc && !s_tex_decoder && tx->normalized && !tx->cube && tx->depth <= 1
            && !(tx->width & 3) && !(tx->height & 3))
        dxt = tx->color == 0x0C ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
            : tx->color == 0x0E ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
            : tx->color == 0x0F ? GL_COMPRESSED_RGBA_S3TC_DXT5_EXT : 0;
    key[0] = tx->offset; key[1] = tx->format_raw; key[2] = tx->width | (tx->height << 16);
    key[3] = tx->pitch; key[4] = tx->palette; key[5] = tx->control1;
    key[6] = slot;
    for (i = 0; i < sizeof key / sizeof key[0]; i++)
        h = (h ^ key[i]) * 16777619u;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    for (i = 0; i < TEXPROBE; i++) {
        GlTex *c = &s_tc[(h + i) & (TEXCACHE - 1)];
        if (c->tex && !memcmp(c->key, key, sizeof key)) {
            e = c;
            break;
        }
        if (!victim || (victim->tex && (!c->tex || c->last_used < victim->last_used)))
            victim = c;
    }
    if (!e) {
        e = victim;
        if (e->tex)
            glDeleteTextures(1, &e->tex);
        s_tc_bytes -= e->bytes;
        ctx_forget_textures();
        memset(e, 0, sizeof *e);
        memcpy(e->key, key, sizeof key);
        glGenTextures(1, &e->tex);
        e->target = cube ? GL_TEXTURE_CUBE_MAP : vol ? GL_TEXTURE_3D : (!tx->normalized && s_rect_tex) ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    }
    e->last_used = ++s_clock;
    e->used_frame = s_frame_no;
    if (e->failed && s_frame_no - e->frame < e->wait)
        return 0;
    s_parm_of = &e->tparm;
    tex_bind(e->target, e->tex);
    {
        int stale;
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();

        if (!e->filled || e->failed)
            stale = 1;
        else if (s_tc_static == 1)
            stale = 0;
        else if (s_tc_static == 0 && e->watched) {
            uint32_t ep = guest_dirty_epoch();
            stale = ep != e->epoch
                    && (guest_dirty_changed(mem + tx->offset, tx->bytes, e->sig)
                        || (tx->palette && guest_dirty_changed(mem + tx->palette, 256 * 4, e->psig)));
            e->epoch = ep;
        }
        else
            stale = e->frame != s_frame_no;
        if (stale && s_tc_static == 0 && tx->bytes) {
            /* Watched before the read, so a write while it decodes shows up
             * next time. */
            e->span = tx->bytes;
            e->watched = guest_dirty_watch(mem + tx->offset, tx->bytes, &e->sig)
                         && (!tx->palette
                             || guest_dirty_watch(mem + tx->palette, 256 * 4, &e->psig));
        }
        if (!stale)
            goto bound;
        e->failed = 0;
        if (dxt) {
            GLsizei bytes = (GLsizei)(texels / (tx->color == 0x0C ? 2 : 1));
            /* From a copy, and as a whole image each time: the guest's pages
             * are read-only while they are watched, and what a GeForce4's
             * driver does with such memory, or with a new image put over an
             * old one's, is not known. RECOMP_NV2A_GL_DXT_DIRECT=1: as it was. */
            static int direct = -1;
            const void *from = mem + tx->offset;
            int tries, refused;
            GLC_BEGIN();
            if (direct < 0) {
                const char *v = getenv("RECOMP_NV2A_GL_DXT_DIRECT");
                direct = v && v[0] == '1';
            }
            if (!direct) {
                if (texels > scratch_n) {
                    uint32_t *ns = (uint32_t *)realloc(scratch, texels * 4);
                    if (!ns)
                        goto failed;
                    scratch = ns;
                    scratch_n = texels;
                }
                memcpy(scratch, from, (size_t)bytes);
                from = scratch;
            }
            gl_error_clear("a texture");
            for (tries = 0;; tries++) {
                if (e->filled && direct)
                    p_glCompressedTexSubImage2D(e->target, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height,
                                                dxt, bytes, from);
                else
                    p_glCompressedTexImage2D(e->target, 0, dxt, (GLsizei)tx->width, (GLsizei)tx->height, 0,
                                             bytes, from);
                refused = gl_refused("texture", tx->offset, tx->width, tx->height, (uint32_t)bytes);
                if (!refused || tries)
                    break;
                textures_free(2);
                tex_bind(e->target, e->tex);
            }
            GLC_END(GLC_UPLOAD);
            if (refused)
                goto refused;
            s_tc_bytes += (uint32_t)bytes - e->bytes;
            e->bytes = (uint32_t)bytes;
            e->filled = 1;
            e->frame = s_frame_no;
            s_dxt_uploads++;
            goto bound;
        }
    }
    {
        if (decoded > scratch_n) {
            uint32_t *ns = (uint32_t *)realloc(scratch, decoded * 4);
            if (!ns)
                goto failed;
            scratch = ns;
            scratch_n = decoded;
        }
        if (cube) {
            int up = upload_cube(tx, scratch, e->filled);
            if (up < 0) {
                textures_free(2);
                tex_bind(e->target, e->tex);
                up = upload_cube(tx, scratch, 0);
            }
            if (up < 0)
                goto refused;
            if (!up)
                goto failed;
            e->filled = 1;
            e->frame = s_frame_no;
            s_decodes++;
            s_cube_uploads++;
            memset(e->face_drawn, 0, sizeof e->face_drawn);
            goto bound;
        }
        if (!(s_tex_decoder ? s_tex_decoder(tx, scratch) : nv2a_gpu_decode_texture(tx, scratch)))
            goto failed;
        {
            /* RECOMP_NV2A_GL_TEX_DUMP=<hex address>:<file.bmp>: the first
             * decode of the texture at that address, as decoded (alpha in
             * the BMP's fourth byte), with its format on the log
             * (diagnosis). */
            static int dump = -1;
            static unsigned long dva;
            static const char *dpath;
            if (dump < 0) {
                const char *arg = getenv("RECOMP_NV2A_GL_TEX_DUMP");
                char *end = NULL;
                dump = 0;
                if (arg) {
                    dva = strtoul(arg, &end, 16);
                    if (end && *end == ':' && end[1]) {
                        dpath = end + 1;
                        dump = 1;
                    }
                }
            }
            if (dump && tx->offset == (uint32_t)dva) {
                /* every decode; the file keeps the latest. Win32 file calls,
                 * not the C runtime's: an fopen here stopped this thread for
                 * good on the XP PC (a runtime lock another thread held). */
                HANDLE f;
                dump++;
                fprintf(stderr, "  [NV2A-GL] texture %08X decode %d (frame %u, watched %d): format "
                        "%02X %ux%u pitch %u palette %08X control1 %08X\n", tx->offset, dump - 1,
                        s_frame_no, e->watched, tx->format_raw, tx->width, tx->height,
                        tx->pitch, tx->palette, tx->control1);
                f = CreateFileA(dpath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (f != INVALID_HANDLE_VALUE) {
                    /* a volume's slices one below the other */
                    uint32_t rows = (uint32_t)(decoded / tx->width), bytes = tx->width * rows * 4;
                    uint8_t hd[54] = { 'B', 'M' };
                    uint32_t v[] = { 54 + bytes, 0, 54, 40, tx->width, 0u - rows,
                                     1 | (32u << 16), 0, bytes };
                    DWORD wr;
                    memcpy(hd + 2, v, sizeof v);
                    WriteFile(f, hd, 54, &wr, NULL);
                    WriteFile(f, scratch, bytes, &wr, NULL);
                    CloseHandle(f);
                }
            }
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        {
            int tries, refused;
            GLC_BEGIN();
            gl_error_clear("a texture");
            for (tries = 0;; tries++) {
                if (vol && e->filled)
                    p_glTexSubImage3D(e->target, 0, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height,
                                      (GLsizei)tx->depth, GL_BGRA, GL_UNSIGNED_BYTE, scratch);
                else if (vol)
                    p_glTexImage3D(e->target, 0, GL_RGBA8, (GLsizei)tx->width, (GLsizei)tx->height,
                                   (GLsizei)tx->depth, 0, GL_BGRA, GL_UNSIGNED_BYTE, scratch);
                else if (e->filled)
                    glTexSubImage2D(e->target, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height,
                                    GL_BGRA, GL_UNSIGNED_BYTE, scratch);
                else
                    glTexImage2D(e->target, 0, GL_RGBA8, (GLsizei)tx->width, (GLsizei)tx->height, 0,
                                 GL_BGRA, GL_UNSIGNED_BYTE, scratch);
                refused = gl_refused("image", tx->offset, tx->width, tx->height, (uint32_t)(sent * 4));
                if (!refused || tries)
                    break;
                textures_free(2);
                tex_bind(e->target, e->tex);
            }
            GLC_END(GLC_UPLOAD);
            if (refused)
                goto refused;
            s_tc_bytes += (uint32_t)(sent * 4) - e->bytes;
            e->bytes = (uint32_t)(sent * 4);
            s_vol_uploads += (uint32_t)vol;
        }
        e->filled = 1;
        e->frame = s_frame_no;
        s_decodes++;
    }
bound:
    e->wait = 0;
    if (cube && cur)
        cube_faces_from_targets(tx, e, cur);
    return e->target;

    /* No texture for this frame, and tried again in the next, written or not:
     * the card may have room by then. While it keeps refusing, after 2, 4 and
     * up to 64 frames: each try decodes the image and frees others, which a
     * full card would pay in every frame. What it holds of a refused image is
     * undefined, so the next one goes up whole. */
refused:
    e->wait = e->wait ? (e->wait < 64 ? e->wait * 2 : 64) : 1;
    e->filled = 0;
    s_tc_bytes -= e->bytes;
    e->bytes = 0;
failed:
    if (!e->wait)
        e->wait = 1;
    e->failed = 1;
    e->frame = s_frame_no;
    return 0;
}

static GLint gl_address(uint32_t mode, GLenum target)
{
    if (target == GL_TEXTURE_CUBE_MAP)
        return GL_CLAMP_TO_EDGE;               /* a border or a repeat shows at the faces' edges */
    if (target == GL_TEXTURE_RECTANGLE)
        return mode == 4 ? GL_CLAMP_TO_BORDER : GL_CLAMP_TO_EDGE;
    switch (mode) {
    case 2:  return GL_MIRRORED_REPEAT;
    case 3:  return GL_CLAMP_TO_EDGE;
    case 4:  return GL_CLAMP_TO_BORDER;
    default: return GL_REPEAT;
    }
}

static int gl_linear(uint32_t filter)
{
    return filter == 2 || filter == 4 || filter == 6;
}

/* Do two stages look the image they share up in the same way, as GL sees it? */
static int same_sampling(const Nv2aGpuTexture *a, const Nv2aGpuTexture *b)
{
    const GLenum target = a->cube && s_cube_tex && a->width == a->height ? GL_TEXTURE_CUBE_MAP
                          : !a->normalized && s_rect_tex ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    const int vol = volume_whole(a);

    if (gl_linear(a->filter >> 24 & 0xF) != gl_linear(b->filter >> 24 & 0xF)
        || gl_linear(a->filter >> 16 & 0xFF) != gl_linear(b->filter >> 16 & 0xFF))
        return 0;
    if (target == GL_TEXTURE_CUBE_MAP)
        return 1;
    if (gl_address(a->addr_u, target) != gl_address(b->addr_u, target)
        || gl_address(a->addr_v, target) != gl_address(b->addr_v, target)
        || (vol && gl_address(a->addr_p & 0xF, target) != gl_address(b->addr_p & 0xF, target)))
        return 0;
    return a->border_color == b->border_color
           || !(a->addr_u == 4 || a->addr_v == 4 || (vol && (a->addr_p & 0xF) == 4));
}

/* The address modes, the filters and the border colour belong to the texture
 * object: stages that look one image up in different ways need an object each.
 * slot[i] says which of the image's objects stage i takes. It follows from the
 * draw alone, never from what was drawn before. */
static void stage_slots(const Nv2aGpuDraw *d, uint32_t program, uint32_t slot[4])
{
    uint32_t i, j;

    for (i = 0; i < 4; i++) {
        const Nv2aGpuTexture *a = &d->tex[i];
        slot[i] = 0;
        for (j = 0; j < i; j++) {
            const Nv2aGpuTexture *b = &d->tex[j];
            const uint32_t mode = (program >> (5 * j)) & 0x1F;
            if (a->offset != b->offset || !b->valid || !b->enabled || mode == 0 || mode == 4 || mode == 5
                || a->format_raw != b->format_raw || a->width != b->width || a->height != b->height
                || a->pitch != b->pitch || a->palette != b->palette || a->control1 != b->control1)
                continue;
            if (same_sampling(a, b)) {
                slot[i] = slot[j];
                break;
            }
            if (slot[i] <= slot[j])
                slot[i] = slot[j] + 1;
        }
    }
}

/* Stage i's texture bound to the active unit; *su, *sv scale the stage's
 * coordinates to the bound texture's. Returns the GL target, 0 for none. */
static GLenum bind_stage_tex(const Nv2aGpuTexture *tx, uint32_t slot, const GlTarget *cur, float *su, float *sv);

/* Stage 0 bound for the draw; *su, *sv scale the vertices' coordinates to
 * the bound texture's. Returns the enabled GL target, 0 for none. */
static GLenum bind_stage0(const Nv2aGpuDraw *d, const GlTarget *cur, float *su, float *sv)
{
    *su = *sv = 1.0f;
    if (!d->textured)
        return 0;
    return bind_stage_tex(&d->tex[0], 0, cur, su, sv);
}

static GLenum bind_stage_tex(const Nv2aGpuTexture *tx, uint32_t slot, const GlTarget *cur, float *su, float *sv)
{
    GLenum target = 0;
    uint32_t k;

    *su = *sv = 1.0f;
    s_parm_of = NULL;
    if (!tx->valid || !tx->enabled)
        return 0;
    if (tx->color >= 0x2A && tx->color <= 0x31) {
        /* A shadow map: lit until depth textures are compared. */
        tex_bind(GL_TEXTURE_2D, lit_texture());
        s_shadow_lit++;
        return GL_TEXTURE_2D;
    }
    for (k = nv2a_gpu_texture_may_be_target(tx->color) ? 0 : s_num_targets; k < s_num_targets; k++) {
        GlTarget *src = &s_targets[k];
        /* (a surface has no slices: a volume there comes from memory, also
         * where only its first slice is used) */
        if (src->color_va != tx->offset || src == cur || !src->tex || src->cube || tx->cube || tx->depth > 1)
            continue;
        {
            /* RECOMP_NV2A_GL_RT_LIT=<hex address>: that target reads white
             * where it is sampled (diagnosis: is a target's content what
             * darkens a surface?) */
            static int rt_lit = -1;
            static unsigned long rt_va;
            if (rt_lit < 0) {
                const char *e = getenv("RECOMP_NV2A_GL_RT_LIT");
                rt_lit = e != NULL;
                rt_va = e ? strtoul(e, NULL, 16) : 0;
            }
            if (rt_lit && src->color_va == (uint32_t)rt_va) {
                tex_bind(GL_TEXTURE_2D, lit_texture());
                target = GL_TEXTURE_2D;
                break;
            }
        }
        /* A guest surface drawn on the GPU: its pbuffer's image. */
        tex_bind(GL_TEXTURE_2D, src->tex);
        if (!s_fbo && !src->bound) {
            GLC_BEGIN();
            p_wglBindTexImageARB(src->pb, WGL_FRONT_LEFT_ARB);
            GLC_END(GLC_BIND);
            src->bound = 1;
        }
        if (tx->normalized) {
            *su = (float)src->width / (float)src->pw;
            *sv = (float)src->height / (float)src->ph;
        } else {
            *su = 1.0f / (float)src->pw;
            *sv = 1.0f / (float)src->ph;
        }
        s_rt_samples++;
        s_parm_of = &src->tparm;
        target = GL_TEXTURE_2D;
        break;
    }
    if (!target) {
        target = texcache_bind(tx, slot, cur);
        if (!target)
            return 0;
    }
    {
        uint32_t mag = (tx->filter >> 24) & 0xF, min = (tx->filter >> 16) & 0xFF;
        /* the third axis: GL's own default repeats, and at r = 0 a filtered
         * lookup then mixes the first slice with the last */
        const uint32_t addr_r = target == GL_TEXTURE_3D ? tx->addr_p & 0xF : 0;
        uint32_t parm = 1u | tx->addr_u << 4 | tx->addr_v << 8 | mag << 12 | min << 16
                        | addr_r << 24;
        const int bordered = tx->addr_u == 4 || tx->addr_v == 4 || addr_r == 4;
        uint32_t border = bordered ? tx->border_color : 0;
        uint32_t *was = s_parm_of ? s_parm_of : &parm;
        if (!s_parm_of || was[0] != parm || was[1] != border) {
            /* only those that differ: the driver checks the texture again
             * after each, also when nothing changes */
            const uint32_t w = s_parm_of && s_rc_diff ? was[0] : 0;
            const int lin_mag = gl_linear(mag), lin_min = gl_linear(min);
            const uint32_t wmag = w >> 12 & 0xF, wmin = w >> 16 & 0xFF;
            if (!w || gl_address(w >> 4 & 0xF, target) != gl_address(tx->addr_u, target))
                glTexParameteri(target, GL_TEXTURE_WRAP_S, gl_address(tx->addr_u, target)), s_tex_parms++;
            if (!w || gl_address(w >> 8 & 0xF, target) != gl_address(tx->addr_v, target))
                glTexParameteri(target, GL_TEXTURE_WRAP_T, gl_address(tx->addr_v, target)), s_tex_parms++;
            if (target == GL_TEXTURE_3D
                && (!w || gl_address(w >> 24 & 0xF, target) != gl_address(addr_r, target)))
                glTexParameteri(target, GL_TEXTURE_WRAP_R, gl_address(addr_r, target)), s_tex_parms++;
            if (!w || gl_linear(wmag) != lin_mag)
                glTexParameteri(target, GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST), s_tex_parms++;
            if (!w || gl_linear(wmin) != lin_min)
                glTexParameteri(target, GL_TEXTURE_MIN_FILTER, lin_min ? GL_LINEAR : GL_NEAREST), s_tex_parms++;
            if (bordered) {
                GLfloat bc[4];
                bc[0] = (float)((tx->border_color >> 16) & 0xFF) / 255.0f;
                bc[1] = (float)((tx->border_color >> 8) & 0xFF) / 255.0f;
                bc[2] = (float)(tx->border_color & 0xFF) / 255.0f;
                bc[3] = (float)(tx->border_color >> 24) / 255.0f;
                glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, bc);
                s_tex_parms++;
            }
            if (s_parm_of) {
                was[0] = parm;
                was[1] = border;
            }
        }
    }
    s_tex_draws++;
    return target;
}

/* ---- stage 0 from the combiners --------------------------------------------
 * Phase G1 has one fixed-function stage, not the combiners. Each new
 * configuration is run once through the executor's evaluator with texture 0
 * and the diffuse colour each white or black: what the output follows picks
 * the operation -- texture * diffuse, the texture or the diffuse alone (times
 * a constant when white does not come out white), or a constant (as the D3D9
 * back end does). Without combiners: texture * diffuse, or the diffuse. */

enum { OP_MOD = 0, OP_TEX, OP_DIFF, OP_CONST };
static uint32_t s_rc_approx;

static void classify(const float a[4], const float b[4], const float c[4], int lo, int hi,
                     int textured, int *op, int *scaled)
{
    int i, dep_t = 0, dep_v = 0, white = 1;
    for (i = lo; i < hi; i++) {
        if (fabsf(a[i] - b[i]) > 1.0f / 255.0f) dep_v = 1;   /* the diffuse matters */
        if (fabsf(a[i] - c[i]) > 1.0f / 255.0f) dep_t = 1;   /* the texture matters */
        if (a[i] < 254.0f / 255.0f) white = 0;
    }
    if (!textured)
        dep_t = 0;
    *op = dep_t && dep_v ? OP_MOD : dep_t ? OP_TEX : dep_v ? OP_DIFF : OP_CONST;
    *scaled = (*op == OP_TEX || *op == OP_DIFF) && !white;
}

static void env_part(int alpha, int op, int scaled)
{
    GLenum comb = alpha ? GL_COMBINE_ALPHA : GL_COMBINE_RGB;
    GLenum s0 = alpha ? GL_SOURCE0_ALPHA : GL_SOURCE0_RGB, s1 = alpha ? GL_SOURCE1_ALPHA : GL_SOURCE1_RGB;
    GLenum o0 = alpha ? GL_OPERAND0_ALPHA : GL_OPERAND0_RGB, o1 = alpha ? GL_OPERAND1_ALPHA : GL_OPERAND1_RGB;
    GLint operand = alpha ? GL_SRC_ALPHA : GL_SRC_COLOR;
    GLint src0 = op == OP_MOD || op == OP_TEX ? GL_TEXTURE : op == OP_DIFF ? GL_PRIMARY_COLOR : GL_CONSTANT;
    GLint src1 = op == OP_MOD ? GL_PRIMARY_COLOR : GL_CONSTANT;
    int two = op == OP_MOD || scaled;
    glTexEnvi(GL_TEXTURE_ENV, comb, two ? GL_MODULATE : GL_REPLACE);
    glTexEnvi(GL_TEXTURE_ENV, s0, src0);
    glTexEnvi(GL_TEXTURE_ENV, o0, operand);
    glTexEnvi(GL_TEXTURE_ENV, s1, src1);
    glTexEnvi(GL_TEXTURE_ENV, o1, operand);
}

static void stage0_env(const Nv2aGpuDraw *d, int textured)
{
    static Nv2aCombiner last;
    static int have_last, last_textured, op_rgb, op_a, sc_rgb, sc_a;
    static GLfloat factor[4];

    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    if (!d->combiner_active || !d->combiner) {
        int op = textured ? OP_MOD : OP_DIFF;
        env_part(0, op, 0);
        env_part(1, op, 0);
        return;
    }
    if (!have_last || last_textured != textured || memcmp(&last, d->combiner, sizeof last) != 0) {
        static const float one[4] = { 1, 1, 1, 1 }, zero[4] = { 0, 0, 0, 0 };
        float t1[4][4], t0[4][4], fog[4] = { 0, 0, 0, 1 }, a[4], b[4], c[4];
        int k;
        for (k = 0; k < 4; k++) {
            memcpy(t1[k], k == 0 ? one : zero, sizeof one);
            memcpy(t0[k], zero, sizeof zero);
        }
        nv2a_rc_eval(d->combiner, one, zero, fog, (const float (*)[4])t1, a);
        nv2a_rc_eval(d->combiner, zero, zero, fog, (const float (*)[4])t1, b);
        nv2a_rc_eval(d->combiner, one, zero, fog, (const float (*)[4])t0, c);
        classify(a, b, c, 0, 3, textured, &op_rgb, &sc_rgb);
        classify(a, b, c, 3, 4, textured, &op_a, &sc_a);
        memcpy(factor, a, sizeof factor);
        memcpy(&last, d->combiner, sizeof last);
        have_last = 1;
        last_textured = textured;
    }
    s_rc_approx++;
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, factor);
    env_part(0, op_rgb, sc_rgb);
    env_part(1, op_a, sc_a);
}

/* ---- render state ---------------------------------------------------------
 * The NV2A takes OpenGL's enums: compare functions, blend factors and
 * equations, stencil operations and faces pass straight through. */

/* A w-buffered draw stores its distance w, which spreads the precision evenly
 * over the range. OpenGL interpolates only z / w, so the depth is written as
 * 1 - n / w: the same order, flat surfaces stay flat, and with n at 1/20000 of
 * the range a step is under a millimetre at 40 m of a 3 km range. The title's
 * own z / w, from a near plane at 1/300000, had steps of centimetres there and
 * surfaces laid on one another (a banner on a bridge) flickered; its polygon
 * offsets, in units of w, also moved a decal by metres. Nearer than n the
 * depth clamps to 0. RECOMP_NV2A_GL_WDEPTH=0: the title's z / w (comparison).
 * Returns n in depth units, 0 for a z-buffered draw. */
static float wdepth_near(const Nv2aRenderState *rs, uint32_t zeta_va, uint32_t zeta_format)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_WDEPTH");
        on = !(e && e[0] == '0');
    }
    if (!on || !rs || !zeta_va || !rs->z_perspective || !(rs->depth_test_enable || rs->depth_write))
        return 0.0f;
    return (zeta_format == 1 ? 65535.0f : 16777215.0f) / 20000.0f;
}

/* The number that names the registers a draw is made with: its constants left
 * out where the executor tells them apart. */
static uint32_t regs_key(const Nv2aGpuDraw *d)
{
    return d->regs_gen ? d->regs_gen : d->state_gen;
}

static int apply_state_now(const Nv2aRenderState *rs, const GlTarget *t)
{
    static Nv2aRenderState was;                 /* what the context holds, while state_ok */
    static int was_depth, was_stencil, was_clamp, was_offset;
    static float was_units, was_factor;
    static int delta = -1;
    int has_depth = t->zeta_va != 0, stencil, clamp, offset, all;
    float units, factor;

    if (delta < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_STATE_DELTA");
        delta = !(e && e[0] == '0');            /* 0: everything, every time (comparison) */
    }
    if (!rs) {
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_STENCIL_TEST);
        if (has_depth) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthMask(GL_FALSE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        s_ctx.state_known = 0;
        return 1;
    }
    if (rs->cull_enable && rs->cull_face == 0x408)  /* GL_FRONT_AND_BACK: nothing drawn */
        return 0;
    all = !delta || !s_ctx.state_ok || !s_ctx.state_known;
#define DIFF(f) (all || rs->f != was.f)
    if (DIFF(cull_enable) || DIFF(cull_face) || DIFF(front_face)) {
        if (rs->cull_enable) {
            /* Guest windings are mirrored in GL's frame (y up): keep the faces
             * the guest keeps. Back faces culled with CCW fronts means the
             * guest keeps triangles counter-clockwise on its y-down screen,
             * clockwise in GL's. */
            int front_ccw = rs->front_face == 0x901, cull_back = rs->cull_face != 0x404;
            int keep_screen_ccw = cull_back ? front_ccw : !front_ccw;
            glEnable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            glFrontFace(keep_screen_ccw ? GL_CW : GL_CCW);
        } else {
            glDisable(GL_CULL_FACE);
        }
    }
    if (DIFF(depth_test_enable) || DIFF(depth_write) || DIFF(depth_func) || has_depth != was_depth) {
        if (has_depth && rs->depth_test_enable) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(rs->depth_func);
        } else if (has_depth && rs->depth_write) {
            glEnable(GL_DEPTH_TEST);            /* writes need the test on */
            glDepthFunc(GL_ALWAYS);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthMask(has_depth && rs->depth_write ? GL_TRUE : GL_FALSE);
    }
    clamp = rs->depth_clip == 0 || wdepth_near(rs, t->zeta_va, t->zeta_format) > 0.0f;
    if (s_depth_clamp && (all || clamp != was_clamp)) {
        if (clamp)
            glEnable(GL_DEPTH_CLAMP);
        else
            glDisable(GL_DEPTH_CLAMP);
    }
    if (DIFF(alpha_test_enable) || DIFF(alpha_func) || DIFF(alpha_ref)) {
        if (rs->alpha_test_enable) {
            glEnable(GL_ALPHA_TEST);
            glAlphaFunc(rs->alpha_func, (float)(rs->alpha_ref & 0xFF) / 255.0f);
        } else {
            glDisable(GL_ALPHA_TEST);
        }
    }
    if (DIFF(blend_enable) || DIFF(blend_src) || DIFF(blend_dst) || DIFF(blend_eq) || DIFF(blend_color)) {
        if (rs->blend_enable) {
            glEnable(GL_BLEND);
            glBlendFunc(rs->blend_src, rs->blend_dst);
            if (p_glBlendEquation)
                p_glBlendEquation(rs->blend_eq ? rs->blend_eq : GL_FUNC_ADD);
            if (p_glBlendColor)
                p_glBlendColor((float)((rs->blend_color >> 16) & 0xFF) / 255.0f,
                               (float)((rs->blend_color >> 8) & 0xFF) / 255.0f,
                               (float)(rs->blend_color & 0xFF) / 255.0f,
                               (float)(rs->blend_color >> 24) / 255.0f);
        } else {
            glDisable(GL_BLEND);
        }
    }
    if (DIFF(color_mask))
        glColorMask((rs->color_mask & 0x00010000u) != 0, (rs->color_mask & 0x00000100u) != 0,
                    (rs->color_mask & 0x00000001u) != 0, (rs->color_mask & 0x01000000u) != 0);
    stencil = rs->stencil_enable && has_depth && t->zeta_format == 2;
    if (all || stencil != was_stencil
        || (stencil && (DIFF(stencil_func) || DIFF(stencil_ref) || DIFF(stencil_func_mask)
                        || DIFF(stencil_write_mask) || DIFF(stencil_fail) || DIFF(stencil_zfail)
                        || DIFF(stencil_zpass)))) {
        if (stencil) {
            glEnable(GL_STENCIL_TEST);
            glStencilFunc(rs->stencil_func, (GLint)(rs->stencil_ref & 0xFF), rs->stencil_func_mask);
            glStencilMask(rs->stencil_write_mask);
            glStencilOp(rs->stencil_fail, rs->stencil_zfail, rs->stencil_zpass);
        } else {
            glDisable(GL_STENCIL_TEST);
        }
    }
    offset = rs->poly_offset_fill && (rs->poly_offset_units != 0.0f || rs->poly_offset_factor != 0.0f);
    /* the vertex program adds a w-buffered draw's units, which are w's */
    units = wdepth_near(rs, t->zeta_va, t->zeta_format) > 0.0f ? 0.0f : rs->poly_offset_units;
    /* depth changes less from one pixel to the next at the internal resolution */
    factor = rs->poly_offset_factor * max((float)t->tw / (float)t->pw, (float)t->th / (float)t->ph);
    if (all || offset != was_offset || (offset && (factor != was_factor || units != was_units))) {
        if (offset) {
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(factor, units);
        } else {
            glDisable(GL_POLYGON_OFFSET_FILL);
        }
    }
#undef DIFF
    /* the fields a disabled part did not send are sent when it is enabled:
     * its enable is in the same group */
    was = *rs;
    was_depth = has_depth;
    was_stencil = stencil;
    was_clamp = clamp;
    was_offset = offset;
    was_units = units;
    was_factor = factor;
    s_ctx.state_known = 1;
    return 1;
}

/* The state for the draw; nothing to do when no state method came between it
 * and the last one on this target. */
static int apply_state(const Nv2aGpuDraw *d, const GlTarget *t)
{
    const uint32_t gen = regs_key(d);
    if (s_ctx.state_ok && gen && gen == s_ctx.state_gen && s_ctx.state_t == t
        && s_ctx.zeta_va == t->zeta_va && s_ctx.zeta_format == t->zeta_format) {
        s_same_state++;
        return 1;
    }
    s_ctx.state_ok = apply_state_now(d->state, t);
    s_ctx.state_gen = gen;
    s_ctx.state_t = t;
    s_ctx.zeta_va = t->zeta_va;
    s_ctx.zeta_format = t->zeta_format;
    return s_ctx.state_ok;
}

/* ---- the title's vertex programs (phase G2) -------------------------------
 * nv2a_d3d9_vs11.c translates a program once (registers by value, the
 * screen-to-clip epilogue with OpenGL's depth); its vs_1_1 tokens map one to
 * one onto ARB_vertex_program text: r# -> R#, v# -> vertex.attrib[#], c# ->
 * program.local[#], oPos/oFog/oD#/oT# -> result.*. Programs it refuses, and
 * all without ARB_vertex_program, run on the CPU path. RECOMP_NV2A_GL_VP=0
 * keeps everything on the CPU (diagnosis). */

/* Where a program's inputs lay in its last draw from the shared buffers. */
typedef struct {
    uint32_t n, stride, packed, extent, konst, stamp;   /* n: inputs read from an array */
    struct { uint32_t attr, type, size, off, bytes; } in[16];
    uint32_t key[16];                   /* s_arr.key of each attribute */
} GlLayout;

typedef struct {
    uint32_t hash, start;
    GLuint prog;
    Nv2aVs11Info info;
    int failed;
    uint64_t last_use;
    uint32_t bgra;                /* bit i: input v[i] is D3DCOLOR without BGRA ext; x<->z swapped */
    uint32_t shorts, norm;        /* norm_inputs() it was made for, and those of them it scales itself */
    uint32_t wdepth;              /* NV2A_VS11_GL_WDEPTH or 0 */
    int alt;                      /* RECOMP_NV2A_GL_ALT variant (2, 3) or 0 */
    uint32_t scaled;              /* bit i: oT[i] (1-3) scaled by c[c_tex + i] */
    uint32_t const_gen, have[4];  /* constants_gen its locals hold; locals set so far */
    float loc[128][4];            /* and their values */
    GlLayout lay;
    uint32_t conv;                /* the s_conv.stamp its other locals are of, 0: none */
} GlVp;

#define VP_CACHE 256
static GlVp s_vpc[VP_CACHE];
static uint32_t s_vp_hash[VP_CACHE];    /* each entry's hash: an entry is over 2 KB */
static uint32_t s_vp_used;              /* entries in use, from the first */
static int s_vp_on = -1;
static uint32_t s_vp_changes;           /* entries made or made again */
static uint64_t s_vp_clock;
static uint64_t s_vp_words[VP_CACHE];   /* the lean path's hash of each program; 0 unknown */
static uint32_t s_vp_made, s_vp_refused, s_vp_draws, s_vp_cpu_draws;

/* The scale of each stage's coordinates to the texture bound there, where the
 * vertex program applies it (the register combiners' path; a fragment program
 * scales its own): a render target in a pbuffer of the next power of two. */
static float s_stage_scale[4][2];
static uint32_t s_scaled;               /* bit i: stage i (1-3) needs it */

static uint32_t tok_regtype(uint32_t t)
{
    return ((t >> 28) & 7) | ((t >> 8) & 0x18);
}

static void vp_reg(char *b, size_t n, uint32_t t)
{
    uint32_t num = t & 0x7FF;
    switch (tok_regtype(t)) {
    case 0:  snprintf(b, n, "R%u", num); break;
    case 1:  snprintf(b, n, "vertex.attrib[%u]", num); break;
    case 2:  if (t & (1u << 13))                /* relative: c[a0.x + num] */
                 snprintf(b, n, "c[A0.x + %u]", num);
             else
                 snprintf(b, n, "c[%u]", num);
             break;
    case 3:  snprintf(b, n, "A0"); break;
    case 4:  snprintf(b, n, num == 0 ? "result.position" : num == 1 ? "result.fogcoord"
                                                                    : "result.pointsize"); break;
    case 5:  snprintf(b, n, num == 0 ? "result.color.primary" : "result.color.secondary"); break;
    case 6:  snprintf(b, n, "result.texcoord[%u]", num); break;
    default: snprintf(b, n, "R0"); break;
    }
}

static void vp_dst(char *b, size_t n, uint32_t t)
{
    uint32_t m = (t >> 16) & 0xF;
    size_t l;
    vp_reg(b, n, t);
    if (m != 0xF) {
        l = strlen(b);
        snprintf(b + l, n - l, ".%s%s%s%s", (m & 1) ? "x" : "", (m & 2) ? "y" : "",
                 (m & 4) ? "z" : "", (m & 8) ? "w" : "");
    }
}

/* Inputs a program under way reads scaled, from a temporary: its number + 1. */
static uint8_t s_norm_temp[16];

static void vp_src(char *b, size_t n, uint32_t t, int scalar, uint32_t bgra)
{
    static const char sw[] = "xyzw";
    uint32_t swz = (t >> 16) & 0xFF;
    size_t l;
    char r[40];
    vp_reg(r, sizeof r, t);
    if (tok_regtype(t) == 1 && (t & 0x7FF) < 16 && s_norm_temp[t & 0x7FF])
        snprintf(r, sizeof r, "R%u", s_norm_temp[t & 0x7FF] - 1u);
    snprintf(b, n, "%s%s", ((t >> 24) & 0xF) == 1 ? "-" : "", r);
    l = strlen(b);
    /* When reading an input register and the draw's bgra mask has its bit set,
     * OpenGL delivers B,G,R,A as x,y,z,w. Swap x and z textually so the
     * program sees R,G,B,A without requiring an extra temporary (the GeForce4
     * has only 12). */
    if ((tok_regtype(t) == 1) && (bgra & (1u << (t & 0x7FF)))) {
        static const char cmap[] = "zyxw";
        if (scalar)
            snprintf(b + l, n - l, ".%c", cmap[swz & 3]);
        else                                    /* .xyzw too: it becomes .zyxw */
            snprintf(b + l, n - l, ".%c%c%c%c", cmap[swz & 3], cmap[(swz >> 2) & 3],
                     cmap[(swz >> 4) & 3], cmap[(swz >> 6) & 3]);
    } else if (scalar) {
        snprintf(b + l, n - l, ".%c", sw[swz & 3]);
    } else if (swz != 0xE4) {
        snprintf(b + l, n - l, ".%c%c%c%c", sw[swz & 3], sw[(swz >> 2) & 3], sw[(swz >> 4) & 3],
                 sw[(swz >> 6) & 3]);
    }
}

/* !!ARBvp1.0 text for a vs_1_1 token stream; 0 when it holds something
 * this does not know. `bgra`: bit i set means input v[i] arrives with x and
 * z swapped (D3DCOLOR read without GL_EXT/ARB_vertex_array_bgra). `norm`
 * (norm_inputs): inputs that arrive as whole numbers and are scaled here. */
static int vp_text(const uint32_t *tok, uint32_t ntok, uint32_t nconst, char *out, size_t cap,
                   uint32_t bgra, uint32_t scaled, uint32_t norm)
{
    size_t len = 0;
    uint32_t i = 1, temps = 0, k, c_tex = nconst - 1;
    int arl = 0, hold[4] = { -1, -1, -1, -1 };
    char d[48], a[48], b2[48], c3[48];

#define PUT(...) do { int w_ = snprintf(out + len, cap - len, __VA_ARGS__); \
        if (w_ < 0 || (size_t)w_ >= cap - len) return 0; len += (size_t)w_; } while (0)
    for (k = 1; k < ntok; k++)
        if ((tok[k] & 0x80000000u) && tok_regtype(tok[k]) == 0)
            temps |= 1u << (tok[k] & 0xF);
    memset(s_norm_temp, 0, sizeof s_norm_temp);
    if (norm && nconst + (scaled ? 3u : 0u) + 2u > 96)
        return 0;
    for (k = 0; k < 16; k++)
        if (norm & (1u << k)) {
            uint32_t r;
            for (r = 0; r < 12 && (temps & (1u << r)); r++)
                ;
            if (r == 12)
                return 0;
            temps |= 1u << r;
            s_norm_temp[k] = (uint8_t)(r + 1);
        }
    /* a scaled coordinate written by anything but a MOV (which becomes a MUL)
     * waits for the end in a temporary the program leaves free */
    if (scaled) {
        nconst += 3;
        if (nconst > 96)
            return 0;
        for (k = 1; k < 4; k++) {
            uint32_t j, other = 0, r;
            if (!(scaled & (1u << k)))
                continue;
            for (j = 2; j < ntok; j++)
                if ((tok[j] & 0x80000000u) && tok_regtype(tok[j]) == 6 && (tok[j] & 0x7FF) == k
                    && (tok[j - 1] & 0xFFFF) != 1)
                    other = 1;
            if (!other)
                continue;
            for (r = 0; r < 12 && (temps & (1u << r)); r++)
                ;
            if (r == 12)
                return 0;
            temps |= 1u << r;
            hold[k] = (int)r;
        }
    }
    PUT("!!ARBvp1.0\n");
    for (k = 0; k < 12; k++)
        if (temps & (1u << k))
            PUT("TEMP R%u;\n", k);
    PUT("PARAM c[%u] = { program.local[0..%u] };\n", nconst, nconst - 1);
    PUT("PARAM outdef = { 0, 0, 0, 1 };\n");
    for (k = 1; k < ntok; k++)
        if (tok[k] == 1 && k + 1 < ntok && tok_regtype(tok[k + 1]) == 3)
            arl = 1;
    if (arl)
        PUT("ADDRESS A0;\n");
    if (norm)                                   /* a component the array lacks is 0, w 1: w only of four */
        PUT("PARAM norm = { %.10g, %.10g, %.10g, 1 };\n", 1.0 / 32767.0, 1.0 / 32767.0, 1.0 / 32767.0);
    for (k = 0; k < 16; k++)
        if (norm & (1u << k))
            PUT("MUL R%u, vertex.attrib[%u], norm%s;\n", s_norm_temp[k] - 1u, k,
                norm & (0x10000u << k) ? ".x" : "");
    /* outputs the program may not write: oD1 (0, 0, 0, 1), oFog 0 */
    PUT("MOV result.color.secondary, outdef;\nMOV result.fogcoord, outdef.x;\n");
    /* texture coordinates the program leaves unwritten are (0, 0, 0, 1), as
     * the NV2A's outputs start: q is 1 for a projective lookup */
    for (k = 0; k < 4; k++)
        if (hold[k] >= 0)
            PUT("MOV R%d, outdef;\n", hold[k]);
        else
            PUT("MOV result.texcoord[%u], outdef;\n", k);
    while (i < ntok && tok[i] != 0x0000FFFFu) {
        uint32_t op = tok[i] & 0xFFFF, ns;
        const char *name;
        int scalar = 0;
        if (op == 31) {                         /* dcl usage, register */
            i += 3;
            continue;
        }
        switch (op) {
        case 1:  name = "MOV"; ns = 1; break;
        case 2:  name = "ADD"; ns = 2; break;
        case 4:  name = "MAD"; ns = 3; break;
        case 5:  name = "MUL"; ns = 2; break;
        case 6:  name = "RCP"; ns = 1; scalar = 1; break;
        case 7:  name = "RSQ"; ns = 1; scalar = 1; break;
        case 8:  name = "DP3"; ns = 2; break;
        case 9:  name = "DP4"; ns = 2; break;
        case 10: name = "MIN"; ns = 2; break;
        case 11: name = "MAX"; ns = 2; break;
        case 12: name = "SLT"; ns = 2; break;
        case 13: name = "SGE"; ns = 2; break;
        case 16: name = "LIT"; ns = 1; break;
        case 17: name = "DST"; ns = 2; break;
        case 78: name = "EXP"; ns = 1; scalar = 1; break;
        case 79: name = "LOG"; ns = 1; scalar = 1; break;
        default: return 0;
        }
        if (i + 1 + ns >= ntok)
            return 0;
        if (op == 1 && tok_regtype(tok[i + 1]) == 3) {
            name = "ARL";
            scalar = 1;
        }
        vp_dst(d, sizeof d, tok[i + 1]);
        vp_src(a, sizeof a, tok[i + 2], scalar, bgra);
        if (scaled && tok_regtype(tok[i + 1]) == 6 && (k = tok[i + 1] & 0x7FF) < 4
            && (scaled & (1u << k))) {
            if (hold[k] >= 0) {
                uint32_t r = (tok[i + 1] & ~0x700007FFu & ~0x1800u) | (uint32_t)hold[k];
                vp_dst(d, sizeof d, r);         /* the temporary instead */
            } else {
                PUT("MUL %s, %s, c[%u];\n", d, a, c_tex + k);
                i += 2 + ns;
                continue;
            }
        }
        if (ns == 1) {
            PUT("%s %s, %s;\n", name, d, a);
        } else {
            vp_src(b2, sizeof b2, tok[i + 3], 0, bgra);
            if (ns == 2) {
                PUT("%s %s, %s, %s;\n", name, d, a, b2);
            } else {
                vp_src(c3, sizeof c3, tok[i + 4], 0, bgra);
                PUT("%s %s, %s, %s, %s;\n", name, d, a, b2, c3);
            }
        }
        i += 2 + ns;
    }
    for (k = 1; k < 4; k++)
        if (hold[k] >= 0)
            PUT("MUL result.texcoord[%u], R%d, c[%u];\n", k, hold[k], c_tex + k);
    PUT("END\n");
#undef PUT
    return 1;
}

static uint32_t bgra_inputs(const Nv2aGpuDraw *d);
static uint32_t norm_inputs(const Nv2aGpuDraw *d);
static float s_draw_wnear;                  /* wdepth_near() of the draw in hand */

static GlVp *vp_lookup(const Nv2aGpuDraw *d, uint32_t wdepth, uint32_t scaled)
{
    static uint32_t tok[NV2A_VS11_MAX_TOKENS];
    static char text[48 * 1024];
    uint32_t h, i, victim = 0, bgra, shorts;
    int alt, made;
    uint64_t oldest = ~0ull;
    GlVp *e;

    if (s_vp_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_VP");
        s_vp_on = s_vp && !(v && v[0] == '0');
    }
    if (!s_vp_on)
        return NULL;
    {
        static uint32_t gen, start, was;
        if (!d->xf.program_gen || d->xf.program_gen != gen || d->xf.program_start != start)
            was = nv2a_vs11_hash(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start);
        gen = d->xf.program_gen;
        start = d->xf.program_start;
        h = was;
    }
    if (s_alt == 1 && h == (uint32_t)s_alt_vp)
        return NULL;                            /* RECOMP_NV2A_GL_ALT phase 1 */
    if (!h)
        return NULL;
    bgra = bgra_inputs(d);
    shorts = norm_inputs(d);
    alt = h == (uint32_t)s_alt_vp && (s_alt == 2 || s_alt == 3) ? s_alt : 0;
    for (i = 0; i < s_vp_used; i++) {
        if (s_vp_hash[i] != h)
            continue;
        e = &s_vpc[i];
        if ((e->prog || e->failed) && e->start == d->xf.program_start
            && e->bgra == bgra && e->shorts == shorts && e->alt == alt && e->wdepth == wdepth && e->scaled == scaled) {
            e->last_use = ++s_vp_clock;
            return e->failed ? NULL : e;
        }
    }
    if (s_vp_used < VP_CACHE) {
        victim = s_vp_used++;
    } else {
        for (i = 0; i < VP_CACHE; i++)
            if (s_vpc[i].last_use < oldest) {
                oldest = s_vpc[i].last_use;
                victim = i;
            }
    }
    s_vp_hash[victim] = h;
    e = &s_vpc[victim];
    if (e->prog)
        p_glDeleteProgramsARB(1, &e->prog);
    s_ctx.vp = 0;
    s_vp_changes++;
    s_vp_words[victim] = 0;
    memset(e, 0, sizeof *e);
    e->scaled = scaled;
    e->hash = h;
    e->start = d->xf.program_start;
    e->bgra = bgra;
    e->shorts = shorts;
    e->alt = alt;
    e->wdepth = wdepth;
    e->last_use = ++s_vp_clock;
    made = nv2a_vs11_translate_ex(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start, tok,
                                  NV2A_VS11_MAX_TOKENS, &e->info, NV2A_VS11_GL_DEPTH | wdepth);
    if (made) {
        uint32_t used = shorts & (e->info.inputs | e->info.inputs << 16);
        made = vp_text(tok, e->info.ntok, e->info.c_tex + 1, text, sizeof text, bgra, scaled, used);
        e->norm = made ? used : 0;
        if (!made && used)                      /* no room for the scaling: the driver does it */
            made = vp_text(tok, e->info.ntok, e->info.c_tex + 1, text, sizeof text, bgra, scaled, 0);
    }
    if (!made) {
        e->failed = 1;
        if (s_vp_refused++ < 16)
            fprintf(stderr, "  [NV2A-GL] vertex program %08X %s: %s\n", h,
                    scaled ? "cannot scale stages 1-3" : "stays on the CPU",
                    e->info.fail ? e->info.fail : scaled ? "no free temporary" : "token not converted");
        {
            /* RECOMP_NV2A_GL_VP_DUMP=hash: the refused program's slots up to
             * its final one (diagnosis, for an offline disassembly) */
            const char *dv = getenv("RECOMP_NV2A_GL_VP_DUMP");
            char hx[16];
            snprintf(hx, sizeof hx, "%08X", h);
            if (dv && strstr(dv, hx)) {
                uint32_t k;
                for (k = d->xf.program_start; k < NV2A_GPU_PROGRAM_SLOTS; k++) {
                    const uint32_t *w = d->xf.program[k];
                    fprintf(stderr, "  [VP-DUMP] %08X slot %u: %08X %08X %08X %08X\n", h, k,
                            w[0], w[1], w[2], w[3]);
                    if (w[3] & 1)
                        break;
                }
            }
        }
        return NULL;
    }
    if (alt) {
        /* RECOMP_NV2A_GL_ALT phases 2 and 3: outputs overridden at the end */
        char *end = strstr(text, "END");
        const char *add = alt == 2 ? "MOV result.position.z, outdef.x;\nMOV result.position.w, outdef.w;\n"
                                   : "MOV result.color.primary, outdef.w;\n";
        if (end && strlen(text) + strlen(add) < sizeof text) {
            memmove(end + strlen(add), end, strlen(end) + 1);
            memcpy(end, add, strlen(add));
        }
    }
    while (glGetError() != GL_NO_ERROR)
        ;
    p_glGenProgramsARB(1, &e->prog);
    p_glBindProgramARB(GL_VERTEX_PROGRAM_ARB, e->prog);
    p_glProgramStringARB(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(text),
                         text);
    if (glGetError() != GL_NO_ERROR) {
        GLint pos = -1;
        glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &pos);
        if (s_vp_refused++ < 16)
            fprintf(stderr, "  [NV2A-GL] vertex program %08X refused by the driver at %d: %s\n",
                    h, pos, (const char *)glGetString(GL_PROGRAM_ERROR_STRING_ARB));
        p_glDeleteProgramsARB(1, &e->prog);
        e->prog = 0;
        e->failed = 1;
        return NULL;
    }
    if (p_glGetProgramivARB) {
        GLint native = 1;
        p_glGetProgramivARB(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB, &native);
        if (!native)
            fprintf(stderr, "  [NV2A-GL] vertex program %08X (%u instructions, scaled %X) is past the "
                    "card's limits: the driver runs it\n", h, e->info.instructions, scaled);
    }
    {
        /* RECOMP_NV2A_GL_VP_TEXT=1: every program made, as ARB text, with
         * its hash (diagnosis) */
        const char *v = getenv("RECOMP_NV2A_GL_VP_TEXT");
        if (v && v[0] == '1')
            fprintf(stderr, "  [NV2A-GL] vertex program %08X made (inputs %04X):\n%s\n", h,
                    e->info.inputs, text);
    }
    s_vp_made++;
    return e;
}

/* One vertex's element of `at` as a float4 (aligned), as nv2a_gpu_attr_decode
 * gives it. The packed normal is the format nearly every world vertex has and
 * OpenGL does not read: its three divisions are done at once. */
static void pack_one(const Nv2aGpuAttr *at, uint32_t k, float *o)
{
    const uint8_t *p = at->data + (size_t)k * at->stride;
    if (at->type == 6) {
        int32_t v;
        __m128 x, y, z;
        memcpy(&v, p, 4);
        x = _mm_cvt_si2ss(_mm_setzero_ps(), (int32_t)((uint32_t)v << 21) >> 21);
        y = _mm_cvt_si2ss(_mm_setzero_ps(), (int32_t)((uint32_t)v << 10) >> 21);
        z = _mm_cvt_si2ss(_mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f), v >> 22);
        _mm_store_ps(o, _mm_div_ps(_mm_movelh_ps(_mm_unpacklo_ps(x, y),
                                                 _mm_shuffle_ps(z, z, _MM_SHUFFLE(3, 2, 2, 0))),
                                   _mm_set_ps(1.0f, 511.0f, 1023.0f, 1023.0f)));
    } else {
        nv2a_gpu_attr_decode(at->type, at->size, p, o);
    }
}

/* The draw's indices in 32 bits, for what does not take indices16 as they are;
 * NULL: no memory. Written out once a draw. */
static int s_wide_ok;
static const uint32_t *wide_indices(const Nv2aGpuDraw *d)
{
    static uint32_t *list, cap;
    uint32_t k;
    if (!d->indices16)
        return d->indices;
    if (s_wide_ok)
        return list;
    if (d->index_count > cap) {
        uint32_t *l = (uint32_t *)realloc(list, d->index_count * sizeof *l);
        if (!l)
            return NULL;
        list = l;
        cap = d->index_count;
    }
    for (k = 0; k < d->index_count; k++)
        list[k] = d->indices16[k];
    s_wide_ok = 1;
    return list;
}

/* The inputs `mask` reads as float4s, one input's array after another, vertex
 * 0 (d->first) first: `vc` vertices each. Only the vertices of the
 * draw's indices are filled when those are fewer than the range they span. */
static float *pack_inputs(const Nv2aGpuDraw *d, uint32_t mask)
{
    const uint32_t *idx = d->indices;
    const uint16_t *idx16 = d->indices16;
    uint32_t n = d->index_count, f = d->first;
    static float *raw, *buf;
    static size_t cap;
    uint32_t na = 0, i, k, vc = d->vertex_count;
    size_t need;
    float *o;

    for (i = 0; i < 16; i++)
        if (mask & (1u << i))
            na++;
    need = (size_t)vc * na * 4;
    if (!need)
        need = 4;                               /* every input read in place */
    if (need > cap) {
        float *nb = (float *)malloc(need * sizeof(float) + 16);
        if (!nb)
            return NULL;
        free(raw);
        raw = nb;
        buf = (float *)(((uintptr_t)nb + 15) & ~(uintptr_t)15);
        cap = need;
    }
    o = buf;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        uint32_t bytes, in;                     /* `in`: vertices inside the array */
        if (!(mask & (1u << i)))
            continue;
        bytes = nv2a_gpu_attr_bytes(at->type, at->size);
        in = !at->data || at->span < bytes ? 0 : !at->stride ? vc : (at->span - bytes) / at->stride + 1;
        if (n < vc) {
            for (k = 0; k < n; k++) {
                const uint32_t v = (idx16 ? idx16[k] : idx[k]) - f;
                if (v < in)
                    pack_one(at, v, o + 4 * (size_t)v);
                else
                    memcpy(o + 4 * (size_t)v, at->current, 16);
            }
        } else {
            for (k = 0; k < vc && k < in; k++)
                pack_one(at, k, o + 4 * (size_t)k);
            for (; k < vc; k++)
                memcpy(o + 4 * (size_t)k, at->current, 16);
        }
        o += 4 * (size_t)vc;
    }
    return buf;
}

/* The draw's program: the last draw's when no state method (the program and
 * its start among them) changed in between, else a cache lookup (hashing
 * the program's slots). */
static GlVp *vp_get(const Nv2aGpuDraw *d)
{
    static uint32_t gen, pgen, start, last_bgra, last_shorts;
    static GlVp *last;
    static int last_alt = -1;
    static uint32_t last_wd, last_scaled;
    uint32_t wd = s_draw_wnear > 0.0f ? NV2A_VS11_GL_WDEPTH : 0, bgra;

    if (d->xf.program_gen) {                    /* the program itself, and how its inputs are read */
        const uint32_t shorts = norm_inputs(d);
        bgra = bgra_inputs(d);
        if (last_alt == s_alt && d->xf.program_gen == pgen && d->xf.program_start == start
            && bgra == last_bgra && shorts == last_shorts && wd == last_wd && s_scaled == last_scaled)
            return last;
        last_bgra = bgra;
        last_shorts = shorts;
    } else if (d->state_gen && d->state_gen == gen && !pgen && s_alt == last_alt && wd == last_wd
               && s_scaled == last_scaled) {
        return last;
    }
    pgen = d->xf.program_gen;
    start = d->xf.program_start;
    last = vp_lookup(d, wd, s_scaled);
    if (!last && s_scaled)
        last = vp_lookup(d, wd, 0);             /* better unscaled than on the CPU */
    last_scaled = s_scaled;
    last_wd = wd;
    gen = d->state_gen;
    last_alt = s_alt;
    return last;
}

/* The inputs OpenGL can read from the guest's arrays as they are: float,
 * normalised unsigned byte, signed short (normalised or not), D3DCOLOR (B,G,R,A
 * bytes, where the driver reads that order when GL_EXT/ARB_vertex_array_bgra
 * is present; otherwise size 4 GL_UNSIGNED_BYTE gives B,G,R,A as x,y,z,w so
 * the vertex program swaps x and z). Every vertex of the batch inside the
 * array. Packed 11:11:10 goes through pack_inputs; an input with no array is
 * a constant attribute (draw_vp). RECOMP_NV2A_GL_NATIVE_ATTRS=0 decodes
 * everything on the CPU (diagnosis). */
static uint32_t s_native, s_native_bgra, s_native_norm; /* the current draw's, when s_native_ok; */
static int s_native_ok;                 /* those of them bgra_inputs and norm_inputs give */
static uint32_t native_inputs(const Nv2aGpuDraw *d, uint32_t mask)
{
    static int on = -1;
    uint32_t i, r = 0, bgra = 0, norm = 0;

    if (s_native_ok)
        return s_native & mask;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_NATIVE_ATTRS");
        on = !(e && e[0] == '0');
    }
    for (i = 0; i < 16 && on && d->vertex_count; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        if (!at->data || !at->stride || at->size < 1 || at->size > 4
            || !(at->type == 1 || at->type == 2 || at->type == 4 || at->type == 5
                 || (at->type == 0 && at->size == 4)))
            continue;
        if ((uint64_t)(d->vertex_count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size)
            > at->span)
            continue;
        r |= 1u << i;
        if (at->type == 0)
            bgra |= 1u << i;
        else if (at->type == 1)
            norm |= (at->size == 4 ? 0x10001u : 1u) << i;
    }
    s_native = r;
    s_native_bgra = bgra;
    s_native_norm = norm;
    s_native_ok = 1;
    return r & mask;
}

/* Without vertex_array_bgra: the D3DCOLOR attributes read natively, which
 * reach the program as B,G,R,A in x,y,z,w (the program swaps x and z). The
 * mask keys the program; draw_vp checks the draw still agrees with it. */
static uint32_t bgra_inputs(const Nv2aGpuDraw *d)
{
    if (s_attr_bgra)
        return 0;
    native_inputs(d, 0);
    return s_native_bgra;
}

/* Bit i: attribute i is normalised shorts, read in place as whole numbers and
 * scaled by the program; bit 16 + i: all four components of it. The driver of
 * the GeForce3/4 Ti (1.5.3) gives the card shorts only when they are not to be
 * normalised. One array that is makes it write out every vertex of the draw,
 * index for index, though all of them lie in the card's memory: a third of the
 * draws of a race. The card in turn is slow to read an odd number of shorts or
 * ones off a multiple of four bytes, so a buffer holds them laid out anew
 * (vb_odd_shorts). A kept frame there: 58.9 ms by the driver, 55.9 this way,
 * 101 without the new layout. A program with no temporary left to scale in
 * gets floats. RECOMP_NV2A_GL_NORM_SHORTS=1 or 0: always or never (default: on
 * cards without fragment programs). */
static int s_norm_on = -1;
static uint32_t norm_inputs(const Nv2aGpuDraw *d)
{
    if (s_norm_on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_NORM_SHORTS");
        s_norm_on = e && *e ? *e != '0'
                    : !has_ext((const char *)glGetString(GL_EXTENSIONS), "GL_ARB_fragment_program");
        fprintf(stderr, "  [NV2A-GL] normalised shorts scaled by the %s (RECOMP_NV2A_GL_NORM_SHORTS)\n",
                s_norm_on ? "vertex program" : "driver");
    }
    if (!s_norm_on)
        return 0;
    native_inputs(d, 0);
    return s_native_norm;
}

/* ---- vertices in the card's memory ----------------------------------------
 *
 * A title's meshes do not change, yet every draw handed the driver pointers
 * into guest memory, and it copied (and the packed normals were decoded) all
 * of a draw's vertices each time: on an old PC that was most of a draw's
 * time. A draw seen twice with the same arrays gets a buffer: the guest's
 * bytes as they are, one block per interleaved array, then the inputs OpenGL
 * cannot read, decoded. It is filled again only when guest_dirty says the
 * title wrote its pages; one written over and over stays out of it.
 * RECOMP_NV2A_GL_VBO=0: off. RECOMP_NV2A_GL_VBO_MB: how much at most (32; 16 on a card
 * of 64 MB, which also holds the targets and the textures). */
typedef struct {
    uint32_t hash;                      /* of the key: */
    uint32_t inputs, native, count;     /* the inputs read, those read in place, vertices, */
    uint32_t epoch, frame, filled, rewrites, rest_until;
    GLuint   buf;                       /* 0: seen, not kept (yet) */
    uint32_t nrange;                    /* guest memory behind it (lo, len, sig) */
    uint32_t bytes;
    const uint8_t *data[16];            /* each input's array, */
    uint32_t fmt[16];                   /* its format and stride */
    uint32_t at[16];                    /* where each input's array starts */
    uint32_t stride, even;              /* not 0: read in place, but laid out anew; of these shorts one more */
    const uint8_t *lo[16];
    uint32_t len[16];
    uint64_t sig[16];
} GlVb;
#define VB_CACHE 8192                   /* a power of two */
#define VB_PROBE 8
static GlVb *s_vbs;
static const GlVb *s_draw_vb;           /* the last draw's, NULL: from memory */
static int s_vb_room_fast = -1;

static void vbo_bind(GLuint b)
{
    if (s_ctx.vbo != b)
        p_glBindBufferARB(GL_ARRAY_BUFFER_ARB, b);
    s_ctx.vbo = b;
}

static void vb_drop(GlVb *e)
{
    if (!e->buf)
        return;
    if (s_ctx.vbo == e->buf)
        vbo_bind(0);
    p_glDeleteBuffersARB(1, &e->buf);
    memset(s_ctx.ptr, 0, sizeof s_ctx.ptr);     /* its name may come back */
    e->buf = 0;
    s_vb_total -= e->bytes;
}

/* Room for `need` more bytes: buffers not used for a while go, round the
 * table; 0 when everything in it is in use. */
static uint32_t s_vb_limit;
static int s_vb_skip;                   /* this draw's vertices are not to be kept (the lean path) */
static int vb_room(uint32_t need)
{
    static uint32_t hand, exhausted_frame;
    static int exhausted;
    uint32_t n;
    if (s_vb_room_fast < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_VBO_ROOM_CACHE");
        s_vb_room_fast = !(e && *e == '0');
    }
    if (!s_vb_limit) {
        const char *e = getenv("RECOMP_NV2A_GL_VBO_MB");
        s_vb_limit = (e && atoi(e) > 0 ? (uint32_t)atoi(e) : vidmem_small() ? 16u : 32u) << 20;
    }
    if (s_vb_room_fast && exhausted && exhausted_frame == s_frame_no
        && s_vb_total + need > s_vb_limit)
        return 0;
    for (n = 0; s_vbs && s_vb_total + need > s_vb_limit && n < VB_CACHE; n++) {
        GlVb *e = &s_vbs[hand++ & (VB_CACHE - 1)];
        if (e->buf && s_frame_no - e->frame > 2)
            vb_drop(e);
    }
    if (n == VB_CACHE && s_vb_total + need > s_vb_limit) {
        /* The complete pass removed every eligible buffer. New buffers
         * are used in this frame, so none can age into eligibility here. */
        exhausted = 1;
        exhausted_frame = s_frame_no;
    }
    return s_vb_total + need <= s_vb_limit;
}

/* Shorts the card is slow to read as the title has them: an odd number of
 * them, or not on a multiple of four bytes. */
static int vb_odd_shorts(const Nv2aGpuDraw *d, uint32_t native)
{
    uint32_t i;
    if (!s_norm_on)
        return 0;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        if ((native & (1u << i)) && (at->type == 1 || at->type == 5)
            && ((at->size & 1) || ((uintptr_t)at->data & 3) || (at->stride & 3)))
            return 1;
    }
    return 0;
}

static int vb_fill(GlVb *e, const Nv2aGpuDraw *d)
{
    static uint8_t *tmp;
    static uint32_t cap;
    uint32_t i, k, g, total = 0, base[16];

    e->stride = e->even = 0;
    if (vb_odd_shorts(d, e->native))
        for (i = 0; i < 16; i++) {
            const Nv2aGpuAttr *at = &d->attr[i];
            if (!(e->native & (1u << i)))
                continue;
            e->at[i] = e->stride;
            e->stride += (nv2a_gpu_attr_bytes(at->type, at->size) + 3u) & ~3u;
            if ((at->type == 1 || at->type == 5) && (at->size & 1))
                e->even |= 1u << i;
        }

    /* the blocks of guest memory: arrays of one stride, less than it apart */
    e->nrange = 0;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        if (!(e->inputs & (1u << i)))
            continue;
        for (g = 0; g < e->nrange; g++) {
            const uint8_t *hi = e->lo[g] + e->len[g];
            if (at->data < e->lo[g] + at->stride && e->lo[g] < at->data + at->stride) {
                if (at->data + at->span > hi) hi = at->data + at->span;
                if (at->data < e->lo[g]) e->lo[g] = at->data;
                e->len[g] = (uint32_t)(hi - e->lo[g]);
                break;
            }
        }
        if (g == e->nrange) {
            e->lo[g] = at->data;
            e->len[g] = at->span;
            e->nrange++;
        }
    }
    for (g = 0; g < e->nrange; g++) {
        uint32_t used = 0;
        for (i = 0; i < 16; i++)
            if ((e->native & (1u << i)) && d->attr[i].data >= e->lo[g]
                && d->attr[i].data < e->lo[g] + e->len[g])
                used = 1;
        base[g] = total;
        if (used && !e->stride)
            total += (e->len[g] + 15u) & ~15u;
        else
            base[g] = ~0u;                      /* only decoded inputs: the bytes stay out */
    }
    total += (e->stride * e->count + 15u) & ~15u;
    for (i = 0; i < 16; i++) {
        if (!(e->inputs & (1u << i)) || (e->stride && (e->native & (1u << i))))
            continue;
        if (e->native & (1u << i)) {
            for (g = 0; base[g] == ~0u || d->attr[i].data < e->lo[g]
                        || d->attr[i].data + d->attr[i].span > e->lo[g] + e->len[g]; g++)
                ;
            e->at[i] = base[g] + (uint32_t)(d->attr[i].data - e->lo[g]);
        } else {
            e->at[i] = total;
            total += 16u * e->count;
        }
    }
    if (total > (4u << 20))
        return 0;
    if (e->buf && e->bytes != total)
        vb_drop(e);
    if (!e->buf && !vb_room(total))
        return 0;
    if (total > cap) {
        uint8_t *n = (uint8_t *)_aligned_realloc(tmp, total, 16);
        if (!n)
            return 0;
        tmp = n;
        cap = total;
    }
    e->epoch = guest_dirty_epoch();
    for (g = 0; g < e->nrange; g++)             /* watched before they are read */
        if (!guest_dirty_watch(e->lo[g], e->len[g], &e->sig[g]))
            return 0;
    for (g = 0; g < e->nrange; g++)
        if (base[g] != ~0u)
            memcpy(tmp + base[g], e->lo[g], e->len[g]);
    for (i = 0; e->stride && i < 16; i++)
        if (e->native & (1u << i)) {
            const Nv2aGpuAttr *at = &d->attr[i];
            const uint32_t bytes = nv2a_gpu_attr_bytes(at->type, at->size);
            for (k = 0; k < e->count; k++) {
                uint8_t *to = tmp + e->at[i] + e->stride * k;
                memcpy(to, at->data + (size_t)at->stride * k, bytes);
                if (e->even & (1u << i)) {      /* the one more: y 0, w 1 */
                    const int16_t more = at->size == 3;
                    memcpy(to + bytes, &more, 2);
                }
            }
        }
    for (i = 0; i < 16; i++)
        if ((e->inputs & ~e->native) & (1u << i))
            for (k = 0; k < e->count; k++)
                pack_one(&d->attr[i], k, (float *)(tmp + e->at[i] + 16u * k));
    if (!e->buf) {
        p_glGenBuffersARB(1, &e->buf);
        s_vb_total += total;
        e->bytes = total;
    }
    vbo_bind(e->buf);
    gl_error_clear("a vertex buffer");
    p_glBufferDataARB(GL_ARRAY_BUFFER_ARB, (ptrdiff_t)total, tmp, GL_STATIC_DRAW_ARB);
    if (gl_refused("vertex buffer", (uint32_t)(e->lo[0] - (const uint8_t *)xbox_GetMemoryOffset()), e->count, 1,
                   total)) {
        /* drawn from memory, and no more than fits from now on */
        vb_drop(e);
        s_vb_limit = s_vb_total > (8u << 20) ? s_vb_total - (s_vb_total >> 3) : 4u << 20;
        return 0;
    }
    s_vb_uploads++;
    s_geom_bytes += total;
    e->filled = s_frame_no;
    return 1;
}

/* The buffer holding the draw's inputs, bound; NULL: draw from memory. */
static const GlVb *vb_get(const Nv2aGpuDraw *d, uint32_t inputs, uint32_t native)
{
    const uint8_t *data[16] = { 0 };
    uint32_t fmt[16] = { 0 }, h = 2166136261u, i, g, ep;
    GlVb *e = NULL, *victim = NULL;

    if (!s_vbo || !inputs)
        return NULL;
    if (!s_vbs)
        s_vbs = (GlVb *)calloc(VB_CACHE, sizeof *s_vbs);
    if (!s_vbs)
        return NULL;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        if (!(inputs & (1u << i)))
            continue;
        if (!at->guest_va || !at->stride
            || (uint64_t)(d->vertex_count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size) > at->span)
            return NULL;                        /* inline data, or past its array */
        data[i] = at->data;
        fmt[i] = at->type | at->size << 4 | at->stride << 8;
        h = (h ^ (uint32_t)(uintptr_t)at->data) * 16777619u;
        h = (h ^ fmt[i]) * 16777619u;
    }
    h = (h ^ d->vertex_count) * 16777619u;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    for (i = 0; i < VB_PROBE; i++) {
        GlVb *c = &s_vbs[(h + i) & (VB_CACHE - 1)];
        if (c->hash == h && c->count == d->vertex_count && c->inputs == inputs && c->native == native
            && !memcmp((const void *)c->data, (const void *)data, sizeof data) && !memcmp(c->fmt, fmt, sizeof fmt)) {
            e = c;
            break;
        }
        if (!victim || (victim->count && (!c->count || c->frame < victim->frame)))
            victim = c;
    }
    if (!e) {                                   /* once is no reason to keep it */
        if (victim->count && victim->frame == s_frame_no)
            return NULL;
        vb_drop(victim);
        memset(victim, 0, sizeof *victim);
        victim->hash = h;
        memcpy((void *)victim->data, (const void *)data, sizeof data);
        memcpy(victim->fmt, fmt, sizeof fmt);
        victim->inputs = inputs;
        victim->native = native;
        victim->count = d->vertex_count;
        victim->frame = s_frame_no;
        return NULL;
    }
    if (e->rest_until > s_frame_no) {
        e->frame = s_frame_no;
        return NULL;
    }
    ep = guest_dirty_epoch();
    if (e->buf && e->epoch != ep) {
        for (g = 0; g < e->nrange; g++)
            if (guest_dirty_changed(e->lo[g], e->len[g], e->sig[g]))
                break;
        if (g == e->nrange) {
            e->epoch = ep;
        } else {
            /* written: filled again, unless that is all it ever is */
            e->rewrites = s_frame_no - e->filled < 8 ? e->rewrites + 1 : 0;
            if (e->rewrites > 2) {
                e->rewrites = 0;
                e->rest_until = s_frame_no + 600;
                vb_drop(e);
                return NULL;
            }
            if (!vb_fill(e, d)) {
                vb_drop(e);
                e->rest_until = s_frame_no + 600;
                return NULL;
            }
        }
    } else if (!e->buf && !vb_fill(e, d)) {
        e->rest_until = s_frame_no + 60;
        return NULL;
    }
    e->frame = s_frame_no;
    s_vb_hits++;
    vbo_bind(e->buf);
    return e;
}

/* The batch's indices from 0 (= d->first), in 16 bits where they fit: the only
 * kind a GeForce4 draws itself. `mode` is OpenGL's primitive; 0 for points
 * and lines, which no back end draws. */
static uint32_t index_layout(const Nv2aGpuDraw *d, GLenum *type, GLenum *mode)
{
    uint32_t c = d->index_count;

    *type = d->vertex_count <= 65536 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
    switch (d->primitive) {
    case 5:  *mode = GL_TRIANGLES; c -= c % 3; s_tris += c / 3; break;
    case 6:  *mode = GL_TRIANGLE_STRIP; s_tris += c > 2 ? c - 2 : 0; break;
    case 7: case 10: *mode = GL_TRIANGLE_FAN; s_tris += c > 2 ? c - 2 : 0; break;
    case 8:  *mode = GL_QUADS; c -= c % 4; s_tris += c / 2; break;
    case 9:  *mode = GL_QUAD_STRIP; c -= c & 1; s_tris += c > 2 ? c - 2 : 0; break;
    default: return 0;
    }
    return c >= 3 ? c : 0;
}

/* Needed only for client indices or a newly uploaded element buffer. */
static const void *rebase_indices(const Nv2aGpuDraw *d, uint32_t c, GLenum type)
{
    static uint16_t *i16;
    static uint32_t *i32;
    static uint32_t cap;
    uint32_t f = d->first, k;

    if (d->indices16 && !f)
        return d->indices16;            /* (no index over 65535: the type is short) */
    if (c > cap) {
        uint16_t *a = (uint16_t *)realloc(i16, c * sizeof *i16);
        uint32_t *b = (uint32_t *)realloc(i32, c * sizeof *i32);
        if (a) i16 = a;
        if (b) i32 = b;
        if (!a || !b)
            return NULL;
        cap = c;
    }
    if (d->indices16) {
        nv2a_index_lower16(d->indices16, c, f, i16);
        return i16;
    }
    if (type == GL_UNSIGNED_SHORT) {
        nv2a_index_pack16(d->indices, c, f, i16);
        return i16;
    }
    for (k = 0; k < c; k++)
        i32[k] = d->indices[k] - f;
    return i32;
}

/* The arrays as the lean path (below) last set them: attribute i's format and
 * offset, 0 when something else set it since. */
static struct {
    GLuint   buf;                       /* 0: s_inl */
    uint32_t stride, key[16], stamp;    /* stamp: the GlLayout all of it is of, 0 mixed */
} s_arr;
static int s_lean = -1;                 /* draws from shared buffers */
static void queue_flush(void);

/* A local of the bound vertex program, sent when it is not what it holds. */
static void vp_local(GlVp *vp, uint32_t i, const float *v)
{
    if (i < 128) {
        if ((vp->have[i >> 5] & (1u << (i & 31))) && !memcmp(vp->loc[i], v, 16))
            return;
        vp->have[i >> 5] |= 1u << (i & 31);
        memcpy(vp->loc[i], v, 16);
    }
    p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, i, v);
}

/* Attribute i's array, in the buffer bound (or the caller's memory). */
static void array_at(uint32_t i, GLint size, GLenum type, int norm, GLsizei stride, const void *p)
{
    if (s_ctx.ptr[i].ok && s_ctx.ptr[i].p == p && s_ctx.ptr[i].vbo == s_ctx.vbo
        && s_ctx.ptr[i].size == size && s_ctx.ptr[i].type == type && s_ctx.ptr[i].norm == norm
        && s_ctx.ptr[i].stride == stride)
        return;
    p_glVertexAttribPointerARB(i, size, type, norm ? GL_TRUE : GL_FALSE, stride, p);
    s_ctx.ptr[i].p = p;
    s_ctx.ptr[i].vbo = s_ctx.vbo;
    s_ctx.ptr[i].size = size;
    s_ctx.ptr[i].type = type;
    s_ctx.ptr[i].norm = norm;
    s_ctx.ptr[i].stride = stride;
    s_ctx.ptr[i].ok = 1;
    s_arr.key[i] = s_arr.stamp = 0;
}

/* Whether two pieces of memory of whole 32-bit words are the same, inline: a
 * call of memcmp takes some seven instructions a word on 32-bit Windows. */
static int same_words(const void *a, const void *b, size_t bytes)
{
    const float *p = (const float *)a, *q = (const float *)b;
    union { __m128 v; uint32_t u[4]; } any;
    size_t k;
    any.v = _mm_setzero_ps();
    for (k = bytes >> 4; k; k--, p += 4, q += 4)
        any.v = _mm_or_ps(any.v, _mm_xor_ps(_mm_loadu_ps(p), _mm_loadu_ps(q)));
    for (k = bytes >> 2 & 3; k; k--)
        any.u[0] |= *(const uint32_t *)p++ ^ *(const uint32_t *)q++;
    return !(any.u[0] | any.u[1] | any.u[2] | any.u[3]);
}

/* Which vertex attribute arrays are on. */
static void arrays_set(uint32_t want)
{
    uint32_t diff = s_ctx.arrays ^ want, i;
    for (i = 0; diff; i++, diff >>= 1)
        if (diff & 1) {
            if (want & (1u << i))
                p_glEnableVertexAttribArrayARB(i);
            else
                p_glDisableVertexAttribArrayARB(i);
        }
    s_ctx.arrays = want;
}

/* Index buffers on the card for batches whose vertices are in one there: the
 * same model is drawn with the same indices frame after frame, and indices in
 * the caller's memory are copied by the driver at every draw. Keyed by their
 * rebased contents; made the second time a key is seen. Off on cards without
 * fragment programs (GeForce3/4 Ti): measured on a GeForce4 Ti with driver
 * 1.5.3, kept race frames took 58.9 ms from the caller's memory and 59.6 ms
 * with the buffers: finding one needs the whole list compared, and the draw
 * itself is no cheaper there. RECOMP_NV2A_GL_IBO=0 or 1 sets it.
 * RECOMP_NV2A_GL_IBO_RAW_CACHE=0 disables the
 * memo of the original indices, retaining the rebased lookup. */
#define IB_CACHE 4096u
#define IB_RAW_CACHE (IB_CACHE * 4u)
typedef struct {
    uint32_t hash, hash2, n, bytes, frame;
    GLenum type;
    GLuint buf;
    uint32_t *raw;
    uint32_t raw_hash, raw_first;
} GlIb;
static GlIb *s_ibs;
static GlIb *s_ib_raw[IB_RAW_CACHE];
static uint32_t s_ib_total, s_ib_hits, s_ib_made, s_ib_raw_hits, s_ib_binds;
static int s_ibo = -1, s_ibo_raw, s_ib_lazy;
static uint32_t s_array_draws, s_array_vbo_draws;
static int s_array_fast = -1, s_array_vbo_fast;

/* The vertex pointers already start at d->first. A contiguous index list
 * therefore names exactly the vertices glDrawArrays would submit. */
static int sequential_indices(const Nv2aGpuDraw *d, uint32_t n, int buffered)
{
    uint32_t i;
    if (s_array_fast < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_DRAW_ARRAYS");
        s_array_fast = !(e && *e == '0');
        e = getenv("RECOMP_NV2A_GL_VBO_DRAW_ARRAYS");
        s_array_vbo_fast = !(e && *e == '0');
    }
    if (!s_array_fast || (buffered && !s_array_vbo_fast) || n != d->vertex_count)
        return 0;
    if (d->indices16) {
        const uint16_t *in = d->indices16;
        if (in[0] != d->first || in[n - 1] != d->first + n - 1)
            return 0;
        for (i = 0; i < n; i++)
            if (in[i] != d->first + i)
                return 0;
        return 1;
    }
    if (d->indices[0] != d->first || d->indices[n - 1] != d->first + n - 1)
        return 0;
    for (i = 0; i < n; i++)
        if (d->indices[i] != d->first + i)
            return 0;
    return 1;
}
static GLuint s_ib_bound;                /* element binding in the targets' context */

static void ibo_bind(GLuint buf)
{
    if (s_ib_bound != buf) {
        p_glBindBufferARB(GL_ELEMENT_ARRAY_BUFFER_ARB, buf);
        s_ib_bound = buf;
        s_ib_binds++;
    }
}

static void ib_init(void)
{
    if (s_ibo < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_IBO");
        s_ibo = v && *v ? *v != '0'
                : has_ext((const char *)glGetString(GL_EXTENSIONS), "GL_ARB_fragment_program");
        fprintf(stderr, "  [NV2A-GL] index buffers: %s (RECOMP_NV2A_GL_IBO)\n", s_ibo ? "on" : "off");
        v = getenv("RECOMP_NV2A_GL_IBO_RAW_CACHE");
        s_ibo_raw = !(v && *v == '0');
        v = getenv("RECOMP_NV2A_GL_IBO_BIND_CACHE");
        s_ib_lazy = !(v && *v == '0');
    }
}

/* A few positions choose the memo slot; the full index array is compared
 * before it can hit. The lowest index and type also determine rebasing. */
static uint32_t ib_raw_hash(const Nv2aGpuDraw *d, const uint32_t *w, uint32_t n, GLenum type)
{
    uint32_t h = (2166136261u ^ n ^ type ^ d->first) * 16777619u;
    uint32_t step = n >> 3, k;
    for (k = 0; k < 8; k++)
        h = (h ^ w[k * step]) * 16777619u;
    h = (h ^ w[n - 1]) * 16777619u;
    return h ^ (h >> 16);
}

/* A confirmed hit needs neither rebasing nor hashing every index. */
static int ib_raw_get(const Nv2aGpuDraw *d, uint32_t n, GLenum type)
{
    const uint32_t *w;
    uint32_t h;
    GlIb *e;
    ib_init();
    if (!s_ibo || !s_ibo_raw || n < 32 || (w = wide_indices(d)) == NULL)
        return 0;
    h = ib_raw_hash(d, w, n, type);
    e = s_ib_raw[h & (IB_RAW_CACHE - 1)];
    if (!e || !e->buf || !e->raw || e->raw_hash != h || e->raw_first != d->first
        || e->n != n || e->type != type
        || memcmp(e->raw, w, (size_t)n * sizeof *e->raw))
        return 0;
    e->frame = s_frame_no;
    ibo_bind(e->buf);
    s_ib_hits++;
    s_ib_raw_hits++;
    return 1;
}

/* Only resident index buffers own copies: at most twice the GPU allocation
 * (16 MB) on the host. A collision only displaces a memo slot. */
static void ib_raw_remember(GlIb *e, const Nv2aGpuDraw *d)
{
    const uint32_t *w = wide_indices(d);
    size_t bytes = (size_t)e->n * sizeof *e->raw;
    if (!s_ibo_raw || e->raw || !w)
        return;
    e->raw = (uint32_t *)malloc(bytes);
    if (!e->raw)
        return;
    memcpy(e->raw, w, bytes);
    e->raw_first = d->first;
    e->raw_hash = ib_raw_hash(d, w, e->n, e->type);
    s_ib_raw[e->raw_hash & (IB_RAW_CACHE - 1)] = e;
}

/* Two independent 32-bit hashes of the indices: a mix-up would draw the
 * wrong triangles, so both must match. */
static uint32_t ib_hash(const void *idx, uint32_t n, GLenum type, uint32_t *h2)
{
    const uint32_t *w = (const uint32_t *)idx;
    uint32_t words = (n * (type == GL_UNSIGNED_SHORT ? 2u : 4u)) >> 2, h = 2166136261u ^ n, g = n, k;
    for (k = 0; k < words; k++) {
        h = (h ^ w[k]) * 16777619u;
        g = ((g << 5) | (g >> 27)) + w[k] * 2654435761u;
    }
    if (type == GL_UNSIGNED_SHORT && (n & 1)) {
        h = (h ^ ((const uint16_t *)idx)[n - 1]) * 16777619u;
        g = ((g << 5) | (g >> 27)) + ((const uint16_t *)idx)[n - 1] * 2654435761u;
    }
    *h2 = g ^ (g >> 13);
    return h ^ (h >> 15);
}

/* The index pointer for glDrawElements: an offset into a bound element
 * buffer, or `idx` itself with none bound. */
static const void *ib_get(const Nv2aGpuDraw *d, const void *idx, uint32_t n, GLenum type)
{
    uint32_t h, h2, bytes, i;
    GlIb *e = NULL, *victim = NULL;

    ib_init();
    if (!s_ibo || !s_vbo || n < 32)
        return idx;
    if (!s_ibs && (s_ibs = (GlIb *)calloc(IB_CACHE, sizeof *s_ibs)) == NULL)
        return idx;
    bytes = n * (type == GL_UNSIGNED_SHORT ? 2u : 4u);
    h = ib_hash(idx, n, type, &h2);
    for (i = 0; i < 8; i++) {
        GlIb *c = &s_ibs[(h + i) & (IB_CACHE - 1)];
        if (c->hash == h && c->hash2 == h2 && c->n == n && c->type == type) {
            e = c;
            break;
        }
        if (!victim || c->frame < victim->frame)
            victim = c;
    }
    if (!e) {                                   /* seen once: remembered, not made */
        if (victim->buf) {
            if (s_ib_bound == victim->buf)
                ibo_bind(0);
            p_glDeleteBuffersARB(1, &victim->buf);
            s_ib_total -= victim->bytes;
        }
        if (victim->raw) {
            uint32_t slot = victim->raw_hash & (IB_RAW_CACHE - 1);
            if (s_ib_raw[slot] == victim)
                s_ib_raw[slot] = NULL;
            free(victim->raw);
        }
        memset(victim, 0, sizeof *victim);
        victim->hash = h;
        victim->hash2 = h2;
        victim->n = n;
        victim->type = type;
        victim->frame = s_frame_no;
        return idx;
    }
    e->frame = s_frame_no;
    if (!e->buf) {
        if (s_ib_total + bytes > (8u << 20))
            return idx;
        p_glGenBuffersARB(1, &e->buf);
        ibo_bind(e->buf);
        gl_error_clear("an index buffer");
        p_glBufferDataARB(GL_ELEMENT_ARRAY_BUFFER_ARB, (ptrdiff_t)bytes, idx, GL_STATIC_DRAW_ARB);
        if (glGetError() != GL_NO_ERROR) {
            ibo_bind(0);
            p_glDeleteBuffersARB(1, &e->buf);
            e->buf = 0;
            s_ibo = 0;                          /* the driver will not: never again */
            return idx;
        }
        e->bytes = bytes;
        s_ib_total += bytes;
        s_ib_made++;
        ib_raw_remember(e, d);
        return (const void *)0;
    }
    ibo_bind(e->buf);
    s_ib_hits++;
    return (const void *)0;
}

/* Draw `d` through its vertex program; 0 when it must take the CPU path. */
static int draw_vp(const Nv2aGpuDraw *d, const Nv2aGpuSurface *s, const GlTarget *t, float su,
                   float sv)
{
    GlVp *vp;
    const void *idx = NULL, *ip;
    const GlVb *vb;
    GLenum itype = 0, mode = 0;
    uint32_t n, i, k, native, konst, arrays = 0;
    float *v = NULL, sx, sy, zmax;
    GLfloat cv[4];

    s_draw_vb = NULL;
    if (d->xf.mode != NV2A_GPU_XF_PROGRAM || !d->xf.program || (vp = vp_get(d)) == NULL)
        return 0;
    n = index_layout(d, &itype, &mode);
    if (!n)
        return 1;                               /* nothing drawn either way */
    native = native_inputs(d, vp->info.inputs);
    native &= ~(vp->shorts & ~vp->norm);        /* shorts it has no room to scale: decoded, not the driver's */
    if (bgra_inputs(d) != vp->bgra || norm_inputs(d) != vp->shorts)
        return 0;                               /* read differently: CPU path */
    for (i = 0, konst = 0; i < 16; i++)
        if ((vp->info.inputs & (1u << i)) && !d->attr[i].data)
            konst |= 1u << i;
    vb = s_vb_skip ? NULL : vb_get(d, vp->info.inputs & ~konst, native);
    s_draw_vb = vb;
    if (!vb) {
        if (s_vbo)
            vbo_bind(0);
        s_vb_clients++;
        v = pack_inputs(d, vp->info.inputs & ~native & ~konst);
        if (!v)
            return 0;
    }
    part_done(PART_VERTICES);
    sx = s->aa_sx ? (float)s->aa_sx : 1.0f;
    sy = s->aa_sy ? (float)s->aa_sy : 1.0f;
    zmax = s->zeta_format == 1 ? 65535.0f : s->zeta_format == 2 ? 16777215.0f : 1.0f;
    if (!s_ctx.vp_on)
        glEnable(GL_VERTEX_PROGRAM_ARB);
    s_ctx.vp_on = 1;
    if (s_ctx.vp != vp->prog)
        p_glBindProgramARB(GL_VERTEX_PROGRAM_ARB, vp->prog);
    s_ctx.vp = vp->prog;
    if (!d->xf.constants_gen_ok || !vp->const_gen || vp->const_gen != d->xf.constants_gen + 1u)
        for (i = 0; i < vp->info.cmap_n; i++)
            vp_local(vp, i, d->xf.constants[vp->info.cmap[i]]);
    vp->const_gen = d->xf.constants_gen_ok ? d->xf.constants_gen + 1u : 0;
    vp->conv = 0;                               /* set below, not from s_conv */
    /* screen to clip for this pbuffer (row 0 at the bottom), the depth clamp
     * flag, OpenGL's z; then the scale of oT0 for the bound texture */
    cv[0] = 2.0f * sx / (float)t->pw;
    cv[1] = 2.0f * sy / (float)t->ph;
    cv[2] = 1.0f / zmax;
    cv[3] = (d->state && d->state->depth_clip == 0) ? 1.0f : 0.0f;
    if (vp->wdepth) {
        cv[2] = -2.0f * s_draw_wnear;
        cv[3] = d->state->poly_offset_fill ? 2.0f * s_draw_wnear * d->state->poly_offset_units : 0.0f;
    }
    vp_local(vp, vp->info.c_conv, cv);
    cv[0] = -1.0f; cv[1] = -1.0f; cv[2] = vp->wdepth ? s_draw_wnear : 2.0f; cv[3] = 0.0f;
    vp_local(vp, vp->info.c_conv + 1, cv);
    cv[0] = su; cv[1] = sv; cv[2] = 1.0f; cv[3] = 1.0f;
    vp_local(vp, vp->info.c_tex, cv);
    for (i = 1; i < 4; i++)
        if (vp->scaled & (1u << i)) {
            cv[0] = s_stage_scale[i][0];
            cv[1] = s_stage_scale[i][1];
            vp_local(vp, vp->info.c_tex + i, cv);
        }
    for (i = 0, k = 0; i < 16; i++)
        if (vp->info.inputs & (1u << i)) {
            const Nv2aGpuAttr *at = &d->attr[i];
            GLenum ty;
            if (native & (1u << i)) {
                /* the guest's own bytes; GL fills missing components with
                 * (0, 0, 0, 1) as the NV2A does */
                ty = at->type == 2 ? GL_FLOAT
                     : at->type == 4 || at->type == 0 ? GL_UNSIGNED_BYTE : GL_SHORT;
                array_at(i, at->type == 0 && s_attr_bgra ? GL_BGRA
                            : (GLint)at->size + (vb && (vb->even & (1u << i))), ty,
                         at->type == 0 || at->type == 4 || (at->type == 1 && !(vp->norm & (1u << i))),
                         (GLsizei)(vb && vb->stride ? vb->stride : at->stride),
                         vb ? (const uint8_t *)0 + vb->at[i] : at->data);
                arrays |= 1u << i;
            } else if (konst & (1u << i)) {
                p_glVertexAttrib4fvARB(i, at->current);  /* every vertex reads it */
            } else {
                array_at(i, 4, GL_FLOAT, 0, 16,
                         vb ? (const void *)((const uint8_t *)0 + vb->at[i])
                            : (const void *)(v + 4 * (size_t)d->vertex_count * k));
                arrays |= 1u << i;
                k++;
            }
        }
    arrays_set(arrays);
    if (s_nvemu)
        nvemu_begin();
    part_done(PART_PROGRAM);
    {
        int direct = sequential_indices(d, n, vb != NULL);
        if (direct) {
            ip = NULL;
            s_array_draws++;
            if (vb)
                s_array_vbo_draws++;
        } else if (vb && ib_raw_get(d, n, itype)) {
            ip = NULL;
        } else {
            idx = rebase_indices(d, n, itype);
            if (!idx)
                return 1;
            ip = vb ? ib_get(d, idx, n, itype) : idx;
        }
        if (ip)                               /* client indices need no element buffer */
            ibo_bind(0);
        GLC_BEGIN_DRAW();
        if (s_perf_phase == 1)
            scissor_on(0, 0, 1, 1);
        if (s_perf_phase != 2) {
            if (direct)
                glDrawArrays(mode, 0, (GLsizei)n);
            else if (p_glDrawRangeElements)
                p_glDrawRangeElements(mode, 0, d->vertex_count - 1, (GLsizei)n, itype, ip);
            else
                glDrawElements(mode, (GLsizei)n, itype, ip);
        }
        GLC_END_DRAW();
        if (!s_ib_lazy && !direct && !ip)      /* reference: unbind after every buffered draw */
            ibo_bind(0);
    }
    part_done(PART_DRIVER);
    s_vp_draws++;
    return 1;
}

static GlVp *vp_get(const Nv2aGpuDraw *d);

/* ---- draws from shared buffers --------------------------------------------
 *
 * A buffer for each mesh and one for each index list had every draw bind both
 * and name every attribute's array again, which on an old driver costs more
 * than the draw. Here the guest's vertex arrays share large buffers, one
 * vertex size to a buffer, each from its lowest to its highest vertex drawn;
 * a draw's indices are moved to where its array lies, so the arrays'
 * pointers stay as they are from one draw to the next. A packed normal, which
 * OpenGL does not read, lies decoded behind each vertex. The index lists
 * share buffers too. Draws between which nothing in OpenGL's state changes
 * wait in a queue and go to the driver in one glMultiDrawElements, in their
 * order: whoever is about to change something sends the queue first
 * (queue_flush). A draw whose registers are the last one's on the same surface
 * skips the target, the render state, the textures and the combiners.
 * What does not fit (several arrays of different strides, an array the title
 * writes all the time) is drawn from memory as before.
 * Off on cards without fragment programs, where it is slower (lean_on).
 * RECOMP_NV2A_GL_LEAN=0: none of this (comparison), as with any of the
 * diagnosis switches that follow draws one by one. RECOMP_NV2A_GL_MULTI=0:
 * the queue's draws go one call each. */
#define POOL_CHUNKS 48
#define POOL_GAPS 96
typedef struct { uint32_t at, n, frame; } PoolGap;
typedef struct {
    GLuint   buf;                       /* 0: unused */
    uint32_t unit;                      /* bytes of an element: a vertex, or an index */
    uint32_t cap, top, live;            /* elements it holds; the first never used; in use */
    uint32_t ngap;
    PoolGap  gap[POOL_GAPS];            /* freed below top, and when */
} PoolChunk;
static PoolChunk s_vpool[POOL_CHUNKS], s_ipool[POOL_CHUNKS];
static uint32_t s_ipool_bytes;

typedef struct {
    uintptr_t base;                     /* where the array's vertex 0 is (or would be) */
    uint32_t stride, packed;            /* packed: 1 + the packed normal's offset, 0 without */
    uint32_t extent;                    /* bytes of a vertex that are read */
    uint32_t want_lo, want_hi, want_frame;  /* vertices drawn so far; when that last grew */
    uint32_t lo, hi;                    /* those in the buffer; equal: none */
    uint32_t chunk, at, room_lo, room;  /* its place holds vertices room_lo .. room_lo + room - 1 */
    uint32_t epoch, frame, filled, rewrites, rest_until;
    uint64_t sig;
} GlStream;
#define STREAMS 4096                    /* a power of two */
#define STREAM_PROBE 8
static GlStream *s_streams;

typedef struct {
    uint32_t hash, n, sub, frame;
    uint32_t at;                        /* first element in its buffer */
    uint32_t chunk;
    int16_t *idx;                       /* the list (list_equal); NULL: seen once, not kept */
} GlList;
#define LISTS 8192                      /* a power of two */
#define LIST_PROBE 4
static GlList *s_lists;

static uint32_t s_lay_stamp;
static int s_multi;
static uint32_t s_lean_same, s_lean_joined, s_lean_sent, s_lean_grown, s_lean_lines;
typedef void (APIENTRY *PFNBUFFERSUB)(GLenum, ptrdiff_t, ptrdiff_t, const void *);
typedef void (APIENTRY *PFNMULTIDRAW)(GLenum, const GLsizei *, GLenum, const void **, GLsizei);
static PFNBUFFERSUB p_glBufferSubDataARB;
static PFNMULTIDRAW p_glMultiDrawElements;

static int s_conv_scaled = 1;           /* s_conv has the scales of stages 1-3 */
static struct { float v[6][4]; uint32_t stamp; } s_conv;    /* the locals that are not the title's */
static struct {
    int ok;
    uint32_t regs_gen;
    GlTarget *t;
    Nv2aGpuSurface s;
} s_same;                               /* the last draw, when all it set still stands */

/* Vertices of inline draws, gathered: the pointers stay the same. */
#define INL_BYTES (64u << 10)
static union { __m128 align; uint8_t b[INL_BYTES]; } s_inl_mem;
#define s_inl s_inl_mem.b
static uint32_t s_inl_used;

#define QUEUE 64
enum { Q_LISTS = 1, Q_ARRAYS };
static struct {
    uint32_t n, kind;
    GLenum   mode;
    uint32_t lo, hi, draws;             /* the vertices used, when n is 1 */
    GLsizei  count[QUEUE];
    const void *at[QUEUE];
} s_q;

/* Send what waits. Called before anything that changes what a draw reads. */
static void queue_send(void)
{
    const uint32_t n = s_q.n;
    uint32_t i;
    GLC_BEGIN_DRAW();
    s_q.n = 0;
    s_lean_sent++;
    if (s_q.kind == Q_ARRAYS) {
        glDrawArrays(s_q.mode, (GLint)s_q.lo, s_q.count[0]);
        s_inl_used = 0;
    } else if (n > 1 && s_multi) {
        p_glMultiDrawElements(s_q.mode, s_q.count, GL_UNSIGNED_SHORT, s_q.at, (GLsizei)n);
    } else if (n == 1 && p_glDrawRangeElements) {
        p_glDrawRangeElements(s_q.mode, s_q.lo, s_q.hi, s_q.count[0], GL_UNSIGNED_SHORT, s_q.at[0]);
    } else {
        for (i = 0; i < n; i++)
            glDrawElements(s_q.mode, s_q.count[i], GL_UNSIGNED_SHORT, s_q.at[i]);
    }
    s_glc_ticks[GLC_DRAW] += glc_now() - glc_t0_;
    s_glc_n[GLC_DRAW] += s_q.draws;
}

static void queue_flush(void)
{
    if (s_q.n)
        queue_send();
}

/* The array buffer for the lean path's own calls. */
static void lean_vbo(GLuint b)
{
    if (s_ctx.vbo != b) {
        queue_flush();
        vbo_bind(b);
    }
}

static void lean_ibo(GLuint b)
{
    if (s_ib_bound != b) {
        queue_flush();
        ibo_bind(b);
    }
}

static void pool_bind(int index, GLuint b)
{
    if (index)
        lean_ibo(b);
    else
        lean_vbo(b);
}

static void pool_free(PoolChunk *c, uint32_t at, uint32_t n)
{
    uint32_t i;
    c->live -= n;
    if (!c->live) {                     /* and what a full list of gaps lost */
        c->gap[0].at = 0;
        c->gap[0].n = c->top;
        c->gap[0].frame = s_frame_no;
        c->ngap = 1;
        return;
    }
    for (i = 0; i < c->ngap; i++) {
        PoolGap *g = &c->gap[i];
        if (g->at + g->n == at || at + n == g->at) {
            if (at < g->at)
                g->at = at;
            g->n += n;
            g->frame = s_frame_no;
            return;
        }
    }
    if (c->ngap < POOL_GAPS) {
        c->gap[c->ngap].at = at;
        c->gap[c->ngap].n = n;
        c->gap[c->ngap++].frame = s_frame_no;
    }
}

/* The empty buffers' memory back, for one of another vertex size. */
static void pool_trim(PoolChunk *p, int index)
{
    uint32_t i;
    for (i = 0; i < POOL_CHUNKS; i++) {
        PoolChunk *c = &p[i];
        if (!c->buf || c->live)
            continue;
        queue_flush();
        if (index) {
            if (s_ib_bound == c->buf)
                ibo_bind(0);
            s_ipool_bytes -= c->cap * c->unit;
        } else {
            if (s_ctx.vbo == c->buf)
                vbo_bind(0);
            if (s_arr.buf == c->buf)
                memset(&s_arr, 0, sizeof s_arr);
            memset(s_ctx.ptr, 0, sizeof s_ctx.ptr);     /* its name may come back */
            s_vb_total -= c->cap * c->unit;
        }
        p_glDeleteBuffersARB(1, &c->buf);
        memset(c, 0, sizeof *c);
    }
}

/* A place for n elements of `unit` bytes; 0 when there is no room. A freed
 * place rests for some frames: the card may still be reading it, and the
 * driver would wait for it. */
static int pool_alloc(PoolChunk *p, int index, uint32_t unit, uint32_t n, uint32_t *chunk, uint32_t *at)
{
    uint32_t i, k, have = 0, cap;
    PoolChunk *c;
    for (i = 0; i < POOL_CHUNKS; i++) {
        c = &p[i];
        if (!c->buf || c->unit != unit)
            continue;
        have++;
        for (k = 0; k < c->ngap; k++) {
            PoolGap *g = &c->gap[k];
            if (g->n < n || s_frame_no - g->frame <= 3)
                continue;
            *at = g->at;
            g->at += n;
            g->n -= n;
            if (!g->n)
                *g = c->gap[--c->ngap];
            c->live += n;
            *chunk = i;
            return 1;
        }
        if (c->cap - c->top >= n) {
            *at = c->top;
            c->top += n;
            c->live += n;
            *chunk = i;
            return 1;
        }
    }
    for (i = 0; i < POOL_CHUNKS && p[i].buf; i++)
        ;
    if (i == POOL_CHUNKS)
        return 0;
    c = &p[i];
    cap = (index ? 1024u << 10 : have ? 2048u << 10 : 256u << 10) / unit;
    if (!index && cap > 65536u)
        cap = 65536u;                   /* what 16-bit indices reach */
    if (cap < n)
        cap = n;
    if (index ? s_ipool_bytes + cap * unit > (8u << 20) : !vb_room(cap * unit))
        return 0;
    queue_flush();
    p_glGenBuffersARB(1, &c->buf);
    pool_bind(index, c->buf);
    gl_error_clear("a shared buffer");
    p_glBufferDataARB(index ? GL_ELEMENT_ARRAY_BUFFER_ARB : GL_ARRAY_BUFFER_ARB, (ptrdiff_t)(cap * unit),
                      NULL, GL_STATIC_DRAW_ARB);
    if (gl_refused(index ? "index buffer" : "vertex buffer", 0, cap, unit, cap * unit)) {
        pool_bind(index, 0);
        p_glDeleteBuffersARB(1, &c->buf);
        c->buf = 0;
        if (!index)
            s_vb_limit = s_vb_total > (4u << 20) ? s_vb_total : 4u << 20;
        return 0;
    }
    c->unit = unit;
    c->cap = cap;
    c->top = c->live = n;
    c->ngap = 0;
    if (index)
        s_ipool_bytes += cap * unit;
    else
        s_vb_total += cap * unit;
    *chunk = i;
    *at = 0;
    return 1;
}

static void stream_drop(GlStream *e)
{
    if (e->room)
        pool_free(&s_vpool[e->chunk], e->at, e->room);
    e->room = e->lo = e->hi = 0;
}

static uint32_t stream_size(const GlStream *e)
{
    return e->stride + (e->packed ? 12u : 0u);
}

/* Vertices [lo, hi) of the guest's array to their place. */
static int stream_send(const GlStream *e, uint32_t lo, uint32_t hi)
{
    static uint8_t *tmp;
    static uint32_t cap;
    const uint32_t size = stream_size(e), n = hi - lo, bytes = n * size;
    const uint8_t *p = (const uint8_t *)(e->base + (uintptr_t)lo * e->stride);
    uint32_t k;
    if (bytes > cap) {
        uint8_t *t = (uint8_t *)realloc(tmp, bytes);
        if (!t)
            return 0;
        tmp = t;
        cap = bytes;
    }
    if (!e->packed) {
        memcpy(tmp, p, (size_t)(n - 1) * size + e->extent);
        memset(tmp + (size_t)(n - 1) * size + e->extent, 0, size - e->extent);
    } else {
        Nv2aGpuAttr at;
        memset(&at, 0, sizeof at);
        at.type = 6;
        at.size = 1;
        at.stride = e->stride;
        at.data = p + (e->packed - 1);
        for (k = 0; k < n; k++) {
            union { __m128 align; float f[4]; } o;
            uint8_t *to = tmp + (size_t)k * size;
            if (k + 1 < n) {
                memcpy(to, p + (size_t)k * e->stride, e->stride);
            } else {
                memcpy(to, p + (size_t)k * e->stride, e->extent);
                memset(to + e->extent, 0, e->stride - e->extent);
            }
            pack_one(&at, k, o.f);
            memcpy(to + e->stride, o.f, 12);
        }
    }
    queue_flush();
    lean_vbo(s_vpool[e->chunk].buf);
    p_glBufferSubDataARB(GL_ARRAY_BUFFER_ARB, (ptrdiff_t)(e->at + lo - e->room_lo) * size,
                         (ptrdiff_t)bytes, tmp);
    s_vb_uploads++;
    s_geom_bytes += bytes;
    return 1;
}

/* The array as drawn so far into its place: all of it, or what is new. */
static int stream_fill(GlStream *e)
{
    static uint32_t swept;
    const uint32_t lo = e->want_lo, hi = e->want_hi, n = hi - lo, size = stream_size(e);
    const uint8_t *p = (const uint8_t *)(e->base + (uintptr_t)lo * e->stride);
    const size_t len = (size_t)(n - 1) * e->stride + e->extent;
    uint64_t sig;
    int fresh = e->lo == e->hi, i;

    e->epoch = guest_dirty_epoch();
    if (!guest_dirty_watch(p, len, &sig))       /* watched before it is read */
        return 0;
    if (!fresh && guest_dirty_changed((const uint8_t *)(e->base + (uintptr_t)e->lo * e->stride),
                                      (size_t)(e->hi - e->lo - 1) * e->stride + e->extent, e->sig))
        fresh = 1;
    if (e->room && (lo < e->room_lo || hi - e->room_lo > e->room)) {
        stream_drop(e);
        fresh = 1;
    }
    if (!e->room) {
        /* one that grew once will again: some room behind it */
        uint32_t room = e->filled ? n + n / 2 : n;
        if (room > 65536u)
            room = 65536u;
        for (i = 0; !pool_alloc(s_vpool, 0, size, room, &e->chunk, &e->at); i++) {
            uint32_t k;
            if (i || swept == s_frame_no)
                return 0;
            swept = s_frame_no;
            for (k = 0; k < STREAMS; k++)
                if (s_streams[k].room && s_frame_no - s_streams[k].frame > 2)
                    stream_drop(&s_streams[k]);
            pool_trim(s_vpool, 0);
        }
        e->room = room;
        e->room_lo = lo;
    }
    if (fresh ? !stream_send(e, lo, hi)
              : (lo < e->lo && !stream_send(e, lo, e->lo)) || (hi > e->hi && !stream_send(e, e->hi, hi)))
        return 0;
    if (e->filled)
        s_lean_grown++;
    e->lo = lo;
    e->hi = hi;
    e->sig = sig;
    e->filled = s_frame_no;
    return 1;
}

/* The stream with vertices [lo, hi) of the array in the card's memory; NULL:
 * draw from the title's. */
static const GlStream *stream_get(uintptr_t base, uint32_t stride, uint32_t packed, uint32_t extent,
                                  uint32_t lo, uint32_t hi)
{
    uint32_t h = ((uint32_t)base ^ stride * 0x9E3779B1u) * 2246822519u, i, ep;
    GlStream *e = NULL, *victim = NULL;

    h ^= h >> 15;
    for (i = 0; i < STREAM_PROBE; i++) {
        GlStream *c = &s_streams[(h + i) & (STREAMS - 1)];
        if (c->base == base && c->stride == stride && (c->packed == packed || !packed)) {
            e = c;
            break;
        }
        if (!victim || c->frame < victim->frame)
            victim = c;
    }
    if (!e) {
        if (victim->stride && victim->frame == s_frame_no)
            return NULL;
        stream_drop(victim);
        memset(victim, 0, sizeof *victim);
        victim->base = base;
        victim->stride = stride;
        victim->packed = packed;
        victim->extent = extent;
        victim->want_lo = lo;
        victim->want_hi = hi;
        victim->want_frame = victim->frame = s_frame_no;
        return NULL;                            /* once is no reason to keep it */
    }
    e->frame = s_frame_no;
    if (lo < e->want_lo || hi > e->want_hi || extent > e->extent) {
        if (lo < e->want_lo) e->want_lo = lo;
        if (hi > e->want_hi) e->want_hi = hi;
        if (extent > e->extent) {
            e->extent = extent;
            e->lo = e->hi = 0;                  /* its last vertex lacks some bytes */
        }
        e->want_frame = s_frame_no;
    }
    if (e->rest_until > s_frame_no)
        return NULL;
    if (e->want_hi - e->want_lo > 65536u || (e->want_hi - e->want_lo) * stream_size(e) > (4u << 20)) {
        stream_drop(e);
        e->rest_until = s_frame_no + 600;
        e->want_lo = lo;
        e->want_hi = hi;
        return NULL;
    }
    if ((e->lo != e->want_lo || e->hi != e->want_hi) && e->want_frame != s_frame_no) {
        /* everything the last frames drew, at once */
        if (!stream_fill(e)) {
            stream_drop(e);
            e->rest_until = s_frame_no + 60;
            return NULL;
        }
    }
    if (lo < e->lo || hi > e->hi)
        return NULL;
    ep = guest_dirty_epoch();
    if (e->epoch != ep) {
        if (guest_dirty_changed((const uint8_t *)(e->base + (uintptr_t)e->lo * e->stride),
                                (size_t)(e->hi - e->lo - 1) * e->stride + e->extent, e->sig)) {
            /* written: sent again, unless that is all it ever is */
            e->rewrites = s_frame_no - e->filled < 8 ? e->rewrites + 1 : 0;
            if (e->rewrites > 2 || e->want_frame == s_frame_no || !stream_fill(e)) {
                if (e->want_frame != s_frame_no) {
                    e->rewrites = 0;
                    e->rest_until = s_frame_no + 600;
                    stream_drop(e);
                } else {
                    e->lo = e->hi = 0;          /* whole in the next frame */
                }
                return NULL;
            }
        }
        e->epoch = ep;
    }
    return e;
}

static void list_drop(GlList *l)
{
    if (l->idx) {
        pool_free(&s_ipool[l->chunk], l->at, (l->n + 1) & ~1u);
        free(l->idx);
    }
    memset(l, 0, sizeof *l);
}

/* n indices less `sub` against the 16-bit list `was`, which holds them less
 * 32768 more: so they pack with signed saturation, the one packing MMX has.
 * Most of a draw's own work is here; the title sends its lists anew each time,
 * and only this tells that one is the same. */
static int list_equal(const uint32_t *idx, const int16_t *was, uint32_t n, uint32_t sub)
{
    const uint32_t bias = sub + 32768u;
    uint32_t k = n >> 4, diff;
#if defined(_M_IX86) && defined(_MSC_VER)
    const __m64 b = _mm_set1_pi32((int)bias);
    __m64 any = _mm_setzero_si64();
    for (; k; k--, idx += 16, was += 16) {
        const __m64 *p = (const __m64 *)idx, *w = (const __m64 *)was;
        _mm_prefetch((const char *)was + 128, _MM_HINT_T0);
        any = _mm_or_si64(any, _mm_xor_si64(_mm_packs_pi32(_mm_sub_pi32(p[0], b), _mm_sub_pi32(p[1], b)), w[0]));
        any = _mm_or_si64(any, _mm_xor_si64(_mm_packs_pi32(_mm_sub_pi32(p[2], b), _mm_sub_pi32(p[3], b)), w[1]));
        any = _mm_or_si64(any, _mm_xor_si64(_mm_packs_pi32(_mm_sub_pi32(p[4], b), _mm_sub_pi32(p[5], b)), w[2]));
        any = _mm_or_si64(any, _mm_xor_si64(_mm_packs_pi32(_mm_sub_pi32(p[6], b), _mm_sub_pi32(p[7], b)), w[3]));
    }
    diff = (uint32_t)_mm_cvtsi64_si32(_mm_or_si64(any, _mm_srli_si64(any, 32)));
    _mm_empty();
#else
    diff = 0;
    for (; k; k--, idx += 16, was += 16) {
        uint32_t i;
        for (i = 0; i < 16; i++)
            diff |= (idx[i] - bias) ^ (uint32_t)(int32_t)was[i];
    }
#endif
    for (k = n & 15; k; k--)
        diff |= (*idx++ - bias) ^ (uint32_t)(int32_t)*was++;
    return !diff;
}

/* The draw's indices less `sub` in the card's memory; NULL when they are not
 * (seen for the first time, or no room). */
static const GlList *list_get(const uint32_t *idx, uint32_t n, uint32_t sub)
{
    static uint32_t swept;
    const uint32_t step = n >> 3;
    uint32_t h = (2166136261u ^ n ^ sub * 0x9E3779B1u) * 16777619u, k, i;
    GlList *l = NULL, *victim = NULL;

    for (k = 0; k < 8; k++)
        h = (h ^ idx[k * step]) * 16777619u;
    h = (h ^ idx[n - 1]) * 16777619u;
    h ^= h >> 16;
    for (i = 0; i < LIST_PROBE; i++) {
        GlList *c = &s_lists[(h + i) & (LISTS - 1)];
        if (c->hash == h && c->n == n && c->sub == sub) {
            if (!c->idx || list_equal(idx, c->idx, n, sub)) {
                l = c;
                break;
            }
        }
        if (!victim || c->frame < victim->frame)
            victim = c;
    }
    if (!l) {
        if (victim->n && victim->frame == s_frame_no)
            return NULL;
        list_drop(victim);
        victim->hash = h;
        victim->n = n;
        victim->sub = sub;
        victim->frame = s_frame_no;
        return NULL;
    }
    if (!l->idx) {
        const uint32_t room = (n + 1) & ~1u;
        static uint16_t *to;
        static uint32_t cap;
        if (l->frame == s_frame_no && swept == s_frame_no)
            return NULL;
        for (i = 0; !pool_alloc(s_ipool, 1, 2, room, &l->chunk, &l->at); i++) {
            l->frame = s_frame_no;
            if (i || swept == s_frame_no)
                return NULL;
            swept = s_frame_no;
            for (k = 0; k < LISTS; k++)
                if (s_lists[k].idx && s_frame_no - s_lists[k].frame > 2)
                    list_drop(&s_lists[k]);
        }
        if (room > cap) {
            uint16_t *t = (uint16_t *)realloc(to, room * sizeof *t);
            if (t) {
                to = t;
                cap = room;
            }
        }
        l->idx = room > cap ? NULL : (int16_t *)malloc(room * sizeof *l->idx);
        if (!l->idx) {
            pool_free(&s_ipool[l->chunk], l->at, room);
            return NULL;
        }
        to[room - 1] = 0;
        for (k = 0; k < n; k++) {
            to[k] = (uint16_t)(idx[k] - sub);
            l->idx[k] = (int16_t)(to[k] ^ 0x8000);
        }
        queue_flush();
        lean_ibo(s_ipool[l->chunk].buf);
        p_glBufferSubDataARB(GL_ELEMENT_ARRAY_BUFFER_ARB, (ptrdiff_t)l->at * 2, (ptrdiff_t)room * 2, to);
        s_ib_made++;
    }
    l->frame = s_frame_no;
    s_ib_hits++;
    return l;
}

/* Whether draws may take the lean path at all. */
static int lean_on(void)
{
    static const char *const follow[] = {       /* they look at one draw at a time, or at the old path */
        "RECOMP_NV2A_GL_TRACE", "RECOMP_NV2A_GL_CHECK", "RECOMP_NV2A_GL_ALT", "RECOMP_NV2A_GL_PERF_PHASES",
        "RECOMP_NV2A_GL_FP_MARK", "RECOMP_NV2A_GL_MARK_CPU", "RECOMP_NV2A_GL_NVRC_DIAG" };
    static const char *const without[] = {      /* =0: a part of what it is made of left out */
        "RECOMP_NV2A_GL_NATIVE_ATTRS", "RECOMP_NV2A_GL_IBO", "RECOMP_NV2A_GL_DRAW_ARRAYS",
        "RECOMP_NV2A_GL_VBO_DRAW_ARRAYS", "RECOMP_NV2A_GL_STATE_DELTA" };
    const char *e = getenv("RECOMP_NV2A_GL_LEAN");
    uint32_t i;

    /* Cards without fragment programs (GeForce3/4 Ti) keep a buffer a mesh:
     * measured on a GeForce4 Ti with driver 1.5.3, the same race frames took
     * 71 ms of draw calls from shared buffers and 28-32 ms without. */
    s_lean = (e && *e ? *e != '0' : has_ext((const char *)glGetString(GL_EXTENSIONS), "GL_ARB_fragment_program"))
             && s_vbo && s_vp;
    for (i = 0; i < sizeof follow / sizeof *follow; i++)
        if ((e = getenv(follow[i])) != NULL && *e && *e != '0')
            s_lean = 0;
    for (i = 0; i < sizeof without / sizeof *without; i++)
        if ((e = getenv(without[i])) != NULL && *e == '0')
            s_lean = 0;
    p_glBufferSubDataARB = (PFNBUFFERSUB)wglGetProcAddress("glBufferSubDataARB");
    p_glMultiDrawElements = (PFNMULTIDRAW)wglGetProcAddress("glMultiDrawElements");
    if (!p_glMultiDrawElements)
        p_glMultiDrawElements = (PFNMULTIDRAW)wglGetProcAddress("glMultiDrawElementsEXT");
    e = getenv("RECOMP_NV2A_GL_MULTI");
    s_multi = p_glMultiDrawElements && !(e && *e == '0');
    if (s_lean) {
        s_streams = (GlStream *)calloc(STREAMS, sizeof *s_streams);
        s_lists = (GlList *)calloc(LISTS, sizeof *s_lists);
        s_lean = p_glBufferSubDataARB && s_streams && s_lists;
    }
    s_conv.stamp = 1;
    fprintf(stderr, "  [NV2A-GL] draws from shared buffers: %s%s (RECOMP_NV2A_GL_LEAN)\n",
            s_lean ? "on" : "off", s_lean && s_multi ? ", equal ones in one call" : "");
    return s_lean;
}

/* The program's locals that map its output to this target and texture, for
 * the draws until the next that sets a target or a state. */
static void conv_set(const Nv2aGpuDraw *d, const Nv2aGpuSurface *s, const GlTarget *t, float su, float sv)
{
    const float sx = s->aa_sx ? (float)s->aa_sx : 1.0f, sy = s->aa_sy ? (float)s->aa_sy : 1.0f;
    const float zmax = s->zeta_format == 1 ? 65535.0f : s->zeta_format == 2 ? 16777215.0f : 1.0f;
    const int w = s_draw_wnear > 0.0f;
    float v[6][4];
    uint32_t i;
    static struct { uint32_t pw, ph, sx, sy, zf, clip, offs; float units, wnear, su, sv; } was, now;
    now.pw = t->pw;
    now.ph = t->ph;
    now.sx = s->aa_sx;
    now.sy = s->aa_sy;
    now.zf = s->zeta_format;
    now.clip = d->state && d->state->depth_clip == 0;
    now.offs = d->state ? d->state->poly_offset_fill : 0;
    now.units = d->state ? d->state->poly_offset_units : 0.0f;
    now.wnear = s_draw_wnear;
    now.su = su;
    now.sv = sv;
    if (!s_scaled && !s_conv_scaled && same_words(&now, &was, sizeof now))
        return;
    was = now;
    s_conv_scaled = s_scaled != 0;
    v[0][0] = 2.0f * sx / (float)t->pw;
    v[0][1] = 2.0f * sy / (float)t->ph;
    v[0][2] = w ? -2.0f * s_draw_wnear : 1.0f / zmax;
    v[0][3] = w ? (d->state->poly_offset_fill ? 2.0f * s_draw_wnear * d->state->poly_offset_units : 0.0f)
                : (d->state && d->state->depth_clip == 0) ? 1.0f : 0.0f;
    v[1][0] = v[1][1] = -1.0f;
    v[1][2] = w ? s_draw_wnear : 2.0f;
    v[1][3] = 0.0f;
    v[2][0] = su;
    v[2][1] = sv;
    for (i = 1; i < 4; i++) {
        v[2 + i][0] = s_stage_scale[i][0];
        v[2 + i][1] = s_stage_scale[i][1];
    }
    for (i = 2; i < 6; i++)
        v[i][2] = v[i][3] = 1.0f;
    if (memcmp(v, s_conv.v, sizeof v)) {
        memcpy(s_conv.v, v, sizeof v);
        s_conv.stamp++;
    }
}

/* Locals from..: `n` of them, those that differ from what the program holds. */
static void lean_locals(GlVp *vp, const Nv2aGpuDraw *d)
{
    const uint32_t n = vp->info.cmap_n;
    uint32_t i;
    for (i = 0; i < n; i++) {
        const uint32_t *v = (const uint32_t *)d->xf.constants[vp->info.cmap[i]], *was;
        if (i < 128) {
            was = (const uint32_t *)vp->loc[i];
            if (!((v[0] ^ was[0]) | (v[1] ^ was[1]) | (v[2] ^ was[2]) | (v[3] ^ was[3]))
                && (vp->have[i >> 5] >> (i & 31) & 1))
                continue;
        }
        queue_flush();
        vp_local(vp, i, (const float *)v);
    }
}

static int s_vp_other;                  /* the inputs' formats are not those it was made for */

/* Two 32-bit hashes of the program's words up to its last slot, in one pass:
 * a quarter of nv2a_vs11_hash's work, at every change of program. */
static uint64_t vp_words(const uint32_t (*program)[4], uint32_t start)
{
    uint32_t a = 2166136261u ^ start, b = 2654435761u, s;
    for (s = start; s < NV2A_GPU_PROGRAM_SLOTS; s++) {
        const uint32_t *w = program[s];
        a = (a ^ w[0]) * 16777619u + w[1];
        b = (b ^ w[2]) * 2246822519u + w[3];
        a ^= a >> 15;
        b ^= b >> 13;
        if (w[3] & 1)                           /* its last */
            return (uint64_t)a << 32 | b;
    }
    return 0;
}

/* The draw's program among those made: found by its words, then by how the
 * inputs it reads are laid out. NULL: vp_get decides. */
static GlVp *vp_known(const Nv2aGpuDraw *d, uint32_t wdepth, uint64_t h)
{
    uint32_t i, bits;
    unsigned long bit;
    if (!h || s_vp_on <= 0 || !d->xf.program_gen)
        return NULL;
    for (i = 0; i < s_vp_used; i++) {
        GlVp *e = &s_vpc[i];
        if (s_vp_words[i] != h || !e->prog || e->start != d->xf.program_start || e->wdepth != wdepth
            || e->scaled != s_scaled || e->alt)
            continue;
        for (bits = s_attr_bgra ? 0 : e->info.inputs; bits; bits &= bits - 1) {
            _BitScanForward(&bit, bits);
            if ((d->attr[bit].data && d->attr[bit].type == 0) != (int)(e->bgra >> bit & 1))
                break;                          /* (a constant one comes in order) */
        }
        if (bits || (s_norm_on != 0 && norm_inputs(d) != e->shorts))
            continue;
        e->last_use = ++s_vp_clock;
        return e;
    }
    return NULL;
}

/* The last draw's program when its words are the same; the inputs' formats
 * are looked at in draw_lean. */
static GlVp *vp_last(const Nv2aGpuDraw *d)
{
    static uint32_t gen, start, scaled, changes;
    static int wd;
    static GlVp *last;
    const int w = s_draw_wnear > 0.0f;
    uint64_t h;
    if (!s_vp_other && last && d->xf.program_gen && d->xf.program_gen == gen && d->xf.program_start == start
        && s_scaled == scaled && w == wd && changes == s_vp_changes)
        return last;
    h = vp_words(d->xf.program, d->xf.program_start);
    last = s_vp_other ? NULL : vp_known(d, w ? NV2A_VS11_GL_WDEPTH : 0, h);
    if (!last) {
        last = vp_get(d);
        if (last)
            s_vp_words[last - s_vpc] = h;
    }
    s_vp_other = 0;
    changes = s_vp_changes;
    gen = d->xf.program_gen;
    start = d->xf.program_start;
    scaled = s_scaled;
    wd = w;
    return last;
}

/* How the draw's inputs lie in one array of the guest's, for its program.
 * 0: they do not, or OpenGL does not read them there. */
static int layout_make(const Nv2aGpuDraw *d, GlVp *vp, uintptr_t *at, int *guest)
{
    static const uint8_t unit[8] = { 0, 2, 4, 0, 1, 2, 0, 0 };  /* bytes of a component */
    const uint32_t inputs = vp->info.inputs, vc = d->vertex_count;
    uint32_t konst = 0, size[16], bits, i, stride = 0, extent = 0, packed = 0, in_guest = 0, memory = 0;
    uintptr_t low = ~(uintptr_t)0;
    GlLayout *l = &vp->lay;
    unsigned long bit;

    memset(l, 0, sizeof *l);
    if (s_norm_on != 0 && norm_inputs(d) != vp->shorts) {
        s_vp_other = 1;                         /* shorts read differently */
        return 0;
    }
    for (bits = inputs; bits; bits &= bits - 1) {
        const Nv2aGpuAttr *a;
        _BitScanForward(&bit, bits);
        a = &d->attr[bit];
        if (!a->data) {
            if (vp->bgra >> bit & 1) {          /* a constant comes in order */
                s_vp_other = 1;
                return 0;
            }
            konst |= 1u << bit;
            continue;
        }
        if (!a->stride || (stride && a->stride != stride) || (a->stride & 3) || a->size - 1u > 3u)
            return 0;
        stride = a->stride;
        if (a->type == 0 || a->type == 6) {
            size[bit] = 4;
            if (a->type == 6) {
                if (packed)
                    return 0;
                packed = 1u + bit;
            } else if (a->size != 4) {
                return 0;
            } else if ((!s_attr_bgra) != (int)(vp->bgra >> bit & 1)) {
                s_vp_other = 1;                 /* colours swapped differently */
                return 0;
            }
        } else {
            if (a->type > 5 || a->type == 3)
                return 0;
            if (vp->bgra >> bit & 1) {
                s_vp_other = 1;
                return 0;
            }
            size[bit] = unit[a->type] * a->size;
        }
        if ((uint64_t)(vc - 1) * stride + size[bit] > a->span)
            return 0;                            /* past its array */
        if ((uintptr_t)a->data < low)
            low = (uintptr_t)a->data;
        if (a->guest_va)
            in_guest = 1;
        else
            memory = 1;
    }
    if (!stride || in_guest == memory)
        return 0;
    for (bits = inputs & ~konst; bits; bits &= bits - 1) {
        const Nv2aGpuAttr *a;
        uintptr_t off;
        _BitScanForward(&bit, bits);
        a = &d->attr[bit];
        off = (uintptr_t)a->data - low;
        if (off + size[bit] > stride) {
            l->n = 0;                           /* another array of the same stride */
            return 0;
        }
        if ((uint32_t)off + size[bit] > extent)
            extent = (uint32_t)off + size[bit];
        l->in[l->n].attr = bit;
        l->in[l->n].type = a->type;
        l->in[l->n].size = a->size;
        l->in[l->n].off = (uint32_t)off;
        l->in[l->n++].bytes = size[bit];
        l->key[bit] = 1u | (vp->norm & (1u << bit) ? 5u : a->type) << 1 | a->size << 4 | (uint32_t)off << 8;
    }
    if (packed) {
        i = packed - 1;
        packed = 1u + (l->key[i] >> 8);
        l->key[i] = 1u | 6u << 1 | 3u << 4 | stride << 8;
    }
    l->stride = stride;
    l->packed = packed;
    l->extent = extent;
    l->konst = konst;
    *at = low;
    *guest = (int)in_guest;
    return 1;
}

/* Whether the draw's inputs lie as `l` says; then where, as layout_make. */
static int layout_same(const GlLayout *l, const Nv2aGpuDraw *d, uintptr_t *at, int *guest)
{
    const uint32_t last = (d->vertex_count - 1) * l->stride, wide = l->stride > 0x7FFFu;
    const uint8_t *low = d->attr[l->in[0].attr].data;
    const int in_guest = d->attr[l->in[0].attr].guest_va != 0;
    uint32_t i, bits;
    unsigned long bit;
    if (!low || wide)
        return 0;
    low -= l->in[0].off;
    for (i = 0; i < l->n; i++) {
        const Nv2aGpuAttr *a = &d->attr[l->in[i].attr];
        if (a->data != low + l->in[i].off || a->type != l->in[i].type || a->size != l->in[i].size
            || a->stride != l->stride || last + l->in[i].bytes > a->span || (a->guest_va != 0) != in_guest)
            return 0;
    }
    for (bits = l->konst; bits; bits &= bits - 1) {
        _BitScanForward(&bit, bits);
        if (d->attr[bit].data)
            return 0;
    }
    *at = (uintptr_t)low;
    *guest = in_guest;
    return 1;
}

/* Draw d with program vp from the shared buffers; 0: not one for them. Its
 * target, state, textures and combiners are set. */
static int draw_lean_with(const Nv2aGpuDraw *d, GlVp *vp)
{
    const uint32_t inputs = vp->info.inputs;
    uint32_t konst, bits, n, sub, first, i, stride, extent, packed, vsize, kind, at, count;
    const GlLayout *lay;
    int guest;
    uintptr_t low;
    const uint32_t tris = s_tris, vc = d->vertex_count;
    const GlList *l = NULL;
    const void *client = NULL;
    GLenum mode = 0, itype = 0;
    GLuint buf, ibuf = 0;
    unsigned long bit;

    if (vc > 65536u || !vc || !d->xf.program_gen)
        return 0;
    n = index_layout(d, &itype, &mode);
    if (!n)
        return 1;                               /* nothing drawn either way */
    if (vp->lay.n && layout_same(&vp->lay, d, &low, &guest)) {
        /* laid out as in this program's last draw */
    } else {
        if (!layout_make(d, vp, &low, &guest))
            goto no;
        vp->lay.stamp = ++s_lay_stamp;
    }
    lay = &vp->lay;
    stride = lay->stride;
    packed = lay->packed;
    extent = lay->extent;
    konst = lay->konst;
    if (guest) {
        const GlStream *e = stream_get(low - (uintptr_t)d->first * stride, stride, packed, extent, d->first,
                                       d->first + vc);
        if (!e) {
            s_vb_skip = 1;
            goto no;
        }
        vsize = stream_size(e);
        buf = s_vpool[e->chunk].buf;
        sub = e->room_lo - e->at;               /* index less this: the vertex's place */
        first = d->first - sub;
        if (sequential_indices(d, n, 1)) {
            kind = Q_ARRAYS;
            s_array_draws++;
            s_array_vbo_draws++;
        } else {
            const uint32_t *w = wide_indices(d);
            if (!w)
                goto no;
            kind = Q_LISTS;
            l = list_get(w, n, sub);
            if (l)
                ibuf = s_ipool[l->chunk].buf;
            else {
                static uint16_t *tmp;
                static uint32_t cap;
                if (n > cap) {
                    uint16_t *t = (uint16_t *)realloc(tmp, n * sizeof *t);
                    if (!t)
                        goto no;
                    tmp = t;
                    cap = n;
                }
                for (i = 0; i < n; i++)
                    tmp[i] = (uint16_t)(w[i] - sub);
                client = tmp;
            }
            if (s_ib_bound != ibuf)
                lean_ibo(ibuf);
        }
        s_vb_hits++;
    } else {
        /* An inline draw: its vertices after those that wait. */
        uint32_t k;
        vsize = stride + (packed ? 12u : 0u);
        if (vc * vsize > INL_BYTES / 4 || !sequential_indices(d, n, 0))
            goto no;
        buf = 0;
        kind = Q_ARRAYS;
        if (s_arr.buf || s_arr.stride != vsize || !s_q.n || s_q.kind != Q_ARRAYS
            || s_inl_used + vc * vsize > INL_BYTES)
            queue_flush();
        if (!s_q.n)
            s_inl_used = 0;
        first = s_inl_used / vsize;
        for (k = 0; k < vc; k++) {
            uint8_t *to = s_inl + s_inl_used + (size_t)k * vsize;
            memcpy(to, (const uint8_t *)low + (size_t)k * stride, k + 1 < vc ? stride : extent);
            if (packed) {
                union { __m128 align; float f[4]; } o;
                Nv2aGpuAttr p;
                p.type = 6;
                p.data = (const uint8_t *)low + (packed - 1);
                p.stride = stride;
                pack_one(&p, k, o.f);
                memcpy(to + stride, o.f, 12);
            }
        }
        s_vb_clients++;
        s_array_draws++;
    }
    part_done(PART_VERTICES);

    /* From here on each change sends what waits before it. */
    if (!s_ctx.vp_on) {
        queue_flush();
        glEnable(GL_VERTEX_PROGRAM_ARB);
        s_ctx.vp_on = 1;
    }
    if (s_ctx.vp != vp->prog) {
        queue_flush();
        p_glBindProgramARB(GL_VERTEX_PROGRAM_ARB, vp->prog);
        s_ctx.vp = vp->prog;
    }
    if (!d->xf.constants_gen_ok || !vp->const_gen || vp->const_gen != d->xf.constants_gen + 1u) {
        lean_locals(vp, d);
        vp->const_gen = d->xf.constants_gen_ok ? d->xf.constants_gen + 1u : 0;
    }
    if (vp->conv != s_conv.stamp) {
        queue_flush();
        vp_local(vp, vp->info.c_conv, s_conv.v[0]);
        vp_local(vp, vp->info.c_conv + 1, s_conv.v[1]);
        vp_local(vp, vp->info.c_tex, s_conv.v[2]);
        for (i = 1; i < 4; i++)
            if (vp->scaled & (1u << i))
                vp_local(vp, vp->info.c_tex + i, s_conv.v[2 + i]);
        vp->conv = s_conv.stamp;
    }
    if (s_arr.buf != buf || s_arr.stride != vsize) {
        queue_flush();
        memset(&s_arr, 0, sizeof s_arr);
        s_arr.buf = buf;
        s_arr.stride = vsize;
    }
    for (bits = s_arr.stamp == lay->stamp ? 0 : inputs & ~konst; bits; bits &= bits - 1) {
        uint32_t k, type;
        _BitScanForward(&bit, bits);
        k = lay->key[bit];
        if (s_arr.key[bit] == k)
            continue;
        queue_flush();
        vbo_bind(buf);
        type = k >> 1 & 7;
        p_glVertexAttribPointerARB(bit, type == 0 && s_attr_bgra ? GL_BGRA : (GLint)(k >> 4 & 7),
                                   type == 2 || type == 6 ? GL_FLOAT : type == 4 || type == 0 ? GL_UNSIGNED_BYTE
                                   : GL_SHORT, type == 0 || type == 1 || type == 4, (GLsizei)vsize,
                                   (buf ? (const uint8_t *)0 : s_inl) + (k >> 8));
        s_arr.key[bit] = k;
        s_ctx.ptr[bit].ok = 0;
    }
    s_arr.stamp = lay->stamp;
    if (s_ctx.arrays != (inputs & ~konst)) {
        queue_flush();
        arrays_set(inputs & ~konst);
    }
    for (bits = konst; bits; bits &= bits - 1) {
        /* always: an array and OpenGL's own colour both change what it holds */
        _BitScanForward(&bit, bits);
        queue_flush();
        p_glVertexAttrib4fvARB(bit, d->attr[bit].current);
    }
    part_done(PART_PROGRAM);

    count = kind == Q_ARRAYS ? n : 0;
    at = l ? l->at * 2 : 0;
    if (s_q.n && (s_q.kind != kind || s_q.mode != mode || client))
        queue_flush();
    if (s_q.n && kind == Q_ARRAYS
        && (mode != GL_QUADS || s_q.lo + (uint32_t)s_q.count[0] != first))
        queue_flush();
    if (s_q.n == QUEUE)
        queue_flush();
    if (!buf) {
        s_inl_used = (first + vc) * vsize;      /* (sending the queue set it back) */
    }
    if (!s_q.n) {
        if (s_nvemu)
            nvemu_begin();
        s_q.kind = kind;
        s_q.mode = mode;
        s_q.lo = first;
        s_q.hi = first + vc - 1;
        s_q.count[0] = (GLsizei)count;
        s_q.draws = 0;
        s_q.n = kind == Q_ARRAYS;
    } else {
        s_lean_joined++;
        s_q.count[0] += (GLsizei)count;
    }
    if (kind == Q_LISTS) {
        s_q.at[s_q.n] = client ? client : (const void *)((const uint8_t *)0 + at);
        s_q.count[s_q.n++] = (GLsizei)n;
    }
    s_q.draws++;
    if (client)
        queue_flush();
    part_done(PART_DRIVER);
    s_vp_draws++;
    return 1;
no:
    s_tris = tris;
    return 0;
}

static int draw_lean(const Nv2aGpuDraw *d)
{
    GlVp *vp = vp_last(d);
    if (!vp)
        return 0;
    if (draw_lean_with(d, vp))
        return 1;
    return s_vp_other && (vp = vp_last(d)) != NULL && draw_lean_with(d, vp);
}


/* The draw's vertices come from its vertex program on the GPU. */
static int vp_will_run(const Nv2aGpuDraw *d)
{
    return d->xf.program && (s_lean > 0 ? vp_last(d) : vp_get(d)) != NULL;
}

/* ---- the combiners as ARB fragment programs (phase G3) --------------------
 * nv2a_gl_rcfp.c writes the program; one per combiner configuration (without
 * its constants, which are locals) and way the four stages are sampled.
 * RECOMP_NV2A_GL_FP=0 keeps the stage-0 stand-in (diagnosis). */

typedef struct {
    Nv2aCombiner rc;                    /* factors and final constants zeroed */
    uint8_t kind[4];
    uint32_t fog;                       /* fog mode | NV2A_RCFP_FOG_ON, or 0 */
    uint32_t index;                     /* order made, for RECOMP_NV2A_GL_FP_MARK */
    GLuint prog;
    int failed;
    uint64_t last_use;
} GlFp;

#define FP_CACHE 512
static GlFp s_fpc[FP_CACHE];
static int s_fp_on = -1;
static uint32_t s_fp_made, s_fp_refused, s_fp_draws, s_fp_approx_modes;
static uint32_t s_last_fp;              /* the last combiner program bound */

static GlFp *fp_get(const Nv2aCombiner *rc, const uint8_t kind[4], uint32_t fog)
{
    static char text[64 * 1024];
    static uint64_t clock;
    Nv2aCombiner key = *rc;
    uint32_t i, victim = 0;
    uint64_t oldest = ~0ull;
    GlFp *e;

    memset(key.factor0, 0, sizeof key.factor0);
    memset(key.factor1, 0, sizeof key.factor1);
    key.final_c0 = key.final_c1 = 0;
    for (i = 0; i < FP_CACHE; i++) {
        e = &s_fpc[i];
        if ((e->prog || e->failed) && e->fog == fog && !memcmp(e->kind, kind, 4)
            && !memcmp(&e->rc, &key, sizeof key)) {
            e->last_use = ++clock;
            return e->failed ? NULL : e;
        }
        if (!e->prog && !e->failed) {
            victim = i;
            oldest = 0;
        } else if (oldest && e->last_use < oldest) {
            oldest = e->last_use;
            victim = i;
        }
    }
    e = &s_fpc[victim];
    if (e->prog)
        p_glDeleteProgramsARB(1, &e->prog);
    memset(e, 0, sizeof *e);
    e->rc = key;
    memcpy(e->kind, kind, 4);
    e->fog = fog;
    e->last_use = ++clock;
    if (!nv2a_rcfp_text(rc, kind, fog, text, sizeof text)) {
        e->failed = 1;
        return NULL;
    }
    while (glGetError() != GL_NO_ERROR)
        ;
    p_glGenProgramsARB(1, &e->prog);
    p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, e->prog);
    p_glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(text),
                         text);
    if (glGetError() != GL_NO_ERROR) {
        GLint pos = -1;
        glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &pos);
        if (s_fp_refused++ < 8)
            fprintf(stderr, "  [NV2A-GL] combiner program refused by the driver at %d: %s\n", pos,
                    (const char *)glGetString(GL_PROGRAM_ERROR_STRING_ARB));
        p_glDeleteProgramsARB(1, &e->prog);
        e->prog = 0;
        e->failed = 1;
        return NULL;
    }
    {
        /* RECOMP_NV2A_GL_FP_DUMP=<n>: program n's combiner words and text
         * on the log (diagnosis) */
        const char *v = getenv("RECOMP_NV2A_GL_FP_DUMP");
        if (v && (uint32_t)atoi(v) == s_fp_made) {
            uint32_t k;
            fprintf(stderr, "  [NV2A-GL] combiner program %u words: control %08X stages %08X "
                    "final %08X %08X\n", s_fp_made, rc->control, rc->stage_program, rc->final0,
                    rc->final1);
            for (k = 0; k < 8; k++)
                fprintf(stderr, "    stage %u: color icw %08X ocw %08X alpha icw %08X ocw %08X "
                        "c0 %08X c1 %08X\n", k, rc->color_icw[k], rc->color_ocw[k], rc->alpha_icw[k],
                        rc->alpha_ocw[k], rc->factor0[k], rc->factor1[k]);
            fprintf(stderr, "%s\n", text);
        }
    }
    e->index = s_fp_made++;
    return e;
}

/* Bind every stage the combiners read and enable their program; returns 1
 * when it is in use (then the stages scale their own coordinates). */
static int fp_begin(const Nv2aGpuDraw *d, const GlTarget *cur)
{
    uint8_t kind[4];
    float scale[4][2];
    static float loc[NV2A_RCFP_LOCALS][4];
    uint32_t i, fog, slot[4];
    int has_vp;
    GlFp *fp;

    if (s_fp_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_FP");
        s_fp_on = s_fp && !(v && v[0] == '0');
    }
    if (!s_fp_on || !d->combiner_active || !d->combiner)
        return 0;
    stage_slots(d, d->combiner->stage_program, slot);
    for (i = 0; i < 4; i++) {
        uint32_t mode = (d->combiner->stage_program >> (5 * i)) & 0x1F;
        GLenum target = 0;
        scale[i][0] = scale[i][1] = 1.0f;
        kind[i] = NV2A_RCFP_NONE;
        if (mode == 4) {
            kind[i] = NV2A_RCFP_TEXCOORD;
            continue;
        }
        if (mode == 0 || mode == 5)
            continue;
        if (mode > 3)
            s_fp_approx_modes++;                /* dot-product / bump modes: a plain lookup */
        unit_set((int)i);
        target = bind_stage_tex(&d->tex[i], slot[i], cur, &scale[i][0], &scale[i][1]);
        kind[i] = target == GL_TEXTURE_RECTANGLE ? NV2A_RCFP_RECT
                : target == GL_TEXTURE_CUBE_MAP ? NV2A_RCFP_CUBE
                : target == GL_TEXTURE_3D ? NV2A_RCFP_3D
                : target ? NV2A_RCFP_2D : NV2A_RCFP_NONE;
    }
    unit_set(0);
    /* fog needs the vertex program's fog coordinate (SET_FOG_ENABLE, _MODE) */
    has_vp = d->xf.mode == NV2A_GPU_XF_PROGRAM && vp_will_run(d);
    fog = (has_vp && d->regs && d->regs[0x02A4 / 4]) ? (d->regs[0x029C / 4] & 0xFFFF) | NV2A_RCFP_FOG_ON
                                                      : 0;
    {
        /* the last draw's program when no state method changed in between
         * and the stages are sampled the same way */
        static uint32_t gen, last_fog;
        static uint8_t last_kind[4];
        static GlFp *last;
        if (d->state_gen && d->state_gen == gen && fog == last_fog && !memcmp(kind, last_kind, 4)) {
            fp = last;
        } else {
            fp = last = fp_get(d->combiner, kind, fog);
            gen = d->state_gen;
            last_fog = fog;
            memcpy(last_kind, kind, 4);
        }
    }
    if (!fp)
        return 0;
    {
        /* RECOMP_NV2A_GL_FP_MARK=a-b: draws through programs a..b (in the
         * order made) come out magenta; each program made is logged with its
         * stages (diagnosis: find a surface's combiners). */
        static int mark = -1;
        static uint32_t lo, hi;
        static GLuint magenta;
        static uint32_t logged;
        if (mark < 0) {
            const char *e = getenv("RECOMP_NV2A_GL_FP_MARK");
            mark = e != NULL && sscanf(e, "%u-%u", &lo, &hi) == 2;
        }
        if (mark && logged <= fp->index && logged < 256) {
            const Nv2aCombiner *rc = d->combiner;
            logged = fp->index + 1;
            fprintf(stderr, "  [NV2A-GL] combiner program %u: control %08X stages %08X final %08X/%08X "
                    "fog %X; t0 %02X %ux%u kind %u, t1 %02X %ux%u kind %u, t2 %02X kind %u, t3 %02X "
                    "kind %u -> %08X; t1 at %08X\n", fp->index, rc->control, rc->stage_program,
                    rc->final0, rc->final1, fog, d->tex[0].color, d->tex[0].width, d->tex[0].height,
                    kind[0], d->tex[1].color, d->tex[1].width, d->tex[1].height, kind[1],
                    d->tex[2].color, kind[2], d->tex[3].color, kind[3], cur->color_va,
                    d->tex[1].offset);
        }
        if (mark && fp->index >= lo && fp->index <= hi) {
            static const char txt[] = "!!ARBfp1.0\nMOV result.color, {1, 0, 1, 1};\nEND\n";
            if (!magenta) {
                p_glGenProgramsARB(1, &magenta);
                p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, magenta);
                p_glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB,
                                     (GLsizei)(sizeof txt - 1), txt);
            }
            glEnable(GL_FRAGMENT_PROGRAM_ARB);
            p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, magenta);
            return 1;
        }
    }
    glEnable(GL_FRAGMENT_PROGRAM_ARB);
    p_glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, fp->prog);
    s_last_fp = fp->index;
    {
        float p0 = 0.0f, p1 = 0.0f;
        uint32_t fogc = d->regs ? d->regs[0x02A8 / 4] : 0;      /* SET_FOG_COLOR */
        if (d->regs) {
            memcpy(&p0, &d->regs[0x09C0 / 4], 4);                /* SET_FOG_PARAMS */
            memcpy(&p1, &d->regs[0x09C4 / 4], 4);
        }
        nv2a_rcfp_locals(d->combiner, (const float (*)[2])scale, has_vp, fogc, p0, p1, loc);
    }
    for (i = 0; i < NV2A_RCFP_LOCALS; i++)
        p_glProgramLocalParameter4fvARB(GL_FRAGMENT_PROGRAM_ARB, i, loc[i]);
    s_fp_draws++;
    return 1;
}

static void fp_end(int on)
{
    if (on)
        glDisable(GL_FRAGMENT_PROGRAM_ARB);
}

/* ---- the combiners as NV_register_combiners -------------------------------
 * A GPU without ARB fragment programs but with NV_register_combiners(2) (the
 * GeForce3/4 Ti) has the NV2A's own combiner hardware: eight general stages
 * with the same inputs, input mappings, output scale/bias, dot products and
 * mux, per-stage constants and a final combiner computing D + mix(C, B, A)
 * with alpha from G. Each NV2A combiner word maps onto one call. What the PC
 * part cannot express is approximated and counted in the stats line: the LSB
 * mux, blue-to-alpha, complements in the final sum, final-combiner mappings
 * other than identity/invert, fog alpha outside the final A, a stage
 * coordinate scale on stages 1-3 (render targets sampled there), and texture
 * shader modes past a plain lookup (no NV_texture_shader set-up yet).
 * RECOMP_NV2A_GL_NVRC=0 keeps the stage-0 stand-in (diagnosis). */

#define GL_REGISTER_COMBINERS_NV           0x8522
#define GL_VARIABLE_A_NV                   0x8523
#define GL_VARIABLE_E_NV                   0x8527
#define GL_VARIABLE_F_NV                   0x8528
#define GL_VARIABLE_G_NV                   0x8529
#define GL_CONSTANT_COLOR0_NV              0x852A
#define GL_CONSTANT_COLOR1_NV              0x852B
#define GL_PRIMARY_COLOR_NV                0x852C
#define GL_SECONDARY_COLOR_NV              0x852D
#define GL_SPARE0_NV                       0x852E
#define GL_SPARE1_NV                       0x852F
#define GL_DISCARD_NV                      0x8530
#define GL_E_TIMES_F_NV                    0x8531
#define GL_SPARE0_PLUS_SECONDARY_COLOR_NV  0x8532
#define GL_PER_STAGE_CONSTANTS_NV          0x8535
#define GL_UNSIGNED_IDENTITY_NV            0x8536
#define GL_UNSIGNED_INVERT_NV              0x8537
#define GL_SCALE_BY_TWO_NV                 0x853E
#define GL_SCALE_BY_FOUR_NV                0x853F
#define GL_SCALE_BY_ONE_HALF_NV            0x8540
#define GL_BIAS_BY_NEGATIVE_ONE_HALF_NV    0x8541
#define GL_MAX_GENERAL_COMBINERS_NV        0x854D
#define GL_NUM_GENERAL_COMBINERS_NV        0x854E
#define GL_COLOR_SUM_CLAMP_NV              0x854F
#define GL_COMBINER0_NV                    0x8550
#define GL_TEXTURE_SHADER_NV               0x86DE
#define GL_SHADER_OPERATION_NV             0x86DF
#define GL_SHADER_CONSISTENT_NV            0x86DD
#define GL_PASS_THROUGH_NV                 0x86E6

typedef void (APIENTRY *PFNCOMBINERPARAMFV)(GLenum, const GLfloat *);
typedef void (APIENTRY *PFNCOMBINERPARAMI)(GLenum, GLint);
typedef void (APIENTRY *PFNCOMBINERINPUT)(GLenum, GLenum, GLenum, GLenum, GLenum, GLenum);
typedef void (APIENTRY *PFNCOMBINEROUTPUT)(GLenum, GLenum, GLenum, GLenum, GLenum, GLenum, GLenum,
                                           GLboolean, GLboolean, GLboolean);
typedef void (APIENTRY *PFNFINALCOMBINERINPUT)(GLenum, GLenum, GLenum, GLenum);
typedef void (APIENTRY *PFNCOMBINERSTAGEPARAMFV)(GLenum, GLenum, const GLfloat *);

static PFNCOMBINERPARAMFV      p_glCombinerParameterfvNV;
static PFNCOMBINERPARAMI       p_glCombinerParameteriNV;
static PFNCOMBINERINPUT        p_glCombinerInputNV;
static PFNCOMBINEROUTPUT       p_glCombinerOutputNV;
static PFNFINALCOMBINERINPUT   p_glFinalCombinerInputNV;
static PFNCOMBINERSTAGEPARAMFV p_glCombinerStageParameterfvNV;
static int s_nvrc_on = -1;
static GLint s_nvrc_max = 2;            /* general stages the GPU has */
static uint32_t s_nvrc_draws, s_nvrc_approx, s_nvrc_errors;
/* RECOMP_NV2A_GL_NVRC_DIAG=<seconds> (diagnosis): draws with a pass-through
 * stage show, in turn for that long each, 0 their own result, 1 texture 0,
 * 2 texture 1, 3 spare0 after the general stages (opaque); the phase is in
 * the screenshot's name. -1: off. */
static int s_nvrc_diag = -1;
static uint32_t s_nvrc_gen, s_nvrc_fog;  /* the set-up programmed last */
static int s_nvrc_have;
static Nv2aCombiner s_nvrc_set;         /* what the combiners hold, while s_nvrc_ok */
static int s_nvrc_ok;
static int s_nvrc_cpu_fast = -1;       /* RECOMP_NV2A_GL_NVRC_CPU_FAST=0: eager decoding */
static uint32_t s_nvrc_full, s_nvrc_const;  /* set-ups: whole, constants only */
/* What was last sent for each piece of the set-up (value | RC_SENT; 0 is
 * unknown). Most set-ups of a title share most of their inputs and outputs,
 * and each piece is a driver call. RECOMP_NV2A_GL_NVRC_DIFF=0 sends all. */
#define RC_SENT (1ull << 32)
static struct {
    uint64_t in[8][2][4], out[8][2], c0[8], c1[8], fin[7], fc0, fc1, num, sum_clamp;
} s_rc_sent;
static uint32_t s_rc_calls, s_rc_skipped, s_stage_reuse;
/* Calls of a 10 s report by kind. */
enum { RCK_IN = 0, RCK_OUT, RCK_CONST, RCK_FINAL, RCK_OTHER, RCK_N };
static uint32_t s_rc_kind[RCK_N], s_rc_dead;

static int rc_kind(const uint64_t *slot)
{
    const size_t k = (size_t)(slot - (const uint64_t *)&s_rc_sent);
    return k < 64 ? RCK_IN : k < 80 ? RCK_OUT : k < 96 ? RCK_CONST : k < 103 ? RCK_FINAL
           : k < 105 ? RCK_CONST : RCK_OTHER;
}

/* 1 when the piece has to be sent. */
static int rc_changed(uint64_t *slot, uint32_t v)
{
    if (*slot == (v | RC_SENT) && s_rc_diff) {
        s_rc_skipped++;
        return 0;
    }
    *slot = v | RC_SENT;
    s_rc_calls++;
    s_rc_kind[rc_kind(slot)]++;
    return 1;
}

static void nvrc_load(const char *ext)
{
    p_glCombinerParameterfvNV = (PFNCOMBINERPARAMFV)wglGetProcAddress("glCombinerParameterfvNV");
    p_glCombinerParameteriNV = (PFNCOMBINERPARAMI)wglGetProcAddress("glCombinerParameteriNV");
    p_glCombinerInputNV = (PFNCOMBINERINPUT)wglGetProcAddress("glCombinerInputNV");
    p_glCombinerOutputNV = (PFNCOMBINEROUTPUT)wglGetProcAddress("glCombinerOutputNV");
    p_glFinalCombinerInputNV = (PFNFINALCOMBINERINPUT)wglGetProcAddress("glFinalCombinerInputNV");
    p_glCombinerStageParameterfvNV =
        (PFNCOMBINERSTAGEPARAMFV)wglGetProcAddress("glCombinerStageParameterfvNV");
    {
        const char *e = getenv("RECOMP_NV2A_GL_NVRC");
        if (e && !strcmp(e, "emu") && s_fp && nvemu_load()) {
            /* what a GeForce3/4 draws, through a fragment program */
            p_glCombinerParameterfvNV = nvemu_CombinerParameterfv;
            p_glCombinerParameteriNV = nvemu_CombinerParameteri;
            p_glCombinerInputNV = nvemu_CombinerInput;
            p_glCombinerOutputNV = nvemu_CombinerOutput;
            p_glFinalCombinerInputNV = nvemu_FinalCombinerInput;
            p_glCombinerStageParameterfvNV = nvemu_CombinerStageParameterfv;
            s_nvemu = s_nvrc = s_nvts = 1;
            s_fp = 0;
            s_nvrc_max = 8;
            return;
        }
    }
    s_nvrc = p_glActiveTextureARB && has_ext(ext, "GL_NV_register_combiners")
             && has_ext(ext, "GL_NV_register_combiners2") && p_glCombinerParameterfvNV
             && p_glCombinerParameteriNV && p_glCombinerInputNV && p_glCombinerOutputNV
             && p_glFinalCombinerInputNV && p_glCombinerStageParameterfvNV;
    s_nvts = s_nvrc && has_ext(ext, "GL_NV_texture_shader");
    if (s_nvrc) {
        glGetIntegerv(GL_MAX_GENERAL_COMBINERS_NV, &s_nvrc_max);
        if (s_nvrc_max < 1)
            s_nvrc = 0;
        if (s_nvrc_max > 8)
            s_nvrc_max = 8;
    }
}

static GLenum nv_error(void) { return s_nvemu ? nvemu_error() : glGetError(); }

static void nv_cap(GLenum cap, int on)
{
    if (s_nvemu)
        nvemu_cap(cap, on);
    else if (on)
        glEnable(cap);
    else
        glDisable(cap);
}

/* What texture unit i looks up (NV_texture_shader). */
static void nv_shader_op(int i, GLint op)
{
    if (s_nvemu) {
        nvemu_shader_op(i, op);
        return;
    }
    if (s_ctx.shader_op[i] == op)
        return;
    unit_set(i);
    glTexEnvi(GL_TEXTURE_SHADER_NV, GL_SHADER_OPERATION_NV, op);
    s_shader_ops++;
    s_ctx.shader_op[i] = op;
}

/* The combiners (and the texture shader, the fog) on; they stay on from draw
 * to draw until something draws without them (fixed_function). */
static void nvrc_on(void)
{
    if (s_ctx.rc_on)
        return;
    nv_cap(GL_REGISTER_COMBINERS_NV, 1);
    nv_cap(GL_PER_STAGE_CONSTANTS_NV, 1);
    glEnable(GL_FOG);
    if (s_nvts)
        nv_cap(GL_TEXTURE_SHADER_NV, 1);
    s_ctx.rc_on = 1;
}

static void nvrc_off(void)
{
    uint32_t i;
    if (!s_ctx.rc_on)
        return;
    nv_cap(GL_REGISTER_COMBINERS_NV, 0);
    nv_cap(GL_PER_STAGE_CONSTANTS_NV, 0);
    glDisable(GL_FOG);
    if (s_nvts)
        nv_cap(GL_TEXTURE_SHADER_NV, 0);
    if (s_nvemu)
        nvemu_end();
    for (i = 1; i < 4; i++) {
        unit_set((int)i);
        unit_off();
    }
    unit_set(0);
    s_ctx.rc_on = 0;
    s_ctx.stages_gen = 0;
}

/* Whatever comes next draws with OpenGL's own pipeline: the vertex program,
 * the combiners and the buffers off. */
static void fixed_function(void)
{
    nvrc_off();
    if (s_ctx.vp_on)
        glDisable(GL_VERTEX_PROGRAM_ARB);
    s_ctx.vp_on = 0;
    if (s_ctx.arrays)
        arrays_set(0);
}

/* An NV2A register number as a combiner input; 0 (GL_ZERO) when the PC part
 * has no such input there. `where`: 0 general stage, 1 final A-D, 2 final
 * E/F/G. */
static GLenum nvrc_reg(uint32_t r, int where)
{
    switch (r) {
    case 1:  return GL_CONSTANT_COLOR0_NV;
    case 2:  return GL_CONSTANT_COLOR1_NV;
    case 3:  return GL_FOG;
    case 4:  return GL_PRIMARY_COLOR_NV;
    case 5:  return GL_SECONDARY_COLOR_NV;
    case 8: case 9: case 10: case 11: return GL_TEXTURE0_ARB + (r - 8);
    case 12: return GL_SPARE0_NV;
    case 13: return GL_SPARE1_NV;
    case 14: return where == 1 ? GL_SPARE0_PLUS_SECONDARY_COLOR_NV : 0;
    case 15: return where == 1 ? GL_E_TIMES_F_NV : 0;
    default: return 0;
    }
}

/* One general-stage input. */
static void nvrc_in(GLenum stage, GLenum portion, GLenum var, uint32_t byte)
{
    int alpha_bit;
    GLenum reg = s_nvrc_cpu_fast ? 0 : nvrc_reg(byte & 0xF, 0);

    if (!(byte & 0xF))
        byte &= 0xE0;                           /* zero: its colour or its alpha, the same */
    alpha_bit = (byte & 0x10) != 0;
    if (!rc_changed(&s_rc_sent.in[stage - GL_COMBINER0_NV][portion == GL_ALPHA]
                                 [var - GL_VARIABLE_A_NV], byte))
        return;
    if (s_nvrc_cpu_fast)
        reg = nvrc_reg(byte & 0xF, 0);
    {
    GLenum usage = portion == GL_ALPHA ? (alpha_bit ? GL_ALPHA : GL_BLUE)
                                       : (alpha_bit ? GL_ALPHA : GL_RGB);
    if (reg == GL_FOG && usage == GL_ALPHA) {
        reg = 0;                                /* the fog factor: final A only */
        s_nvrc_approx++;
    }
    if (!reg) {
        reg = GL_ZERO;
        if ((byte & 0xF) != 0)
            s_nvrc_approx++;
    }
    p_glCombinerInputNV(stage, portion, var, reg,
                        GL_UNSIGNED_IDENTITY_NV + ((byte >> 5) & 7), usage);
    }
}

static GLenum nvrc_out(uint32_t r)
{
    switch (r) {
    case 4:  return GL_PRIMARY_COLOR_NV;
    case 5:  return GL_SECONDARY_COLOR_NV;
    case 8: case 9: case 10: case 11: return GL_TEXTURE0_ARB + (r - 8);
    case 12: return GL_SPARE0_NV;
    case 13: return GL_SPARE1_NV;
    default: return GL_DISCARD_NV;
    }
}

/* One general-stage output word (fl = ocw >> 12). */
static void nvrc_output(GLenum stage, GLenum portion, uint32_t ocw)
{
    uint32_t fl = ocw >> 12;
    GLenum ab = 0, cd = 0, sum = 0;
    GLenum scale = GL_NONE, bias = GL_NONE;
    GLboolean abdot = portion == GL_RGB && (fl & 2), cddot = portion == GL_RGB && (fl & 1);

    if (!s_nvrc_cpu_fast) {
        ab = nvrc_out((ocw >> 4) & 0xF);
        cd = nvrc_out(ocw & 0xF);
        sum = nvrc_out((ocw >> 8) & 0xF);
    }
    if (!rc_changed(&s_rc_sent.out[stage - GL_COMBINER0_NV][portion == GL_ALPHA], ocw))
        return;
    if (s_nvrc_cpu_fast) {
        ab = nvrc_out((ocw >> 4) & 0xF);
        cd = nvrc_out(ocw & 0xF);
        sum = nvrc_out((ocw >> 8) & 0xF);
    }
    switch (fl & 0x38) {
    case 0x08: bias = GL_BIAS_BY_NEGATIVE_ONE_HALF_NV; break;
    case 0x10: scale = GL_SCALE_BY_TWO_NV; break;
    case 0x18: scale = GL_SCALE_BY_TWO_NV; bias = GL_BIAS_BY_NEGATIVE_ONE_HALF_NV; break;
    case 0x20: scale = GL_SCALE_BY_FOUR_NV; break;
    case 0x30: scale = GL_SCALE_BY_ONE_HALF_NV; break;
    default: break;
    }
    /* The NV2A writes ab, cd, then the sum: a later one to the same register
     * wins. The PC part refuses two outputs to one register. */
    if (sum != GL_DISCARD_NV && (abdot || cddot)) {
        sum = GL_DISCARD_NV;                    /* refused with a dot product */
        s_nvrc_approx++;
    }
    if (ab != GL_DISCARD_NV && (ab == cd || ab == sum))
        ab = GL_DISCARD_NV;
    if (cd != GL_DISCARD_NV && cd == sum)
        cd = GL_DISCARD_NV;
    if (portion == GL_RGB && (fl & 0xC0))
        s_nvrc_approx++;                        /* blue to alpha */
    p_glCombinerOutputNV(stage, portion, ab, cd, sum, scale, bias, abdot, cddot,
                         (fl & 4) ? GL_TRUE : GL_FALSE);
}

static void nvrc_final_send(GLenum var, uint32_t byte)
{
    int where = var <= GL_VARIABLE_A_NV + 3 ? 1 : 2;
    int alpha_bit = (byte & 0x10) != 0;
    uint32_t map = (byte >> 5) & 7;
    GLenum reg = nvrc_reg(byte & 0xF, where);
    GLenum usage = var == GL_VARIABLE_G_NV ? (alpha_bit ? GL_ALPHA : GL_BLUE)
                                           : (alpha_bit ? GL_ALPHA : GL_RGB);
    if (reg == GL_FOG && usage == GL_ALPHA && var != GL_VARIABLE_A_NV) {
        reg = 0;
        s_nvrc_approx++;
    }
    if ((reg == GL_E_TIMES_F_NV || reg == GL_SPARE0_PLUS_SECONDARY_COLOR_NV) && usage == GL_ALPHA) {
        reg = GL_ZERO;                          /* their alpha is 0, and not an input there */
    } else if (!reg) {
        reg = GL_ZERO;
        if ((byte & 0xF) != 0)
            s_nvrc_approx++;
    }
    if (map > 1) {
        map = 0;                                /* the final combiner maps only these */
        s_nvrc_approx++;
    }
    p_glFinalCombinerInputNV(var, reg, map ? GL_UNSIGNED_INVERT_NV : GL_UNSIGNED_IDENTITY_NV,
                             usage);
}

static int rc_final_slot(GLenum var)
{
    return var >= GL_VARIABLE_E_NV ? 4 + (int)(var - GL_VARIABLE_E_NV) : (int)(var - GL_VARIABLE_A_NV);
}

static void nvrc_final_in(GLenum var, uint32_t byte)
{
    if (rc_changed(&s_rc_sent.fin[rc_final_slot(var)], byte))
        nvrc_final_send(var, byte);
}

/* The set-up without a final combiner; a tag no byte value has. */
static void nvrc_final_plain(GLenum var, GLenum reg, GLenum usage)
{
    if (rc_changed(&s_rc_sent.fin[rc_final_slot(var)], 0x100))
        p_glFinalCombinerInputNV(var, reg, GL_UNSIGNED_IDENTITY_NV, usage);
}

static void nvrc_color(uint32_t argb, GLfloat o[4])
{
    o[0] = (float)((argb >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((argb >> 8) & 0xFF) / 255.0f;
    o[2] = (float)(argb & 0xFF) / 255.0f;
    o[3] = (float)(argb >> 24) / 255.0f;
}

/* The fog factor the NV2A computes from the fog coordinate, as GL fog (the
 * GL_FOG register's alpha); see nv2a_gl_rcfp.c for the NV2A's formulas.
 * Off: EXP with density 0, a factor of 1 whatever the coordinate. */
static void nvrc_fog(uint32_t fog, uint32_t fogc, float p0, float p1)
{
    GLfloat col[4];
    uint32_t m = fog & 0xFFFF;

    col[0] = (float)(fogc & 0xFF) / 255.0f;
    col[1] = (float)((fogc >> 8) & 0xFF) / 255.0f;
    col[2] = (float)((fogc >> 16) & 0xFF) / 255.0f;
    col[3] = 0.0f;
    glFogfv(GL_FOG_COLOR, col);
    if (!(fog & NV2A_RCFP_FOG_ON)) {
        glFogi(GL_FOG_MODE, GL_EXP);
        glFogf(GL_FOG_DENSITY, 0.0f);
    } else if (m == 0x800 || m == 0x802) {
        glFogi(GL_FOG_MODE, GL_EXP);            /* 2^(16 d p1) */
        glFogf(GL_FOG_DENSITY, -16.0f * p1 * 0.69314718f);
    } else if (m == 0x801 || m == 0x803) {
        glFogi(GL_FOG_MODE, GL_EXP2);           /* 2^(-32 (d p1)^2) */
        glFogf(GL_FOG_DENSITY, 4.7096285f * fabsf(p1));
    } else if (p1 != 0.0f) {
        float end = (p0 - 1.0f) * (-1.0f / p1); /* p0 + d p1 - 1 */
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_END, end);
        glFogf(GL_FOG_START, end + 1.0f / p1);
    } else {
        glFogi(GL_FOG_MODE, GL_EXP);
        glFogf(GL_FOG_DENSITY, 0.0f);
    }
}

/* What of a set-up its result depends on. The rest keeps what an earlier
 * set-up left there: a product no later stage reads, the other factor of a
 * zero, a constant nobody names. RECOMP_NV2A_GL_NVRC_LIVE=0 sends it too. */
typedef struct {
    uint8_t  in[8][2];                      /* stage, RGB / alpha: bit i is input A + i */
    uint32_t out[8][2];                     /* the output words, what nobody reads discarded */
    uint32_t c0, c1;                        /* stages whose constants are read */
    uint32_t fin;                           /* final inputs A-G */
    int      fc0, fc1, clamp;
} RcNeed;
static RcNeed s_rc_need;                /* of the set-up the combiners hold */
static int s_rc_live = -1;

/* A register read as an input byte names it: bit r its colour, bit 16 + r
 * its alpha. */
static uint32_t rc_reads(uint32_t byte)
{
    return 1u << ((byte & 0xF) + ((byte & 0x10) ? 16 : 0));
}

static void rc_needs(const Nv2aCombiner *rc, uint32_t n, RcNeed *o)
{
    uint32_t live = 0, s, i, p;

    memset(o, 0, sizeof *o);
    if (s_rc_live < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC_LIVE");
        s_rc_live = !(v && v[0] == '0');
    }
    if (!s_rc_live || !s_rc_diff) {
        memset(o, 0xFF, sizeof *o);
        for (s = 0; s < n; s++) {
            o->out[s][0] = rc->color_ocw[s];
            o->out[s][1] = rc->alpha_ocw[s];
        }
        return;
    }
    if (rc->final0 || rc->final1) {
        const uint64_t f = (uint64_t)rc->final0 << 32 | rc->final1;
        o->fin = 0x4F;                          /* A-D and G; E and F for their product */
        for (i = 0; i < 4; i++)
            if (((rc->final0 >> (8 * i)) & 0xF) == 15)
                o->fin |= 0x30;
        for (i = 0; i < 7; i++) {
            const uint32_t b = (uint32_t)(f >> (56 - 8 * i)) & 0xFF;
            if (!(o->fin >> i & 1))
                continue;
            live |= rc_reads(b);
            if ((b & 0xF) == 14)
                live |= 1u << 12 | 1u << 5, o->clamp = 1;   /* spare0 + v1 */
        }
        o->fc0 = (live & 0x00020002u) != 0;
        o->fc1 = (live & 0x00040004u) != 0;
    } else {
        live = 1u << 12 | 1u << 28;             /* spare0 is the result */
        o->fin = 0x7F;
    }
    for (s = n; s-- > 0;) {
        uint32_t reads = 0, written = 0;
        for (p = 0; p < 2; p++) {
            const uint32_t w = p ? rc->alpha_ocw[s] : rc->color_ocw[s];
            const uint32_t icw = p ? rc->alpha_icw[s] : rc->color_icw[s], fl = w >> 12;
            const uint32_t ab = nvrc_out((w >> 4) & 0xF) == GL_DISCARD_NV ? 0 : 1u << ((w >> 4) & 0xF);
            const uint32_t cd = nvrc_out(w & 0xF) == GL_DISCARD_NV ? 0 : 1u << (w & 0xF);
            uint32_t sum = nvrc_out((w >> 8) & 0xF) == GL_DISCARD_NV ? 0 : 1u << ((w >> 8) & 0xF);
            const uint32_t lv = p ? live >> 16 : live & 0xFFFF;
            uint32_t need;
            if (!p && (fl & 3))
                sum = 0;                        /* refused with a dot product */
            need = (lv & (ab | sum) ? 0x3u : 0) | (lv & (cd | sum) ? 0xCu : 0);
            if ((lv & sum) && (fl & 4))
                reads |= 1u << 28;              /* the multiplexer's choice */
            for (i = 0; i < 4; i += 2) {
                /* a zero makes the product zero whatever the other factor is */
                if ((need >> i & 1) && !((icw >> (24 - 8 * i)) & 0xEF))
                    need &= ~(2u << i);
                else if ((need >> i & 1) && !((icw >> (16 - 8 * i)) & 0xEF))
                    need &= ~(1u << i);
            }
            for (i = 0; i < 4; i++)
                if (need >> i & 1)
                    reads |= rc_reads((icw >> (24 - 8 * i)) & 0xFF);
            o->in[s][p] = (uint8_t)need;
            if (lv & (ab | cd | sum)) {
                uint32_t out = w;
                if (!(lv & ab))  out &= ~0x20F0u;       /* its register and dot flag */
                if (!(lv & cd))  out &= ~0x100Fu;
                if (!(lv & sum)) out &= ~0x4F00u;       /* and the multiplexer */
                o->out[s][p] = out;
            }
            written |= (ab | cd | sum) << (p ? 16 : 0);
        }
        if (reads & 0x00020002u)
            o->c0 |= 1u << s;
        if (reads & 0x00040004u)
            o->c1 |= 1u << s;
        live = (live & ~written) | reads;
    }
}

/* The combiners already hold rc's set-up: send the constants that differ. A
 * state change is mostly a texture or a constant, and a whole set-up is some
 * 40 calls. Returns 0 when the set-up itself differs. */
static int nvrc_reuse(const Nv2aCombiner *rc, uint32_t n)
{
    Nv2aCombiner *was = &s_nvrc_set;
    uint32_t flags = rc->control >> 8, s;
    GLfloat c[4];

    if (!s_nvrc_ok || rc->control != was->control || rc->final0 != was->final0 || rc->final1 != was->final1
        || memcmp(rc->color_icw, was->color_icw, sizeof rc->color_icw)
        || memcmp(rc->alpha_icw, was->alpha_icw, sizeof rc->alpha_icw)
        || memcmp(rc->color_ocw, was->color_ocw, sizeof rc->color_ocw)
        || memcmp(rc->alpha_ocw, was->alpha_ocw, sizeof rc->alpha_ocw))
        return 0;
    for (s = 0; s < n; s++) {
        uint32_t a = (flags & 0x010) ? s : 0, b = (flags & 0x100) ? s : 0;
        if ((s_rc_need.c0 >> s & 1) && rc_changed(&s_rc_sent.c0[s], rc->factor0[a])) {
            nvrc_color(rc->factor0[a], c);
            p_glCombinerStageParameterfvNV(GL_COMBINER0_NV + s, GL_CONSTANT_COLOR0_NV, c);
        }
        if ((s_rc_need.c1 >> s & 1) && rc_changed(&s_rc_sent.c1[s], rc->factor1[b])) {
            nvrc_color(rc->factor1[b], c);
            p_glCombinerStageParameterfvNV(GL_COMBINER0_NV + s, GL_CONSTANT_COLOR1_NV, c);
        }
    }
    if (s_rc_need.fc0 && rc_changed(&s_rc_sent.fc0, rc->final_c0)) {
        nvrc_color(rc->final_c0, c);
        p_glCombinerParameterfvNV(GL_CONSTANT_COLOR0_NV, c);
    }
    if (s_rc_need.fc1 && rc_changed(&s_rc_sent.fc1, rc->final_c1)) {
        nvrc_color(rc->final_c1, c);
        p_glCombinerParameterfvNV(GL_CONSTANT_COLOR1_NV, c);
    }
    /* The setup words compared above are equal. Constant values have their
     * own cache in s_rc_sent. */
    if (!s_nvrc_cpu_fast)
        *was = *rc;
    s_nvrc_const++;
    return 1;
}

/* Set-ups the driver has accepted once need no error check again: a check
 * costs a round into the driver. Keyed by the words that shape the calls. */
#define RC_KNOWN 256u
typedef struct {
    uint32_t n, control, final0, final1, icw[8], aicw[8], ocw[8], aocw[8];
    RcNeed need;
} RcKnown;
static RcKnown s_rc_known[RC_KNOWN];
static int s_rc_need_cache = -1;

static uint32_t rc_slot(const Nv2aCombiner *rc, uint32_t n)
{
    uint32_t h = rc->control ^ rc->final0 * 31u ^ rc->final1 * 131u, s;
    for (s = 0; s < n; s++) {
        h = (h ^ rc->color_icw[s]) * 16777619u;
        h = (h ^ rc->alpha_icw[s]) * 16777619u;
        h = (h ^ rc->color_ocw[s] ^ rc->alpha_ocw[s] << 7) * 16777619u;
    }
    return (h ^ h >> 15) & (RC_KNOWN - 1);
}

static int rc_known(const RcKnown *entry, const Nv2aCombiner *rc, uint32_t n)
{
    return n && entry->n == n && entry->control == rc->control
           && entry->final0 == rc->final0 && entry->final1 == rc->final1
           && !memcmp(entry->icw, rc->color_icw, n * 4)
           && !memcmp(entry->aicw, rc->alpha_icw, n * 4)
           && !memcmp(entry->ocw, rc->color_ocw, n * 4)
           && !memcmp(entry->aocw, rc->alpha_ocw, n * 4);
}

static void rc_remember(RcKnown *entry, const Nv2aCombiner *rc, uint32_t n)
{
    entry->n = n;
    entry->control = rc->control;
    entry->final0 = rc->final0;
    entry->final1 = rc->final1;
    memcpy(entry->icw, rc->color_icw, n * 4);
    memcpy(entry->aicw, rc->alpha_icw, n * 4);
    memcpy(entry->ocw, rc->color_ocw, n * 4);
    memcpy(entry->aocw, rc->alpha_ocw, n * 4);
    entry->need = s_rc_need;
}

/* Bind the stages and program the combiners for the draw; returns 1 when in
 * use, with stage 0's coordinate scale in *su, *sv. */
static Nv2aGpuTexture s_stage_tex[4];   /* the stages as bound, while s_ctx.stages_gen */
static uint32_t s_stage_prog, s_stage_slot[4];

static int nvrc_begin(const Nv2aGpuDraw *d, const GlTarget *cur, float *su, float *sv)
{
    const Nv2aCombiner *rc = d->combiner;
    const uint32_t gen = regs_key(d);
    uint32_t i, s, n, flags, fog;
    int has_vp, known;
    RcKnown *entry;

    if (s_nvrc_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC");
        s_nvrc_on = s_nvrc && !(v && v[0] == '0');
    }
    if (!s_nvrc_on || !d->combiner_active || !rc)
        return 0;
    if (gen && gen == s_ctx.stages_gen && s_ctx.stages_epoch == guest_dirty_epoch()
        && s_ctx.stages_frame == s_frame_no && s_ctx.stages_t == cur) {
        /* the last draw's stages: no state and no tracked memory changed */
    } else if (s_rc_diff && s_ctx.stages_gen && s_ctx.stages_epoch == guest_dirty_epoch()
               && s_ctx.stages_frame == s_frame_no && s_ctx.stages_t == cur
               && s_stage_prog == rc->stage_program && same_words(s_stage_tex, d->tex, sizeof s_stage_tex)) {
        s_ctx.stages_gen = gen;                 /* other state changed, the textures did not */
        s_stage_reuse++;
    } else {
        uint32_t epoch = guest_dirty_epoch();
        /* a stage whose texture and mode did not change stays as it is */
        int keep = s_rc_diff && s_ctx.stages_gen && s_ctx.stages_epoch == epoch
                   && s_ctx.stages_frame == s_frame_no && s_ctx.stages_t == cur;
        uint32_t had = s_scaled, slot[4];
        stage_slots(d, rc->stage_program, slot);
again:
        s_scaled = 0;
        for (i = 0; i < 4; i++) {
            uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
            GLenum target = 0;
            float u = 1.0f, v = 1.0f;
            if (keep && slot[i] == s_stage_slot[i] && mode == ((s_stage_prog >> (5 * i)) & 0x1F)
                && same_words(&s_stage_tex[i], &d->tex[i], sizeof s_stage_tex[i])) {
                s_scaled |= had & (1u << i);
                continue;
            }
            if (mode == 4 && s_nvts) {
                /* PASSTHRU: the coordinates, clamped, as the stage's colour */
                nv_shader_op((int)i, GL_PASS_THROUGH_NV);
            } else {
                if (mode != 0 && mode != 5) {
                    if (mode > 3)
                        s_fp_approx_modes++;    /* dot product, bump: a lookup */
                    unit_set((int)i);
                    target = bind_stage_tex(&d->tex[i], slot[i], cur, &u, &v);
                }
                if (s_nvts) {
                    nv_shader_op((int)i, target ? (GLint)target : GL_NONE);
                } else {
                    unit_set((int)i);
                    unit_off();
                    if (target)
                        unit_on(target);
                }
            }
            s_stage_scale[i][0] = u;
            s_stage_scale[i][1] = v;
            if (i && (u != 1.0f || v != 1.0f))
                s_scaled |= 1u << i;
        }
        if (keep && !s_ctx.stages_gen) {        /* binding one undid another */
            keep = 0;
            goto again;
        }
        unit_set(0);
        memcpy(s_stage_tex, d->tex, sizeof s_stage_tex);
        s_stage_prog = rc->stage_program;
        memcpy(s_stage_slot, slot, sizeof s_stage_slot);
        s_ctx.stages_gen = gen;
        s_ctx.stages_epoch = epoch;
        s_ctx.stages_frame = s_frame_no;
        s_ctx.stages_t = cur;
    }
    *su = s_stage_scale[0][0];
    *sv = s_stage_scale[0][1];
    nvrc_on();
    has_vp = d->xf.mode == NV2A_GPU_XF_PROGRAM && vp_will_run(d);
    fog = (has_vp && d->regs && d->regs[0x02A4 / 4]) ? (d->regs[0x029C / 4] & 0xFFFF) | NV2A_RCFP_FOG_ON
                                                      : 0;
    {
        if (s_nvrc_have && gen && gen == s_nvrc_gen && fog == s_nvrc_fog) {
            s_nvrc_draws++;
            return 1;
        }
        s_nvrc_gen = gen;
        s_nvrc_fog = fog;
        s_nvrc_have = 1;
    }
    {
        static uint32_t fog_was[4];
        static int fog_ok;
        uint32_t now[4];
        float p0 = 0.0f, p1 = 0.0f;
        uint32_t fogc = d->regs ? d->regs[0x02A8 / 4] : 0;      /* SET_FOG_COLOR */
        if (d->regs) {
            memcpy(&p0, &d->regs[0x09C0 / 4], 4);                /* SET_FOG_PARAMS */
            memcpy(&p1, &d->regs[0x09C4 / 4], 4);
        }
        now[0] = fog;
        now[1] = fogc;
        memcpy(&now[2], &p0, 4);
        memcpy(&now[3], &p1, 4);
        if (!fog_ok || memcmp(now, fog_was, sizeof now))
            nvrc_fog(fog, fogc, p0, p1);
        memcpy(fog_was, now, sizeof now);
        fog_ok = 1;
    }
    n = rc->control & 0xFF;
    flags = rc->control >> 8;
    if (n > 8)
        n = 8;
    if (n > (uint32_t)s_nvrc_max) {
        n = (uint32_t)s_nvrc_max;
        s_nvrc_approx++;
    }
    if (nvrc_reuse(rc, n)) {
        s_nvrc_draws++;
        return 1;
    }
    s_nvrc_full++;
    s_nvrc_ok = 0;
    if (s_rc_diff < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC_DIFF");
        s_rc_diff = !(v && v[0] == '0');
    }
    if (s_nvrc_cpu_fast < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC_CPU_FAST");
        s_nvrc_cpu_fast = !(v && v[0] == '0');
    }
    if (s_rc_need_cache < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC_NEED_CACHE");
        s_rc_need_cache = !(v && v[0] == '0');
    }
    entry = &s_rc_known[rc_slot(rc, n)];
    known = rc_known(entry, rc, n);
    /* The liveness analysis depends only on the exact program words in
     * this key and the process-wide liveness/diff switches. */
    if (s_rc_need_cache && known)
        s_rc_need = entry->need;
    else
        rc_needs(rc, n, &s_rc_need);
    if (!known && s_nvemu)
        while (nv_error() != GL_NO_ERROR)
            ;
    else if (!known)
        gl_error_clear("a combiner set-up");
    if ((rc->color_ocw[0] | rc->alpha_ocw[0]) && !(flags & 1))
        for (s = 0; s < n; s++)
            if (((rc->color_ocw[s] | rc->alpha_ocw[s]) >> 12) & 4)
                s_nvrc_approx++;                /* LSB mux: the PC part has MSB only */
    if (rc_changed(&s_rc_sent.num, n ? n : 1))
        p_glCombinerParameteriNV(GL_NUM_GENERAL_COMBINERS_NV, n ? (GLint)n : 1);
    if (!n) {
        /* No general stage: r0 keeps (0, 0, 0, texture 0's alpha); one stage
         * that writes zero to spare0's colour. */
        GLenum st = GL_COMBINER0_NV;
        p_glCombinerInputNV(st, GL_RGB, GL_VARIABLE_A_NV, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glCombinerInputNV(st, GL_RGB, GL_VARIABLE_A_NV + 1, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glCombinerOutputNV(st, GL_RGB, GL_SPARE0_NV, GL_DISCARD_NV, GL_DISCARD_NV, GL_NONE,
                             GL_NONE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glCombinerOutputNV(st, GL_ALPHA, GL_DISCARD_NV, GL_DISCARD_NV, GL_DISCARD_NV, GL_NONE,
                             GL_NONE, GL_FALSE, GL_FALSE, GL_FALSE);
        memset(s_rc_sent.in[0], 0, sizeof s_rc_sent.in[0]);
        memset(s_rc_sent.out[0], 0, sizeof s_rc_sent.out[0]);
    }
    for (s = 0; s < n; s++) {
        GLenum st = GL_COMBINER0_NV + s;
        uint32_t icw = rc->color_icw[s], aicw = rc->alpha_icw[s];
        GLfloat c[4];
        uint32_t f0 = rc->factor0[(flags & 0x010) ? s : 0], f1 = rc->factor1[(flags & 0x100) ? s : 0];
        if ((s_rc_need.c0 >> s & 1) && rc_changed(&s_rc_sent.c0[s], f0)) {
            nvrc_color(f0, c);
            p_glCombinerStageParameterfvNV(st, GL_CONSTANT_COLOR0_NV, c);
        }
        if ((s_rc_need.c1 >> s & 1) && rc_changed(&s_rc_sent.c1[s], f1)) {
            nvrc_color(f1, c);
            p_glCombinerStageParameterfvNV(st, GL_CONSTANT_COLOR1_NV, c);
        }
        for (i = 0; i < 4; i++) {
            if (s_rc_need.in[s][0] >> i & 1)
                nvrc_in(st, GL_RGB, GL_VARIABLE_A_NV + i, (icw >> (24 - 8 * i)) & 0xFF);
            else
                s_rc_dead++;
            if (s_rc_need.in[s][1] >> i & 1)
                nvrc_in(st, GL_ALPHA, GL_VARIABLE_A_NV + i, (aicw >> (24 - 8 * i)) & 0xFF);
            else
                s_rc_dead++;
        }
        nvrc_output(st, GL_RGB, s_rc_need.out[s][0]);
        nvrc_output(st, GL_ALPHA, s_rc_need.out[s][1]);
    }
    {
        GLfloat c[4];
        if (s_rc_need.fc0 && rc_changed(&s_rc_sent.fc0, rc->final_c0)) {
            nvrc_color(rc->final_c0, c);
            p_glCombinerParameterfvNV(GL_CONSTANT_COLOR0_NV, c);
        }
        if (s_rc_need.fc1 && rc_changed(&s_rc_sent.fc1, rc->final_c1)) {
            nvrc_color(rc->final_c1, c);
            p_glCombinerParameterfvNV(GL_CONSTANT_COLOR1_NV, c);
        }
    }
    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1;
        if (f1 & 0x60)
            s_nvrc_approx++;                    /* complements in the v1 + r0 sum */
        if (s_rc_need.clamp && rc_changed(&s_rc_sent.sum_clamp, f1 & 0x80))
            p_glCombinerParameteriNV(GL_COLOR_SUM_CLAMP_NV, (f1 & 0x80) ? GL_TRUE : GL_FALSE);
        for (i = 0; i < 4; i++)
            nvrc_final_in(GL_VARIABLE_A_NV + i, (f0 >> (24 - 8 * i)) & 0xFF);
        if (s_rc_need.fin & 0x30) {
            nvrc_final_in(GL_VARIABLE_E_NV, (f1 >> 24) & 0xFF);
            nvrc_final_in(GL_VARIABLE_F_NV, (f1 >> 16) & 0xFF);
        }
        nvrc_final_in(GL_VARIABLE_G_NV, (f1 >> 8) & 0xFF);
    } else {
        /* No final combiner: the output is r0. */
        nvrc_final_plain(GL_VARIABLE_A_NV, GL_ZERO, GL_RGB);
        nvrc_final_plain(GL_VARIABLE_A_NV + 1, GL_ZERO, GL_RGB);
        nvrc_final_plain(GL_VARIABLE_A_NV + 2, GL_ZERO, GL_RGB);
        nvrc_final_plain(GL_VARIABLE_A_NV + 3, GL_SPARE0_NV, GL_RGB);
        nvrc_final_plain(GL_VARIABLE_G_NV, GL_SPARE0_NV, GL_ALPHA);
    }
    {
        GLenum e = known ? GL_NO_ERROR : nv_error();
        if (e != GL_NO_ERROR) {
            if (s_nvrc_errors++ < 8)
                fprintf(stderr, "  [NV2A-GL] register combiners refused (GL error %04X): control "
                        "%08X stages %08X final %08X/%08X icw0 %08X/%08X ocw0 %08X/%08X\n", e,
                        rc->control, rc->stage_program, rc->final0, rc->final1, rc->color_icw[0],
                        rc->alpha_icw[0], rc->color_ocw[0], rc->alpha_ocw[0]);
            nvrc_off();
            memset(&s_rc_sent, 0, sizeof s_rc_sent);
            s_scaled = 0;
            s_nvrc_have = 0;                    /* not the last draw's set-up any more */
            return 0;
        }
        if (!known)
            rc_remember(entry, rc, n);
        s_nvrc_set = *rc;
        s_nvrc_ok = 1;
    }
    {
        static DWORD diag_ms, diag_t0;
        static int diag_init;
        uint32_t k, pass = 0;
        if (!diag_init) {
            const char *v = getenv("RECOMP_NV2A_GL_NVRC_DIAG");
            diag_init = 1;
            diag_ms = v && atoi(v) > 0 ? (DWORD)atoi(v) * 1000u : 0;
            diag_t0 = GetTickCount();
        }
        if (diag_ms) {
            s_nvrc_diag = (int)(((GetTickCount() - diag_t0) / diag_ms) & 3);
            for (k = 0; k < 4; k++)
                if (((rc->stage_program >> (5 * k)) & 0x1F) == 4)
                    pass = 1;
            if (pass && s_nvrc_diag) {
                GLenum src = s_nvrc_diag == 1 ? GL_TEXTURE0_ARB
                             : s_nvrc_diag == 2 ? GL_TEXTURE0_ARB + 1 : GL_SPARE0_NV;
                p_glFinalCombinerInputNV(GL_VARIABLE_A_NV, GL_ZERO, GL_UNSIGNED_INVERT_NV, GL_RGB);
                p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 1, src, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
                p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 2, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
                p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 3, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
                p_glFinalCombinerInputNV(GL_VARIABLE_G_NV, GL_ZERO, GL_UNSIGNED_INVERT_NV, GL_ALPHA);
                memset(&s_rc_sent, 0, sizeof s_rc_sent);
                s_nvrc_have = s_nvrc_ok = 0;    /* the next draw sets the final combiner again */
            }
        }
    }
    s_nvrc_draws++;
    return 1;
}

/* ---- the back end ---------------------------------------------------------- */

/* RECOMP_NV2A_GL_TRACE=<hex address>[:frame | :@seconds]: every clear and
 * draw into that target during that frame (default 2000), or during the
 * first frame that starts that many seconds after the first draw, with its
 * state and the target's centre pixel after it (diagnosis). */
static int trace_on(uint32_t va)
{
    static int on = -1;
    static unsigned long tva, tframe = 2000, tsecs;
    static DWORD t0;
    static uint32_t lines;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_TRACE");
        on = e != NULL;
        if (e) {
            char *end;
            tva = strtoul(e, &end, 16);
            if (end[0] == ':' && end[1] == '@') {
                tsecs = strtoul(end + 2, NULL, 10);
                tframe = 0;
            } else if (*end == ':') {
                tframe = strtoul(end + 1, NULL, 10);
            }
        }
        t0 = GetTickCount();
    }
    if (on && !tframe && GetTickCount() - t0 >= tsecs * 1000u)
        tframe = s_frame_no + 1;
    return on && tframe && va == (uint32_t)tva && s_frame_no == tframe && lines++ < 400;
}

static uint32_t centre_pixel(const GlTarget *t)
{
    uint32_t c = 0;
    glReadPixels((GLint)((uint64_t)t->width * t->tw / t->pw / 2), (GLint)((uint64_t)t->height * t->th / t->ph / 2), 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &c);
    return c;
}

/* RECOMP_NV2A_GL_CLEAR=quad|clear: how a clear is made. A quad by default on
 * pbuffers: a GeForce4's driver took 13 ms or more for each glClear there,
 * nearly all of it CPU, about a fifth of the time in a race. */
static int clear_by_quad(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_CLEAR");
        mode = e && !strcmp(e, "quad") ? 1 : e && !strcmp(e, "clear") ? 0 : !s_fbo;
        fprintf(stderr, "  [NV2A-GL] clears by %s\n", mode ? "quad" : "glClear");
    }
    return mode;
}

/* The clear as a quad over its rectangle, the scissor and the colour mask set
 * by the caller. Every draw sets the state it needs (apply_state), so only
 * what no draw touches is put back. */
static void clear_quad(const Nv2aGpuClear *c, GLbitfield bits, double depth)
{
    fixed_function();
    unit_set(0);
    unit_off();
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    if (!(bits & GL_COLOR_BUFFER_BIT))
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    if (bits & GL_DEPTH_BUFFER_BIT) {
        glEnable(GL_DEPTH_TEST);                /* writes need the test on */
        glDepthFunc(GL_ALWAYS);
        glDepthMask(GL_TRUE);
        glDepthRange(depth, depth);             /* exact, and never clipped */
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (bits & GL_STENCIL_BUFFER_BIT) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_ALWAYS, (GLint)(c->zstencil & 0xFF), 0xFF);
        glStencilMask(0xFF);
        glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    glColor4ub((GLubyte)(c->argb >> 16), (GLubyte)(c->argb >> 8), (GLubyte)c->argb, (GLubyte)(c->argb >> 24));
    glBegin(GL_QUADS);
    glVertex3f((float)c->x0, (float)c->y0, 0.5f);
    glVertex3f((float)c->x1, (float)c->y0, 0.5f);
    glVertex3f((float)c->x1, (float)c->y1, 0.5f);
    glVertex3f((float)c->x0, (float)c->y1, 0.5f);
    glEnd();
    glDepthRange(0.0, 1.0);
}

static void gl_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *rs, const Nv2aGpuClear *c)
{
    GlTarget *t;
    GLbitfield bits = 0;
    double depth = 1.0;
    (void)rs;
    queue_flush();
    s_same.ok = 0;
    if (!s || !c || (t = target_get(s)) == NULL || !target_draw_on(t))
        return;
    s_clears++;
    if (c->x1 <= c->x0 || c->y1 <= c->y0)
        return;
    scissor_on(c->x0, c->y0, c->x1 - c->x0, c->y1 - c->y0);
    s_ctx.state_ok = 0;                         /* masks and the rest change below */
    if (c->flags & 0xF0) {
        glColorMask((c->flags & 0x10) != 0, (c->flags & 0x20) != 0, (c->flags & 0x40) != 0,
                    (c->flags & 0x80) != 0);
        glClearColor((float)((c->argb >> 16) & 0xFF) / 255.0f, (float)((c->argb >> 8) & 0xFF) / 255.0f,
                     (float)(c->argb & 0xFF) / 255.0f, (float)(c->argb >> 24) / 255.0f);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if ((c->flags & 0x1) && t->zeta_va) {
        glDepthMask(GL_TRUE);
        depth = t->zeta_format == 1 ? (double)(c->zstencil & 0xFFFF) / 65535.0
                                    : (double)(c->zstencil >> 8) / 16777215.0;
        glClearDepth(depth);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if ((c->flags & 0x2) && t->zeta_va && t->zeta_format == 2) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(c->zstencil & 0xFF));
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    if (bits) {
        GLC_BEGIN();
        if (bits & GL_COLOR_BUFFER_BIT) {
            t->drawn = ++s_clock;
            t->drawn_frame = s_frame_no;
            if (t->cube)
                t->cube->drawn_frame = s_frame_no;
        }
        if (clear_by_quad())
            clear_quad(c, bits, depth);
        else
            glClear(bits);
        GLC_END(GLC_CLEAR);
    }
    scissor_off();
    if (check_now())
        check_after(t, NULL, "clear after draw");
    if (trace_on(s->color_va))
        fprintf(stderr, "  [GL-TRACE] clear flags %02X argb %08X z/s %08X rect %u,%u-%u,%u zeta %08X "
                "-> centre %08X\n", c->flags, c->argb, c->zstencil, c->x0, c->y0, c->x1, c->y1,
                s->zeta_va, centre_pixel(t));
}

static void trace_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d, const GlTarget *t,
                       const char *path, int fp)
{
    const Nv2aRenderState *r = d->state;
    if (!trace_on(s->color_va))
        return;
    fprintf(stderr, "  [GL-TRACE] draw %s prim %u idx %u fp %d#%u zeta %08X; depth %u/%X/w%u blend %u "
            "%X/%X/%X mask %08X atest %u/%X/%u stencil %u; tex %08X %08X %08X %08X; vp %08X -> centre %08X\n",
            path, d->primitive, d->index_count, fp, s_last_fp, s->zeta_va,
            r ? r->depth_test_enable : 0, r ? r->depth_func : 0, r ? r->depth_write : 0,
            r ? r->blend_enable : 0, r ? r->blend_src : 0, r ? r->blend_dst : 0, r ? r->blend_eq : 0,
            r ? r->color_mask : 0, r ? r->alpha_test_enable : 0, r ? r->alpha_func : 0,
            r ? r->alpha_ref : 0, r ? r->stencil_enable : 0, d->tex[0].offset, d->tex[1].offset,
            d->tex[2].offset, d->tex[3].offset,
            d->xf.program ? nv2a_vs11_hash(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start) : 0u,
            centre_pixel(t));
}

/* ---- why a part of the picture is black -----------------------------------
 * RECOMP_NV2A_GL_CHECK=1 (with RECOMP_NV2A_GL_SHOTS): a shot with a black
 * patch in it has the next frame followed at a point of the patch. Every
 * clear and draw that changes the point is on the log with its textures,
 * and each texture and buffer the frame uses is read back from the card and
 * compared with the guest's memory. So the log says whether the patch is
 * drawn at all, by what, and whether what the card holds is what the title
 * has. A frame of some seconds on an old PC; at most CHECK_MAX of them
 * (frames of a few draws, a film or a loading picture, do not count).
 * =2: after every shot, at a fixed point when nothing is black. */
#define CHECK_MAX 30
typedef void (APIENTRY *PFNGETCTEX)(GLenum, GLint, void *);
typedef void (APIENTRY *PFNGETBUFSUB)(GLenum, ptrdiff_t, ptrdiff_t, void *);
static PFNGETCTEX p_glGetCompressedTexImage;
static PFNGETBUFSUB p_glGetBufferSubData;
static struct {
    int      on;                        /* -1 not asked yet */
    uint32_t frame, done;               /* the frame followed */
    float    x, y;                      /* the point, as parts of the picture */
    uint32_t last[MAX_TARGETS];         /* what it showed, by target */
    uint32_t draws, changes, textures, buffers, wrong;
} s_chk = { -1 };

static int check_now(void)
{
    return s_chk.on > 0 && s_chk.frame && s_chk.frame == s_frame_no;
}

/* The longest black run in the middle of the picture that has black above
 * and below it, and picture beside it. */
static void check_shot(const uint32_t *img, uint32_t w, uint32_t h)
{
    uint32_t x, y, best = 0, bx = 0, by = 0;
    static uint32_t last_frame;

    if (s_chk.on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_CHECK");
        s_chk.on = e && e[0] >= '1' && e[0] <= '2' ? e[0] - '0' : 0;
        p_glGetCompressedTexImage = (PFNGETCTEX)wglGetProcAddress("glGetCompressedTexImageARB");
        p_glGetBufferSubData = (PFNGETBUFSUB)wglGetProcAddress("glGetBufferSubDataARB");
    }
    if (s_chk.on <= 0 || s_chk.done >= CHECK_MAX || (last_frame && s_frame_no - last_frame < 60))
        return;
#define BLACK(X, Y) (!(img[(size_t)(Y) * w + (X)] & 0xFFFFFF))
    for (y = h / 5; y < h * 9 / 10; y += 3) {
        uint32_t run = 0, total = 0, row = 0, rx = 0;
        for (x = 0; x < w; x++) {
            if (!BLACK(x, y)) {
                run = 0;
                continue;
            }
            total++;
            if (++run > row) {
                row = run;
                rx = x - run / 2;
            }
        }
        if (row < w / 24 || row <= best || total > w * 95 / 100)
            continue;
        if (BLACK(rx, y - 4) && BLACK(rx, y + 4) && BLACK(rx - 4, y) && BLACK(rx + 4, y)) {
            best = row;
            bx = rx;
            by = y;
        }
    }
#undef BLACK
    if (!best && s_chk.on == 2) {
        bx = w / 2;
        by = h * 3 / 4;
    } else if (!best) {
        return;
    }
    last_frame = s_frame_no;
    s_chk.frame = s_frame_no + 1;
    s_chk.x = ((float)bx + 0.5f) / (float)w;
    s_chk.y = ((float)by + 0.5f) / (float)h;
    s_chk.draws = s_chk.changes = s_chk.textures = s_chk.buffers = s_chk.wrong = 0;
    memset(s_chk.last, 0xFF, sizeof s_chk.last);
    fprintf(stderr, "  [GL-CHECK] black patch of %u pixels at %u,%u of the shot: frame %u is followed there\n",
            best, bx, by, s_chk.frame);
}

/* The cached image bound on unit `i`; NULL for one of the title's targets. */
static GlTex *check_bound(int i)
{
    uint32_t k;
    for (k = 0; k < TEXCACHE; k++)
        if (s_tc[k].tex && s_tc[k].tex == s_ctx.tex[i] && s_tc[k].target == s_ctx.target[i])
            return &s_tc[k];
    return NULL;
}

/* The texture on unit `i`, against the guest's memory. */
static void check_texture(int i)
{
    static uint8_t *tmp;
    static uint32_t cap;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    GLint w = 0, h = 0, z = 1, bound = 0, fine = 1;
    uint32_t k, n, zero = 1, differ = 0;
    GlTex *e = check_bound(i);

    if (!e || (e->target != GL_TEXTURE_2D && e->target != GL_TEXTURE_3D) || e->checked == s_frame_no)
        return;
    e->checked = s_frame_no;
    s_chk.textures++;
    unit_set(i);
    glGetIntegerv(e->target == GL_TEXTURE_3D ? GL_TEXTURE_BINDING_3D : GL_TEXTURE_BINDING_2D, &bound);
    glGetTexLevelParameteriv(e->target, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(e->target, 0, GL_TEXTURE_HEIGHT, &h);
    if (e->target == GL_TEXTURE_3D)
        glGetTexLevelParameteriv(e->target, 0, GL_TEXTURE_DEPTH, &z);
    if (s_nvts && !s_nvemu)
        glGetTexEnviv(GL_TEXTURE_SHADER_NV, GL_SHADER_CONSISTENT_NV, &fine);
    n = e->bytes;
    if (e->target == GL_TEXTURE_2D && p_glGetCompressedTexImage && n && n == (uint32_t)w * (uint32_t)h / (((e->key[1] >> 8) & 0x7F) == 0x0C ? 2 : 1)) {
        const uint8_t *g = mem + e->key[0];
        if (n > cap) {
            uint8_t *t = (uint8_t *)realloc(tmp, n);
            if (!t)
                return;
            tmp = t;
            cap = n;
        }
        memset(tmp, 0x55, n);
        p_glGetCompressedTexImage(GL_TEXTURE_2D, 0, tmp);
        for (k = 0; k < n; k++) {
            differ += tmp[k] != g[k];
            zero &= !g[k];
        }
    } else {
        zero = 0;
    }
    /* a volume by its size alone; its depth is the format's top four bits */
    if (differ || zero || !fine || (GLuint)bound != e->tex || (uint32_t)w != (e->key[2] & 0xFFFF)
        || (e->target == GL_TEXTURE_3D && ((uint32_t)h != e->key[2] >> 16 || (uint32_t)z != 1u << (e->key[1] >> 28)))) {
        s_chk.wrong++;
        fprintf(stderr, "  [GL-CHECK] texture %08X format %08X %ux%u on unit %d: %u of %u bytes are not the "
                "guest's%s%s, the card has %dx%dx%d, bound %d for %u, shader %s; filled in frame %u, %s, now %s\n",
                e->key[0], e->key[1], e->key[2] & 0xFFFF, e->key[2] >> 16, i, differ, n,
                zero ? " (the guest's are all zero)" : "",
                e->target == GL_TEXTURE_3D ? " (a volume's are not compared)" : "", w, h, z, bound, e->tex,
                fine ? "consistent" : "NOT CONSISTENT", e->frame, e->watched ? "watched" : "not watched",
                guest_dirty_changed(mem + e->key[0], e->span ? e->span : 1, e->sig) ? "written since" : "not written since");
    }
}

/* The buffer bound, against the arrays it was filled from. */
static void check_buffer(const Nv2aGpuDraw *d)
{
    static uint8_t *tmp;
    static uint32_t cap;
    uint32_t i, k;
    const GlVb *e = s_draw_vb;

    if (!e || !p_glGetBufferSubData)
        return;
    vbo_bind(e->buf);
    s_chk.buffers++;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        uint32_t n, off = 0, differ = 0;
        if (!((e->inputs & e->native) >> i & 1))
            continue;
        n = (e->count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size);
        if (n > cap) {
            uint8_t *t = (uint8_t *)realloc(tmp, n);
            if (!t)
                return;
            tmp = t;
            cap = n;
        }
        memset(tmp, 0x55, n);
        p_glGetBufferSubData(GL_ARRAY_BUFFER_ARB, (ptrdiff_t)e->at[i], (ptrdiff_t)n, tmp);
        for (k = 0; k < n; k++)
            if (tmp[k] != at->data[k] && !differ++)
                off = k;
        if (differ) {
            s_chk.wrong++;
            fprintf(stderr, "  [GL-CHECK] buffer %u (%u KB, %u vertices, filled in frame %u): %u of %u bytes of "
                    "input %u at %08X are not the guest's, from +%X\n", e->buf, e->bytes >> 10, e->count,
                    e->filled, differ, n, i, at->guest_va, off);
            return;                             /* the others are in the same block */
        }
    }
}

/* After a clear (d NULL) or a draw into `t`. */
static void check_after(const GlTarget *t, const Nv2aGpuDraw *d, const char *how)
{
    uint32_t c = 0, k = (uint32_t)(t - s_targets), i;
    GLenum err;

    if (d) {
        s_chk.draws++;
        for (i = 0; i < 4; i++)
            if (d->combiner && ((d->combiner->stage_program >> (5 * i)) & 0x1F) && s_ctx.tex[i])
                check_texture((int)i);
        check_buffer(d);
    }
    if ((err = glGetError()) != GL_NO_ERROR) {
        s_chk.wrong++;
        fprintf(stderr, "  [GL-CHECK] GL error %04X after draw %u\n", err, s_chk.draws);
    }
    if (t->width < 640 || t->height < 480)
        return;
    glReadPixels((GLint)(s_chk.x * (float)t->width * (float)t->tw / (float)t->pw),
                 (GLint)(s_chk.y * (float)t->height * (float)t->th / (float)t->ph), 1, 1, GL_BGRA,
                 GL_UNSIGNED_BYTE, &c);
    c &= 0xFFFFFF;
    if (c == s_chk.last[k])
        return;
    fprintf(stderr, "  [GL-CHECK] %s %u on %08X: %06X -> %06X", how, s_chk.draws, t->color_va,
            s_chk.last[k] & 0xFFFFFF, c);
    s_chk.last[k] = c;
    s_chk.changes++;
    if (d) {
        const Nv2aCombiner *rc = d->combiner;
        const Nv2aRenderState *r = d->state;
        fprintf(stderr, "; %u indices of %u vertices at %08X%s, program %08X, blend %u %X/%X, depth %X, fog %X %08X",
                d->index_count, d->vertex_count, d->attr[0].guest_va, s_draw_vb ? " (buffer)" : "",
                d->xf.program ? nv2a_vs11_hash(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start) : 0u,
                r ? r->blend_enable : 0, r ? r->blend_src : 0, r ? r->blend_dst : 0, r ? r->depth_func : 0,
                d->regs ? d->regs[0x02A4 / 4] : 0, d->regs ? d->regs[0x02A8 / 4] : 0);
        if (rc) {
            const uint32_t n = rc->control & 0xFF;
            fprintf(stderr, ", combiners %X final %08X %08X", rc->control, rc->final0, rc->final1);
            for (i = 0; i < n && i < 8; i++)
                fprintf(stderr, " [%08X %08X > %05X %05X; %08X %08X]", rc->color_icw[i], rc->alpha_icw[i],
                        rc->color_ocw[i], rc->alpha_ocw[i], rc->factor0[i], rc->factor1[i]);
            for (i = 0; i < 4; i++)
                if ((rc->stage_program >> (5 * i)) & 0x1F)
                    fprintf(stderr, ", tex%u mode %u %08X fmt %02X %ux%u%s", i, (rc->stage_program >> (5 * i)) & 0x1F,
                            d->tex[i].offset, d->tex[i].color, d->tex[i].width, d->tex[i].height,
                            check_bound((int)i) ? "" : " (a target)");
        }
    }
    fputc('\n', stderr);
}

/* The frame followed is over. */
static void check_end(void)
{
    if (s_chk.on > 0 && s_chk.frame && s_frame_no > s_chk.frame) {
        fprintf(stderr, "  [GL-CHECK] frame %u: %u draws, the point changed %u times; %u textures and %u buffers "
                "compared, %u wrong\n", s_chk.frame, s_chk.draws, s_chk.changes, s_chk.textures, s_chk.buffers,
                s_chk.wrong);
        s_chk.done += s_chk.draws >= 30;
        s_chk.frame = 0;
    }
}

/* A draw with the registers of the last one, on its surface: only the
 * geometry, the program and its constants can differ. 0: not such a draw. */
static int draw_same(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    GlTarget *t = s_same.t;
    if (!s_same.ok || d->regs_gen != s_same.regs_gen || !d->regs_gen || d->xf.mode != NV2A_GPU_XF_PROGRAM
        || !d->xf.program || s_ctx.stages_epoch != guest_dirty_epoch() || s_cube_want.size
        || !same_words(s, &s_same.s, sizeof *s))
        return 0;
    s_part_on = !(s_draws & 15);
    if (s_part_on)
        s_part_t = glc_now();
    s_native_ok = s_wide_ok = 0;
    if (!draw_lean(d))
        return 0;
    s_draws++;
    s_same_state++;
    s_nvrc_draws++;
    s_lean_same++;
    t->draws++;
    t->indices += d->index_count;
    t->last_used = ++s_clock;
    t->drawn = ++s_clock;
    return 1;
}

static void draw_in_clip(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static Nv2aD3d9Vtx *buf;
    static float (*rq)[2];                      /* stage 0's r and q of each */
    static uint32_t cap, rq_cap;
    GlTarget *t;
    Nv2aD3d9VtxStats st;
    uint32_t n, need, i, clip[4];
    float sx, sy, zmax, su, sv;
    GLenum target;
    Nv2aGpuDraw ffp, wide;
    int textured, use_fp, magenta = 0, with_rq, use_nvrc = 0;

    if (!s || !d)
        return;
    if (draw_same(s, d))
        return;
    queue_flush();
    s_same.ok = 0;
    if (!nv2a_gpu_surface_scissor(s, clip) && s->clip_w)
        return;                         /* the window clip leaves nothing */
    cube_make_pending();
    s_part_on = !(s_draws & 15) && !s_glc_off;
    if (s_part_on)
        s_part_t = glc_now();
    if ((t = target_get(s)) == NULL)
        return;
    if (s_lean < 0)
        lean_on();
    alt_update();
    s_draws++;
    s_native_ok = s_wide_ok = 0;
    t->draws++;
    t->indices += d->index_count;
    s_last_draw_va = s->color_va;
    if (s_lean && (d->primitive < 5 || d->primitive > 10)) {
        t->drawn = ++s_clock;                   /* points and lines: nothing is drawn */
        t->drawn_frame = s_frame_no;
        if (t->cube)
            t->cube->drawn_frame = s_frame_no;
        s_lean_lines++;
        return;
    }
    sx = s->aa_sx ? (float)s->aa_sx : 1.0f;
    sy = s->aa_sy ? (float)s->aa_sy : 1.0f;
    zmax = s->zeta_format == 1 ? 65535.0f : s->zeta_format == 2 ? 16777215.0f : 1.0f;
    s_draw_wnear = wdepth_near(d->state, t->zeta_va, t->zeta_format);
    if (!target_draw_on(t))
        return;
    /* The fixed-function unit as a program of ours, so that lighting, the
     * coordinates it makes and stages 1-3 reach the card. */
    if (nv2a_ffp_program(d, 0.0f, &ffp) && vp_will_run(&ffp))
        d = &ffp;
    part_done(PART_TARGET);
    if (!apply_state(d, t))
        return;
    t->drawn = ++s_clock;
    t->drawn_frame = s_frame_no;
    if (t->cube)
        t->cube->drawn_frame = s_frame_no;
    /* The surface and window clips: a title draws a small view (a track map,
     * a mirror) whose geometry reaches past it. */
    if (s->clip_w && (clip[0] || clip[1] || clip[2] < t->pw || clip[3] < t->ph))
        scissor_on(clip[0], clip[1], clip[2] - clip[0], clip[3] - clip[1]);
    else
        scissor_off();
    part_done(PART_STATE);
    use_fp = fp_begin(d, t);
    if (use_fp) {
        su = sv = 1.0f;                         /* the program scales each stage */
    } else if (nvrc_begin(d, t, &su, &sv)) {
        use_nvrc = 1;                           /* they read the stages they bound */
    } else {
        fixed_function();
        s_scaled = 0;
        unit_set(0);
        target = bind_stage0(d, t, &su, &sv);
        textured = target != 0;
        if (!target) {
            tex_bind(GL_TEXTURE_2D, lit_texture());
            target = GL_TEXTURE_2D;
        }
        unit_off();
        unit_on(target);
        stage0_env(d, textured);
    }
    part_done(PART_STAGES);
    s_vb_skip = 0;
    if (s_lean && d->xf.mode == NV2A_GPU_XF_PROGRAM && d->xf.program) {
        conv_set(d, s, t, su, sv);
        if (draw_lean(d)) {
            if (use_nvrc) {
                s_same.ok = d != &ffp;
                s_same.regs_gen = d->regs_gen;
                s_same.t = t;
                s_same.s = *s;
            } else {
                queue_flush();
                fp_end(use_fp);
            }
            return;
        }
        queue_flush();
    }
    if (draw_vp(d, s, t, su, sv)) {
        fp_end(use_fp);
        trace_draw(s, d, t, "vp", use_fp);
        if (check_now())
            check_after(t, d, "draw");
        return;
    }
    if (s_ctx.vp_on)                            /* the combiners stay */
        glDisable(GL_VERTEX_PROGRAM_ARB);
    s_ctx.vp_on = 0;
    arrays_set(0);
    if (d->xf.mode == NV2A_GPU_XF_PROGRAM)
        s_vp_cpu_draws++;
    {
        /* RECOMP_NV2A_GL_MARK_CPU=1: program draws left on the CPU path
         * come out magenta (diagnosis) */
        static int mark = -1;
        if (mark < 0) {
            const char *e = getenv("RECOMP_NV2A_GL_MARK_CPU");
            mark = e && e[0] == '1';
        }
        magenta = mark && d->xf.mode == NV2A_GPU_XF_PROGRAM;
        if (magenta) {
            fp_end(use_fp);
            fixed_function();
            use_fp = 0;
            s_ctx.state_ok = 0;
            unit_off();
            glDisable(GL_BLEND);
            glDisable(GL_ALPHA_TEST);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        }
    }
    if (d->indices16) {
        wide = *d;
        wide.indices = wide_indices(d);
        wide.indices16 = NULL;
        if (!wide.indices) {
            fp_end(use_fp);
            return;
        }
        d = &wide;
    }
    /* Only here: a draw the card transforms needs none of this memory. */
    need = NV2A_D3D9_MAX_VERTS(d->index_count);
    if (cap < need) {
        Nv2aD3d9Vtx *nb = (Nv2aD3d9Vtx *)realloc(buf, need * sizeof *buf);
        if (!nb) {
            fp_end(use_fp);
            return;
        }
        buf = nb;
        cap = need;
    }
    /* From the draw: what the context remembers of unit 0 is forgotten when a
     * later stage's texture takes a new place in the cache. The unit divides a
     * 2D image's coordinates by q, and looks cubes and volumes up with r. */
    with_rq = d->tex[0].valid && d->tex[0].enabled;
    if (with_rq && rq_cap < need) {             /* (not `cap`: an earlier draw's may be far more) */
        float (*nr)[2] = (float (*)[2])realloc(rq, need * sizeof *rq);
        if (!nr) {
            fp_end(use_fp);
            return;
        }
        rq = nr;
        rq_cap = need;
    }
    memset(&st, 0, sizeof st);
    n = nv2a_d3d9_build_triangles_rq(d, sx, sy, zmax, buf, with_rq ? rq : NULL,
                                     with_rq && rq_cap < cap ? rq_cap : cap, &st);
    s_tris += n / 3;
    if (!n) {
        fp_end(use_fp);
        return;
    }
    if (s_nvemu)
        nvemu_begin();
    glBegin(GL_TRIANGLES);
    for (i = 0; i < n; i++) {
        const Nv2aD3d9Vtx *v = &buf[i];
        float w = v->rhw > 0.0f ? 1.0f / v->rhw : 1.0f, z = v->z;
        if (s_draw_wnear > 0.0f) {
            float wn = w > s_draw_wnear ? w : s_draw_wnear;
            z = 1.0f - s_draw_wnear / w * (1.0f - (d->state->poly_offset_fill
                                                   ? d->state->poly_offset_units : 0.0f) / wn);
        }
        if (magenta)
            glColor4ub(255, 0, 255, 255);
        else
            glColor4ub((GLubyte)(v->diffuse >> 16), (GLubyte)(v->diffuse >> 8), (GLubyte)v->diffuse,
                       (GLubyte)(v->diffuse >> 24));
        if (with_rq)
            glTexCoord4f(v->u * su, v->v * sv, rq[i][0], rq[i][1]);
        else
            glTexCoord2f(v->u * su, v->v * sv);
        glVertex4f(v->x * w, v->y * w, z * w, w);
    }
    glEnd();
    fp_end(use_fp);
    trace_draw(s, d, t, "cpu", use_fp);
    if (check_now())
        check_after(t, d, "draw (CPU vertices)");
}

static void gl_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    draw_in_clip(s, d);
}

static GlTarget *find_target(uint32_t va)
{
    uint32_t i;
    for (i = 0; i < s_num_targets && va; i++)
        if (s_targets[i].color_va == va && s_targets[i].tex)
            return &s_targets[i];
    return NULL;
}

static void stats(void)
{
    DWORD now = GetTickCount();
    if (now - s_stats_tick < 10000)
        return;
    vidmem_report();
    fprintf(stderr, "  [NV2A-GL] 10 s: %u flips, %u clears, %u draws, %u triangles, %u targets; "
            "textures: %u textured draws, %u decodes, %u DXT uploads, %u cube maps, %u volumes, %u sampled a GPU target, %u shadow maps "
            "lit, combiners approximated in %u draws; vertex programs: %u draws on the GPU, %u on the "
            "CPU, %u made, %u refused; combiner programs: %u draws, %u made, %u refused, %u "
            "stage modes approximated; register combiners: %u draws, %u parts approximated, %u "
            "refused\n", s_flips, s_clears, s_draws, s_tris,
            s_num_targets, s_tex_draws, s_decodes, s_dxt_uploads, s_cube_uploads, s_vol_uploads, s_rt_samples, s_shadow_lit, s_rc_approx,
            s_vp_draws, s_vp_cpu_draws, s_vp_made, s_vp_refused, s_fp_draws, s_fp_made,
            s_fp_refused, s_fp_approx_modes, s_nvrc_draws, s_nvrc_approx, s_nvrc_errors);
    fprintf(stderr, "  [NV2A-GL] 10 s geometry: %u draws from the card's buffers (%u filled, %u KB; "
            "%u KB held), %u from memory; textures on the card %u KB; "
            "refused by the driver so far %u; %u draws with the last one's state, cube map pbuffer "
            "bound %u times; combiner set-ups: %u whole, %u constants\n", s_vb_hits, s_vb_uploads, s_geom_bytes >> 10, s_vb_total >> 10,
            s_vb_clients, s_tc_bytes >> 10, s_gl_refused, s_same_state, s_cube_binds, s_nvrc_full, s_nvrc_const);
    fprintf(stderr, "  [NV2A-GL] 10 s index buffers: %u draws, %u made, %u KB held%s; %u raw hits; %u binds; %u direct array draws (%u buffered)\n",
            s_ib_hits, s_ib_made, s_ib_total >> 10, s_ibo ? "" : " (off)", s_ib_raw_hits, s_ib_binds,
            s_array_draws, s_array_vbo_draws);
    s_ib_hits = s_ib_made = s_ib_raw_hits = s_ib_binds = s_array_draws = s_array_vbo_draws = 0;
    fprintf(stderr, "  [NV2A-GL] 10 s combiners: %u calls sent, %u left out (already so); %u draws with"
            " other state but the same textures\n", s_rc_calls, s_rc_skipped, s_stage_reuse);
    fprintf(stderr, "  [NV2A-GL] 10 s set-up calls: combiner inputs %u (%u need no sending), outputs %u, "
            "constants %u, final %u, other %u; textures bound %u, sampler values %u, units chosen %u, "
            "shader modes %u\n", s_rc_kind[RCK_IN], s_rc_dead, s_rc_kind[RCK_OUT], s_rc_kind[RCK_CONST],
            s_rc_kind[RCK_FINAL], s_rc_kind[RCK_OTHER], s_tex_binds, s_tex_parms, s_unit_sets, s_shader_ops);
    memset(s_rc_kind, 0, sizeof s_rc_kind);
    s_rc_dead = s_tex_binds = s_tex_parms = s_unit_sets = s_shader_ops = 0;
    s_nvrc_full = s_nvrc_const = s_rc_calls = s_rc_skipped = s_stage_reuse = 0;
    if (s_lean > 0)
        fprintf(stderr, "  [NV2A-GL] 10 s shared buffers: %u draws with all but the geometry as it was, %u joined "
                "to the one before, %u calls; %u arrays grown, %u KB of indices held; %u draws of lines or points "
                "left out\n", s_lean_same, s_lean_joined, s_lean_sent, s_lean_grown, s_ipool_bytes >> 10, s_lean_lines);
    s_lean_same = s_lean_joined = s_lean_sent = s_lean_grown = s_lean_lines = 0;
    s_vb_hits = s_vb_uploads = s_geom_bytes = s_vb_clients = s_same_state = s_cube_binds = 0;
    {
        int k;
        fprintf(stderr, "  [NV2A-GL] 10 s cost (ms wall/ms CPU/count):");
        for (k = 0; k < GLC_COUNT; k++)
            fprintf(stderr, " %s %.0f/%.0f/%u", s_glc_name[k],
                    (double)s_glc_ticks[k] * 1000.0 / s_glc_frequency,
                    (double)s_glc_cpu[k] / 10000.0, s_glc_n[k]);
        fprintf(stderr, "; overlay frames %u\n", s_ov_frames);
        {
            uint32_t flips = s_flips ? s_flips : 1;
            fprintf(stderr, "  [NV2A-GL] draws a frame by target (draws/triangles):");
            for (k = 0; k < (int)s_num_targets; k++) {
                GlTarget *q = &s_targets[k];
                if (q->draws)
                    fprintf(stderr, " %08X %ux%u %.1f/%.0f", q->color_va, q->width, q->height, (double)q->draws / flips,
                            (double)q->indices / 3 / flips);
                q->draws = q->indices = 0;
            }
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "  [NV2A-GL] 10 s draws by part (ms, from one in 16):");
        for (k = 0; k < PART_COUNT; k++)
            fprintf(stderr, "%s %s %.0f", k ? "," : "", s_part_name[k],
                    (double)s_part_ticks[k] * 16000.0 / s_glc_frequency);
        fprintf(stderr, "\n");
        memset(s_part_ticks, 0, sizeof s_part_ticks);
        if (s_perf_phase >= 0)
            fprintf(stderr, "  [NV2A-GL] perf phases in these 10 s, flips per second: as usual %.2f"
                    " (%.0f s), no pixels %.2f (%.0f s), no draws %.2f (%.0f s)\n",
                    s_perf_ms[0] ? s_perf_flips[0] * 1000.0 / s_perf_ms[0] : 0.0, s_perf_ms[0] / 1000.0,
                    s_perf_ms[1] ? s_perf_flips[1] * 1000.0 / s_perf_ms[1] : 0.0, s_perf_ms[1] / 1000.0,
                    s_perf_ms[2] ? s_perf_flips[2] * 1000.0 / s_perf_ms[2] : 0.0, s_perf_ms[2] / 1000.0);
        memset(s_perf_flips, 0, sizeof s_perf_flips);
        memset(s_perf_ms, 0, sizeof s_perf_ms);
        memset(s_glc_ticks, 0, sizeof s_glc_ticks);
        memset(s_glc_cpu, 0, sizeof s_glc_cpu);
        memset(s_glc_n, 0, sizeof s_glc_n);
    }
    s_stats_tick = now;
    s_dxt_uploads = s_cube_uploads = s_vol_uploads = 0;
    s_flips = s_clears = s_draws = s_tris = s_tex_draws = s_decodes = s_rt_samples = 0;
    s_shadow_lit = s_rc_approx = s_vp_draws = s_vp_cpu_draws = 0;
    s_fp_draws = s_fp_approx_modes = 0;
    s_nvrc_draws = s_nvrc_approx = 0;
}

/* Show the swap's framebuffer (else the last draw's surface, else the
 * frame's largest) in the window, row 0 at the top. */
/* ---- the video overlay (PVIDEO) -------------------------------------------
 * Titles play movies through the NV2A's video overlay (Bink's Xbox player
 * does): a YUY2 image in guest memory that the console scales over the
 * framebuffer at scanout, behind a colour key. Here, while it is live, the
 * frame is read back, the overlay laid over it on the CPU with the same
 * stepping, key and YUV conversion as the software path (pvideo_scanout.h),
 * and the result shown instead of the target. GeForce3/4-class parts have no
 * shader to convert YUV, and a movie frame is one 640x480 read and upload.
 * The read is the dear part there (~0.6 s of 640x480 from a GeForce4's
 * pbuffer), and a full-screen movie without a colour key hides the whole
 * frame, so it is left out then. */

static uint32_t *s_ov_rgb;              /* the composed frame, t->width x t->height */
static size_t    s_ov_rgb_px;
static uint8_t  *s_ov_src;              /* the last bank shown, kept for a frame without a new one */
static size_t    s_ov_src_bytes;
static unsigned  s_ov_bank;
static uint32_t  s_ov_regs[0x1000 / 4];
static GLuint    s_ov_tex;
static uint32_t  s_ov_tw, s_ov_th;      /* its size (powers of two) */
static uint32_t  s_ov_frames;

/* Does any of the frame under bank's overlay show? Through the colour key, or
 * around a picture that does not cover the surface. */
static int overlay_shows_frame(const uint32_t *regs, unsigned bank, uint32_t w, uint32_t h)
{
    uint32_t at = regs[(NV_PVIDEO_POINT_OUT + bank * 4) / 4];
    uint32_t size = regs[(NV_PVIDEO_SIZE_OUT + bank * 4) / 4];

    return (regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_DISPLAY) || (at & 0x0FFF0FFFu)
        || (size & 0xFFFu) < w || ((size >> 16) & 0xFFFu) < h;
}

/* The picture the overlay goes on: the target's, or black when it is hidden. */
static int overlay_under(GlTarget *t, const uint32_t *regs, unsigned bank)
{
    if (overlay_shows_frame(regs, bank, t->width, t->height))
        return nv2a_gl_read_surface(t->color_va, 0, 0, t->width, t->height, s_ov_rgb) == 0;
    memset(s_ov_rgb, 0, (size_t)t->width * t->height * 4);
    return 1;
}

/* Lay the overlay over t's image into s_ov_rgb. 1 when it is live and the
 * frame there is the one to show. */
static int overlay_compose(GlTarget *t)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    int shown = 0;
    size_t px = (size_t)t->width * t->height;

    if (!nv2a_hook_pvideo_snapshot(regs))
        return 0;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u)
        || (s_ov_src && regs[(NV_PVIDEO_SIZE_IN + s_ov_bank * 4) / 4] == UINT32_MAX)) {
        free(s_ov_src);
        s_ov_src = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u)
            return 0;
    }
    if (px > s_ov_rgb_px) {
        uint32_t *n = (uint32_t *)realloc(s_ov_rgb, px * 4);
        if (!n)
            return 0;
        s_ov_rgb = n;
        s_ov_rgb_px = px;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4]
                            + regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        uint8_t *copy;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u))))
            continue;
        if (!bytes || physical + bytes > g_xbox_contig_size)
            continue;
        copy = (uint8_t *)malloc((size_t)bytes);
        if (!copy)
            continue;
        memcpy(copy, (const void *)xbox_GuestHostAddress(0x80000000u + (uint32_t)physical),
               (size_t)bytes);
        if (!shown && !overlay_under(t, regs, bank)) {
            free(copy);
            return 0;
        }
        if (!pvideo_scanout(regs, copy, (size_t)bytes, s_ov_rgb, t->width, t->height, bank)) {
            free(copy);
            continue;
        }
        free(s_ov_src);
        s_ov_src = copy;
        s_ov_src_bytes = (size_t)bytes;
        s_ov_bank = bank;
        memcpy(s_ov_regs, regs, sizeof(s_ov_regs));
        shown = 1;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!shown && s_ov_src) {
        /* No new bank this frame: the last one again over this frame. */
        if (!overlay_under(t, s_ov_regs, s_ov_bank))
            return 0;
        shown = pvideo_scanout(s_ov_regs, s_ov_src, s_ov_src_bytes, s_ov_rgb,
                               t->width, t->height, s_ov_bank);
    }
    if (shown && s_ov_frames++ == 0)
        fprintf(stderr, "  [NV2A-GL] video overlay on (PVIDEO, composed on the CPU): colour key %s, picture %ux%u at"
                " %u,%u on %ux%u, frame %s\n",
                s_ov_regs[(NV_PVIDEO_FORMAT + s_ov_bank * 4) / 4] & NV_PVIDEO_FORMAT_DISPLAY ? "on" : "off",
                s_ov_regs[(NV_PVIDEO_SIZE_OUT + s_ov_bank * 4) / 4] & 0xFFFu,
                (s_ov_regs[(NV_PVIDEO_SIZE_OUT + s_ov_bank * 4) / 4] >> 16) & 0xFFFu,
                s_ov_regs[(NV_PVIDEO_POINT_OUT + s_ov_bank * 4) / 4] & 0xFFFu,
                (s_ov_regs[(NV_PVIDEO_POINT_OUT + s_ov_bank * 4) / 4] >> 16) & 0xFFFu, t->width, t->height,
                overlay_shows_frame(s_ov_regs, s_ov_bank, t->width, t->height) ? "read back" : "hidden");
    if (shown && (s_ov_frames == 60 || s_ov_frames == 600)) {
        /* RECOMP_NV2A_GL_OV_DUMP=<file.bmp>: the composed frame, once at
         * the 60th and the 600th overlay frame (diagnosis). */
        const char *path = getenv("RECOMP_NV2A_GL_OV_DUMP");
        FILE *f = path && *path ? fopen(path, "wb") : NULL;
        if (f) {
            uint32_t w = t->width, h = t->height, y, img = w * h * 4;
            uint8_t hd[54] = { 'B', 'M' };
            uint32_t v[] = { 54 + img, 0, 54, 40, w, 0u - h, 1 | (32u << 16), 0, img };
            memcpy(hd + 2, v, sizeof v);
            fwrite(hd, 1, 54, f);
            for (y = 0; y < h; y++)
                fwrite(s_ov_rgb + (size_t)y * w, 4, w, f);
            fclose(f);
        }
    }
    return shown;
}

/* Upload s_ov_rgb (w x h) and bind it; *u1, *v1 the image's corner. */
static int overlay_bind(uint32_t w, uint32_t h, float *u1, float *v1)
{
    uint32_t tw = 1, th = 1;

    while (tw < w) tw <<= 1;
    while (th < h) th <<= 1;
    if (!s_ov_tex)
        glGenTextures(1, &s_ov_tex);
    glBindTexture(GL_TEXTURE_2D, s_ov_tex);
    if (tw != s_ov_tw || th != s_ov_th) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)tw, (GLsizei)th, 0, GL_BGRA,
                     GL_UNSIGNED_BYTE, NULL);
        s_ov_tw = tw;
        s_ov_th = th;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_BGRA, GL_UNSIGNED_BYTE,
                    s_ov_rgb);
    *u1 = (float)w / (float)tw;
    *v1 = (float)h / (float)th;
    return 1;
}

/* RECOMP_NV2A_GL_SHOTS=<folder>: the frame shown (with the overlay when it
 * is on) saved there as shot-<seconds since start>.bmp every
 * RECOMP_NV2A_GL_SHOT_SECS seconds (default 30; "30,5,60": every 5 during
 * the first 60): what a remote machine's
 * screen showed, for its log. One 640x480 readback per shot. */
static void frame_shot(GlTarget *t, int ov)
{
    static const char *dir;
    static int inited;
    static DWORD start, every_ms, next_ms, early_ms, first_ms;
    static uint32_t *buf;
    static size_t buf_px;
    DWORD now = GetTickCount();
    uint32_t w = t->width, h = t->height;
    const uint32_t *img;
    char path[MAX_PATH];
    FILE *f;

    if (!inited) {
        const char *s = getenv("RECOMP_NV2A_GL_SHOT_SECS");
        dir = getenv("RECOMP_NV2A_GL_SHOTS");
        if (dir && !*dir)
            dir = NULL;
        every_ms = (s && atoi(s) > 0 ? (DWORD)atoi(s) : 30u) * 1000u;
        if (s && (s = strchr(s, ',')) != NULL && atoi(s + 1) > 0 && strchr(s + 1, ',')) {
            early_ms = (DWORD)atoi(s + 1) * 1000u;
            first_ms = (DWORD)atoi(strchr(s + 1, ',') + 1) * 1000u;
        }
        start = now;
        next_ms = early_ms ? early_ms : every_ms;
        inited = 1;
        if (dir)
            CreateDirectoryA(dir, NULL);
    }
    if (!dir || now - start < next_ms || !w || !h)
        return;
    next_ms = now - start + (now - start < first_ms ? early_ms : every_ms);
    if (ov) {
        img = s_ov_rgb;
    } else {
        if ((size_t)w * h > buf_px) {
            uint32_t *n = (uint32_t *)realloc(buf, (size_t)w * h * 4);
            if (!n)
                return;
            buf = n;
            buf_px = (size_t)w * h;
        }
        if (nv2a_gl_read_surface(t->color_va, 0, 0, w, h, buf) != 0)
            return;
        img = buf;
    }
    check_shot(img, w, h);
    if (s_nvrc_diag >= 0 || s_alt >= 0)
        snprintf(path, sizeof path, "%s\\shot-%05lu-p%d.bmp", dir, (unsigned long)((now - start) / 1000u),
                 s_alt >= 0 ? s_alt : s_nvrc_diag);
    else
        snprintf(path, sizeof path, "%s\\shot-%05lu.bmp", dir, (unsigned long)((now - start) / 1000u));
    f = fopen(path, "wb");
    if (!f)
        return;
    {
        uint32_t bytes = w * h * 4;
        uint8_t hd[54] = { 'B', 'M' };
        uint32_t v[] = { 54 + bytes, 0, 54, 40, w, 0u - h, 1 | (32u << 16), 0, bytes };
        memcpy(hd + 2, v, sizeof v);
        fwrite(hd, 1, 54, f);
        fwrite(img, 4, (size_t)w * h, f);
    }
    fclose(f);
}

/* The settings menu (settings_menu.h) over the frame, a pixel of it to each of
 * the window's. In the window's context, with the state the frame's own quad
 * was drawn with. */
static void menu_draw(int cw, int ch)
{
    static GLuint tex;
    static uint32_t tw, th;
    static int w, h;
    static unsigned number;
    SettingsMenuPicture p;
    float x0, y0, x1, y1, u, v;

    if (!settings_menu_picture(cw, ch, &p)) {
        if (tex) {
            glDeleteTextures(1, &tex);
            tex = 0;
        }
        return;
    }
    if (!p.pixels || p.width <= 0 || p.height <= 0)
        return;
    if (!tex || w != p.width || h != p.height) {
        GLint most = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &most);
        for (tw = 1; tw < (uint32_t)p.width; tw <<= 1) {}
        for (th = 1; th < (uint32_t)p.height; th <<= 1) {}
        if (tw > (uint32_t)most || th > (uint32_t)most)
            return;
        if (!tex)
            glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)tw, (GLsizei)th, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        w = p.width; h = p.height;
        number = p.number - 1;
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    if (number != p.number) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p.width, p.height, GL_BGRA, GL_UNSIGNED_BYTE, p.pixels);
        number = p.number;
    }
    x0 = (float)p.x * 2.0f / (float)cw - 1.0f;
    x1 = (float)(p.x + p.width) * 2.0f / (float)cw - 1.0f;
    y0 = 1.0f - (float)p.y * 2.0f / (float)ch;
    y1 = 1.0f - (float)(p.y + p.height) * 2.0f / (float)ch;
    u = (float)p.width / (float)tw;
    v = (float)p.height / (float)th;
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, v);    glVertex2f(x0, y1);
    glTexCoord2f(u, v);       glVertex2f(x1, y1);
    glTexCoord2f(u, 0.0f);    glVertex2f(x1, y0);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(x0, y0);
    glEnd();
    glDisable(GL_BLEND);
}

static uint32_t *s_seen_px;             /* nv2a_gl_read_present */
static uint32_t s_seen_w, s_seen_h;

void nv2a_gl_read_present(uint32_t *argb, uint32_t w, uint32_t h)
{
    s_seen_px = argb;
    s_seen_w = w;
    s_seen_h = h;
}

static void present_read(int cw, int ch)
{
    uint32_t y;

    if (s_seen_w == (uint32_t)cw && s_seen_h == (uint32_t)ch) {
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        for (y = 0; y < s_seen_h; y++)          /* GL's row 0 is the window's last */
            glReadPixels(0, (GLint)(s_seen_h - 1 - y), cw, 1, GL_BGRA, GL_UNSIGNED_BYTE,
                         s_seen_px + (size_t)y * s_seen_w);
    }
    s_seen_px = NULL;
}

static void gl_flip(const Nv2aGpuSurface *front)
{
    GlTarget *t;
    RECT rc;
    int ov;
    const char *why = "the swap's framebuffer";

    queue_flush();
    s_same.ok = 0;
    frame_cap_wait();
    frame_times_flip();
    s_flips++;
    perf_phase_update();
    if (s_perf_phase >= 0)
        s_perf_flips[s_perf_phase]++;
    s_frame_no++;
    check_end();
    /* the menus' images, the last track's: nobody frees them otherwise */
    if (vidmem_small() && s_tc_bytes > TEX_SMALL_BYTES && s_frame_no % 64 == 0)
        textures_free(300);
    if (!s_inited || !front) {
        stats();
        return;
    }
    if (s_window_req && s_window_req != s_window) {
        HDC dc = GetDC(s_window_req);
        PIXELFORMATDESCRIPTOR pfd;
        int pf = GetPixelFormat(s_wdc);
        DescribePixelFormat(s_wdc, pf, sizeof pfd, &pfd);
        if (dc && (GetPixelFormat(dc) == pf || SetPixelFormat(dc, pf, &pfd))) {
            s_window = s_window_req;
            s_wdc = dc;
            s_current = NULL;
        }
    }
    t = find_target(front->scanout_va);
    if (!t) { t = find_target(s_last_draw_va); why = "the last draw's surface"; }
    if (!t) { t = find_target(front->color_va); why = "the frame's largest surface"; }
    if (s_frame_no % 600 == 1) {
        /* each target's centre pixel: where an image goes missing */
        uint32_t k, c;
        for (k = 0; k < s_num_targets; k++)
            if (s_targets[k].tex && nv2a_gl_read_surface(s_targets[k].color_va, s_targets[k].width / 2,
                                                        s_targets[k].height / 2, 1, 1, &c) == 0)
                fprintf(stderr, "  [NV2A-GL]   target 0x%08X %ux%u%s: centre 0x%08X\n",
                        s_targets[k].color_va, s_targets[k].width, s_targets[k].height,
                        s_targets[k].zeta_va ? " +depth" : "", c);
    }
    if (s_frame_no % 600 == 1)
        fprintf(stderr, "  [NV2A-GL] flip %u shows 0x%08X %ux%u drawn at %ux%u (%s), window %s\n", s_frame_no,
                t ? t->color_va : 0u, t ? t->width : 0u, t ? t->height : 0u,
                t ? (uint32_t)((uint64_t)t->width * t->tw / t->pw) : 0u,
                t ? (uint32_t)((uint64_t)t->height * t->th / t->ph) : 0u, why,
                s_window ? "set" : "none");
    /* Composed (read back from the pbuffer) before the window is current. */
    ov = t && s_window && overlay_compose(t);
    if (t)
        frame_shot(t, ov);
    BOOL win_ok = FALSE;
    if (t && s_window) {
        GLC_BEGIN();
        win_ok = wglMakeCurrent(s_wdc, s_wrc);
        GLC_END(GLC_MAKECURRENT);
    }
    if (win_ok) {
        float u1 = (float)t->width / (float)t->pw, v1 = (float)t->height / (float)t->ph;
        static unsigned seen;
        static int interval = -1;
        if (recomp_settings_new(&seen)) {
            /* Swaps wait for the vertical blank (the default). Without the
             * wait (RECOMP_NV2A_GL_VSYNC=0) menus on a GeForce4 under
             * Windows XP ran faster, but on its single processor the intro
             * movie fell from ~29 to ~2 fps and the title reported a dirty
             * disc: the blocking swap was where the other threads ran. */
            typedef BOOL (WINAPI *PFNSWAPINTERVAL)(int);
            const char *e = getenv("RECOMP_NV2A_GL_VSYNC");
            const int want = !(e && *e == '0');
            if (want != interval) {
                PFNSWAPINTERVAL p = (PFNSWAPINTERVAL)wglGetProcAddress("wglSwapIntervalEXT");
                interval = want;
                if (p)
                    p(want);
                fprintf(stderr, "  [NV2A-GL] window swaps %s (RECOMP_NV2A_GL_VSYNC=%d)%s\n",
                        want ? "wait for the vertical blank" : "do not wait for the vertical blank", want,
                        p ? "" : ": the driver cannot choose, its own setting holds");
            }
        }
        s_current = NULL;
        GetClientRect(s_window, &rc);
        {
            /* A new window size (fullscreen and back): the driver makes the
             * window's buffers again. Its memory then, for a slow-down that
             * starts with it (a GeForce4 at ~2 s a frame in fullscreen). */
            static LONG last_w, last_h;
            if (rc.right != last_w || rc.bottom != last_h) {
                last_w = rc.right;
                last_h = rc.bottom;
                fprintf(stderr, "  [NV2A-GL] window now %ldx%ld\n", rc.right, rc.bottom);
                vidmem_report();
            }
        }
        glViewport(0, 0, rc.right - rc.left, rc.bottom - rc.top);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_TEXTURE_2D);
        if (ov) {
            overlay_bind(t->width, t->height, &u1, &v1);
        } else {
            glBindTexture(GL_TEXTURE_2D, t->tex);
            t->tparm = 0;                       /* its filters are set below */
            if (!s_fbo && !t->bound) {
                GLC_BEGIN();
                p_wglBindTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
                GLC_END(GLC_BIND);
                t->bound = 1;
            }
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glBegin(GL_QUADS);                       /* guest row 0 at the top */
        glTexCoord2f(0.0f, v1);   glVertex2f(-1.0f, -1.0f);
        glTexCoord2f(u1, v1);     glVertex2f(1.0f, -1.0f);
        glTexCoord2f(u1, 0.0f);   glVertex2f(1.0f, 1.0f);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(-1.0f, 1.0f);
        glEnd();
        menu_draw(rc.right - rc.left, rc.bottom - rc.top);
        glDisable(GL_TEXTURE_2D);
        if (s_seen_px)
            present_read(rc.right - rc.left, rc.bottom - rc.top);
        {
            GLC_BEGIN();
            SwapBuffers(s_wdc);
            GLC_END(GLC_SWAP);
        }
        s_presenting = 1;
    }
    stats();
}

/* Guest pixels of a target at the internal resolution, filtered down on the
 * card. `t` is current, and stays it. */
static void read_scaled(const GlTarget *t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *argb)
{
    static GLuint fbo, rb;
    static uint32_t rw, rh;
    const float rx = (float)t->tw / (float)t->pw, ry = (float)t->th / (float)t->ph;

    if (!fbo) {
        p_glGenFramebuffers(1, &fbo);
        p_glGenRenderbuffers(1, &rb);
    }
    p_glBindFramebuffer(FBO_DRAW, fbo);
    if (w > rw || h > rh) {
        if (w > rw) rw = w;
        if (h > rh) rh = h;
        p_glBindRenderbuffer(FBO_RENDERBUFFER, rb);
        p_glRenderbufferStorage(FBO_RENDERBUFFER, GL_RGBA8, (GLsizei)rw, (GLsizei)rh);
        p_glFramebufferRenderbuffer(FBO_DRAW, FBO_COLOR0, FBO_RENDERBUFFER, rb);
    }
    blit((GLint)((float)x * rx + 0.5f), (GLint)((float)y * ry + 0.5f), (GLint)((float)(x + w) * rx + 0.5f),
         (GLint)((float)(y + h) * ry + 0.5f), (GLint)w, (GLint)h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    p_glBindFramebuffer(FBO_FRAMEBUFFER, fbo);
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_BGRA, GL_UNSIGNED_BYTE, argb);
    p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
}

int nv2a_gl_read_surface(uint32_t color_va, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint32_t *argb)
{
    GlTarget *t = find_target(color_va);
    queue_flush();
    s_same.ok = 0;
    if (!t || w > t->width || h > t->height || x > t->width - w || y > t->height - h
        || !target_draw_on(t))
        return -1;
    {
        static int finish = -1;
        uint64_t elapsed;
        if (finish < 0) {
            const char *e = getenv("RECOMP_NV2A_GL_READ_FINISH");
            finish = e && *e == '1';
        }
        GLC_BEGIN();
        /* Client-memory ReadPixels waits for the image it returns. A
         * preceding Finish also drains unrelated work from the GPU. */
        if (finish)
            glFinish();
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (t->tw != t->pw || t->th != t->ph) {
            read_scaled(t, x, y, w, h, argb);
        } else {
            glReadPixels((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h, GL_BGRA, GL_UNSIGNED_BYTE, argb);
        }
        elapsed = glc_now() - glc_t0_;
        s_glc_ticks[GLC_READBACK] += elapsed;
        s_glc_cpu[GLC_READBACK] += glc_cpu() - glc_c0_;
        s_glc_n[GLC_READBACK]++;
        if (!s_glc_off && (double)elapsed >= s_glc_frequency * 0.1)
            fprintf(stderr, "  [NV2A-GL] slow readback %ux%u from %08X: %.1f ms at flip %u\n",
                    w, h, color_va, (double)elapsed * 1000.0 / s_glc_frequency, s_frame_no);
    }
    return 0;
}

void nv2a_gl_set_texture_decoder(Nv2aGlTexDecoder fn)
{
    s_tex_decoder = fn;
}

void nv2a_gl_paths(Nv2aGlPaths *out)
{
    out->volumes = s_vol_tex;
    out->buffers = s_vbo;
    out->fragment_draws = s_fp_draws;
    out->combiner_draws = s_nvrc_draws;
    out->program_draws = s_vp_draws;
    out->memory_draws = s_vb_clients;
}

void nv2a_gl_set_window(void *hwnd)
{
    s_window_req = (HWND)hwnd;
}

int nv2a_gl_presenting(void)
{
    return s_registered && s_presenting;
}

/* The whole of a draw and of a flip, for the cost line: what is left over
 * the driver calls timed inside them is our own work or a call not timed. */
static void gl_draw_timed(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static uint32_t turn;
    if (s_lean > 0 && (turn++ & 15)) {          /* one of 16: the clock costs too */
        gl_draw(s, d);
        s_glc_n[GLC_ALL_DRAW]++;
        return;
    }
    if (s_lean > 0) {
        uint64_t t0 = glc_now();
        gl_draw(s, d);
        s_glc_ticks[GLC_ALL_DRAW] += (glc_now() - t0) * 16;
        s_glc_n[GLC_ALL_DRAW]++;
        return;
    }
    GLC_BEGIN_DRAW();
    gl_draw(s, d);
    GLC_END_WALL(GLC_ALL_DRAW);
}

static void gl_flip_timed(const Nv2aGpuSurface *front)
{
    GLC_BEGIN_DRAW();
    gl_flip(front);
    GLC_END_WALL(GLC_ALL_FLIP);
}

static int gl_read(uint32_t color_va, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   uint32_t *argb)
{
    return nv2a_gl_read_surface(color_va, x, y, w, h, argb) == 0;
}

static const Nv2aGpuBackend s_vtbl = { gl_clear, gl_draw_timed, gl_flip_timed, gl_read, NULL,
                                       NV2A_GPU_NARROW_INDICES };

const Nv2aGpuBackend *nv2a_gl_backend(void)
{
    return &s_vtbl;
}

int nv2a_gl_install_from_env(void)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");
    const char *p;
    if (!e || _stricmp(e, "gl") != 0)
        return 0;
    /* The executor's pipeline runs a back end on a second thread with
     * snapshots of the vertex program; this one draws with the shared CPU
     * interpreter, which matches only when the pipeline is off. */
    p = getenv("RECOMP_PB_PIPELINE");
    if (p && *p && *p != '0') {
        _putenv_s("RECOMP_PB_PIPELINE", "0");
        fprintf(stderr, "  [NV2A-GL] RECOMP_PB_PIPELINE off: the GL back end runs vertex "
                "programs on the executor's thread\n");
    }
    nv2a_gpu_backend_register(&s_vtbl);
    s_registered = 1;
    fprintf(stderr, "  [NV2A-GL] GPU back end selected (RECOMP_NV2A_BACKEND=gl)\n");
    return 1;
}

#endif
