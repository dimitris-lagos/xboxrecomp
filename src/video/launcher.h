/*
 * Settings window shown before a title starts: drop-down lists for the
 * graphics API, resolution, display mode, anti-aliasing, anisotropic
 * filtering, frame rate and vsync. The choices are kept in an ini file and
 * handed to the runtime as the environment variables it already reads
 * (RECOMP_RESOLUTION, RECOMP_NV2A_BACKEND, ...), so it must run before
 * anything else reads them.
 *
 * RECOMP_LAUNCHER=0 skips the window (scripts and tests) and applies the
 * saved settings; RECOMP_SETTINGS=<file> chooses the ini file (default:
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

#ifdef __cplusplus
}
#endif
