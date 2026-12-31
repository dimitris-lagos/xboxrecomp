/* A game's textures made larger ahead of playing (nv2a_vk_upscaled.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_tex.h"
#include "nv2a_vk_upscaled.h"
#include "platform/xr_settings.h"

#define NAME_LENGTH 20                  /* sixteen digits and ".xup" */

static struct {
    char folder[1024];                  /* with its separator; "" for none */
    uint64_t *ids;                      /* a table, 0 where empty */
    uint32_t room, count;               /* room: a power of two */
} c;

uint64_t nv2a_vk_upscaled_id(uint64_t hash, uint32_t color, uint32_t levels, uint32_t width,
                             uint32_t height)
{
    return hash ^ ((uint64_t)(color << 8 | levels) << 32 | width << 16 | height)
                  * 0x9E3779B97F4A7C15ull;
}

size_t nv2a_vk_upscaled_bytes(uint32_t width, uint32_t height, uint32_t levels)
{
    size_t n = 0;
    uint32_t i;

    for (i = 0; i < levels; i++)
        n += (size_t)(width >> i ? width >> i : 1) * (height >> i ? height >> i : 1) * 4;
    return n;
}

/* ---- the packed texels ---------------------------------------------------- */

enum { INDEX = 0x00, DIFF = 0x40, LUMA = 0x80, RUN = 0xC0, RGB = 0xFE, RGBA = 0xFF };

#define PLACE(p) (((p)[0] * 3u + (p)[1] * 5u + (p)[2] * 7u + (p)[3] * 11u) & 63u)

/* 0 unless it is just so many texels. `to` is only written, as mapped memory likes. */
static int unpack(const uint8_t *from, size_t bytes, uint8_t *to, size_t texels)
{
    static const uint8_t more[4] = { 0, 0, 1, 0 };
    const uint8_t *end = from + bytes;
    uint8_t seen[64][4], p[4] = { 0, 0, 0, 255 };
    size_t i = 0;

    memset(seen, 0, sizeof seen);
    while (i < texels) {
        uint32_t op, run = 1;

        if (from == end)
            return 0;
        op = *from++;
        if ((size_t)(end - from) < (op == RGBA ? 4u : op == RGB ? 3u : more[op >> 6]))
            return 0;
        if (op == RGBA || op == RGB) {
            memcpy(p, from, op == RGBA ? 4 : 3);
            from += op == RGBA ? 4 : 3;
        } else if ((op & 0xC0) == INDEX) {
            memcpy(p, seen[op], 4);
        } else if ((op & 0xC0) == DIFF) {
            p[0] = (uint8_t)(p[0] + (op >> 4 & 3) - 2);
            p[1] = (uint8_t)(p[1] + (op >> 2 & 3) - 2);
            p[2] = (uint8_t)(p[2] + (op & 3) - 2);
        } else if ((op & 0xC0) == LUMA) {
            const int g = (int)(op & 63) - 32;

            p[0] = (uint8_t)(p[0] + g - 8 + (*from >> 4));
            p[1] = (uint8_t)(p[1] + g);
            p[2] = (uint8_t)(p[2] + g - 8 + (*from & 15));
            from++;
        } else {
            run = (op & 63) + 1;
        }
        memcpy(seen[PLACE(p)], p, 4);
        if (run > texels - i)
            return 0;
        for (; run; run--, i++, to += 4)
            memcpy(to, p, 4);
    }
    return from == end;
}

/* ---- the files ----------------------------------------------------------- */

static uint32_t place(const uint64_t *ids, uint32_t room, uint64_t id)
{
    uint32_t i = (uint32_t)(id ^ id >> 32) & (room - 1);

    while (ids[i] && ids[i] != id)
        i = (i + 1) & (room - 1);
    return i;
}

int nv2a_vk_upscaled_has(uint64_t id)
{
    return id && c.count && c.ids[place(c.ids, c.room, id)] == id;
}

static void add(uint64_t id)
{
    uint32_t i;

    if (!id || nv2a_vk_upscaled_has(id))
        return;
    if (2 * (c.count + 1) > c.room) {
        uint32_t room = c.room ? 2 * c.room : 4096;
        uint64_t *ids = (uint64_t *)calloc(room, sizeof *ids);

        if (!ids)
            return;
        for (i = 0; i < c.room; i++)
            if (c.ids[i])
                ids[place(ids, room, c.ids[i])] = c.ids[i];
        free(c.ids);
        c.ids = ids;
        c.room = room;
    }
    c.ids[place(c.ids, c.room, id)] = id;
    c.count++;
}

static void listed(const char *name, void *arg)
{
    unsigned long long id;
    char tail[8];

    (void)arg;
    if (strlen(name) == NAME_LENGTH && sscanf(name, "%16llx%7s", &id, tail) == 2
        && strcmp(tail, ".xup") == 0)
        add(id);
}

void nv2a_vk_upscaled_folder(char *out, size_t n)
{
    const char *settings = getenv("RECOMP_SETTINGS");
    char e[1000];
    size_t m;

    *out = 0;
    if (xr_env_path("RECOMP_NV2A_VK_UPSCALED", e, sizeof e)) {
        m = strlen(e);
        if (strcmp(e, "0") != 0)
            snprintf(out, n, "%s%s", e, e[m - 1] == '/' || e[m - 1] == '\\' ? "" : "/");
    } else if (!settings || strcmp(settings, "0") != 0) {   /* "0": as if nothing were there */
        xr_exe_dir(e, sizeof e);
        snprintf(out, n, "%supscaled/", e);
    }
}

uint32_t nv2a_vk_upscaled_open(void)
{
    free(c.ids);
    memset(&c, 0, sizeof c);
    nv2a_vk_upscaled_folder(c.folder, sizeof c.folder);
    if (c.folder[0])
        xr_folder_list(c.folder, listed, NULL);
    return c.count;
}

void nv2a_vk_upscaled_read(Nv2aVkUpscaled *k, uint8_t *memory)
{
    const size_t bytes = nv2a_vk_upscaled_bytes(k->width, k->height, k->levels);
    char path[sizeof c.folder + 32];
    uint8_t *packed = NULL;
    Nv2aVkUpscaledHead h;
    FILE *f;

    k->ok = 0;
    snprintf(path, sizeof path, "%s%016llx.xup", c.folder, (unsigned long long)k->id);
    f = xr_fopen(path, "rb");
    if (!f)
        return;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == NV2A_VK_UPSCALED_MAGIC
        && h.width == k->width && h.height == k->height && h.levels == k->levels
        && h.bytes && h.bytes <= bytes / 4 * 5
        && (packed = (uint8_t *)malloc(h.bytes)) != NULL
        && fread(packed, 1, h.bytes, f) == h.bytes && nv2a_vk_hash(packed, h.bytes) == h.sum)
        k->ok = unpack(packed, h.bytes, memory + k->at, bytes / 4);
    fclose(f);
    free(packed);
}
