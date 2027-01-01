/* Write tracking for the GPU-visible memory. See guest_dirty.h. */
#include "guest_dirty.h"

#if defined(_WIN32)
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GD_PAGE 4096u

static uint8_t *s_view, *s_alias_view;
static size_t s_pages, s_alias_pages;
static volatile LONG *s_gen;        /* per page: writes seen since init */
static volatile LONG *s_wrote;      /* of these, surely the title's */
static uint8_t *s_prot;             /* per page: read-only now */
static uint8_t *s_alone;            /* per page: not opened ahead of a writer */
static SRWLOCK s_lock = SRWLOCK_INIT;
static PVOID s_veh;
static volatile LONG64 s_faults;
static volatile LONG s_epoch;

/* RECOMP_DIRTY_TRACE=<lo>-<hi> (diagnosis, guest addresses in the tracked
 * window, hex): every protect, fault and touch of a page in the range, with
 * the thread, to find a write that reached a watched page without a fault. */
static size_t s_tr_lo = (size_t)-1, s_tr_hi;

static void trace(const char *what, size_t a, size_t b)
{
    if (s_tr_lo == (size_t)-1 || b < s_tr_lo || a > s_tr_hi)
        return;
    fprintf(stderr, "  [DIRTY] %s pages %zX..%zX (guest +0x%08zX) thread %lu gen %ld\n", what, a, b,
            a * GD_PAGE, GetCurrentThreadId(), (long)s_gen[a]);
}

/* The pages [*a, *b] that [p, p + n) covers, in whichever view it lies. */
static int page_range(const void *p, size_t n, size_t *a, size_t *b)
{
    const uint8_t *q = (const uint8_t *)p;

    if (!s_gen || !n)
        return 0;
    if (q >= s_view && q + n <= s_view + s_pages * GD_PAGE) {
        *a = (size_t)(q - s_view) / GD_PAGE;
        *b = (size_t)(q + n - 1 - s_view) / GD_PAGE;
        return 1;
    }
    if (s_alias_view && q >= s_alias_view && q + n <= s_alias_view + s_alias_pages * GD_PAGE) {
        *a = (size_t)(q - s_alias_view) / GD_PAGE;
        *b = (size_t)(q + n - 1 - s_alias_view) / GD_PAGE;
        return 1;
    }
    return 0;
}

/* Both views of `count` pages from `first`. Under s_lock. */
static void set_prot(size_t first, size_t count, DWORD prot)
{
    DWORD old;
    static unsigned failed;

    if (!VirtualProtect(s_view + first * GD_PAGE, count * GD_PAGE, prot, &old) && failed++ < 20)
        fprintf(stderr, "  [DIRTY] VirtualProtect(%s) of pages %zX..%zX failed (error %lu)\n",
                prot == PAGE_READONLY ? "read-only" : "writable", first, first + count - 1,
                GetLastError());
    if (s_alias_view && first < s_alias_pages) {
        size_t c = count < s_alias_pages - first ? count : s_alias_pages - first;
        if (!VirtualProtect(s_alias_view + first * GD_PAGE, c * GD_PAGE, prot, &old) && failed++ < 20)
            fprintf(stderr, "  [DIRTY] VirtualProtect(%s) of alias pages %zX..%zX failed (error %lu)\n",
                    prot == PAGE_READONLY ? "read-only" : "writable", first, first + c - 1,
                    GetLastError());
    }
}

/* Unprotect the protected pages among [a, b] and count every page in it as
 * written. Under s_lock. */
static void mark_written(size_t a, size_t b)
{
    size_t i = a, j;

    while (i <= b) {
        InterlockedIncrement(&s_gen[i]);
        if (!s_prot[i]) {
            i++;
            continue;
        }
        for (j = i; j <= b && s_prot[j]; j++) {
            s_prot[j] = 0;
            if (j > i)
                InterlockedIncrement(&s_gen[j]);
        }
        set_prot(i, j - i, PAGE_READWRITE);
        i = j;
    }
    InterlockedIncrement(&s_epoch);             /* after the generations */
    trace("written", a, b);
}

/* The title wrote to each of [a, b] itself. Before mark_written(), under s_lock. */
static void mark_wrote(size_t a, size_t b)
{
    for (; a <= b; a++) {
        InterlockedIncrement(&s_wrote[a]);
        s_alone[a] = 0;
    }
}

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *x)
{
    const EXCEPTION_RECORD *r = x->ExceptionRecord;
    MEMORY_BASIC_INFORMATION mbi;
    const void *at;
    size_t a, b;

    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2
        || r->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    at = (const void *)r->ExceptionInformation[1];
    if (!page_range(at, 1, &a, &b))
        return EXCEPTION_CONTINUE_SEARCH;
    AcquireSRWLockExclusive(&s_lock);
    if (s_prot[a]) {
        /* A title writing a buffer front to back (a decompressor, a copy into
         * memory that held last level's textures) faults once a page: 2800
         * faults in one frame cost Forza ~190 ms while loading. A fault on the
         * page after the last one unprotects a window that doubles each time
         * (2, 4 ... 256 pages); the pages it frees count as written, so a
         * watcher only rechecks more than it had to. */
        static size_t last = (size_t)-1, run = 1;
        size_t end;
        run = (last != (size_t)-1 && a >= last && a <= last + 2) ? (run < 256 ? run * 2 : 256) : 1;
        for (end = a; end < a + run - 1 && end + 1 < s_pages && !s_alone[end + 1]; end++)
            ;
        if (s_tr_lo != (size_t)-1 && a >= s_tr_lo && a <= s_tr_hi)
            fprintf(stderr, "  [DIRTY] fault at host code %p\n", r->ExceptionAddress);
        mark_wrote(a, a);
        mark_written(a, end);
        last = end;
        s_faults++;
        ReleaseSRWLockExclusive(&s_lock);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    /* Not protected by us now: another thread unprotected it first (retry),
     * or the page is read-only for some other reason (not ours). Decided
     * under the lock: queried after releasing it, a watcher could protect the
     * page again in between, and the write was passed on as a crash although
     * a retry would have faulted back here and been handled. */
    {
        int writable = VirtualQuery(at, &mbi, sizeof mbi)
                       && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
        ReleaseSRWLockExclusive(&s_lock);
        return writable ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
}

static void tables_free(void)
{
    free((void *)s_gen); free((void *)s_wrote); free(s_prot); free(s_alone);
    s_gen = s_wrote = NULL; s_prot = s_alone = NULL;
}

int guest_dirty_init(void *host, size_t bytes, void *alias, size_t alias_bytes)
{
    const char *e = getenv("RECOMP_GUEST_DIRTY");

    if (s_gen || !host || bytes < GD_PAGE || (e && e[0] == '0'))
        return s_gen != NULL;
    s_pages = bytes / GD_PAGE;
    s_gen = (volatile LONG *)calloc(s_pages, sizeof *s_gen);
    s_wrote = (volatile LONG *)calloc(s_pages, sizeof *s_wrote);
    s_prot = (uint8_t *)calloc(s_pages, 1);
    s_alone = (uint8_t *)calloc(s_pages, 1);
    if (!s_gen || !s_wrote || !s_prot || !s_alone) {
        tables_free();
        return 0;
    }
    s_view = (uint8_t *)host;
    s_alias_view = (uint8_t *)alias;
    s_alias_pages = alias ? alias_bytes / GD_PAGE : 0;
    if (s_alias_pages > s_pages)
        s_alias_pages = s_pages;
    {
        const char *t = getenv("RECOMP_DIRTY_TRACE");
        unsigned long lo, hi;
        if (t && sscanf(t, "%lx-%lx", &lo, &hi) == 2 && hi >= lo) {
            s_tr_lo = (lo & 0x0FFFFFFFul) / GD_PAGE;
            s_tr_hi = (hi & 0x0FFFFFFFul) / GD_PAGE;
        }
    }
    s_veh = AddVectoredExceptionHandler(1, on_fault);
    if (!s_veh) {
        tables_free();
        return 0;
    }
    fprintf(stderr, "  [DIRTY] write tracking on %zu KB of GPU-visible memory%s\n",
            bytes >> 10, alias ? " (and its alias)" : "");
    return 1;
}

void guest_dirty_shutdown(void)
{
    size_t i;

    if (!s_gen)
        return;
    AcquireSRWLockExclusive(&s_lock);
    for (i = 0; i < s_pages; i++)
        if (s_prot[i]) {
            s_prot[i] = 0;
            set_prot(i, 1, PAGE_READWRITE);
        }
    ReleaseSRWLockExclusive(&s_lock);
    if (s_veh)
        RemoveVectoredExceptionHandler(s_veh);
    s_veh = NULL;
    tables_free();
    s_view = s_alias_view = NULL;
    s_pages = s_alias_pages = 0;
}

static uint64_t signature(size_t a, size_t b)
{
    uint64_t sum = 0;
    size_t i;

    for (i = a; i <= b; i++)
        sum += (uint32_t)s_gen[i];
    return sum;
}

/* Protect the unprotected pages among [a, b]. Under s_lock. */
static void protect_pages(size_t a, size_t b)
{
    size_t i, j;

    for (i = a; i <= b; i = j) {
        if (s_prot[i]) {
            j = i + 1;
            continue;
        }
        for (j = i; j <= b && !s_prot[j]; j++)
            s_prot[j] = 1;
        set_prot(i, j - i, PAGE_READONLY);
        trace("protected", i, j - 1);
    }
}

int guest_dirty_watch(const void *p, size_t n, uint64_t *sig)
{
    size_t a, b;
    uint64_t sum;

    if (!page_range(p, n, &a, &b))
        return 0;
    /* Both under the lock the fault handler counts a write under. Were it
     * released in between, a write could fault there: its new generation would
     * be in the signature while the store itself, now to a writable page, is
     * still to come, and no one would ever be told of it. */
    AcquireSRWLockExclusive(&s_lock);
    protect_pages(a, b);
    sum = signature(a, b);
    ReleaseSRWLockExclusive(&s_lock);
    *sig = sum;                         /* may itself lie in a watched page */
    return 1;
}

int guest_dirty_page_range(const void *p, size_t n, size_t *first, size_t *last,
                           size_t *offset)
{
    const uint8_t *q = (const uint8_t *)p;

    if (!page_range(p, n, first, last))
        return 0;
    *offset = q >= s_view && q < s_view + s_pages * GD_PAGE ? (size_t)(q - s_view)
                                                             : (size_t)(q - s_alias_view);
    return 1;
}

uint32_t guest_dirty_page_gen(size_t page)
{
    return page < s_pages ? (uint32_t)s_gen[page] : 0;
}

uint32_t guest_dirty_page_wrote(size_t page)
{
    return page < s_pages ? (uint32_t)s_wrote[page] : 0;
}

void guest_dirty_alone(size_t first, size_t last)
{
    if (!s_gen || first > last || last >= s_pages)
        return;
    AcquireSRWLockExclusive(&s_lock);
    memset(s_alone + first, 1, last - first + 1);
    ReleaseSRWLockExclusive(&s_lock);
}

void guest_dirty_watch_pages(size_t first, size_t last)
{
    if (!s_gen || first > last || last >= s_pages)
        return;
    AcquireSRWLockExclusive(&s_lock);
    protect_pages(first, last);
    ReleaseSRWLockExclusive(&s_lock);
}

const uint8_t *guest_dirty_base(void)
{
    return s_view;
}

size_t guest_dirty_size(void)
{
    return s_gen ? s_pages * GD_PAGE : 0;
}

int guest_dirty_changed(const void *p, size_t n, uint64_t sig)
{
    size_t a, b;

    if (!page_range(p, n, &a, &b))
        return 1;
    return signature(a, b) != sig;
}

static void touch(void *p, size_t n, int own)
{
    size_t a, b;

    if (!page_range(p, n, &a, &b))
        return;
    AcquireSRWLockExclusive(&s_lock);
    trace(own ? "touch of our own" : "touch", a, b);
    if (!own)
        mark_wrote(a, b);
    mark_written(a, b);
    ReleaseSRWLockExclusive(&s_lock);
}

void guest_dirty_touch(void *p, size_t n) { touch(p, n, 0); }
void guest_dirty_touch_own(void *p, size_t n) { touch(p, n, 1); }

int guest_dirty_protect(void *p, size_t n, uint32_t prot, uint32_t *old)
{
    size_t a, b;
    DWORD was = 0;
    int ok, tracked = page_range(p, n, &a, &b);

    if (tracked) {
        AcquireSRWLockExclusive(&s_lock);
        trace("title protects", a, b);
        mark_written(a, b);
    }
    ok = VirtualProtect(p, n, (DWORD)prot, &was) != 0;
    if (tracked)
        ReleaseSRWLockExclusive(&s_lock);
    if (ok && old)
        *old = (uint32_t)was;
    return ok;
}

uint32_t guest_dirty_epoch(void)
{
    return (uint32_t)s_epoch;
}

uint64_t guest_dirty_faults(void)
{
    return (uint64_t)s_faults;
}

unsigned guest_dirty_page_state(size_t page)
{
    MEMORY_BASIC_INFORMATION mbi;
    unsigned st = 0;

    if (page >= s_pages)
        return 0;
    if (s_prot[page])
        st |= 1;
    if (VirtualQuery(s_view + page * GD_PAGE, &mbi, sizeof mbi)
            && (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
        st |= 2;
    return st;
}

#else /* !_WIN32: no tracking, callers compare bytes */

#include "../platform/win32_compat.h"

int guest_dirty_init(void *host, size_t bytes, void *alias, size_t alias_bytes)
{
    (void)host; (void)bytes; (void)alias; (void)alias_bytes;
    return 0;
}
void guest_dirty_shutdown(void) {}
int guest_dirty_watch(const void *p, size_t n, uint64_t *sig)
{
    (void)p; (void)n; (void)sig;
    return 0;
}
int guest_dirty_changed(const void *p, size_t n, uint64_t sig)
{
    (void)p; (void)n; (void)sig;
    return 1;
}
void guest_dirty_touch(void *p, size_t n) { (void)p; (void)n; }
void guest_dirty_touch_own(void *p, size_t n) { (void)p; (void)n; }
int guest_dirty_protect(void *p, size_t n, uint32_t prot, uint32_t *old)
{
    DWORD was = 0;
    int ok = VirtualProtect(p, n, (DWORD)prot, &was) != 0;

    if (ok && old)
        *old = (uint32_t)was;
    return ok;
}
int guest_dirty_page_range(const void *p, size_t n, size_t *first, size_t *last,
                           size_t *offset)
{
    (void)p; (void)n; (void)first; (void)last; (void)offset;
    return 0;
}
uint32_t guest_dirty_page_gen(size_t page) { (void)page; return 0; }
uint32_t guest_dirty_page_wrote(size_t page) { (void)page; return 0; }
void guest_dirty_alone(size_t first, size_t last) { (void)first; (void)last; }
void guest_dirty_watch_pages(size_t first, size_t last) { (void)first; (void)last; }
const uint8_t *guest_dirty_base(void) { return NULL; }
size_t guest_dirty_size(void) { return 0; }
uint32_t guest_dirty_epoch(void) { return 0; }
uint64_t guest_dirty_faults(void) { return 0; }
unsigned guest_dirty_page_state(size_t page) { (void)page; return 0; }

#endif
