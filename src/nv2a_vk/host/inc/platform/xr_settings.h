/*
 * settings.ini beside the executable: what a player chose, by section ([video] the
 * renderer's, [sound], [input], [mouse]), written by the game's menus and the
 * launcher. RECOMP_SETTINGS=<file> keeps them elsewhere; RECOMP_SETTINGS=0 nowhere,
 * none read or written, for scripted runs. A setting's environment variable wins
 * over the file. Read at the first call; nv2a.ini, launcher.ini and mkb.ini, which
 * held them before, are moved into it then. Any thread.
 */
#ifndef XR_SETTINGS_H
#define XR_SETTINGS_H

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Paths in UTF-8, so a folder's name may have any character (Windows' own "A" calls
 * take only the system's code page). The executable's folder with its separator
 * ("" where not known); a variable's value, 0 if unset or empty; and the file calls. */
int xr_exe_dir(char *out, size_t n);
int xr_env_path(const char *name, char *out, size_t n);
FILE *xr_fopen(const char *path, const char *mode);
int xr_replace(const char *from, const char *to);   /* over to, whole or not at all */
int xr_remove(const char *path);
int xr_folder_make(const char *path);               /* its parent is there; 1 if it was too */
/* Each file straight in it, in no order. path ends in a separator. */
void xr_folder_list(const char *path, void (*file)(const char *name, void *arg), void *arg);

/* "" with RECOMP_SETTINGS=0. In UTF-8. */
const char *xr_settings_path(void);
void xr_settings_read(void);
/* Another file from now on, read at once (NULL: none). For tests and --settings. */
void xr_settings_use(const char *path);

int xr_settings_has(const char *section);
/* Its value from the file into out (n bytes); 0 if it is not there. */
int xr_setting_get(const char *section, const char *name, char *out, size_t n);
/* Which of words (NULL after the last) it is: the variable env's value when that is
 * one of them (another is said once and left out), else the file's, else def. */
int xr_setting_word(const char *section, const char *name, const char *env,
                    const char *const *words, int def);
/* Changed in memory (value NULL: removed); xr_settings_write() keeps it. */
void xr_settings_set(const char *section, const char *name, const char *value);
/* The file, whole or the old one; 0 if it could not be written. Nothing without one. */
int xr_settings_write(void);

#ifdef __cplusplus
}
#endif

#endif
