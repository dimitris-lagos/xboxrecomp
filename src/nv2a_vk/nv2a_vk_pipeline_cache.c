/* The pipeline cache's file (nv2a_vk_pipeline_cache.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_vk_pipeline_cache.h"
#include "platform/xr_settings.h"   /* paths in UTF-8: a folder's name may have any character */

#define MAGIC 0x4332564Eu               /* NV2C */
#define MOST  (512u << 20)

/* Before the data: a driver checks whose it is, not whether it is whole. */
typedef struct { uint32_t magic, bytes; uint64_t sum; } Head;

static uint64_t sum_of(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i;

    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

const char *nv2a_vk_pipeline_cache_path(void)
{
    static char path[1024];
    static int known;
    const char *s = getenv("RECOMP_SETTINGS");
    char e[1024];

    if (known)
        return path;
    known = 1;
    if (xr_env_path("RECOMP_NV2A_VK_PIPELINE_CACHE", e, sizeof e))
        snprintf(path, sizeof path, "%s", strcmp(e, "0") ? e : "");
    else if (!s || strcmp(s, "0")) {    /* a run that keeps nothing */
        xr_exe_dir(path, sizeof path - sizeof "nv2a.cache");
        strcat(path, "nv2a.cache");
    }
    return path;
}

void *nv2a_vk_pipeline_cache_read(const char *path, const Nv2aVkPipelineCacheOf *of, size_t *bytes)
{
    FILE *f = *path ? xr_fopen(path, "rb") : NULL;
    uint8_t *data = NULL;
    uint32_t first[4];                  /* VkPipelineCacheHeaderVersionOne */
    Head h;

    *bytes = 0;
    if (!f)
        return NULL;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == MAGIC && h.bytes >= 32 && h.bytes <= MOST
        && (data = (uint8_t *)malloc(h.bytes)) != NULL) {
        if (fread(data, 1, h.bytes, f) == h.bytes && sum_of(data, h.bytes) == h.sum) {
            memcpy(first, data, sizeof first);
            if (first[0] == 32 && first[1] == 1 && first[2] == of->vendor
                && first[3] == of->device && memcmp(data + 16, of->uuid, 16) == 0)
                *bytes = h.bytes;
        }
    }
    fclose(f);
    if (!*bytes) {
        free(data);
        data = NULL;
    }
    return data;
}

int nv2a_vk_pipeline_cache_write(const char *path, const void *data, size_t bytes)
{
    char tmp[1032];
    Head h = { MAGIC, (uint32_t)bytes, 0 };
    FILE *f;
    int ok;

    if (!*path || bytes < 32 || bytes > MOST)
        return 0;
    h.sum = sum_of((const uint8_t *)data, bytes);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    f = xr_fopen(tmp, "wb");
    if (!f)
        return 0;
    ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(data, 1, bytes, f) == bytes;
    ok = fclose(f) == 0 && ok;
    ok = ok && xr_replace(tmp, path);
    if (!ok)
        xr_remove(tmp);
    return ok;
}
