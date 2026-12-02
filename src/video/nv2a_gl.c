/*
 * The NV2A executor's OpenGL back end (nv2a_gpu_backend.h). See nv2a_gl.h.
 *
 * Phase G1: render targets, clear, flip, render state, textures and the CPU
 * vertex path.
 *
 * Targets. One pbuffer per guest colour surface (with depth and stencil when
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
#include "nv2a_d3d9_verts.h"     /* the CPU vertex path (API independent) */
#include "nv2a_combiner.h"       /* nv2a_rc_eval: stage 0 from the combiners */
#include "nv2a_d3d9_vs11.h"      /* the vertex programs, translated once for both APIs */
#include "nv2a_gl_rcfp.h"        /* the combiners as ARB fragment programs */
#include <math.h>

/* ---- OpenGL and WGL names beyond OpenGL 1.1 ------------------------------ */

#define GL_CLAMP_TO_EDGE            0x812F
#define GL_CLAMP_TO_BORDER          0x812D
#define GL_MIRRORED_REPEAT          0x8370
#define GL_TEXTURE_RECTANGLE        0x84F5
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
static int s_fp;                        /* ARB_fragment_program usable */

/* ---- state --------------------------------------------------------------- */

typedef struct {
    uint32_t    color_va, zeta_va, zeta_format;
    uint32_t    width, height;          /* the guest surface */
    uint32_t    pw, ph;                 /* the pbuffer (powers of two) */
    HPBUFFERARB pb;
    HDC         dc;
    GLuint      tex;                    /* the texture its image binds to */
    int         bound;                  /* its image is bound to tex */
    uint64_t    last_used;
} GlTarget;

#define MAX_TARGETS 64
static GlTarget s_targets[MAX_TARGETS];
static uint32_t s_num_targets;
static GlTarget *s_current;             /* drawable the pbuffer context is on */
static uint64_t s_clock;

static HWND  s_window_req, s_window, s_hidden;
static HDC   s_wdc;                     /* the window's (or hidden window's) DC */
static HGLRC s_wrc;                     /* its context: present, object root */
static HGLRC s_prc;                     /* the pbuffers' context */
static int   s_pbuf_pf;                 /* the pbuffers' pixel format */
static int   s_inited, s_failed, s_registered, s_presenting;
static int   s_depth_clamp, s_rect_tex;
static GLuint s_lit_tex;
static Nv2aGlTexDecoder s_tex_decoder;
static uint32_t s_last_draw_va;

/* statistics, every 10 s */
static DWORD    s_stats_tick;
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
    if (!p_wglChoosePixelFormatARB || !p_wglCreatePbufferARB || !p_wglBindTexImageARB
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
    s_depth_clamp = has_ext(ext, "GL_NV_depth_clamp") || has_ext(ext, "GL_ARB_depth_clamp");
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
    if (!p_wglChoosePixelFormatARB(s_wdc, attr, NULL, 1, &s_pbuf_pf, &count) || !count) {
        fprintf(stderr, "  [NV2A-GL] no pbuffer pixel format (RGBA8, D24S8, bind to texture)\n");
        return 0;
    }
    fprintf(stderr, "  [NV2A-GL] pbuffer targets (format %d), depth clamp %s, rectangle "
            "textures %s, vertex programs %s, combiners %s\n", s_pbuf_pf,
            s_depth_clamp ? "yes" : "no", s_rect_tex ? "yes" : "no", s_vp ? "ARB" : "CPU",
            s_fp ? "ARB fragment programs" : "stage-0 stand-in");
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

static void target_release(GlTarget *t)
{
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

/* Make `t` the drawable, its image released from any texture, with the
 * projection that maps surface pixels to it. */
static int target_draw_on(GlTarget *t)
{
    if (t->bound) {
        p_wglReleaseTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
        t->bound = 0;
    }
    if (s_current != t) {
        if (!wglMakeCurrent(t->dc, s_prc))
            return 0;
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
} GlTex;

#define TEXCACHE 4096
#define TEXPROBE 16
static GlTex s_tc[TEXCACHE];
static int s_tc_static = -1;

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
static GLenum texcache_bind(const Nv2aGpuTexture *tx)
{
    static uint32_t *scratch;
    static size_t scratch_n;
    uint32_t key[6], h = 2166136261u, i;
    GlTex *e = NULL, *victim = NULL;
    size_t texels = (size_t)tx->width * tx->height;
    /* level 0 of a volume texture decodes every slice (phase G1 uploads the
     * first) */
    size_t decoded = texels * (tx->depth > 1 && !tx->cube ? tx->depth : 1u);

    if (s_tc_static < 0) {
        const char *v = getenv("RECOMP_NV2A_GL_TEXCACHE");
        s_tc_static = v && *v == 's';
    }
    if (!texels)
        return 0;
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
        e->target = (!tx->normalized && s_rect_tex) ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
    }
    e->last_used = ++s_clock;
    glBindTexture(e->target, e->tex);
    if (!e->filled || (!s_tc_static && e->frame != s_frame_no)) {
        if (decoded > scratch_n) {
            uint32_t *ns = (uint32_t *)realloc(scratch, decoded * 4);
            if (!ns)
                return 0;
            scratch = ns;
            scratch_n = decoded;
        }
        if (!(s_tex_decoder ? s_tex_decoder(tx, scratch) : nv2a_gpu_decode_texture(tx, scratch)))
            return 0;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (e->filled)
            glTexSubImage2D(e->target, 0, 0, 0, (GLsizei)tx->width, (GLsizei)tx->height, GL_BGRA,
                            GL_UNSIGNED_BYTE, scratch);
        else
            glTexImage2D(e->target, 0, GL_RGBA8, (GLsizei)tx->width, (GLsizei)tx->height, 0,
                         GL_BGRA, GL_UNSIGNED_BYTE, scratch);
        e->filled = 1;
        e->frame = s_frame_no;
        s_decodes++;
    }
    return e->target;
}

static GLint gl_address(uint32_t mode, GLenum target)
{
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
        if (src->color_va != tx->offset || src == cur || !src->pb)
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
        if (!src->bound) {
            p_wglBindTexImageARB(src->pb, WGL_FRONT_LEFT_ARB);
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
        target = texcache_bind(tx);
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
        if (rs->depth_clip == 0)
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
        glPolygonOffset(rs->poly_offset_factor, rs->poly_offset_units);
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

static GlVp *vp_lookup(const Nv2aGpuDraw *d)
{
    static uint32_t tok[NV2A_VS11_MAX_TOKENS];
    static char text[48 * 1024];
    uint32_t h, i, victim = 0, bgra;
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
    if (!h)
        return NULL;
    bgra = bgra_inputs(d);
    for (i = 0; i < VP_CACHE; i++) {
        e = &s_vpc[i];
        if ((e->prog || e->failed) && e->hash == h && e->start == d->xf.program_start
            && e->bgra == bgra) {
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
    e->last_use = ++clock;
    if (!nv2a_vs11_translate_ex(d->xf.program, NV2A_GPU_PROGRAM_SLOTS, d->xf.program_start, tok,
                                NV2A_VS11_MAX_TOKENS, &e->info, NV2A_VS11_GL_DEPTH)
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
    s_vp_made++;
    return e;
}

/* The inputs `mask` reads as float4s, vertex after vertex (from d->first). */
static float *pack_inputs(const Nv2aGpuDraw *d, uint32_t mask, uint32_t *stride)
{
    static float *buf;
    static size_t cap;
    uint32_t na = 0, i, k;
    size_t need;
    float *o;

    for (i = 0; i < 16; i++)
        if (mask & (1u << i))
            na++;
    *stride = 16 * na;
    need = (size_t)d->vertex_count * na * 4;
    if (!need)
        need = 4;                               /* every input read in place */
    if (need > cap) {
        float *nb = (float *)realloc(buf, need * sizeof(float));
        if (!nb)
            return NULL;
        buf = nb;
        cap = need;
    }
    o = buf;
    for (k = 0; k < d->vertex_count; k++)
        for (i = 0; i < 16; i++) {
            const Nv2aGpuAttr *at = &d->attr[i];
            if (!(mask & (1u << i)))
                continue;
            if (at->data && (size_t)k * at->stride + nv2a_gpu_attr_bytes(at->type, at->size)
                                <= at->span)
                nv2a_gpu_attr_decode(at->type, at->size, at->data + (size_t)k * at->stride, o);
            else
                memcpy(o, at->current, 16);
            o += 4;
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

    if (d->state_gen && d->state_gen == gen)
        return last;
    last = vp_lookup(d);
    gen = d->state_gen;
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
    uint32_t *idx = NULL, n, stride, i, k, native, konst;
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
    v = pack_inputs(d, vp->info.inputs & ~native & ~konst, &stride);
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
    p_glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, vp->info.c_conv, cv);
    cv[0] = -1.0f; cv[1] = -1.0f; cv[2] = 2.0f; cv[3] = 0.0f;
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
                p_glVertexAttribPointerARB(i, 4, GL_FLOAT, GL_FALSE, (GLsizei)stride, v + 4 * k);
                p_glEnableVertexAttribArrayARB(i);
                k++;
            }
        }
    glDrawElements(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_INT, idx);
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

/* ---- the back end ---------------------------------------------------------- */

/* RECOMP_NV2A_GL_TRACE=<hex address>[:frame]: every clear and draw into that
 * target during that frame (default 2000), with its state and the target's
 * centre pixel after it (diagnosis). */
static int trace_on(uint32_t va)
{
    static int on = -1;
    static unsigned long tva, tframe = 2000;
    static uint32_t lines;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_GL_TRACE");
        on = e != NULL;
        if (e) {
            char *end;
            tva = strtoul(e, &end, 16);
            if (*end == ':')
                tframe = strtoul(end + 1, NULL, 10);
        }
    }
    return on && va == (uint32_t)tva && s_frame_no == tframe && lines++ < 400;
}

static uint32_t centre_pixel(const GlTarget *t)
{
    uint32_t c = 0;
    glReadPixels((GLint)(t->width / 2), (GLint)(t->height / 2), 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &c);
    return c;
}

static void gl_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *rs, const Nv2aGpuClear *c)
{
    GlTarget *t;
    GLbitfield bits = 0;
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
        glClearDepth(t->zeta_format == 1 ? (double)(c->zstencil & 0xFFFF) / 65535.0
                                         : (double)(c->zstencil >> 8) / 16777215.0);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if ((c->flags & 0x2) && t->zeta_va && t->zeta_format == 2) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(c->zstencil & 0xFF));
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    if (bits)
        glClear(bits);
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
            "%X/%X/%X mask %08X atest %u/%X/%u stencil %u; tex %08X %08X %08X %08X -> centre %08X\n",
            path, d->primitive, d->index_count, fp, s_last_fp, s->zeta_va,
            r ? r->depth_test_enable : 0, r ? r->depth_func : 0, r ? r->depth_write : 0,
            r ? r->blend_enable : 0, r ? r->blend_src : 0, r ? r->blend_dst : 0, r ? r->blend_eq : 0,
            r ? r->color_mask : 0, r ? r->alpha_test_enable : 0, r ? r->alpha_func : 0,
            r ? r->alpha_ref : 0, r ? r->stencil_enable : 0, d->tex[0].offset, d->tex[1].offset,
            d->tex[2].offset, d->tex[3].offset, centre_pixel(t));
}

static void gl_draw(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d)
{
    static Nv2aD3d9Vtx *buf;
    static uint32_t cap;
    GlTarget *t;
    Nv2aD3d9VtxStats st;
    uint32_t n, need, i;
    float sx, sy, zmax, su, sv;
    GLenum target;
    int textured, use_fp, magenta = 0;

    if (!s || !d || (t = target_get(s)) == NULL)
        return;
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
    if (!target_draw_on(t) || !apply_state(d->state, t))
        return;
    use_fp = fp_begin(d, t);
    if (use_fp) {
        su = sv = 1.0f;                         /* the program scales each stage */
    } else {
        target = bind_stage0(d, t, &su, &sv);
        textured = target != 0;
        if (!target) {
            glBindTexture(GL_TEXTURE_2D, lit_texture());
            target = GL_TEXTURE_2D;
        }
        glDisable(GL_TEXTURE_2D);
        if (s_rect_tex)
            glDisable(GL_TEXTURE_RECTANGLE);
        glEnable(target);
        stage0_env(d, textured);
    }
    if (draw_vp(d, s, t, su, sv)) {
        fp_end(use_fp);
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
            use_fp = 0;
            glDisable(GL_TEXTURE_2D);
            if (s_rect_tex)
                glDisable(GL_TEXTURE_RECTANGLE);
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
        return;
    }
    glBegin(GL_TRIANGLES);
    for (i = 0; i < n; i++) {
        const Nv2aD3d9Vtx *v = &buf[i];
        float w = v->rhw > 0.0f ? 1.0f / v->rhw : 1.0f;
        if (magenta)
            glColor4ub(255, 0, 255, 255);
        else
            glColor4ub((GLubyte)(v->diffuse >> 16), (GLubyte)(v->diffuse >> 8), (GLubyte)v->diffuse,
                       (GLubyte)(v->diffuse >> 24));
        glTexCoord2f(v->u * su, v->v * sv);
        glVertex4f(v->x * w, v->y * w, v->z * w, w);
    }
    glEnd();
    fp_end(use_fp);
    trace_draw(s, d, t, "cpu", use_fp);
}

static GlTarget *find_target(uint32_t va)
{
    uint32_t i;
    for (i = 0; i < s_num_targets && va; i++)
        if (s_targets[i].color_va == va && s_targets[i].pb)
            return &s_targets[i];
    return NULL;
}

static void stats(void)
{
    DWORD now = GetTickCount();
    if (now - s_stats_tick < 10000)
        return;
    fprintf(stderr, "  [NV2A-GL] 10 s: %u flips, %u clears, %u draws, %u triangles, %u targets; "
            "textures: %u textured draws, %u decodes, %u sampled a GPU target, %u shadow maps "
            "lit, combiners approximated in %u draws; vertex programs: %u draws on the GPU, %u on the "
            "CPU, %u made, %u refused; combiner programs: %u draws, %u made, %u refused, %u "
            "stage modes approximated\n", s_flips, s_clears, s_draws, s_tris,
            s_num_targets, s_tex_draws, s_decodes, s_rt_samples, s_shadow_lit, s_rc_approx,
            s_vp_draws, s_vp_cpu_draws, s_vp_made, s_vp_refused, s_fp_draws, s_fp_made,
            s_fp_refused, s_fp_approx_modes);
    s_stats_tick = now;
    s_flips = s_clears = s_draws = s_tris = s_tex_draws = s_decodes = s_rt_samples = 0;
    s_shadow_lit = s_rc_approx = s_vp_draws = s_vp_cpu_draws = 0;
    s_fp_draws = s_fp_approx_modes = 0;
}

/* Show the swap's framebuffer (else the last draw's surface, else the
 * frame's largest) in the window, row 0 at the top. */
static void gl_flip(const Nv2aGpuSurface *front)
{
    GlTarget *t;
    RECT rc;
    const char *why = "the swap's framebuffer";

    s_flips++;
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
            if (s_targets[k].pb && nv2a_gl_read_surface(s_targets[k].color_va, s_targets[k].width / 2,
                                                        s_targets[k].height / 2, 1, 1, &c) == 0)
                fprintf(stderr, "  [NV2A-GL]   target 0x%08X %ux%u%s: centre 0x%08X\n",
                        s_targets[k].color_va, s_targets[k].width, s_targets[k].height,
                        s_targets[k].zeta_va ? " +depth" : "", c);
    }
    if (s_frame_no % 600 == 1)
        fprintf(stderr, "  [NV2A-GL] flip %u shows 0x%08X %ux%u (%s), window %s\n", s_frame_no,
                t ? t->color_va : 0u, t ? t->width : 0u, t ? t->height : 0u, why,
                s_window ? "set" : "none");
    if (t && s_window && wglMakeCurrent(s_wdc, s_wrc)) {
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
        glBindTexture(GL_TEXTURE_2D, t->tex);
        if (!t->bound) {
            p_wglBindTexImageARB(t->pb, WGL_FRONT_LEFT_ARB);
            t->bound = 1;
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
        SwapBuffers(s_wdc);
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
    glFinish();
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels((GLint)x, (GLint)y, (GLsizei)w, (GLsizei)h, GL_BGRA, GL_UNSIGNED_BYTE, argb);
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

static const Nv2aGpuBackend s_vtbl = { gl_clear, gl_draw, gl_flip };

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
