/*
 * The host's window on the title's picture (host_window.c, host_window_sdl.c):
 * what the executor tells it, and what a renderer presenting into it may use.
 */
#ifndef XBOXRECOMP_HOST_WINDOW_H
#define XBOXRECOMP_HOST_WINDOW_H

#include <stdint.h>

/* A picture in guest memory, as the toolkit tells the host about it. */
typedef struct {
    uint32_t va, pitch;   /* where it is; va 0: no picture */
    uint32_t aa_sy;       /* rows per displayed row: 2 for 2x2 anti-aliasing,
                           * else 1; 0 keeps the last */
    uint32_t format;      /* the NV2A surface colour format; 0 keeps the last */
    uint32_t draws;       /* draws in the frame, for the title bar */
} HostFrame;

/* Once per flip: the frame the title has finished. The host's window
 * (RECOMP_FB_WINDOW) shows it from guest memory, unless a host renderer owns
 * the window (xbox_FramebufferWindowSetExternal): then it only notes where
 * it is. */
void xbox_HostFrameDone(const HostFrame *f);
/* A surface the title draws into (a clear used it, or a display mode was
 * set): the window shows it as it is written until the first frame is done,
 * and opens if it is not open. */
void xbox_HostFrameDrawing(const HostFrame *f);
/* Opens the window now, if the run has one, not at the title's first surface.
 * Android's comes from the system, POSIX's from xbox_HostWindowMain: nothing. */
void xbox_HostWindowOpen(void);
int  xbox_FramebufferDumpBmp(const char *path);
/* Title bar: "<XBE title> | FPS: n | draws: n". The name is the certificate's
 * UTF-16 title (40 chars max); the stats come from each flip. */
void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars);

/* The host's present service: what a renderer that presents into the window
 * itself (the Vulkan renderer's presenter) may use of it, from here to
 * xbox_FramebufferWindowFullscreen. The host owns the window, its input, the
 * movie overlay and fullscreen; the renderer takes the handle and presents. */
/* For a host renderer presenting to the window itself: the HWND (NULL until
 * the window exists), and a switch (bit 0) that stops the window drawing
 * guest memory, frames handed over at the flip included; it still pumps
 * messages and updates the title bar. The toolkit's own says 3 when it
 * starts, before any frame: the window never draws the title's memory, and
 * the renderer draws the video overlay too. */
void *xbox_FramebufferWindowHandle(void);
void  xbox_FramebufferWindowSetExternal(int on);
/* The console's widescreen setting, and whether the title's mode is one. */
void xbox_SetVideoWidescreen(int on);
int  xbox_DisplayIsWide(void);
/* The display palette's 256 colours; 0: none is modelled. */
int  nv2a_hook_palette_snapshot(uint8_t *rgb);

/* A function key pressed in the window, on its thread: nonzero if it was the
 * renderer's. Its number is Windows's (VK_F1 is 0x70). */
void  xbox_FramebufferWindowOnKey(int (*fn)(unsigned key));
/* And the window's other input, with Windows' numbers: nonzero, it is taken and
 * the title does not get it. */
void  xbox_FramebufferWindowOnInput(int (*fn)(unsigned message, uintptr_t w, intptr_t l));
/* Called with the HWND once the window exists (at once if it already does), so
 * a host renderer makes its swap chain then, not at its first picture. It can
 * be called twice if the window appears while it is set. */
void  xbox_FramebufferWindowOnOpen(void (*fn)(void *hwnd));
/* For 3. Whether the video overlay is to be drawn: 0 no, 1 as it was, 2 there is
 * a new frame, or it is no longer there. And draws it, over 640x480 pixels,
 * 0xAARRGGBB; its new frame's memory is the title's again then. One thread. */
int   xbox_FramebufferOverlayState(void);
void  xbox_FramebufferOverlay(uint32_t *rgb);
/* Borderless fullscreen (F11, Alt+Enter): on 1 or 0 asks for it, -1 only
 * asks. Returns whether the window is fullscreen now (a request lands on the
 * window's thread, a moment later). */
int   xbox_FramebufferWindowFullscreen(int on);

#if defined(__ANDROID__)
/* Android's window comes and goes with the app: the one there is now, to be
 * released (ANativeWindow_release), or NULL; and whether this is still it.
 * xbox_FramebufferWindowHandle then only says that there has been one. */
struct ANativeWindow;
struct ANativeWindow *xbox_AndroidWindowAcquire(void);
int xbox_AndroidWindowIs(struct ANativeWindow *w);
/* From any thread: a key for xbox_FramebufferWindowOnKey's function, on the window's
 * thread (0: there is no window); and the app is closed. */
int  xbox_AndroidWindowPress(unsigned key);
void xbox_AndroidWindowClose(void);
/* The screen's, in dots per inch as Android rounds it. */
int  xbox_AndroidWindowDensity(void);
/* Whether the device had a pad, built in or not, when Back was last pressed: the
 * input side knows one only from its first button. */
int  xbox_AndroidPadThere(void);
#elif !defined(_WIN32)
/* POSIX hosts: the framebuffer window needs the process main thread (AppKit
 * on macOS), so a title that wants it calls this from main() with its boot
 * sequence. With RECOMP_FB_WINDOW set it opens the window, runs guest_main on
 * a pthread and pumps events until guest_main returns (its value is returned)
 * or the window is closed (the process exits). Otherwise, or headless, it
 * just calls guest_main. */
int  xbox_HostWindowMain(int (*guest_main)(void));
#endif

#endif /* XBOXRECOMP_HOST_WINDOW_H */
