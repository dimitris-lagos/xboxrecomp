/* One copy of the pushbuffer walker and executor in a DLL of its own, with the
 * runtime around it reduced to stubs that record what the title could see.
 * The test loads two of them, with different switches or built from different
 * sources, gives both the same pushbuffer and compares what they recorded. */
#ifndef PB_PATH_H
#define PB_PATH_H

#include <stdint.h>

enum { PBP_DRAW = 1, PBP_CLEAR, PBP_FLIP, PBP_SWMETHOD, PBP_WALKED };
enum { PBP_SURFACE, PBP_REGS, PBP_INDICES, PBP_ATTRS, PBP_TRANSFORM, PBP_TEXTURES,
       PBP_COMBINER, PBP_STATE, PBP_MISC, PBP_EXECUTOR, PBP_PARTS };

typedef struct {
    uint32_t type, get;             /* DMA_GET as the title would read it now */
    uint32_t part[PBP_PARTS];
} PbpEvent;

typedef struct {
    uint8_t  *base;                 /* host address of guest address 0 */
    uint32_t contig_size, contig_used;
    volatile uint32_t *user_get, *latch;        /* 0x800044, 0x400B10 */
    uint32_t fence_va;              /* where semaphore releases land */
    int      record;                /* 0: draws and the rest are dropped (timing) */
    int      deep;                  /* hash the executor's own state at every event */
    int      cpu;                   /* no GPU back end: the CPU draws */
    int      lists;                 /* only one side gets its indices as lists */
    int      piped;                 /* RECOMP_PB_PIPELINE=1: events come from its thread */
    /* After every event, for a title that writes while the walk is running. */
    void   (*on_event)(void *user, const PbpEvent *e, uint32_t index);
    void    *user;
    int      switched;              /* --switch: one side's pipeline comes and goes */
} PbpHost;

typedef struct {
    void (*init)(const PbpHost *host);
    void (*set)(const PbpHost *host);
    void (*method)(uint32_t subch, uint32_t method, uint32_t param);
    void (*resync)(uint32_t get_phys);
    void (*walk)(uint32_t put_phys);
    void (*segment)(uint32_t start_va, uint32_t end_va);
    uint32_t (*events)(const PbpEvent **list);
    void (*forget)(void);
    uint32_t (*acks)(void);
    uint32_t (*narrow)(void);           /* draws whose indices came in 16 bits */
    /* The word that names these indices (nv2a_index_lists.h), 0: not taken;
     * draws that were one list, and how many of them, or of the uses, were wrong. */
    uint32_t (*list)(const uint16_t *indices, uint32_t count);
    uint32_t (*lists_drawn)(uint32_t *bad);
    /* A variable set again as the settings menu does it. Returns whether the
     * pipeline is on now, before the change. */
    int (*setting)(const char *name, const char *value);
    uint32_t (*wide)(void);             /* draws whose indices came in 32 bits */
    /* Draws the submit thread compared with a full copy (RECOMP_PB_DRAW_DELTA
     * and RECOMP_PB_REG_DELTA at verify), and how many were not the same. */
    uint32_t (*verified)(uint32_t *differ);
} PbpApi;

#define PBP_API_NAME "pbp_api"
typedef const PbpApi *(*PbpApiFn)(void);
#endif
