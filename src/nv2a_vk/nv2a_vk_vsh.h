/*
 * A title's vertex program as SPIR-V of its own, from own.vert's: its instructions one
 * after another, not interpreted. No Vulkan calls.
 */
#ifndef NV2A_VK_VSH_H
#define NV2A_VK_VSH_H

#include <stddef.h>
#include <stdint.h>

/* An attribute: its value; or its bits as 0..1, of 11:11:10 (its four bytes) or of
 * integers of 16 bits, NV2A_VK_SHORTS + how many. */
enum { NV2A_VK_VALUE, NV2A_VK_PACKED, NV2A_VK_SHORTS };

/* `program`: from its first instruction, `count` of them. `how`: what each attribute
 * comes as. `from`: own.vert's words. NULL: not made, or an
 * instruction it does not know; else free() it. */
uint32_t *nv2a_vk_vsh(const uint32_t (*program)[4], uint32_t count, const uint8_t how[16],
                      const uint32_t *from, size_t from_words, size_t *words);

#endif
