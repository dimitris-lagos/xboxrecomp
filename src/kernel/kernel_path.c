/*
 * kernel_path.c - Xbox device-path translation
 *
 * Translates Xbox device-style paths to host filesystem paths:
 *   \Device\CdRom0\  -> <game_dir>/
 *   D:\               -> <game_dir>/
 *   T:\               -> <save_dir>/TitleData/
 *   U:\               -> <save_dir>/UserData/
 *   Z:\               -> <cache_dir>/Partition5/   (cache_dir: <save_dir>/Cache,
 *   \Device\Harddisk0\Partition3..5 -> <cache_dir>/Partition3..5   or RECOMP_CACHE_DIR)
 *
 * The Win32 build emits UTF-16 paths (for CreateFileW); the Linux build
 * emits UTF-8 paths with '/' separators (for open()).
 */

#include "kernel.h"
#include "kernel_trace.h"
#include "cache_keep.h"
#include "file_ahead.h"
#include "platform/host_time.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>

/* A project may set this to watch every guest path the kernel translates (for
 * example to print who opened a file). NULL by default. */
void (*g_xbox_path_hook)(const char *xbox_path) = NULL;

/*
 * Helper: check if an ANSI string starts with a prefix (case-insensitive).
 * Returns the number of chars consumed from the prefix, or 0 if no match.
 * Platform-independent.
 */
static int match_prefix(const char* path, const char* prefix)
{
    int i = 0;
    while (prefix[i]) {
        if (tolower((unsigned char)path[i]) != tolower((unsigned char)prefix[i]))
            return 0;
        i++;
    }
    return i;
}

/* A device-path translation rule, shared by both backends. */
typedef struct {
    const char* prefix;     /* Xbox path prefix (backslash form)         */
    int         to_save;    /* 1 = under save_dir, 0 = under game_dir,
                               2 = under the user-data root (save_dir, or
                               RECOMP_SAVE_DIR when set), 3 = under the
                               cache root (save_dir/Cache, or
                               RECOMP_CACHE_DIR when set)                 */
    const char* sub_win;    /* sub-directory, Win32 backslash form       */
    const char* sub_posix;  /* sub-directory, POSIX slash form           */
} path_rule;

static const path_rule s_rules[] = {
    { "\\Device\\CdRom0\\",                   0, NULL,         NULL          },
    /* Saves. Titles map U: and T: themselves (XapiMapLetterToDirectory) to
     * E:\UDATA\<title id> and E:\TDATA\<title id>, which are under
     * Partition1. Without these two rules the Partition1 rule below put every
     * save in the game dir, shared by all runs and all save dirs: a fresh
     * XDG_DATA_HOME still saw the last run's save game. Listed first so they
     * win over Partition1; no trailing separator, the title opens the bare
     * directories too. RECOMP_SAVE_DIR moves just these (to_save 2), so a
     * scripted run can start from an empty save without touching the rest of
     * the save dir (partition images, caches). */
    { "\\Device\\Harddisk0\\Partition1\\UDATA", 2, "\\UDATA",  "/UDATA"      },
    { "\\Device\\Harddisk0\\Partition1\\TDATA", 2, "\\TDATA",  "/TDATA"      },
    /* E:\CACHE is the title's own scratch on the console's hard disk, and it
     * writes there: Burnout 3 opens CACHE\LocalCache00.bin and
     * LocalCache08.bin with FILE_OPEN_IF. Under the Partition1 rule below
     * those landed in the game dir, so every run wrote into the extracted
     * game files and all save dirs shared one cache. It goes with the saves,
     * for the same reasons they do.
     *
     * Its folder is TitleCache, not CACHE: Z: and Partition3-5 (the cache
     * partitions behind X:, Y: and Z:) already go to <save>/Cache, and on a
     * case-insensitive host (Windows, Proton, macOS) CACHE and Cache are one
     * folder, so the title's files would mix with the utility-drive caches
     * and could collide by name.
     *
     * Partition1 as a whole cannot follow it: a title may read its own assets
     * through Partition1 (Wreckless links \??\Z: to Partition1\ and loads
     * everything through z:\, see resolve_symlink), and those live in the
     * game dir. So only the directories a title writes move, one rule each. */
    { "\\Device\\Harddisk0\\Partition1\\CACHE", 2, "\\TitleCache","/TitleCache" },
    { "\\Device\\Harddisk0\\Partition1\\",    0, NULL,         NULL          },
    /* The bare device, for a title that opens the volume itself. */
    { "\\Device\\CdRom0",                     0, NULL,         NULL          },
    /* The rest of the disk. Partition 0 is the whole raw device, 2 holds
     * system data, and 3-5 are the per-title caches behind X:, Y: and Z:.
     * Without these the path layer reported "Unrecognized Xbox path" and
     * NtOpenFile returned STATUS_OBJECT_PATH_NOT_FOUND; DSTEAL_JP probes
     * partition0 at startup and treats the failure as fatal.
     *
     * No trailing separator: the probe opens the device itself, with nothing
     * after it. Listed after Partition1 so that keeps its own mapping. */
    /* Partition2 is C:, the system partition. On a console that is where the
     * dashboard and its own assets live, and the dashboard opens them by
     * device path as well as through Y:, so a path *under* partition2 is an
     * ordinary asset read and belongs in the game dir -- the same place Y:
     * already goes. Only the bare device keeps the system-data image, which
     * is why this rule carries the trailing separator and is listed first. */
    { "\\Device\\Harddisk0\\Partition2\\",    0, NULL,         NULL          },
    { "C:\\",                                 0, NULL,         NULL          },
    { "\\??\\C:\\",                           0, NULL,         NULL          },
    { "\\Device\\Harddisk0\\Partition2",     1, "\\SystemData", "/SystemData" },
    /* The cache partitions, one folder each, as on the console. They used
     * to share <save>/Cache, and a title that mounts two of them -- Forza
     * Motorsport puts its utility drive Z: on Partition5 and its secondary
     * one N: on Partition4 -- saw N:\x and Z:\x as one file, and formatting
     * one partition threw away the other's files. Under the cache root
     * (xbox_path_init), which RECOMP_CACHE_DIR moves off the save dir. */
    { "\\Device\\Harddisk0\\Partition3",     3, "\\Partition3", "/Partition3" },
    { "\\Device\\Harddisk0\\Partition4",     3, "\\Partition4", "/Partition4" },
    { "\\Device\\Harddisk0\\Partition5",     3, "\\Partition5", "/Partition5" },
    { "D:\\",                                 0, NULL,         NULL          },
    { "d:\\",                                 0, NULL,         NULL          },
    /* Y: is the Xbox dashboard partition; the dashboard opens its assets
     * (e.g. "Y:\default.xip") from there. Map it to the game dir. */
    { "Y:\\",                                 0, NULL,         NULL          },
    { "y:\\",                                 0, NULL,         NULL          },
    { "T:\\",                                 1, "\\TitleData","/TitleData"  },
    { "U:\\",                                 1, "\\UserData", "/UserData"   },
    /* Z: opened without a utility drive mounted (a mount links \??\Z: to
     * its partition, which resolve_symlink follows first). The partition
     * table below names Partition5 XBOX_PART_Z, so that is the one. */
    { "Z:\\",                                 3, "\\Partition5", "/Partition5" },
    { "\\??\\D:\\",                           0, NULL,         NULL          },
    { "\\??\\Y:\\",                           0, NULL,         NULL          },
    { "\\??\\y:\\",                           0, NULL,         NULL          },
    { "\\??\\T:\\",                           1, "\\TitleData","/TitleData"  },
};
#define PATH_RULE_COUNT ((int)(sizeof(s_rules) / sizeof(s_rules[0])))

/* Match a rule. The UDATA, TDATA and CACHE rules carry no trailing
 * separator, since a title opens the bare directories too, so they stop at
 * one: otherwise Partition1\UDATAx would be taken for Partition1\UDATA\x,
 * and an asset such as Partition1\cached.dat would move to the cache. */
static int rule_match(const char* path, const path_rule* r)
{
    int skip = match_prefix(path, r->prefix);
    if (skip && r->to_save == 2 && path[skip] && path[skip] != '\\')
        return 0;
    return skip;
}

/* Saves left in the game dir. Builds before the UDATA/TDATA rules sent all
 * of Partition1 there, so a player's saves may be in <game_dir>/UDATA. With
 * RECOMP_SAVE_DIR unset, no UDATA in the save dir and one in the game dir,
 * xbox_path_init keeps using that one (and says so); the same for TDATA.
 * Indexed 0 for UDATA, 1 for TDATA. CACHE never stays: a cache left in the
 * game dir is scratch the title rebuilds, and keeping it there is the write
 * into the game files that its rule exists to stop. */
static int s_user_in_game[2];

/* The root a to_save 2 rule maps under. By the whole name: TitleCache
 * starts with the same letter as TDATA and must not follow its saves. */
#define USER_RULE_DIR(r)                                                    \
    ((strcmp((r)->sub_posix, "/UDATA") == 0 && s_user_in_game[0]) ||        \
     (strcmp((r)->sub_posix, "/TDATA") == 0 && s_user_in_game[1])           \
         ? s_game_dir : s_user_dir)

/*
 * Rewrite a path through a drive letter the title mapped for itself.
 *
 * Titles do their own mounting. Wreckless calls IoCreateSymbolicLink at guest
 * 0x000E9B1D to link "\??\Z:" to "\Device\Harddisk0\Partition1\", then loads
 * every asset through z:\. kernel_io.c has recorded that link since it was
 * written, but nothing ever read the table back, so the static rule below --
 * Z: is the cache partition, which is true of the console in general and wrong
 * for this title -- sent every asset open to the save directory and it failed
 * with ERROR_FILE_NOT_FOUND.
 *
 * Accepts "Z:\rest" and "\??\Z:\rest"; the table is keyed on the "\??\Z:" form
 * the kernel actually registers.
 *
 * Deliberately conservative: the rewritten path is returned only when it
 * matches a static rule. A link whose target this layer has no rule for would
 * otherwise turn a path that translated adequately into one that does not
 * translate at all.
 *
 * Returns 1 and fills `out` on success, 0 to leave the path alone.
 */
static int resolve_symlink(const char* xbox_path, char* out, size_t out_size)
{
    char        link[8];
    const char* rest;
    const char* target;
    size_t      tlen, rlen;
    int         i;

    if (!xbox_path || !out || out_size == 0)
        return 0;

    if (match_prefix(xbox_path, "\\??\\") && xbox_path[4] && xbox_path[5] == ':')
        xbox_path += 4;
    if (!xbox_path[0] || xbox_path[1] != ':')
        return 0;
    rest = xbox_path + 2;

    link[0] = '\\';
    link[1] = '?';
    link[2] = '?';
    link[3] = '\\';
    link[4] = (char)toupper((unsigned char)xbox_path[0]);
    link[5] = ':';
    link[6] = '\0';

    target = xbox_LookupSymbolicLink(link);
    if (!target || !target[0])
        return 0;

    while (*rest == '\\' || *rest == '/')
        rest++;

    tlen = strlen(target);
    rlen = strlen(rest);
    if (tlen + rlen + 2 > out_size)
        return 0;

    memcpy(out, target, tlen);
    if (tlen && target[tlen - 1] != '\\' && target[tlen - 1] != '/')
        out[tlen++] = '\\';
    memcpy(out + tlen, rest, rlen);
    out[tlen + rlen] = '\0';

    for (i = 0; i < PATH_RULE_COUNT; i++) {
        if (rule_match(out, &s_rules[i]))
            return 1;           /* the target is somewhere we can place */
    }
    return 0;
}

/* ======================================================================== */
/* Shared by both backends, for the same reason as xbox_LastFileError: the
 * bridge calls it unconditionally, and a _WIN32-only definition breaks every
 * POSIX link. Both backends fill it at the end of a rule translation. */
static XBOX_THREAD_LOCAL wchar_t s_last_host_path_shared[MAX_PATH];

const wchar_t *xbox_LastHostPath(void)
{
    return s_last_host_path_shared;
}

/*
 * The raw disk device, \Device\Harddisk0\Partition0, and the partition
 * devices after it. Both backends back them with image files in the save dir.
 *
 * A title opens it to read the Xbox partition table at sector 4 (offset 0x800)
 * and find the cache partitions behind X:, Y: and Z: -- XAPI's utility-drive
 * mount does exactly that, and DSTEAL_JP calls HalReturnToFirmware when the
 * read fails. A directory cannot answer a 512-byte read at a file offset, so
 * the device is backed by an image file instead.
 *
 * The table is the standard retail geometry. This is emulating a device that
 * has to be there, not fabricating anything the title owns.
 */
#define XBOX_PART_TABLE_OFFSET 0x800
#define XBOX_PART_IN_USE       0x80000000u

/* Each partition device's size in 512-byte sectors, matching the table, so a
 * title that asks the device how big it is gets an answer consistent with
 * the table it just read. Partition0 is the whole disk and is not sized. */
static const uint64_t s_part_sectors[6] = {
    0,             /* 0: whole disk                   */
    0x00465400ull, /* 1: E: game and saves            */
    0x000FA000ull, /* 2: C: system                    */
    0x00177000ull, /* 3: X: cache                     */
    0x00177000ull, /* 4: Y: cache                     */
    0x00177000ull, /* 5: Z: cache                     */
};

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

/* The 512-byte sector Partition0 carries at XBOX_PART_TABLE_OFFSET. */
static void xbox_build_partition_table(unsigned char sector[512])
{
    /* name[16], flags, lba_start, lba_size, reserved -- 32 bytes each */
    static const struct { const char *name; uint32_t start, size; } parts[] = {
        { "XBOX_PART_X",  0x00000400, 0x00177000 },  /* X: cache      */
        { "XBOX_PART_Y",  0x00177400, 0x00177000 },  /* Y: cache      */
        { "XBOX_PART_Z",  0x002EE400, 0x00177000 },  /* Z: cache      */
        { "XBOX_PART_C",  0x00465400, 0x000FA000 },  /* C: system     */
        { "XBOX_PART_E",  0x0055F400, 0x00465400 },  /* E: game/save  */
    };
    size_t i;

    memset(sector, 0, 512);
    memcpy(sector, "****PARTINFO****", 16);
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        unsigned char *e = sector + 48 + i * 32;   /* 16 magic + 32 reserved */
        size_t n = strlen(parts[i].name);
        memset(e, ' ', 16);
        memcpy(e, parts[i].name, n < 16 ? n : 16);
        put_le32(e + 16, XBOX_PART_IN_USE);
        put_le32(e + 20, parts[i].start);
        put_le32(e + 24, parts[i].size);
        put_le32(e + 28, 0);
    }
}

/*
 * A partition device, as opposed to a path on one.
 *
 * Matches "\Device\Harddisk0\PartitionN" with nothing below it, which is how
 * a device is opened, and returns the digit N ('0'-'9'); 0 otherwise. Anything
 * with a path under it -- Partition1\TDATA and the like -- is an ordinary
 * filesystem access and falls through to the rules table, which puts it in a
 * directory.
 *
 * Partition0 is the whole disk and carries the partition table. The rest
 * start empty, which is what an unformatted partition looks like, so a title
 * that wants a filesystem there formats one.
 */
static int xbox_partition_device_digit(const char *xbox_path)
{
    static const char *prefix = "\\Device\\Harddisk0\\Partition";
    int len = match_prefix(xbox_path, prefix);
    int digit;
    const char *rest;

    if (!len)
        return 0;
    digit = xbox_path[len];
    if (digit < '0' || digit > '9')
        return 0;

    rest = xbox_path + len + 1;
    /* Nothing below it. A trailing separator is not the device: PartitionN\
     * is the root directory of the filesystem on it, and that is what XAPI
     * links a utility drive letter to (XMountSecondaryUtilityDrive gives
     * Forza Motorsport its N:, and the title opens N:\ as a directory). As
     * the device it opened the image file, and the drive had no root. */
    return *rest == '\0' ? digit : 0;
}

/* The partition a guest path lives on, after the title's drive links: N for
 * \Device\Harddisk0\PartitionN and anything below it, 0 for everything else.
 * The volume queries use it to answer with the geometry the title formatted
 * that partition with (xbox_partition_cluster_bytes). */
int xbox_path_partition(const char *xbox_path)
{
    static const char *prefix = "\\Device\\Harddisk0\\Partition";
    char linked[2][512];
    const char *p = xbox_path;
    int hop, len;
    char digit, after;

    if (!p || !p[0])
        return 0;
    for (hop = 0; hop < 8; hop++) {
        if (!resolve_symlink(p, linked[hop & 1], sizeof linked[0]))
            break;
        p = linked[hop & 1];
    }
    len = match_prefix(p, prefix);
    if (!len)
        return 0;
    digit = p[len];
    after = digit ? p[len + 1] : '\0';
    if (digit < '0' || digit > '9')
        return 0;
    if (after != '\0' && after != '\\' && after != '/')
        return 0;
    return digit - '0';
}

/*
 * The tree a guest path lands in, for the missing-file report.
 *
 * It walks the same links and the same rules, in the same order, as
 * xbox_translate_path, so the two cannot disagree about where a path goes --
 * but it prints no [PATH] line and creates no directory, which translating a
 * second time would (both backends make the save and cache directories on
 * every call). Shared by both backends: the table, resolve_symlink and the
 * partition-device test are.
 */
int xbox_path_tree(const char *xbox_path)
{
    char linked[2][512];
    const char *p = xbox_path;
    int i, hop;

    if (!p || !p[0])
        return XBOX_TREE_UNKNOWN;
    /* Relative to a RootDirectory handle (XDeleteSaveGame opens each child
     * of a save directory that way): no rule ever sees it. */
    if (p[0] != '\\' && !(isalpha((unsigned char)p[0]) && p[1] == ':'))
        return XBOX_TREE_UNKNOWN;

    /* xbox_translate_path recurses once per link; a title can chain them. */
    for (hop = 0; hop < 8; hop++) {
        if (!resolve_symlink(p, linked[hop & 1], sizeof linked[0]))
            break;
        p = linked[hop & 1];
    }

    if (xbox_partition_device_digit(p))
        return XBOX_TREE_DEVICE;
    {
        const char *d = p;
        int n;
        if (match_prefix(d, "\\??\\"))
            d += 4;
        n = match_prefix(d, "\\Device\\CdRom0");
        if (n && d[n] == '\\' && d[n + 1] == '\0')
            n++;
        if (n && d[n] == '\0')
            return XBOX_TREE_DEVICE;
    }

    for (i = 0; i < PATH_RULE_COUNT; i++) {
        if (rule_match(p, &s_rules[i]))
            return s_rules[i].to_save == 2 ? XBOX_TREE_USER
                 : s_rules[i].to_save     ? XBOX_TREE_HDD : XBOX_TREE_GAME;
    }
    return XBOX_TREE_UNKNOWN;
}

/* One "[PATH]" line per translation is one per open, so a title that opens a
 * file per asset wrote thousands of them. They print under xbox_trace_line:
 * the first few, then a notice, or all of them with RECOMP_IO_TRACE=1. A path
 * that fails to open is named by the bridge's own FAILED line either way. */
static volatile LONG s_path_lines;

#if defined(_WIN32)
/* ======================================================================== */

#include <shlobj.h>
#include <winioctl.h>
#include <wctype.h>

static WCHAR s_game_dir[MAX_PATH];
static WCHAR s_save_dir[MAX_PATH];
static WCHAR s_user_dir[MAX_PATH];   /* UDATA/TDATA/TitleCache root: s_save_dir or RECOMP_SAVE_DIR */
static WCHAR s_cache_dir[MAX_PATH];  /* Partition3-5 root: s_save_dir\Cache or RECOMP_CACHE_DIR */
static BOOL  s_cache_volatile = FALSE;    /* emptied at this start */
static BOOL  s_cache_keep = FALSE;        /* RECOMP_CACHE_KEEP: kept while whole (cache_keep.h) */
static char  s_cache_tag[MAX_PATH + 64];
static BOOL  s_initialized = FALSE;

#define XBOX_DISK_IMAGE_NAME   L"Partition0.img"

int xbox_cache_volatile(void)
{
    return s_cache_volatile || s_cache_keep;
}

int xbox_cache_kept(void)
{
    return s_cache_keep;
}

void xbox_cache_leave(void)
{
    if (s_cache_keep)
        fprintf(stderr, "  [CACHE] %s\n",
                cache_keep_write(s_cache_dir, s_cache_tag, getenv("RECOMP_CACHE_SCRATCH"))
                    ? "whole: the next start keeps it" : "the next start empties it");
}

/* A host path the rules put under the cache root. The file layer asks before
 * it marks a file temporary. translate_obj_path hands it a path from
 * GetFinalPathNameByHandleW for a RootDirectory-relative open, which carries
 * the \\?\ prefix, so that is skipped. */
int xbox_host_path_in_cache(const xbox_host_char *host_path)
{
    size_t n = wcslen(s_cache_dir);

    if (!host_path || !n)
        return 0;
    if (wcsncmp(host_path, L"\\\\?\\", 4) == 0)
        host_path += 4;
    return _wcsnicmp(host_path, s_cache_dir, n) == 0
        && (host_path[n] == L'\\' || host_path[n] == L'/');
}

/*
 * Whether the volatile cache mode may empty dir.
 *
 * The mode deletes whole trees, so what it may delete is spelled out rather
 * than left to the caller's arithmetic: dir must be exactly root\PartitionN,
 * N 3 to 5 -- the folders this file hands the cache partitions -- and root
 * must be an absolute, normalised path below a volume root. "C:\" would
 * make C:\Partition3 the cache, which is anyone's folder, and an empty or
 * relative root is nobody's. Nor may the root lie in a save tree: the saves
 * are the one thing a cache wipe must never reach, and RECOMP_CACHE_DIR
 * could point into one. Pure, so a test can ask about paths that do not
 * exist.
 */
int xbox_cache_wipe_allowed(const xbox_host_char *root, const xbox_host_char *dir)
{
    static const WCHAR *const saved[] = { L"UDATA", L"TDATA", L"TitleCache" };
    size_t rn, dn, i, start;

    if (!root || !dir)
        return 0;
    rn = wcslen(root);
    dn = wcslen(dir);
    /* Absolute (C:\x or \\server\share\x), and more than the volume root. */
    if (rn < 4)
        return 0;
    if (!((iswalpha(root[0]) && root[1] == L':' && root[2] == L'\\')
          || (root[0] == L'\\' && root[1] == L'\\' && iswalnum(root[2]))))
        return 0;
    if (root[rn - 1] == L'\\')
        return 0;
    /* Normalised: GetFullPathNameW left no "..", no "." and no "/". */
    if (wcsstr(root, L"\\..") || wcsstr(root, L"\\.\\") || wcschr(root, L'/')
        || wcschr(dir, L'/'))
        return 0;
    /* A UNC root's first two components are the server and the share, and
     * a share root is as unspecific as a drive root. */
    if (root[0] == L'\\') {
        const WCHAR *p = wcschr(root + 2, L'\\');
        if (!p || !wcschr(p + 1, L'\\'))
            return 0;
    }
    for (start = 0, i = 0; i <= rn; i++) {
        if (i == rn || root[i] == L'\\') {
            size_t k;
            for (k = 0; k < sizeof saved / sizeof saved[0]; k++)
                if (i - start == wcslen(saved[k])
                    && _wcsnicmp(root + start, saved[k], i - start) == 0)
                    return 0;
            start = i + 1;
        }
    }
    /* dir is root\PartitionN and nothing more. */
    if (dn != rn + 11 || _wcsnicmp(dir, root, rn) != 0 || dir[rn] != L'\\')
        return 0;
    if (_wcsnicmp(dir + rn + 1, L"Partition", 9) != 0)
        return 0;
    return dir[rn + 10] >= L'3' && dir[rn + 10] <= L'5';
}

/* Delete everything under dir, not dir itself. A junction or symbolic link
 * found inside is removed as the link it is, since RemoveDirectoryW and
 * DeleteFileW act on the link, and its target is never entered: a title
 * cannot make one, so one there is the user's. Read-only is cleared first,
 * since DeleteFileW refuses such a file. */
static void cache_wipe_tree(const WCHAR *dir, int depth)
{
    WCHAR pattern[MAX_PATH], child[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (depth > 32)         /* deeper than any FATX tree the console allows */
        return;
    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE, L"%s\\*", dir) < 0)
        return;
    h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                         NULL, 0);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (_snwprintf_s(child, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName) < 0) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %S\\%S: too long, kept",
                     dir, fd.cFileName);
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(child, fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                cache_wipe_tree(child, depth + 1);
            if (!RemoveDirectoryW(child))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %S: error %lu",
                         child, GetLastError());
        } else if (!DeleteFileW(child)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %S: error %lu",
                     child, GetLastError());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* The notice for a Cache folder an earlier build left: it held every cache
 * partition's files in one place, which the per-partition folders cannot
 * take over, since nothing says which partition a file was on. The title
 * rebuilds its caches; the old files only take space until deleted. */
static void cache_notice_old_files(void)
{
    WCHAR pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int old = 0;

    if (_snwprintf_s(pattern, MAX_PATH, _TRUNCATE, L"%s\\*", s_cache_dir) < 0)
        return;
    h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                         NULL, 0);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        if (_wcsnicmp(fd.cFileName, L"Partition", 9) == 0 && fd.cFileName[9] >= L'3'
            && fd.cFileName[9] <= L'5' && !fd.cFileName[10])
            continue;
        old++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (old)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                 "%S: %d entr%s from an earlier build's shared cache folder; the "
                 "cache partitions now use Partition3, Partition4 and Partition5 "
                 "under it, and the title rebuilds them. Delete the rest to "
                 "reclaim the space.", s_cache_dir, old, old == 1 ? "y" : "ies");
}

static void xbox_write_partition_table(const WCHAR *path)
{
    unsigned char sector[512];
    HANDLE h;
    DWORD written;
    LARGE_INTEGER off;

    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    xbox_build_partition_table(sector);
    off.QuadPart = XBOX_PART_TABLE_OFFSET;
    if (SetFilePointerEx(h, off, NULL, FILE_BEGIN))
        WriteFile(h, sector, sizeof(sector), &written, NULL);
    CloseHandle(h);
}

static BOOL xbox_partition_device_path(const char *xbox_path, WCHAR *out, DWORD n)
{
    int digit = xbox_partition_device_digit(xbox_path);

    if (!digit)
        return FALSE;
    swprintf_s(out, n, L"%s\\Partition%c.img", s_save_dir, (WCHAR)digit);
    return TRUE;
}

/* The cluster size partition n was formatted with, from the FATX header XAPI
 * wrote into its image ("FATX", volume id, sectors per cluster); 0 when the
 * partition has no FATX volume yet. */
uint32_t xbox_partition_cluster_bytes(int n)
{
    WCHAR path[MAX_PATH];
    unsigned char hdr[16];
    DWORD got = 0;
    HANDLE h;
    uint32_t spc;

    if (n < 0 || n > 9)
        return 0;
    swprintf_s(path, MAX_PATH, L"%s\\Partition%d.img", s_save_dir, n);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    if (!ReadFile(h, hdr, sizeof hdr, &got, NULL) || got != sizeof hdr)
        got = 0;
    CloseHandle(h);
    if (!got || memcmp(hdr, "FATX", 4) != 0)
        return 0;
    spc = (uint32_t)hdr[8] | (uint32_t)hdr[9] << 8 | (uint32_t)hdr[10] << 16
        | (uint32_t)hdr[11] << 24;
    return spc && spc <= 1024 && !(spc & (spc - 1)) ? spc * 512u : 0;
}

/* The game files' metadata, brought into the host's cache at start-up.
 *
 * Opening a file the host has not touched since it started costs the
 * file system a directory lookup and a read of the file's record: on a hard
 * disk 25-85 ms, which the title's thread waits for in the middle of a
 * frame (Forza opens a track's preview video on every move along its track
 * list). Opening every file of the game directory once for its attributes,
 * on a thread at background I/O priority, does those reads before the title
 * asks; no file data is read. RECOMP_PREFETCH_META=0 turns it off. */
static DWORD WINAPI prefetch_tree(LPVOID arg)
{
    WCHAR *stack[64], *dir;
    int depth = 0;
    unsigned files = 0;
    uint64_t t0 = xbox_HostNowNs();

    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    stack[depth++] = (WCHAR *)arg;
    while (depth > 0) {
        WIN32_FIND_DATAW fd;
        WCHAR pat[MAX_PATH];
        HANDLE h;

        dir = stack[--depth];
        swprintf_s(pat, MAX_PATH, L"%s\\*", dir);
        h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL,
                             FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                WCHAR *path;
                if (fd.cFileName[0] == L'.' && (!fd.cFileName[1]
                        || (fd.cFileName[1] == L'.' && !fd.cFileName[2])))
                    continue;
                path = (WCHAR *)malloc(MAX_PATH * sizeof(WCHAR));
                if (!path)
                    continue;
                swprintf_s(path, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && depth < 64) {
                    stack[depth++] = path;
                    continue;
                }
                {
                    HANDLE f = CreateFileW(path, FILE_READ_ATTRIBUTES,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
                    if (f != INVALID_HANDLE_VALUE) {
                        CloseHandle(f);
                        files++;
                    }
                }
                free(path);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        free(dir);
    }
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "game file metadata prefetched: %u files in %.0f ms",
             files, (xbox_HostNowNs() - t0) / 1e6);
    return 0;
}

static void prefetch_game_metadata(const WCHAR *game_dir)
{
    const char *e = getenv("RECOMP_PREFETCH_META");
    WCHAR *root;
    HANDLE t;

    if ((e && e[0] == '0') || !game_dir[0])
        return;
    root = (WCHAR *)malloc(MAX_PATH * sizeof(WCHAR));
    if (!root)
        return;
    wcscpy_s(root, MAX_PATH, game_dir);
    t = CreateThread(NULL, 0, prefetch_tree, root, 0, NULL);
    if (t)
        CloseHandle(t);
    else
        free(root);
}

void xbox_path_init(const char* game_dir, const char* save_dir)
{
    WCHAR save_base[MAX_PATH];

    /* The fallbacks used to name Burnout 3 specifically, so any other title
     * that passed NULL silently pointed its game dir and its saves at another
     * game's folders. Generic now -- a caller that wants a title-specific
     * location should pass one. */
    if (game_dir) {
        MultiByteToWideChar(CP_UTF8, 0, game_dir, -1, s_game_dir, MAX_PATH);
    } else {
        /* Neutral default: the CWD's "game" subdirectory, which is the
         * layout the game projects use (see templates/new-game). */
        GetCurrentDirectoryW(MAX_PATH, s_game_dir);
    }

    if (save_dir) {
        MultiByteToWideChar(CP_UTF8, 0, save_dir, -1, s_save_dir, MAX_PATH);
    } else {
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, save_base))) {
            swprintf_s(s_save_dir, MAX_PATH, L"%s\\xboxrecomp", save_base);
        } else {
            GetCurrentDirectoryW(MAX_PATH, s_save_dir);
            wcscat_s(s_save_dir, MAX_PATH, L"\\SaveData");
        }
    }

    size_t len = wcslen(s_game_dir);
    if (len > 0 && s_game_dir[len - 1] == L'\\')
        s_game_dir[len - 1] = L'\0';
    prefetch_game_metadata(s_game_dir);
    file_ahead_start(s_game_dir);

    len = wcslen(s_save_dir);
    if (len > 0 && s_save_dir[len - 1] == L'\\')
        s_save_dir[len - 1] = L'\0';

    /* Absolute, because SHCreateDirectoryExW below only accepts a fully
     * qualified path: handed the relative "saves" a host passes, it fails with
     * ERROR_BAD_PATHNAME and creates nothing. The partition images then cannot
     * be created either, and a title that opens \Device\Harddisk0\Partition1\
     * at boot gets STATUS_OBJECT_PATH_NOT_FOUND and quits to the dashboard.
     * It only ever worked where someone had made the directory by hand. */
    {
        WCHAR full[MAX_PATH];
        if (GetFullPathNameW(s_save_dir, MAX_PATH, full, NULL))
            wcscpy_s(s_save_dir, MAX_PATH, full);
    }

    /* RECOMP_CACHE_DIR: the root for the cache partitions, created if
     * missing; <save>\Cache otherwise. They are the title's disposable
     * installs (Forza Motorsport puts hundreds of MB of cabs and track
     * caches there on first boot), so a fast drive suits them and the
     * saves need not move with them. Handled like RECOMP_SAVE_DIR above,
     * and made absolute and normalised for the same reason the save dir
     * is -- and because the wipe below trusts the path's shape.
     *
     * RECOMP_CACHE_VOLATILE: the cache partitions start empty on every run,
     * as if they were memory, so the title sees a first boot each time.
     * Decided before the partition images are made, since those of the
     * cache partitions are reset with the folders. */
    {
        const char *ov = getenv("RECOMP_CACHE_DIR");
        const char *vol = getenv("RECOMP_CACHE_VOLATILE");
        int n = (ov && ov[0])
              ? MultiByteToWideChar(CP_UTF8, 0, ov, -1, s_cache_dir, MAX_PATH) : 0;
        if (ov && ov[0] && (n == 0 || n > MAX_PATH - 96)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                     "RECOMP_CACHE_DIR %s: %s; using the default cache dir",
                     ov, n == 0 ? "conversion failed (longer than MAX_PATH?)" : "too long for the paths under it");
            ov = NULL;
        }
        if (ov && ov[0]) {
            WCHAR full[MAX_PATH];
            for (WCHAR *p = s_cache_dir; *p; p++)
                if (*p == L'/') *p = L'\\';
            if (GetFullPathNameW(s_cache_dir, MAX_PATH, full, NULL))
                wcscpy_s(s_cache_dir, MAX_PATH, full);
            len = wcslen(s_cache_dir);
            if (len > 3 && s_cache_dir[len - 1] == L'\\')
                s_cache_dir[len - 1] = L'\0';
        } else {
            swprintf_s(s_cache_dir, MAX_PATH, L"%s\\Cache", s_save_dir);
        }
        s_cache_volatile = vol && vol[0] && strcmp(vol, "0") != 0;
        vol = getenv("RECOMP_CACHE_KEEP");
        if (vol && vol[0] && strcmp(vol, "0") != 0) {
            /* What the copies come from: the title's folder and program. */
            WIN32_FILE_ATTRIBUTE_DATA xbe;
            WCHAR p[MAX_PATH];
            char dir8[MAX_PATH];
            memset(&xbe, 0, sizeof xbe);
            if (_snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\default.xbe", s_game_dir) > 0)
                GetFileAttributesExW(p, GetFileExInfoStandard, &xbe);
            if (!WideCharToMultiByte(CP_UTF8, 0, s_game_dir, -1, dir8, sizeof dir8, NULL, NULL))
                dir8[0] = 0;
            snprintf(s_cache_tag, sizeof s_cache_tag, "%s %lu %08lX%08lX", dir8, xbe.nFileSizeLow,
                     xbe.ftLastWriteTime.dwHighDateTime, xbe.ftLastWriteTime.dwLowDateTime);
            s_cache_keep = TRUE;
            s_cache_volatile = !cache_keep_take(s_cache_dir, s_cache_tag, getenv("RECOMP_CACHE_SCRATCH"));
            fprintf(stderr, "  [CACHE] %s\n", s_cache_volatile ? "starts empty" : "kept from the last run");
        }
    }

    /* Create the save-side directories. T:/U:/Z: map into subdirectories of
     * save_dir, and a title that opens a file there with a create disposition
     * fails if the parent does not exist -- which reads as "cannot create save
     * file" and sends the title down its init-failure path. Halo asserts
     * exactly that at saved games/game_state_xbox.c:97 and then unwinds,
     * clearing global_d3d_device on the way out, so a missing directory
     * surfaces as a graphics failure.
     *
     * Cheap and idempotent: SHCreateDirectoryExW builds intermediates and is
     * happy if they already exist. */
    {
        static const WCHAR *subs[] = { L"TitleData", L"UserData",
                                       L"SystemData" };
        WCHAR image[MAX_PATH];
        WCHAR dir[MAX_PATH];
        SHCreateDirectoryExW(NULL, s_save_dir, NULL);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            swprintf_s(dir, MAX_PATH, L"%s\\%s", s_save_dir, subs[i]);
            SHCreateDirectoryExW(NULL, dir, NULL);
        }
        /* The cache partitions' folders, emptied first in the volatile
         * mode -- each only if the guard agrees it is ours to empty; if it
         * does not, the mode is off for the run and says why, rather than
         * running with a cache it cannot clear. The folder itself stays:
         * the title opens the partition root as a directory. */
        SHCreateDirectoryExW(NULL, s_cache_dir, NULL);
        for (int p = 3; p <= 5; p++) {
            swprintf_s(dir, MAX_PATH, L"%s\\Partition%d", s_cache_dir, p);
            if (s_cache_volatile) {
                if (xbox_cache_wipe_allowed(s_cache_dir, dir)) {
                    cache_wipe_tree(dir, 0);
                } else {
                    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                             "RECOMP_CACHE_VOLATILE: %S is not a cache folder this "
                             "runtime may empty (the cache root must be a folder "
                             "below a drive root, outside the saves); the cache "
                             "is kept", dir);
                    s_cache_volatile = FALSE;
                    s_cache_keep = FALSE;
                }
            }
            SHCreateDirectoryExW(NULL, dir, NULL);
        }
        swprintf_s(dir, MAX_PATH, L"%s\\Cache", s_save_dir);
        if (_wcsicmp(dir, s_cache_dir) == 0)
            cache_notice_old_files();
        swprintf_s(image, MAX_PATH, L"%s\\%s", s_save_dir, XBOX_DISK_IMAGE_NAME);
        xbox_write_partition_table(image);
        /* The other partition devices, sized to the same geometry the table
         * above describes, so a title that asks the device how big it is gets
         * an answer consistent with the table it just read. Marked sparse
         * first: the cache partitions are 750 MB each and none of that is
         * touched until something writes to it.
         *
         * In the volatile mode the cache partitions' images start over too:
         * the FATX header XAPI wrote there is what says the volume is
         * formatted, and a first boot has no such volume. */
        {
            for (int p = 1; p <= 5; p++) {
                HANDLE h;
                DWORD ret;
                LARGE_INTEGER end;
                int fresh = s_cache_volatile && p >= 3;

                swprintf_s(image, MAX_PATH, L"%s\\Partition%d.img",
                           s_save_dir, p);
                h = CreateFileW(image, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                fresh ? CREATE_ALWAYS : OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (h == INVALID_HANDLE_VALUE)
                    continue;
                DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0,
                                &ret, NULL);
                end.QuadPart = (LONGLONG)(s_part_sectors[p] * 512ull);
                if (SetFilePointerEx(h, end, NULL, FILE_BEGIN))
                    SetEndOfFile(h);
                CloseHandle(h);
            }
        }
    }

    /* RECOMP_SAVE_DIR: the root for the title's UDATA, TDATA and CACHE,
     * created if missing. Absolute; under Wine a DOS path (Z:\home\...) is safest. */
    {
        const char *ov = getenv("RECOMP_SAVE_DIR");
        /* Room for the longest suffix the rules append (UDATA\<title id>\
         * <save>\<file>); a longer root would only truncate later. */
        int n = (ov && ov[0])
              ? MultiByteToWideChar(CP_UTF8, 0, ov, -1, s_user_dir, MAX_PATH) : 0;
        if (ov && ov[0] && (n == 0 || n > MAX_PATH - 96)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                     "RECOMP_SAVE_DIR %s: %s; using the default save dir",
                     ov, n == 0 ? "conversion failed (longer than MAX_PATH?)" : "too long for the paths under it");
            ov = NULL;
        }
        if (ov && ov[0]) {
            for (WCHAR *p = s_user_dir; *p; p++)
                if (*p == L'/') *p = L'\\';
            len = wcslen(s_user_dir);
            if (len > 3 && s_user_dir[len - 1] == L'\\')
                s_user_dir[len - 1] = L'\0';
            SHCreateDirectoryExW(NULL, s_user_dir, NULL);
        } else {
            wcscpy_s(s_user_dir, MAX_PATH, s_save_dir);
        }

        /* Saves still in the game dir stay there (s_user_in_game). */
        for (int k = 0; k < 2; k++) {
            static const WCHAR *names[2] = { L"UDATA", L"TDATA" };
            WCHAR in_save[MAX_PATH], in_game[MAX_PATH];
            DWORD fa, fg;
            swprintf_s(in_save, MAX_PATH, L"%s\\%s", s_save_dir, names[k]);
            swprintf_s(in_game, MAX_PATH, L"%s\\%s", s_game_dir, names[k]);
            fa = GetFileAttributesW(in_save);
            fg = GetFileAttributesW(in_game);
            s_user_in_game[k] = !(ov && ov[0]) && fa == INVALID_FILE_ATTRIBUTES
                             && fg != INVALID_FILE_ATTRIBUTES
                             && (fg & FILE_ATTRIBUTE_DIRECTORY);
            if (s_user_in_game[k])
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "%S: saves found here and not in the save dir; kept "
                         "here (move it to %S to use the save dir)",
                         in_game, in_save);
        }
    }

    s_initialized = TRUE;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%S, save=%S, user data=%S, cache=%S%s",
             s_game_dir, s_save_dir, s_user_dir, s_cache_dir,
             s_cache_volatile ? " (volatile)" : "");
}

/* The host path the last translation produced.
 *
 * A caller that wants to act on the file a title just opened -- playing an FMV
 * the host can decode itself, say -- has the guest path but not the host one,
 * and re-deriving it would duplicate every rule above. */
/* Thread-local: several threads open files at once, and a plain static let one
 * thread's translation overwrite another's between the translate and the read.
 * That showed up as the FMV trigger firing on roughly two runs in three. */

static void xbox_remember_host_path(const wchar_t *p)
{
    if (p) wcsncpy_s(s_last_host_path_shared, MAX_PATH, p, _TRUNCATE);
}



BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    const char*  remainder = NULL;
    const WCHAR* base_dir  = NULL;
    const char*  sub_dir   = NULL;
    int          skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
    }

    if (xbox_partition_device_path(xbox_path, host_path_buf, buf_size)) {
        if (xbox_trace_line(&s_path_lines, "[PATH]")) {
            fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
            fflush(stderr);
        }
        return TRUE;
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = rule_match(xbox_path, &s_rules[i]);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save == 3 ? s_cache_dir
                      : s_rules[i].to_save == 2 ? USER_RULE_DIR(&s_rules[i])
                      : s_rules[i].to_save     ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].sub_win;
            goto translate;
        }
    }

    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    MultiByteToWideChar(CP_ACP, 0, xbox_path, -1, host_path_buf, buf_size);
    return TRUE;

translate:
    if (g_xbox_path_hook)
        g_xbox_path_hook(xbox_path);
    if (xbox_trace_line(&s_path_lines, "[PATH]")) {
        fprintf(stderr, "  [PATH] %s\n", xbox_path);
        fflush(stderr);
    }
    {
        WCHAR remainder_wide[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, remainder, -1, remainder_wide, MAX_PATH);

        for (WCHAR* p = remainder_wide; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }

        if (sub_dir) {
            WCHAR sub_wide[MAX_PATH];
            MultiByteToWideChar(CP_ACP, 0, sub_dir, -1, sub_wide, MAX_PATH);
            swprintf_s(host_path_buf, buf_size, L"%s%s\\%s", base_dir, sub_wide, remainder_wide);

            WCHAR dir_path[MAX_PATH];
            swprintf_s(dir_path, MAX_PATH, L"%s%s", base_dir, sub_wide);
            CreateDirectoryW(base_dir, NULL);
            CreateDirectoryW(dir_path, NULL);
        } else {
            swprintf_s(host_path_buf, buf_size, L"%s\\%s", base_dir, remainder_wide);
        }

        /* An empty remainder means the title opened the device itself, so
         * the join above leaves a trailing separator -- which CreateFileW
         * rejects even with FILE_FLAG_BACKUP_SEMANTICS, turning an existing
         * directory into STATUS_OBJECT_PATH_NOT_FOUND. */
        {
            size_t n = wcslen(host_path_buf);
            while (n > 1 && (host_path_buf[n - 1] == L'\\'
                             || host_path_buf[n - 1] == L'/'))
                host_path_buf[--n] = L'\0';
        }

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %S", xbox_path, host_path_buf);
        xbox_remember_host_path(host_path_buf);
        return TRUE;
    }
}

/* ======================================================================== */
#else /* !_WIN32  -- POSIX / Linux */
/* ======================================================================== */

#include <unistd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <strings.h>

static char s_game_dir[MAX_PATH];
static char s_save_dir[MAX_PATH];
static char s_user_dir[MAX_PATH];   /* UDATA/TDATA/TitleCache root: s_save_dir or RECOMP_SAVE_DIR */
static char s_cache_dir[MAX_PATH];  /* Partition3-5 root: s_save_dir/Cache or RECOMP_CACHE_DIR */
static BOOL s_cache_volatile = FALSE;
static BOOL s_initialized = FALSE;

int xbox_cache_volatile(void)
{
    return s_cache_volatile;
}

int xbox_cache_kept(void)          /* RECOMP_CACHE_KEEP: Win32 only */
{
    return 0;
}

/* As the Win32 one: a host path under the cache root. */
int xbox_host_path_in_cache(const xbox_host_char *host_path)
{
    size_t n = strlen(s_cache_dir);

    if (!host_path || !n)
        return 0;
    return strncmp(host_path, s_cache_dir, n) == 0 && host_path[n] == '/';
}

/* As the Win32 one: dir must be root/PartitionN, N 3 to 5, with root an
 * absolute, normalised path that is not "/" and lies in no save tree. */
int xbox_cache_wipe_allowed(const xbox_host_char *root, const xbox_host_char *dir)
{
    static const char *const saved[] = { "UDATA", "TDATA", "TitleCache" };
    size_t rn, dn, i, start;

    if (!root || !dir)
        return 0;
    rn = strlen(root);
    dn = strlen(dir);
    if (rn < 2 || root[0] != '/' || root[rn - 1] == '/')
        return 0;
    if (strstr(root, "/..") || strstr(root, "/./") || strstr(root, "//"))
        return 0;
    for (start = 1, i = 1; i <= rn; i++) {
        if (i == rn || root[i] == '/') {
            size_t k;
            for (k = 0; k < sizeof saved / sizeof saved[0]; k++)
                if (i - start == strlen(saved[k])
                    && strncmp(root + start, saved[k], i - start) == 0)
                    return 0;
            start = i + 1;
        }
    }
    if (dn != rn + 11 || strncmp(dir, root, rn) != 0 || dir[rn] != '/')
        return 0;
    if (strncmp(dir + rn + 1, "Partition", 9) != 0)
        return 0;
    return dir[rn + 10] >= '3' && dir[rn + 10] <= '5';
}

/* Delete everything under dir, not dir itself. lstat, so a symbolic link
 * inside is unlinked as the link it is and its target is never entered: a
 * title cannot make one, so one there is the user's. */
static void cache_wipe_tree(const char *dir, int depth)
{
    char child[MAX_PATH];
    struct dirent *e;
    struct stat st;
    DIR *d;

    if (depth > 32)         /* deeper than any FATX tree the console allows */
        return;
    d = opendir(dir);
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (snprintf(child, sizeof child, "%s/%s", dir, e->d_name) >= (int)sizeof child) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %s/%s: too long, kept",
                     dir, e->d_name);
            continue;
        }
        if (lstat(child, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            cache_wipe_tree(child, depth + 1);
            if (rmdir(child) != 0)
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %s: %s",
                         child, strerror(errno));
        } else if (unlink(child) != 0) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "cache wipe: %s: %s",
                     child, strerror(errno));
        }
    }
    closedir(d);
}

/* As the Win32 one: a Cache folder an earlier build filled, whose files
 * belong to no one partition now. */
static void cache_notice_old_files(void)
{
    struct dirent *e;
    DIR *d = opendir(s_cache_dir);
    int old = 0;

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (strncmp(e->d_name, "Partition", 9) == 0 && e->d_name[9] >= '3'
            && e->d_name[9] <= '5' && !e->d_name[10])
            continue;
        old++;
    }
    closedir(d);
    if (old)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                 "%s: %d entr%s from an earlier build's shared cache folder; the "
                 "cache partitions now use Partition3, Partition4 and Partition5 "
                 "under it, and the title rebuilds them. Delete the rest to "
                 "reclaim the space.", s_cache_dir, old, old == 1 ? "y" : "ies");
}

/* As the Win32 one above: the cluster size in partition n's FATX header,
 * 0 when it has none. */
uint32_t xbox_partition_cluster_bytes(int n)
{
    char path[MAX_PATH];
    unsigned char hdr[16];
    size_t got;
    FILE *f;
    uint32_t spc;

    if (n < 0 || n > 9)
        return 0;
    snprintf(path, sizeof path, "%s/Partition%d.img", s_save_dir, n);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    got = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    if (got != sizeof hdr || memcmp(hdr, "FATX", 4) != 0)
        return 0;
    spc = (uint32_t)hdr[8] | (uint32_t)hdr[9] << 8 | (uint32_t)hdr[10] << 16
        | (uint32_t)hdr[11] << 24;
    return spc && spc <= 1024 && !(spc & (spc - 1)) ? spc * 512u : 0;
}

/* Strip a single trailing '/' (but never the root '/'). */
static void strip_trailing_slash(char* s)
{
    size_t len = strlen(s);
    if (len > 1 && s[len - 1] == '/')
        s[len - 1] = '\0';
}

/* Recursively create a directory and all missing parents. */
static void mkdir_p(const char* path)
{
    char tmp[MAX_PATH];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return;
    memcpy(tmp, path, len + 1);

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
}

/* The Xbox's file systems ignore case and titles rely on it: a title asks
 * for D:\Data\movies\INTRO.bik where the disc has Movies/intro.bik. Each
 * component of `path` after its first `keep` bytes takes the spelling of the
 * entry in its directory that matches it ignoring case. A component nothing
 * matches -- a file about to be created -- and everything after it stays as
 * asked.
 *
 * Every component is read from its directory, including ones lstat already
 * finds. Returning early when the path exists as spelled is tempting, and was
 * how this was written: the folding is only needed where the open would
 * otherwise fail. True of the open, false of the name. On a case-insensitive
 * host lstat succeeds for any spelling, so macOS handed back whatever the
 * title asked for while Linux handed back what the disc holds, and two hosts
 * disagreeing about a translated path is worse than the readdir. */
static void fold_case(char *path, size_t keep)
{
    char *comp = path + keep;

    while (*comp == '/')
        comp++;

    while (*comp) {
        char *end = strchr(comp, '/');
        char save = end ? *end : '\0';
        char cand[256];
        int exact = 0, folded = 0;
        size_t len;
        DIR *d;
        struct dirent *e;
        char parent_end;

        if (end)
            *end = '\0';
        len = strlen(comp);

        parent_end = comp[-1];
        comp[-1] = '\0';
        d = opendir(comp == path + 1 ? "/" : path);
        comp[-1] = parent_end;

        /* `comp` is left alone until the directory has been read. Folding it
         * in place mid-scan would leave later comparisons matching the
         * spelling this loop just wrote rather than the one the caller asked
         * for, so an exact match after a case-insensitive one would never be
         * seen. */
        while (d && (e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, comp) == 0) {
                exact = 1;                        /* as asked: nothing to do */
                break;
            }
            if (!folded && len < sizeof cand && strlen(e->d_name) == len
                    && strcasecmp(e->d_name, comp) == 0) {
                memcpy(cand, e->d_name, len);
                folded = 1;                       /* keep reading for an exact */
            }
        }
        if (d)
            closedir(d);
        if (!exact && folded)
            memcpy(comp, cand, len);              /* case differs, length does not */

        if (end)
            *end = save;
        if (!(exact || folded) || !end)
            return;
        comp = end + 1;
    }
}
void xbox_path_init(const char* game_dir, const char* save_dir)
{
    if (game_dir) {
        snprintf(s_game_dir, sizeof(s_game_dir), "%s", game_dir);
    } else {
        /* Neutral default: CWD/"game", the layout game projects use. */
        char cwd[MAX_PATH];
        if (!getcwd(cwd, sizeof(cwd)))
            snprintf(cwd, sizeof(cwd), ".");
        snprintf(s_game_dir, sizeof(s_game_dir), "%s/game", cwd);
    }

    if (save_dir) {
        snprintf(s_save_dir, sizeof(s_save_dir), "%s", save_dir);
    } else {
        /* XDG base-directory spec: $XDG_DATA_HOME or ~/.local/share */
        const char* xdg = getenv("XDG_DATA_HOME");
        if (xdg && xdg[0]) {
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/xboxrecomp", xdg);
        } else {
            const char* home = getenv("HOME");
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/.local/share/xboxrecomp",
                     (home && home[0]) ? home : ".");
        }
    }

    strip_trailing_slash(s_game_dir);
    strip_trailing_slash(s_save_dir);

    /* RECOMP_CACHE_DIR and RECOMP_CACHE_VOLATILE, as the Win32 backend
     * takes them: the cache partitions' root (default <save>/Cache), and
     * whether they start empty on every run. Resolved through realpath
     * once it exists, so the wipe guard sees an absolute, normalised path. */
    {
        const char *ov = getenv("RECOMP_CACHE_DIR");
        const char *vol = getenv("RECOMP_CACHE_VOLATILE");
        if (ov && ov[0]) {
            char *real;
            snprintf(s_cache_dir, sizeof(s_cache_dir), "%s", ov);
            strip_trailing_slash(s_cache_dir);
            mkdir_p(s_cache_dir);
            real = realpath(s_cache_dir, NULL);
            if (real) {
                snprintf(s_cache_dir, sizeof(s_cache_dir), "%s", real);
                free(real);
            }
        } else {
            snprintf(s_cache_dir, sizeof(s_cache_dir), "%s/Cache", s_save_dir);
        }
        s_cache_volatile = vol && vol[0] && strcmp(vol, "0") != 0;
    }

    /* The save-side directories and the partition device images, as the
     * Win32 backend makes them. Without Partition0.img a title's
     * utility-drive mount fails to read the partition table, and a title
     * that treats that as fatal quick-reboots. */
    {
        static const char *subs[] = { "TitleData", "UserData",
                                      "SystemData" };
        char path[MAX_PATH];
        unsigned char sector[512];
        int fd;

        mkdir_p(s_save_dir);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            snprintf(path, sizeof(path), "%s/%s", s_save_dir, subs[i]);
            mkdir_p(path);
        }

        /* The cache partitions' folders, emptied first in the volatile
         * mode when the guard allows; when it does not, the mode is off for
         * the run and says why. The folder itself stays: the title opens
         * the partition root as a directory. */
        mkdir_p(s_cache_dir);
        for (int part = 3; part <= 5; part++) {
            snprintf(path, sizeof(path), "%s/Partition%d", s_cache_dir, part);
            if (s_cache_volatile) {
                if (xbox_cache_wipe_allowed(s_cache_dir, path)) {
                    cache_wipe_tree(path, 0);
                } else {
                    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                             "RECOMP_CACHE_VOLATILE: %s is not a cache folder this "
                             "runtime may empty (the cache root must be an absolute "
                             "folder below /, outside the saves); the cache is kept",
                             path);
                    s_cache_volatile = FALSE;
                }
            }
            mkdir_p(path);
        }
        snprintf(path, sizeof(path), "%s/Cache", s_save_dir);
        if (strcmp(path, s_cache_dir) == 0)
            cache_notice_old_files();

        snprintf(path, sizeof(path), "%s/Partition0.img", s_save_dir);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) {
            xbox_build_partition_table(sector);
            if (pwrite(fd, sector, sizeof(sector), XBOX_PART_TABLE_OFFSET)
                    != (ssize_t)sizeof(sector))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "%s: partition table write failed: %s",
                         path, strerror(errno));
            close(fd);
        } else {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "%s: %s",
                     path, strerror(errno));
        }

        /* The other partition devices, sized to the table. ftruncate leaves
         * a hole on the filesystems this runs on, so the 750 MB cache
         * partitions cost nothing until something writes to them. An image
         * that is already there keeps its contents; only the size is set --
         * except the cache partitions' in the volatile mode, which start
         * over with their folders: the FATX header XAPI wrote is what says
         * the volume is formatted, and a first boot has no such volume. */
        for (int part = 1; part <= 5; part++) {
            int fresh = s_cache_volatile && part >= 3;
            snprintf(path, sizeof(path), "%s/Partition%d.img", s_save_dir, part);
            fd = open(path, O_WRONLY | O_CREAT | (fresh ? O_TRUNC : 0), 0644);
            if (fd < 0)
                continue;
            if (ftruncate(fd, (off_t)(s_part_sectors[part] * 512ull)) != 0)
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "%s: ftruncate: %s",
                         path, strerror(errno));
            close(fd);
        }
    }

    /* RECOMP_SAVE_DIR: the root for the title's UDATA, TDATA and CACHE,
     * created if missing, so a scripted run can start from an empty save. */
    {
        const char* ov = getenv("RECOMP_SAVE_DIR");
        if (ov && ov[0]) {
            snprintf(s_user_dir, sizeof(s_user_dir), "%s", ov);
            strip_trailing_slash(s_user_dir);
            mkdir_p(s_user_dir);
        } else {
            snprintf(s_user_dir, sizeof(s_user_dir), "%s", s_save_dir);
        }

        /* Saves still in the game dir stay there (s_user_in_game). */
        for (int k = 0; k < 2; k++) {
            static const char *names[2] = { "UDATA", "TDATA" };
            char in_save[MAX_PATH], in_game[MAX_PATH];
            struct stat sa, sg;
            snprintf(in_save, sizeof(in_save), "%s/%s", s_save_dir, names[k]);
            snprintf(in_game, sizeof(in_game), "%s/%s", s_game_dir, names[k]);
            s_user_in_game[k] = !(ov && ov[0]) && stat(in_save, &sa) != 0
                             && stat(in_game, &sg) == 0 && S_ISDIR(sg.st_mode);
            if (s_user_in_game[k])
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "%s: saves found here and not in the save dir; kept "
                         "here (move it to %s to use the save dir)",
                         in_game, in_save);
        }
    }

    s_initialized = TRUE;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%s, save=%s, user data=%s, cache=%s%s",
             s_game_dir, s_save_dir, s_user_dir, s_cache_dir,
             s_cache_volatile ? " (volatile)" : "");
}

BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    const char* remainder = NULL;
    const char* base_dir  = NULL;
    const char* sub_dir   = NULL;
    int         skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
    }

    {
        int digit = xbox_partition_device_digit(xbox_path);
        if (digit) {
            snprintf(host_path_buf, buf_size, "%s/Partition%c.img",
                     s_save_dir, digit);
            if (xbox_trace_line(&s_path_lines, "[PATH]")) {
                fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
                fflush(stderr);
            }
            return TRUE;
        }
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = rule_match(xbox_path, &s_rules[i]);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save == 3 ? s_cache_dir
                      : s_rules[i].to_save == 2 ? USER_RULE_DIR(&s_rules[i])
                      : s_rules[i].to_save     ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].sub_posix;
            goto translate;
        }
    }

    /* Unrecognized path: pass through, just normalize separators. */
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    snprintf(host_path_buf, buf_size, "%s", xbox_path);
    for (char* p = host_path_buf; *p; p++)
        if (*p == '\\') *p = '/';
    return TRUE;

translate:
    {
        char remainder_posix[MAX_PATH];
        snprintf(remainder_posix, sizeof(remainder_posix), "%s", remainder);

        /* Xbox paths use backslashes -> POSIX slashes. */
        for (char* p = remainder_posix; *p; p++)
            if (*p == '\\') *p = '/';

        if (sub_dir) {
            snprintf(host_path_buf, buf_size, "%s%s/%s",
                     base_dir, sub_dir, remainder_posix);

            /* Ensure the save directory tree exists. */
            char dir_path[MAX_PATH];
            snprintf(dir_path, sizeof(dir_path), "%s%s", base_dir, sub_dir);
            mkdir_p(dir_path);
        } else {
            snprintf(host_path_buf, buf_size, "%s/%s", base_dir, remainder_posix);
        }

        {
            size_t n = strlen(host_path_buf);
            while (n > 1 && host_path_buf[n - 1] == '/')
                host_path_buf[--n] = '\0';
        }
        fold_case(host_path_buf, strlen(base_dir));

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %s", xbox_path, host_path_buf);
        /* As the Win32 backend does: the bridge reads back the host path
         * the call it just made translated (the missing-file report, the
         * FMV hook). Bytes widen one to one; the readers narrow them the
         * same way, so ASCII host paths survive and others are out of
         * scope on both backends. */
        {
            size_t k;
            for (k = 0; k + 1 < MAX_PATH && host_path_buf[k]; k++)
                s_last_host_path_shared[k] = (wchar_t)(unsigned char)host_path_buf[k];
            s_last_host_path_shared[k] = 0;
        }
        return TRUE;
    }
}

#endif /* _WIN32 */
