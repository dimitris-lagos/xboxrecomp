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
 * upscale) maps onto the same surface. Images are read, decoded and made into
 * textures on threads of their own; the title's own texture is drawn until its
 * image is ready.
 *
 * RECOMP_TEX_PACK_AHEAD=<MB>: images loaded before a draw asks for them, as many
 * as fit in that much memory (512; 0: none, the default of a 32-bit build).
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

/* RECOMP_TEX_DUMP_DIR / RECOMP_TEX_PACK set (read once; tex_pack_changed). */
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

/* ---- the same without waiting for it ----
 *
 * Up to two threads below normal priority read an image, decode it and hand it
 * to `make`, whose result waits here until it is taken. The functions below are
 * for one thread, the one that draws; none of them waits for a worker, except
 * tex_pack_start, tex_pack_stop and tex_pack_wait. Results that nobody takes are
 * dropped, the oldest first, beyond 512 MB more than RECOMP_TEX_PACK_AHEAD;
 * besides them each thread holds the one image it works on. */

enum { TEX_PACK_NONE, TEX_PACK_WAITING, TEX_PACK_READY, TEX_PACK_FAILED };

/* On a worker: what the caller wants to get for an image (w*h BGRA texels,
 * `slices` images of the same height one under the other); NULL: not usable. */
typedef void *(*TexPackMake)(void *arg, const char *name, const uint32_t *bgra,
                             uint32_t w, uint32_t h, uint32_t slices);
/* Gives a result up that was not taken. Any thread. */
typedef void (*TexPackDrop)(void *made);

/* Lists the pack and starts loading ahead. Without it, or with make NULL, the
 * result is the texels (malloc'd). */
void tex_pack_start(TexPackMake make, TexPackDrop drop, void *arg);

/* Ends the workers and drops what was not taken; requests may follow a new
 * start. 0: a worker is stuck in a read and may still call make. */
int tex_pack_stop(void);

/* RECOMP_TEX_PACK read again: 1 when it names another pack, or none. The old one
 * is then gone with every id of it, and tex_pack_start begins the new one. 0:
 * nothing changed. */
int tex_pack_changed(void);

/* The pack's image for name, to be used below; 0 when it has none. */
uint32_t tex_pack_find(const char *name);

/* Asks for the image if that was not done; returns its state. FAILED (not
 * readable, or make refused it) stays: a file is tried once. */
int tex_pack_request(uint32_t id, uint32_t slices);

/* The state alone: one read of memory. */
int tex_pack_state(uint32_t id);

/* The result of a READY image, now the caller's, and the image's size. NULL when
 * it is not ready (it may have been dropped since). The state is NONE again:
 * a later request loads it anew. */
void *tex_pack_take(uint32_t id, uint32_t *w, uint32_t *h);

/* Waits until the workers have nothing left to do (tests); 0 after ms. */
int tex_pack_wait(uint32_t ms);

/* The next smaller mip level of a w x h image: each texel the average of those it
 * covers, every channel (alpha too) by itself. dst: max(w/2, 1) * max(h/2, 1). */
void tex_pack_half(uint32_t *dst, const uint32_t *src, uint32_t w, uint32_t h);

/* Finish the queued dumps (at exit). */
void tex_pack_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_TEX_PACK_H */
