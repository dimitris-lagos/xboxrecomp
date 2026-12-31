/*
 * Settings that change while the title runs.
 *
 * The runtime and a title read their settings from environment variables and
 * keep what they read. The settings menu (src/video/settings_menu.h) sets the
 * variables again and then calls recomp_settings_changed; code that can act on
 * a new value reads the variable again when the number below is another one:
 *
 *     static unsigned seen;
 *     static int on;
 *     if (recomp_settings_new(&seen)) {
 *         const char *e = getenv("RECOMP_X");
 *         on = e && *e == '1';
 *     }
 *
 * The first call is always new. The number is never 0.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

extern volatile unsigned g_recomp_settings_number;

/* After the variables are set. Any thread. */
void recomp_settings_changed(void);

static inline int recomp_settings_new(unsigned *seen)
{
    const unsigned now = g_recomp_settings_number;
    if (*seen == now)
        return 0;
    *seen = now;
    return 1;
}

#ifdef __cplusplus
}
#endif
