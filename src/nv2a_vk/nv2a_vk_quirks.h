/*
 * What some cards' drivers get wrong or are slow at, one name each. The renderer asks for
 * the name, never for the maker: which card has which, and why, is the table in
 * nv2a_vk_quirks.c and nowhere else. RECOMP_NV2A_VK_QUIRKS turns them on and off, so the
 * code for one card can be run on another.
 */
#ifndef NV2A_VK_QUIRKS_H
#define NV2A_VK_QUIRKS_H

#include <stddef.h>
#include <stdint.h>

/* Faults. */
#define QUIRK_CULL_AT_BIND      (1u << 0)
#define QUIRK_STENCIL_MASKS     (1u << 1)
#define QUIRK_DEPTH_WRITERS     (1u << 2)
#define QUIRK_PART_CLEAR        (1u << 3)
#define QUIRK_MASKED_ALPHA      (1u << 7)
/* What is slow. */
#define QUIRK_GENERAL_SHADERS   (1u << 4)
#define QUIRK_TILES             (1u << 5)
#define QUIRK_CUT_PASSES        (1u << 6)

/* Those of a card, by its vendorID and VkDriverId, then as `asked` changes them:
 * RECOMP_NV2A_VK_QUIRKS, names with commas between, `-name` for off, or NULL. A name not
 * known is copied to `unknown` (the last one; "" if none). */
uint32_t nv2a_vk_quirks(uint32_t vendor, uint32_t driver, const char *asked,
                        char *unknown, size_t size);

/* The names of `quirks`, with commas between, or "none". */
const char *nv2a_vk_quirk_names(uint32_t quirks, char *out, size_t size);

#endif
