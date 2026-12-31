/* Which cards have which quirks (nv2a_vk_quirks.h). Only what was seen on a card, but for
 * PART_CLEAR. A driver found without its fault: give the row the versions that have it. */
#include "nv2a_vk_quirks.h"

#include <stdio.h>
#include <string.h>
#include "nv2a_vk_api.h"

#define ARM      0x13B5u
#define NVIDIA   0x10DEu
#define QUALCOMM 0x5143u
#define ANY      0u             /* the card's own trait, or not known to be one driver's */

static const struct { uint32_t quirk; const char *name; } s_names[] = {
    /* The cull mode set before a pipeline is bound, or before the depth bias is turned on or
     * off, is sometimes lost there: faces the title culls flicker. It is set again after. */
    { QUIRK_CULL_AT_BIND, "cull-at-bind" },
    /* A change of the stencil's masks or reference is taken only with its operation, which
     * is set each time, before them. */
    { QUIRK_STENCIL_MASKS, "stencil-masks" },
    /* The card hangs on draws whose shader writes the depth and draws whose does not in one
     * pass. They get a pass each. */
    { QUIRK_DEPTH_WRITERS, "depth-writers" },
    /* The card may lock up when a part of a multisampled image is cleared (Dolphin's
     * BUG_BROKEN_MSAA_CLEAR). That is drawn. */
    { QUIRK_PART_CLEAR, "part-clear" },
    /* With no colour written the alpha test sees a wrong alpha: whole blocks of 16x16 pixels
     * go missing (the traffic in OutRun 2's shadow map). Such a draw writes all channels,
     * blended to what is there. */
    { QUIRK_MASKED_ALPHA, "masked-alpha" },
    /* The general shaders are far too slow to compile (over nine minutes on a Mali-G68) or to
     * draw with (a frame on an Adreno 740: 100 ms, about 10 without). Each pipeline is
     * compiled for its state before its first draw, each vertex program as its own shader. */
    { QUIRK_GENERAL_SHADERS, "general-shaders" },
    /* It draws in tiles: passes are dear (RECOMP_NV2A_VK_TILES). */
    { QUIRK_TILES, "tiles" },
    /* A pass cut in two by a submit is drawn from memory again: submits come between
     * passes. It gained nothing on an Adreno 740. */
    { QUIRK_CUT_PASSES, "cut-passes" },
};
#define NAMES (sizeof s_names / sizeof s_names[0])

static const struct { uint32_t vendor, driver, quirks; } s_cards[] = {
    /* Mali-G68, r38p1. */
    { ARM, VK_DRIVER_ID_ARM_PROPRIETARY, QUIRK_STENCIL_MASKS | QUIRK_DEPTH_WRITERS },
    { ARM, ANY, QUIRK_GENERAL_SHADERS | QUIRK_TILES | QUIRK_CUT_PASSES },
    /* Adreno 740, driver 676.53. */
    { QUALCOMM, VK_DRIVER_ID_QUALCOMM_PROPRIETARY, QUIRK_CULL_AT_BIND | QUIRK_MASKED_ALPHA },
    { QUALCOMM, ANY, QUIRK_GENERAL_SHADERS | QUIRK_TILES },
    { NVIDIA, ANY, QUIRK_PART_CLEAR },
};

uint32_t nv2a_vk_quirks(uint32_t vendor, uint32_t driver, const char *asked,
                        char *unknown, size_t size)
{
    uint32_t quirks = 0;
    size_t i, len;

    snprintf(unknown, size, "%s", "");
    for (i = 0; i < sizeof s_cards / sizeof s_cards[0]; i++)
        if (s_cards[i].vendor == vendor
            && (s_cards[i].driver == ANY || s_cards[i].driver == driver))
            quirks |= s_cards[i].quirks;
    for (; asked && *asked; asked += len + (asked[len] == ',')) {
        int off = *asked == '-';

        asked += off;
        len = strcspn(asked, ",");
        for (i = 0; i < NAMES; i++)
            if (strlen(s_names[i].name) == len && !memcmp(s_names[i].name, asked, len))
                break;
        if (i == NAMES)
            snprintf(unknown, size, "%.*s", (int)len, asked);
        else if (off)
            quirks &= ~s_names[i].quirk;
        else
            quirks |= s_names[i].quirk;
    }
    return quirks;
}

const char *nv2a_vk_quirk_names(uint32_t quirks, char *out, size_t size)
{
    size_t i, at = 0;

    snprintf(out, size, "none");
    for (i = 0; i < NAMES && at < size; i++)
        if (quirks & s_names[i].quirk)
            at += (size_t)snprintf(out + at, size - at, "%s%s", at ? ", " : "", s_names[i].name);
    return out;
}
