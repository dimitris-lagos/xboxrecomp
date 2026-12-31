/*
 * One of the title's vertex programs as a shader of its own: program.vert's
 * SPIR-V with its loop over the instructions unrolled and their words as
 * constants, so that the driver compiles the program instead of having the
 * card decode it for every vertex.
 */
#ifndef NV2A_VK_UNROLL_H
#define NV2A_VK_UNROLL_H

#include <stddef.h>
#include <stdint.h>

/* `count` instructions from `ins`. Returns the shader (free() it) and its
 * words, or NULL: no memory, or `code` is not as nv2a_vk_unroll.c expects it. */
uint32_t *nv2a_vk_unroll(const uint32_t *code, size_t words, const uint32_t (*ins)[4],
                         uint32_t count, size_t *out_words);

#endif
