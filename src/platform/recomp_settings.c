/* recomp_settings.h */
#include "recomp_settings.h"

volatile unsigned g_recomp_settings_number = 1;

void recomp_settings_changed(void)
{
    const unsigned next = g_recomp_settings_number + 1;
    g_recomp_settings_number = next ? next : 1;
}
