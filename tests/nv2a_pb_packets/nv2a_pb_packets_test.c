/* The packet path (RECOMP_PB_PACKETS) against the word path it replaces.
 *
 * Two copies of the walker and executor (pb_path.c, a DLL each) get the same
 * pushbuffer in memories of their own; everything a back end or the title can
 * see is hashed at every draw, clear, flip and software method, with the whole
 * register file and the executor's state, and must be equal.
 *
 *   nv2a-pb-packets-test                     random streams, --seeds N (400), --from S
 *   nv2a-pb-packets-test <frames.pbcap>      frames kept with RECOMP_PB_CAPTURE
 *     --cpu           no GPU back end: compare the pictures in guest memory
 *     --time N        N pairs of A and B, back end left out
 *     --count a|b     instructions executed, per function (single step; slow)
 *     --lines         and per source line
 *     --frames N      only the first N frames of the file
 *     --lists         some of B's indices by name (nv2a_index_lists.h)
 *     --piped         through the pipeline's submit thread (random streams)
 *     --switch        A through the pipeline all the time, B's turned on and off at
 *                     flips, as the settings menu does it (random streams)
 *     --verify        and its records compared with full copies
 *     --core N        the processor it runs on, both threads (2)
 *   --a DLL, --b DLL, --a-env NAME=VALUE, --b-env NAME=VALUE: other builds or
 *     switches; as it is, A is this build with RECOMP_PB_PACKETS=0.
 */
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pb_path.h"
#include "nv2a_pb_capture.h"

static const char *const s_part_name[PBP_PARTS] = {
    "surface", "registers", "indices", "attributes", "transform", "textures",
    "combiner", "state", "misc", "executor" };
static const char *const s_type_name[] = { "?", "draw", "clear", "flip", "software method", "walk" };

typedef struct { uint32_t event, at, value; } Poke;     /* the title writes during the walk */
typedef struct {
    const PbpApi *api;
    HMODULE dll;
    PbpHost host;
    uint8_t *mem;                       /* the contiguous window */
    uint32_t get, latch, bytes;
    const Poke *poke;
    uint32_t pokes, poked;
} Side;
static Side s_side[2];

static uint32_t s_rng;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
static uint32_t below(uint32_t n) { return rnd() % n; }

static void on_event(void *user, const PbpEvent *e, uint32_t index)
{
    Side *s = (Side *)user;

    (void)e;
    while (s->poked < s->pokes && s->poke[s->poked].event <= index) {
        memcpy(s->mem + s->poke[s->poked].at, &s->poke[s->poked].value, 4);
        s->poked++;
    }
}

/* Copies earlier piped runs had to leave; those of a process that lives stay. */
static void delete_unused(const char *pattern, const char *dir)
{
    WIN32_FIND_DATAA f;
    HANDLE h = FindFirstFileA(pattern, &f);
    char path[2 * MAX_PATH];

    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        HANDLE owner = OpenProcess(SYNCHRONIZE, FALSE, strtoul(strrchr(f.cFileName, '-') + 1, NULL, 10));
        if (owner) {
            CloseHandle(owner);
            continue;
        }
        snprintf(path, sizeof path, "%s\\%s", dir, f.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(h, &f));
    FindClose(h);
}

static int load(Side *s, const char *dll, const char *const *env, int envs, const char *tag)
{
    char from[MAX_PATH], to[MAX_PATH], dir[MAX_PATH], *slash;
    PbpApiFn fn;
    int i;

    if (dll) {
        snprintf(to, sizeof to, "%s", dll);
    } else {                            /* the same file twice is one module: a copy each */
        GetModuleFileNameA(NULL, dir, sizeof dir);
        if ((slash = strrchr(dir, '\\')) != NULL)
            *slash = 0;
        snprintf(from, sizeof from, "%s\\pb-path-%s-*.dll", dir, tag);
        delete_unused(from, dir);
        snprintf(from, sizeof from, "%s\\pb-path.dll", dir);
        snprintf(to, sizeof to, "%s\\pb-path-%s-%lu.dll", dir, tag, GetCurrentProcessId());
        if (!CopyFileA(from, to, FALSE))
            return 0;
    }
    for (i = 0; i < envs; i++) {
        char name[256];
        const char *eq = strchr(env[i], '=');
        snprintf(name, sizeof name, "%.*s", (int)(eq - env[i]), env[i]);
        SetEnvironmentVariableA(name, eq + 1);
    }
    s->dll = LoadLibraryA(to);
    fn = s->dll ? (PbpApiFn)GetProcAddress(s->dll, PBP_API_NAME) : NULL;
    if (!fn)
        return 0;
    s->api = fn();
    s->host.user_get = &s->get;
    s->host.latch = &s->latch;
    s->host.on_event = on_event;
    s->host.user = s;
    return 1;
}

static void unload(int copied)
{
    int i;
    for (i = 0; i < 2; i++) {
        char path[MAX_PATH] = "";
        if (!s_side[i].dll)
            continue;
        GetModuleFileNameA(s_side[i].dll, path, sizeof path);
        FreeLibrary(s_side[i].dll);
        if (copied >> i & 1)
            DeleteFileA(path);
    }
}

/* As above, with as much from guest address 0 on as well. */
static uint8_t *two_windows(uint32_t bytes, uint8_t **base)
{
#ifdef _WIN64
    uint8_t *b = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_READWRITE);
    *base = b;
    return b && VirtualAlloc(b, bytes, MEM_COMMIT, PAGE_READWRITE)
        ? (uint8_t *)VirtualAlloc(b + 0x80000000u, bytes, MEM_COMMIT, PAGE_READWRITE) : NULL;
#else
    uintptr_t at;
    for (at = 0x10000000u; at < 0x70000000u; at += 0x1000000u) {
        uint8_t *low = (uint8_t *)VirtualAlloc((void *)at, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        uint8_t *m = low ? (uint8_t *)VirtualAlloc((void *)(at + 0x80000000u), bytes,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
        if (m) {
            *base = low;
            return m;
        }
        if (low)
            VirtualFree(low, 0, MEM_RELEASE);
    }
    return NULL;
#endif
}

static uint8_t *window(uint32_t bytes, uint8_t **base)
{
#ifdef _WIN64
    uint8_t *b = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_READWRITE);
    uint8_t *m = b ? (uint8_t *)VirtualAlloc(b + 0x80000000u, bytes, MEM_COMMIT, PAGE_READWRITE) : NULL;
    *base = b;
#else
    uint8_t *m = (uint8_t *)VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    *base = (uint8_t *)((uintptr_t)m - 0x80000000u);
#endif
    return m;
}

/* Both recorded the same from event `from` on? Prints the first difference. */
static uint32_t s_events, s_draws, s_lag_max;
static int same(uint32_t *from, const char *what, uint32_t which)
{
    const PbpEvent *a, *b;
    uint32_t na = s_side[0].api->events(&a), nb = s_side[1].api->events(&b), i, k;

    for (i = *from; i < na && i < nb; i++) {
        int bad = a[i].type != b[i].type;
        uint32_t lag = (a[i].get - b[i].get) & 0x0FFFFFFFu;
        for (k = 0; k < PBP_PARTS; k++)
            bad |= a[i].part[k] != b[i].part[k];
        s_events++;
        s_draws += a[i].type == PBP_DRAW;
        /* B's DMA_GET may be behind A's, which is exact, never past it. In a
         * wrapped ring "behind" crosses the jump: only small lags are told. */
        if (lag < 0x100000u && lag > s_lag_max)
            s_lag_max = lag;
        if (bad) {
            printf("FAIL %s %u: event %u of %u/%u, A %s, B %s, GET %08X/%08X:", what, which, i, na, nb,
                   s_type_name[a[i].type], s_type_name[b[i].type], a[i].get, b[i].get);
            for (k = 0; k < PBP_PARTS; k++)
                if (a[i].part[k] != b[i].part[k])
                    printf(" %s", s_part_name[k]);
            printf("\n");
            return 0;
        }
    }
    if (na != nb) {
        printf("FAIL %s %u: %u events against %u\n", what, which, na, nb);
        return 0;
    }
    if (s_side[0].get != s_side[1].get) {
        printf("FAIL %s %u: GET %08X/%08X\n", what, which, s_side[0].get, s_side[1].get);
        return 0;
    }
    *from = na;
    if (na > 100000) {
        s_side[0].api->forget();
        s_side[1].api->forget();
        s_side[0].poked = s_side[1].poked = 0;
        *from = 0;
    }
    return 1;
}

/* ---- random streams ------------------------------------------------------ */

#define R_MEM   0x400000u
#define R_RING  0x40000u                /* the ring's bytes, at the window's start */
#define R_SUBS  0x40000u                /* subroutines behind it */
#define R_DATA  0x80000u                /* vertices and textures from here */
#define R_FENCE 0x7F000u

static uint32_t *s_out, s_out_n, s_out_max;
static void put(uint32_t w) { if (s_out_n < s_out_max) s_out[s_out_n++] = w; }
static uint32_t inc(uint32_t n, uint32_t m) { return n << 18 | m; }
static uint32_t non(uint32_t n, uint32_t m) { return 0x40000000u | n << 18 | m; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t small_float(void) { return fbits((float)(int32_t)(below(2000)) - 700.0f); }
/* Mostly few values, so that writes often repeat what is there. */
static uint32_t few(void) { return below(3) ? below(3) : rnd(); }

/* With --lists side B gets some of the indices by name: other words in the
 * place of A's, the rest of it empty commands. PUT may stop behind the first
 * of them (a command begun on both sides), not inside. */
#define ALTS 8192u
static struct { uint32_t at, word; } s_alt[ALTS];
static struct { uint32_t at, end; } s_alt_run[ALTS];
static uint32_t s_alt_n, s_alt_runs;
static int s_lists;

static void alt_forget(void) { s_alt_n = s_alt_runs = 0; }
static void alt(uint32_t at, uint32_t word)
{
    s_alt[s_alt_n].at = at;
    s_alt[s_alt_n++].word = word;
}
static uint32_t alt_cut(uint32_t at)
{
    uint32_t i;
    for (i = 0; i < s_alt_runs; i++)
        if (at > s_alt_run[i].at + 1 && at < s_alt_run[i].end)
            return s_alt_run[i].end;
    return at;
}

/* n words of two indices, and one more behind them if `odd`. */
static int gen_list(uint32_t n, uint32_t top, int odd)
{
    static uint16_t list[3602];
    uint32_t i, count = 2 * n + (odd ? 1 : 0), at = s_out_n, words = n + 1 + (odd ? 2 : 0), name;

    if (words > s_out_max - s_out_n || s_alt_n + words > ALTS || s_alt_runs == ALTS)
        return 0;
    for (i = 0; i < count; i++)
        list[i] = (uint16_t)below(top);
    name = s_side[1].api->list(list, count);
    if (!name)
        return 0;
    put(non(n, 0x1800));
    for (i = 0; i < n; i++)
        put(list[2 * i] | (uint32_t)list[2 * i + 1] << 16);
    if (odd) {
        put(non(1, 0x1808));
        put(list[count - 1]);
    }
    alt(at, inc(1, 0x1FF8));
    alt(at + 1, name);
    for (i = 2; i < words; i++)
        alt(at + i, 0);
    s_alt_run[s_alt_runs].at = at;
    s_alt_run[s_alt_runs++].end = at + words;
    return 1;
}

static void gen_indices(void)
{
    uint32_t n = below(6) ? 1 + below(60) : 1 + below(1800), i, top = below(8) ? 200 : 0x10000;

    if (n + 2 > s_out_max - s_out_n)
        n = 1;
    if (s_lists && below(4) && gen_list(n, top, !below(3)))
        return;
    put(non(n, 0x1800));
    for (i = 0; i < n; i++)
        put(below(top) | below(top) << 16);
}

static void gen_draw(void)
{
    uint32_t i, n;

    if (below(3) == 0) {                                /* arrays */
        uint32_t a = below(16);
        put(inc(1, 0x1720 + 4 * a)); put(R_DATA + below(0x40000));
    }
    if (below(8) == 0) {
        put(inc(16, 0x1760));
        for (i = 0; i < 16; i++) {
            static const uint32_t f[] = { 2, 2, 0x1832, 0x0440, 0x1822, 0x0416, 0x0825, 0x0072, 0x2042 };
            put(i ? f[below(9)] : 0x1832);
        }
    }
    put(inc(1, 0x17FC)); put(below(20) ? 1 + below(10) : rnd());
    switch (below(8)) {
    case 0: case 1: case 2: case 3:
        for (n = 1 + below(3); n--;) {
            gen_indices();
            if (below(3) == 0) {                        /* an odd number's last, now and then a wide one */
                put(non(1, 0x1808));
                put(below(8) ? below(0x10000) : below(0x2000000));
            }
        }
        break;
    case 4:
        n = 1 + below(4);
        put(below(4) ? non(n, 0x1810) : inc(n, 0x1810));
        while (n--)
            put((below(9) ? below(3000) : below(0x1000000)) | below(256) << 24);
        break;
    case 5:
        n = 3 * (1 + below(30));
        put(non(n, 0x1818));
        while (n--)
            put(small_float());
        break;
    case 6:                                             /* immediate vertices */
        for (n = 2 + below(6); n--;) {
            switch (below(5)) {
            case 0: put(inc(1, 0x1940 + 4 * below(16))); put(rnd()); break;
            case 1: put(inc(2, 0x1880 + 8 * (1 + below(15)))); put(small_float()); put(small_float()); break;
            case 2: put(inc(4, 0x1A00 + 16 * (1 + below(15)))); for (i = 0; i < 4; i++) put(small_float()); break;
            case 3: put(inc(2, 0x1980 + 8 * (1 + below(15)))); put(rnd()); put(rnd()); break;
            default: put(inc(1, 0x1900 + 4 * (1 + below(15)))); put(rnd()); break;
            }
            if (below(3)) { put(inc(4, 0x1518)); for (i = 0; i < 4; i++) put(small_float()); }
            else { put(inc(3, 0x1500)); for (i = 0; i < 3; i++) put(small_float()); }
        }
        break;
    default:
        n = 1 + below(20);
        put(non(n, 0x1808));
        while (n--)
            put(below(4) ? below(500) : below(0x2000000));
        break;
    }
    if (below(30)) { put(inc(1, 0x17FC)); put(0); }
}

static void gen_state(void)
{
    static const uint32_t rs[] = { 0x0300, 0x0304, 0x030C, 0x0310, 0x0314, 0x0338, 0x033C, 0x0340, 0x0344,
        0x0348, 0x034C, 0x0350, 0x0354, 0x0358, 0x035C, 0x0360, 0x0364, 0x0368, 0x036C, 0x0370, 0x0374,
        0x0378, 0x0384, 0x0388, 0x0394, 0x0398, 0x039C, 0x03A0, 0x0308, 0x032C, 0x0290, 0x1D78, 0x02A4,
        0x02A8, 0x029C, 0x09C0, 0x09C4, 0x0288, 0x028C, 0x1E20, 0x1E24, 0x1E60, 0x1E70, 0x17F8, 0x03C0,
        0x03C4, 0x1D90, 0x1D8C, 0x0420, 0x0298, 0x03A4, 0x1E68, 0x1E6C, 0x1E74, 0x1E78, 0x17CC, 0x17C8 };
    uint32_t n, m;

    switch (below(12)) {
    case 0: case 1: case 2:
        put(inc(1, rs[below(sizeof rs / sizeof rs[0])])); put(few());
        break;
    case 3: {                                           /* a texture stage */
        uint32_t st = 0x1B00 + 0x40 * below(4);
        static const uint32_t fm[] = { 0x01650C2Au, 0x01560629u, 0x0001122Au, 0x02251E2Au, 0x0176063Au, 0x0004062Eu };
        if (below(2)) { put(inc(2, st)); put(R_DATA + below(64) * 0x1000); put(below(5) ? fm[below(6)] : rnd()); }
        if (below(2)) { put(inc(3, st + 8)); put(few() & 0xF0F0F); put(few() << 30 | below(4) << 6); put(below(4) << 24); }
        if (below(3) == 0) { put(inc(1, st + 0x1C)); put((1u << below(9)) << 16 | 1u << below(9)); }
        if (below(4) == 0) { put(inc(1, st + 0x14 + 4 * below(6))); put(few()); }
        break;
    }
    case 4:                                             /* combiners */
        n = 1 + below(8);
        m = (0x0260 + 0x20 * below(1)); 
        switch (below(6)) { case 0: m = 0x0A60; break; case 1: m = 0x0A80; break; case 2: m = 0x0AA0; break;
                            case 3: m = 0x0AC0; break; case 4: m = 0x1E40; break; default: break; }
        put(inc(n, m));
        while (n--) put(few());
        break;
    case 5: case 6:                                     /* constants */
        put(inc(1, 0x1EA4)); put(below(200));
        n = 1 + below(32);
        put(inc(n, 0x0B80));
        while (n--) put(few());
        break;
    case 7:                                             /* a program */
        put(inc(1, 0x1E9C)); put(below(140));
        n = 4 * (1 + below(8));
        put(inc(n, 0x0B00));
        while (n--) put(few());
        if (below(2)) { put(inc(1, 0x1EA0)); put(below(4)); }
        break;
    case 8:                                             /* the surface and its clips */
        switch (below(6)) {
        case 0: put(inc(2, 0x0200)); put(640u << 16); put(480u << 16); break;
        case 1: put(inc(1, 0x0208)); put(0x128u | below(3) << 12 | (below(6) == 0) << 9 | 0x09070000u); break;
        case 2: put(inc(1, 0x020C)); put(2560u | 2560u << 16); break;
        case 3: put(inc(1, 0x0210)); put(0x200000u + below(3) * 0x10000); break;
        case 4: put(inc(1, 0x0214)); put(below(2) * 0x300000u); break;
        default: put(inc(1 + (n = below(3)), 0x02C0 + 0x20 * below(2) + 4 * below(3)));
                 for (n++; n--;) put(below(200) | (200 + below(400)) << 16);
                 break;
        }
        break;
    case 9:                                             /* fixed function */
        if (below(2)) { put(inc(16, 0x0680)); for (n = 0; n < 16; n++) put(small_float()); }
        else { put(inc(1, 0x1E94)); put(below(3)); }
        break;
    case 10:                                            /* viewport, fog plane, eye */
        { static const uint32_t v[] = { 0x0A20, 0x0AF0, 0x09D0, 0x0A50 };
          put(inc(4, v[below(4)])); for (n = 0; n < 4; n++) put(few()); }
        break;
    default:                                            /* anything at all */
        n = 1 + below(12);
        m = below(0x800) * 4;
        put(below(4) ? inc(n, m) : non(n, m));
        while (n--) put(few() & 0x1Fu);
        break;
    }
}

static void gen_odd(void)
{
    uint32_t n;

    switch (below(12)) {
    case 0: put(inc(1, 0x0100)); put(below(2) ? 0 : 5 | below(8) << 5); break;     /* software method */
    case 1: put(inc(1, 0x1D70)); put(rnd()); break;                                 /* fence */
    case 2: put(inc(1, 0x0310) | 5u << 13); put(rnd()); break;                      /* the kick's marker */
    case 3: put(inc(1, 0x1D94)); put(0xF3); break;                                  /* clear */
    case 4: put(inc(1, 0x012C)); put(0); put(inc(1, 0x0130)); put(0); break;        /* flip */
    case 5: put(0); break;                                                          /* count 0 */
    case 6: put(inc(0, 4 * below(0x800))); break;
    case 7: n = below(5); put(inc(n, below(0x800) * 4) | (1 + below(7)) << 13);     /* another class */
            while (n--) put(rnd()); break;
    case 8: n = 4 + below(8); put(inc(n, 0x1FF0)); while (n--) put(few()); break;   /* past the class */
    case 9: put(0x00030000u | below(16) << 18 | 0x100u); break;                     /* no command */
    case 10: n = 1 + below(4); put(0x80000000u | inc(n, 0x0300)); while (n--) put(few()); break;
    default: put(inc(1, 0x0100)); put(1 | below(4) << 5); break;                    /* the swap's interval */
    }
}

static void gen_block(uint32_t words)
{
    uint32_t end = s_out_n + words;
    while (s_out_n < end && s_out_n + 8 < s_out_max) {
        uint32_t r = below(100);
        if (r < 40) gen_draw();
        else if (r < 92) gen_state();
        else gen_odd();
    }
}

static void poke_both(uint32_t at, uint32_t v)
{
    memcpy(s_side[0].mem + at, &v, 4);
    memcpy(s_side[1].mem + at, &v, 4);
}

static uint32_t s_compared;             /* the events already compared */

/* Both sides walk the n words of w, PUT stopping after `cut` of them first. */
static void walk_both(uint32_t *at, const uint32_t *w, uint32_t n, uint32_t cut)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        poke_both(*at + 4 * i, w[i]);
    for (i = 0; i < 2; i++) {
        if (cut)
            s_side[i].api->walk(*at + 4 * cut);
        s_side[i].api->walk(*at + 4 * n);
    }
    *at += 4 * n;
}

/* Two orders the random streams do not come by. */
static int fixed_streams(void)
{
    static const uint32_t set_up[] = {
        1u << 18 | 0x0208, 0x09070128u, 1u << 18 | 0x020C, 2560u | 2560u << 16, 1u << 18 | 0x0210, 0x200000u,
        2u << 18 | 0x0200, 640u << 16, 480u << 16, 1u << 18 | 0x1E94, 2, 1u << 18 | 0x1760, 0x1832,
        1u << 18 | 0x1720, R_DATA, 1u << 18 | 0x0300, 1, 1u << 18 | 0x0300, 1,
        1u << 18 | 0x17FC, 5, 0x40000000u | 2u << 18 | 0x1800, 10 | 11u << 16, 12 | 13u << 16, 1u << 18 | 0x17FC, 0 };
    /* PUT between BEGIN and its value; as many indices as the batch before,
     * others */
    static const uint32_t cut_begin[] = {
        1u << 18 | 0x17FC, 5, 0x40000000u | 2u << 18 | 0x1800, 20 | 21u << 16, 22 | 23u << 16, 1u << 18 | 0x17FC, 0 };
    static uint32_t past[1 + 0xC2 + 2];
    uint32_t at = 0x1000, i, draws = s_draws;

    for (i = 0; i < 2; i++) {
        s_side[i].get = at;
        s_side[i].api->resync(at);
    }
    walk_both(&at, set_up, sizeof set_up / 4, 0);
    walk_both(&at, cut_begin, sizeof cut_begin / 4, 1);
    /* A command that runs past the class's last register, over the alpha test's
     * (which decodes nothing), and then the alpha test with that value */
    past[0] = 0xC2u << 18 | 0x1FFC;
    past[0xC3] = 1u << 18 | 0x0300;
    walk_both(&at, past, sizeof past / 4, 0);
    walk_both(&at, cut_begin, sizeof cut_begin / 4, 0);
    if (!same(&s_compared, "fixed stream", 0))
        return 0;
    if (s_draws - draws != 3) {
        printf("FAIL fixed stream: %u draws\n", s_draws - draws);
        return 0;
    }
    return 1;
}

/* One stream in several kicks. The ring wraps with a jump, there are calls,
 * PUT stops anywhere, and slots of NO_OPERATION 0 the walk has not reached
 * become software methods while it runs, as D3D's fence wait does it. */
static int random_stream(uint32_t seed)
{
    static uint32_t buf[0x10000];
    static Poke poke[4096];
    uint32_t at = 0x1000, kick, i, sub, n;

    s_rng = seed * 2654435761u | 1u;
    for (i = 0; i < 8; i++) {                           /* subroutines */
        const int lists = s_lists;
        s_out = buf; s_out_n = 0; s_out_max = 1000;
        s_lists = 0;                                    /* a name may come only as often as it was sent */
        gen_block(20 + below(300));
        s_lists = lists;
        buf[s_out_n++] = 0x00020000u;
        for (n = 0; n < s_out_n; n++)
            poke_both(R_SUBS + i * 0x1000 + 4 * n, buf[n]);
    }
    for (i = 0; i < 0x40000; i += 4)
        poke_both(R_DATA + i, small_float());
    s_side[0].host.contig_used = s_side[1].host.contig_used = R_DATA;
    s_side[0].get = s_side[1].get = at;
    s_side[0].api->resync(at);
    s_side[1].api->resync(at);
    for (kick = 0; kick < 12; kick++) {
        uint32_t start = at, slot[8], slots = 0, base_ev = s_compared;
        const PbpEvent *ev;

        s_out = buf; s_out_n = 0; s_out_max = 0x4000;
        alt_forget();
        for (i = 1 + below(4); i--;) {
            gen_block(below(1500));
            if (slots < 8) {                            /* a place to patch */
                slot[slots++] = s_out_n + 1;
                put(inc(1, 0x0100)); put(0);
            }
            if (below(3) == 0) {
                sub = R_SUBS + below(8) * 0x1000;
                put(sub | 2u);
            }
        }
        if (at + 4 * s_out_n + 8 > R_RING) {            /* no room: wrap first */
            poke_both(at, below(2) ? 0x1001u : 0x20001000u);
            at = start = 0x1000;
        }
        for (i = 0; i < s_out_n; i++)
            poke_both(at + 4 * i, buf[i]);
        for (i = 0; i < s_alt_n; i++)
            memcpy(s_side[1].mem + at + 4 * s_alt[i].at, &s_alt[i].word, 4);
        at += 4 * s_out_n;
        n = 0;
        for (i = 0; i < slots; i++)                     /* at an event early in the kick */
            if (below(2)) {
                poke[n].event = base_ev + 1 + below(3);
                poke[n].at = start + 4 * slot[i];
                poke[n].value = 5u | below(4) << 5;
                if (n && poke[n].event < poke[n - 1].event)
                    poke[n].event = poke[n - 1].event;
                n++;
            }
        {
            uint32_t cut = start, puts[6], cuts = 0, segments = !below(6);
            /* PUT stops anywhere; a segment drops what it cuts, and would go on in
             * the middle of a command */
            while (!segments && cut < at && cuts < 5) {
                cut += 4 * (1 + below(s_out_n));
                cut = start + 4 * alt_cut((cut - start) / 4);
                if (cut < at)
                    puts[cuts++] = cut;
            }
            puts[cuts++] = at;
            for (i = 0; i < 2; i++) {
                Side *s = &s_side[i];
                uint32_t k;
                s->poke = poke; s->pokes = s->host.piped ? 0 : n; s->poked = 0;
                for (k = 0; k < cuts; k++) {
                    /* the title allocates as it goes on */
                    s->host.contig_used = R_DATA + (kick * 6 + k) * 0x4000u;
                    s->api->set(&s->host);
                    if (segments)               /* the walk without a GET of its own */
                        s->api->segment(0x80000000u + (k ? puts[k - 1] : start), 0x80000000u + puts[k]);
                    else
                        s->api->walk(puts[k]);
                }
                if (segments) {
                    s->get = at;
                    s->api->resync(at);
                }
                s->pokes = 0;
            }
        }
        /* A slot patched after A had passed it means nothing: the walk reads
         * it from the ring in A's order, so B, which reads no earlier, must
         * still agree. */
        (void)s_side[0].api->events(&ev);
        if (!same(&s_compared, "seed", seed))
            return 0;
    }
    return 1;
}

static int s_switch;                    /* B's pipeline is turned on and off as it goes */
static int s_narrow_b;                  /* B is this build, as it is */
static int s_verify;

static int random_streams(uint32_t from, uint32_t seeds, int piped)
{
    uint32_t i, bad = 0, turns = 0;
    int on = 1;

    for (i = 0; i < 2; i++) {
        Side *s = &s_side[i];
        s->mem = two_windows(R_MEM, &s->host.base);
        if (!s->mem)
            return 0;
        s->host.contig_size = s->host.contig_used = R_MEM;
        s->host.fence_va = 0x80000000u + R_FENCE;
        s->host.record = 1;
        s->host.piped = piped;
        s->host.deep = !piped;
        s->host.lists = s_lists;
        s->host.switched = s_switch;
        s->api->init(&s->host);
        s->get = 0x1000;
    }
    bad = !fixed_streams();
    for (i = from; i < from + seeds && bad < 1; i++) {
        if (s_switch) {                 /* done at the stream's first flip, if it has one */
            int now = s_side[1].api->setting("RECOMP_PB_PIPELINE", i & 1 ? "1" : "0");
            s_side[1].api->setting("RECOMP_PB_UPLOAD_RUN", i & 2 ? "1" : "0");
            turns += now != on;
            on = now;
        }
        bad += !random_stream(i + 1);
    }
    if (s_switch) {
        printf("    the pipeline of B changed %u times\n", turns);
        bad += turns < seeds / 4;
    }
    printf("%s: %u streams, %u events, %u draws, %u differ; DMA_GET at most %u bytes behind\n",
           bad ? "FAIL" : "ok", i - from, s_events, s_draws, bad, s_lag_max);
    if (s_narrow_b) {
        uint32_t narrow = s_side[1].api->narrow();
        uint32_t wide = s_side[1].api->wide();
        printf("    %u draws of B with 16-bit indices, %u with 32\n", narrow, wide);
        bad += !narrow || !wide;                        /* the streams have both */
    }
    if (s_lists) {
        uint32_t wrong, drawn = s_side[1].api->lists_drawn(&wrong);
        printf("    %u draws of B were one list, %u wrong\n", drawn, wrong);
        bad += !drawn || wrong || (s_narrow_b && drawn >= s_side[1].api->narrow());
    }
    if (s_verify)
        for (i = 0; i < 2; i++) {
            uint32_t differ, n = s_side[i].api->verified(&differ);
            printf("    %c: %u draws from the submit thread compared with a full copy, %u differ\n", "AB"[i], n, differ);
            bad += !n || differ;
        }
    return !bad;
}

/* ---- kept frames --------------------------------------------------------- */

#define F_RING_BYTES (24u << 20)
static Nv2aPbCaptureHead s_head;
static uint32_t *s_words;               /* the file's methods */
static uint32_t *s_stream, s_stream_n, *s_kick, s_kick_n, s_headers, s_frame_draws;

static int triggers(uint32_t method)    /* does something, instead of setting a state */
{
    return method < 0x0180 || (method >= 0x01A8 && method < 0x0200)
        || (method >= 0x0B00 && method < 0x0C00) || (method >= 0x1500 && method < 0x1720)
        || (method >= 0x17C8 && method < 0x17D4) || (method >= 0x17FC && method < 0x1B00)
        || method == 0x1D6C || method == 0x1D70 || method == 0x1D94
        || (method >= 0x1E9C && method < 0x1EA8);
}

static void restore(const PbpApi *a)
{
    uint32_t i, j;

    for (i = 0; i < 0x800; i++)
        if (!triggers(i * 4))
            a->method(0, i * 4, s_head.reg[i]);
    a->method(0, 0x1E9C, 0);
    for (i = 0; i < 136; i++)
        for (j = 0; j < 4; j++)
            a->method(0, 0x0B00 + 4 * j, s_head.program[i][j]);
    a->method(0, 0x1EA4, 0);
    for (i = 0; i < 192; i++)
        for (j = 0; j < 4; j++) {
            uint32_t u;
            memcpy(&u, &s_head.constants[i][j], 4);
            a->method(0, 0x0B80 + 4 * j, u);
        }
    a->method(0, 0x1EA0, s_head.reg[0x1EA0 / 4]);
}

/* The kept methods as commands again: one command for registers that follow
 * each other or repeat one method, as far as D3D itself writes them together
 * (a group of registers ends a command), a kick every few draws. */
static void pack(uint32_t frames)
{
    uint32_t i = 0, frame = 0, since = 0;

    s_stream = (uint32_t *)malloc(F_RING_BYTES);
    s_kick = (uint32_t *)malloc(1u << 20);
    while (i < s_head.method_count && frame < frames && s_stream_n + 2100 < F_RING_BYTES / 4) {
        uint32_t sub = s_words[2 * i] >> 16, m = s_words[2 * i] & 0xFFFFu, n = 1, k;
        int noninc = 0;

        if (m >= 0x1800 && m <= 0x1818)
            for (noninc = 1; i + n < s_head.method_count && s_words[2 * (i + n)] == s_words[2 * i] && n < 2047;)
                n++;
        else if (m != 0x0100 && m != 0x0130 && m != 0x1D70 && m != 0x1D94 && m != 0x17FC && !sub)
            while (i + n < s_head.method_count && n < 32 && s_words[2 * (i + n)] == m + 4 * n
                   && ((m == 0x1518 && n < 4) || ((m + 4 * n) & (m >= 0x1500 && m < 0x1720 ? 15u : m >= 0x1880 && m < 0x1900 ? 7u
                                      : m >= 0x1980 && m < 0x1A00 ? 7u : m >= 0x1A00 && m < 0x1B00 ? 15u
                                      : m >= 0x1900 && m < 0x1980 ? 3u : m >= 0x0B00 && m < 0x0C00 ? 31u
                                      : 7u)) != 0))
                n++;
        else if (m == 0x1500 || m == 0x1518)
            n = 1;
        s_stream[s_stream_n++] = (noninc ? 0x40000000u : 0) | n << 18 | sub << 13 | m;
        for (k = 0; k < n; k++)
            s_stream[s_stream_n++] = s_words[2 * (i + k) + 1];
        s_headers++;
        if (!sub && m == 0x17FC && !s_words[2 * i + 1])
            s_frame_draws++;
        i += n;
        since += n + 1;
        if (since > 2000 && m == 0x17FC) {
            s_kick[s_kick_n++] = s_stream_n;
            since = 0;
        }
        frame += !sub && m == 0x0130;
    }
    s_kick[s_kick_n++] = s_stream_n;
    printf("%u draws, %u commands (%.1f a draw), %u words (%.1f a draw), %u kicks\n", s_frame_draws, s_headers,
           (double)s_headers / s_frame_draws, s_stream_n, (double)s_stream_n / s_frame_draws, s_kick_n);
}

static void play(Side *s, uint32_t from_kick, uint32_t to_kick)
{
    uint32_t k;

    if (!from_kick) {
        s->get = s_head.contig_size;
        s->api->resync(s->get);
    }
    for (k = from_kick; k < to_kick; k++)
        s->api->walk(s_head.contig_size + 4 * s_kick[k]);
}

/* Single step: every instruction B or A executes, by address. */
static uint32_t *s_hits;
static uintptr_t s_dll_lo, s_dll_hi;
static uint64_t s_steps, s_outside;
static volatile int s_stepping;
static int s_by_line;
static LONG WINAPI step(EXCEPTION_POINTERS *e)
{
#ifdef _WIN64
    uintptr_t ip = e->ContextRecord->Rip;
#else
    uintptr_t ip = e->ContextRecord->Eip;
#endif
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!s_stepping) {                  /* the last one: go on at full speed */
        e->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    s_steps++;
    if (ip >= s_dll_lo && ip < s_dll_hi)
        s_hits[ip - s_dll_lo]++;
    else
        s_outside++;
    e->ContextRecord->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

typedef struct { char name[64]; uint64_t n; uint32_t entry; } Row;
static int by_count(const void *a, const void *b)
{
    uint64_t x = ((const Row *)a)->n, y = ((const Row *)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void count(Side *s)
{
    static uint64_t s_line[16384];
    MEMORY_BASIC_INFORMATION mi;
    uintptr_t at;
    Row *rows = (Row *)calloc(4096, sizeof *rows);
    uint32_t n = 0, i, frames_draws = 0;
    char path[MAX_PATH];
    void *veh;

    s_dll_lo = (uintptr_t)s->dll;
    for (at = s_dll_lo; VirtualQuery((void *)at, &mi, sizeof mi) && mi.AllocationBase == (void *)s_dll_lo;)
        at = (uintptr_t)mi.BaseAddress + mi.RegionSize;
    s_dll_hi = at;
    s_hits = (uint32_t *)calloc(s_dll_hi - s_dll_lo, 4);
    play(s, 0, s_kick_n);                               /* warm: the one-time work is done */
    s->get = s_head.contig_size;
    s->api->resync(s->get);
    veh = AddVectoredExceptionHandler(1, step);
    {
        uint32_t k;
        for (k = 0; k < s_kick_n; k++) {
            const uint32_t *w = s_stream + (k ? s_kick[k - 1] : 0), *end = s_stream + s_kick[k];
            if (k % 4 != 1) {                           /* a quarter of the kicks */
                s->api->walk(s_head.contig_size + 4 * s_kick[k]);
                continue;
            }
            for (; w < end; w += 1 + ((*w >> 18) & 0x7FFu))
                frames_draws += *w == (1u << 18 | 0x17FCu) && !w[1];
            s_stepping = 1;
            __writeeflags(__readeflags() | 0x100u);
            s->api->walk(s_head.contig_size + 4 * s_kick[k]);
            s_stepping = 0;
        }
    }
    RemoveVectoredExceptionHandler(veh);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), NULL, FALSE);
    GetModuleFileNameA(s->dll, path, sizeof path);
    SymLoadModuleEx(GetCurrentProcess(), NULL, path, NULL, (DWORD64)s_dll_lo, 0, NULL, 0);
    for (at = s_dll_lo; at < s_dll_hi; at++) {
        char room[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *sym = (SYMBOL_INFO *)room;
        DWORD64 off = 0;
        const char *name = "?";
        if (!s_hits[at - s_dll_lo])
            continue;
        memset(room, 0, sizeof room);
        sym->SizeOfStruct = sizeof *sym;
        sym->MaxNameLen = 255;
        if (SymFromAddr(GetCurrentProcess(), (DWORD64)at, &off, sym))
            name = sym->Name;
        for (i = 0; i < n && strncmp(rows[i].name, name, 63); i++)
            ;
        if (i == n && n < 4095)
            snprintf(rows[n++].name, sizeof rows[0].name, "%s", name);
        rows[i].n += s_hits[at - s_dll_lo];
        if (!off)
            rows[i].entry = s_hits[at - s_dll_lo];
        if (s_by_line) {
            IMAGEHLP_LINE64 line;
            DWORD into;
            memset(&line, 0, sizeof line);
            line.SizeOfStruct = sizeof line;
            if (SymGetLineFromAddr64(GetCurrentProcess(), (DWORD64)at, &into, &line)
                    && line.LineNumber < sizeof s_line / sizeof s_line[0]
                    && strstr(line.FileName, "nv2a_pb_exec.c"))
                s_line[line.LineNumber] += s_hits[at - s_dll_lo];
        }
    }
    for (i = 0; s_by_line && i < sizeof s_line / sizeof s_line[0]; i++)
        if (s_line[i] >= 5ull * frames_draws)
            printf("line %u: %.1f\n", i, (double)s_line[i] / frames_draws);
    qsort(rows, n, sizeof *rows, by_count);
    printf("%.0f instructions a draw (%llu, %u draws; %.0f a draw outside the path)\n",
           (double)(s_steps - s_outside) / frames_draws, (unsigned long long)s_steps, frames_draws,
           (double)s_outside / frames_draws);
    for (i = 0; i < n && i < 45; i++)
        printf("  %-40s %8.1f a draw, %7.2f calls\n", rows[i].name, (double)rows[i].n / frames_draws,
               (double)rows[i].entry / frames_draws);
}

static double play_ms(Side *s)
{
    LARGE_INTEGER a, b, hz;

    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&a);
    play(s, 0, s_kick_n);
    QueryPerformanceCounter(&b);
    return 1000.0 * (double)(b.QuadPart - a.QuadPart) / (double)hz.QuadPart;
}

static int by_ms(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x > y ? 1 : x < y ? -1 : 0;
}

static int kept_frames(const char *path, int cpu, int pairs, const char *count_side, uint32_t frames)
{
    FILE *f = fopen(path, "rb");
    uint8_t *base, *mem, *mem2 = NULL, *base2 = NULL;
    uint32_t i, k, total;
    int ok = 1;

    if (!f || fread(&s_head, sizeof s_head, 1, f) != 1 || s_head.magic != NV2A_PB_CAPTURE_MAGIC)
        return 0;
    total = s_head.contig_size + F_RING_BYTES;
    mem = window(total, &base);
    if (cpu)                                            /* each draws in its own */
        mem2 = window(total, &base2);
    s_words = (uint32_t *)malloc((size_t)s_head.method_count * 8);
    if (!mem || (cpu && !mem2) || !s_words || fread(mem, 1, s_head.contig_size, f) != s_head.contig_size
        || fread(s_words, 8, s_head.method_count, f) != s_head.method_count
        || fread(mem, 1, s_head.contig_size, f) != s_head.contig_size)
        return 0;
    fclose(f);
    pack(frames < s_head.frames ? frames : s_head.frames);
    memcpy(mem + s_head.contig_size, s_stream, (size_t)s_stream_n * 4);
    if (cpu)
        memcpy(mem2, mem, total);
    for (i = 0; i < 2; i++) {
        Side *s = &s_side[i];
        s->mem = cpu && i ? mem2 : mem;
        s->host.base = cpu && i ? base2 : base;
        s->host.contig_size = s->host.contig_used = total;
        s->host.fence_va = 0x80000000u + total - 64 * (i + 1);
        s->host.cpu = cpu;
        s->host.record = !pairs && !count_side && !cpu;
        s->host.deep = 1;
        s->api->init(&s->host);
        restore(s->api);
    }
    if (count_side) {
        count(&s_side[count_side[0] == 'b']);
    } else if (pairs) {
        double *t[2];
        t[0] = (double *)malloc(sizeof(double) * (size_t)pairs);
        t[1] = (double *)malloc(sizeof(double) * (size_t)pairs);
        for (k = 0; k < 20; k++)
            for (i = 0; i < 2; i++)
                play(&s_side[i], 0, s_kick_n);
        for (k = 0; k < (uint32_t)pairs; k++)
            for (i = 0; i < 2; i++)
                t[i][k] = play_ms(&s_side[i]);
        for (i = 0; i < 2; i++) {
            qsort(t[i], (size_t)pairs, sizeof(double), by_ms);
            printf("%c: median %.4f ms, %.3f us a draw (5%% %.4f, 95%% %.4f)\n", "AB"[i], t[i][pairs / 2],
                   1000.0 * t[i][pairs / 2] / s_frame_draws, t[i][pairs / 20], t[i][pairs - 1 - pairs / 20]);
        }
        printf("B takes %.1f%% of A\n", 100.0 * t[1][pairs / 2] / t[0][pairs / 2]);
    } else if (cpu) {
        for (i = 0; i < 2; i++)
            play(&s_side[i], 0, s_kick_n);
        for (k = 0, i = 0; i < s_head.contig_size; i += 4)
            k += memcmp(mem + i, mem2 + i, 4) != 0;
        ok = !k;
        printf("%s: the CPU's pictures, %u of %u words of guest memory differ\n", ok ? "ok" : "FAIL", k,
               s_head.contig_size / 4);
    } else {
        uint32_t from = 0, round;
        for (round = 0; ok && round < 2; round++)       /* twice: from the kept state and from the last frame's */
            for (k = 0; ok && k < s_kick_n; k++) {
                for (i = 0; i < 2; i++)
                    play(&s_side[i], k, k + 1);
                ok = same(&from, "kick", k);
            }
        printf("%s: %u events, %u draws; DMA_GET at most %u bytes behind; acks %u against %u\n",
               ok ? "ok" : "FAIL", s_events, s_draws, s_lag_max, s_side[0].api->acks(), s_side[1].api->acks());
    }
    return ok;
}

int main(int argc, char **argv)
{
    static const char *a_env[16] = { "RECOMP_PB_EXEC=1", "RECOMP_PB_WALK=dma" }, *b_env[16];
    const char *a = NULL, *b = NULL, *file = NULL, *count_side = NULL;
    uint32_t seeds = 400, from = 0, frames = 1000, core = 2;
    int a_n = 2, b_n = 0, i, cpu = 0, piped = 0, pairs = 0, ok;

    for (i = 1; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(argv[i], "--a")) { a = v; i++; }
        else if (!strcmp(argv[i], "--b")) { b = v; i++; }
        else if (!strcmp(argv[i], "--a-env") && a_n < 14) { a_env[a_n++] = v; i++; }
        else if (!strcmp(argv[i], "--b-env") && b_n < 14) { b_env[b_n++] = v; i++; }
        else if (!strcmp(argv[i], "--seeds")) { seeds = (uint32_t)atoi(v); i++; }
        else if (!strcmp(argv[i], "--from")) { from = (uint32_t)atoi(v); i++; }
        else if (!strcmp(argv[i], "--frames")) { frames = (uint32_t)atoi(v); i++; }
        else if (!strcmp(argv[i], "--cpu")) cpu = 1;
        else if (!strcmp(argv[i], "--piped")) piped = 1;
        else if (!strcmp(argv[i], "--switch")) piped = s_switch = 1;
        else if (!strcmp(argv[i], "--verify")) piped = s_verify = 1;
        else if (!strcmp(argv[i], "--lists")) s_lists = 1;
        else if (!strcmp(argv[i], "--core")) { core = (uint32_t)atoi(v); i++; }
        else if (!strcmp(argv[i], "--lines")) s_by_line = 1;
        else if (!strcmp(argv[i], "--time")) { pairs = atoi(v); i++; }
        else if (!strcmp(argv[i], "--count")) { count_side = v; i++; }
        else file = argv[i];
    }
    if (!a)
        a_env[a_n++] = "RECOMP_PB_PACKETS=0";
    if (piped)
        SetEnvironmentVariableA("RECOMP_PB_PIPELINE", "1");
    if (s_verify) {
        SetEnvironmentVariableA("RECOMP_PB_DRAW_DELTA", "verify");
        SetEnvironmentVariableA("RECOMP_PB_REG_DELTA", "verify");
    }
    /* One core: the timings, and the XP's case. Refused, all of them. */
    SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)1 << (core & 31));
    if (!load(&s_side[0], a, a_env, a_n, "a"))
        return 2;
    if (!a)
        SetEnvironmentVariableA("RECOMP_PB_PACKETS", NULL);
    if (!load(&s_side[1], b, b_env, b_n, "b"))
        return 2;
    s_narrow_b = !b && !b_n;
    ok = file ? kept_frames(file, cpu, pairs, count_side, frames) : random_streams(from, seeds, piped);
    fflush(stdout);
    if (piped) {        /* the submit thread has no end, and its DLL cannot go from under it */
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), ok ? 0 : 1);
    }
    unload((a ? 0 : 1) | (b ? 0 : 2));
    return ok ? 0 : 1;
}
