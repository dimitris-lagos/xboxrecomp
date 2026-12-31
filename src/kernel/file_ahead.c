/* Files a title streams, in memory before it asks for them: see file_ahead.h. */
#include "file_ahead.h"

#ifdef _WIN32
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FILES 256
#define OPENS 16

typedef struct {
    HANDLE h;                           /* our own, open for the whole run */
    BY_HANDLE_FILE_INFORMATION id;
    int64_t size;
    uint8_t *head;
    uint32_t head_len;
    char name[64];
} StreamFile;

typedef struct {
    uint32_t token;                     /* 0: free */
    const StreamFile *file;
    uint8_t *block;                     /* the block after the last read */
    int64_t at;
    uint32_t len;
    int64_t want_at;
    uint32_t want_len;                  /* 0: nothing to fetch */
    unsigned from_memory, from_disk;
} StreamOpen;

static StreamFile s_file[FILES];
static volatile LONG s_files;           /* entries whose start is in memory */
static StreamOpen s_open[OPENS];
static CRITICAL_SECTION s_lock;
static HANDLE s_wake;
static volatile LONG s_on, s_heads_done, s_busy;
static wchar_t s_base[MAX_PATH];

static uint32_t read_at(HANDLE h, int64_t at, void *to, uint32_t n)
{
    OVERLAPPED ov;
    DWORD got = 0;

    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)at;
    ov.OffsetHigh = (DWORD)(at >> 32);
    return ReadFile(h, to, n, &got, &ov) ? got : 0;
}

/* One block a title will ask for next, if there is one; 0 when there is none. */
static int fetch_one(void)
{
    const StreamFile *f = NULL;
    uint32_t token = 0, len = 0, got;
    int64_t at = 0;
    uint8_t *b;
    int i;

    EnterCriticalSection(&s_lock);
    for (i = 0; i < OPENS && !f; i++)
        if (s_open[i].token && s_open[i].want_len) {
            f = s_open[i].file;
            token = s_open[i].token;
            at = s_open[i].want_at;
            len = s_open[i].want_len;
            s_open[i].want_len = 0;
            s_busy = 1;
        }
    LeaveCriticalSection(&s_lock);
    if (!f)
        return 0;
    if ((int64_t)len > f->size - at)
        len = (uint32_t)(f->size - at);
    b = (uint8_t *)malloc(len);
    got = b ? read_at(f->h, at, b, len) : 0;
    EnterCriticalSection(&s_lock);
    for (i = 0; i < OPENS; i++)
        if (got == len && s_open[i].token == token && s_open[i].file == f && !s_open[i].want_len) {
            uint8_t *old = s_open[i].block;
            s_open[i].block = b;
            s_open[i].at = at;
            s_open[i].len = len;
            b = old;
            break;
        }
    s_busy = 0;
    LeaveCriticalSection(&s_lock);
    free(b);
    return 1;
}

static void keep_heads(const wchar_t *dir, int below)
{
    wchar_t p[MAX_PATH];
    WIN32_FIND_DATAW d;
    HANDLE f;

    if (_snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\*", dir) < 0
        || (f = FindFirstFileW(p, &d)) == INVALID_HANDLE_VALUE)
        return;
    do {
        StreamFile *s = &s_file[s_files];
        if (d.cFileName[0] == L'.' || _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, d.cFileName) < 0)
            continue;
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (below > 0)
                keep_heads(p, below - 1);
            continue;
        }
        if (s_files >= FILES)
            break;
        s->h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (s->h == INVALID_HANDLE_VALUE)
            continue;
        s->head = NULL;
        if (GetFileInformationByHandle(s->h, &s->id)) {
            s->size = (int64_t)(((uint64_t)s->id.nFileSizeHigh << 32) | s->id.nFileSizeLow);
            s->head_len = s->size < FILE_AHEAD_HEAD ? (uint32_t)s->size : FILE_AHEAD_HEAD;
            s->head = s->head_len ? (uint8_t *)malloc(s->head_len) : NULL;
        }
        if (!s->head || read_at(s->h, 0, s->head, s->head_len) != s->head_len) {
            free(s->head);
            CloseHandle(s->h);
            continue;
        }
        _snprintf_s(s->name, sizeof s->name, _TRUNCATE, "%ls", d.cFileName);
        InterlockedIncrement(&s_files);         /* a full barrier: the entry is whole */
        while (fetch_one())
            ;
    } while (FindNextFileW(f, &d));
    FindClose(f);
}

static DWORD WINAPI ahead_thread(LPVOID arg)
{
    char list[1024], *p = list, *end;
    const DWORD t0 = GetTickCount();

    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (GetEnvironmentVariableA("RECOMP_FILE_AHEAD", list, sizeof list) >= sizeof list)
        list[0] = 0;
    for (; *p; p = end) {
        wchar_t dir[MAX_PATH];
        for (end = p; *end && *end != ';'; end++)
            ;
        if (end > p && _snwprintf_s(dir, MAX_PATH, _TRUNCATE, L"%s\\%.*hs", s_base, (int)(end - p), p) > 0)
            keep_heads(dir, 1);
        if (*end)
            end++;
    }
    fprintf(stderr, "  [AHEAD] the first %u KB of %ld files are in memory (%lu ms)\n",
            FILE_AHEAD_HEAD >> 10, (long)s_files, (unsigned long)(GetTickCount() - t0));
    InterlockedExchange(&s_heads_done, 1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    for (;;) {
        WaitForSingleObject(s_wake, INFINITE);
        while (fetch_one())
            ;
    }
}

void file_ahead_start(const wchar_t *base)
{
    char any[2];
    HANDLE t;

    if (s_on || !base || !*base || !GetEnvironmentVariableA("RECOMP_FILE_AHEAD", any, sizeof any))
        return;
    wcsncpy_s(s_base, MAX_PATH, base, _TRUNCATE);
    InitializeCriticalSection(&s_lock);
    s_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    s_on = 1;
    t = s_wake ? CreateThread(NULL, 0, ahead_thread, NULL, 0, NULL) : NULL;
    if (t)
        CloseHandle(t);
    else
        s_on = 0;
}

void file_ahead_open(uint32_t token, HANDLE h)
{
    BY_HANDLE_FILE_INFORMATION id;
    LONG n = s_files, k;
    int i;

    if (!s_on || !n || !token || !GetFileInformationByHandle(h, &id))
        return;
    for (k = 0; k < n; k++)
        if (s_file[k].id.nFileIndexLow == id.nFileIndexLow && s_file[k].id.nFileIndexHigh == id.nFileIndexHigh
            && s_file[k].id.dwVolumeSerialNumber == id.dwVolumeSerialNumber)
            break;
    if (k == n)
        return;
    file_ahead_close(token);
    EnterCriticalSection(&s_lock);
    for (i = 0; i < OPENS; i++)
        if (!s_open[i].token) {
            memset(&s_open[i], 0, sizeof s_open[i]);
            s_open[i].file = &s_file[k];
            s_open[i].token = token;
            break;
        }
    LeaveCriticalSection(&s_lock);
}

void file_ahead_close(uint32_t token)
{
    StreamOpen was;
    int i;

    if (!s_on || !token)
        return;
    memset(&was, 0, sizeof was);
    EnterCriticalSection(&s_lock);
    for (i = 0; i < OPENS; i++)
        if (s_open[i].token == token) {
            was = s_open[i];
            memset(&s_open[i], 0, sizeof s_open[i]);
        }
    LeaveCriticalSection(&s_lock);
    free(was.block);
    if (was.from_memory + was.from_disk)
        fprintf(stderr, "  [AHEAD] %s: %u reads from memory, %u from the disk\n",
                was.file->name, was.from_memory, was.from_disk);
}

uint32_t file_ahead_read(uint32_t token, int64_t offset, uint32_t length, void *to)
{
    const StreamFile *f;
    uint8_t *block = NULL;
    uint32_t n;
    int i;

    if (!s_on || !token || !length || offset < 0)
        return 0;
    EnterCriticalSection(&s_lock);
    for (i = 0; i < OPENS && s_open[i].token != token; i++)
        ;
    if (i == OPENS || offset >= s_open[i].file->size) {
        LeaveCriticalSection(&s_lock);
        return 0;
    }
    f = s_open[i].file;
    n = (int64_t)length < f->size - offset ? length : (uint32_t)(f->size - offset);
    if (s_open[i].block && offset == s_open[i].at && n <= s_open[i].len) {
        block = s_open[i].block;                /* taken out: used once */
        s_open[i].block = NULL;
    } else if (offset + n > f->head_len) {
        n = 0;
    }
    if (n) s_open[i].from_memory++;
    else   s_open[i].from_disk++;
    /* the block after this one, unless the kept start holds it */
    {
        const int64_t next = offset + length;
        const int64_t last = next + length < f->size ? next + length : f->size;
        if (next < f->size && last > f->head_len) {
            s_open[i].want_at = next;
            s_open[i].want_len = length;
            SetEvent(s_wake);
        }
    }
    LeaveCriticalSection(&s_lock);
    /* Outside the lock: the title's page may be watched, and the first write
     * then runs the watcher's handler. */
    if (n)
        memcpy(to, block ? block : f->head + offset, n);
    free(block);
    return n;
}

int file_ahead_idle(void)
{
    int i, idle;

    if (!s_on)
        return 1;
    EnterCriticalSection(&s_lock);
    idle = s_heads_done && !s_busy;
    for (i = 0; i < OPENS; i++)
        if (s_open[i].token && s_open[i].want_len)
            idle = 0;
    LeaveCriticalSection(&s_lock);
    return idle;
}
#else
typedef int file_ahead_is_for_windows;
#endif
