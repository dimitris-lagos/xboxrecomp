/*
 * Where the path layer puts a title's writes on E: (kernel_path.c).
 *
 * E: is \Device\Harddisk0\Partition1. Most of it maps to the game dir, since
 * a title may read its own assets through it, but the directories a title
 * writes -- UDATA and TDATA (saves) and CACHE (scratch) -- must land under
 * the user-data root. Burnout 3 opens E:\CACHE\LocalCache00.bin and
 * LocalCache08.bin with FILE_OPEN_IF; while CACHE fell through to the
 * Partition1 rule, every run wrote them into the user's dump. CACHE maps to
 * TitleCache, not CACHE, since Z: and Partition3-5 (the cache partitions
 * behind X:, Y: and Z:) use <save>/Cache and the two names are one folder on
 * a case-insensitive host.
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere, so
 * both forms of each rule (sub_win, sub_posix) are checked by the same cases.
 */
#ifndef _WIN32
#define _GNU_SOURCE     /* nftw, pthread_getaffinity_np under -std=c11 */
#endif
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <shellapi.h>
#else
#include <dirent.h>
#include <ftw.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#if defined(_WIN32)
#define SEP "\\"
#else
#define SEP "/"
#endif

static int failures;
static char g_root[512], g_game[600], g_save[600], g_user[600];

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void set_env(const char *k, const char *v)
{
#if defined(_WIN32)
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

static void make_dir(const char *p)
{
#if defined(_WIN32)
    CreateDirectoryA(p, NULL);
#else
    mkdir(p, 0755);
#endif
}

static int is_dir(const char *p)
{
#if defined(_WIN32)
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/* Remove the temporary root. xbox_path_init sizes five partition images in
 * the save dir (sparse, but ~2.6 GB apparent per run), so leaving it behind
 * fills /tmp or %TEMP% one run at a time. */
#if !defined(_WIN32)
static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    return remove(p);
}
#endif

static void remove_root(void)
{
    if (!g_root[0])
        return;
#if defined(_WIN32)
    {
        char from[sizeof g_root + 2];
        SHFILEOPSTRUCTA op;
        size_t n = strlen(g_root);
        memcpy(from, g_root, n);
        from[n] = from[n + 1] = '\0';      /* the list is double-NUL ended */
        memset(&op, 0, sizeof op);
        op.wFunc = FO_DELETE;
        op.pFrom = from;
        op.fFlags = FOF_NO_UI;
        SHFileOperationA(&op);
    }
#else
    nftw(g_root, rm_one, 16, FTW_DEPTH | FTW_PHYS);
#endif
}

/* Translate a guest path and return the host path as narrow text. */
static const char *host(const char *guest)
{
    static char out[MAX_PATH * 2];
    xbox_host_char buf[MAX_PATH];

    out[0] = '\0';
    if (!xbox_translate_path(guest, buf, MAX_PATH))
        return out;
#if defined(_WIN32)
    WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, (int)sizeof out, NULL, NULL);
#else
    snprintf(out, sizeof out, "%s", buf);
#endif
    /* The rules with a sub-directory join it to a remainder that keeps its
     * leading separator ("UDATA//x"); the host accepts that, so compare the
     * collapsed form. */
    {
        char *r = out, *w = out;
        for (; *r; r++)
            if (!(*r == SEP[0] && w > out && w[-1] == SEP[0]))
                *w++ = *r;
        *w = '\0';
    }
    return out;
}

static int same(const char *a, const char *b)
{
#if defined(_WIN32)
    return _stricmp(a, b) == 0;
#else
    return strcmp(a, b) == 0;
#endif
}

static int under(const char *path, const char *dir)
{
    size_t n = strlen(dir);
#if defined(_WIN32)
    if (_strnicmp(path, dir, n) != 0) return 0;
#else
    if (strncmp(path, dir, n) != 0) return 0;
#endif
    return path[n] == SEP[0];
}

/* The directory part of a host path, folded to lower case: Windows, Proton
 * and macOS treat names that differ only in case as one folder. */
static void folded_dir(const char *path, char *out, size_t n)
{
    char *slash;
    size_t i;

    snprintf(out, n, "%s", path);
    slash = strrchr(out, SEP[0]);
    if (slash) *slash = '\0';
    for (i = 0; out[i]; i++)
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] - 'A' + 'a');
}

static void expect(const char *guest, const char *want, const char *what)
{
    const char *got = host(guest);
    check(same(got, want), what);
    if (!same(got, want))
        printf("    %s\n    got  %s\n    want %s\n", guest, got, want);
}

/* With RECOMP_SAVE_DIR unset the user-data root is the save dir. */
static void test_default_root(void)
{
    char want[1200];

    printf("user-data root = save dir\n");
    set_env("RECOMP_SAVE_DIR", NULL);
    xbox_path_init(g_game, g_save);

    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "LocalCache08.bin", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\CACHE\\LocalCache08.bin", want,
           "Partition1\\CACHE goes to <save>/TitleCache");
    check(!under(host("\\Device\\Harddisk0\\Partition1\\CACHE\\LocalCache08.bin"), g_game),
          "Partition1\\CACHE is not under the game dir");

    /* E:\CACHE and the utility-drive caches share the save root here, so
     * they must differ by more than case: <save>/CACHE was <save>/Cache on
     * a case-insensitive host, and the title's files mixed with Z:'s. */
    {
        static const char *const others[][2] = {
            { "Z:\\LocalCache08.bin",                               "Z:\\"         },
            { "\\Device\\Harddisk0\\Partition3\\LocalCache08.bin", "Partition3" },
            { "\\Device\\Harddisk0\\Partition5\\LocalCache08.bin", "Partition5" },
        };
        char title[1200], other[1200], what[128];
        size_t i;
        folded_dir(host("\\Device\\Harddisk0\\Partition1\\CACHE\\LocalCache08.bin"),
                   title, sizeof title);
        for (i = 0; i < sizeof others / sizeof others[0]; i++) {
            folded_dir(host(others[i][0]), other, sizeof other);
            snprintf(what, sizeof what, "E:\\CACHE and %s are different folders, ignoring case",
                     others[i][1]);
            check(title[0] && other[0] && strcmp(title, other) != 0, what);
        }
    }
}

/* Saves only in the game dir stay there (a build before the UDATA/TDATA
 * rules put them there); the cache never does, even with a CACHE left in
 * the game dir by such a build. */
static void test_legacy_saves(void)
{
    char want[1200], dir[700];

    printf("saves left in the game dir\n");
    set_env("RECOMP_SAVE_DIR", NULL);
    snprintf(dir, sizeof dir, "%s" SEP "UDATA", g_game);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%s" SEP "TDATA", g_game);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%s" SEP "CACHE", g_game);
    make_dir(dir);
    xbox_path_init(g_game, g_save);

    snprintf(want, sizeof want, "%s" SEP "UDATA" SEP "4541005b", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b", want,
           "UDATA only in the game dir stays there");
    snprintf(want, sizeof want, "%s" SEP "TDATA" SEP "4541005b", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\TDATA\\4541005b", want,
           "TDATA only in the game dir stays there");
    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "LocalCache08.bin", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\CACHE\\LocalCache08.bin", want,
           "CACHE still goes to <save>/TitleCache");
}

/* RECOMP_SAVE_DIR moves CACHE with UDATA and TDATA. */
static void test_save_dir_root(void)
{
    char want[1200], dir[700];
    XBOX_ANSI_STRING l, t;
    const char *p;

    printf("user-data root = RECOMP_SAVE_DIR\n");
    set_env("RECOMP_SAVE_DIR", g_user);
    xbox_path_init(g_game, g_save);

    /* Burnout 3's exact spelling: lower-case "partition1". */
    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "LocalCache00.bin", g_user);
    expect("\\Device\\Harddisk0\\partition1\\CACHE\\LocalCache00.bin", want,
           "partition1\\CACHE (B3's case) goes to <user>/TitleCache");
    p = host("\\Device\\Harddisk0\\partition1\\CACHE\\LocalCache08.bin");
    check(!under(p, g_game) && !under(p, g_save), "it is under neither the game dir nor the save dir");

    /* The title opens its file with FILE_OPEN_IF, which needs the parent. */
    snprintf(dir, sizeof dir, "%s" SEP "TitleCache", g_user);
    check(is_dir(dir), "translating it made <user>/TitleCache");

    snprintf(want, sizeof want, "%s" SEP "TitleCache", g_user);
    expect("\\Device\\Harddisk0\\Partition1\\CACHE", want, "the bare CACHE directory too");
    expect("\\Device\\Harddisk0\\Partition1\\CACHE\\", want, "and with a trailing separator");

    snprintf(want, sizeof want, "%s" SEP "UDATA" SEP "4541005b" SEP "SaveMeta.xbx", g_user);
    expect("\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b\\SaveMeta.xbx", want,
           "UDATA still goes to <user>/UDATA");
    snprintf(want, sizeof want, "%s" SEP "TDATA" SEP "4541005b", g_user);
    expect("\\Device\\Harddisk0\\Partition1\\TDATA\\4541005b", want,
           "TDATA still goes to <user>/TDATA");

    /* Asset reads through E: stay in the game dir (Wreckless loads every
     * asset through z:, which it links to Partition1\). */
    snprintf(want, sizeof want, "%s" SEP "Data" SEP "x.dat", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\Data\\x.dat", want,
           "the rest of Partition1 stays in the game dir");

    l.Buffer = (PCHAR)"\\??\\Q:"; l.Length = 6; l.MaximumLength = 7;
    t.Buffer = (PCHAR)"\\Device\\Harddisk0\\Partition1\\";
    t.Length = (USHORT)strlen(t.Buffer);
    t.MaximumLength = (USHORT)(t.Length + 1);
    xbox_IoCreateSymbolicLink(&l, &t);
    snprintf(want, sizeof want, "%s" SEP "media" SEP "a.ipk", g_game);
    expect("q:\\media\\a.ipk", want, "a title link to Partition1\\ still reads the game dir");
    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "LocalCache08.bin", g_user);
    expect("q:\\CACHE\\LocalCache08.bin", want, "and its CACHE goes to <user>/TitleCache");

    check(xbox_path_tree("\\Device\\Harddisk0\\Partition1\\CACHE\\x") == XBOX_TREE_USER,
          "xbox_path_tree: CACHE is the user tree");
    check(xbox_path_tree("\\Device\\Harddisk0\\Partition1\\x") == XBOX_TREE_GAME,
          "xbox_path_tree: the rest of Partition1 is the game tree");

    /* A rule without a trailing separator needs a boundary after it, or
     * any asset name that starts with CACHE/UDATA/TDATA moved too. */
    {
        static const char *const names[][2] = {
            { "CACHEX\\a",       "CACHEX" SEP "a"      },
            { "cached.dat",      "cached.dat"          },
            { "CACHEDATA\\a.bin", "CACHEDATA" SEP "a.bin" },
            { "UDATAX\\a",       "UDATAX" SEP "a"      },
            { "TDATA2\\a",       "TDATA2" SEP "a"      },
        };
        char guest[256], what[128];
        size_t i;
        for (i = 0; i < sizeof names / sizeof names[0]; i++) {
            snprintf(guest, sizeof guest, "\\Device\\Harddisk0\\Partition1\\%s", names[i][0]);
            snprintf(want, sizeof want, "%s" SEP "%s", g_game, names[i][1]);
            snprintf(what, sizeof what, "Partition1\\%s stays in the game dir", names[i][0]);
            expect(guest, want, what);
            snprintf(what, sizeof what, "xbox_path_tree: Partition1\\%s is the game tree", names[i][0]);
            check(xbox_path_tree(guest) == XBOX_TREE_GAME, what);
        }
    }
}

/* \Device\Harddisk0\PartitionN is the raw device and opens its image file;
 * PartitionN\ is the root directory of the filesystem on it. XAPI links a
 * utility drive letter to the latter (XMountSecondaryUtilityDrive: Forza
 * Motorsport's N:), and the title opens N:\ as a directory. The trailing
 * separator used to count as the device, so the root was an image file and
 * the drive had no directory to open. */
static void test_partition_root(void)
{
    char image[1200], file[1200];
    const char *root;

    printf("partition device and partition root\n");
    xbox_path_init(g_game, g_save);

    snprintf(image, sizeof image, "%s" SEP "Partition4.img", g_save);
    expect("\\Device\\Harddisk0\\Partition4", image,
           "PartitionN with nothing below it is the device (image file)");

    root = host("\\Device\\Harddisk0\\Partition4\\");
    check(!same(root, image), "PartitionN\\ is not the device");
    check(strstr(root, ".img") == NULL, "PartitionN\\ opens no image file");
    check(under(root, g_save), "PartitionN\\ is a directory under the save dir");

    snprintf(file, sizeof file, "%s" SEP "Cache" SEP "Partition4" SEP "cars.cab", g_save);
    expect("\\Device\\Harddisk0\\Partition4\\cars.cab", file,
           "a file below PartitionN\\ is in the same tree as its root");

    /* Which partition a path is on, for the volume query. */
    check(xbox_path_partition("\\Device\\Harddisk0\\Partition4") == 4, "partition of the device");
    check(xbox_path_partition("\\Device\\Harddisk0\\Partition4\\") == 4, "partition of the root");
    check(xbox_path_partition("\\Device\\Harddisk0\\Partition4\\a\\b.cab") == 4, "partition of a file");
    check(xbox_path_partition("\\Device\\Harddisk0\\Partition45") == 0, "Partition45 is no partition");
    check(xbox_path_partition("D:\\media\\a.xpr") == 0, "D: is on no partition");

    /* The cluster size comes from the FATX header XAPI formatted the image
     * with: 128 sectors per cluster is the 64 KB XMountSecondaryUtilityDrive
     * validates against. No header, no answer (the caller keeps 16 KB). */
    {
        static const unsigned char fatx[16] = { 'F', 'A', 'T', 'X', 0x47, 0xAA, 0xF4, 0x03,
                                                0x80, 0, 0, 0, 1, 0, 0, 0 };
        FILE *f = fopen(image, "r+b");
        check(f != NULL, "Partition4.img exists after path init");
        if (f) {
            fwrite(fatx, 1, sizeof fatx, f);
            fclose(f);
        }
        check(xbox_partition_cluster_bytes(4) == 0x10000, "FATX with 128 sectors per cluster is 64 KB");
        check(xbox_partition_cluster_bytes(3) == 0, "an unformatted partition has no cluster size");
        check(xbox_partition_cluster_bytes(9) == 0, "a partition with no image has no cluster size");
    }
}

static void make_file(const char *p, const char *text)
{
    FILE *f = fopen(p, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static int exists(const char *p)
{
#if defined(_WIN32)
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return lstat(p, &st) == 0;
#endif
}

/* A directory with nothing in it (and not a missing one). */
static int dir_empty(const char *p)
{
#if defined(_WIN32)
    char pattern[700];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0;
    if (!is_dir(p)) return 0;
    snprintf(pattern, sizeof pattern, "%s\\*", p);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..")) n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n == 0;
#else
    DIR *d = opendir(p);
    struct dirent *e;
    int n = 0;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n == 0;
#endif
}

/* A directory link, the kind a user might plant in a cache to put it
 * elsewhere: a junction on Windows (needs no privilege), a symlink on
 * POSIX. 1 when it was made. */
static int make_link(const char *link, const char *target)
{
#if defined(_WIN32)
    char cmd[1500];
    snprintf(cmd, sizeof cmd, "cmd /c mklink /J \"%s\" \"%s\" >nul 2>&1", link, target);
    system(cmd);
    return is_dir(link);
#else
    return symlink(target, link) == 0;
#endif
}

/* Link the title's drive letter to a partition root, as XAPI's utility
 * drive mount does. */
static void mount(const char *letter, const char *target)
{
    XBOX_ANSI_STRING l, t;
    l.Buffer = (PCHAR)letter;
    l.Length = (USHORT)strlen(letter);
    l.MaximumLength = (USHORT)(l.Length + 1);
    t.Buffer = (PCHAR)target;
    t.Length = (USHORT)strlen(target);
    t.MaximumLength = (USHORT)(t.Length + 1);
    xbox_IoCreateSymbolicLink(&l, &t);
}

static void set_cache_env(const char *dir, const char *volatile_flag)
{
    set_env("RECOMP_SAVE_DIR", NULL);
    set_env("RECOMP_CACHE_DIR", dir);
    set_env("RECOMP_CACHE_VOLATILE", volatile_flag);
}

/* Whether a guest path's host path is under the cache root. */
static int in_cache(const char *guest)
{
    xbox_host_char buf[MAX_PATH];
    if (!xbox_translate_path(guest, buf, MAX_PATH))
        return -1;
    return xbox_host_path_in_cache(buf);
}

/* One folder per cache partition. They used to share <save>/Cache, so a
 * title with two utility drives mounted (Forza Motorsport: Z: on
 * Partition5, N: on Partition4) saw one file through both. */
static void test_cache_partitions(void)
{
    char want[1200];

    printf("one folder per cache partition\n");
    /* Saves in the save dir, so the legacy case above (saves left in the
     * game dir) no longer applies. */
    snprintf(want, sizeof want, "%s" SEP "UDATA", g_save);
    make_dir(want);
    snprintf(want, sizeof want, "%s" SEP "TDATA", g_save);
    make_dir(want);
    set_cache_env(NULL, NULL);
    xbox_path_init(g_game, g_save);

    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition3" SEP "x.bin", g_save);
    expect("\\Device\\Harddisk0\\Partition3\\x.bin", want, "Partition3 goes to <save>/Cache/Partition3");
    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition4" SEP "x.bin", g_save);
    expect("\\Device\\Harddisk0\\Partition4\\x.bin", want, "Partition4 goes to <save>/Cache/Partition4");
    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition5" SEP "x.bin", g_save);
    expect("\\Device\\Harddisk0\\Partition5\\x.bin", want, "Partition5 goes to <save>/Cache/Partition5");
    expect("Z:\\x.bin", want, "Z: with no utility drive mounted is Partition5");

    mount("\\??\\Z:", "\\Device\\Harddisk0\\Partition5\\");
    mount("\\??\\N:", "\\Device\\Harddisk0\\Partition4\\");
    {
        char z[MAX_PATH * 2];
        snprintf(z, sizeof z, "%s", host("Z:\\cars.cab"));
        check(!same(host("N:\\cars.cab"), z), "N:\\cars.cab and Z:\\cars.cab are different files");
    }
    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition4" SEP "cars.cab", g_save);
    expect("N:\\cars.cab", want, "N: (Partition4) has its own folder");
    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition4", g_save);
    expect("N:\\", want, "and its root is that folder");
    check(xbox_path_tree("N:\\cars.cab") == XBOX_TREE_HDD, "xbox_path_tree: a cache partition is the hdd tree");

    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition3", g_save);
    check(is_dir(want), "path init made <save>/Cache/Partition3");
    snprintf(want, sizeof want, "%s" SEP "Cache" SEP "Partition5", g_save);
    check(is_dir(want), "path init made <save>/Cache/Partition5");

    /* The saves and the title's E:\CACHE stay where they were. */
    snprintf(want, sizeof want, "%s" SEP "UDATA" SEP "4541005b" SEP "a.xbx", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b\\a.xbx", want, "UDATA still goes to <save>/UDATA");
    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "x", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\CACHE\\x", want, "CACHE still goes to <save>/TitleCache");
    check(!xbox_cache_volatile(), "the cache is not volatile by default");
}

/* RECOMP_CACHE_DIR moves the cache partitions, and only them. */
static void test_cache_root(void)
{
    char fast[700], want[1200];
    const char *p;

    printf("cache root = RECOMP_CACHE_DIR\n");
    snprintf(fast, sizeof fast, "%s" SEP "fast", g_root);
    set_cache_env(fast, NULL);
    xbox_path_init(g_game, g_save);

    snprintf(want, sizeof want, "%s" SEP "Partition4" SEP "cars.cab", fast);
    expect("\\Device\\Harddisk0\\Partition4\\cars.cab", want, "Partition4 goes to <cache>/Partition4");
    expect("N:\\cars.cab", want, "and so does N: linked to it");
    snprintf(want, sizeof want, "%s" SEP "Partition5" SEP "x", fast);
    expect("Z:\\x", want, "Z: goes to <cache>/Partition5");
    p = host("Z:\\x");
    check(!under(p, g_save) && !under(p, g_game), "it is under neither the save dir nor the game dir");
    snprintf(want, sizeof want, "%s" SEP "Partition5", fast);
    check(is_dir(want), "path init made <cache>/Partition5");
    check(in_cache("Z:\\x") == 1, "xbox_host_path_in_cache: a cache file");
    check(in_cache("\\Device\\Harddisk0\\Partition3\\") == 1, "xbox_host_path_in_cache: a partition root");

    snprintf(want, sizeof want, "%s" SEP "Partition4.img", g_save);
    expect("\\Device\\Harddisk0\\Partition4", want, "the partition image stays in the save dir");
    snprintf(want, sizeof want, "%s" SEP "UDATA" SEP "4541005b", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b", want, "UDATA stays in the save dir");
    check(in_cache("\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b") == 0, "xbox_host_path_in_cache: a save is not");
    snprintf(want, sizeof want, "%s" SEP "TitleCache" SEP "x", g_save);
    expect("\\Device\\Harddisk0\\Partition1\\CACHE\\x", want, "TitleCache stays in the save dir");
    check(in_cache("\\Device\\Harddisk0\\Partition1\\CACHE\\x") == 0, "xbox_host_path_in_cache: nor is TitleCache");
    check(in_cache("D:\\default.xbe") == 0, "xbox_host_path_in_cache: nor is the game dir");

    /* A trailing separator and forward slashes, as a user types them. */
    {
        char typed[700];
        size_t i;
        snprintf(typed, sizeof typed, "%s/", fast);
        for (i = 0; typed[i]; i++)
            if (typed[i] == '\\') typed[i] = '/';
        set_cache_env(typed, NULL);
        xbox_path_init(g_game, g_save);
        snprintf(want, sizeof want, "%s" SEP "Partition5" SEP "x", fast);
        expect("Z:\\x", want, "RECOMP_CACHE_DIR with a trailing slash and forward slashes");
    }
}

/* What the volatile mode may empty: exactly the cache partition folders
 * under a root that is a real folder outside the saves. Pure, so the
 * refusals can be asked about paths this test never makes. */
static void test_wipe_guard(void)
{
    static const struct { const char *root, *dir; int ok; const char *what; } cases[] = {
#if defined(_WIN32)
        { "C:\\xr\\cache",          "C:\\xr\\cache\\Partition3",       1, "<root>\\Partition3 is allowed" },
        { "C:\\xr\\cache",          "C:\\xr\\cache\\Partition5",       1, "<root>\\Partition5 is allowed" },
        { "C:\\xr\\cache",          "c:\\XR\\cache\\partition4",       1, "case does not matter on Windows" },
        { "\\\\host\\share\\cache", "\\\\host\\share\\cache\\Partition4", 1, "a folder on a UNC share is allowed" },
        { "C:\\xr\\cache",          "C:\\xr\\cache\\Partition6",       0, "Partition6 is no cache partition" },
        { "C:\\xr\\cache",          "C:\\xr\\cache\\Partition2",       0, "Partition2 is the system partition" },
        { "C:\\xr\\cache",          "C:\\xr\\cache",                   0, "the root itself is refused" },
        { "C:\\xr\\cache",          "C:\\xr\\cache\\Partition3\\sub",  0, "anything below PartitionN is refused" },
        { "C:\\xr\\cache",          "C:\\xr\\other\\Partition3",       0, "a folder outside the root is refused" },
        { "C:\\xr\\cache",          "C:\\xr\\cache\\UDATA",            0, "UDATA is refused" },
        { "C:\\xr\\save\\UDATA",    "C:\\xr\\save\\UDATA\\Partition3", 0, "a root inside UDATA is refused" },
        { "C:\\xr\\TDATA\\c",       "C:\\xr\\TDATA\\c\\Partition3",    0, "a root inside TDATA is refused" },
        { "C:\\xr\\TitleCache",     "C:\\xr\\TitleCache\\Partition3",  0, "a root inside TitleCache is refused" },
        { "C:\\",                   "C:\\Partition3",                  0, "a drive root is refused" },
        { "C:",                     "C:\\Partition3",                  0, "a bare drive is refused" },
        { "\\\\host\\share",        "\\\\host\\share\\Partition3",     0, "a UNC share root is refused" },
        { "",                       "\\Partition3",                    0, "an empty root is refused" },
        { "cache",                  "cache\\Partition3",               0, "a relative root is refused" },
        { "\\xr\\cache",            "\\xr\\cache\\Partition3",         0, "a drive-relative root is refused" },
        { "C:\\xr\\cache\\",        "C:\\xr\\cache\\\\Partition3",     0, "a root with a trailing separator is refused" },
        { "C:\\xr\\..\\cache",      "C:\\xr\\..\\cache\\Partition3",   0, "a root with .. is refused" },
        { "C:/xr/cache",            "C:/xr/cache/Partition3",          0, "forward slashes are refused (init normalises)" },
#else
        { "/home/me/cache",         "/home/me/cache/Partition3",       1, "<root>/Partition3 is allowed" },
        { "/home/me/cache",         "/home/me/cache/Partition5",       1, "<root>/Partition5 is allowed" },
        { "/home/me/cache",         "/home/me/cache/Partition6",       0, "Partition6 is no cache partition" },
        { "/home/me/cache",         "/home/me/cache/Partition2",       0, "Partition2 is the system partition" },
        { "/home/me/cache",         "/home/me/cache",                  0, "the root itself is refused" },
        { "/home/me/cache",         "/home/me/cache/Partition3/sub",   0, "anything below PartitionN is refused" },
        { "/home/me/cache",         "/home/me/other/Partition3",       0, "a folder outside the root is refused" },
        { "/home/me/cache",         "/home/me/cache/UDATA",            0, "UDATA is refused" },
        { "/home/me/save/UDATA",    "/home/me/save/UDATA/Partition3",  0, "a root inside UDATA is refused" },
        { "/home/me/TDATA/c",       "/home/me/TDATA/c/Partition3",     0, "a root inside TDATA is refused" },
        { "/home/me/TitleCache",    "/home/me/TitleCache/Partition3",  0, "a root inside TitleCache is refused" },
        { "/",                      "/Partition3",                     0, "the filesystem root is refused" },
        { "",                       "/Partition3",                     0, "an empty root is refused" },
        { "cache",                  "cache/Partition3",                0, "a relative root is refused" },
        { "/home/me/cache/",        "/home/me/cache//Partition3",      0, "a root with a trailing separator is refused" },
        { "/home/me/../cache",      "/home/me/../cache/Partition3",    0, "a root with .. is refused" },
#endif
    };
    size_t i;

    printf("volatile wipe guard\n");
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
#if defined(_WIN32)
        wchar_t root[300], dir[300];
        MultiByteToWideChar(CP_UTF8, 0, cases[i].root, -1, root, 300);
        MultiByteToWideChar(CP_UTF8, 0, cases[i].dir, -1, dir, 300);
        check(xbox_cache_wipe_allowed(root, dir) == cases[i].ok, cases[i].what);
#else
        check(xbox_cache_wipe_allowed(cases[i].root, cases[i].dir) == cases[i].ok, cases[i].what);
#endif
    }
    check(xbox_cache_wipe_allowed(NULL, NULL) == 0, "NULL is refused");
}

/* RECOMP_CACHE_VOLATILE empties the cache partitions at init: the files in
 * them, nothing beside them, nothing a link in them points at. */
static void test_cache_volatile(void)
{
    char vol[700], p[1400], outside[700], link[1400], want[1400];
    int linked;

    printf("volatile cache\n");
    snprintf(vol, sizeof vol, "%s" SEP "vol", g_root);
    snprintf(outside, sizeof outside, "%s" SEP "outside", g_root);
    make_dir(vol);
    make_dir(outside);
    snprintf(p, sizeof p, "%s" SEP "file.txt", outside);
    make_file(p, "the link's target");
    snprintf(p, sizeof p, "%s" SEP "Partition4", vol);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "Partition4" SEP "a", vol);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "Partition4" SEP "a" SEP "b.cab", vol);
    make_file(p, "installed");
    snprintf(p, sizeof p, "%s" SEP "Partition5", vol);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "Partition5" SEP "ro.bin", vol);
    make_file(p, "read-only");
#if defined(_WIN32)
    SetFileAttributesA(p, FILE_ATTRIBUTE_READONLY);
#endif
    snprintf(p, sizeof p, "%s" SEP "keep.txt", vol);
    make_file(p, "beside the partitions");
    snprintf(p, sizeof p, "%s" SEP "Partition6", vol);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "Partition6" SEP "keep.bin", vol);
    make_file(p, "not a cache partition");
    snprintf(link, sizeof link, "%s" SEP "Partition4" SEP "link", vol);
    linked = make_link(link, outside);
    snprintf(p, sizeof p, "%s" SEP "UDATA", g_save);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "UDATA" SEP "save.xbx", g_save);
    make_file(p, "a save");
    snprintf(p, sizeof p, "%s" SEP "TitleCache", g_save);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "TitleCache" SEP "lc.bin", g_save);
    make_file(p, "the title's scratch");
    /* Partition4 formatted by the title on an earlier run. */
    {
        static const unsigned char fatx[16] = { 'F', 'A', 'T', 'X', 0x47, 0xAA, 0xF4, 0x03,
                                                0x80, 0, 0, 0, 1, 0, 0, 0 };
        FILE *f;
        snprintf(p, sizeof p, "%s" SEP "Partition4.img", g_save);
        f = fopen(p, "r+b");
        if (!f) f = fopen(p, "wb");
        if (f) { fwrite(fatx, 1, sizeof fatx, f); fclose(f); }
    }

    set_cache_env(vol, "1");
    xbox_path_init(g_game, g_save);

    check(xbox_cache_volatile() == 1, "xbox_cache_volatile with RECOMP_CACHE_VOLATILE=1");
    snprintf(p, sizeof p, "%s" SEP "Partition4", vol);
    check(dir_empty(p), "Partition4 is empty after init");
    snprintf(p, sizeof p, "%s" SEP "Partition5", vol);
    check(dir_empty(p), "Partition5 is empty after init (a read-only file too)");
    snprintf(p, sizeof p, "%s" SEP "Partition3", vol);
    check(dir_empty(p), "Partition3 was made, empty");
    check(xbox_partition_cluster_bytes(4) == 0, "Partition4's image was reset: no FATX volume");
    snprintf(p, sizeof p, "%s" SEP "keep.txt", vol);
    check(exists(p), "a file beside the partition folders is kept");
    snprintf(p, sizeof p, "%s" SEP "Partition6" SEP "keep.bin", vol);
    check(exists(p), "a Partition6 folder is not a cache partition and is kept");
    snprintf(p, sizeof p, "%s" SEP "UDATA" SEP "save.xbx", g_save);
    check(exists(p), "UDATA is kept");
    snprintf(p, sizeof p, "%s" SEP "TitleCache" SEP "lc.bin", g_save);
    check(exists(p), "TitleCache is kept");
    if (linked) {
        snprintf(p, sizeof p, "%s" SEP "file.txt", outside);
        check(exists(p), "a link's target outside the cache is kept");
        check(!exists(link), "the link itself is gone");
    } else {
        printf("  (no directory link could be made here; its case is skipped)\n");
    }
    snprintf(want, sizeof want, "%s" SEP "Partition5" SEP "x", vol);
    expect("Z:\\x", want, "the volatile cache maps as before");

    /* A root the guard refuses: the mode goes off, nothing is touched. */
    snprintf(p, sizeof p, "%s" SEP "UDATA" SEP "Partition3", g_save);
    make_dir(p);
    snprintf(p, sizeof p, "%s" SEP "UDATA" SEP "Partition3" SEP "x.bin", g_save);
    make_file(p, "inside the saves");
    snprintf(p, sizeof p, "%s" SEP "UDATA", g_save);
    set_cache_env(p, "1");
    xbox_path_init(g_game, g_save);
    check(xbox_cache_volatile() == 0, "a cache root inside UDATA: the volatile mode is refused");
    snprintf(p, sizeof p, "%s" SEP "UDATA" SEP "Partition3" SEP "x.bin", g_save);
    check(exists(p), "and nothing there was deleted");

    /* Not volatile: what the title wrote is still there on the next run. */
    set_cache_env(vol, NULL);
    xbox_path_init(g_game, g_save);
    snprintf(p, sizeof p, "%s" SEP "Partition4" SEP "persists.bin", vol);
    make_file(p, "from run 1");
    set_cache_env(vol, "0");
    xbox_path_init(g_game, g_save);
    check(xbox_cache_volatile() == 0, "RECOMP_CACHE_VOLATILE=0 is off");
    check(exists(p), "a cache file persists across inits when not volatile");
}

#if defined(_WIN32)
/* Files the title creates on a volatile cache partition are temporary, so
 * the OS need not write them out; nothing else is, ever. */
static void test_temporary_attribute(void)
{
    static const struct { const char *guest, *what; int volatile_on, temporary; } cases[] = {
        { "\\Device\\Harddisk0\\Partition5\\t.bin", "volatile: a cache file is FILE_ATTRIBUTE_TEMPORARY",  1, 1 },
        { "N:\\n.bin",                               "volatile: a file on N: (Partition4) is too",          1, 1 },
        { "\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b\\s.xbx", "volatile: a save is not",            1, 0 },
        { "\\Device\\Harddisk0\\Partition1\\CACHE\\c.bin", "volatile: the title's E:\\CACHE is not",        1, 0 },
        { "\\Device\\Harddisk0\\Partition5\\p.bin", "not volatile: a cache file is not",                   0, 0 },
    };
    char vol[700];
    size_t i;

    printf("temporary attribute\n");
    snprintf(vol, sizeof vol, "%s" SEP "tmpattr", g_root);
    mount("\\??\\N:", "\\Device\\Harddisk0\\Partition4\\");
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        XBOX_ANSI_STRING name;
        XBOX_OBJECT_ATTRIBUTES oa;
        XBOX_IO_STATUS_BLOCK ios;
        HANDLE h = NULL;
        NTSTATUS st;
        DWORD attrs;
        char dir[1400];

        set_cache_env(vol, cases[i].volatile_on ? "1" : NULL);
        xbox_path_init(g_game, g_save);
        /* The parent the title would have made first. */
        snprintf(dir, sizeof dir, "%s", host(cases[i].guest));
        if (strrchr(dir, SEP[0])) *strrchr(dir, SEP[0]) = '\0';
        make_dir(dir);

        name.Buffer = (PCHAR)cases[i].guest;
        name.Length = (USHORT)strlen(cases[i].guest);
        name.MaximumLength = (USHORT)(name.Length + 1);
        oa.RootDirectory = NULL;
        oa.ObjectName = &name;
        oa.Attributes = 0x40;
        st = xbox_NtCreateFile(&h, 0xC0100080u /* GENERIC_READ|WRITE|SYNC|READ_ATTR */, &oa, &ios,
                               NULL, 0, 0, XBOX_FILE_OPEN_IF, XBOX_FILE_SYNCHRONOUS_IO_NONALERT);
        if (st != 0 || !h) {
            check(0, cases[i].what);
            printf("    NtCreateFile %s: 0x%08X\n", cases[i].guest, (unsigned)st);
            continue;
        }
        xbox_NtClose(h);
        attrs = GetFileAttributesW(xbox_LastHostPath());
        check(attrs != INVALID_FILE_ATTRIBUTES
              && !!(attrs & FILE_ATTRIBUTE_TEMPORARY) == cases[i].temporary, cases[i].what);
    }
}

/* A file opened for writing without intermediate buffering stays unbuffered
 * on the host -- what is written goes to the disk -- except under the cache
 * root in the volatile mode, where nothing written outlives the run. Seen
 * through the one thing that tells them apart: an unbuffered write must be
 * sector-sized, a buffered one need not be. Flushing either succeeds. */
static void test_unbuffered_writes(void)
{
    static const struct { const char *guest, *what; int buffered; } cases[] = {
        { "\\Device\\Harddisk0\\Partition5\\u.bin",
          "volatile: a cache file opened unbuffered for writing is buffered", 1 },
        { "\\Device\\Harddisk0\\Partition1\\UDATA\\4541005b\\u.xbx",
          "volatile: a save opened that way stays unbuffered", 0 },
    };
    char vol[700];
    size_t i;

    printf("unbuffered writes\n");
    snprintf(vol, sizeof vol, "%s" SEP "unbuf", g_root);
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        XBOX_ANSI_STRING name;
        XBOX_OBJECT_ATTRIBUTES oa;
        XBOX_IO_STATUS_BLOCK ios;
        LARGE_INTEGER at;
        HANDLE h = NULL;
        NTSTATUS st;
        char dir[1400];

        set_cache_env(vol, "1");
        xbox_path_init(g_game, g_save);
        snprintf(dir, sizeof dir, "%s", host(cases[i].guest));
        if (strrchr(dir, SEP[0])) *strrchr(dir, SEP[0]) = '\0';
        make_dir(dir);

        name.Buffer = (PCHAR)cases[i].guest;
        name.Length = (USHORT)strlen(cases[i].guest);
        name.MaximumLength = (USHORT)(name.Length + 1);
        oa.RootDirectory = NULL;
        oa.ObjectName = &name;
        oa.Attributes = 0x40;
        st = xbox_NtCreateFile(&h, 0xC0100080u, &oa, &ios, NULL, 0, 0, XBOX_FILE_OPEN_IF,
                               XBOX_FILE_SYNCHRONOUS_IO_NONALERT
                               | XBOX_FILE_NO_INTERMEDIATE_BUFFERING);
        if (st != 0 || !h) {
            check(0, cases[i].what);
            printf("    NtCreateFile %s: 0x%08X\n", cases[i].guest, (unsigned)st);
            continue;
        }
        at.QuadPart = 0;
        st = xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)"abc", 3, &at);
        check((st == 0) == cases[i].buffered, cases[i].what);
        check(xbox_NtFlushBuffersFile(h, &ios) == 0, "  and NtFlushBuffersFile succeeds on it");
        xbox_NtClose(h);
    }
}
#endif

#if !defined(_WIN32)
/* The Xbox's file systems ignore case; titles rely on it (a title asks for
 * Data\movies\INTRO.bik where the disc has Data/Movies/intro.bik). On a POSIX
 * host a component that is not there as spelled takes the spelling of the one
 * directory entry that matches it ignoring case. Components nothing matches
 * stay as asked, so a file about to be created is created where the title said. */
static void test_case_folding(void)
{
    char dir[700], want[1200];
    FILE *f;

    printf("\nfile names ignore case (POSIX hosts)\n");
    set_env("RECOMP_SAVE_DIR", NULL);
    xbox_path_init(g_game, g_save);
    snprintf(dir, sizeof dir, "%s" SEP "Data", g_game);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%s" SEP "Data" SEP "Movies", g_game);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%s" SEP "Data" SEP "Movies" SEP "intro.bik", g_game);
    if ((f = fopen(dir, "wb")) != NULL) fclose(f);

    snprintf(want, sizeof want, "%s" SEP "Data" SEP "Movies" SEP "intro.bik", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\Data\\Movies\\intro.bik", want,
           "a path that exists as spelled is unchanged");
    expect("\\Device\\Harddisk0\\Partition1\\Data\\movies\\INTRO.bik", want,
           "directory and file take the spelling the host has");
    expect("\\Device\\Harddisk0\\Partition1\\DATA\\MOVIES\\Intro.BIK", want,
           "every component folds");
    snprintf(want, sizeof want, "%s" SEP "Data" SEP "Movies" SEP "New.bin", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\data\\movies\\New.bin", want,
           "existing directories fold, a file about to be created keeps its name");
    snprintf(want, sizeof want, "%s" SEP "Nope" SEP "Sub" SEP "x.bin", g_game);
    expect("\\Device\\Harddisk0\\Partition1\\Nope\\Sub\\x.bin", want,
           "nothing matches: the path stays as asked");
}
#endif

int main(int argc, char **argv)
{
    /* argv[1]: write the report there (Proton drops a console exe's stdout) */
    if (argc > 1 && !freopen(argv[1], "w", stdout)) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        unsigned n = 0;
        GetTempPathA(MAX_PATH, tmp);
        /* Wine reuses process ids from one run to the next. */
        do snprintf(g_root, sizeof g_root, "%skpath-%lu-%u", tmp, (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(g_root, NULL) && ++n < 1000);
        if (n == 1000) return 2;
    }
#else
    {
        char tmpl[] = "/tmp/kpathXXXXXX";
        if (!mkdtemp(tmpl)) return 2;
        snprintf(g_root, sizeof g_root, "%s", tmpl);
    }
#endif
    snprintf(g_game, sizeof g_game, "%s" SEP "game", g_root);
    snprintf(g_save, sizeof g_save, "%s" SEP "save", g_root);
    snprintf(g_user, sizeof g_user, "%s" SEP "user", g_root);
    make_dir(g_game);

    test_default_root();
    test_save_dir_root();
    test_legacy_saves();
    test_partition_root();
    test_cache_partitions();
    test_cache_root();
    test_wipe_guard();
    test_cache_volatile();
#if defined(_WIN32)
    test_temporary_attribute();
    test_unbuffered_writes();
#endif
#if !defined(_WIN32)
    test_case_folding();
#endif
    remove_root();

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
