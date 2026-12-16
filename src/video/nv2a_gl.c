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
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_gl.h"
#include "frame_times.h"
#include "nv2a_d3d9_verts.h"     /* the CPU vertex path (API independent) */
#include "nv2a_combiner.h"       /* nv2a_rc_eval: stage 0 from the combiners */
#include "nv2a_d3d9_vs11.h"      /* the vertex programs, translated once for both APIs */
#include "nv2a_gl_rcfp.h"        /* the combiners as ARB fragment programs */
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

DECLARE_HANDLE(HPBUFFERARB);
typedef BOOL (WINAPI *PFNCHOOSEPF)(HDC, const int *, const FLOAT *, UINT, int *, UINT *);
typedef HPBUFFERARB (WINAPI *PFNCREATEPB)(HDC, int, int, int, const int *);
typedef HDC (WINAPI *PFNGETPBDC)(HPBUFFERARB);
typedef int (WINAPI *PFNRELEASEPBDC)(HPBUFFERARB, HDC);
typedef BOOL (WINAPI *PFNDESTROYPB)(HPBUFFERARB);
typedef BOOL (WINAPI *PFNBINDTEXIMAGE)(HPBUFFERARB, int);
typedef BOOL (WINAPI *PFNRELEASETEXIMAGE)(HPBUFFERARB, int);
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
static void nvrc_load(const char *ext);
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
    uint32_t    pw, ph;                 /* the drawable (powers of two) */
    GLuint      fbo, rb;                /* framebuffer object, its depth and stencil */
    HPBUFFERARB pb;                     /* or the pbuffer */
    HDC         dc;
    GLuint      tex;                    /* the texture its image binds to */
    int         bound;                  /* its image is bound to tex */
    uint64_t    last_used;
    uint64_t    drawn;                  /* when it was last drawn or cleared (s_clock) */
    uint32_t    drawn_frame;            /* and in which frame */
} GlTarget;

#define MAX_TARGETS 64
static GlTarget s_targets[MAX_TARGETS];
static uint32_t s_num_targets;
static GlTarget *s_current;             /* drawable the targets' context is on */
static uint64_t s_clock;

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
static GLuint s_lit_tex;
static Nv2aGlTexDecoder s_tex_decoder;
static uint32_t s_last_draw_va;

/* statistics, every 10 s */
static DWORD    s_stats_tick;
static uint32_t s_dxt_uploads, s_cube_uploads;
static uint32_t s_draws, s_tris, s_clears, s_flips, s_decodes, s_tex_draws, s_rt_samples;
static uint32_t s_shadow_lit, s_frame_no;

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
    p_glBlendEquation = (PFNBLENDEQ)wglGetProcAddress("glBlendEquation");
    if (!p_glBlendEquation)
        p_glBlendEquation = (PFNBLENDEQ)wglGetProcAddress("glBlendEquationEXT");
    p_glBlendColor = (PFNBLENDCOLOR)wglGetProcAddress("glBlendColor");
    if (!p_glBlendColor)
        p_glBlendColor = (PFNBLENDCOLOR)wglGetProcAddress("glBlendColorEXT");
    fbo_load(ext);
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
            "textures %s, DXT images %s, vertex programs %s, combiners %s\n", s_fbo ? "framebuffer object" : "pbuffer", s_pbuf_pf,
            s_depth_clamp ? "yes" : "no", s_rect_tex ? "yes" : "no", s_s3tc ? "as stored" : "decoded", s_vp ? "ARB" : "CPU",
            s_fp ? "ARB fragment programs"
                 : s_nvrc ? "NV register combiners" : "stage-0 stand-in");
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
    }
    memset(t, 0, sizeof *t);
}

static int fbo_create(GlTarget *t, uint32_t w, uint32_t h)
{
    GLenum st;
    if (!fbo_context())
        return 0;
    s_current = NULL;
    t->pw = pow2(w);
    t->ph = pow2(h);
    glGenTextures(1, &t->tex);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)t->pw, (GLsizei)t->ph, 0, GL_BGRA,
                 GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glGenRenderbuffers(1, &t->rb);
    p_glBindRenderbuffer(FBO_RENDERBUFFER, t->rb);
    p_glRenderbufferStorage(FBO_RENDERBUFFER, FBO_DEPTH24_STENCIL8, (GLsizei)t->pw, (GLsizei)t->ph);
    p_glGenFramebuffers(1, &t->fbo);
    p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
    p_glFramebufferTexture2D(FBO_FRAMEBUFFER, FBO_COLOR0, GL_TEXTURE_2D, t->tex, 0);
    p_glFramebufferRenderbuffer(FBO_FRAMEBUFFER, FBO_DEPTH, FBO_RENDERBUFFER, t->rb);
    p_glFramebufferRenderbuffer(FBO_FRAMEBUFFER, FBO_STENCIL, FBO_RENDERBUFFER, t->rb);
    st = p_glCheckFramebufferStatus(FBO_FRAMEBUFFER);
    if (st != FBO_COMPLETE) {
        fprintf(stderr, "  [NV2A-GL] framebuffer object %ux%u incomplete (%04X); "
                "RECOMP_NV2A_GL_FBO=0 uses pbuffers\n", t->pw, t->ph, st);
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

static void target_release(GlTarget *t)
{
    if (s_fbo) {
        fbo_release(t);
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

static int target_create(GlTarget *t, uint32_t w, uint32_t h)
{
    int attr[8], n = 0;
    if (s_fbo)
        return fbo_create(t, w, h);
    t->pw = pow2(w);
    t->ph = pow2(h);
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
 * far more on an old card's driver than a draw that stays in user mode. */
enum { GLC_DRAW, GLC_MAKECURRENT, GLC_BIND, GLC_RELEASE, GLC_UPLOAD, GLC_READBACK, GLC_SWAP, GLC_FBO,
       GLC_CLEAR, GLC_CUBE, GLC_ALL_DRAW, GLC_ALL_FLIP, /* the last two hold the others inside them */
       GLC_COUNT };
static const char *const s_glc_name[GLC_COUNT] = {
    "draws", "context switches", "pbuffer binds", "pbuffer releases", "texture uploads",
    "read backs", "swaps", "framebuffer binds", "clears", "cube faces copied", "draw calls in all", "flips in all" };
static uint64_t s_glc_ticks[GLC_COUNT];
static uint64_t s_glc_cpu[GLC_COUNT];   /* the thread's own CPU time in them, 100 ns */
static uint32_t s_glc_n[GLC_COUNT];
static uint32_t s_ov_frames;            /* (defined with the overlay below) */

static uint64_t glc_now(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
/* CPU time of this thread (user + kernel), 100 ns units: the part of a
 * call's wall time the driver spent working rather than waiting. */
static uint64_t glc_cpu(void)
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
        return 0;
    return ((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime)
         + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime);
}
/* RECOMP_NV2A_GL_PERF_PHASES=<seconds> (diagnosis: what limits the GPU):
 * in turn for that long each, 0 as usual, 1 every draw scissored to one
 * pixel (no pixels: what the vertices alone cost), 2 no draws at all (what
 * everything but the GPU's drawing costs). Flips per second by phase on the
 * cost line. -1: off. */
static int s_perf_phase = -1;
static uint32_t s_perf_flips[3];
static uint64_t s_perf_ms[3];

static void perf_phase_update(void)
{
    static DWORD ms, t0, last;
    static int init;
    DWORD now = GetTickCount();
    if (!init) {
        const char *v = getenv("RECOMP_NV2A_GL_PERF_PHASES");
        init = 1;
        if (v && atoi(v) > 0) {
            ms = (DWORD)atoi(v) * 1000u;
            t0 = last = now;
        }
    }
    if (!ms)
        return;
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

/* Make `t` the drawable, its image released from any texture, with the
 * projection that maps surface pixels to it. */
static int target_draw_on(GlTarget *t)
{
    if (t->bound) {
        GLC_BEGIN();
        p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
        GLC_END(GLC_RELEASE);
        t->bound = 0;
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
        glViewport(0, 0, (GLsizei)t->pw, (GLsizei)t->ph);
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
    uint32_t i, w, h, victim = 0;
    uint64_t oldest = ~0ull;
    GlTarget *t;

    if (!gl_init())
        return NULL;
    w = s->width ? s->width : 64;
    h = s->height ? s->height : 64;
    for (i = 0; i < s_num_targets; i++) {
        t = &s_targets[i];
        if (t->color_va != s->color_va)
            continue;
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
        if (!target_create(t, w, h))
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
    if (!target_create(t, w, h))
        return NULL;
    t->color_va = s->color_va;
    t->zeta_va = s->zeta_va;
    t->zeta_format = s->zeta_format;
    return t;
}

/* ---- textures -------------------------------------------------------------
 * Decoded textures by key, decoded again on their first use in a frame (the
 * guest may rewrite one in place) unless RECOMP_NV2A_GL_TEXCACHE=static. */

typedef struct {
    uint32_t key[6];
    GLuint   tex;
    GLenum   target;
    int      filled;
    uint32_t frame;                     /* last decoded in */
    uint64_t last_used;
    uint64_t sig, psig;                 /* guest_dirty signatures at the decode */
    int      watched;                   /* sig/psig are live */
    uint64_t face_drawn[6];             /* a cube's faces taken from a target: its `drawn` then */
} GlTex;

#define TEXCACHE 4096
#define TEXPROBE 16
static GlTex s_tc[TEXCACHE];
/* RECOMP_NV2A_GL_TEXCACHE: unset or "dirty", a texture is decoded again
 * when the title wrote its bytes (or palette) since the last decode, found
 * from the pages (guest_dirty.h; where they are not tracked, on its first use
 * in each frame); "frame" decodes on the first use in every frame; "static"
 * decodes once (benchmarks: in-place rewrites, a menu reusing a texture's
 * memory for the next image, then show the old one). */
static int s_tc_static = -1;            /* 0 dirty, 1 static, 2 frame */

/* No fixed-function texture on the active unit. */
static void unit_off(void)
{
    glDisable(GL_TEXTURE_2D);
    if (s_rect_tex)
        glDisable(GL_TEXTURE_RECTANGLE);
    if (s_cube_tex)
        glDisable(GL_TEXTURE_CUBE_MAP);
}

/* A cube map's six faces (+X -X +Y -Y +Z -Z, GL's order too), each decoded as
 * the image it is. One face looked up as a 2D image gave a reflection that
 * jumped between sky and ground as the surface turned. */
static int upload_cube(const Nv2aGpuTexture *tx, uint32_t *scratch, int filled)
{
    uint32_t f;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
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
    return 1;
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
        if (t->color_va == va && t != cur && t->tex && t->drawn && t->width == tx->width
            && t->height == tx->height && s_frame_no - t->drawn_frame <= CUBE_FACE_FRAMES)
            return t;
    }
    return NULL;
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
            }
            if (s_fbo)
                p_glBindFramebuffer(FBO_FRAMEBUFFER, t->fbo);
            else if (!wglMakeCurrent(t->dc, s_prc))
                continue;
            moved = 1;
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

static GLuint lit_texture(void)
{
    static const uint32_t white = 0xFFFFFFFFu;
    if (!s_lit_tex) {
        glGenTextures(1, &s_lit_tex);
        glBindTexture(GL_TEXTURE_2D, s_lit_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_BGRA, GL_UNSIGNED_BYTE, &white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return s_lit_tex;
}

/* Bind the texture for stage `tx`; returns its GL target (GL_TEXTURE_2D, or
 * GL_TEXTURE_RECTANGLE for a linear texture, which addresses texels and may
 * be any size), 0 when it cannot be decoded. */
static GLenum texcache_bind(const Nv2aGpuTexture *tx, const GlTarget *cur)
{
    static uint32_t *scratch;
    static size_t scratch_n;
    uint32_t key[6], h = 2166136261u, i;
    GlTex *e = NULL, *victim = NULL;
    GLenum dxt = 0;
    int cube = tx->cube && s_cube_tex && tx->width == tx->height;
    size_t texels = (size_t)tx->width * tx->height;
    /* level 0 of a volume texture decodes every slice (phase G1 uploads the
     * first) */
    size_t decoded = texels * (tx->depth > 1 && !tx->cube ? tx->depth : 1u);

    if (s_tc_static < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_TEXCACHE");
        s_tc_static = v && *v == 's' ? 1 : v && *v == 'f' ? 2 : 0;
    }
    if (!texels)
        return 0;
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
    for (i = 0; i < 6; i++)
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
        memset(e, 0, sizeof *e);
        memcpy(e->key, key, sizeof key);
        glGenTextures(1, &e->tex);
        e->target = cube ? GL_TEXTURE_CUBE_MAP : (!tx->normalized && s_rect_tex) ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    }
    e->last_used = ++s_clock;
    glBindTexture(e->target, e->tex);
    {
        int stale;
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();

        if (!e->filled)
            stale = 1;
        else if (s_tc_static == 1)
            stale = 0;
        else if (s_tc_static == 0 && e->watched)
            stale = guest_dirty_changed(mem + tx->offset, tx->bytes, e->sig)
                    || (tx->palette && guest_dirty_changed(mem + tx->palette, 256 * 4, e->psig));
        else
            stale = e->frame != s_frame_no;
        if (stale && s_tc_static == 0 && tx->bytes) {
            /* Watched before the read, so a write while it decodes shows up
             * next time. */
            e->watched = guest_dirty_watch(mem + tx->offset, tx->bytes, &e->sig)
                         && (!tx->palette
                             || guest_dirty_watch(mem + tx->palette, 256 * 4, &e->psig));
        }
        if (!stale)
            goto bound;
        if (dxt) {
            GLsizei bytes = (GLsizei)(texels / (tx->color == 0x0C ? 2 : 1));
            GLC_BEGIN();
            if (e->filled)
                p_glCompressedTexSubImage2D(e->target, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height,
                                            dxt, bytes, mem + tx->offset);
            else
                p_glCompressedTexImage2D(e->target, 0, dxt, (GLsizei)tx->width, (GLsizei)tx->height, 0,
                                         bytes, mem + tx->offset);
            GLC_END(GLC_UPLOAD);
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
                return 0;
            scratch = ns;
            scratch_n = decoded;
        }
        if (cube) {
            if (!upload_cube(tx, scratch, e->filled))
                return 0;
            e->filled = 1;
            e->frame = s_frame_no;
            s_decodes++;
            s_cube_uploads++;
            memset(e->face_drawn, 0, sizeof e->face_drawn);
            goto bound;
        }
        if (!(s_tex_decoder ? s_tex_decoder(tx, scratch) : nv2a_gpu_decode_texture(tx, scratch)))
            return 0;
        {
            /* RECOMP_NV2A_GL_TEX_DUMP=<hex address>:<file.bmp>: the first
             * decode of the texture at that address, as decoded (alpha in
             * the BMP's fourth byte), with its format on the log
             * (diagnosis). */
            static int dump = -1;
            static unsigned long dva;
            static const char *dpath;
            if (dump < 0) {
                const char *e = getenv("RECOMP_NV2A_GL_TEX_DUMP");
                char *end = NULL;
                dump = 0;
                if (e) {
                    dva = strtoul(e, &end, 16);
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
                    uint32_t bytes = tx->width * tx->height * 4;
                    uint8_t hd[54] = { 'B', 'M' };
                    uint32_t v[] = { 54 + bytes, 0, 54, 40, tx->width, 0u - tx->height,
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
            GLC_BEGIN();
            if (e->filled)
                glTexSubImage2D(e->target, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height,
                                GL_BGRA, GL_UNSIGNED_BYTE, scratch);
            else
                glTexImage2D(e->target, 0, GL_RGBA8, (GLsizei)tx->width, (GLsizei)tx->height, 0,
                             GL_BGRA, GL_UNSIGNED_BYTE, scratch);
            GLC_END(GLC_UPLOAD);
        }
        e->filled = 1;
        e->frame = s_frame_no;
        s_decodes++;
    }
bound:
    if (cube && cur)
        cube_faces_from_targets(tx, e, cur);
    return e->target;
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

/* Stage i's texture bound to the active unit; *su, *sv scale the stage's
 * coordinates to the bound texture's. Returns the GL target, 0 for none. */
static GLenum bind_stage_tex(const Nv2aGpuTexture *tx, const GlTarget *cur, float *su, float *sv);

/* Stage 0 bound for the draw; *su, *sv scale the vertices' coordinates to
 * the bound texture's. Returns the enabled GL target, 0 for none. */
static GLenum bind_stage0(const Nv2aGpuDraw *d, const GlTarget *cur, float *su, float *sv)
{
    *su = *sv = 1.0f;
    if (!d->textured)
        return 0;
    return bind_stage_tex(&d->tex[0], cur, su, sv);
}

static GLenum bind_stage_tex(const Nv2aGpuTexture *tx, const GlTarget *cur, float *su, float *sv)
{
    GLenum target = 0;
    uint32_t k;

    *su = *sv = 1.0f;
    if (!tx->valid || !tx->enabled)
        return 0;
    if (tx->color >= 0x2A && tx->color <= 0x31) {
        /* A shadow map: lit until depth textures are compared. */
        glBindTexture(GL_TEXTURE_2D, lit_texture());
        s_shadow_lit++;
        return GL_TEXTURE_2D;
    }
    for (k = 0; k < s_num_targets; k++) {
        GlTarget *src = &s_targets[k];
        if (src->color_va != tx->offset || src == cur || !src->tex || tx->cube)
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
                glBindTexture(GL_TEXTURE_2D, lit_texture());
                target = GL_TEXTURE_2D;
                break;
            }
        }
        /* A guest surface drawn on the GPU: its pbuffer's image. */
        glBindTexture(GL_TEXTURE_2D, src->tex);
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
        target = GL_TEXTURE_2D;
        break;
    }
    if (!target) {
        target = texcache_bind(tx, cur);
        if (!target)
            return 0;
    }
    {
        uint32_t mag = (tx->filter >> 24) & 0xF, min = (tx->filter >> 16) & 0xFF;
        glTexParameteri(target, GL_TEXTURE_WRAP_S, gl_address(tx->addr_u, target));
        glTexParameteri(target, GL_TEXTURE_WRAP_T, gl_address(tx->addr_v, target));
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER,
                        (mag == 2 || mag == 4) ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER,
                        (min == 2 || min == 4 || min == 6) ? GL_LINEAR : GL_NEAREST);
        if (tx->addr_u == 4 || tx->addr_v == 4) {
            GLfloat bc[4];
            bc[0] = (float)((tx->border_color >> 16) & 0xFF) / 255.0f;
            bc[1] = (float)((tx->border_color >> 8) & 0xFF) / 255.0f;
            bc[2] = (float)(tx->border_color & 0xFF) / 255.0f;
            bc[3] = (float)(tx->border_color >> 24) / 255.0f;
            glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, bc);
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

static int apply_state(const Nv2aRenderState *rs, const GlTarget *t)
{
    int has_depth = t->zeta_va != 0;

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
        return 1;
    }
    if (rs->cull_enable) {
        if (rs->cull_face == 0x408)             /* GL_FRONT_AND_BACK: nothing drawn */
            return 0;
        /* Guest windings are mirrored in GL's frame (y up): keep the faces
         * the guest keeps. Back faces culled with CCW fronts means the
         * guest keeps triangles counter-clockwise on its y-down screen,
         * clockwise in GL's. */
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        {
            int front_ccw = rs->front_face == 0x901, cull_back = rs->cull_face != 0x404;
            int keep_screen_ccw = cull_back ? front_ccw : !front_ccw;
            glFrontFace(keep_screen_ccw ? GL_CW : GL_CCW);
        }
    } else {
        glDisable(GL_CULL_FACE);
    }
    if (has_depth && rs->depth_test_enable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(rs->depth_func);
    } else if (has_depth && rs->depth_write) {
        glEnable(GL_DEPTH_TEST);                /* writes need the test on */
        glDepthFunc(GL_ALWAYS);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(has_depth && rs->depth_write ? GL_TRUE : GL_FALSE);
    if (s_depth_clamp) {
        if (rs->depth_clip == 0 || wdepth_near(rs, t->zeta_va, t->zeta_format) > 0.0f)
            glEnable(GL_DEPTH_CLAMP);
        else
            glDisable(GL_DEPTH_CLAMP);
    }
    if (rs->alpha_test_enable) {
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(rs->alpha_func, (float)(rs->alpha_ref & 0xFF) / 255.0f);
    } else {
        glDisable(GL_ALPHA_TEST);
    }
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
    glColorMask((rs->color_mask & 0x00010000u) != 0, (rs->color_mask & 0x00000100u) != 0,
                (rs->color_mask & 0x00000001u) != 0, (rs->color_mask & 0x01000000u) != 0);
    if (rs->stencil_enable && has_depth && t->zeta_format == 2) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(rs->stencil_func, (GLint)(rs->stencil_ref & 0xFF), rs->stencil_func_mask);
        glStencilMask(rs->stencil_write_mask);
        glStencilOp(rs->stencil_fail, rs->stencil_zfail, rs->stencil_zpass);
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    if (rs->poly_offset_fill && (rs->poly_offset_units != 0.0f || rs->poly_offset_factor != 0.0f)) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        /* the vertex program adds a w-buffered draw's units, which are w's */
        glPolygonOffset(rs->poly_offset_factor,
                        wdepth_near(rs, t->zeta_va, t->zeta_format) > 0.0f ? 0.0f : rs->poly_offset_units);
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    return 1;
}

/* ---- the title's vertex programs (phase G2) -------------------------------
 * nv2a_d3d9_vs11.c translates a program once (registers by value, the
 * screen-to-clip epilogue with OpenGL's depth); its vs_1_1 tokens map one to
 * one onto ARB_vertex_program text: r# -> R#, v# -> vertex.attrib[#], c# ->
 * program.local[#], oPos/oFog/oD#/oT# -> result.*. Programs it refuses, and
 * all without ARB_vertex_program, run on the CPU path. RECOMP_NV2A_GL_VP=0
 * keeps everything on the CPU (diagnosis). */

typedef struct {
    uint32_t hash, start;
    GLuint prog;
    Nv2aVs11Info info;
    int failed;
    uint64_t last_use;
    uint32_t bgra;                /* bit i: input v[i] is D3DCOLOR without BGRA ext; x<->z swapped */
    uint32_t wdepth;              /* NV2A_VS11_GL_WDEPTH or 0 */
    int alt;                      /* RECOMP_NV2A_GL_ALT variant (2, 3) or 0 */
} GlVp;

#define VP_CACHE 256
static GlVp s_vpc[VP_CACHE];
static int s_vp_on = -1;
static uint32_t s_vp_made, s_vp_refused, s_vp_draws, s_vp_cpu_draws;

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

static void vp_src(char *b, size_t n, uint32_t t, int scalar, uint32_t bgra)
{
    static const char sw[] = "xyzw";
    uint32_t swz = (t >> 16) & 0xFF;
    size_t l;
    char r[40];
    vp_reg(r, sizeof r, t);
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
 * z swapped (D3DCOLOR read without GL_EXT/ARB_vertex_array_bgra). */
static int vp_text(const uint32_t *tok, uint32_t ntok, uint32_t nconst, char *out, size_t cap,
                   uint32_t bgra)
{
    size_t len = 0;
    uint32_t i = 1, temps = 0, k;
    int arl = 0;
    char d[48], a[48], b2[48], c3[48];

#define PUT(...) do { int w_ = snprintf(out + len, cap - len, __VA_ARGS__); \
        if (w_ < 0 || (size_t)w_ >= cap - len) return 0; len += (size_t)w_; } while (0)
    for (k = 1; k < ntok; k++)
        if ((tok[k] & 0x80000000u) && tok_regtype(tok[k]) == 0)
            temps |= 1u << (tok[k] & 0xF);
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
    /* outputs the program may not write: oD1 (0, 0, 0, 1), oFog 0 */
    PUT("MOV result.color.secondary, outdef;\nMOV result.fogcoord, outdef.x;\n");
    /* texture coordinates the program leaves unwritten are (0, 0, 0, 1), as
     * the NV2A's outputs start: q is 1 for a projective lookup */
    for (k = 0; k < 4; k++)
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
    PUT("END\n");
#undef PUT
    return 1;
}

static uint32_t bgra_inputs(const Nv2aGpuDraw *d);
static float s_draw_wnear;                  /* wdepth_near() of the draw in hand */

static GlVp *vp_lookup(const Nv2aGpuDraw *d, uint32_t wdepth)
{
    static uint32_t tok[NV2A_VS11_MAX_TOKENS];
    static char text[48 * 1024];
    uint32_t h, i, victim = 0, bgra;
    int alt;
    uint64_t oldest = ~0ull;
    static uint64_t clock;
    GlVp *e;

    if (s_vp_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_VP");
        s_vp_on = s_vp && !(v && v[0] == '0');
    }
    if (!s_vp_on)
        return NULL;
    h = nv2a_vs11_hash(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start);
    if (s_alt == 1 && h == (uint32_t)s_alt_vp)
        return NULL;                            /* RECOMP_NV2A_GL_ALT phase 1 */
    if (!h)
        return NULL;
    bgra = bgra_inputs(d);
    alt = h == (uint32_t)s_alt_vp && (s_alt == 2 || s_alt == 3) ? s_alt : 0;
    for (i = 0; i < VP_CACHE; i++) {
        e = &s_vpc[i];
        if ((e->prog || e->failed) && e->hash == h && e->start == d->xf.program_start
            && e->bgra == bgra && e->alt == alt && e->wdepth == wdepth) {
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
    e = &s_vpc[victim];
    if (e->prog)
        p_glDeleteProgramsARB(1, &e->prog);
    memset(e, 0, sizeof *e);
    e->hash = h;
    e->start = d->xf.program_start;
    e->bgra = bgra;
    e->alt = alt;
    e->wdepth = wdepth;
    e->last_use = ++clock;
    if (!nv2a_vs11_translate_ex(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start, tok,
                                NV2A_VS11_MAX_TOKENS, &e->info, NV2A_VS11_GL_DEPTH | wdepth)
        || !vp_text(tok, e->info.ntok, e->info.c_tex + 1, text, sizeof text, bgra)) {
        e->failed = 1;
        if (s_vp_refused++ < 16)
            fprintf(stderr, "  [NV2A-GL] vertex program %08X stays on the CPU: %s\n", h,
                    e->info.fail ? e->info.fail : "token not converted");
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

/* The inputs `mask` reads as float4s, one input's array after another, vertex
 * 0 (d->first) first: `vc` vertices each. Only the vertices of the `n`
 * triangle indices are filled when those are fewer than the range they span. */
static float *pack_inputs(const Nv2aGpuDraw *d, uint32_t mask, const uint32_t *idx, uint32_t n)
{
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
            for (k = 0; k < n; k++)
                if (idx[k] < in)
                    pack_one(at, idx[k], o + 4 * (size_t)idx[k]);
                else
                    memcpy(o + 4 * (size_t)idx[k], at->current, 16);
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
    static uint32_t gen;
    static GlVp *last;
    static int last_alt = -1;
    static uint32_t last_wd;
    uint32_t wd = s_draw_wnear > 0.0f ? NV2A_VS11_GL_WDEPTH : 0;

    if (d->state_gen && d->state_gen == gen && s_alt == last_alt && wd == last_wd)
        return last;
    last = vp_lookup(d, wd);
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
static uint32_t native_inputs(const Nv2aGpuDraw *d, uint32_t mask)
{
    static int on = -1;
    uint32_t i, r = 0;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_NATIVE_ATTRS");
        on = !(e && e[0] == '0');
    }
    if (!on || !d->vertex_count)
        return 0;
    for (i = 0; i < 16; i++) {
        const Nv2aGpuAttr *at = &d->attr[i];
        if (!(mask & (1u << i)) || !at->data || !at->stride || at->size < 1 || at->size > 4
            || !(at->type == 1 || at->type == 2 || at->type == 4 || at->type == 5
                 || (at->type == 0 && at->size == 4)))
            continue;
        if ((uint64_t)(d->vertex_count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size)
            > at->span)
            continue;
        r |= 1u << i;
    }
    return r;
}

/* Without vertex_array_bgra: the D3DCOLOR attributes read natively, which
 * reach the program as B,G,R,A in x,y,z,w (the program swaps x and z). The
 * mask keys the program; draw_vp checks the draw still agrees with it. */
static uint32_t bgra_inputs(const Nv2aGpuDraw *d)
{
    uint32_t n, i, m = 0;

    if (s_attr_bgra)
        return 0;
    n = native_inputs(d, 0xFFFFu);
    for (i = 0; i < 16; i++)
        if ((n & (1u << i)) && d->attr[i].type == 0)
            m |= 1u << i;
    return m;
}

/* The batch's primitive as a triangle list of indices into the packed
 * vertices (0 = d->first); 0 for points and lines. */
static uint32_t build_indices(const Nv2aGpuDraw *d, uint32_t **out)
{
    static uint32_t *idx;
    static uint32_t cap;
    const uint32_t *I = d->indices;
    uint32_t c = d->index_count, f = d->first, vc = d->vertex_count, k, m = 0;
    uint32_t need = 3 * c + 6;

    if (need > cap) {
        uint32_t *n32 = (uint32_t *)realloc(idx, need * sizeof(uint32_t));
        if (!n32)
            return 0;
        idx = n32;
        cap = need;
    }
#define TRI(a, b, e) do { uint32_t i0 = I[a] - f, i1 = I[b] - f, i2 = I[e] - f; \
        if (i0 < vc && i1 < vc && i2 < vc) { idx[m++] = i0; idx[m++] = i1; idx[m++] = i2; } \
    } while (0)
    switch (d->primitive) {
    case 5:  for (k = 0; k + 2 < c; k += 3) TRI(k, k + 1, k + 2); break;
    case 6:  for (k = 0; k + 2 < c; k++)
                 if (k & 1) TRI(k + 1, k, k + 2); else TRI(k, k + 1, k + 2);
             break;
    case 7: case 10: for (k = 1; k + 1 < c; k++) TRI(0, k, k + 1); break;
    case 8:  for (k = 0; k + 3 < c; k += 4) { TRI(k, k + 1, k + 2); TRI(k, k + 2, k + 3); }
             break;
    case 9:  for (k = 0; k + 3 < c; k += 2) { TRI(k, k + 1, k + 3); TRI(k, k + 3, k + 2); }
             break;
    default: return 0;
    }
#undef TRI
    *out = idx;
    return m;
}

/* Draw `d` through its vertex program; 0 when it must take the CPU path. */
static int draw_vp(const Nv2aGpuDraw *d, const Nv2aGpuSurface *s, const GlTarget *t, float su,
                   float sv)
{
    GlVp *vp;
    uint32_t *idx = NULL, n, i, k, native, konst;
    float *v, sx, sy, zmax;
    GLfloat cv[4];

    if (d->xf.mode != NV2A_GPU_XF_PROGRAM || !d->xf.program || (vp = vp_get(d)) == NULL)
        return 0;
    n = build_indices(d, &idx);
    if (!n)
        return 1;                               /* nothing drawn either way */
    native = native_inputs(d, vp->info.inputs);
    if (bgra_inputs(d) != vp->bgra)
        return 0;                               /* colours swapped differently: CPU path */
    for (i = 0, konst = 0; i < 16; i++)
        if ((vp->info.inputs & (1u << i)) && !d->attr[i].data)
            konst |= 1u << i;
    v = pack_inputs(d, vp->info.inputs & ~native & ~konst, idx, n);
    if (!v)
        return 0;
    sx = s->aa_sx ? (float)s->aa_sx : 1.0f;
    sy = s->aa_sy ? (float)s->aa_sy : 1.0f;
    zmax = s->zeta_format == 1 ? 65535.0f : s->zeta_format == 2 ? 16777215.0f : 1.0f;
    glEnable(GL_VERTEX_PROGRAM_ARB);
    p_glBindProgramARB(GL_VERTEX_PROGRAM_ARB, vp->prog);
    for (i = 0; i < vp->info.cmap_n; i++)
        p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, i, d->xf.constants[vp->info.cmap[i]]);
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
    p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, vp->info.c_conv, cv);
    cv[0] = -1.0f; cv[1] = -1.0f; cv[2] = vp->wdepth ? s_draw_wnear : 2.0f; cv[3] = 0.0f;
    p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, vp->info.c_conv + 1, cv);
    cv[0] = su; cv[1] = sv; cv[2] = 1.0f; cv[3] = 1.0f;
    p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, vp->info.c_tex, cv);
    for (i = 0, k = 0; i < 16; i++)
        if (vp->info.inputs & (1u << i)) {
            const Nv2aGpuAttr *at = &d->attr[i];
            GLenum ty;
            if (native & (1u << i)) {
                /* the guest's own bytes; GL fills missing components with
                 * (0, 0, 0, 1) as the NV2A does */
                ty = at->type == 2 ? GL_FLOAT
                     : at->type == 4 || at->type == 0 ? GL_UNSIGNED_BYTE : GL_SHORT;
                p_glVertexAttribPointerARB(i, at->type == 0 && s_attr_bgra ? GL_BGRA : (GLint)at->size,
                                           ty,
                                           at->type == 0 || at->type == 1 || at->type == 4
                                               ? GL_TRUE : GL_FALSE,
                                           (GLsizei)at->stride, at->data);
                p_glEnableVertexAttribArrayARB(i);
            } else if (konst & (1u << i)) {
                p_glVertexAttrib4fvARB(i, at->current);  /* every vertex reads it */
            } else {
                p_glVertexAttribPointerARB(i, 4, GL_FLOAT, GL_FALSE, 16, v + 4 * (size_t)d->vertex_count * k);
                p_glEnableVertexAttribArrayARB(i);
                k++;
            }
        }
    {
        GLC_BEGIN_DRAW();
        if (s_perf_phase == 1) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 1, 1);
        }
        if (s_perf_phase != 2)
            glDrawElements(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_INT, idx);
        if (s_perf_phase == 1)
            glDisable(GL_SCISSOR_TEST);
        GLC_END_DRAW();
    }
    for (i = 0; i < 16; i++)
        if (vp->info.inputs & (1u << i))
            p_glDisableVertexAttribArrayARB(i);
    glDisable(GL_VERTEX_PROGRAM_ARB);
    s_vp_draws++;
    s_tris += n / 3;
    return 1;
}

static GlVp *vp_get(const Nv2aGpuDraw *d);

/* The draw's vertices come from its vertex program on the GPU. */
static int vp_will_run(const Nv2aGpuDraw *d)
{
    return d->xf.program && vp_get(d) != NULL;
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
    uint32_t i, fog;
    int has_vp;
    GlFp *fp;

    if (s_fp_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_FP");
        s_fp_on = s_fp && !(v && v[0] == '0');
    }
    if (!s_fp_on || !d->combiner_active || !d->combiner)
        return 0;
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
        p_glActiveTextureARB(GL_TEXTURE0_ARB + i);
        target = bind_stage_tex(&d->tex[i], cur, &scale[i][0], &scale[i][1]);
        kind[i] = target == GL_TEXTURE_RECTANGLE ? NV2A_RCFP_RECT
                : target == GL_TEXTURE_CUBE_MAP ? NV2A_RCFP_CUBE
                : target ? NV2A_RCFP_2D : NV2A_RCFP_NONE;
    }
    p_glActiveTextureARB(GL_TEXTURE0_ARB);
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
/* NV_texture_shader: the stages' lookups as the NV2A's texture shader
 * (pass-through of the coordinates; later the dot-product modes) */
static int s_nvts;
/* RECOMP_NV2A_GL_NVRC_DIAG=<seconds> (diagnosis): draws with a pass-through
 * stage show, in turn for that long each, 0 their own result, 1 texture 0,
 * 2 texture 1, 3 spare0 after the general stages (opaque); the phase is in
 * the screenshot's name. -1: off. */
static int s_nvrc_diag = -1;
static uint32_t s_nvrc_gen, s_nvrc_fog;  /* the set-up programmed last */
static int s_nvrc_have;

static void nvrc_load(const char *ext)
{
    p_glCombinerParameterfvNV = (PFNCOMBINERPARAMFV)wglGetProcAddress("glCombinerParameterfvNV");
    p_glCombinerParameteriNV = (PFNCOMBINERPARAMI)wglGetProcAddress("glCombinerParameteriNV");
    p_glCombinerInputNV = (PFNCOMBINERINPUT)wglGetProcAddress("glCombinerInputNV");
    p_glCombinerOutputNV = (PFNCOMBINEROUTPUT)wglGetProcAddress("glCombinerOutputNV");
    p_glFinalCombinerInputNV = (PFNFINALCOMBINERINPUT)wglGetProcAddress("glFinalCombinerInputNV");
    p_glCombinerStageParameterfvNV =
        (PFNCOMBINERSTAGEPARAMFV)wglGetProcAddress("glCombinerStageParameterfvNV");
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
    int alpha_bit = (byte & 0x10) != 0;
    GLenum reg = nvrc_reg(byte & 0xF, 0);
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
    GLenum ab = nvrc_out((ocw >> 4) & 0xF), cd = nvrc_out(ocw & 0xF), sum = nvrc_out((ocw >> 8) & 0xF);
    GLenum scale = GL_NONE, bias = GL_NONE;
    GLboolean abdot = portion == GL_RGB && (fl & 2), cddot = portion == GL_RGB && (fl & 1);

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

static void nvrc_final_in(GLenum var, uint32_t byte)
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
    if (!reg) {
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
    glEnable(GL_FOG);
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

/* Bind the stages and program the combiners for the draw; returns 1 when in
 * use, with stage 0's coordinate scale in *su, *sv. */
static int nvrc_begin(const Nv2aGpuDraw *d, const GlTarget *cur, float *su, float *sv)
{
    const Nv2aCombiner *rc = d->combiner;
    uint32_t i, s, n, flags, fog;
    int has_vp;

    if (s_nvrc_on < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_NVRC");
        s_nvrc_on = s_nvrc && !(v && v[0] == '0');
    }
    if (!s_nvrc_on || !d->combiner_active || !rc)
        return 0;
    *su = *sv = 1.0f;
    for (i = 0; i < 4; i++) {
        uint32_t mode = (rc->stage_program >> (5 * i)) & 0x1F;
        GLenum target = 0;
        float u = 1.0f, v = 1.0f;
        p_glActiveTextureARB(GL_TEXTURE0_ARB + i);
        unit_off();
        if (mode == 4 && s_nvts) {
            /* PASSTHRU: the coordinates, clamped, as the stage's colour */
            glTexEnvi(GL_TEXTURE_SHADER_NV, GL_SHADER_OPERATION_NV, GL_PASS_THROUGH_NV);
            continue;
        }
        if (mode != 0 && mode != 5) {
            if (mode > 3)
                s_fp_approx_modes++;            /* dot product, bump: a lookup */
            target = bind_stage_tex(&d->tex[i], cur, &u, &v);
        }
        if (s_nvts)
            glTexEnvi(GL_TEXTURE_SHADER_NV, GL_SHADER_OPERATION_NV, target ? (GLint)target : GL_NONE);
        else if (target)
            glEnable(target);
        if (i == 0) {
            *su = u;
            *sv = v;
        } else if (target && (u != 1.0f || v != 1.0f)) {
            s_nvrc_approx++;                    /* only oT0 is scaled */
        }
    }
    p_glActiveTextureARB(GL_TEXTURE0_ARB);
    if (s_nvts)
        glEnable(GL_TEXTURE_SHADER_NV);
    has_vp = d->xf.mode == NV2A_GPU_XF_PROGRAM && vp_will_run(d);
    fog = (has_vp && d->regs && d->regs[0x02A4 / 4]) ? (d->regs[0x029C / 4] & 0xFFFF) | NV2A_RCFP_FOG_ON
                                                      : 0;
    {
        if (s_nvrc_have && d->state_gen && d->state_gen == s_nvrc_gen && fog == s_nvrc_fog) {
            glEnable(GL_REGISTER_COMBINERS_NV);
            glEnable(GL_PER_STAGE_CONSTANTS_NV);
            glEnable(GL_FOG);
            s_nvrc_draws++;
            return 1;
        }
        s_nvrc_gen = d->state_gen;
        s_nvrc_fog = fog;
        s_nvrc_have = 1;
    }
    {
        float p0 = 0.0f, p1 = 0.0f;
        uint32_t fogc = d->regs ? d->regs[0x02A8 / 4] : 0;      /* SET_FOG_COLOR */
        if (d->regs) {
            memcpy(&p0, &d->regs[0x09C0 / 4], 4);                /* SET_FOG_PARAMS */
            memcpy(&p1, &d->regs[0x09C4 / 4], 4);
        }
        nvrc_fog(fog, fogc, p0, p1);
    }
    while (glGetError() != GL_NO_ERROR)
        ;
    n = rc->control & 0xFF;
    flags = rc->control >> 8;
    if (n > 8)
        n = 8;
    if (n > (uint32_t)s_nvrc_max) {
        n = (uint32_t)s_nvrc_max;
        s_nvrc_approx++;
    }
    if ((rc->color_ocw[0] | rc->alpha_ocw[0]) && !(flags & 1))
        for (s = 0; s < n; s++)
            if (((rc->color_ocw[s] | rc->alpha_ocw[s]) >> 12) & 4)
                s_nvrc_approx++;                /* LSB mux: the PC part has MSB only */
    glEnable(GL_REGISTER_COMBINERS_NV);
    glEnable(GL_PER_STAGE_CONSTANTS_NV);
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
    }
    for (s = 0; s < n; s++) {
        GLenum st = GL_COMBINER0_NV + s;
        uint32_t icw = rc->color_icw[s], aicw = rc->alpha_icw[s];
        GLfloat c[4];
        nvrc_color(rc->factor0[(flags & 0x010) ? s : 0], c);
        p_glCombinerStageParameterfvNV(st, GL_CONSTANT_COLOR0_NV, c);
        nvrc_color(rc->factor1[(flags & 0x100) ? s : 0], c);
        p_glCombinerStageParameterfvNV(st, GL_CONSTANT_COLOR1_NV, c);
        for (i = 0; i < 4; i++) {
            nvrc_in(st, GL_RGB, GL_VARIABLE_A_NV + i, (icw >> (24 - 8 * i)) & 0xFF);
            nvrc_in(st, GL_ALPHA, GL_VARIABLE_A_NV + i, (aicw >> (24 - 8 * i)) & 0xFF);
        }
        nvrc_output(st, GL_RGB, rc->color_ocw[s]);
        nvrc_output(st, GL_ALPHA, rc->alpha_ocw[s]);
    }
    {
        GLfloat c[4];
        nvrc_color(rc->final_c0, c);
        p_glCombinerParameterfvNV(GL_CONSTANT_COLOR0_NV, c);
        nvrc_color(rc->final_c1, c);
        p_glCombinerParameterfvNV(GL_CONSTANT_COLOR1_NV, c);
    }
    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1;
        if (f1 & 0x60)
            s_nvrc_approx++;                    /* complements in the v1 + r0 sum */
        p_glCombinerParameteriNV(GL_COLOR_SUM_CLAMP_NV, (f1 & 0x80) ? GL_TRUE : GL_FALSE);
        for (i = 0; i < 4; i++)
            nvrc_final_in(GL_VARIABLE_A_NV + i, (f0 >> (24 - 8 * i)) & 0xFF);
        nvrc_final_in(GL_VARIABLE_E_NV, (f1 >> 24) & 0xFF);
        nvrc_final_in(GL_VARIABLE_F_NV, (f1 >> 16) & 0xFF);
        nvrc_final_in(GL_VARIABLE_G_NV, (f1 >> 8) & 0xFF);
    } else {
        /* No final combiner: the output is r0. */
        p_glFinalCombinerInputNV(GL_VARIABLE_A_NV, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 1, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 2, GL_ZERO, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glFinalCombinerInputNV(GL_VARIABLE_A_NV + 3, GL_SPARE0_NV, GL_UNSIGNED_IDENTITY_NV, GL_RGB);
        p_glFinalCombinerInputNV(GL_VARIABLE_G_NV, GL_SPARE0_NV, GL_UNSIGNED_IDENTITY_NV, GL_ALPHA);
    }
    {
        GLenum e = glGetError();
        if (e != GL_NO_ERROR) {
            if (s_nvrc_errors++ < 8)
                fprintf(stderr, "  [NV2A-GL] register combiners refused (GL error %04X): control "
                        "%08X stages %08X final %08X/%08X icw0 %08X/%08X ocw0 %08X/%08X\n", e,
                        rc->control, rc->stage_program, rc->final0, rc->final1, rc->color_icw[0],
                        rc->alpha_icw[0], rc->color_ocw[0], rc->alpha_ocw[0]);
            glDisable(GL_REGISTER_COMBINERS_NV);
            glDisable(GL_PER_STAGE_CONSTANTS_NV);
            glDisable(GL_FOG);
            if (s_nvts)
                glDisable(GL_TEXTURE_SHADER_NV);
            for (i = 1; i < 4; i++) {
                p_glActiveTextureARB(GL_TEXTURE0_ARB + i);
                unit_off();
            }
            p_glActiveTextureARB(GL_TEXTURE0_ARB);
            s_nvrc_have = 0;                    /* not the last draw's set-up any more */
            return 0;
        }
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
                s_nvrc_have = 0;                /* the next draw sets the final combiner again */
            }
        }
    }
    s_nvrc_draws++;
    return 1;
}

static void nvrc_end(int on)
{
    uint32_t i;
    if (!on)
        return;
    glDisable(GL_REGISTER_COMBINERS_NV);
    glDisable(GL_PER_STAGE_CONSTANTS_NV);
    glDisable(GL_FOG);
    if (s_nvts)
        glDisable(GL_TEXTURE_SHADER_NV);
    for (i = 1; i < 4; i++) {
        p_glActiveTextureARB(GL_TEXTURE0_ARB + i);
        unit_off();
    }
    p_glActiveTextureARB(GL_TEXTURE0_ARB);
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
    glReadPixels((GLint)(t->width / 2), (GLint)(t->height / 2), 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &c);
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
    if (!s || !c || (t = target_get(s)) == NULL || !target_draw_on(t))
        return;
    s_clears++;
    if (c->x1 <= c->x0 || c->y1 <= c->y0)
        return;
    glEnable(GL_SCISSOR_TEST);
    glScissor((GLint)c->x0, (GLint)c->y0, (GLsizei)(c->x1 - c->x0), (GLsizei)(c->y1 - c->y0));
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
        }
        if (clear_by_quad())
            clear_quad(c, bits, depth);
        else
            glClear(bits);
        GLC_END(GLC_CLEAR);
    }
    glDisable(GL_SCISSOR_TEST);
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

static void draw_in_clip(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static Nv2aD3d9Vtx *buf;
    static uint32_t cap;
    GlTarget *t;
    Nv2aD3d9VtxStats st;
    uint32_t n, need, i;
    float sx, sy, zmax, su, sv;
    GLenum target;
    int textured, use_fp, use_rc = 0, magenta = 0;

    if (!s || !d || (t = target_get(s)) == NULL)
        return;
    alt_update();
    s_draws++;
    s_last_draw_va = s->color_va;
    need = 3 * d->index_count + 6;
    if (cap < need) {
        Nv2aD3d9Vtx *nb = (Nv2aD3d9Vtx *)realloc(buf, need * sizeof *buf);
        if (!nb)
            return;
        buf = nb;
        cap = need;
    }
    sx = s->aa_sx ? (float)s->aa_sx : 1.0f;
    sy = s->aa_sy ? (float)s->aa_sy : 1.0f;
    zmax = s->zeta_format == 1 ? 65535.0f : s->zeta_format == 2 ? 16777215.0f : 1.0f;
    s_draw_wnear = wdepth_near(d->state, t->zeta_va, t->zeta_format);
    if (!target_draw_on(t) || !apply_state(d->state, t))
        return;
    t->drawn = ++s_clock;
    t->drawn_frame = s_frame_no;
    /* The surface clip: a title draws a small view (a track map) whose
     * geometry reaches past it. */
    if (s->clip_w && (s->clip_x || s->clip_y || s->clip_x + s->clip_w < t->pw
                      || s->clip_y + s->clip_h < t->ph)) {
        glEnable(GL_SCISSOR_TEST);
        glScissor((GLint)s->clip_x, (GLint)s->clip_y, (GLsizei)s->clip_w, (GLsizei)s->clip_h);
    }
    use_fp = fp_begin(d, t);
    if (use_fp) {
        su = sv = 1.0f;                         /* the program scales each stage */
    } else if ((use_rc = nvrc_begin(d, t, &su, &sv)) != 0) {
        /* the combiners read the stages they bound */
    } else {
        target = bind_stage0(d, t, &su, &sv);
        textured = target != 0;
        if (!target) {
            glBindTexture(GL_TEXTURE_2D, lit_texture());
            target = GL_TEXTURE_2D;
        }
        unit_off();
        glEnable(target);
        stage0_env(d, textured);
    }
    if (draw_vp(d, s, t, su, sv)) {
        fp_end(use_fp);
        nvrc_end(use_rc);
        trace_draw(s, d, t, "vp", use_fp);
        return;
    }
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
            nvrc_end(use_rc);
            use_fp = use_rc = 0;
            unit_off();
            glDisable(GL_BLEND);
            glDisable(GL_ALPHA_TEST);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        }
    }
    memset(&st, 0, sizeof st);
    n = nv2a_d3d9_build_triangles(d, sx, sy, zmax, buf, cap, &st);
    s_tris += n / 3;
    if (!n) {
        fp_end(use_fp);
        nvrc_end(use_rc);
        return;
    }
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
        glTexCoord2f(v->u * su, v->v * sv);
        glVertex4f(v->x * w, v->y * w, z * w, w);
    }
    glEnd();
    fp_end(use_fp);
    nvrc_end(use_rc);
    trace_draw(s, d, t, "cpu", use_fp);
}

static void gl_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    draw_in_clip(s, d);
    if (s_wrc)
        glDisable(GL_SCISSOR_TEST);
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
    fprintf(stderr, "  [NV2A-GL] 10 s: %u flips, %u clears, %u draws, %u triangles, %u targets; "
            "textures: %u textured draws, %u decodes, %u DXT uploads, %u cube maps, %u sampled a GPU target, %u shadow maps "
            "lit, combiners approximated in %u draws; vertex programs: %u draws on the GPU, %u on the "
            "CPU, %u made, %u refused; combiner programs: %u draws, %u made, %u refused, %u "
            "stage modes approximated; register combiners: %u draws, %u parts approximated, %u "
            "refused\n", s_flips, s_clears, s_draws, s_tris,
            s_num_targets, s_tex_draws, s_decodes, s_dxt_uploads, s_cube_uploads, s_rt_samples, s_shadow_lit, s_rc_approx,
            s_vp_draws, s_vp_cpu_draws, s_vp_made, s_vp_refused, s_fp_draws, s_fp_made,
            s_fp_refused, s_fp_approx_modes, s_nvrc_draws, s_nvrc_approx, s_nvrc_errors);
    {
        LARGE_INTEGER f;
        int k;
        QueryPerformanceFrequency(&f);
        fprintf(stderr, "  [NV2A-GL] 10 s cost (ms wall/ms CPU/count):");
        for (k = 0; k < GLC_COUNT; k++)
            fprintf(stderr, " %s %.0f/%.0f/%u", s_glc_name[k],
                    (double)s_glc_ticks[k] * 1000.0 / (double)f.QuadPart,
                    (double)s_glc_cpu[k] / 10000.0, s_glc_n[k]);
        fprintf(stderr, "; overlay frames %u\n", s_ov_frames);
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
    s_dxt_uploads = s_cube_uploads = 0;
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
 * RECOMP_NV2A_GL_SHOT_SECS seconds (default 30): what a remote machine's
 * screen showed, for its log. One 640x480 readback per shot. */
static void frame_shot(GlTarget *t, int ov)
{
    static const char *dir;
    static int inited;
    static DWORD start, every_ms, next_ms;
    static uint32_t *buf;
    static size_t buf_px;
    DWORD now = GetTickCount();
    uint32_t w = t->width, h = t->height, y;
    const uint32_t *img;
    char path[MAX_PATH];
    FILE *f;

    if (!inited) {
        const char *s = getenv("RECOMP_NV2A_GL_SHOT_SECS");
        dir = getenv("RECOMP_NV2A_GL_SHOTS");
        if (dir && !*dir)
            dir = NULL;
        every_ms = (s && atoi(s) > 0 ? (DWORD)atoi(s) : 30u) * 1000u;
        start = now;
        next_ms = every_ms;
        inited = 1;
        if (dir)
            CreateDirectoryA(dir, NULL);
    }
    if (!dir || now - start < next_ms || !w || !h)
        return;
    next_ms = now - start + every_ms;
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
        for (y = 0; y < h; y++)
            fwrite(img + (size_t)y * w, 4, w, f);
    }
    fclose(f);
}

static void gl_flip(const Nv2aGpuSurface *front)
{
    GlTarget *t;
    RECT rc;
    int ov;
    const char *why = "the swap's framebuffer";

    frame_times_flip();
    s_flips++;
    perf_phase_update();
    if (s_perf_phase >= 0)
        s_perf_flips[s_perf_phase]++;
    s_frame_no++;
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
        fprintf(stderr, "  [NV2A-GL] flip %u shows 0x%08X %ux%u (%s), window %s\n", s_frame_no,
                t ? t->color_va : 0u, t ? t->width : 0u, t ? t->height : 0u, why,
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
        s_current = NULL;
        GetClientRect(s_window, &rc);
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
        glDisable(GL_TEXTURE_2D);
        {
            GLC_BEGIN();
            SwapBuffers(s_wdc);
            GLC_END(GLC_SWAP);
        }
        s_presenting = 1;
    }
    stats();
}

int nv2a_gl_read_surface(uint32_t color_va, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint32_t *argb)
{
    GlTarget *t = find_target(color_va);
    if (!t || w > t->width || h > t->height || x > t->width - w || y > t->height - h
        || !target_draw_on(t))
        return -1;
    {
        GLC_BEGIN();
        glFinish();
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h, GL_BGRA, GL_UNSIGNED_BYTE, argb);
        GLC_END(GLC_READBACK);
    }
    return 0;
}

void nv2a_gl_set_texture_decoder(Nv2aGlTexDecoder fn)
{
    s_tex_decoder = fn;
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

static const Nv2aGpuBackend s_vtbl = { gl_clear, gl_draw_timed, gl_flip_timed };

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
