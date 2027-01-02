/* What the GPU drew, for the title's own CPU code. See nv2a_cpu_read.h.
 *
 * The table of drawn surfaces and everything that touches a pixel belongs to
 * the executor's thread. The title's thread only looks whether a surface it
 * is about to read is in the table with newer pixels, and if so posts a
 * request and sleeps until the executor has answered it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"                /* the Win32 names, xbox_GuestCpu* */
#include "xbox_memory_layout.h"    /* XBOX_HOST_ADDR, xbox_Nv2aExecWake */
#include "nv2a_cpu_read.h"
#include "nv2a_gpu_backend.h"
#include "guest_dirty.h"
#include "platform/host_time.h"
#include "../d3d/d3d8_swizzle.h"

#define SURFACES  128              /* a race uses a few dozen */
#define PAGE      4096u
#define ADDR_BITS 0x0FFFFFFFu      /* the views of memory differ above these */

/* A page of a surface when the GPU last began to draw into it: the write
 * generation (plus one; 0: not watched), how many of the writes were surely the
 * title's, and a hash of the surface's bytes. */
typedef struct {
    uint32_t gen, wrote, hash;
    uint32_t keep;                 /* while storing: the title's bytes stay (ALIKE: no
                                    * byte differs, but it surely wrote there) */
} Page;

typedef struct {
    /* Read by the title's threads. */
    volatile uint32_t lo, hi;      /* guest bytes, ADDR_BITS only */
    volatile uint32_t dirty;       /* drawn since guest memory last had it */
    /* The executor's. */
    uint32_t order;                /* when it was last drawn into */
    uint32_t x0, y0, x1, y1;       /* what was drawn since then, real pixels */
    Nv2aGpuSurface s;
    Page *page;
    uint32_t pages, room;
    uint32_t epoch, looked;        /* guest_dirty_epoch at the last look */
    uint64_t sig;                  /* the watched pages' generations, summed */
} Drawn;

enum { ALIKE = 2 };

static Drawn s_drawn[SURFACES];
static volatile uint32_t s_top;    /* entries in use */
static uint32_t s_order;
static uint32_t s_handed;          /* surfaces written so far */

/* ---- the surfaces ------------------------------------------------------- */

static uint32_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n, v;

    for (; n >= 8; p += 8, n -= 8) {
        memcpy(&v, p, 8);
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    v = 0;
    memcpy(&v, p, n);
    h = (h ^ v) * 0xFF51AFD7ED558CCDull;
    return (uint32_t)(h ^ (h >> 32));
}

static uint8_t *host(const Drawn *d)
{
    return (uint8_t *)XBOX_HOST_ADDR(d->s.color_va);
}

/* The surface's bytes that lie in its page k, as offsets into it. */
static void page_span(const Drawn *d, uint32_t k, uint32_t *from, uint32_t *to)
{
    uint32_t base = (d->lo & ~(PAGE - 1)) + k * PAGE;

    *from = base > d->lo ? base - d->lo : 0;
    *to = (base + PAGE < d->hi ? base + PAGE : d->hi) - d->lo;
}

static uint32_t page_hash(const Drawn *d, uint32_t k)
{
    uint32_t from, to;

    page_span(d, k, &from, &to);
    return hash_bytes(host(d) + from, to - from);
}

/* The pages no one else has a byte in, [*k0, *k1) of the surface's own, and
 * their numbers for guest_dirty.h from *first. 0 where writes are not tracked.
 * A page shared with something else is not watched: the title may write there
 * all the time, and each write after a watch faults. It is read instead. */
static int pages_own(const Drawn *d, uint32_t *k0, uint32_t *k1, size_t *first)
{
    uint32_t from = (d->lo + PAGE - 1) & ~(PAGE - 1), to = d->hi & ~(PAGE - 1);
    size_t last, off;

    *k0 = *k1 = 0;
    if (from >= to || !guest_dirty_page_range(host(d) + (from - d->lo), to - from, first, &last, &off))
        return 0;
    *k0 = from / PAGE - d->lo / PAGE;
    *k1 = to / PAGE - d->lo / PAGE;
    return 1;
}

/* The writes to the surface's page k that were surely the title's; the page may
 * be shared with something else. */
static uint32_t page_wrote(const Drawn *d, uint32_t k)
{
    size_t first, last, off;
    uint32_t from, to;

    page_span(d, k, &from, &to);
    return guest_dirty_page_range(host(d) + from, 1, &first, &last, &off) ? guest_dirty_page_wrote(first) : 0;
}

/* The GPU draws over what memory holds now: remember it, so that bytes that
 * differ later are known to be the title's. Of the watched pages only those
 * written since the last look are read. */
static void pages_look(Drawn *d)
{
    uint32_t n = (d->hi + PAGE - 1) / PAGE - d->lo / PAGE, epoch, i, j, k0, k1;
    size_t first = 0;
    int own;

    if (n != d->pages) {
        if (n > d->room) {
            Page *p = (Page *)realloc(d->page, n * sizeof *p);
            if (!p) {
                d->pages = 0;
                return;
            }
            d->page = p;
            d->room = n;
        }
        d->pages = n;
        d->looked = 0;
    }
    own = pages_own(d, &k0, &k1, &first);
    for (i = 0; i < n; i++) {
        if (i == k0 && k1 > k0) {
            i = k1 - 1;
            continue;
        }
        d->page[i].gen = 0;
        d->page[i].wrote = page_wrote(d, i);
        d->page[i].hash = page_hash(d, i);
    }
    if (!own)
        return;
    if (!d->looked)
        for (i = k0; i < k1; i++)
            d->page[i].gen = 0;
    epoch = guest_dirty_epoch();
    if (d->looked && (d->epoch == epoch
                      || !guest_dirty_changed(host(d) + (k0 ? k0 * PAGE - (d->lo & (PAGE - 1)) : 0),
                                              (size_t)(k1 - k0) * PAGE, d->sig))) {
        d->epoch = epoch;
        return;
    }
    d->epoch = epoch;
    d->looked = 1;
    for (i = k0; i < k1; i = j) {
        /* The generations from before the watch: see guest_dirty.h. */
        for (j = i; j < k1; j++) {
            const uint32_t gen = guest_dirty_page_gen(first + (j - k0));
            if (d->page[j].gen == gen + 1u)
                break;
            d->page[j].gen = gen + 1u;
            d->page[j].wrote = guest_dirty_page_wrote(first + (j - k0));
        }
        if (j == i) {
            j++;
            continue;
        }
        guest_dirty_alone(first + (i - k0), first + (j - 1 - k0));
        guest_dirty_watch_pages(first + (i - k0), first + (j - 1 - k0));
        for (; i < j; i++)
            d->page[i].hash = page_hash(d, i);
    }
    d->sig = 0;
    for (i = k0; i < k1; i++)
        d->sig += (uint32_t)(d->page[i].gen - 1u);
}

/* Which pages hold bytes the title wrote after the GPU drew. Bytes that differ
 * tell; so does a write that was surely the title's to a page of the surface's
 * own, for a title that loads the same picture again to where it was writes the
 * bytes that lie there. A page that only counts as written (a window the tracker
 * opened early, a neighbour's data) is not one of them. */
static void pages_judge(Drawn *d)
{
    uint32_t k, k0, k1;
    size_t first = 0;
    int own = pages_own(d, &k0, &k1, &first);

    for (k = 0; k < d->pages; k++) {
        const int same = own && k >= k0 && k < k1
                      && d->page[k].gen == guest_dirty_page_gen(first + (k - k0)) + 1u;
        d->page[k].keep = !same && d->page[k].hash != page_hash(d, k);
        if (!same && !d->page[k].keep && own && k >= k0 && k < k1
            && d->page[k].wrote != guest_dirty_page_wrote(first + (k - k0)))
            d->page[k].keep = ALIKE;
    }
}

/* What pages_judge() found out for a page of `a` holds for one of `b` too that
 * shares it with `a` alone in part: b itself has only the bytes to go by there. */
static void pages_share(const Drawn *a, Drawn *b)
{
    const uint32_t pa = a->lo / PAGE, pb = b->lo / PAGE;
    uint32_t k;

    for (k = 0; k < b->pages; k++)
        if (!b->page[k].keep && pb + k >= pa && pb + k - pa < a->pages
            && a->page[pb + k - pa].keep == ALIKE && b->page[k].wrote != page_wrote(b, k))
            b->page[k].keep = ALIKE;
}

static uint32_t least(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t most(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* The executor's observer: the back end has drawn into `s`, within the
 * rectangle. Called when the surface or its clip changes, not at every draw. */
static void surface_drawn(const Nv2aGpuSurface *s, const uint32_t r[4])
{
    const Nv2aGpuBackend *be = nv2a_gpu_backend_current();
    uint32_t lo = s->color_va & ADDR_BITS, bpp = s->bytes_per_pixel;
    uint32_t w, h, x1, y1, i, use = SURFACES;
    /* What says where a pixel lies and how: not the depth format or the
     * anti-aliasing, which a title changes on one surface. */
    const uint32_t layout = s->swizzled ? 0xFFFF0F0Fu : 0x00000F0Fu;
    uint64_t bytes;
    Drawn *d;

    if (!be || (!be->read && !be->store) || !lo || (bpp != 1 && bpp != 2 && bpp != 4))
        return;
    w = s->swizzled ? s->swz_width : s->pitch / bpp;
    h = s->swizzled ? s->swz_height : s->height;
    x1 = least(r[2], w);
    y1 = s->swizzled ? least(r[3], h) : r[3];
    if (r[0] >= x1 || r[1] >= y1)
        return;
    bytes = s->swizzled ? (uint64_t)w * h * bpp : (uint64_t)s->pitch * most(h, y1);
    if (lo + bytes > g_xbox_contig_size
        || (s->color_va < 0x80000000u && s->color_va < g_xbox_image_hi
            && s->color_va + bytes > g_xbox_image_lo))
        return;

    for (i = 0; i < s_top && s_drawn[i].lo != lo; i++)
        if (use == SURFACES || (s_drawn[use].dirty && !s_drawn[i].dirty)
            || (!s_drawn[use].dirty == !s_drawn[i].dirty
                && s_drawn[i].order < s_drawn[use].order))
            use = i;                /* what to give up: old, better not needed */
    if (i == s_top) {
        if (s_top < SURFACES)
            use = s_top;
        d = &s_drawn[use];
        d->dirty = 0;
        d->pages = d->looked = 0;
    } else {
        d = &s_drawn[i];
        if (d->s.pitch != s->pitch || ((d->s.format ^ s->format) & layout))
            d->dirty = 0;           /* another picture in the same place */
        else if (d->dirty)          /* the clip can narrow: the memory stays */
            bytes = most((uint32_t)bytes, d->hi - d->lo);
    }
    if (d->dirty) {
        d->x0 = least(d->x0, r[0]); d->y0 = least(d->y0, r[1]);
        d->x1 = most(d->x1, x1);    d->y1 = most(d->y1, y1);
    } else {
        d->x0 = r[0]; d->y0 = r[1]; d->x1 = x1; d->y1 = y1;
    }
    d->s = *s;
    d->lo = lo;
    d->hi = lo + (uint32_t)bytes;
    d->order = ++s_order;
    if (!be->store)                 /* one that stores by itself does this too */
        pages_look(d);
    MemoryBarrier();
    d->dirty = 1;
    if (d == &s_drawn[s_top])
        s_top = s_top + 1;
}

/* ---- into guest memory -------------------------------------------------- */

/* 0xAARRGGBB as the surface's colour format (SET_SURFACE_FORMAT bits 0-3)
 * stores it; the bits a format fixes to zero or one are so. */
static uint32_t pack(uint32_t format, uint32_t c)
{
    switch (format) {
    case 0x1: case 0x2:                         /* X1R5G5B5, X zero or one */
        return (format == 2 ? 0x8000u : 0u) | ((c >> 9) & 0x7C00u) | ((c >> 6) & 0x03E0u)
             | ((c >> 3) & 0x001Fu);
    case 0x3:                                   /* R5G6B5 */
        return ((c >> 8) & 0xF800u) | ((c >> 5) & 0x07E0u) | ((c >> 3) & 0x001Fu);
    case 0x4: return c & 0x00FFFFFFu;           /* X8R8G8B8 */
    case 0x5: return c | 0xFF000000u;
    case 0x6: case 0x7:                         /* X1A7R8G8B8 */
        return (format == 7 ? 0x80000000u : 0u) | ((c >> 1) & 0x7F000000u) | (c & 0x00FFFFFFu);
    case 0x9: return c & 0xFFu;                 /* B8 */
    case 0xA: return c & 0xFFFFu;               /* G8B8 */
    default:  return c;                         /* A8R8G8B8 */
    }
}

/* What was drawn, off the card; NULL: the back end no longer has it. */
static uint32_t *surface_fetch(const Nv2aGpuBackend *be, const Drawn *d)
{
    const uint32_t w = d->x1 - d->x0, h = d->y1 - d->y0;
    uint32_t *px = (uint32_t *)malloc((size_t)w * h * 4);

    if (px && !be->read(d->s.color_va, d->x0, d->y0, w, h, px)) {
        free(px);
        px = NULL;
    }
    return px;
}

static void surface_store(Drawn *d, const uint32_t *px)
{
    static uint32_t said;
    const uint32_t bpp = d->s.bytes_per_pixel, format = d->s.format & 0xF;
    const uint32_t w = d->x1 - d->x0, h = d->y1 - d->y0, page0 = d->lo / PAGE;
    uint8_t *mem = host(d);
    uint32_t mx = 0, my = 0, x, y, v, k, spared = 0, pages = 0, first = 0, last = 0, colour = 0;

    if (d->s.swizzled)
        xbox_swizzle_masks(d->s.swz_width, d->s.swz_height, &mx, &my);
    guest_dirty_touch_own(mem, d->hi - d->lo);  /* at once, not page by page */
    for (y = 0; y < h; y++) {
        const uint32_t *row = px + (size_t)y * w;
        const uint32_t my_bits = d->s.swizzled ? swizzle_deposit(d->y0 + y, my) : 0;
        for (x = 0; x < w; x++) {
            uint32_t at = d->s.swizzled ? (my_bits | swizzle_deposit(d->x0 + x, mx)) * bpp
                                        : (d->y0 + y) * d->s.pitch + (d->x0 + x) * bpp;
            k = (d->lo + at) / PAGE - page0;
            v = pack(format, row[x]);
            if (k < d->pages && d->page[k].keep) {
                if (d->page[k].keep >= ALIKE && memcmp(mem + at, &v, bpp) != 0) {
                    if (!spared++) {
                        first = last = at;
                        colour = v;
                    }
                    first = least(first, at);
                    last = most(last, at);
                    pages += d->page[k].keep == ALIKE;
                    d->page[k].keep = ALIKE + 1;    /* counted */
                }
                continue;
            }
            memcpy(mem + at, &v, bpp);          /* little-endian, as the guest */
        }
    }
    if (spared && said++ < 32)
        fprintf(stderr, "  [CPU-READ] surface 0x%08X: %u pages are the title's again, though their bytes are as"
                        " they were; %u pixels of the old picture left out, 0x%08X..0x%08X, one is %08X\n",
                d->s.color_va, pages, spared, d->s.color_va + first, d->s.color_va + last, colour);
}

/* Every surface with newer pixels in the range, oldest first: where two lie
 * over the same memory, the one drawn last is on top. And every other one that
 * lies over one of these: writing this one opens the pages of that one, and
 * neither could the title's next write there be told any more, nor its bytes
 * from ours. */
static int range_store(uint32_t va, uint32_t bytes)
{
    const Nv2aGpuBackend *be = nv2a_gpu_backend_current();
    const uint32_t lo = va & ADDR_BITS, hi = lo + (bytes ? bytes : 1);
    Drawn *list[SURFACES], *d;
    uint32_t *px[SURFACES] = { 0 };
    uint8_t in[SURFACES] = { 0 };
    uint32_t i, j, n = 0, more = 1;
    uint64_t t0 = xbox_HostNowNs();
    int done = 0;

    while (more) {
        more = 0;
        for (i = 0; i < s_top; i++) {
            d = &s_drawn[i];
            if (in[i] || !d->dirty)
                continue;
            if (d->lo >= hi || d->hi <= lo) {
                for (j = 0; j < n && (d->lo >= list[j]->hi || d->hi <= list[j]->lo); j++)
                    ;
                if (j == n || !be || be->store)
                    continue;
            }
            in[i] = 1;
            more = 1;
            for (j = n++; j && list[j - 1]->order > d->order; j--)
                list[j] = list[j - 1];
            list[j] = d;
        }
    }
    if (!n || !be || (!be->read && !be->store))
        return 0;
    if (!be->store) {
        /* The card takes its time, and another thread of the title's may load
         * something meanwhile: the pixels first, then which pages stay, all of
         * them before the first is written. */
        for (i = 0; i < n; i++)
            px[i] = surface_fetch(be, list[i]);
        for (i = 0; i < n; i++)
            pages_judge(list[i]);
        for (i = 0; i < n; i++)
            for (j = 0; j < n; j++)
                if (i != j)
                    pages_share(list[i], list[j]);
    }
    for (i = 0; i < n; i++) {
        int ok = 1;

        d = list[i];
        if (be->store)
            be->store(d->s.color_va, d->hi - d->lo);
        else if ((ok = px[i] != NULL) != 0)
            surface_store(d, px[i]);
        free(px[i]);
        d->dirty = 0;               /* gone from the card: no use asking again */
        d->looked = 0;
        done += ok && d->lo < hi && d->hi > lo;     /* not for one taken along */
        s_handed++;
        if (s_handed <= 32 || !(s_handed & 0xFF))
            fprintf(stderr, "  [CPU-READ] #%u surface 0x%08X %ux%u format %X%s for 0x%08X+0x%X: %s, %.1f ms\n",
                    s_handed, d->s.color_va, d->x1 - d->x0, d->y1 - d->y0, d->s.format & 0xF,
                    d->s.swizzled ? " swizzled" : "", va, bytes,
                    ok ? "drawn by the GPU, read by the title" : "the back end no longer has it",
                    (double)(xbox_HostNowNs() - t0) / 1e6);
    }
    nv2a_gpu_drawn_again();
    return done;
}

/* ---- the title's request ------------------------------------------------ */

enum { FREE, FILLING, POSTED, SERVING, DONE, LEFT };

static struct {
    volatile LONG state;
    uint32_t va, bytes;
    int done;
    HANDLE answered;                /* auto reset */
} s_req[8];

static int s_on;
static volatile DWORD s_exec_thread;

static int newer_pixels(uint32_t va, uint32_t bytes)
{
    const uint32_t lo = va & ADDR_BITS, hi = lo + (bytes ? bytes : 1), n = s_top;
    uint32_t i;

    for (i = 0; i < n; i++)
        if (s_drawn[i].dirty && s_drawn[i].lo < hi && s_drawn[i].hi > lo)
            return 1;
    return 0;
}

uint32_t nv2a_cpu_read_pending(void)
{
    uint32_t i, m = 0;

    for (i = 0; i < 8; i++)
        if (s_req[i].state == POSTED)
            m |= 1u << i;
    return m;
}

void nv2a_cpu_read_serve(uint32_t requests)
{
    uint32_t i;

    for (i = 0; i < 8; i++) {
        if (!(requests >> i & 1)
            || InterlockedCompareExchange(&s_req[i].state, SERVING, POSTED) != POSTED)
            continue;
        s_req[i].done = range_store(s_req[i].va, s_req[i].bytes);
        if (InterlockedCompareExchange(&s_req[i].state, DONE, SERVING) == SERVING)
            SetEvent(s_req[i].answered);
        else
            InterlockedExchange(&s_req[i].state, FREE);     /* nobody waits any more */
    }
}

void nv2a_cpu_read_pass(void)
{
    s_exec_thread = GetCurrentThreadId();
    nv2a_gpu_drawn_again();
}

/* Sleep until request i is answered; 0 when it is not. The executor may have
 * to wait itself, up to a second, for the title's interrupt handler. */
static int answer_wait(uint32_t i)
{
    int done;

    if (WaitForSingleObject(s_req[i].answered, 3000) != WAIT_OBJECT_0) {
        if (InterlockedCompareExchange(&s_req[i].state, FREE, POSTED) == POSTED)
            return 0;
        if (WaitForSingleObject(s_req[i].answered, 5000) != WAIT_OBJECT_0) {
            if (InterlockedCompareExchange(&s_req[i].state, LEFT, SERVING) == SERVING)
                return 0;
            WaitForSingleObject(s_req[i].answered, INFINITE);   /* it is being set */
        }
    }
    done = s_req[i].done;
    InterlockedExchange(&s_req[i].state, FREE);
    return done;
}

int nv2a_cpu_read(uint32_t va, uint32_t bytes)
{
    static volatile LONG late;
    uint32_t i, tries;
    int held, done = 0;

    if (!s_on || !newer_pixels(va, bytes))
        return 0;
    if (GetCurrentThreadId() == s_exec_thread)
        return range_store(va, bytes);
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 159 /* KeWaitForSingleObject */);
    for (i = 0, tries = 0; tries < 4000; i = (i + 1) & 7, tries++) {
        if (InterlockedCompareExchange(&s_req[i].state, FILLING, FREE) == FREE)
            break;
        if (i == 7)
            Sleep(1);
    }
    if (tries < 4000) {
        s_req[i].va = va;
        s_req[i].bytes = bytes;
        InterlockedExchange(&s_req[i].state, POSTED);
        xbox_Nv2aExecWake();
        done = answer_wait(i);
        if (!done && InterlockedIncrement(&late) <= 8)
            fprintf(stderr, "  [CPU-READ] 0x%08X: not written to guest memory\n", va);
    }
    if (held)
        xbox_GuestCpuAcquire();
    return done;
}

void nv2a_cpu_read_init(void)
{
    const char *e = getenv("RECOMP_NV2A_CPU_READ");
    int i;

    if (s_on || (e && e[0] == '0'))
        return;
    for (i = 0; i < 8; i++)
        if (!(s_req[i].answered = CreateEventW(NULL, FALSE, FALSE, NULL)))
            return;
    s_on = 1;
    nv2a_gpu_drawn_observer(surface_drawn);
}
