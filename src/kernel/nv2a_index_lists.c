/* See nv2a_index_lists.h. Everything but nv2a_index_list_get runs on the
 * title's thread. */
#include "nv2a_index_lists.h"
#include "guest_dirty.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define ENTRIES   NV2A_INDEX_LIST_ENTRIES
#define PROBES    4u
#define LEAST     16u                   /* shorter ones are as cheap in the pushbuffer */
#define MOST      65536u                /* what a batch holds at most */
#define ROOM      (8u << 20)            /* of copies, in bytes */
#define IDLE      20000u                /* asks after which a list may make way for another */
#define RETRY     400000u               /* and one given up is tried again */

enum { EMPTY, SEEN, KEPT, GIVEN_UP };

typedef struct {
    uint32_t va, count;
    uint32_t state, when;               /* s_asks at the last ask */
    uint32_t name, gen;                 /* KEPT: what is sent; which copy it is */
    uint32_t lo, hi;
    uint32_t uses, changes, again;      /* since it was kept */
    uint32_t sent;                      /* uses in the pushbuffer so far */
    volatile uint32_t done;             /* and those the executor is through with */
    uint32_t epoch;                     /* guest_dirty_epoch when last found unchanged */
    uint64_t sig;
    uint16_t *copy;
} Entry;

static Entry s_list[ENTRIES];
static uint32_t s_asks, s_bytes, s_serial;
static uint32_t s_gen;                  /* copies made; the serial in a name starts again */
static Nv2aIndexListStats s_stats;
static uint32_t s_swept;

static int lists_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_INDEX_LISTS"), *c = getenv("RECOMP_PB_CAPTURE");
        /* A captured frame has to hold its indices. */
        on = !(e && e[0] == '0') && !(c && c[0]);
    }
    return on && nv2a_pb_exec_index_lists(nv2a_index_list_get);
}

static int idle(const Entry *e)
{
    return e->sent == e->done && s_asks - e->when > IDLE;
}

static void let_go(Entry *e)
{
    if (e->copy) {
        free(e->copy);
        s_bytes -= e->count * 2u;
        s_stats.kept--;
    }
    if (e->state == GIVEN_UP)
        s_stats.given_up--;
    memset(e, 0, sizeof *e);
}

static uint32_t give_up(Entry *e)
{
    /* The copy goes when nobody reads it any more; until then it stays with
     * the entry, unused. */
    if (e->copy && e->sent == e->done) {
        free(e->copy);
        e->copy = NULL;
        s_bytes -= e->count * 2u;
        s_stats.kept--;
    }
    e->state = GIVEN_UP;
    s_stats.given_up++;
    return 0;
}

/* The entry of this list, new or taken over from an idle one; NULL: none free. */
static Entry *entry_of(uint32_t va, uint32_t count)
{
    uint32_t h = (va >> 1) * 0x9E3779B1u ^ count * 0x85EBCA6Bu, i;
    Entry *spare = NULL;

    h ^= h >> 15;
    for (i = 0; i < PROBES; i++) {
        Entry *e = &s_list[(h + i) % ENTRIES];
        if (e->state && e->va == va && e->count == count)
            return e;
        if (!spare && (e->state == EMPTY || (e->state == SEEN && s_asks - e->when > IDLE) || idle(e)))
            spare = e;
    }
    if (spare) {
        let_go(spare);
        spare->va = va;
        spare->count = count;
        spare->when = s_asks;
    }
    return spare;
}

/* Room for `bytes` more, if need be from idle lists; looked for once in a
 * while, not at every ask of a full store. */
static int room_for(uint32_t bytes)
{
    uint32_t i;

    if (s_bytes + bytes <= ROOM)
        return 1;
    if (!s_swept || s_asks - s_swept > IDLE) {
        s_swept = s_asks;
        for (i = 0; i < ENTRIES; i++)
            if (s_list[i].copy && idle(&s_list[i]))
                let_go(&s_list[i]);
    }
    return s_bytes + bytes <= ROOM;
}

/* The list's content as it is now into the entry's own copy, under a new
 * name. Nobody reads the copy: it is new, or every use of it is done. */
static void take(Entry *e, const uint16_t *src)
{
    uint32_t i, lo = 0xFFFFu, hi = 0;

    for (i = 0; i < e->count; i++) {
        uint32_t v = src[i];
        e->copy[i] = (uint16_t)v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    e->lo = lo;
    e->hi = hi;
    s_serial = (s_serial + 1u) & 0xFFFFFu;
    if (!s_serial)
        s_serial = 1;
    e->name = s_serial << 12 | (uint32_t)(e - s_list);
    e->gen = ++s_gen;
    s_stats.copied++;
}

static uint32_t keep(Entry *e, const uint16_t *src)
{
    if ((e->copy = (uint16_t *)malloc(e->count * 2u)) == NULL)
        return 0;
    s_bytes += e->count * 2u;
    s_stats.kept++;
    take(e, src);
    e->state = KEPT;
    return 1;
}

static uint32_t send(Entry *e)
{
    e->sent++;
    s_stats.sent++;
    return e->name;
}

uint32_t nv2a_index_list_ask(uint32_t va, uint32_t count)
{
    const uint16_t *src;
    uint32_t bytes = count * 2u, epoch;
    Entry *e;

    if (count < LEAST || count > MOST || !lists_on())
        return 0;
    s_asks++;
    s_stats.asks++;
    if (!(s_asks & 0x1FFFFu))
        fprintf(stderr, "[GPU] index lists: %u draws asked, %u by name; %u kept (%u KB), %u copies made, "
                "%u given up, %u without room, %u pages written beside a list\n", s_stats.asks, s_stats.sent,
                s_stats.kept, s_bytes >> 10, s_stats.copied, s_stats.given_up, s_stats.no_room, s_stats.again);
    e = entry_of(va, count);
    if (!e)
        return 0;
    if (e->state == GIVEN_UP) {
        if (s_asks - e->when < RETRY || e->sent != e->done)
            return 0;                   /* `when` stays: it counts from the giving up */
        let_go(e);
        e->va = va;
        e->count = count;
    }
    e->when = s_asks;
    src = (const uint16_t *)(uintptr_t)((uintptr_t)xbox_GetMemoryOffset() + va);
    if (e->state == EMPTY) {            /* what is drawn once is not worth keeping */
        e->state = SEEN;
        return 0;
    }
    /* Read before the ranges are looked at: a write after it moves it again. */
    epoch = guest_dirty_epoch();
    if (e->state == SEEN) {
        if (!room_for(bytes)) {
            s_stats.no_room++;
            return 0;
        }
        /* Watched first: a write while the copy is made shows next time. */
        if (!guest_dirty_watch(src, bytes, &e->sig))
            return give_up(e);
        if (!keep(e, src))
            return 0;
        e->epoch = epoch;
        return send(e);
    }
    e->uses++;
    if (e->epoch != epoch) {
        if (guest_dirty_changed(src, bytes, e->sig)) {
            if (!guest_dirty_watch(src, bytes, &e->sig))
                return give_up(e);
            if (!memcmp(src, e->copy, bytes)) {     /* something else on the page */
                e->again++;
                s_stats.again++;
                /* Every watch costs a fault: not for pages written all the time. */
                if (e->again > 32 && e->again > e->uses / 8)
                    return give_up(e);
            } else {
                if (++e->changes > 16)
                    return give_up(e);
                if (e->sent != e->done) {
                    e->sig = ~e->sig;   /* the copy is in use: look again next time */
                    return 0;
                }
                take(e, src);
            }
        }
        e->epoch = epoch;
    }
    return send(e);
}

uint32_t nv2a_index_list_fixed(const uint16_t *indices, uint32_t count)
{
    static uint32_t next;
    Entry *e;

    if (!count || count > MOST || next >= ENTRIES || !nv2a_pb_exec_index_lists(nv2a_index_list_get))
        return 0;
    e = &s_list[next];
    e->count = count;
    if (!keep(e, indices))
        return 0;
    next++;
    return send(e);
}

int nv2a_index_list_get(uint32_t name, Nv2aIndexList *out)
{
    Entry *e = &s_list[name % ENTRIES];

    /* One given up since still has the copy its uses under way name. */
    if (!name || e->name != name || !e->copy)
        return 0;
    out->indices = e->copy;
    out->count = e->count;
    out->lo = e->lo;
    out->hi = e->hi;
    out->gen = e->gen;
    out->done = &e->done;
    return 1;
}

void nv2a_index_list_stats(Nv2aIndexListStats *out)
{
    s_stats.bytes = s_bytes;
    *out = s_stats;
}
