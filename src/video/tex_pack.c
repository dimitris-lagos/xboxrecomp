/*
 * Texture dumps and replacement packs (see tex_pack.h).
 *
 * Images are read and written through the Windows Imaging Component, which
 * ships with Windows: PNG for dumps; PNG, DDS, JPEG, BMP or TIFF in a pack.
 * Dumps are encoded on a thread of their own, so a track load that brings in
 * hundreds of textures does not stall the GPU thread for each PNG; the GPU
 * thread waits only when more than DUMP_QUEUE_BYTES are still queued. A pack's
 * images are read, decoded and made into textures on threads of their own too
 * (tex_pack_request).
 */
#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "../platform/host_dll.h"   /* optional DLLs on older Windows */
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tex_pack.h"
#include "../platform/recomp_exit_hook.h"   /* the windows end with ExitProcess */

#define DUMP_QUEUE_BYTES (256u << 20)
/* Pack images made and not taken yet: the oldest is given up beyond this and what
 * was loaded ahead (a test sets a smaller one). */
#ifndef TEX_PACK_HOLD_MB
#define TEX_PACK_HOLD_MB 512
#endif
/* RECOMP_TEX_PACK_AHEAD's default: images made before a draw asks for them. */
#define AHEAD_MB (sizeof(void *) >= 8 ? 512 : 0)
#define LOAD_THREADS 2

/* ---- settings ------------------------------------------------------------ */

static char s_dump_dir[MAX_PATH], s_pack_dir[MAX_PATH];
static int s_env_read;
static ULONGLONG s_t0;          /* dump.csv's time origin */

/* Set, and not "0" or "off" (what a settings window stores for none). */
static int env_dir(const char *v)
{
    return v && *v && strcmp(v, "0") != 0 && _stricmp(v, "off") != 0;
}

static void read_env(void)
{
    const char *d, *p;

    if (s_env_read)
        return;
    s_env_read = 1;
    d = getenv("RECOMP_TEX_DUMP_DIR");
    p = getenv("RECOMP_TEX_PACK");
    if (env_dir(d)) {
        snprintf(s_dump_dir, sizeof s_dump_dir, "%s", d);
        CreateDirectoryA(s_dump_dir, NULL);
        s_t0 = GetTickCount64();
        fprintf(stderr, "  [TEXPACK] dumping textures to %s\n", s_dump_dir);
    }
    if (env_dir(p))
        snprintf(s_pack_dir, sizeof s_pack_dir, "%s", p);
}

int tex_pack_dump_on(void)
{
    read_env();
    return s_dump_dir[0] != 0;
}

int tex_pack_load_on(void)
{
    read_env();
    return s_pack_dir[0] != 0;
}

/* ---- names ----------------------------------------------------------------- */

static uint64_t rotl64(uint64_t v, int r)
{
    return (v << r) | (v >> (64 - r));
}

static uint64_t mix_bytes(uint64_t h, const uint8_t *p, size_t n)
{
    const uint64_t c1 = 0x87C37B91114253D5ull, c2 = 0x4CF5AD432745937Full;
    uint64_t k;
    size_t i;

    for (i = 0; i + 8 <= n; i += 8) {
        memcpy(&k, p + i, 8);              /* little-endian, as the guest stores it */
        k = rotl64(k * c1, 31) * c2;
        h = rotl64(h ^ k, 27) * 5u + 0x52DCE729u;
    }
    k = 0;
    for (; i < n; i++)
        k = (k << 8) | p[i];
    k = rotl64(k * c1, 31) * c2;
    return rotl64(h ^ k, 27) * 5u + 0x52DCE729u;
}

static uint64_t fmix64(uint64_t h)
{
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
}

uint64_t tex_pack_hash(const uint8_t *data, size_t n, const uint8_t *pal, size_t pal_n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;

    h = mix_bytes(h, data, n);
    if (pal && pal_n)
        h = mix_bytes(h ^ (uint64_t)pal_n, pal, pal_n);
    return fmix64(h);
}

void tex_pack_name(char *buf, size_t n, uint32_t w, uint32_t h, uint32_t format, uint64_t hash)
{
    snprintf(buf, n, "%ux%u-%02X-%016llx", w, h, format & 0xFFu, (unsigned long long)hash);
}

/* The name a file's base name starts with, in canonical spelling (anything
 * after it -- an upscaler's "_out" -- is ignored); 0 when it has none. */
static int name_of_file(const char *file, char *name, size_t n)
{
    unsigned w, h, f;
    unsigned long long hash;
    int used = 0;
    char canon[64];

    if (sscanf(file, "%ux%u-%2x-%16llx%n", &w, &h, &f, &hash, &used) != 4 || used <= 0)
        return 0;
    tex_pack_name(canon, sizeof canon, w, h, f, hash);
    if ((size_t)used != strlen(canon) || _strnicmp(file, canon, (size_t)used) != 0)
        return 0;
    snprintf(name, n, "%s", canon);
    return 1;
}

/* A set of names (open addressing), each with an optional path. */
typedef struct {
    char name[48];
    char *path;
} NameSlot;

typedef struct {
    NameSlot *slot;
    uint32_t cap, n;
} NameSet;

static uint32_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)(*s | 0x20)) * 16777619u;    /* case-folded hex */
    return h;
}

static NameSlot *set_find(NameSet *s, const char *name)
{
    uint32_t i;

    if (!s->cap)
        return NULL;
    for (i = name_hash(name) & (s->cap - 1); s->slot[i].name[0]; i = (i + 1) & (s->cap - 1))
        if (!_stricmp(s->slot[i].name, name))
            return &s->slot[i];
    return NULL;
}

static NameSlot *set_add(NameSet *s, const char *name, const char *path)
{
    uint32_t i;

    if (s->n * 2 + 2 > s->cap) {
        NameSet bigger;
        uint32_t k;
        bigger.cap = s->cap ? s->cap * 2 : 1024;
        bigger.n = 0;
        bigger.slot = (NameSlot *)calloc(bigger.cap, sizeof *bigger.slot);
        if (!bigger.slot)
            return NULL;
        for (k = 0; k < s->cap; k++)
            if (s->slot[k].name[0]) {
                for (i = name_hash(s->slot[k].name) & (bigger.cap - 1); bigger.slot[i].name[0];
                     i = (i + 1) & (bigger.cap - 1))
                    ;
                bigger.slot[i] = s->slot[k];
                bigger.n++;
            }
        free(s->slot);
        *s = bigger;
    }
    for (i = name_hash(name) & (s->cap - 1); s->slot[i].name[0]; i = (i + 1) & (s->cap - 1))
        if (!_stricmp(s->slot[i].name, name))
            return &s->slot[i];
    snprintf(s->slot[i].name, sizeof s->slot[i].name, "%s", name);
    s->slot[i].path = path ? _strdup(path) : NULL;
    s->n++;
    return &s->slot[i];
}

static int image_ext(const char *file)
{
    const char *dot = strrchr(file, '.');
    return dot && (!_stricmp(dot, ".png") || !_stricmp(dot, ".dds") || !_stricmp(dot, ".jpg")
                   || !_stricmp(dot, ".jpeg") || !_stricmp(dot, ".bmp") || !_stricmp(dot, ".tif")
                   || !_stricmp(dot, ".tiff"));
}

/* Every image under dir (subfolders too, a few levels deep) by name. */
static void scan_dir(NameSet *s, const char *dir, int depth, uint32_t *dups)
{
    char pattern[MAX_PATH], path[MAX_PATH], name[48];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (fd.cFileName[0] == '.')
            continue;
        snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 6)
                scan_dir(s, path, depth + 1, dups);
            continue;
        }
        if (!image_ext(fd.cFileName) || !name_of_file(fd.cFileName, name, sizeof name))
            continue;
        if (set_find(s, name)) {
            if (dups && (*dups)++ < 10)
                fprintf(stderr, "  [TEXPACK] %s: another image for this texture is used\n", path);
            continue;
        }
        set_add(s, name, path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* ---- WIC ------------------------------------------------------------------- */

/* A WIC factory for the calling thread (COM initialised there if it was not). */
static __declspec(thread) IWICImagingFactory *t_wic;
static __declspec(thread) int t_wic_tried, t_wic_com;

static IWICImagingFactory *wic_factory(void)
{
    if (t_wic || t_wic_tried)
        return t_wic;
    t_wic_tried = 1;
    /* RPC_E_CHANGED_MODE: COM is already up, and not ours to end. */
    t_wic_com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&t_wic)))
        t_wic = NULL;
    if (!t_wic)
        fprintf(stderr, "  [TEXPACK] the Windows Imaging Component is not available\n");
    return t_wic;
}

/* Before a thread that used it ends. */
static void wic_done(void)
{
    if (t_wic)
        IWICImagingFactory_Release(t_wic);
    if (t_wic_com)
        CoUninitialize();
    t_wic = NULL;
    t_wic_tried = t_wic_com = 0;
}

static int wide_path(const char *path, WCHAR *out, int n)
{
    return MultiByteToWideChar(CP_ACP, 0, path, -1, out, n) > 0;
}

static int png_write(const char *path, const uint32_t *bgra, uint32_t w, uint32_t h)
{
    IWICImagingFactory *f = wic_factory();
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    WCHAR wpath[MAX_PATH];
    int ok = 0;

    if (!f || !wide_path(path, wpath, MAX_PATH))
        return 0;
    if (SUCCEEDED(IWICImagingFactory_CreateStream(f, &stream))
        && SUCCEEDED(IWICStream_InitializeFromFilename(stream, wpath, GENERIC_WRITE))
        && SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc))
        && SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream, WICBitmapEncoderNoCache))
        && SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL))
        && SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL))
        && SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, w, h))
        && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &pf))
        && IsEqualGUID(&pf, &GUID_WICPixelFormat32bppBGRA)
        && SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, h, w * 4, w * h * 4, (BYTE *)bgra))
        && SUCCEEDED(IWICBitmapFrameEncode_Commit(frame))
        && SUCCEEDED(IWICBitmapEncoder_Commit(enc)))
        ok = 1;
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (stream) IWICStream_Release(stream);
    if (!ok)
        DeleteFileA(path);
    return ok;
}

static uint32_t *image_read(const char *path, uint32_t *w, uint32_t *h)
{
    IWICImagingFactory *f = wic_factory();
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSource *bgra = NULL;
    WCHAR wpath[MAX_PATH];
    UINT iw = 0, ih = 0;
    uint32_t *px = NULL;

    if (!f || !host_dll_present("windowscodecs.dll") || !wide_path(path, wpath, MAX_PATH))
        return NULL;
    if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(f, wpath, NULL, GENERIC_READ,
                                                               WICDecodeMetadataCacheOnDemand, &dec))
        && SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &frame))
        && SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA,
                                            (IWICBitmapSource *)frame, &bgra))
        && SUCCEEDED(IWICBitmapSource_GetSize(bgra, &iw, &ih))
        && iw && ih && iw <= 16384 && ih <= 16384) {
        px = (uint32_t *)malloc((size_t)iw * ih * 4);
        if (px && FAILED(IWICBitmapSource_CopyPixels(bgra, NULL, iw * 4, iw * ih * 4, (BYTE *)px))) {
            free(px);
            px = NULL;
        }
    }
    if (bgra) IWICBitmapSource_Release(bgra);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (px) {
        *w = iw;
        *h = ih;
    }
    return px;
}

/* ---- dumps ------------------------------------------------------------------ */

typedef struct DumpJob {
    struct DumpJob *next;
    char name[48];
    uint32_t w, h, format, va, flip, ms;
    uint32_t *px;
} DumpJob;

static NameSet s_dumped;
static int s_dumped_scanned;
static CRITICAL_SECTION s_q_cs;
static CONDITION_VARIABLE s_q_cv, s_q_room;
static DumpJob *s_q_head, *s_q_tail;
static size_t s_q_bytes;
static uint32_t s_q_busy;
static HANDLE s_q_thread;
static uint32_t s_dump_written, s_dump_failed;

static DWORD WINAPI dump_thread(LPVOID arg)
{
    FILE *csv;
    char path[MAX_PATH], tmp[MAX_PATH + 8];

    (void)arg;
    snprintf(path, sizeof path, "%s\\dump.csv", s_dump_dir);
    csv = fopen(path, "a");
    if (csv) {
        fseek(csv, 0, SEEK_END);
        if (ftell(csv) == 0)
            fprintf(csv, "ms,name,width,height,format,guest_va,flip\n");
        fflush(csv);
    }
    for (;;) {
        DumpJob *j;
        EnterCriticalSection(&s_q_cs);
        while (!s_q_head)
            SleepConditionVariableCS(&s_q_cv, &s_q_cs, INFINITE);
        j = s_q_head;
        s_q_head = j->next;
        if (!s_q_head)
            s_q_tail = NULL;
        s_q_busy = 1;
        LeaveCriticalSection(&s_q_cs);

        /* Through a temporary file: a run cut short never leaves a half
         * PNG that a later run would take as dumped. */
        snprintf(path, sizeof path, "%s\\%s.png", s_dump_dir, j->name);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        if (png_write(tmp, j->px, j->w, j->h) && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
            s_dump_written++;
            if (csv) {
                fprintf(csv, "%u,%s,%u,%u,%02X,%08X,%u\n", j->ms, j->name, j->w, j->h,
                        j->format, j->va, j->flip);
                fflush(csv);
            }
        } else {
            DeleteFileA(tmp);
            if (s_dump_failed++ < 5)
                fprintf(stderr, "  [TEXPACK] could not write %s\n", path);
        }

        EnterCriticalSection(&s_q_cs);
        s_q_bytes -= (size_t)j->w * j->h * 4;
        s_q_busy = 0;
        WakeAllConditionVariable(&s_q_room);
        LeaveCriticalSection(&s_q_cs);
        free(j->px);
        free(j);
    }
}

static int load_quit(DWORD ms);

/* Both threads' work at the end of the process. */
static void finish_on_exit(void)
{
    tex_pack_flush();
    load_quit(2000);
}

static void finish_hook(const char *why)
{
    (void)why;
    finish_on_exit();
}

/* Through exit(), and through a window's ExitProcess, which skips atexit. */
static void exit_hooks(void)
{
    static int done;

    if (done)
        return;
    done = 1;
    atexit(finish_on_exit);
    recomp_exit_hook_add(finish_hook);
}

int tex_pack_dumped(const char *name)
{
    if (!tex_pack_dump_on())
        return 1;
    if (!s_dumped_scanned) {
        s_dumped_scanned = 1;
        scan_dir(&s_dumped, s_dump_dir, 6, NULL);       /* this folder only */
        if (s_dumped.n)
            fprintf(stderr, "  [TEXPACK] %u textures already in the dump folder\n", s_dumped.n);
    }
    return set_find(&s_dumped, name) != NULL;
}

void tex_pack_dump(const char *name, const uint32_t *bgra, uint32_t w, uint32_t h,
                   uint32_t format, uint32_t guest_va, uint32_t flip)
{
    DumpJob *j;
    size_t bytes = (size_t)w * h * 4;

    if (!tex_pack_dump_on() || tex_pack_dumped(name) || !w || !h)
        return;
    if (!s_q_thread) {
        InitializeCriticalSection(&s_q_cs);
        InitializeConditionVariable(&s_q_cv);
        InitializeConditionVariable(&s_q_room);
        s_q_thread = CreateThread(NULL, 0, dump_thread, NULL, 0, NULL);
        if (!s_q_thread) {
            fprintf(stderr, "  [TEXPACK] no dump thread; dumping off\n");
            s_dump_dir[0] = 0;
            return;
        }
        SetThreadPriority(s_q_thread, THREAD_PRIORITY_BELOW_NORMAL);
        exit_hooks();              /* queued images are written before the process ends */
    }
    j = (DumpJob *)calloc(1, sizeof *j);
    if (!j || !(j->px = (uint32_t *)malloc(bytes))) {
        free(j);
        return;
    }
    memcpy(j->px, bgra, bytes);
    snprintf(j->name, sizeof j->name, "%s", name);
    j->w = w; j->h = h; j->format = format; j->va = guest_va; j->flip = flip;
    j->ms = (uint32_t)(GetTickCount64() - s_t0);
    set_add(&s_dumped, name, NULL);

    EnterCriticalSection(&s_q_cs);
    while (s_q_bytes > DUMP_QUEUE_BYTES)
        SleepConditionVariableCS(&s_q_room, &s_q_cs, INFINITE);
    s_q_bytes += bytes;
    if (s_q_tail)
        s_q_tail->next = j;
    else
        s_q_head = j;
    s_q_tail = j;
    WakeConditionVariable(&s_q_cv);
    LeaveCriticalSection(&s_q_cs);
}

void tex_pack_dump_bytes(const char *name, const void *data, size_t n)
{
    static int on = -1;
    char path[MAX_PATH];
    FILE *f;

    if (on < 0) {
        const char *e = getenv("RECOMP_TEX_DUMP_RAW");
        on = e && *e && *e != '0';
    }
    if (!on || !tex_pack_dump_on())
        return;
    snprintf(path, sizeof path, "%s\\%s.bin", s_dump_dir, name);
    if ((f = fopen(path, "wb")) != NULL) {
        fwrite(data, 1, n, f);
        fclose(f);
    }
}

void tex_pack_flush(void)
{
    static LONG done;

    if (!s_q_thread || InterlockedExchange(&done, 1))
        return;
    EnterCriticalSection(&s_q_cs);
    while (s_q_head || s_q_busy)
        SleepConditionVariableCS(&s_q_room, &s_q_cs, 5000);
    LeaveCriticalSection(&s_q_cs);
    fprintf(stderr, "  [TEXPACK] %u textures dumped (%u failed)\n", s_dump_written, s_dump_failed);
}

/* ---- packs ------------------------------------------------------------------ */

/* One image of the pack on its way to the caller. Its state says who may
 * touch the rest: a worker while PIC_WAITING, whoever took it from PIC_READY to
 * PIC_CLAIMED (the caller, or a worker that gives the oldest up) until it is
 * PIC_NONE again. */
enum { PIC_NONE = TEX_PACK_NONE, PIC_WAITING = TEX_PACK_WAITING, PIC_READY = TEX_PACK_READY,
       PIC_FAILED = TEX_PACK_FAILED, PIC_CLAIMED };
typedef struct {
    volatile LONG state;
    uint32_t want;                  /* slices asked for */
    uint32_t w, h, slices, kb;
    LONG seq;                       /* the order they were made in */
    void *made;
} Pic;

static NameSet s_pack;
static int s_pack_scanned;
static Pic *s_pic;                      /* beside s_pack.slot; an id is the index + 1 */

/* Requests, in order: only the caller's thread writes the ring and its head, so
 * it never waits for a worker. An image is in it once at most, so it holds all. */
static uint32_t *s_ring;
static volatile LONG s_ring_head;
static uint32_t s_ring_tail;            /* the workers', under s_load_cs */
static CRITICAL_SECTION s_load_cs;
static HANDLE s_load_sem, s_load_thread[LOAD_THREADS];
static uint32_t s_load_threads;
static volatile LONG s_load_quit, s_load_pending, s_load_seq, s_held_kb;
static volatile LONG s_ahead_next;      /* the next slot to look at ahead of a draw */
static LONG s_ahead_kb;
static TexPackMake s_make;
static TexPackDrop s_drop;
static void *s_make_arg;

static void pack_scan(void)
{
    uint32_t dups = 0;

    if (s_pack_scanned)
        return;
    s_pack_scanned = 1;
    scan_dir(&s_pack, s_pack_dir, 0, &dups);
    fprintf(stderr, "  [TEXPACK] pack %s: %u replacement images%s\n", s_pack_dir, s_pack.n,
            dups ? " (some textures have more than one; the first found is used)" : "");
    if (s_pack.cap) {
        s_pic = (Pic *)calloc(s_pack.cap, sizeof *s_pic);
        s_ring = (uint32_t *)calloc(s_pack.cap, sizeof *s_ring);
    }
}

int tex_pack_has(const char *name)
{
    if (!tex_pack_load_on())
        return 0;
    pack_scan();
    return set_find(&s_pack, name) != NULL;
}

uint32_t *tex_pack_load(const char *name, uint32_t *w, uint32_t *h)
{
    NameSlot *s;
    uint32_t *px;

    if (!tex_pack_has(name) || !(s = set_find(&s_pack, name)) || !s->path)
        return NULL;
    px = image_read(s->path, w, h);
    if (!px)
        fprintf(stderr, "  [TEXPACK] could not read %s\n", s->path);
    return px;
}

/* ---- packs, away from the caller's thread ------------------------------------ */

static void pic_drop(Pic *p)            /* claimed */
{
    if (s_drop)
        s_drop(p->made);
    else
        free(p->made);
    p->made = NULL;
    InterlockedExchangeAdd(&s_held_kb, -(LONG)p->kb);
    InterlockedExchange(&p->state, PIC_NONE);
}

static int pic_claim(Pic *p)
{
    return InterlockedCompareExchange(&p->state, PIC_CLAIMED, PIC_READY) == PIC_READY;
}

/* Images nobody came for: the oldest go, but not the one just made. */
static void held_trim(const Pic *keep)
{
    const LONG most = s_ahead_kb + TEX_PACK_HOLD_MB * 1024;

    while (s_held_kb > most) {
        Pic *old = NULL;
        uint32_t i;

        for (i = 0; i < s_pack.cap; i++)
            if (s_pic[i].state == PIC_READY && &s_pic[i] != keep
                && (!old || s_pic[i].seq - old->seq < 0))
                old = &s_pic[i];
        if (!old)
            return;
        if (pic_claim(old))
            pic_drop(old);
    }
}

/* The slices of an image made before a draw has said how many: they are one
 * under the other, so it is that many times as tall as its name says. */
static uint32_t slices_guess(const char *name, uint32_t w, uint32_t h)
{
    unsigned tw = 0, th = 0;
    uint64_t a, b;

    if (sscanf(name, "%ux%u", &tw, &th) != 2 || !tw || !th)
        return 1;
    a = (uint64_t)h * tw;
    b = (uint64_t)w * th;
    return a > b && a % b == 0 ? (uint32_t)(a / b) : 1;
}

static void pic_load(uint32_t i, int ahead)
{
    const NameSlot *s = &s_pack.slot[i];
    Pic *p = &s_pic[i];
    uint32_t *px = image_read(s->path, &p->w, &p->h);
    const int readable = px != NULL;

    p->made = px;
    if (!px) {
        fprintf(stderr, "  [TEXPACK] could not read %s\n", s->path);
    } else {
        uint64_t bytes = (uint64_t)p->w * p->h * 4;
        p->slices = ahead ? slices_guess(s->name, p->w, p->h) : p->want;
        if (s_make) {
            p->made = s_make(s_make_arg, s->name, px, p->w, p->h, p->slices);
            free(px);
            bytes += bytes / (p->slices == 1 ? 3 : 6);  /* the smaller levels */
        }
        p->kb = (uint32_t)(bytes >> 10) + 1;
    }
    p->seq = InterlockedIncrement(&s_load_seq);
    if (p->made)
        InterlockedExchangeAdd(&s_held_kb, (LONG)p->kb);
    /* Refused ahead of a request: perhaps for slices it does not have. */
    InterlockedExchange(&p->state, p->made ? PIC_READY : ahead && readable ? PIC_NONE : PIC_FAILED);
    held_trim(p);
}

/* The next image to load; 0 when there is nothing to do. What a draw asked for
 * goes first. s_load_pending counts it from here on. */
static uint32_t load_next(int *ahead)
{
    uint32_t id = 0;

    *ahead = 0;
    EnterCriticalSection(&s_load_cs);
    if (s_ring_tail != (uint32_t)s_ring_head)
        id = s_ring[s_ring_tail++ & (s_pack.cap - 1)];
    LeaveCriticalSection(&s_load_cs);
    while (!id && s_held_kb < s_ahead_kb && (uint32_t)s_ahead_next < s_pack.cap) {
        uint32_t i;
        InterlockedIncrement(&s_load_pending);
        i = (uint32_t)InterlockedIncrement(&s_ahead_next) - 1;
        if (i < s_pack.cap && s_pack.slot[i].path
            && InterlockedCompareExchange(&s_pic[i].state, PIC_WAITING, PIC_NONE) == PIC_NONE) {
            *ahead = 1;
            id = i + 1;
        } else {
            InterlockedDecrement(&s_load_pending);
        }
    }
    return id;
}

static DWORD WINAPI load_thread(LPVOID arg)
{
    (void)arg;
    while (!s_load_quit) {
        int ahead;
        uint32_t id = load_next(&ahead);
        if (id) {
            pic_load(id - 1, ahead);
            InterlockedDecrement(&s_load_pending);
        } else {
            WaitForSingleObject(s_load_sem, INFINITE);
        }
    }
    wic_done();
    return 0;
}

static int load_start(void)
{
    static int no_threads;
    SYSTEM_INFO si;
    uint32_t n;

    if (s_load_threads)
        return 1;
    if (no_threads || !s_pic || !s_ring)
        return 0;
    if (!s_load_sem) {
        InitializeCriticalSection(&s_load_cs);
        s_load_sem = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
    }
    GetSystemInfo(&si);
    n = si.dwNumberOfProcessors >= 4 ? LOAD_THREADS : 1;
    while (s_load_sem && s_load_threads < n) {
        HANDLE t = CreateThread(NULL, 0, load_thread, NULL, 0, NULL);
        if (!t)
            break;
        SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        s_load_thread[s_load_threads++] = t;
    }
    if (!s_load_threads) {
        no_threads = 1;
        fprintf(stderr, "  [TEXPACK] no thread to load the pack's images; they are not used\n");
        return 0;
    }
    exit_hooks();
    return 1;
}

/* The workers end after the image in hand; 0 when one is still at it after ms. */
static int load_quit(DWORD ms)
{
    if (!s_load_threads)
        return 1;
    InterlockedExchange(&s_load_quit, 1);
    ReleaseSemaphore(s_load_sem, LOAD_THREADS, NULL);
    return WaitForMultipleObjects(s_load_threads, s_load_thread, TRUE, ms) != WAIT_TIMEOUT;
}

void tex_pack_start(TexPackMake make, TexPackDrop drop, void *arg)
{
    const char *e;
    long mb = (long)AHEAD_MB;

    if (!tex_pack_load_on() || !tex_pack_stop())
        return;
    pack_scan();
    s_make = make;
    s_drop = drop;
    s_make_arg = arg;
    e = getenv("RECOMP_TEX_PACK_AHEAD");
    if (e && *e)
        mb = strtol(e, NULL, 10);
    s_ahead_kb = (LONG)(mb < 0 ? 0 : mb > 65536 ? 65536 : mb) * 1024;
    s_ahead_next = 0;
    if (s_ahead_kb && s_pack.n)
        load_start();
}

int tex_pack_stop(void)
{
    uint32_t i;

    if (!s_load_threads)
        return 1;
    if (!load_quit(10000))
        return 0;                       /* it may still use what the caller gave */
    for (i = 0; i < s_load_threads; i++)
        CloseHandle(s_load_thread[i]);
    s_load_threads = 0;
    for (i = 0; i < s_pack.cap; i++) {
        if (pic_claim(&s_pic[i]))
            pic_drop(&s_pic[i]);
        else if (s_pic[i].state == PIC_WAITING)
            s_pic[i].state = PIC_NONE;
    }
    s_ring_tail = (uint32_t)s_ring_head;
    s_load_pending = 0;
    s_load_quit = 0;
    return 1;
}

uint32_t tex_pack_find(const char *name)
{
    NameSlot *s;

    if (!tex_pack_has(name) || !(s = set_find(&s_pack, name)) || !s->path || !s_pic)
        return 0;
    return (uint32_t)(s - s_pack.slot) + 1;
}

int tex_pack_changed(void)
{
    const char *p = getenv("RECOMP_TEX_PACK");
    uint32_t i;

    read_env();
    if (!strcmp(env_dir(p) ? p : "", s_pack_dir))
        return 0;
    if (!tex_pack_stop()) {
        fprintf(stderr, "  [TEXPACK] an image is still being read: the other pack comes at the next start\n");
        return 0;
    }
    for (i = 0; i < s_pack.cap; i++)
        free(s_pack.slot[i].path);
    free(s_pack.slot);
    free(s_pic);
    free(s_ring);
    memset(&s_pack, 0, sizeof s_pack);
    s_pic = NULL;
    s_ring = NULL;
    s_ring_tail = 0;
    s_ring_head = 0;
    s_pack_scanned = 0;
    snprintf(s_pack_dir, sizeof s_pack_dir, "%s", env_dir(p) ? p : "");
    if (!s_pack_dir[0])
        fprintf(stderr, "  [TEXPACK] no pack from here on\n");
    return 1;
}

int tex_pack_state(uint32_t id)
{
    LONG st = id && id <= s_pack.cap && s_pic ? s_pic[id - 1].state : PIC_FAILED;

    return st == PIC_CLAIMED ? TEX_PACK_WAITING : (int)st;
}

int tex_pack_request(uint32_t id, uint32_t slices)
{
    int st = tex_pack_state(id);
    Pic *p = id ? &s_pic[id - 1] : NULL;

    if (st == TEX_PACK_READY && p->slices != slices) {  /* the guess was wrong */
        if (pic_claim(p))
            pic_drop(p);
        st = tex_pack_state(id);
    }
    if (st != TEX_PACK_NONE)
        return st;
    if (s_load_quit)
        return TEX_PACK_WAITING;                        /* the process is ending */
    if (!load_start())
        return TEX_PACK_FAILED;
    p->want = slices;
    if (InterlockedCompareExchange(&p->state, PIC_WAITING, PIC_NONE) == PIC_NONE) {
        InterlockedIncrement(&s_load_pending);
        s_ring[(uint32_t)s_ring_head & (s_pack.cap - 1)] = id;
        InterlockedIncrement(&s_ring_head);
        ReleaseSemaphore(s_load_sem, 1, NULL);
    }
    return TEX_PACK_WAITING;
}

void *tex_pack_take(uint32_t id, uint32_t *w, uint32_t *h)
{
    void *made;
    Pic *p;

    if (tex_pack_state(id) != TEX_PACK_READY || !pic_claim(p = &s_pic[id - 1]))
        return NULL;
    made = p->made;
    *w = p->w;
    *h = p->h;
    p->made = NULL;
    InterlockedExchangeAdd(&s_held_kb, -(LONG)p->kb);
    InterlockedExchange(&p->state, PIC_NONE);
    if (s_ahead_kb && (uint32_t)s_ahead_next < s_pack.cap)
        ReleaseSemaphore(s_load_sem, 1, NULL);          /* room for one more ahead */
    return made;
}

int tex_pack_wait(uint32_t ms)
{
    ULONGLONG end = GetTickCount64() + ms;

    if (!s_load_threads)
        return 1;
    while (s_load_pending || (s_held_kb < s_ahead_kb && (uint32_t)s_ahead_next < s_pack.cap)) {
        if (GetTickCount64() >= end)
            return 0;
        Sleep(1);
    }
    return 1;
}

/* The texels of a row of n that texel i of the next level covers, and how much of
 * each: two, or parts of three when n is odd. Returns the whole. */
static uint32_t half_taps(uint32_t n, uint32_t i, uint32_t t[3])
{
    uint32_t m = n / 2;

    if (n == 1) {
        t[0] = 1; t[1] = t[2] = 0;
        return 1;
    }
    if (!(n & 1)) {
        t[0] = t[1] = 1; t[2] = 0;
        return 2;
    }
    t[0] = m - i; t[1] = m; t[2] = i + 1;
    return n;
}

void tex_pack_half(uint32_t *dst, const uint32_t *src, uint32_t w, uint32_t h)
{
    uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1, x, y;

    if (!(w & 1) && !(h & 1)) {
        for (y = 0; y < nh; y++, dst += nw) {
            const uint32_t *a = src + (size_t)2 * y * w, *b = a + w;
            const uint32_t m = 0x00FF00FFu, r = 0x00020002u;
            for (x = 0; x < nw; x++) {
                uint32_t p = a[2 * x], q = a[2 * x + 1], s = b[2 * x], t = b[2 * x + 1];
                uint32_t lo = (p & m) + (q & m) + (s & m) + (t & m) + r;
                uint32_t hi = ((p >> 8) & m) + ((q >> 8) & m) + ((s >> 8) & m) + ((t >> 8) & m) + r;
                dst[x] = ((lo >> 2) & m) | (((hi >> 2) & m) << 8);
            }
        }
        return;
    }
    for (y = 0; y < nh; y++, dst += nw) {
        uint32_t ty[3], all_y = half_taps(h, y, ty);
        for (x = 0; x < nw; x++) {
            uint32_t tx[3], all_x = half_taps(w, x, tx), i, j, c, out = 0;
            uint64_t sum[4] = { 0 }, all = (uint64_t)all_x * all_y;
            for (j = 0; j < 3; j++)
                for (i = 0; i < 3; i++) {
                    uint64_t k = (uint64_t)tx[i] * ty[j];
                    uint32_t v;
                    if (!k)
                        continue;
                    v = src[(size_t)(2 * y + j) * w + 2 * x + i];
                    for (c = 0; c < 4; c++)
                        sum[c] += k * ((v >> (8 * c)) & 0xFF);
                }
            for (c = 0; c < 4; c++)
                out |= (uint32_t)((sum[c] + all / 2) / all) << (8 * c);
            dst[x] = out;
        }
    }
}
