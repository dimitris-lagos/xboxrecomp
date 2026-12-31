/*
 * The settings of the start window (launcher.h) as a menu over the running
 * title: a page each for system, graphics, audio, controls, diagnostics and
 * files.
 *
 * A title opens it from a menu of its own and hands it the pad. The menu is a
 * picture made on the CPU, which every graphics back end lays over the frame
 * it presents.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct XBOX_GAMEPAD;

/* ---- the title's side: the thread that reads the pad ---- */

/* Opens the menu. can_save: what the restart question says, that the title
 * saves first (1) or that progress since the last save is lost (0). Returns 0
 * when it cannot open (no start window ran on this host). */
int settings_menu_open(int can_save);
int settings_menu_is_open(void);

/* Every pad the title reads, before the title sees it. 1: the menu has the
 * pad, and the title is to see one at rest. Stays 1 after the menu closed
 * until the buttons that closed it are up. */
int settings_menu_pad(const struct XBOX_GAMEPAD *pad);

/* 1 once, when the player chose to restart for the settings that need it. The
 * title saves what it wants to and calls recomp_launcher_restart (launcher.h). */
int settings_menu_restart_wanted(void);

/* ---- the graphics back ends' side: the presenting thread ---- */

typedef struct {
    const uint32_t *pixels;     /* 0xAARRGGBB, alpha premultiplied, top row first */
    int width, height;          /* of the picture; a row is width pixels */
    int x, y;                   /* where it goes in the client area, unscaled */
    unsigned number;            /* another one: the pixels are new */
} SettingsMenuPicture;

/* The menu for a client area of this size. 0: nothing to draw. The pixels
 * stay as they are until the next call. */
int settings_menu_picture(int client_w, int client_h, SettingsMenuPicture *out);

#ifdef __cplusplus
}
#endif
