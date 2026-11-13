/*
 * tex_pack: texture names stay what packs were made with, and a pack folder
 * is matched by name (subfolders, an upscaler's suffix, any letter case).
 *
 * The hash is part of every pack's file names, so its value for fixed bytes
 * is pinned here: a change to it would orphan every pack ever made.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tex_pack.h"

static int s_fail;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail++; } } while (0)

static void touch(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f) fclose(f);
}

int main(void)
{
    uint8_t data[1000], pal[1024];
    char name[64], dir[MAX_PATH], sub[MAX_PATH], path[MAX_PATH];
    uint64_t h1, h2;
    int i;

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
    SetEnvironmentVariableA("RECOMP_TEX_PACK", dir);
    _putenv_s("RECOMP_TEX_PACK", dir);

    CHECK(tex_pack_load_on());
    CHECK(tex_pack_has(name));
    tex_pack_name(name, sizeof name, 1024, 1024, 0x0F, 0x0123456789ABCDEEull);
    CHECK(!tex_pack_has(name));
    tex_pack_name(name, sizeof name, 512, 1024, 0x0F, 0x0123456789ABCDEFull);
    CHECK(!tex_pack_has(name));

    snprintf(path, sizeof path, "%s\\1024x1024-0f-0123456789ABCDEF_out.png", sub);
    DeleteFileA(path);
    snprintf(path, sizeof path, "%s\\not-a-texture.png", dir);
    DeleteFileA(path);
    RemoveDirectoryA(sub);
    RemoveDirectoryA(dir);

    printf(s_fail ? "tex_pack: %d failure(s)\n" : "tex_pack: ok\n", s_fail);
    return s_fail ? 1 : 0;
}
