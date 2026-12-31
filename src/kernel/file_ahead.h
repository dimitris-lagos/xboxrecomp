/*
 * file_ahead.h -- files a title streams, in memory before it asks for them.
 *
 * A title that plays music from a file may read it inside its own lock: the
 * XDK's WMA decoder starts a song by taking its lock, reading the first 64 KB
 * and waiting for them. Every thread that asks the decoder anything meanwhile
 * waits for the disk too, so a song that begins during play costs a frame of
 * 60-540 ms on an old hard disk.
 *
 * RECOMP_FILE_AHEAD names folders of the game directory, separated by ';'.
 * The start of every file in them (and one folder below) is read once by a
 * thread of its own and kept. When the title reads a block of such a file, that
 * thread fetches the block after it. A read that is not in memory yet goes to
 * the disk as before, and nothing ever waits for the thread.
 *
 * The files must not change while the title runs: name read-only data only.
 */
#ifndef XBOX_FILE_AHEAD_H
#define XBOX_FILE_AHEAD_H

#include <stdint.h>

#define FILE_AHEAD_HEAD (128u * 1024u)      /* kept of each file */

#ifdef _WIN32
#include <windows.h>
/* Once, with the game directory; without RECOMP_FILE_AHEAD it does nothing. */
void file_ahead_start(const wchar_t *base);
/* The title opened a file / closed it. `token` is its own name for the handle. */
void file_ahead_open(uint32_t token, HANDLE h);
void file_ahead_close(uint32_t token);
/* The bytes at `offset`, when all that ReadFile would deliver is in memory:
 * their number. 0: not here, read the file. */
uint32_t file_ahead_read(uint32_t token, int64_t offset, uint32_t length, void *to);
/* For tests: 1 once every start is read and no block is asked for. */
int file_ahead_idle(void);
#endif

#endif
