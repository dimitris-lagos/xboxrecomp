/*
 * cache_keep.h -- the cache partitions from one run to the next, when they
 * are known to be whole.
 *
 * A title copies hundreds of megabytes to its cache drives at boot. Emptied
 * at every start (RECOMP_CACHE_VOLATILE) they are always right, and the title
 * copies all of it again each time, while the player is in the menus. Kept as
 * they are, a run that ended in the middle of a copy breaks every later boot.
 *
 * So with RECOMP_CACHE_KEEP=1 a run that ends in order leaves a list of the
 * files, their sizes and times (<root>/kept.txt), and the next start keeps
 * the cache only if there is such a list and it is still exact. The start
 * takes the list away, so a run that crashes or is killed leaves none. No list
 * is written when a file of the cache is still open for writing, or when the
 * title reported bad data (xbox_cache_doubt). In all these cases the next
 * start empties the cache.
 *
 * RECOMP_CACHE_SCRATCH: beginnings of file names, separated by ';', that the
 * title holds open for writing all the time (a replay's recording). They are
 * not part of the list, and are deleted at a start that keeps the cache.
 * A name after "+" stays instead, and only has to be there: a small file
 * in which the title notes what is installed, and which it never closes.
 */
#ifndef XBOX_CACHE_KEEP_H
#define XBOX_CACHE_KEEP_H

#ifdef __cplusplus
extern "C" {
#endif

/* The title found bad data: do not keep the cache after this run. */
void xbox_cache_doubt(void);
/* The run ends in order. Nothing happens unless the cache is to be kept. */
void xbox_cache_leave(void);

#ifdef _WIN32
#include <wchar.h>
/* At the start, before anything is emptied: 1 when the cache under root is
 * whole and stays. `tag` names what the copies were made from. */
int  cache_keep_take(const wchar_t *root, const char *tag, const char *scratch);
/* 1 when the list was written. */
int  cache_keep_write(const wchar_t *root, const char *tag, const char *scratch);
#endif

#ifdef __cplusplus
}
#endif
#endif
