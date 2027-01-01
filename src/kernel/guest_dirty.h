#pragma once
/* Which pages of the GPU-visible memory the guest wrote, without reading them.
 *
 * A GPU back end keeps textures (and vertex data) on the host GPU and has to
 * know when the title changed the bytes behind one. Hashing every texture in
 * use once a frame answers that, at the price of reading all of them: about
 * 45 MB a frame in a Forza Motorsport race. This answers it from the pages
 * instead.
 *
 * A watched page is made read-only. The first write to it faults; the
 * vectored handler here bumps the page's write generation and makes it
 * writable again, and the write goes ahead. A consumer remembers the sum of
 * the generations over its range (guest_dirty_watch) and compares it later
 * (guest_dirty_changed): a different sum means some page was written since.
 * A page stays writable, and costs nothing, until someone watches it again;
 * watching protects the pages and reads their generations in one step, so a
 * write that races with the consumer's read of the data shows up as a change
 * next time.
 *
 * The tracked memory is the contiguous window (the NV2A's view of physical
 * memory) and its alias, the tiled aperture: both host views are protected
 * together, so a write through either is seen. Writes the CPU does not make
 * itself -- a host ReadFile into guest memory, which fails on a read-only page
 * instead of faulting -- must be announced first with guest_dirty_touch.
 *
 * Off until guest_dirty_init (RECOMP_GUEST_DIRTY=0 keeps it off); then every
 * range is "not watchable" and callers fall back to looking at the bytes. */
#include <stddef.h>
#include <stdint.h>

/* The memory to track: `bytes` at `host`, and the same pages again at `alias`
 * (NULL: none; alias_bytes may be shorter). Called by the memory layout once
 * both are mapped. Returns 1 when tracking is live. */
int guest_dirty_init(void *host, size_t bytes, void *alias, size_t alias_bytes);
void guest_dirty_shutdown(void);

/* Start (or renew) watching [p, p + n), in either view. On success *sig is the
 * range's write signature and 1 is returned; 0 when the range is not
 * trackable (the caller compares bytes instead). */
int guest_dirty_watch(const void *p, size_t n, uint64_t *sig);

/* 1 when [p, p + n) may have been written since the watch that returned
 * `sig` -- always 1 for a range that is not trackable. */
int guest_dirty_changed(const void *p, size_t n, uint64_t sig);

/* The host is about to write [p, p + n) itself (I/O into guest memory): the
 * pages count as written and are made writable. Harmless for any range. */
void guest_dirty_touch(void *p, size_t n);
/* The same for what the back end itself puts there (drawn pixels copied back):
 * not the title's, so guest_dirty_page_wrote() does not count it. */
void guest_dirty_touch_own(void *p, size_t n);

/* VirtualProtect for the title's own protection of [p, p + n): where that
 * replaces a watch, the pages count as written, in one step with the change.
 * After a guest_dirty_touch of its own a watcher could come in between, and
 * the page would be writable while it still counts as watched: no write to it
 * would be seen again. Any range; `prot` and *old (may be NULL) are the host's
 * PAGE_ values. Returns 0 when the host refused. */
int guest_dirty_protect(void *p, size_t n, uint32_t prot, uint32_t *old);

/* Page by page, for a consumer that mirrors the memory (a GPU copy kept in
 * step with the guest): the pages [*first, *last] that [p, p + n) covers in
 * either view and its byte offset in the window; 0 when it is not tracked. */
int guest_dirty_page_range(const void *p, size_t n, size_t *first, size_t *last,
                           size_t *offset);
/* Writes seen on `page` so far (it only grows). */
uint32_t guest_dirty_page_gen(size_t page);
/* Of these, the writes that were surely the title's: a fault on the page
 * itself, or I/O. guest_dirty_page_gen() also counts pages the handler opened
 * ahead of a writer, which may never have got there. */
uint32_t guest_dirty_page_wrote(size_t page);
/* From now on the handler opens none of pages [first, last] ahead of a writer,
 * until each is written: for one who has to know that it was, though its bytes
 * are the same as before. It costs a fault a page. */
void guest_dirty_alone(size_t first, size_t last);
/* Watch pages [first, last]: protected before the call returns, so after it
 * the caller may read them. The generations to remember are those read before
 * the call: a write that faults right after it moves the generation before the
 * store lands, and a generation read then would stand for the old bytes. One
 * read before can only be too old, and the page is taken once more. */
void guest_dirty_watch_pages(size_t first, size_t last);
/* The window's first byte (the main view). */
const uint8_t *guest_dirty_base(void);
/* The window's size in bytes (0 when nothing is tracked). */
size_t guest_dirty_size(void);

/* Moves whenever any tracked page is counted as written. Read it before
 * looking at ranges: while it stands still, none of them changed. */
uint32_t guest_dirty_epoch(void);

/* Faults served since init: the cost of tracking. */
uint64_t guest_dirty_faults(void);
/* Diagnosis: bit 0 the page is watched, bit 1 it is writable now. A watched
 * page that is writable has lost its protection behind the tracker's back. */
unsigned guest_dirty_page_state(size_t page);
