/* A cache is kept only when the run before ended in order and nothing changed. */
#include "cache_keep.h"
#include <windows.h>
#include <stdio.h>

static int s_fail;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); s_fail = 1; } } while (0)
#define SCRATCH "Replay_;+Marker"

static wchar_t s_root[MAX_PATH];

static HANDLE put(const wchar_t *rel, const char *text)
{
    wchar_t p[MAX_PATH];
    HANDLE h;
    DWORD n;
    swprintf_s(p, MAX_PATH, L"%s\\%s", s_root, rel);
    h = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(h, text, (DWORD)strlen(text), &n, NULL);
    return h;
}

static int there(const wchar_t *rel)
{
    wchar_t p[MAX_PATH];
    swprintf_s(p, MAX_PATH, L"%s\\%s", s_root, rel);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

int wmain(int argc, wchar_t **argv)
{
    static const wchar_t *dirs[] = { L"", L"\\Partition3", L"\\Partition4", L"\\Partition4\\sub", L"\\Partition5" };
    wchar_t p[MAX_PATH];
    HANDLE h, r;
    int i;

    if (argc < 2)
        return 2;
    GetFullPathNameW(argv[1], MAX_PATH, s_root, NULL);
    for (i = 0; i < 5; i++) {
        swprintf_s(p, MAX_PATH, L"%s%s", s_root, dirs[i]);
        CreateDirectoryW(p, NULL);
    }
    swprintf_s(p, MAX_PATH, L"%s\\kept.txt", s_root);
    DeleteFileW(p);
    CloseHandle(put(L"Partition4\\a.cab", "one"));
    CloseHandle(put(L"Partition4\\sub\\b.res", "two"));

    CHECK(!cache_keep_take(s_root, "t", SCRATCH), "no list: not kept");
    CHECK(cache_keep_write(s_root, "t", SCRATCH), "a run ends in order");
    CHECK(cache_keep_take(s_root, "t", SCRATCH), "and the next one keeps the cache");
    CHECK(!cache_keep_take(s_root, "t", SCRATCH), "once: a run that crashes leaves no list");

    cache_keep_write(s_root, "t", SCRATCH);
    CHECK(!cache_keep_take(s_root, "other", SCRATCH), "copies of another title's data");

    cache_keep_write(s_root, "t", SCRATCH);
    CloseHandle(put(L"Partition4\\sub\\b.res", "twoo"));
    CHECK(!cache_keep_take(s_root, "t", SCRATCH), "another program changed a file");

    cache_keep_write(s_root, "t", SCRATCH);
    CloseHandle(put(L"Partition5\\new", "x"));
    CHECK(!cache_keep_take(s_root, "t", SCRATCH), "or added one");

    h = put(L"Partition5\\half.res", "hal");
    CHECK(!cache_keep_write(s_root, "t", SCRATCH), "a copy under way");
    CloseHandle(h);
    CHECK(cache_keep_write(s_root, "t", SCRATCH) && cache_keep_take(s_root, "t", SCRATCH), "finished");

    swprintf_s(p, MAX_PATH, L"%s\\Partition4\\a.cab", s_root);
    r = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    h = put(L"Partition4\\Replay_1.frs", "rec");
    CHECK(cache_keep_write(s_root, "t", SCRATCH), "open for reading, and a scratch file, are no obstacle");
    CloseHandle(h);
    CloseHandle(r);
    CHECK(cache_keep_take(s_root, "t", SCRATCH) && !there(L"Partition4\\Replay_1.frs")
          && there(L"Partition4\\a.cab"), "the scratch file goes, the rest stays");

    h = put(L"Partition5\\Marker1.dat", "a");
    CHECK(cache_keep_write(s_root, "t", SCRATCH), "a marker that is always open");
    CloseHandle(h);
    CloseHandle(put(L"Partition5\\Marker1.dat", "b"));
    CHECK(cache_keep_take(s_root, "t", SCRATCH) && there(L"Partition5\\Marker1.dat"), "stays");

    xbox_cache_doubt();
    CHECK(!cache_keep_write(s_root, "t", SCRATCH), "the title met bad data");
    printf(s_fail ? "FAILED\n" : "PASS\n");
    return s_fail;
}
