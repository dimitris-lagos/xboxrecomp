/*
 * recomp_debug_view.h - the text of the live debug window
 *
 * The window (recomp_debug_window.c) is a thin Win32 shell; what it shows
 * is built here, in plain C a test can drive without a window: the linker
 * map that turns host return addresses back into lifted functions
 * (sub_XXXXXXXX) and runtime functions, the optional guest names, the
 * kernel export names, and the formatter that lays a capture out as text.
 */
#ifndef RECOMP_DEBUG_VIEW_H
#define RECOMP_DEBUG_VIEW_H

#include "kernel.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct recomp_symbols recomp_symbols;

/* An empty table: every address prints as a module offset or a number. */
recomp_symbols *recomp_symbols_new(void);
void recomp_symbols_free(recomp_symbols *s);

/* The function symbols of an MSVC linker map (/MAP), from its text (copied)
 * or a file. Returns how many were read, or -1 when the file is unreadable. */
int recomp_symbols_load_map_text(recomp_symbols *s, const char *text, size_t len);
int recomp_symbols_load_map(recomp_symbols *s, const char *path);

/* Guest function names from a flat JSON object {"0x00012345": "Name", ...},
 * from its text or a file. Returns how many were read, or -1 on a syntax
 * error (the names read before it are kept) or an unreadable file. */
int recomp_symbols_load_names_text(recomp_symbols *s, const char *text, size_t len);
int recomp_symbols_load_names(recomp_symbols *s, const char *path);

/* The executable the map describes: where it is loaded and how large it is.
 * Without it, addresses are taken as the map's own (preferred-base) VAs. */
void recomp_symbols_set_module(recomp_symbols *s, uint64_t base, uint64_t size);

int recomp_symbols_count(const recomp_symbols *s);
int recomp_symbols_name_count(const recomp_symbols *s);

/* The map symbol covering a runtime address, or NULL. */
const char *recomp_symbols_lookup(const recomp_symbols *s, uint64_t addr);
/* The name recorded for a guest function's entry, or NULL. */
const char *recomp_symbols_guest_name(const recomp_symbols *s, uint32_t va);

/* A host address as the window prints it: "sub_00012345 Name", a runtime
 * function, "exe+0x1234", "ntdll.dll+0x1234" or the bare number. Sets
 * *guest when it is a lifted function. Returns buf. */
const char *recomp_symbols_describe(const recomp_symbols *s, uint64_t addr,
                                    int *guest, char *buf, size_t n);

/* A kernel export's name, from the comments in kernel_bridge.c; NULL when
 * the ordinal is unknown. */
const char *recomp_kernel_ordinal_name(uint32_t ordinal);

/* What the window knows beside the threads. */
typedef struct {
    uint64_t      uptime_ms;
    unsigned long frames;
    double        fps;              /* over the last refresh; < 0: not yet known */
    uint64_t      ms_since_frame;
    int           frame_seen;       /* any frame yet */
    unsigned long cpu_owner_tid;
    int           fibers_total;     /* recomp_fiber_snapshot()'s count */
    const char   *note;             /* one extra status line, or NULL */
} RECOMP_DEBUG_STATUS;

/* Lays out the view as CRLF text (as an EDIT control and the clipboard
 * take it) into out, always NUL-terminated; a view that does not fit ends
 * in a truncation line. Returns the length written. */
size_t recomp_debug_format(char *out, size_t cap, const recomp_symbols *sym,
                           const RECOMP_DEBUG_STATUS *st,
                           const XBOX_THREAD_VIEW *thr, int nthr,
                           const XBOX_FIBER_VIEW *fib, int nfib);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_DEBUG_VIEW_H */
