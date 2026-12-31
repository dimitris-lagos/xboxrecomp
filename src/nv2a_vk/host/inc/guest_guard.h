/*
 * Page protection over the contiguous window, for a renderer that keeps newer
 * pixels than guest memory has: the title's touch of them asks for them first.
 *
 * One thread, the owner, decides. Any other thread that touches a guarded page
 * waits until the owner has answered, so the owner must never wait for a
 * thread that runs guest code without polling (guest_guard_poll).
 *
 * Both views of the window are guarded (0x80000000 and the tiled aperture at
 * 0xF0000000). A third one is not, for the owner itself. Windows does not trap
 * on a guarded page given to a system call, the call fails: whoever hands it a
 * guest pointer calls guest_guard_access first.
 *
 * Windows only; elsewhere guest_guard_start returns NULL and the rest does
 * nothing.
 */
#ifndef GUEST_GUARD_H
#define GUEST_GUARD_H

#include <stddef.h>
#include <stdint.h>

/* The window: guest addresses GUEST_WINDOW_BASE + P for the bytes of RAM. */
#define GUEST_WINDOW_BASE 0x80000000u
#define GUEST_WINDOW_SIZE (64u * 1024u * 1024u)

typedef enum { GUEST_OPEN = 0, GUEST_READ_ONLY, GUEST_CLOSED } GuestGuard;

typedef struct {
    uint32_t va, bytes;         /* in the window, as 0x80000000 + P */
    int      write;
    uintptr_t code;             /* the program's instruction; 0: not known, or a
                                 * call asked */
} GuestTouch;

/* `serve` makes the touched bytes' pages usable (guest_guard_set); on the
 * owner's thread, inside its poll or, when the owner itself touched, inside
 * the fault. Returns 0 if it cannot now: the pages are then just opened.
 * Returns the unguarded view of the window, NULL if there can be none. */
uint8_t *guest_guard_start(int (*serve)(const GuestTouch *t));

/* The calling thread is the owner from here. */
void guest_guard_own(void);

/* By the owner: the pages that meet [va, va + bytes). */
void guest_guard_set(uint32_t va, uint32_t bytes, GuestGuard g);

/* By the owner, wherever it goes on for long: answer who is waiting. Cheap to
 * ask first: */
extern volatile long g_guest_guard_waiting;
void guest_guard_poll(void);
/* Set by an owner that sleeps: called by a thread that now waits for it. */
extern void (*guest_guard_wake)(void);

/* What a touch's code is in: "function + 0x1c", or its offset in the program. */
void guest_guard_name(uintptr_t code, char *out, size_t bytes);

/* Any thread: [p, p + bytes), a host pointer to anything, may be given to the
 * system to read, or to write. */
void guest_guard_access(const void *p, size_t bytes, int write);

#endif
