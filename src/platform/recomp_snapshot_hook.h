/*
 * recomp_snapshot_hook.h - frame progress and snapshot requests from the
 * libraries that cannot call the kernel.
 *
 * The state snapshot (src/kernel/recomp_snapshot.c) notices a title that has
 * stopped presenting frames, and takes requests from a key in the window.
 * Frames are presented, and keys arrive, in the D3D and video libraries,
 * which are linked without the kernel in their standalone tests; so, like
 * recomp_exit_hook, the meeting point lives in the platform layer.
 */
#ifndef RECOMP_SNAPSHOT_HOOK_H
#define RECOMP_SNAPSHOT_HOOK_H

#ifdef __cplusplus
extern "C" {
#endif

/* A frame reached the screen. Any thread; one atomic increment. */
void recomp_snapshot_note_frame(void);

/* Frames noted so far. */
unsigned long recomp_snapshot_frames(void);

typedef void (*recomp_snapshot_request_fn)(const char *why);

/* The kernel's request handler; a second call replaces the first. */
void recomp_snapshot_hook_set(recomp_snapshot_request_fn fn);

/* An extra handler, called after the one set above: the request key also
 * asks the timing profile for a dump. Up to four; adding one twice is a
 * no-op. Returns 0 when there is no room. Any thread. */
int recomp_snapshot_hook_add(recomp_snapshot_request_fn fn);

/* Asks for a snapshot, if a handler is set, and calls the extra handlers.
 * Any thread. */
void recomp_snapshot_request(const char *why);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_SNAPSHOT_HOOK_H */
