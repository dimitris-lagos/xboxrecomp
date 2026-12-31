/* The Mods tab's list (nv2a_vk_mods.h). */
#include "nv2a_vk_mods.h"

#include <stdio.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/win32_compat.h"
#endif

#define MODS_MAX 32

static NV2aVkMod s_mods[MODS_MAX];
static volatile LONG s_count;           /* published after the entry is filled */
static SRWLOCK s_add = SRWLOCK_INIT;

void nv2a_vk_mods_add(const char *name, const char *help, const NV2aVkModValue *values,
                      int count, const double *is,
                      void (*changed)(void *ctx, int i, double v), void *ctx)
{
    static int said;
    LONG n;

    AcquireSRWLockExclusive(&s_add);
    n = s_count;
    if (n < MODS_MAX) {
        NV2aVkMod m = { name, help, values, count > 0 ? count : 0, is, changed, ctx };
        s_mods[n] = m;
        InterlockedExchange(&s_count, n + 1);
    } else if (!said++) {
        fprintf(stderr, "[MENU] more than %d mods: %s and later ones are not in the Mods tab\n",
                MODS_MAX, name ? name : "?");
    }
    ReleaseSRWLockExclusive(&s_add);
}

int nv2a_vk_mods_count(void)
{
    return (int)InterlockedCompareExchange(&s_count, 0, 0);
}

const NV2aVkMod *nv2a_vk_mod(int i)
{
    return i >= 0 && i < nv2a_vk_mods_count() ? &s_mods[i] : 0;
}
