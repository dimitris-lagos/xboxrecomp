/*
 * The start window's settings for the menu over the running title
 * (settings_menu.c): launcher_win32.c keeps the lists, the ini file and what
 * depends on what, launcher_pad_win32.c the controller's part. Not for titles.
 *
 * One thread at a time: settings_menu.c holds its lock around every call.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MODEL_SYSTEM, MODEL_GRAPHICS, MODEL_AUDIO, MODEL_DIAG, MODEL_PAGES };

/* 0: there is nothing to show (recomp_launcher_run was never called). */
int launcher_model_ready(void);

/* The settings of a page in their order, the ones without an effect now
 * included; returns how many. */
int launcher_model_rows(int page, int *ids, int max);
const char *launcher_model_label(int id);
const char *launcher_model_key(int id);
int launcher_model_count(int id);
int launcher_model_sel(int id);
const char *launcher_model_name(int id, int value);
/* What a row without effect shows in place of its choice where that would mislead, and why; NULL:
 * the choice itself. */
const char *launcher_model_instead(int id, const char **why);
/* 0: another choice leaves it without an effect, or there is only one value. */
int launcher_model_enabled(int id);
/* The setting that does so, or -1. */
int launcher_model_blocked_by(int id);
/* Whether the running title takes a new value only after a restart. */
int launcher_model_at_restart(int id);

/* Chosen and saved; launcher_model_apply hands what was chosen to the running
 * title. */
void launcher_model_choose(int id, int value);
void launcher_model_default(int page);
void launcher_model_apply(void);

/* "Upscaling" as the renderer has it: what the card cannot do it has put back
 * itself. 1: the choice is another one now. */
int launcher_model_look(void);

/* What was chosen and waits for a restart, as "A, B, C"; returns how many. */
int launcher_model_pending(char *text, size_t size);
/* The same for one setting. */
int launcher_model_waits(int id);

/* The Files page. */
int launcher_path_count(void);
const char *launcher_path_label(int i);
const char *launcher_path_hint(int i);
const char *launcher_path_value(int i);
int launcher_path_waits(int i);
/* The picker, on the caller's thread: 1 and `path` when one was chosen. */
int launcher_path_browse(int i, void *owner, char *path, size_t size);
/* Checked, taken and saved; 0 and why in `error` if it is not what is needed. */
int launcher_path_set(int i, const char *path, char *error, size_t size);
void launcher_path_defaults(void);

/* Playing with imported content (launcher_import_win32.c): the choice's name,
 * NULL when there is none to play with; and choosing it, 0 when its saves
 * cannot be made. */
const char *launcher_import_model(int *on, int *waits);
int launcher_import_model_set(int on, const char *usual_saves);

/* The Controls page (launcher_pad_win32.c). A change is saved, and the input
 * layer reads it at once. */
void launcher_pad_model_load(const char *ini);
int launcher_pad_model_rows(void);
const char *launcher_pad_model_label(int row);
const char *launcher_pad_model_value(int row);
int launcher_pad_model_enabled(int row);
/* One value on (1) or back (-1). */
void launcher_pad_model_step(int row, int by);
/* A control that is set by pressing it: 1, and the next press counts. */
int launcher_pad_model_capture(int row);
int launcher_pad_model_capture_row(int row);    /* whether it is one */
/* 1 when it was pressed and is set. */
int launcher_pad_model_captured(int row);
void launcher_pad_model_default(void);

#ifdef __cplusplus
}
#endif
