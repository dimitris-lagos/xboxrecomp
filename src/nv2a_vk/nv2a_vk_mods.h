/*
 * The settings menu's Mods tab (nv2a_vk_menu.h): the mods on in this run, as the
 * game's mod list adds them before the title starts, each with the values a player
 * may tune. Whether a mod is on is chosen before a start, never here. The tab is
 * there only when a mod was added. The menu changes a value on its own thread and
 * tells the game through changed(); keeping it (settings.ini) is the game's.
 */
#ifndef NV2A_VK_MODS_H
#define NV2A_VK_MODS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;           /* the row's label */
    const char *help;           /* what it does and when a change takes effect */
    int whole;                  /* whole numbers only */
    double lowest, highest;     /* what may be typed; beyond is clamped */
    double game, mod;           /* the game's own value; the mod's default */
} NV2aVkModValue;

/* A mod's row and its count values (none is fine): is[] holds what is in use at
 * the start. Nothing is copied: name, help, values and is must last. changed(ctx,
 * i, v) runs on the menu's thread after the player set value i to v (within
 * lowest..highest, whole when asked). Up to 32 mods; more are said once and left
 * out. */
void nv2a_vk_mods_add(const char *name, const char *help, const NV2aVkModValue *values,
                      int count, const double *is,
                      void (*changed)(void *ctx, int i, double v), void *ctx);

/* For the menu: how many, and one of them (0 past the end). */
typedef struct {
    const char *name, *help;
    const NV2aVkModValue *values;
    int count;
    const double *is;
    void (*changed)(void *ctx, int i, double v);
    void *ctx;
} NV2aVkMod;

int nv2a_vk_mods_count(void);
const NV2aVkMod *nv2a_vk_mod(int i);

#ifdef __cplusplus
}
#endif
#endif
