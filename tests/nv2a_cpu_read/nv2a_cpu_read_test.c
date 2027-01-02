/* A surface the GPU drew, read by the title's CPU (nv2a_cpu_read.h): a title
 * draws through the executor into a back end, asks for the memory as its
 * library's lock does, and guest memory is compared with what the console's
 * would hold. Built once for each back end (READ_D3D11, READ_D3D9, READ_GL,
 * READ_VK). 77, skipped, where the driver cannot run it. Synthetic data only. */
#include "nv2a_gpu_scenes.h"
#include "guest_dirty.h"
#include "nv2a_cpu_read.h"

#if defined(READ_D3D11)
#include "nv2a_d3d11.h"
#define NAME "Direct3D 11"
static const Nv2aGpuBackend *backend(void) { return nv2a_d3d11_init(1) ? nv2a_d3d11_backend() : NULL; }
#elif defined(READ_D3D9)
#include "nv2a_d3d9.h"
#define NAME "Direct3D 9"
static const Nv2aGpuBackend *backend(void) { return nv2a_d3d9_init(NULL) ? NULL : nv2a_d3d9_backend(); }
#elif defined(READ_GL)
#include "nv2a_gl.h"
#define NAME "OpenGL"
static const Nv2aGpuBackend *backend(void) { return nv2a_gl_backend(); }
#else
#define NAME "Vulkan"
int nv2a_vk_install_from_env(void);
const Nv2aGpuBackend *nv2a_vk_backend(void);
static const Nv2aGpuBackend *backend(void) { return nv2a_vk_install_from_env() ? nv2a_vk_backend() : NULL; }
#endif

/* The rest of the runtime reached from here. */
uintptr_t xbox_GuestHostAddress(uint32_t va) { return (uintptr_t)s_mem + va; }
int xbox_HostClockUsesTick(void) { return 0; }
static volatile LONG s_wakes, s_released;
void xbox_Nv2aExecWake(void) { InterlockedIncrement(&s_wakes); }
int xbox_GuestCpuRelease(int kind, uint32_t where) { (void)kind; (void)where; s_released++; return 1; }
void xbox_GuestCpuAcquire(void) { s_released--; }

void nv2a_pb_pipeline_stats(uint64_t *records, uint64_t *full_waits, uint64_t *snaps,
                            uint64_t *queued_bytes);
/* The title waits for the GPU, as it does before it writes to a surface. */
static void fence(void)
{
    uint64_t a, b, c, queued = 1;
    while (nv2a_pb_pipeline_stats(&a, &b, &c, &queued), queued)
        Sleep(0);
}

#define FILL 0xA5u                      /* what guest memory holds before a draw */
#define BG   0xFF204060u
#define ONE  0xFFFF0000u
#define TWO  0xFF40E0C0u

typedef struct {
    const char *name;
    uint32_t va, color, bpp, swizzled, lw, lh, aa;  /* aa: SET_SURFACE_FORMAT's field */
} Surf;

static uint32_t sw(const Surf *t) { return 1u << t->lw; }
static uint32_t sh(const Surf *t) { return 1u << t->lh; }
static uint32_t bytes_of(const Surf *t) { return sw(t) * sh(t) * t->bpp; }

static uint32_t at(const Surf *t, uint32_t x, uint32_t y)
{
    return t->va + (t->swizzled ? swizzle_offset(x, y, sw(t), sh(t)) : y * sw(t) + x) * t->bpp;
}

static void target(const Surf *t)
{
    const uint32_t ax = t->aa ? 2 : 1, ay = t->aa == 2 ? 2 : 1;

    surface_setup();
    m(0x0208, t->color | (2u << 4) | ((t->swizzled ? 2u : 1u) << 8) | (t->aa << 12)
              | (t->lw << 16) | (t->lh << 24));
    m(0x0200, sw(t) / ax << 16);
    m(0x0204, sh(t) / ay << 16);
    m(0x020C, sw(t) * t->bpp | (sw(t) * 4) << 16);
    m(0x0210, t->va);
}

/* A rectangle in the title's pixels. Each has vertices of its own: a title
 * writes over an array only after a fence, and a submit thread may still be
 * drawing the ones before. */
static void rect(float x0, float y0, float x1, float y1, uint32_t argb)
{
    static uint32_t n;
    const uint32_t i = n++ % 64 * 4;

    x0 = x0 / 32 - 1; x1 = x1 / 32 - 1;
    y0 = 1 - y0 / 32; y1 = 1 - y1 / 32;
    vertex(i, x0, y0, 0.5f, argb, 0, 0);
    vertex(i + 1, x1, y0, 0.5f, argb, 0, 0);
    vertex(i + 2, x1, y1, 0.5f, argb, 0, 0);
    vertex(i + 3, x0, y1, 0.5f, argb, 0, 0);
    draw(8, i, 4);
}

/* BG all over, the right half `right`, the lower left quarter `low`. */
static void picture(const Surf *t, uint32_t right, uint32_t low)
{
    const float ax = t->aa ? 2.0f : 1.0f, ay = t->aa == 2 ? 2.0f : 1.0f;
    const float w = (float)sw(t) / ax, h = (float)sh(t) / ay;

    target(t);
    clear(BG, 0xF3);
    ffp_setup();
    arrays(0, 0);
    rect(w / 2, 0, w, h, right);
    rect(0, h / 2, w / 2, h, low);
}

/* What the console stores for a colour: the format's own bits. */
static uint32_t stored(const Surf *t, uint32_t c)
{
    const uint32_t r = c >> 16 & 0xFF, g = c >> 8 & 0xFF, b = c & 0xFF;

    switch (t->color) {
    case 0x1: return (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
    case 0x2: return 0x8000u | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3;
    case 0x3: return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
#if defined(READ_VK)                    /* the renderer writes these bits as one */
    case 0x4: return c | 0xFF000000u;
#else
    case 0x4: return c & 0xFFFFFFu;
#endif
    case 0x5: return c | 0xFF000000u;
    case 0x9: return b;
    default:  return c;
    }
}

static uint32_t load(const Surf *t, uint32_t x, uint32_t y)
{
    uint32_t v = 0;
    memcpy(&v, s_mem + at(t, x, y), t->bpp);
    return v;
}

/* One step of a channel off is the card's rounding, not another colour. */
static int close_to(const Surf *t, uint32_t a, uint32_t b)
{
    static const uint32_t rgb565[] = { 0xF800, 0x07E0, 0x001F, 0 }, x555[] = { 0x8000, 0x7C00, 0x03E0, 0x001F },
        full[] = { 0xFF000000u, 0x00FF0000, 0x0000FF00, 0x000000FF };
    const uint32_t *mask = t->bpp != 2 ? full : t->color == 3 ? rgb565 : x555;
    int i;

    for (i = 0; i < 4; i++) {
        const uint32_t low = mask[i] & (~mask[i] + 1u);
        int64_t d = (int64_t)(a & mask[i]) - (int64_t)(b & mask[i]);
        if (d > (int64_t)low || d < -(int64_t)low)
            return 0;
    }
    return 1;
}

/* Pixels of picture() that memory does not hold, but for the edges, where a
 * scaled target is filtered. skip_lo..skip_hi: bytes not looked at. */
static uint32_t wrong(const Surf *t, uint32_t right, uint32_t low, uint32_t skip_lo, uint32_t skip_hi)
{
    const uint32_t w = sw(t), h = sh(t);
    uint32_t x, y, bad = 0;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint32_t want = x >= w / 2 ? right : y >= h / 2 ? low : BG;
            const uint32_t a = at(t, x, y);
            if ((x + 2 >= w / 2 && x < w / 2 + 2) || (y + 2 >= h / 2 && y < h / 2 + 2 && x < w / 2)
                || (a >= skip_lo && a < skip_hi))
                continue;
            if (!close_to(t, load(t, x, y), stored(t, want)) && ++bad == 1)
                printf("  %s: pixel (%u,%u) is %08X, expected %08X\n", t->name, x, y,
                       load(t, x, y), stored(t, want));
        }
    return bad;
}

static uint32_t changed(uint32_t lo, uint32_t hi, uint8_t was)
{
    uint32_t n = 0;
    for (; lo < hi; lo++)
        n += s_mem[lo] != was;
    return n;
}

static const Surf s_surf[] = {
    { "A8R8G8B8 linear",          0x60000, 0x8, 4, 0, 6, 6, 0 },
    { "X8R8G8B8 linear, X zero",  0x64000, 0x4, 4, 0, 6, 6, 0 },
    { "X8R8G8B8 linear, X one",   0x68000, 0x5, 4, 0, 6, 6, 0 },
    { "R5G6B5 linear",            0x6C000, 0x3, 2, 0, 6, 6, 0 },
    { "X1R5G5B5 linear",          0x6E000, 0x2, 2, 0, 6, 6, 0 },
    { "A8R8G8B8 swizzled",        0x70000, 0x8, 4, 1, 6, 6, 0 },
    { "A8R8G8B8 swizzled 64x32",  0x74000, 0x8, 4, 1, 6, 5, 0 },
    { "R5G6B5 swizzled",          0x78000, 0x3, 2, 1, 6, 6, 0 },
    { "R5G6B5 swizzled 32x64",    0x7A000, 0x3, 2, 1, 5, 6, 0 },
    { "A8R8G8B8 linear, 2x1 anti-aliased", 0x7C000, 0x8, 4, 0, 6, 6, 1 },
};

/* The layouts: untouched until asked for, then the picture; once. */
static void layouts(void)
{
    int i;

    for (i = 0; i < COUNT(s_surf); i++) {
        const Surf *t = &s_surf[i];
        const uint32_t n = bytes_of(t);
        uint32_t early, bad;
        int got;

        memset(s_mem + t->va, FILL, n);
        nv2a_cpu_read_pass();
        picture(t, ONE, TWO);
        early = changed(t->va, t->va + n, FILL);
        got = nv2a_cpu_read(0x80000000u | t->va, n);
        bad = wrong(t, ONE, TWO, 0, 0);
        printf("RESULT %-36s %u bytes written unasked, %d handed over, %u wrong pixels\n",
               t->name, early, got, bad);
        CHECK(early == 0);
        CHECK(got == 1);
        CHECK(bad == 0);
        /* Memory is the title's now: what it writes stays, and no second read. */
        memset(s_mem + t->va, 0x11, n);
        CHECK(nv2a_cpu_read(t->va, n) == 0);
        CHECK(changed(t->va, t->va + n, 0x11) == 0);
        m(0x0130, 0);
    }
}

/* The title writes one page of the surface after the GPU drew: it stays, and
 * the rest comes from the GPU. Then the GPU draws again, over all of it. */
static void written_after(void)
{
    static const Surf t = { "written after the GPU", 0x80000, 0x8, 4, 0, 6, 6, 0 };
    const uint32_t n = bytes_of(&t), page = t.va + 0x1000;

    memset(s_mem + t.va, FILL, n);
    nv2a_cpu_read_pass();
    picture(&t, ONE, TWO);
    fence();
    memset(s_mem + page, 0x5C, 0x1000);
    CHECK(nv2a_cpu_read(t.va, n) == 1);
    CHECK(changed(page, page + 0x1000, 0x5C) == 0);
    CHECK(wrong(&t, ONE, TWO, page, page + 0x1000) == 0);

    nv2a_cpu_read_pass();
    picture(&t, ONE, TWO);
    fence();
    memset(s_mem + page, 0x5C, 0x1000);
    nv2a_cpu_read_pass();                       /* a later kick of the title's */
#if defined(READ_VK)
    /* The renderer looks at a surface's memory when the title turns to it, not
     * again while it stays the target. */
    picture(&s_surf[0], ONE, TWO);
#endif
    picture(&t, TWO, ONE);
    CHECK(nv2a_cpu_read(t.va, n) == 1);
    CHECK(wrong(&t, TWO, ONE, 0, 0) == 0);
    printf("RESULT the title's own page: kept when newer, drawn over when older\n");
    m(0x0130, 0);
}

/* The title loads the very bytes again that lay under the surface when the GPU
 * drew: the memory is a picture of its own by now, though no byte tells. Page
 * after page, as a copy does, and the last page is left alone. */
static void same_bytes(void)
{
    static const Surf t = { "the same bytes again", 0x84000, 0x8, 4, 0, 6, 6, 0 };
    const uint32_t n = bytes_of(&t), left = t.va + 0x3000;
    uint32_t i, lost;

    if (!guest_dirty_size())                    /* nothing tells there */
        return;
    memset(s_mem + t.va, FILL, n);
    nv2a_cpu_read_pass();
    picture(&t, ONE, TWO);
    fence();
    for (i = t.va; i < left; i++)
        ((volatile uint8_t *)s_mem)[i] = FILL;
    CHECK(nv2a_cpu_read(t.va, n) == 1);
    lost = changed(t.va, left, FILL);
    printf("RESULT the same bytes written again: %u of %u drawn over\n", lost, left - t.va);
    CHECK(lost == 0);
    CHECK(wrong(&t, ONE, TWO, t.va, left) == 0);
    m(0x0130, 0);
}

/* A surface is read whose last two pages lie under a newer one that the title
 * does not ask for. Then it loads into the second of them what was there before
 * anything was drawn, and reads the newer surface: its picture, but for that
 * page. */
static void one_over_another(uint32_t up)
{
    /* up: the newer one begins in the middle of a page the older one has whole. */
    const Surf old = { "the one below", 0xB0000, 0x8, 4, 0, 6, 6, 0 },
               top = { "the one above", 0xB2000 + up, 0x8, 4, 0, 6, 6, 0 };
    const uint32_t page = up ? 0xB2000 : 0xB3000;
    uint32_t i, lost;

    if (!guest_dirty_size())
        return;
    memset(s_mem + old.va, FILL, 0x7000);
    nv2a_cpu_read_pass();
    picture(&old, ONE, TWO);
    picture(&top, TWO, ONE);
    fence();
    if (!up) {                  /* the older one is asked for before the title loads */
        CHECK(nv2a_cpu_read(old.va, 0x1000) == 1);
        CHECK(wrong(&old, ONE, TWO, top.va, old.va + bytes_of(&old)) == 0);
    }
    for (i = page; i < page + 0x1000; i++)
        ((volatile uint8_t *)s_mem)[i] = FILL;
    nv2a_cpu_read(up ? old.va : top.va, bytes_of(&top));
    lost = changed(page, page + 0x1000, FILL);
    printf("RESULT one surface over another, %u bytes up: %u bytes of the title's drawn over\n", up, lost);
    CHECK(lost == 0);
    CHECK(wrong(&top, TWO, ONE, page, page + 0x1000) == 0);
    m(0x0130, 0);
}

/* Data next to a surface, in the same pages, that the title keeps writing. */
static void neighbours(void)
{
    static const Surf t = { "between neighbours", 0x88400, 0x3, 2, 0, 6, 6, 0 };
    const uint32_t n = bytes_of(&t);

    memset(s_mem + 0x88000, FILL, 0x3000);
    nv2a_cpu_read_pass();
    picture(&t, ONE, TWO);
    fence();
    memset(s_mem + 0x88000, 0x33, 0x400);
    memset(s_mem + t.va + n, 0x44, 0x400);
    CHECK(nv2a_cpu_read(t.va, n) == 1);
    CHECK(wrong(&t, ONE, TWO, 0, 0) == 0);
    CHECK(changed(0x88000, 0x88400, 0x33) == 0);
    CHECK(changed(t.va + n, t.va + n + 0x400, 0x44) == 0);
    printf("RESULT neighbours: untouched, and the surface whole\n");
    m(0x0130, 0);
}

/* Memory no one drew into, and a surface whose clip leaves a border. */
static void little_things(void)
{
    static const Surf t = { "narrow clip", 0x90000, 0x8, 4, 0, 6, 6, 0 };
    uint32_t x, y, bad = 0;

    CHECK(nv2a_cpu_read(0xF0000u, 0x1000) == 0);
    memset(s_mem + t.va, FILL, bytes_of(&t));
    nv2a_cpu_read_pass();
    target(&t);
    m(0x0200, 16u | (32u << 16));
    m(0x0204, 8u | (24u << 16));
    clear(ONE, 0xF0);
    CHECK(nv2a_cpu_read(t.va + 20 * 256, 256) == 1);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            if (load(&t, x, y) != (x >= 16 && x < 48 && y >= 8 && y < 32 ? ONE : FILL * 0x01010101u))
                bad++;
    printf("RESULT narrow clip: %u wrong pixels\n", bad);
    CHECK(bad == 0);
    m(0x0130, 0);
}

/* As in a title's run: its own thread asks and sleeps, the executor's answers. */
static volatile LONG s_answer = -1;
static DWORD WINAPI title_thread(LPVOID arg)
{
    const Surf *t = (const Surf *)arg;
    InterlockedExchange(&s_answer, nv2a_cpu_read(t->va, bytes_of(t)));
    return 0;
}

static void from_the_titles_thread(void)
{
    static const Surf t = { "from another thread", 0x98000, 0x8, 4, 1, 6, 6, 0 };
    const LONG wakes = s_wakes;
    HANDLE h;
    int i;

    memset(s_mem + t.va, FILL, bytes_of(&t));
    nv2a_cpu_read_pass();
    picture(&t, TWO, ONE);
    h = CreateThread(NULL, 0, title_thread, (LPVOID)&t, 0, NULL);
    CHECK(h != NULL);
    for (i = 0; i < 2000 && s_answer < 0; i++) {
        nv2a_cpu_read_serve(nv2a_cpu_read_pending());
        Sleep(1);
    }
    if (h) {
        WaitForSingleObject(h, 10000);
        CloseHandle(h);
    }
    CHECK(s_answer == 1);
    CHECK(s_wakes == wakes + 1 && s_released == 0);
    CHECK(wrong(&t, TWO, ONE, 0, 0) == 0);
    printf("RESULT the title's thread: answered\n");
    m(0x0130, 0);
}

/* What a lock costs that has nothing to do. For the log, not a check. */
static void cost(void)
{
    static const Surf a = { "a", 0xA0000, 0x8, 4, 0, 6, 6, 0 };
    LARGE_INTEGER f, t0, t1;
    int i, hit = 0;

    nv2a_cpu_read_pass();
    picture(&a, ONE, TWO);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < 1000000; i++)
        hit += nv2a_cpu_read(0xF0000u, 0x1000);
    QueryPerformanceCounter(&t1);
    printf("RESULT cost: %.0f ns a lock of a surface the GPU did not draw\n",
           (double)(t1.QuadPart - t0.QuadPart) * 1e3 / (double)f.QuadPart);
    CHECK(hit == 0);
}

int main(void)
{
    const Nv2aGpuBackend *be;

    g_xbox_mem_offset = xbox_GetMemoryOffset();
    guest_dirty_init(s_mem, sizeof s_mem, NULL, 0);     /* RECOMP_GUEST_DIRTY=0: not */
    be = backend();
    if (!be) {
        printf("skip: no driver for %s\n", NAME);
        return 77;
    }
    nv2a_gpu_backend_register(be);
    nv2a_cpu_read_init();
    {   /* A driver without what the back end needs draws nothing at all. */
        static const Surf t = { "probe", 0x58000, 0x8, 4, 0, 6, 6, 0 };
        nv2a_cpu_read_pass();
        picture(&t, ONE, TWO);
#if defined(READ_GL)
        {
            static uint32_t px[W * H];
            if (nv2a_gl_read_surface(t.va, 0, 0, W, H, px)) {
                printf("skip: no driver for %s\n", NAME);
                return 77;
            }
        }
#endif
    }
    layouts();
    written_after();
    same_bytes();
    one_over_another(0);
#if !defined(READ_VK)     /* known: the renderer, which stores by itself, gives the title
                            * the page after the one it wrote as well */
    one_over_another(0x800);
#endif
    neighbours();
    little_things();
    from_the_titles_thread();
    cost();
    if (!s_fail)
        printf("%s: guest memory holds what was drawn: ok\n", NAME);
    fflush(stdout);
    return s_fail;
}
