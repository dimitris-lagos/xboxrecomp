/* cache_keep.c -- see cache_keep.h. */
#include "cache_keep.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile long s_doubt;

void xbox_cache_doubt(void)
{
    s_doubt = 1;
}

#ifndef _WIN32

void xbox_cache_leave(void) {}

#else
#include <windows.h>

typedef struct {
    char  *text;
    size_t len, size;
    int    bad;             /* no list can be made: why is on stderr */
    int    leaving;         /* look for open writers, not for scratch files to delete */
    const char *scratch;
} Listing;

static void add(Listing *l, const char *s)
{
    size_t n = strlen(s);
    if (l->len + n + 1 > l->size) {
        size_t size = (l->len + n + 1) * 2;
        char *t = (char *)realloc(l->text, size);
        if (!t) {
            l->bad = 1;
            return;
        }
        l->text = t;
        l->size = size;
    }
    memcpy(l->text + l->len, s, n + 1);
    l->len += n;
}

/* 0 not in the list of name beginnings, 1 to be deleted, 2 to stay ('+'). */
static int is_scratch(const char *list, const char *name)
{
    while (list && *list) {
        size_t n = strcspn(list, ";");
        const int stays = *list == '+';
        if (n > (size_t)stays && _strnicmp(name, list + stays, n - stays) == 0)
            return 1 + stays;
        list += n + (list[n] == ';');
    }
    return 0;
}

static void list_tree(Listing *l, const wchar_t *dir, int depth)
{
    wchar_t path[MAX_PATH];
    char name[MAX_PATH * 3], line[MAX_PATH * 3 + 64];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int k;

    if (depth > 32 || _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\*", dir) < 0) {
        l->bad = 1;
        return;
    }
    h = FindFirstFileW(path, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName) < 0
            || !WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL)) {
            l->bad = 1;
            break;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            snprintf(line, sizeof line, "dir %s\n", name);
            add(l, line);
            list_tree(l, path, depth + 1);
            add(l, "end\n");
            continue;
        }
        k = is_scratch(l->scratch, name);
        if (k == 1) {
            if (!l->leaving && !DeleteFileW(path))
                l->bad = 1;
            continue;
        }
        if (k == 2) {
            snprintf(line, sizeof line, "open %s\n", name);   /* the folder has its size late */
            add(l, line);
            continue;
        }
        if (l->leaving) {
            /* Refused while anyone has it open for writing: half a copy. */
            HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                   OPEN_EXISTING, 0, NULL);
            BY_HANDLE_FILE_INFORMATION bi;
            if (f == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(f, &bi)) {
                fprintf(stderr, "  [CACHE] %s is still being written (error %lu)\n", name, GetLastError());
                l->bad = 1;
                if (f != INVALID_HANDLE_VALUE)
                    CloseHandle(f);
                continue;               /* name them all */
            }
            CloseHandle(f);
            /* the folder's entry may be older than the file */
            fd.nFileSizeHigh = bi.nFileSizeHigh;
            fd.nFileSizeLow = bi.nFileSizeLow;
            fd.ftLastWriteTime = bi.ftLastWriteTime;
        }
        snprintf(line, sizeof line, "%08lX%08lX %08lX%08lX %s\n", fd.nFileSizeHigh, fd.nFileSizeLow,
                 fd.ftLastWriteTime.dwHighDateTime, fd.ftLastWriteTime.dwLowDateTime, name);
        add(l, line);
    } while ((!l->bad || l->leaving) && FindNextFileW(h, &fd));
    FindClose(h);
}

static char *listing(const wchar_t *root, const char *tag, const char *scratch, int leaving)
{
    Listing l;
    int p;
    memset(&l, 0, sizeof l);
    l.leaving = leaving;
    l.scratch = scratch;
    add(&l, "cache 1 ");
    add(&l, tag ? tag : "");
    add(&l, "\n");
    for (p = 3; p <= 5; p++) {
        wchar_t dir[MAX_PATH];
        char line[32];
        if (_snwprintf_s(dir, MAX_PATH, _TRUNCATE, L"%s\\Partition%d", root, p) < 0) {
            l.bad = 1;
            break;
        }
        snprintf(line, sizeof line, "Partition%d\n", p);
        add(&l, line);
        list_tree(&l, dir, 0);
    }
    if (l.bad) {
        free(l.text);
        return NULL;
    }
    return l.text;
}

static int list_path(const wchar_t *root, wchar_t *out)
{
    return _snwprintf_s(out, MAX_PATH, _TRUNCATE, L"%s\\kept.txt", root) > 0;
}

int cache_keep_take(const wchar_t *root, const char *tag, const char *scratch)
{
    wchar_t path[MAX_PATH];
    char *was = NULL, *now;
    long n = 0;
    FILE *f;
    int same;

    if (!list_path(root, path) || !(f = _wfopen(path, L"rb")))
        return 0;
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET)
        && (was = (char *)malloc((size_t)n + 1)) != NULL) {
        was[fread(was, 1, (size_t)n, f)] = 0;
    }
    fclose(f);
    if (!DeleteFileW(path)) {           /* it would vouch for this run too */
        free(was);
        return 0;
    }
    now = was ? listing(root, tag, scratch, 0) : NULL;
    same = now && !strcmp(now, was);
    if (!same)
        fprintf(stderr, "  [CACHE] the cache is not the one the last run left\n");
    free(now);
    free(was);
    return same;
}

int cache_keep_write(const wchar_t *root, const char *tag, const char *scratch)
{
    wchar_t path[MAX_PATH];
    char *now;
    FILE *f;
    int ok;

    if (s_doubt) {
        fprintf(stderr, "  [CACHE] the title reported bad data\n");
        return 0;
    }
    if (!list_path(root, path) || !(now = listing(root, tag, scratch, 1)))
        return 0;
    f = _wfopen(path, L"wb");
    ok = f != NULL && fwrite(now, 1, strlen(now), f) == strlen(now);
    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok)
        DeleteFileW(path);
    free(now);
    return ok;
}
#endif
