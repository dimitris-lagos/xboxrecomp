/*
 * Settings window shown before a title starts: drop-down lists for the
 * graphics API, resolution, display mode, anti-aliasing, anisotropic
 * filtering, frame rate and vsync. The choices are kept in an ini file and
 * handed to the runtime as the environment variables it already reads
 * (RECOMP_RESOLUTION, RECOMP_NV2A_BACKEND, ...), so it must run before
 * anything else reads them.
 *
 * RECOMP_LAUNCHER=0 skips the window (scripts and tests): the variables are
 * what the script set. RECOMP_LAUNCHER=saved skips it and applies the saved
 * settings. RECOMP_SETTINGS=<file> chooses the ini file (default:
 * recomp_settings.ini next to the executable).
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Shows the window (unless skipped) and applies the settings. Returns 1 to
 * start the title, 0 when the user closed the window or chose Exit. */
int recomp_launcher_run(const char *title);

/* After recomp_launcher_run: nonzero when the frame rate is unlocked (the
 * title project then picks its own variable time step). */
int recomp_launcher_unlocked(void);

/* A setting of the title's own, listed under "Game" on the first page (or
 * where recomp_launcher_place_title_setting puts it). Call before
 * recomp_launcher_run, with strings that outlive it. The choice is kept in
 * the ini ([game] key) and, when the title starts, set as the environment
 * variable env to values[choice]. Without a saved choice the list starts at
 * the value env already holds, else at the first entry.
 * Returns 0 when the list is full or the arguments are unusable. */
int recomp_launcher_add_title_setting(const char *label, const char *key, const char *env,
                                      const char *const *names, const char *const *values,
                                      int count);

/* List a registered title setting right before one of the runtime's, in that
 * one's section, instead of under "Game": before_key is the runtime setting's
 * key in the ini's [graphics] section ("audio_dsp" is the first under
 * "Audio"). Several placed before one keep the order they were added in; the
 * ini keeps the choice in [game] as before. Returns 0 if a key is unknown. */
int recomp_launcher_place_title_setting(const char *key, const char *before_key);

/* List a setting (the title's or the runtime's, by its ini key) only while
 * the setting on_key has this value, or one of several ("d3d11|vk"), and is
 * listed itself. For settings that
 * do nothing otherwise: the page closes up over the row, and the choice is
 * kept and saved. One condition per setting; a second call replaces the
 * first. Returns 0 if a key is unknown, or every value. */
int recomp_launcher_show_only_with(const char *key, const char *on_key, const char *value);

/* Leave one of the runtime's settings out, for a title it does nothing for
 * or would break (a frame rate above the pace a title's fixed time step
 * needs): it is never listed and always has this value, whatever the ini,
 * the environment or the Low PC preset asks for. Rows that depend on it are
 * listed by that value. Call before recomp_launcher_run. Returns 0 if the
 * key or value is unknown, and for the lists filled from the host
 * ("api", "resolution"). */
int recomp_launcher_hide_setting(const char *key, const char *value);

/* Leave a graphics back end ("vk", "gl", "d3d9") out of the Graphics API list,
 * for a title it does not draw right yet. Listed all the same on a host that
 * can start no other. Call before recomp_launcher_run. Returns 0 if the build
 * does not hold it. */
int recomp_launcher_hide_backend(const char *value);

/* Override a registered title setting's value in the Low PC preset.
 * Returns 0 if the key or value is unavailable. */
int recomp_launcher_set_title_low_pc(const char *key, const char *value);

/* The same for the High quality preset, which leaves a title setting without
 * such a value as the user has it. */
int recomp_launcher_set_title_high(const char *key, const char *value);

/* The same for a diagnosis aid of the title's own (a log, a profile, an A/B
 * switch), listed under "Game" on the Diagnostics page. */
int recomp_launcher_add_title_diagnostic(const char *label, const char *key, const char *env,
                                         const char *const *names, const char *const *values,
                                         int count);

/* The same for a log or a capture of the title's own: its first entry must
 * be the one that turns it off, which "All logging and captures" Off chooses
 * for the run (the saved choice is kept). */
int recomp_launcher_add_title_log(const char *label, const char *key, const char *env,
                                  const char *const *names, const char *const *values,
                                  int count);

/* What the settings menu over the running title (settings_menu.h) does with a
 * title's setting: applied at once (the title reads its variable again when
 * recomp_settings_new says so), instead of after a restart. Returns 0 if the
 * key is unknown. */
int recomp_launcher_set_title_live(const char *key);

/* A title setting's value in the defaults (the first start, and "Default" in
 * the settings menu), instead of its first entry. Returns 0 if the key or
 * value is unavailable. */
int recomp_launcher_set_title_default(const char *key, const char *value);

/* The page of the settings menu a title setting is on: "system", "graphics",
 * "audio" or "diagnostics" (without it: graphics, or audio for one placed
 * beside the sound's, or diagnostics). Returns 0 if either is unknown. */
int recomp_launcher_set_title_page(const char *key, const char *page);

/* Ends the program and starts it again with the saved settings and without the
 * window (RECOMP_LAUNCHER=saved), in the environment it had when it started.
 * The title has saved what it wants to. Returns only when it cannot start. */
void recomp_launcher_restart(void);

/* A page of its own on which the user brings content of another game into this
 * one: a file (a disc image) and, if wanted, a folder, and Start runs a Python
 * program that makes a folder of finished content of them. It runs hidden and
 * below normal priority and ends with the window, so it must be able to go on
 * where it stopped. It prints UTF-8 lines:
 *   progress <done> <total> <text>
 *   note <text>       shown at the end
 *   found <text>      with check_arguments: the inputs are right
 *   error <text>      what is wrong, one sentence; then exit code 1
 *   ready <folder>    the content is there; then exit code 0
 * Cancel makes stop_file, for the program to end by itself after what it is at
 * work on; a second time, or without a stop_file, it is ended at once.
 * Once the content is there, a box beside Play chooses the game with it: then
 * the variables below are set, and the title plays on saves of its own, so that
 * a save never meets content its game does not have.
 * The arguments' {file}, {folder}, {game} (the folder on the Files page) and
 * {out} stand for the paths, in quotes; {out} in a variable's value without. */
typedef struct {
    const char *tab;                        /* the tab and the page's heading */
    const char *intro;                      /* up to two lines */
    const char *file_label, *file_hint;
    const char *file_filter;                /* as GetOpenFileName takes it */
    const char *folder_label, *folder_hint; /* NULL: no folder is asked for */
    const char *script;                     /* the Python program */
    const char *arguments;
    const char *folder_arguments;           /* added when a folder was chosen */
    const char *check_arguments;            /* added to look at the inputs only */
    const char *stop_file;                  /* may be NULL */
    const char *out;                        /* the folder of the content */
    const char *out_must;                   /* a file in it, there when it is finished */
    const char *play_label;                 /* the box beside Play */
    const char *saves;                      /* save folder for playing with it: made the
                                               first time, a copy of the usual one */
    const char *const (*env)[2];            /* { name, value } */
    int env_count;
} RecompLauncherImport;

/* Adds the page; call before recomp_launcher_run, with a struct and strings
 * that outlive it. Relative paths count from the working directory. Returns 0
 * if something needed is missing. */
int recomp_launcher_set_import(const RecompLauncherImport *page);

#ifdef __cplusplus
}
#endif
