/* guest_dirty: page-protection write tracking over a memory window and an
 * alias view of the same pages, as the contiguous window and the tiled
 * aperture are. */
#include <windows.h>
#include <stdio.h>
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
    if (!s_fail)
        printf("guest_dirty: page write tracking over two views: ok\n");
    return s_fail;
}
