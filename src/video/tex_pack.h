/*
 * Texture dumps and replacement packs for the GPU back end.
 *
 * A texture is named by its size, its NV097 colour format and a 64-bit hash of
 * its level 0 as stored in guest memory (and the palette of an 8-bit indexed
 * texture, the only format that reads one):
 * "512x512-0C-0123456789abcdef". The name does not depend on where
 * the title put the texture, so a texture streamed in again at another address
 * keeps it.
 *
 * RECOMP_TEX_DUMP_DIR=<dir>: each texture the GPU back end uploads is written
 * once as <dir>/<name>.png (level 0, 32-bit BGRA with alpha), and a line is
 * added to <dir>/dump.csv: milliseconds since start, name, width, height,
 * format, guest address, flip. Names already in <dir> are not written again.
 *
 * RECOMP_TEX_PACK=<dir>: a texture whose name matches <dir>/<name>.png is
 * replaced by that image, at the image's own size, with a full mip chain made
 * from it. Sampling uses normalised coordinates, so a larger image (an
 * upscale) maps onto the same surface.
 *
 * Both off unless set ("0" and "off" count as not set); the hash is computed
 * only then. Windows (WIC).
 */
#ifndef XBOXRECOMP_TEX_PACK_H
#define XBOXRECOMP_TEX_PACK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RECOMP_TEX_DUMP_DIR / RECOMP_TEX_PACK set (read once). */
int tex_pack_dump_on(void);
int tex_pack_load_on(void);

/* The 64-bit hash of a texture's bytes (and palette; pal may be NULL). The
 * value is part of every pack's file names: it must never change. */
uint64_t tex_pack_hash(const uint8_t *data, size_t n, const uint8_t *pal, size_t pal_n);

/* "<w>x<h>-<format, two hex digits>-<hash, 16 hex digits>" into buf (>= 48 bytes). */
void tex_pack_name(char *buf, size_t n, uint32_t w, uint32_t h, uint32_t format, uint64_t hash);

/* 1 when name was written this run or is already in the dump folder. */
int tex_pack_dumped(const char *name);

/* Queue level 0 (w*h BGRA texels, 0xAARRGGBB words) to be written as
 * <name>.png by a background thread; the pixels are copied. guest_va and flip
 * go into dump.csv. Drops the texture (and says so once) when the queue is full. */
void tex_pack_dump(const char *name, const uint32_t *bgra, uint32_t w, uint32_t h,
                   uint32_t format, uint32_t guest_va, uint32_t flip);

/* With RECOMP_TEX_DUMP_RAW=1 as well: the bytes the name was made from, as
 * <name>.bin beside the PNG (diagnosis: what changes between runs). */
void tex_pack_dump_bytes(const char *name, const void *data, size_t n);

/* 1 when the pack has an image for name (the folder is listed once). */
int tex_pack_has(const char *name);

/* The pack's image for name as BGRA texels (malloc'd; the caller frees), its
 * size in *w, *h; NULL when there is none or it cannot be read. */
uint32_t *tex_pack_load(const char *name, uint32_t *w, uint32_t *h);

/* Finish the queued writes (at exit). */
void tex_pack_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_TEX_PACK_H */
