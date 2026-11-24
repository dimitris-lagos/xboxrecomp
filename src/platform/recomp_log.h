/*
 * recomp_log.h - the switches of the runtime's run log.
 *
 * Every line the runtime and a title's own code write to stderr or stdout
 * goes through recomp_log.c: recomp_log_gate.h, which the build includes
 * ahead of every source of a target linking `platform` (CMake), turns
 * fprintf, vfprintf, fputs, fputc, fwrite, printf and puts into the gated
 * calls below. On any other stream they write as before; on stderr and stdout
 * a line is written only while logging is on and its category is on, and a
 * line that is off is not even formatted.
 *
 * A line's category comes from its tag, the bracketed word it starts with
 * ("  [APU-GP] levels ..." is audio): graphics, audio, or else system. A
 * title's own code is built with RECOMP_LOG_TU_CAT=RECOMP_LOG_GAME, so its
 * tags that are not the runtime's are the game's. A line without a tag that is
 * indented, or the rest of a line written in pieces, follows the line before
 * it on the same thread.
 *
 * Switches, read from the environment at the first line and again by
 * recomp_log_reload() (the settings window calls it after setting them):
 *   RECOMP_LOG=0           no line at all (the master switch)
 *   RECOMP_LOG_GRAPHICS=0  no renderer, video and frame-time lines
 *   RECOMP_LOG_AUDIO=0     no APU, DirectSound and audio device lines
 *   RECOMP_LOG_SYSTEM=0    no kernel, file, thread, input and other lines
 *   RECOMP_LOG_GAME=0      no lines from the title's own code
 * A switch the environment does not set takes the choice the settings window
 * saved (RECOMP_SETTINGS, [graphics] log_all, log_graphics, log_audio,
 * log_system, log_game; Windows), so the lines written before the window
 * opens and while it is open follow the last choice. All on otherwise.
 */
#ifndef RECOMP_LOG_H
#define RECOMP_LOG_H

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RECOMP_LOG_SYSTEM = 0,
    RECOMP_LOG_GRAPHICS = 1,
    RECOMP_LOG_AUDIO = 2,
    RECOMP_LOG_GAME = 3,
    RECOMP_LOG_CATS = 4
};

/* Read RECOMP_LOG and RECOMP_LOG_<category> again. */
void recomp_log_reload(void);

/* Whether a line of this category would be written now. */
int recomp_log_on(int cat);

/* The category of a line by its tag: RECOMP_LOG_SYSTEM.. for a tag the
 * runtime knows, -2 for another tag, -1 for no tag. For tests. */
int recomp_log_classify(const char *text);

/* The calls recomp_log_gate.h puts in place of the stdio ones. tu_cat is the
 * category of a line whose tag is not the runtime's, -1 for system. */
int recomp_log_fprintf(int tu_cat, FILE *f, const char *fmt, ...);
int recomp_log_vfprintf(int tu_cat, FILE *f, const char *fmt, va_list ap);
int recomp_log_fputs(int tu_cat, const char *s, FILE *f);
int recomp_log_fputc(int tu_cat, int c, FILE *f);
size_t recomp_log_fwrite(int tu_cat, const void *p, size_t size, size_t n, FILE *f);
int recomp_log_printf(int tu_cat, const char *fmt, ...);
int recomp_log_puts(int tu_cat, const char *s);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_LOG_H */
