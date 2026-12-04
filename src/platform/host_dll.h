/*
 * host_dll.h -- is an optional system DLL present on this Windows host?
 *
 * Some runtime parts use DLLs that older Windows versions lack (Direct3D 11,
 * Direct2D, DirectWrite, D3DCompiler, Media Foundation, WIC). A build for such
 * hosts links them with /DELAYLOAD; a call into a delay-loaded DLL that does
 * not exist raises an exception, so each optional feature asks here first
 * and turns itself off instead. Once loaded, the DLL stays loaded and the
 * delay-load helper finds it.
 */
#ifndef HOST_DLL_H
#define HOST_DLL_H

#ifdef _WIN32
#include <windows.h>

static __inline int host_dll_present(const char *name)
{
    return GetModuleHandleA(name) != NULL || LoadLibraryA(name) != NULL;
}
#else
static inline int host_dll_present(const char *name)
{
    (void)name;
    return 0;
}
#endif

#endif /* HOST_DLL_H */
