/*
 * The settings window's import page (launcher_import_win32.c): content of
 * another game made for this one by a converter that runs as a child process
 * (recomp_launcher_set_import, launcher.h). The two paths and the choice to
 * play with the content are kept in the settings file's [import] section.
 */
#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Whether the title has such a page, and its tab's name. */
int launcher_import_on(void);
const char *launcher_import_tab(void);
/* Read the [import] section; the page writes it itself. */
void launcher_import_load(const char *ini);
int launcher_import_height(int dpi);
/* Create the page (hidden) at (x, y) of `pane`: one window that holds its
 * controls. game and saves are the Files page's boxes. */
HWND launcher_import_create(HWND pane, HFONT font, HFONT head, int x, int y, int width, int dpi,
                            HWND game, HWND saves);
/* The box beside Play, seen while there is content to play with. */
HWND launcher_import_choice(HWND parent, HFONT font, int x, int y, int w, int h, int id);
/* Before the window closes: 0 when an import runs and the user keeps it. */
int launcher_import_may_leave(HWND owner);
/* On Play: the save folder of the content is made; 0 (and a message) if not. */
int launcher_import_take(HWND owner);
/* Ends the converter and all it started. */
void launcher_import_close(void);
/* The environment for playing with the content, if that is chosen. */
void launcher_import_apply(void);

/* In launcher_win32.c. A folder or a file into the box (title: what is asked
 * for; filter: for a file); a path as the settings file keeps it. */
void launcher_browse(HWND owner, HWND edit, int folder, const char *title, const char *filter);
void launcher_path_for_ini(const char *path, char *out, size_t n);

#ifdef __cplusplus
}
#endif
