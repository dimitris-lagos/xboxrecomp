/* guest_dirty: page-protection write tracking over a memory window and an
 * alias view of the same pages, as the contiguous window and the tiled
 * aperture are. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest_dirty.h"

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

typedef struct {
    volatile uint8_t *p;
    volatile LONG stop;
    volatile LONG *escaped;
    LONG writes;
} StressArgs;

static DWORD WINAPI stress_writer(LPVOID arg)
{
    StressArgs *s = (StressArgs *)arg;
    uint8_t v = 0;

    while (!s->stop) {
        __try {
            s->p[(v * 61u) & 4095u] = v;
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            InterlockedIncrement(s->escaped);
        }
        v++;
        s->writes++;
    }
    return 0;
}

/* A write that faults while a watcher is between protecting its page and
 * remembering the page's generation. The handler has counted the write and
 * unprotected the page, the store itself is still to come: the watcher reads
 * the old bytes, and has to be told of the store afterwards. The writer is
 * held right there, after the handler, by a vectored continue handler. The
 * written page is the last of a long range, whose signature takes longer to
 * add up than the fault to arrive: the interval is hit nearly every round. */
#define LONG_PAGES 65536u
static DWORD s_writer;
static HANDLE s_store;                  /* the pending store may go on */
static volatile uint32_t *s_word;
static volatile LONG s_stop, s_held;

/* One turn of a wait that has begun at `since`. A minute is far more than any
 * takes: the other thread will not come, and the test ends instead of hanging. */
static void turn(ULONGLONG since, const char *what)
{
    if (GetTickCount64() - since > 60000) {
        printf("FAIL: %s\n", what);
        exit(1);
    }
    YieldProcessor();
}

static LONG CALLBACK hold_store(EXCEPTION_POINTERS *x)
{
    (void)x;
    if (GetCurrentThreadId() == s_writer) {
        InterlockedExchange(&s_held, 1);
        WaitForSingleObject(s_store, INFINITE);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI word_writer(LPVOID arg)
{
    uint32_t v = 0;
    (void)arg;
    while (!s_stop)
        *s_word = ++v;
    return 0;
}

/* `pages`: with guest_dirty_page_gen and guest_dirty_watch_pages, as a mirror
 * of the memory does it. Returns the writes nobody was told of. */
static int missed_writes(uint8_t *mem, int pages)
{
    PVOID veh = AddVectoredContinueHandler(1, hold_store);
    int round, missed = 0;
    HANDLE t;

    s_word = (volatile uint32_t *)(mem + (LONG_PAGES - 1) * (size_t)4096);
    s_store = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_stop = s_held = 0;
    t = CreateThread(NULL, 0, word_writer, NULL, CREATE_SUSPENDED, &s_writer);
    if (!veh || !s_store || !t || ResumeThread(t) == (DWORD)-1) {
        printf("FAIL: no writer thread to hold\n");
        exit(1);                                /* the rounds would wait for it for good */
    }
    for (round = 0; round < 200; round++) {
        uint64_t sig = 0;
        uint32_t gen = 0, was;
        ULONGLONG since = GetTickCount64();
        if (pages) {
            gen = guest_dirty_page_gen(LONG_PAGES - 1);
            guest_dirty_watch_pages(0, LONG_PAGES - 1);
        } else if (!guest_dirty_watch(mem, LONG_PAGES * (size_t)4096, &sig)) {
            printf("FAIL: the range is not watched\n");
            exit(1);
        }
        was = *s_word;                          /* what the watcher keeps */
        while (!s_held)                         /* the write has faulted by now, or will */
            turn(since, "the write to a watched page never faulted");
        InterlockedExchange(&s_held, 0);
        SetEvent(s_store);
        while (*s_word == was)                  /* the store lands */
            turn(since, "the held store never landed");
        if (pages ? guest_dirty_page_gen(LONG_PAGES - 1) == gen
                  : !guest_dirty_changed(mem, LONG_PAGES * (size_t)4096, sig))
            missed++;
    }
    InterlockedExchange(&s_stop, 1);
    SetEvent(s_store);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    CloseHandle(s_store);
    RemoveVectoredContinueHandler(veh);
    return missed;
}

/* The pages opened ahead of a writer count as written, not as the title's; one asked for
 * alone is not opened ahead, until it is written. Our own writes are not the title's. */
static void opened_ahead(uint8_t *mem)
{
    uint32_t gen[16], wrote[16], i;

    for (i = 0; i < 16; i++) {
        gen[i] = guest_dirty_page_gen(i + 32);
        wrote[i] = guest_dirty_page_wrote(i + 32);
    }
    guest_dirty_watch_pages(32, 47);
    guest_dirty_alone(36, 39);
    for (i = 0; i < 7; i++)
        mem[(32 + i) * 4096u] = 1;              /* to 38: 32, 33, 34 ... */
    for (i = 0; i < 16; i++) {
        int sure = i == 0 || i == 1 || i == 3 || (i >= 4 && i <= 6);

        CHECK(guest_dirty_page_wrote(i + 32) - wrote[i] == (uint32_t)sure);
        CHECK(guest_dirty_page_gen(i + 32) - gen[i] == (uint32_t)(i <= 6));
    }
    guest_dirty_watch_pages(32, 47);
    guest_dirty_touch_own(mem + 32 * 4096u, 4096);
    CHECK(guest_dirty_page_gen(32) - gen[0] == 2 && guest_dirty_page_wrote(32) - wrote[0] == 1);
    guest_dirty_touch(mem + 32 * 4096u, 4096);
    CHECK(guest_dirty_page_gen(32) - gen[0] == 3 && guest_dirty_page_wrote(32) - wrote[0] == 2);
}

/* The title protects a page while a watcher takes it: whichever is last, the
 * page must not be left writable and counted as watched, for then no write to
 * it is seen again. Returns the rounds that left it so. */
static volatile LONG s_go, s_done;

static DWORD WINAPI protector(LPVOID page)
{
    LONG seen = 0;
    for (;;) {
        while (s_go == seen)
            YieldProcessor();
        seen = s_go;
        if (seen < 0)
            return 0;
        if (!guest_dirty_protect(page, 4096, PAGE_READWRITE, NULL))
            printf("FAIL: guest_dirty_protect\n"), s_fail = 1;
        InterlockedExchange(&s_done, seen);
    }
}

static int lost_watches(uint8_t *mem)
{
    HANDLE t = CreateThread(NULL, 0, protector, mem, 0, NULL);
    int round, lost = 0;

    if (!t) {
        printf("FAIL: no protecting thread\n");
        exit(1);
    }
    for (round = 1; round <= 20000; round++) {
        ULONGLONG since = GetTickCount64();
        InterlockedExchange(&s_go, round);
        while (s_done != round) {
            guest_dirty_watch_pages(0, 0);
            turn(since, "the protecting thread never came back");
        }
        lost += guest_dirty_page_state(0) == 3;
    }
    InterlockedExchange(&s_go, -1);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    return lost;
}

int main(void)
{
    const size_t bytes = 16 * 4096;
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)bytes, NULL);
    volatile uint8_t *a, *b;
    uint64_t s1, s2, s3;
    uint8_t other[64];

    CHECK(map != NULL);
    a = (volatile uint8_t *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    b = (volatile uint8_t *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    CHECK(a && b);
    if (!a || !b)
        return 1;

    /* Not initialised: nothing is trackable. */
    CHECK(!guest_dirty_watch((void *)(a + 4096), 4096, &s1));
    CHECK(guest_dirty_changed((void *)(a + 4096), 4096, 0));

    CHECK(guest_dirty_init((void *)a, bytes, (void *)b, bytes));

    /* Outside the window: not trackable, always "changed". */
    CHECK(!guest_dirty_watch(other, sizeof other, &s1));
    CHECK(guest_dirty_changed(other, sizeof other, 0));

    /* Watched, unwritten: the signature holds; reading does not count. */
    CHECK(guest_dirty_watch((void *)(a + 4096), 2 * 4096, &s1));
    CHECK(a[4096] == 0 && b[2 * 4096 + 5] == 0);
    CHECK(!guest_dirty_changed((void *)(a + 4096), 2 * 4096, s1));
    CHECK(guest_dirty_faults() == 0);

    /* A write through the alias view is seen, once: the page is writable
     * again until it is watched anew. */
    b[2 * 4096 + 7] = 0x5A;
    CHECK(a[2 * 4096 + 7] == 0x5A);
    CHECK(guest_dirty_changed((void *)(a + 4096), 2 * 4096, s1));
    CHECK(guest_dirty_faults() == 1);
    b[2 * 4096 + 8] = 0x5B;
    CHECK(guest_dirty_faults() == 1);

    /* Another range sharing no page is unaffected; one sharing it sees it. */
    CHECK(guest_dirty_watch((void *)(a + 8 * 4096), 4096, &s2));
    a[3 * 4096] = 1;                                  /* unwatched page: no fault */
    CHECK(guest_dirty_faults() == 1);
    CHECK(!guest_dirty_changed((void *)(a + 8 * 4096), 4096, s2));

    /* Re-watching protects again; the next write moves the signature again,
     * also through the other view and also across a page boundary. */
    CHECK(guest_dirty_watch((void *)(b + 4096), 2 * 4096, &s3));
    CHECK(s3 != s1);
    CHECK(!guest_dirty_changed((void *)(a + 4096), 2 * 4096, s3));
    memset((void *)(a + 2 * 4096 - 2), 0x77, 4);      /* spans pages 1 and 2 */
    CHECK(b[2 * 4096 + 1] == 0x77 && b[2 * 4096 - 2] == 0x77);
    CHECK(guest_dirty_changed((void *)(b + 4096), 2 * 4096, s3));
    CHECK(guest_dirty_faults() == 3);

    /* A host ReadFile into a watched page fails rather than faulting, which
     * is why the kernel touches the buffer first. */
    {
        char path[MAX_PATH], dir[MAX_PATH];
        HANDLE f;
        DWORD got = 0;
        BOOL ok;
        static const char text[] = "guest_dirty";
        GetTempPathA(sizeof dir, dir);
        GetTempFileNameA(dir, "gdt", 0, path);
        f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_FLAG_DELETE_ON_CLOSE, NULL);
        CHECK(f != INVALID_HANDLE_VALUE);
        WriteFile(f, text, sizeof text, &got, NULL);
        CHECK(guest_dirty_watch((void *)(a + 5 * 4096), 4096, &s1));
        SetFilePointer(f, 0, NULL, FILE_BEGIN);
        ok = ReadFile(f, (void *)(a + 5 * 4096), sizeof text, &got, NULL);
        CHECK(!ok && GetLastError() == ERROR_NOACCESS);
        guest_dirty_touch((void *)(a + 5 * 4096), sizeof text);
        CHECK(guest_dirty_changed((void *)(a + 5 * 4096), 4096, s1));
        SetFilePointer(f, 0, NULL, FILE_BEGIN);
        ok = ReadFile(f, (void *)(a + 5 * 4096), sizeof text, &got, NULL);
        CHECK(ok && got == sizeof text && memcmp((const void *)(a + 5 * 4096), text, sizeof text) == 0);
        CloseHandle(f);
    }

    /* A writer and a watcher on one page at once, as the title's thread and
     * the GPU thread are: every write must land, however the watcher's
     * re-protection interleaves with the fault handling. A write the handler
     * passed on as not its own reaches the writer's __except here (in the
     * game, the crash handler). */
    {
        HANDLE t;
        volatile LONG escaped = 0;
        StressArgs args;
        DWORD until;
        args.p = a + 10 * 4096;
        args.stop = 0;
        args.escaped = &escaped;
        args.writes = 0;
        t = CreateThread(NULL, 0, stress_writer, &args, 0, NULL);
        CHECK(t != NULL);
        until = GetTickCount() + 1500;
        while (GetTickCount() < until)
            guest_dirty_watch((void *)(a + 10 * 4096), 4096, &s1);
        InterlockedExchange(&args.stop, 1);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        CHECK(args.writes > 0);
        CHECK(escaped == 0);
        if (escaped)
            printf("  %ld of %ld writes escaped the handler\n", (long)escaped, (long)args.writes);
    }

    /* A write fault outside the window is not swallowed. */
    {
        DWORD old;
        static __declspec(align(4096)) uint8_t page[4096];
        int faulted = 0;
        VirtualProtect(page, sizeof page, PAGE_READONLY, &old);
        __try {
            ((volatile uint8_t *)page)[0] = 1;
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            faulted = 1;
        }
        VirtualProtect(page, sizeof page, old, &old);
        CHECK(faulted);
    }

    guest_dirty_shutdown();
    a[4096] = 3;                                      /* writable again everywhere */
    CHECK(!guest_dirty_watch((void *)(a + 4096), 4096, &s1));
    UnmapViewOfFile((void *)a);
    UnmapViewOfFile((void *)b);
    CloseHandle(map);

    {
        uint8_t *mem = (uint8_t *)VirtualAlloc(NULL, LONG_PAGES * (size_t)4096,
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        int missed[2], lost;
        uint64_t sum = 0;
        uint32_t old = 0;
        if (!mem || !guest_dirty_init(mem, LONG_PAGES * (size_t)4096, NULL, 0)) {
            printf("FAIL: no write tracking\n");
            return 1;
        }
        /* The signature may be kept in the watched range itself; storing it
         * is a write like any other. */
        CHECK(guest_dirty_watch(mem, 4096, (uint64_t *)mem));
        memcpy(&sum, mem, sizeof sum);
        CHECK(guest_dirty_changed(mem, 4096, sum));

        /* The title's own protection counts as a write, and stays. */
        CHECK(guest_dirty_watch(mem, 4096, &sum));
        CHECK(guest_dirty_protect(mem, 4096, PAGE_READONLY, &old) && old == PAGE_READWRITE);
        CHECK(guest_dirty_changed(mem, 4096, sum) && guest_dirty_page_state(0) == 0);
        CHECK(guest_dirty_protect(mem, 4096, PAGE_READWRITE, &old) && old == PAGE_READONLY);
        CHECK(guest_dirty_page_state(0) == 2);
        opened_ahead(mem);
        lost = lost_watches(mem);
        if (lost)
            printf("  a watched page left writable in %d of 20000 rounds\n", lost);
        CHECK(lost == 0);
        missed[0] = missed_writes(mem, 0);
        missed[1] = missed_writes(mem, 1);
        if (missed[0] || missed[1])
            printf("  writes missed in 200 rounds: %d by range, %d by page\n", missed[0], missed[1]);
        CHECK(missed[0] == 0);
        CHECK(missed[1] == 0);
        guest_dirty_shutdown();
        VirtualFree(mem, 0, MEM_RELEASE);
    }
    if (!s_fail)
        printf("guest_dirty: page write tracking over two views: ok\n");
    return s_fail;
}
