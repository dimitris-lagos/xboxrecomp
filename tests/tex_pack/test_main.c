/*
 * tex_pack: texture names stay what packs were made with, and a pack folder
 * is matched by name (subfolders, an upscaler's suffix, any letter case).
 *
 * The hash is part of every pack's file names, so its value for fixed bytes
 * is pinned here: a change to it would orphan every pack ever made.
 *
 * The images loaded on the pack's own threads: asked for, ready, taken, not
 * readable, many at once, ahead of a request, dropped when nobody takes them,
 * and the process ending in the middle of it.
 */
#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tex_pack.h"
#include "recomp_exit_hook.h"

static int s_fail;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail++; } } while (0)

static void touch(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f) fclose(f);
}

/* ---- the pack's own threads ----------------------------------------------- */

#define MANY 64                         /* small images of one colour each */
#define BIG 1024                        /* the side of the large ones: 5.3 MB with their levels */
#define BIGS 4

static uint32_t colour(uint32_t i) { return 0xFF000000u | (i * 0x030507u + 0x102030u); }

/* A 32-bit BMP, which is read by its content whatever the file is called. */
static void image_write(const char *path, uint32_t w, uint32_t h, uint32_t argb)
{
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    uint32_t *row = (uint32_t *)malloc(w * 4), i;
    FILE *f = fopen(path, "wb");

    CHECK(f && row);
    if (f && row) {
        memset(&fh, 0, sizeof fh);
        memset(&ih, 0, sizeof ih);
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof fh + sizeof ih;
        fh.bfSize = fh.bfOffBits + w * h * 4;
        ih.biSize = sizeof ih;
        ih.biWidth = (LONG)w;
        ih.biHeight = -(LONG)h;                          /* top row first */
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&ih, sizeof ih, 1, f);
        for (i = 0; i < w; i++)
            row[i] = argb;
        for (i = 0; i < h; i++)
            fwrite(row, 4, w, f);
    }
    if (f) fclose(f);
    free(row);
}

/* i < MANY: small; then the large ones; then one that is no image, and a volume
 * of three slices. */
#define BAD (MANY + BIGS)
#define VOLUME (BAD + 1)
#define IMAGES (VOLUME + 1)
static void image_name(char *name, uint32_t i)
{
    if (i == VOLUME)
        tex_pack_name(name, 48, 8, 4, 0x06, i + 1);
    else
        tex_pack_name(name, 48, 8, 8, 0x06, i + 1);
}

static uint32_t id_of(uint32_t i)
{
    char name[48];
    image_name(name, i);
    return tex_pack_find(name);
}

static void images(const char *dir, int make)
{
    char name[48], path[MAX_PATH];
    uint32_t i;

    for (i = 0; i < IMAGES; i++) {
        image_name(name, i);
        snprintf(path, sizeof path, "%s\\%s.png", dir, name);
        if (!make)
            DeleteFileA(path);
        else if (i == BAD)
            touch(path);
        else if (i == VOLUME)
            image_write(path, 16, 24, colour(i));
        else
            image_write(path, i < MANY ? 16 : BIG, i < MANY ? 16 : BIG, colour(i));
    }
}

/* What the pack makes of an image here: its first texel and what it was told. */
typedef struct { uint32_t texel, w, h, slices; } Made;
static volatile LONG s_made, s_dropped;
static int s_refuse;                    /* no images of three slices */
static DWORD s_main_thread;

static void *make(void *arg, const char *name, const uint32_t *bgra, uint32_t w, uint32_t h,
                  uint32_t slices)
{
    Made *m = slices == 3 && s_refuse ? NULL : (Made *)malloc(sizeof *m);

    if (m) {
        m->texel = bgra[(size_t)w * h - 1];
        m->w = w; m->h = h; m->slices = slices;
        InterlockedIncrement(&s_made);
    }
    if (GetCurrentThreadId() == s_main_thread || arg != (void *)&s_made || !name[0])
        InterlockedExchangeAdd(&s_made, 1000);           /* seen by the counts */
    return m;
}

static void drop(void *made)
{
    InterlockedIncrement(&s_dropped);
    free(made);
}

static void counts(LONG made, LONG dropped)
{
    if (s_made != made || s_dropped != dropped)
        printf("  made %ld (want %ld), dropped %ld (want %ld)\n", s_made, made, s_dropped, dropped);
    CHECK(s_made == made && s_dropped == dropped);
    s_made = s_dropped = 0;
}

static void test_requests(void)
{
    uint32_t i, w, h, bad = id_of(BAD);
    int taken = 0;
    Made *m;

    _putenv("RECOMP_TEX_PACK_AHEAD=0");
    tex_pack_start(make, drop, (void *)&s_made);
    CHECK(tex_pack_find("8x8-06-00000000000fffff") == 0);
    CHECK(tex_pack_state(0) == TEX_PACK_FAILED && tex_pack_request(0, 1) == TEX_PACK_FAILED);
    CHECK(tex_pack_take(0, &w, &h) == NULL);

    /* One, step by step. */
    CHECK(tex_pack_state(id_of(0)) == TEX_PACK_NONE && !tex_pack_take(id_of(0), &w, &h));
    CHECK(tex_pack_request(id_of(0), 1) == TEX_PACK_WAITING);
    CHECK(tex_pack_wait(10000));
    CHECK(tex_pack_state(id_of(0)) == TEX_PACK_READY && tex_pack_request(id_of(0), 1) == TEX_PACK_READY);
    m = (Made *)tex_pack_take(id_of(0), &w, &h);
    CHECK(m && m->texel == colour(0) && m->slices == 1 && w == 16 && h == 16);
    free(m);
    CHECK(tex_pack_state(id_of(0)) == TEX_PACK_NONE && !tex_pack_take(id_of(0), &w, &h));
    counts(1, 0);

    /* All at once, some asked for twice, taken as they come. */
    for (i = 0; i < MANY; i++) {
        CHECK(tex_pack_request(id_of(i), 1) != TEX_PACK_FAILED);
        tex_pack_request(id_of(i / 2), 1);
    }
    for (i = 0; taken < MANY && i < 100000; i++) {
        if (tex_pack_state(id_of(i % MANY)) == TEX_PACK_READY) {
            m = (Made *)tex_pack_take(id_of(i % MANY), &w, &h);
            CHECK(m && m->texel == colour(i % MANY));
            taken += m != NULL;
            free(m);
        }
        if (i % MANY == 0)
            Sleep(1);
    }
    CHECK(taken == MANY);
    counts(MANY, 0);

    /* Not an image: tried once, even when the file is good later. */
    CHECK(tex_pack_request(bad, 1) == TEX_PACK_WAITING);
    CHECK(tex_pack_wait(10000));
    CHECK(tex_pack_state(bad) == TEX_PACK_FAILED && tex_pack_request(bad, 1) == TEX_PACK_FAILED);
    CHECK(!tex_pack_take(bad, &w, &h));

    /* Large ones that nobody takes: at most 8 MB are kept, and one that was
     * dropped can be asked for again. */
    for (i = 0; i < BIGS; i++)
        tex_pack_request(id_of(MANY + i), 1);
    CHECK(tex_pack_wait(30000));
    for (i = 0, taken = 0; i < BIGS; i++)
        taken += tex_pack_state(id_of(MANY + i)) == TEX_PACK_READY;
    CHECK(taken == 1);
    for (i = 0; tex_pack_state(id_of(MANY + i)) == TEX_PACK_READY; i++)
        ;
    CHECK(tex_pack_request(id_of(MANY + i), 1) == TEX_PACK_WAITING && tex_pack_wait(30000));
    CHECK(tex_pack_state(id_of(MANY + i)) == TEX_PACK_READY);

    /* Stopped with work in hand, and started again. */
    for (i = 0; i < MANY; i++)
        tex_pack_request(id_of(i), 1);
    CHECK(tex_pack_stop());
    for (i = 0; i < MANY; i++)
        CHECK(tex_pack_state(id_of(i)) == TEX_PACK_NONE);
    CHECK(s_made == s_dropped);
    s_made = s_dropped = 0;
    tex_pack_start(NULL, NULL, NULL);                    /* the texels themselves */
    CHECK(tex_pack_request(id_of(3), 1) == TEX_PACK_WAITING && tex_pack_wait(10000));
    {
        uint32_t *px = (uint32_t *)tex_pack_take(id_of(3), &w, &h);
        CHECK(px && w == 16 && h == 16 && px[255] == colour(3));
        free(px);
    }
    CHECK(tex_pack_stop());
}

/* Before a draw asks: 4 MB of images, and no more than each thread one beyond. */
static void test_ahead(void)
{
    uint32_t i, w, h, id = id_of(VOLUME);
    LONG first;
    Made *m;

    _putenv("RECOMP_TEX_PACK_AHEAD=4");
    s_made = s_dropped = 0;
    tex_pack_start(make, drop, (void *)&s_made);
    CHECK(tex_pack_wait(30000));
    first = s_made;
    CHECK(first >= 1);
    for (i = MANY, w = 0; i < BAD; i++)
        w += tex_pack_state(id_of(i)) == TEX_PACK_READY;
    CHECK(w >= 1 && w <= 2);                             /* not all four */
    /* Taking them makes room, until every image has had its turn. */
    for (i = 0; i < 1000; i++) {
        uint32_t k, left = 0;
        for (k = 0; k < BAD; k++)
            if (tex_pack_state(id_of(k)) == TEX_PACK_READY) {
                m = (Made *)tex_pack_take(id_of(k), &w, &h);
                CHECK(m && m->texel == colour(k) && m->slices == 1);
                free(m);
                left = 1;
            }
        CHECK(tex_pack_wait(30000));
        if (!left)
            break;
    }
    counts(VOLUME, 0);                                   /* all but the unreadable one */
    /* Three slices, as its size says; asked for with six, it is made again. */
    CHECK(tex_pack_request(id, 3) == TEX_PACK_READY);
    CHECK(tex_pack_request(id, 6) == TEX_PACK_WAITING && tex_pack_wait(10000));
    CHECK(tex_pack_request(id, 6) == TEX_PACK_READY);
    m = (Made *)tex_pack_take(id, &w, &h);
    CHECK(m && m->slices == 6 && w == 16 && h == 24);
    free(m);
    counts(1, 1);
    CHECK(tex_pack_stop());

    /* Refused with the slices it was guessed to have, not with the right ones;
     * refused when asked for, it stays so. */
    s_refuse = 1;
    _putenv("RECOMP_TEX_PACK_AHEAD=100");
    tex_pack_start(make, drop, (void *)&s_made);
    CHECK(tex_pack_wait(30000) && tex_pack_state(id) == TEX_PACK_NONE);
    CHECK(tex_pack_request(id, 6) == TEX_PACK_WAITING && tex_pack_wait(10000));
    CHECK(tex_pack_state(id) == TEX_PACK_READY);
    free(tex_pack_take(id, &w, &h));
    CHECK(tex_pack_request(id, 3) == TEX_PACK_WAITING && tex_pack_wait(10000));
    CHECK(tex_pack_state(id) == TEX_PACK_FAILED);
    CHECK(tex_pack_stop());
}

static void test_half(void)
{
    static const uint32_t four[4] = { 0xFF000001u, 0x00FF0002u, 0x000000FFu, 0x000100FFu };
    static const uint32_t three[3] = { 0xFF0000FFu, 0xFF000000u, 0xFF000000u };
    uint32_t five[15], out[4] = { 0 }, i;

    tex_pack_half(out, four, 2, 2);                      /* each channel by itself */
    CHECK(out[0] == 0x40400080u);
    tex_pack_half(out, three, 3, 1);                     /* a third each */
    CHECK(out[0] == 0xFF000055u);
    tex_pack_half(out, four, 1, 2);
    CHECK(out[0] == 0x80800002u);
    for (i = 0; i < 15; i++)
        five[i] = 0x12345678u;
    out[2] = 0;
    tex_pack_half(out, five, 5, 3);
    CHECK(out[0] == 0x12345678u && out[1] == 0x12345678u && out[2] == 0);
}

/* The process ends while images are being loaded: 0 through main's return, 1
 * through a window's ExitProcess, 2 without its hooks. */
static int leave(int how)
{
    uint32_t i;

    tex_pack_start(make, drop, (void *)&s_made);
    for (i = 0; i < IMAGES; i++)
        tex_pack_request(id_of(IMAGES - 1 - i), 1);
    Sleep(how * 2);
    if (how == 1)
        recomp_exit_hook_run("test");
    if (how)
        ExitProcess(40 + how);
    return 40;
}

static void test_exit(const char *self)
{
    int how, k;

    for (how = 0; how < 3; how++)
        for (k = 0; k < 5; k++) {
            char arg[8], quoted[MAX_PATH + 2];
            ULONGLONG t0 = GetTickCount64();
            intptr_t code;
            snprintf(arg, sizeof arg, "%d", how);
            snprintf(quoted, sizeof quoted, "\"%s\"", self);
            code = _spawnl(_P_WAIT, self, quoted, "leave", arg, NULL);
            CHECK(code == 40 + how);
            CHECK(GetTickCount64() - t0 < 5000);
        }
}

int main(int argc, char **argv)
{
    uint8_t data[1000], pal[1024];
    char name[64], dir[MAX_PATH], sub[MAX_PATH], path[MAX_PATH];
    uint64_t h1, h2;
    int i;

    s_main_thread = GetCurrentThreadId();
    if (argc > 2 && !strcmp(argv[1], "leave"))
        return leave(atoi(argv[2]));

    for (i = 0; i < (int)sizeof data; i++)
        data[i] = (uint8_t)(i * 7 + 3);
    for (i = 0; i < (int)sizeof pal; i++)
        pal[i] = (uint8_t)(255 - i);

    /* Pinned values (the names packs carry). */
    h1 = tex_pack_hash(data, sizeof data, NULL, 0);
    h2 = tex_pack_hash(data, sizeof data, pal, sizeof pal);
    tex_pack_name(name, sizeof name, 512, 256, 0x0F, h1);
    printf("%s\n", name);
    CHECK(h1 == 0x00da1701d3b8553eull || (printf("  h1 = %016llx\n", (unsigned long long)h1), 0));
    CHECK(h2 != h1);                                /* the palette counts */
    CHECK(tex_pack_hash(data, sizeof data - 1, NULL, 0) != h1);   /* so does the length */
    data[500] ^= 1;
    CHECK(tex_pack_hash(data, sizeof data, NULL, 0) != h1);       /* and every byte */
    data[500] ^= 1;
    CHECK(tex_pack_hash(data, sizeof data, NULL, 0) == h1);

    /* A pack folder: one image in a subfolder, with a suffix and other case. */
    GetTempPathA(sizeof dir, dir);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "tex_pack_test_%lu", GetCurrentProcessId());
    CreateDirectoryA(dir, NULL);
    snprintf(sub, sizeof sub, "%s\\cars", dir);
    CreateDirectoryA(sub, NULL);
    tex_pack_name(name, sizeof name, 1024, 1024, 0x0F, 0x0123456789ABCDEFull);
    snprintf(path, sizeof path, "%s\\1024x1024-0f-0123456789ABCDEF_out.png", sub);
    touch(path);
    snprintf(path, sizeof path, "%s\\not-a-texture.png", dir);
    touch(path);
    images(dir, 1);
    SetEnvironmentVariableA("RECOMP_TEX_PACK", dir);
    _putenv_s("RECOMP_TEX_PACK", dir);

    CHECK(tex_pack_load_on());
    CHECK(tex_pack_has(name));
    tex_pack_name(name, sizeof name, 1024, 1024, 0x0F, 0x0123456789ABCDEEull);
    CHECK(!tex_pack_has(name));
    tex_pack_name(name, sizeof name, 512, 1024, 0x0F, 0x0123456789ABCDEFull);
    CHECK(!tex_pack_has(name));

    test_half();
    test_requests();
    test_ahead();
    {
        char self[MAX_PATH];
        GetModuleFileNameA(NULL, self, sizeof self);
        test_exit(self);
    }

    images(dir, 0);
    snprintf(path, sizeof path, "%s\\1024x1024-0f-0123456789ABCDEF_out.png", sub);
    DeleteFileA(path);
    snprintf(path, sizeof path, "%s\\not-a-texture.png", dir);
    DeleteFileA(path);
    RemoveDirectoryA(sub);
    RemoveDirectoryA(dir);

    printf(s_fail ? "tex_pack: %d failure(s)\n" : "tex_pack: ok\n", s_fail);
    return s_fail ? 1 : 0;
}
