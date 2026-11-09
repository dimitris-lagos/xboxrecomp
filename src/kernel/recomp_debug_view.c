/*
 * recomp_debug_view.c - symbols and text for the live debug window
 *
 * Why in-process:
 *   tools/xstate.py names a snapshot's frames after the fact. A live view
 *   has to do it while the title runs, so the same map parsing lives here,
 *   kept small: the map's function symbols sorted by address, the guest
 *   names a title project may keep beside it, and the kernel export names
 *   generated at build time from the comments in kernel_bridge.c (one
 *   source for them; see CMakeLists.txt).
 *
 * Nothing here suspends a thread or runs while one is suspended: the window
 * captures first (xbox_SnapshotThreads), then formats.
 */

#include "recomp_debug_view.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

/* MSVC's default for an x64 image, when a map leaves the line out. */
#define MAP_DEFAULT_PREFERRED 0x140000000ull
/* A symbol further back than this does not cover the address: it is the
 * last one before a gap (data, another section), as tools/xstate.py rules. */
#define MAP_MAX_DISTANCE      0x400000ull

typedef struct {
    uint64_t    va;                     /* the map's Rva+Base (preferred base) */
    const char *name;                   /* in map_text */
} map_sym;

typedef struct {
    uint32_t va;
    char    *name;                      /* owned */
} guest_name;

struct recomp_symbols {
    char       *map_text;               /* the map, symbol names cut out in place */
    map_sym    *syms;
    int         nsyms;
    uint64_t    preferred;
    guest_name *names;
    int         nnames, names_cap;
    uint64_t    base, size;
};

static const struct {
    uint32_t    ordinal;
    const char *name;
} s_ordinals[] = {
#include "kernel_ordinal_names.inc"
    { 0, NULL }
};

const char *recomp_kernel_ordinal_name(uint32_t ordinal)
{
    size_t i;

    for (i = 0; s_ordinals[i].name; i++)
        if (s_ordinals[i].ordinal == ordinal)
            return s_ordinals[i].name;
    return NULL;
}

recomp_symbols *recomp_symbols_new(void)
{
    recomp_symbols *s = (recomp_symbols *)calloc(1, sizeof *s);

    if (s)
        s->preferred = MAP_DEFAULT_PREFERRED;
    return s;
}

void recomp_symbols_free(recomp_symbols *s)
{
    int i;

    if (!s)
        return;
    for (i = 0; i < s->nnames; i++)
        free(s->names[i].name);
    free(s->names);
    free(s->syms);
    free(s->map_text);
    free(s);
}

void recomp_symbols_set_module(recomp_symbols *s, uint64_t base, uint64_t size)
{
    if (s) {
        s->base = base;
        s->size = size;
    }
}

int recomp_symbols_count(const recomp_symbols *s)
{
    return s ? s->nsyms : 0;
}

int recomp_symbols_name_count(const recomp_symbols *s)
{
    return s ? s->nnames : 0;
}

/* Reads a whole file, NUL-terminated; NULL when it cannot. */
static char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf = NULL;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = (char *)malloc((size_t)n + 1);
        if (buf) {
            *len = fread(buf, 1, (size_t)n, f);
            buf[*len] = 0;
        }
    }
    fclose(f);
    return buf;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Exactly n hex digits at p. */
static int hex_fixed(const char *p, int n, uint64_t *out)
{
    uint64_t v = 0;
    int i;

    for (i = 0; i < n; i++) {
        int d = hex_digit(p[i]);
        if (d < 0)
            return 0;
        v = (v << 4) | (uint64_t)d;
    }
    *out = v;
    return 1;
}

static int is_blank(char c)
{
    return c == ' ' || c == '\t';
}

/* One line of a map: " 0001:000012a0       sub_00268B30   00000001400022a0 f   x.obj".
 * Only functions (the "f" flag) are kept: data symbols would claim return
 * addresses that fall in a function without one of its own. */
static int map_line(char *p, char *end, map_sym *out)
{
    uint64_t sec, off, va;
    char *name;

    while (p < end && is_blank(*p))
        p++;
    if (end - p < 14 || !hex_fixed(p, 4, &sec) || p[4] != ':' || !hex_fixed(p + 5, 8, &off))
        return 0;
    p += 13;
    if (!is_blank(*p))
        return 0;
    while (p < end && is_blank(*p))
        p++;
    name = p;
    while (p < end && !is_blank(*p))
        p++;
    if (p == name || p >= end)
        return 0;
    *p++ = 0;                           /* the name ends here; the rest is not needed */
    while (p < end && is_blank(*p))
        p++;
    if (end - p < 18 || !hex_fixed(p, 16, &va))
        return 0;
    p += 16;
    if (!is_blank(p[0]))
        return 0;
    while (p < end && is_blank(*p))
        p++;
    if (p >= end || *p != 'f' || (p + 1 < end && !is_blank(p[1])))
        return 0;
    (void)sec;
    (void)off;
    out->va = va;
    out->name = name;
    return 1;
}

static int cmp_sym(const void *a, const void *b)
{
    uint64_t x = ((const map_sym *)a)->va, y = ((const map_sym *)b)->va;
    return x < y ? -1 : x > y;
}

int recomp_symbols_load_map_text(recomp_symbols *s, const char *text, size_t len)
{
    static const char preferred_key[] = "Preferred load address is ";
    char *copy, *p, *end;
    map_sym *syms = NULL;
    int n = 0, cap = 0;

    if (!s || !text)
        return -1;
    copy = (char *)malloc(len + 1);
    if (!copy)
        return -1;
    memcpy(copy, text, len);
    copy[len] = 0;
    for (p = copy, end = copy + len; p < end;) {
        char *eol = (char *)memchr(p, '\n', (size_t)(end - p));
        char *line_end = eol ? eol : end;
        char *key;
        map_sym m;

        if (line_end > p && line_end[-1] == '\r')
            line_end--;
        *line_end = 0;
        key = strstr(p, preferred_key);
        if (key) {
            uint64_t v = 0;
            const char *q = key + sizeof preferred_key - 1;
            int d;
            while ((d = hex_digit(*q)) >= 0) {
                v = (v << 4) | (uint64_t)d;
                q++;
            }
            if (v)
                s->preferred = v;
        } else if (map_line(p, line_end, &m)) {
            if (n == cap) {
                int ncap = cap ? cap * 2 : 1024;
                map_sym *grown = (map_sym *)realloc(syms, (size_t)ncap * sizeof *syms);
                if (!grown)
                    break;
                syms = grown;
                cap = ncap;
            }
            syms[n++] = m;
        }
        p = eol ? eol + 1 : end;
    }
    qsort(syms, (size_t)n, sizeof *syms, cmp_sym);
    free(s->syms);
    free(s->map_text);
    s->syms = syms;
    s->nsyms = n;
    s->map_text = copy;
    return n;
}

int recomp_symbols_load_map(recomp_symbols *s, const char *path)
{
    size_t len = 0;
    char *text = path ? read_all(path, &len) : NULL;
    int n;

    if (!text)
        return -1;
    n = recomp_symbols_load_map_text(s, text, len);
    free(text);
    return n;
}

/* ---- guest names ---------------------------------------------------------- */

static const char *skip_ws(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        p++;
    return p;
}

/* A JSON string at *pp into out (truncated to fit); 0 on a syntax error.
 * \uXXXX becomes '?': names are expected to be ASCII identifiers. */
static int json_string(const char **pp, const char *end, char *out, size_t cap)
{
    const char *p = *pp;
    size_t n = 0;

    if (p >= end || *p != '"')
        return 0;
    for (p++; p < end && *p != '"'; p++) {
        char c = *p;
        if (c == '\\') {
            if (++p >= end)
                return 0;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u':
                if (end - p < 5)
                    return 0;
                p += 4;
                c = '?';
                break;
            default:  c = *p; break;   /* \" \\ \/ */
            }
        }
        if (n + 1 < cap)
            out[n++] = c;
    }
    if (p >= end)
        return 0;
    out[n] = 0;
    *pp = p + 1;
    return 1;
}

/* Names a tool made up from an address say nothing the sub_ name does not. */
static int generic_name(const char *name)
{
    static const char *const prefixes[] = { "sub_", "FUN_", "LAB_", "thunk_FUN_" };
    size_t i;

    for (i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        size_t k = strlen(prefixes[i]);
        if (!strncmp(name, prefixes[i], k)) {
            const char *p = name + k;
            if (!*p)
                return 0;
            while (*p && hex_digit(*p) >= 0)
                p++;
            if (!*p)
                return 1;
        }
    }
    return 0;
}

static int add_name(recomp_symbols *s, uint32_t va, const char *name)
{
    size_t len = strlen(name);
    char *copy;

    if (s->nnames == s->names_cap) {
        int ncap = s->names_cap ? s->names_cap * 2 : 256;
        guest_name *grown = (guest_name *)realloc(s->names, (size_t)ncap * sizeof *grown);
        if (!grown)
            return 0;
        s->names = grown;
        s->names_cap = ncap;
    }
    copy = (char *)malloc(len + 1);
    if (!copy)
        return 0;
    memcpy(copy, name, len + 1);
    s->names[s->nnames].va = va;
    s->names[s->nnames].name = copy;
    s->nnames++;
    return 1;
}

static int cmp_name(const void *a, const void *b)
{
    uint32_t x = ((const guest_name *)a)->va, y = ((const guest_name *)b)->va;
    return x < y ? -1 : x > y;
}

int recomp_symbols_load_names_text(recomp_symbols *s, const char *text, size_t len)
{
    const char *p = text, *end = text + len;
    int n = 0, ok = 0;

    if (!s || !text)
        return -1;
    p = skip_ws(p, end);
    if (p < end && *p == '{') {
        p = skip_ws(p + 1, end);
        if (p < end && *p == '}') {
            ok = 1;
        } else {
            for (;;) {
                char key[32], value[256], *kend;
                unsigned long va;

                if (!json_string(&p, end, key, sizeof key))
                    break;
                p = skip_ws(p, end);
                if (p >= end || *p != ':')
                    break;
                p = skip_ws(p + 1, end);
                if (!json_string(&p, end, value, sizeof value))
                    break;
                va = strtoul(key, &kend, 0);
                if (kend != key && !*kend && value[0] && !generic_name(value) && add_name(s, (uint32_t)va, value))
                    n++;
                p = skip_ws(p, end);
                if (p < end && *p == ',') {
                    p = skip_ws(p + 1, end);
                    continue;
                }
                ok = p < end && *p == '}';
                break;
            }
        }
    }
    qsort(s->names, (size_t)s->nnames, sizeof *s->names, cmp_name);
    return ok ? n : -1;
}

int recomp_symbols_load_names(recomp_symbols *s, const char *path)
{
    size_t len = 0;
    char *text = path ? read_all(path, &len) : NULL;
    int n;

    if (!text)
        return -1;
    n = recomp_symbols_load_names_text(s, text, len);
    free(text);
    return n;
}

const char *recomp_symbols_guest_name(const recomp_symbols *s, uint32_t va)
{
    int lo = 0, hi;

    if (!s)
        return NULL;
    hi = s->nnames - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        uint32_t v = s->names[mid].va;
        if (v == va)
            return s->names[mid].name;
        if (v < va)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

/* ---- lookup ------------------------------------------------------------------ */

static int in_module(const recomp_symbols *s, uint64_t addr)
{
    return s && s->base && addr >= s->base && (!s->size || addr - s->base < s->size);
}

const char *recomp_symbols_lookup(const recomp_symbols *s, uint64_t addr)
{
    uint64_t va;
    int lo = 0, hi, best = -1;

    if (!s || !s->nsyms)
        return NULL;
    if (s->base) {
        if (!in_module(s, addr))
            return NULL;
        va = addr - s->base + s->preferred;
    } else {
        va = addr;
    }
    hi = s->nsyms - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (s->syms[mid].va <= va) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (best < 0 || va - s->syms[best].va > MAP_MAX_DISTANCE)
        return NULL;
    return s->syms[best].name;
}

/* sub_XXXXXXXX or sub_XXXXXXXX_gen: a lifted function, and its guest VA. */
static int guest_symbol(const char *name, uint32_t *va)
{
    uint64_t v;

    if (strncmp(name, "sub_", 4) || !hex_fixed(name + 4, 8, &v))
        return 0;
    if (name[12] && strcmp(name + 12, "_gen"))
        return 0;
    *va = (uint32_t)v;
    return 1;
}

const char *recomp_symbols_describe(const recomp_symbols *s, uint64_t addr,
                                    int *guest, char *buf, size_t n)
{
    /* A return address: one byte back is inside the call, so a call that
     * ends its function still names that function, not the next one. */
    const char *sym = addr ? recomp_symbols_lookup(s, addr - 1) : NULL;
    uint32_t va;

    if (guest)
        *guest = 0;
    if (sym && guest_symbol(sym, &va)) {
        const char *name = recomp_symbols_guest_name(s, va);
        if (guest)
            *guest = 1;
        snprintf(buf, n, name ? "sub_%08X %s" : "sub_%08X", va, name);
    } else if (sym) {
        snprintf(buf, n, "%s", sym);
    } else if (in_module(s, addr)) {
        snprintf(buf, n, "exe+0x%llX", (unsigned long long)(addr - s->base));
    } else {
#ifdef _WIN32
        HMODULE mod = NULL;
        char path[MAX_PATH];
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)addr, &mod)
            && GetModuleFileNameA(mod, path, sizeof path)) {
            const char *file = path, *q;
            for (q = path; *q; q++)
                if (*q == '\\' || *q == '/')
                    file = q + 1;
            snprintf(buf, n, "%s+0x%llX", file,
                     (unsigned long long)(addr - (uint64_t)(uintptr_t)mod));
            return buf;
        }
#endif
        snprintf(buf, n, "0x%llX", (unsigned long long)addr);
    }
    return buf;
}

/* ---- the text ------------------------------------------------------------------ */

/* Room kept back for the truncation line. */
#define OUT_RESERVE 64

typedef struct {
    char  *p;
    size_t cap, len;
    int    full;
} out_buf;

static void put(out_buf *o, const char *fmt, ...)
{
    va_list ap;
    int k;
    size_t room;

    if (o->full)
        return;
    room = o->cap - o->len;
    va_start(ap, fmt);
    k = vsnprintf(o->p + o->len, room, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= room) {
        o->p[o->len] = 0;               /* drop the partial piece */
        o->full = 1;
        return;
    }
    o->len += (size_t)k;
}

static void put_duration(out_buf *o, uint64_t ms)
{
    if (ms < 1000)
        put(o, "%llu ms", (unsigned long long)ms);
    else
        put(o, "%.1f s", (double)ms / 1000.0);
}

static void put_ordinal(out_buf *o, uint32_t ordinal)
{
    const char *name;

    if (ordinal == 0xFFFFFFFFu) {       /* entered with no ordinal */
        put(o, "an unnumbered kernel call");
        return;
    }
    name = recomp_kernel_ordinal_name(ordinal);
    if (name)
        put(o, "%s (%u)", name, ordinal);
    else
        put(o, "ordinal %u", ordinal);
}

/* Host frames, innermost first: each lifted function on its own line, the
 * runtime between them folded onto one, as tools/xstate.py prints them. */
static void put_frames(out_buf *o, const recomp_symbols *sym, const uint64_t *frame, int n)
{
    int i, runtime = 0;

    if (n <= 0) {
        put(o, "    (no host frames)\r\n");
        return;
    }
    for (i = 0; i < n; i++) {
        char name[160];
        int guest;

        recomp_symbols_describe(sym, frame[i], &guest, name, sizeof name);
        if (guest) {
            if (runtime)
                put(o, "\r\n");
            runtime = 0;
            put(o, "    %s\r\n", name);
        } else {
            put(o, runtime ? " < %s" : "    [runtime] %s", name);
            runtime = 1;
        }
    }
    if (runtime)
        put(o, "\r\n");
}

static void put_thread(out_buf *o, const recomp_symbols *sym, const XBOX_THREAD_VIEW *t)
{
    int j;

    put(o, "thread %lu \"%s\"  %s  kernel calls %ld\r\n", t->tid, t->role[0] ? t->role : "guest",
        !t->alive ? "exited" : t->suspended ? "alive" : "alive (could not suspend)",
        t->kernel_calls);
    if (!t->alive)
        return;
    put(o, "  in ");
    if (t->in_kernel) {
        put_ordinal(o, t->ordinal);
        put(o, " for ");
        put_duration(o, t->ms);
        put(o, ", called from 0x%08X", t->caller);
    } else if (t->depth > t->nest) {
        put(o, "a level deeper than the %d kept", t->nest);
    } else if (t->nest > 0) {
        put(o, "guest code, called back by ");
        for (j = t->nest - 1; j >= 0 && !t->nest_ordinal[j]; j--)
            ;
        if (j >= 0)
            put_ordinal(o, t->nest_ordinal[j]);
        else
            put(o, "the runtime");
    } else {
        put(o, "guest code");
    }
    put(o, "\r\n");
    if (t->nest > 0) {
        put(o, "  via ");
        for (j = 0; j < t->nest; j++) {
            if (j)
                put(o, " > ");
            if (t->nest_ordinal[j])
                put_ordinal(o, t->nest_ordinal[j]);
            else
                put(o, "[guest]");
            put(o, " ");
            put_duration(o, t->nest_ms[j]);
        }
        put(o, "\r\n");
    }
    put(o, "  regs: eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X\r\n",
        t->regs[0], t->regs[1], t->regs[2], t->regs[3], t->regs[4], t->regs[5], t->regs[6], t->regs[7]);
    put(o, "  host stack:\r\n");
    put_frames(o, sym, t->frame, t->frames);
}

size_t recomp_debug_format(char *out, size_t cap, const recomp_symbols *sym,
                           const RECOMP_DEBUG_STATUS *st,
                           const XBOX_THREAD_VIEW *thr, int nthr,
                           const XBOX_FIBER_VIEW *fib, int nfib)
{
    out_buf o;
    int i;

    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (cap <= OUT_RESERVE)
        return 0;
    o.p = out;
    o.cap = cap - OUT_RESERVE;
    o.len = 0;
    o.full = 0;

    if (st) {
        put(&o, "uptime ");
        put_duration(&o, st->uptime_ms);
        put(&o, "   frames %lu", st->frames);
        if (st->fps >= 0)
            put(&o, "   %.1f fps", st->fps);
        if (st->frame_seen) {
            put(&o, "   last frame ");
            put_duration(&o, st->ms_since_frame);
            put(&o, " ago");
        } else {
            put(&o, "   no frame yet");
        }
        put(&o, "\r\n");
        if (st->cpu_owner_tid)
            put(&o, "guest CPU held by tid %lu\r\n", st->cpu_owner_tid);
        else
            put(&o, "guest CPU free\r\n");
    }
    if (recomp_symbols_count(sym))
        put(&o, "symbols: %d functions from the linker map, %d guest names\r\n",
            recomp_symbols_count(sym), recomp_symbols_name_count(sym));
    else
        put(&o, "symbols: no linker map (link with /MAP, or set RECOMP_DEBUG_MAP)\r\n");
    if (st && st->note)
        put(&o, "%s\r\n", st->note);

    put(&o, "\r\n%d guest thread(s)\r\n", nthr);
    for (i = 0; i < nthr; i++) {
        put(&o, "\r\n");
        put_thread(&o, sym, &thr[i]);
    }

    put(&o, "\r\n%d fiber(s) suspended", st ? st->fibers_total : nfib);
    if (st && st->fibers_total > nfib)
        put(&o, ", first %d shown", nfib);
    put(&o, "\r\n");
    for (i = 0; i < nfib; i++) {
        put(&o, "\r\nfiber esp 0x%08X  last on tid %lu%s\r\n", fib[i].esp, fib[i].owner_tid,
            fib[i].is_thread ? "  (a thread's own context)" : "");
        put_frames(&o, sym, fib[i].frame, fib[i].frames);
    }

    if (o.full) {
        /* The reserve is still free: o.cap stopped short of it. */
        o.cap = cap;
        o.full = 0;
        put(&o, "\r\n... (truncated)\r\n");
    }
    return o.len;
}
