/*
 * The settings window's Controller page (launcher_pad_win32.c): the device
 * layer, which controller is player 1, the connected controllers, and the
 * remapping of every Xbox control, with deadzones and the trigger threshold.
 * Saved in the settings file's [controller] section, which the runtime's
 * input layer reads (xinput_device.c).
 */
#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read the [controller] section; starts the controller reader so the page
 * can list and capture controllers. */
void launcher_pad_load(const char *ini);
/* The page's height for this width, at `dpi`. */
int launcher_pad_height(int width, int dpi);
/* Create the page's controls (hidden) in the rectangle at (x, y), `width` wide. */
void launcher_pad_create(HWND parent, HFONT font, int x, int y, int width, int dpi);
void launcher_pad_show(int show);
/* WM_COMMAND and WM_TIMER for the page: 1 when it was one of its own. */
int launcher_pad_command(HWND hwnd, WPARAM wp, LPARAM lp);
int launcher_pad_timer(HWND hwnd, WPARAM id);
/* Take the controls' values and write the section. */
void launcher_pad_save(const char *ini);

#ifdef __cplusplus
}
#endif
