/*
 * What a player can choose, kept in settings.ini's [video] (platform/xr_settings.h:
 * RECOMP_SETTINGS=<path>, or 0 for none). A setting's environment variable wins
 * over the file; what is chosen while the title runs wins over both, and is
 * saved, but for the developer options (F1): the flip interval and what a frame
 * capture covers. Any thread.
 */
#ifndef NV2A_VK_SETTINGS_H
#define NV2A_VK_SETTINGS_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NV2A_VK_SET_SCALE = 0, NV2A_VK_SET_AA, NV2A_VK_SET_ALPHA_TEST_AA, NV2A_VK_SET_ANISO,
    NV2A_VK_SET_ASPECT, NV2A_VK_SET_WIDESCREEN, NV2A_VK_SET_FILTER, NV2A_VK_SET_VSYNC,
    NV2A_VK_SET_FULLSCREEN, NV2A_VK_SET_PANEL, NV2A_VK_SET_CAPTURE_FRAMES,
    NV2A_VK_SET_CAPTURE_EVERY, NV2A_VK_SET_FLIP_INTERVAL,
    NV2A_VK_SET_EDGE_BLEEDING, NV2A_VK_SET_SMOOTH, NV2A_VK_SET_OVERSCAN,
    NV2A_VK_SET_TEXTURE_UPSCALE, NV2A_VK_SET_UPSCALER,
    NV2A_VK_SET_UPSCALE_PERCENT,
    NV2A_VK_SET_MENU_OPENED,            /* 0 not yet, 1 by key, 2 by pad: not a choice */
    NV2A_VK_SETTINGS
};

/* Reads and applies it: settings.ini, or (tests) this file. Once the rasteriser is
 * up, before the title asks for its video settings. A file without [video] gives the
 * defaults below; none at all (RECOMP_SETTINGS=0), what is built in. */
void nv2a_vk_settings_load(void);
void nv2a_vk_settings_load_from(const char *path);

/* A setting's values are numbered; NULL past the last. */
const char *nv2a_vk_setting_name(int which);
const char *nv2a_vk_setting_value(int which, int value);
int  nv2a_vk_setting_is(int which);
void nv2a_vk_setting_choose(int which, int value);
/* Back to what it is with no file: 3x, FXAA and 16x anisotropy, and the others
 * as built in. Its environment variable still wins. */
void nv2a_vk_setting_default(int which);
int  nv2a_vk_setting_default_is(int which);
/* Its environment variable, if that is set (to one of its values): it wins at the next
 * start too. */
const char *nv2a_vk_setting_forced(int which);
/* The renderer's own settings from their environment variables, as it starts, before
 * the file: with the file's words, and nothing else. The rest (the window, the console's
 * video setting, the flip interval, frame capture) the runtime reads itself. */
void nv2a_vk_settings_env(void);

/* As a player reads them, in the menu and in a launcher: a setting's name, what it
 * is for, and a value's name (the file's word where it has none). */
const char *nv2a_vk_setting_label(int which);
const char *nv2a_vk_setting_tip(int which);
const char *nv2a_vk_setting_value_label(int which, int value);
/* Values a player is not offered; the file and the environment still take them. */
int  nv2a_vk_setting_offered(int which, int value);

/* The Basic tab's rows, in order: the display, the resolution and the smoothing
 * of edges, the detail. A group starts at each row this says. */
#define NV2A_VK_BASIC_ROWS 9
extern const int nv2a_vk_basic_rows[NV2A_VK_BASIC_ROWS];
int  nv2a_vk_basic_group_starts(int which);
/* The Advanced tab's, in order. */
#define NV2A_VK_ADVANCED_ROWS 6
extern const int nv2a_vk_advanced_rows[NV2A_VK_ADVANCED_ROWS];

/* For a launcher (the game's --settings): the Basic tab as text, before anything
 * else has started. "group" before each group, then a line per row, separated by
 * tabs: the file's name for it, its environment variable if that is set (else -),
 * its default, "first" if the game writes it when it makes the file (else -), its
 * label, tip ("\n" for a new line), and word=label for each value offered. Like
 * the game, a launcher keeps in the file only what a player chose and the "first"
 * rows: what is left out follows the game's defaults when they change. */
void nv2a_vk_settings_describe(FILE *f);

/* Whether there is a file to keep them in. */
int  nv2a_vk_settings_kept(void);

/* The window opened; then now and then: what its own keys change is saved. */
void nv2a_vk_settings_window(void);
void nv2a_vk_settings_poll(void);

#ifdef __cplusplus
}
#endif
#endif
