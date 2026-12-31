#pragma once
/* Index lists sent once.
 *
 * D3D copies the indices of every draw into the pushbuffer. Most of them are a
 * mesh's own, the same from frame to frame, and each copy costs again on the
 * way: in the title, in the executor, in the back end. A title's draw call
 * (or whoever stands in for it) asks here first. A list seen before, whose
 * pages the guest has not written since (guest_dirty.h), is kept in a copy, and
 * the draw sends one word that names it: NV2A_INDEX_LIST_METHOD, no method of
 * the NV2A, taken between BEGIN and END where the indices would stand. A back
 * end learns the same name with the draw (Nv2aGpuDraw.index_list) and may keep
 * the list on its side too.
 *
 * A copy is written again, or let go, only once the executor is past every use
 * of it that was sent. RECOMP_NV2A_INDEX_LISTS=0 turns it off. */
#include <stdint.h>

#define NV2A_INDEX_LIST_METHOD 0x1FF8u
/* A name: the entry in the low bits, above them which content of it. Never 0. */
#define NV2A_INDEX_LIST_ENTRIES 4096u

typedef struct {
    const uint16_t *indices;
    uint32_t count, lo, hi;             /* how many; the lowest and highest */
    uint32_t gen;                       /* another number for every copy made */
    volatile uint32_t *done;            /* counted up when one use is through: by the executor, or,
                                         * with the pipeline, always by its submit thread */
} Nv2aIndexList;

/* The title's thread, once a draw: the word to send in place of the `count`
 * 16-bit indices at guest address `va`, or 0: send the indices. */
uint32_t nv2a_index_list_ask(uint32_t va, uint32_t count);

/* The same for indices whose content never changes, wherever they are (tests,
 * replayed captures). */
uint32_t nv2a_index_list_fixed(const uint16_t *indices, uint32_t count);

/* The executor: the list a word names. 0: none, or not any more. */
int nv2a_index_list_get(uint32_t name, Nv2aIndexList *out);

/* nv2a_pb_exec.c: where the executor finds lists. Returns 1 when it takes
 * them now (a back end with index_lists, whole commands on, running). */
int nv2a_pb_exec_index_lists(int (*get)(uint32_t name, Nv2aIndexList *out));

typedef struct {
    uint32_t asks, sent, copied, again;  /* asks; names given; copies made; pages written, content the same */
    uint32_t kept, given_up, no_room;    /* lists held; not worth it or not watchable; refused for memory */
    uint32_t bytes;
} Nv2aIndexListStats;
void nv2a_index_list_stats(Nv2aIndexListStats *out);
