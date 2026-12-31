/*
 * A shader for one state, from the shader for any state: main() is run through once with
 * the state's words known. What they decide is done here, and only what is left is written
 * out: no calls, no loops, no variables. Some drivers (Arm's) take most of a second to do
 * the same from specialisation constants. No Vulkan calls.
 */
#ifndef NV2A_VK_SHRINK_H
#define NV2A_VK_SHRINK_H

#include <stddef.h>
#include <stdint.h>

/* `constants[i]` is the constant with SpecId i, of `count`. NULL: the shader has something
 * this does not know, and is to be used as it is; else free() it. */
uint32_t *nv2a_vk_shrink(const uint32_t *from, size_t from_words, const uint32_t *constants,
                         uint32_t count, size_t *words);

#endif
