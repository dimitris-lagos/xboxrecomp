/*
 * A game's textures made larger ahead of playing: a file for each in the folder
 * `upscaled` beside the executable (RECOMP_NV2A_VK_UPSCALED=<folder>, or 0 for none; none
 * either with RECOMP_SETTINGS=0 when that is not set). Only read here:
 * tools/texture_upscale makes them. They are the title's own pictures: never to be passed
 * on.
 */
#ifndef NV2A_VK_UPSCALED_H
#define NV2A_VK_UPSCALED_H

#include <stddef.h>
#include <stdint.h>

/* A file, <id, 16 hex digits>.xup: this, then the packed levels. The first is twice as wide
 * and high as the title's, the rest are the title's own: RGBA, no padding, the largest
 * first, packed as QOI's chunks (qoiformat.org) over the texels of them all. Little endian.
 * Anything that changes what a file means, or its name, takes another magic, and everyone
 * has to make theirs again. */
#define NV2A_VK_UPSCALED_MAGIC 0x31545558u      /* XUT1 */
typedef struct {
    uint32_t magic, width, height, levels;      /* the larger one's, all its levels */
    uint64_t maker;                     /* what made it, for the tool; not looked at here */
    uint64_t sum;                       /* nv2a_vk_hash of the packed bytes */
    uint32_t bytes, zero;               /* how many those are */
} Nv2aVkUpscaledHead;

typedef struct {
    uint64_t id;
    uint32_t width, height, levels;
    size_t at;                          /* where its texels are, the largest level first */
    int ok;
} Nv2aVkUpscaled;

/* A texture's name: nv2a_vk_hash of all its levels as the title has them (with a palette,
 * ^ 3 times that of its 1024 bytes), its NV097_SET_TEXTURE_FORMAT_COLOR, how many levels,
 * and its size. */
uint64_t nv2a_vk_upscaled_id(uint64_t hash, uint32_t color, uint32_t levels, uint32_t width,
                             uint32_t height);

/* Of all the levels, four bytes a texel. */
size_t nv2a_vk_upscaled_bytes(uint32_t width, uint32_t height, uint32_t levels);

/* The folder, with its separator, there or not; "": none. */
void nv2a_vk_upscaled_folder(char *out, size_t n);

/* Looks up afresh which files there are, and how many. Not while another thread reads. */
uint32_t nv2a_vk_upscaled_open(void);

/* Whether there was one, which may yet be no good. */
int nv2a_vk_upscaled_has(uint64_t id);

/* Its texels to memory + k->at; k->ok: they are there, all of them. Any thread. */
void nv2a_vk_upscaled_read(Nv2aVkUpscaled *k, uint8_t *memory);

#endif
