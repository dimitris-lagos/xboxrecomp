/*
 * Whole frames as the pushbuffer executor got them, for playing them again
 * without the title: against another back end, or the same one changed.
 *
 *   RECOMP_PB_CAPTURE=<folder>        when <folder>/now appears, the next frames
 *   RECOMP_PB_CAPTURE_FRAMES=<n>      (2) go to <folder>/frames-<number>.pbcap
 *
 * The file: Nv2aPbCaptureHead, the contiguous memory as the first frame began,
 * the methods (subchannel << 16 | method, parameter), the memory at the end.
 * It holds the title's own data: it is for the machine it was made on.
 * Included by nv2a_pb_exec.c only (and by a player, for the head).
 */
#ifndef NV2A_PB_CAPTURE_H
#define NV2A_PB_CAPTURE_H

#include <stdint.h>

#define NV2A_PB_CAPTURE_MAGIC 0x31504250u       /* "PBP1" */

typedef struct {
    uint32_t magic, contig_base, contig_size, method_count, frames;
    uint32_t reg[0x800];                        /* the 3D class's, as the first frame began */
    uint32_t program[136][4];
    float    constants[192][4];
} Nv2aPbCaptureHead;

#ifdef NV2A_PB_CAPTURE_IMPLEMENTATION
#ifdef _WIN32

static int s_capture;           /* methods are being kept: the short paths stand aside */
static FILE *s_capture_file;
static uint32_t *s_capture_words, s_capture_room;
static Nv2aPbCaptureHead s_capture_head;
static uint32_t s_capture_left;

static void capture_memory(void)
{
    static uint8_t block[0x10000];
    const uint8_t *base = (const uint8_t *)xbox_GetMemoryOffset() + XBOX_CONTIG_BASE;
    uint32_t at;

    for (at = 0; at < s_capture_head.contig_size; at += sizeof block) {
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), base + at, block, sizeof block, &got)
            || got != sizeof block)
            memset(block, 0, sizeof block);     /* not mapped, or not all of it */
        fwrite(block, 1, sizeof block, s_capture_file);
    }
}

static void capture_word(uint32_t subch, uint32_t method, uint32_t param)
{
    uint32_t n = s_capture_head.method_count;

    if (n == s_capture_room) {
        uint32_t room = s_capture_room ? s_capture_room * 2 : 1u << 20;
        uint32_t *more = (uint32_t *)realloc(s_capture_words, (size_t)room * 8);
        if (!more)
            return;
        s_capture_words = more;
        s_capture_room = room;
    }
    s_capture_words[2 * n] = subch << 16 | method;
    s_capture_words[2 * n + 1] = param;
    s_capture_head.method_count = n + 1;
}

static void capture_end(void)
{
    int ok;

    s_capture = 0;
    fwrite(s_capture_words, 8, s_capture_head.method_count, s_capture_file);
    capture_memory();
    rewind(s_capture_file);
    fwrite(&s_capture_head, sizeof s_capture_head, 1, s_capture_file);
    ok = !ferror(s_capture_file);
    ok &= fclose(s_capture_file) == 0;
    s_capture_file = NULL;
    fprintf(stderr, "[PBCAP] %u frames, %u methods%s\n", s_capture_head.frames,
            s_capture_head.method_count, ok ? "" : ": writing FAILED");
    free(s_capture_words);
    s_capture_words = NULL;
    s_capture_room = 0;
}

/* At every FLIP_STALL, after it was kept and before it is carried out. */
static void capture_flip(const uint32_t *reg)
{
    static const char *dir = (const char *)-1;
    static unsigned number;
    char path[1024];
    const char *e;

    if (dir == (const char *)-1)
        dir = getenv("RECOMP_PB_CAPTURE");
    if (!dir || !*dir)
        return;
    if (s_capture) {
        if (--s_capture_left == 0)
            capture_end();
        return;
    }
    snprintf(path, sizeof path, "%s/now", dir);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES || !DeleteFileA(path))
        return;
    snprintf(path, sizeof path, "%s/frames-%03u.pbcap", dir, number++);
    if ((s_capture_file = fopen(path, "wb")) == NULL) {
        fprintf(stderr, "[PBCAP] cannot write %s\n", path);
        return;
    }
    memset(&s_capture_head, 0, sizeof s_capture_head);
    s_capture_head.magic = NV2A_PB_CAPTURE_MAGIC;
    s_capture_head.contig_base = XBOX_CONTIG_BASE;
    s_capture_head.contig_size = g_xbox_contig_size;
    s_capture_left = (e = getenv("RECOMP_PB_CAPTURE_FRAMES")) != NULL && atoi(e) > 0
                   ? (uint32_t)atoi(e) : 2;
    s_capture_head.frames = s_capture_left;
    memcpy(s_capture_head.reg, reg, sizeof s_capture_head.reg);
    memcpy(s_capture_head.program, nv2a_vsh_program_memory(), sizeof s_capture_head.program);
    memcpy(s_capture_head.constants, nv2a_vsh_constants(), sizeof s_capture_head.constants);
    fwrite(&s_capture_head, sizeof s_capture_head, 1, s_capture_file);
    capture_memory();
    s_capture = 1;
}

#else
enum { s_capture = 0 };
static void capture_word(uint32_t subch, uint32_t method, uint32_t param)
{ (void)subch; (void)method; (void)param; }
static void capture_flip(const uint32_t *reg) { (void)reg; }
#endif
#endif /* NV2A_PB_CAPTURE_IMPLEMENTATION */
#endif
