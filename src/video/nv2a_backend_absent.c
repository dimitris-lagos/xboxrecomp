/*
 * Stand-ins for the graphics back ends a build leaves out (CMakeLists.txt
 * XBOXRECOMP_NV2A_D3D9, XBOXRECOMP_NV2A_GL, XBOXRECOMP_NV2A_VK): the calls a title and the
 * framebuffer window make to every back end, so neither has to know which
 * ones there are. Asked for by name, a missing one says so in the run log;
 * nothing is registered and the executor draws as without a back end.
 */
#if defined(_WIN32)
#include "nv2a_d3d9.h"
#include "nv2a_gl.h"
#include "../nv2a_vk/host/nv2a_vk_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(XBOXRECOMP_NV2A_D3D9) || !defined(XBOXRECOMP_NV2A_GL) || !defined(XBOXRECOMP_NV2A_VK)
static int absent(const char *value, const char *option)
{
    const char *e = getenv("RECOMP_NV2A_BACKEND");
    if (e && !_stricmp(e, value))
        fprintf(stderr, "  [NV2A] RECOMP_NV2A_BACKEND=%s: this build has no such back end "
                "(%s=OFF)\n", value, option);
    return 0;
}
#endif

#if !defined(XBOXRECOMP_NV2A_D3D9)
int nv2a_d3d9_install_from_env(void) { return absent("d3d9", "XBOXRECOMP_NV2A_D3D9"); }
void nv2a_d3d9_set_window(void *hwnd) { (void)hwnd; }
int nv2a_d3d9_presenting(void) { return 0; }
#endif

#if !defined(XBOXRECOMP_NV2A_GL)
int nv2a_gl_install_from_env(void) { return absent("gl", "XBOXRECOMP_NV2A_GL"); }
void nv2a_gl_set_window(void *hwnd) { (void)hwnd; }
int nv2a_gl_presenting(void) { return 0; }
#endif

#if !defined(XBOXRECOMP_NV2A_VK)
int nv2a_vk_install_from_env(void) { return absent("vk", "XBOXRECOMP_NV2A_VK"); }
void nv2a_vk_set_window(void *hwnd) { (void)hwnd; }
int nv2a_vk_presenting(void) { return 0; }
#endif
#endif
