/*
 * Texture dumps and replacement packs (see tex_pack.h).
 *
 * Images are read and written through the Windows Imaging Component, which
 * ships with Windows: PNG for dumps; PNG, DDS, JPEG, BMP or TIFF in a pack.
 * Dumps are encoded on a thread of their own, so a track load that brings in
 * hundreds of textures does not stall the GPU thread for each PNG; the GPU
 * thread waits only when more than DUMP_QUEUE_BYTES are still queued.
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
static IWICImagingFactory *wic_factory(void)
{
    static __declspec(thread) IWICImagingFactory *f;
    static __declspec(thread) int tried;
    HRESULT hr;

    if (f || tried)
        return f;
    tried = 1;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)hr;                  /* S_FALSE or RPC_E_CHANGED_MODE: COM is already up */
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&f)))
        f = NULL;
    if (!f)
        fprintf(stderr, "  [TEXPACK] the Windows Imaging Component is not available\n");
    return f;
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

static void flush_on_exit(const char *why)
{
    (void)why;
    tex_pack_flush();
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
        /* Queued images are written before the process ends: through
         * exit(), and through a window's ExitProcess, which skips atexit. */
        atexit(tex_pack_flush);
        recomp_exit_hook_add(flush_on_exit);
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

static NameSet s_pack;
static int s_pack_scanned;

int tex_pack_has(const char *name)
{
    if (!tex_pack_load_on())
        return 0;
    if (!s_pack_scanned) {
        uint32_t dups = 0;
        s_pack_scanned = 1;
        scan_dir(&s_pack, s_pack_dir, 0, &dups);
        fprintf(stderr, "  [TEXPACK] pack %s: %u replacement images%s\n", s_pack_dir, s_pack.n,
                dups ? " (some textures have more than one; the first found is used)" : "");
    }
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
