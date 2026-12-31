/* Which quirks a card has, and RECOMP_NV2A_VK_QUIRKS over them. */
#include <stdio.h>
#include <string.h>
#include "nv2a_vk_api.h"
#include "nv2a_vk_quirks.h"

static int s_failed;

static void check(const char *what, uint32_t vendor, uint32_t driver, const char *asked,
                  const char *names, const char *unknown)
{
    char got[256], bad[32];

    nv2a_vk_quirk_names(nv2a_vk_quirks(vendor, driver, asked, bad, sizeof bad), got, sizeof got);
    if (strcmp(got, names) || strcmp(bad, unknown)) {
        printf("%s: %s (unknown '%s'), expected %s ('%s')\n", what, got, bad, names, unknown);
        s_failed = 1;
    }
}

int main(void)
{
    const uint32_t amd = 0x1002, nvidia = 0x10DE, arm = 0x13B5, qualcomm = 0x5143;

    check("AMD", amd, VK_DRIVER_ID_AMD_PROPRIETARY, NULL, "none", "");
    check("NVIDIA", nvidia, VK_DRIVER_ID_NVIDIA_PROPRIETARY, NULL, "part-clear", "");
    check("Arm", arm, VK_DRIVER_ID_ARM_PROPRIETARY, NULL,
          "stencil-masks, depth-writers, general-shaders, tiles, cut-passes", "");
    check("Qualcomm", qualcomm, VK_DRIVER_ID_QUALCOMM_PROPRIETARY, NULL,
          "cull-at-bind, masked-alpha, general-shaders, tiles", "");
    check("Turnip", qualcomm, VK_DRIVER_ID_MESA_TURNIP, NULL, "general-shaders, tiles", "");
    check("on", amd, 0, "tiles,cull-at-bind", "cull-at-bind, tiles", "");
    check("off", nvidia, 0, "-part-clear", "none", "");
    check("the last one counts", amd, 0, "tiles,-tiles", "none", "");
    check("unknown", amd, 0, "tile,tiles", "tiles", "tile");
    check("empty", amd, 0, "", "none", "");
    if (!s_failed)
        printf("quirks: ok\n");
    return s_failed;
}
