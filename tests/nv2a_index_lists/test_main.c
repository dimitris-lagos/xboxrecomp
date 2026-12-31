/* nv2a_index_lists: whatever the title does with the memory behind a list, a
 * name stands for the indices as they were when it was given. The executor is
 * played by a queue of the names under way. The store is included, not linked:
 * its serial has to come round without a million copies. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest_dirty.h"
#include "nv2a_index_lists.c"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

#define WINDOW (4u << 20)
static uint8_t *s_mem;
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }   /* guest address 0 is the window */

static int s_takes = 1;
static int (*s_get)(uint32_t, Nv2aIndexList *);
int nv2a_pb_exec_index_lists(int (*get)(uint32_t name, Nv2aIndexList *out)) { s_get = get; return s_takes; }

/* ---- uses under way ---- */
typedef struct { uint32_t name, count; uint16_t *want; } Use;
static Use s_way[64];
static uint32_t s_from, s_to, s_uses;

static uint16_t *list_at(uint32_t va) { return (uint16_t *)(s_mem + va); }

static uint32_t draw(uint32_t va, uint32_t count)
{
    uint32_t name = nv2a_index_list_ask(va, count);
    Use *u = &s_way[s_to % 64];

    if (!name)
        return 0;
    CHECK(s_to - s_from < 64);
    u->name = name;
    u->count = count;
    u->want = (uint16_t *)malloc(count * 2u);
    memcpy(u->want, list_at(va), count * 2u);
    s_to++;
    s_uses++;
    return name;
}

static void run(uint32_t n)             /* the executor takes the next n */
{
    while (n-- && s_from != s_to) {
        Use *u = &s_way[s_from++ % 64];
        Nv2aIndexList l;
        uint32_t i, lo = 0xFFFF, hi = 0;
        CHECK(s_get(u->name, &l));
        CHECK(l.count == u->count && !memcmp(l.indices, u->want, u->count * 2u));
        for (i = 0; i < u->count; i++) {
            if (u->want[i] < lo) lo = u->want[i];
            if (u->want[i] > hi) hi = u->want[i];
        }
        CHECK(l.lo == lo && l.hi == hi);
        free(u->want);
        ++*l.done;
    }
}

static uint32_t s_rng = 12345;
static uint32_t rnd(uint32_t n)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng % n;
}

static void fill(uint32_t va, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count; i++)
        list_at(va)[i] = (uint16_t)rnd(5000);
}

int main(void)
{
    Nv2aIndexListStats st;
    uint32_t a, b, i;

    s_mem = (uint8_t *)VirtualAlloc(NULL, WINDOW, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(s_mem && guest_dirty_init(s_mem, WINDOW, NULL, 0));

    /* the first time as ever, then by one name, however often */
    fill(0x1000, 100);
    CHECK(!draw(0x1000, 100));
    a = draw(0x1000, 100);
    CHECK(a && draw(0x1000, 100) == a);
    CHECK(!draw(0x1000, 15));                           /* too short */
    CHECK(!draw(0x1000, 99) && draw(0x1000, 99) != a);  /* another list */
    /* written while uses of it are under way: indices, until they are through */
    list_at(0x1000)[50] ^= 1;
    CHECK(!draw(0x1000, 100) && !draw(0x1000, 100));
    run(100);
    b = draw(0x1000, 100);
    CHECK(b && b != a && draw(0x1000, 100) == b);
    { Nv2aIndexList l; CHECK(!s_get(a, &l) && !s_get(0, &l) && !s_get(5, &l)); }
    /* written with what is there, and something else on its page */
    list_at(0x1000)[50] ^= 0;
    CHECK(draw(0x1000, 100) == b);
    list_at(0x1800)[0] ^= 1;
    CHECK(draw(0x1000, 100) == b);
    /* a write after that is seen too: the page is watched again */
    list_at(0x1000)[0] ^= 1;
    run(100);
    a = draw(0x1000, 100);
    CHECK(a && a != b);
    run(100);
    /* nobody takes them */
    s_takes = 0;
    CHECK(!draw(0x1000, 100));
    s_takes = 1;
    CHECK(draw(0x1000, 100) == a);
    /* outside what is tracked: never */
    for (i = 0; i < 4; i++)
        CHECK(!nv2a_index_list_ask(WINDOW - 0x80, 0x100));
    /* new indices every time: given up, and what is under way still holds */
    fill(0x3000, 64);
    for (i = 0; i < 60; i++) {
        list_at(0x3000)[i] ^= 1;
        draw(0x3000, 64);
        if (i & 1) run(1);
    }
    list_at(0x3000)[0] ^= 1;
    CHECK(!draw(0x3000, 64));
    run(100);
    nv2a_index_list_stats(&st);
    CHECK(st.given_up == 2);

    /* the serial in a name comes round: the same name again for other indices,
     * told apart by the copy's number alone */
    {
        Nv2aIndexList one, two;
        uint32_t last = 0xFFFFFu << 12;

        fill(0x5000, 80);
        CHECK(!draw(0x5000, 80));
        a = draw(0x5000, 80);
        CHECK(a && s_get(a, &one));
        run(100);
        s_serial = (a >> 12) - 1u;
        list_at(0x5000)[7] ^= 1;
        CHECK(draw(0x5000, 80) == a);
        CHECK(s_get(a, &two) && two.gen != one.gen);
        run(100);
        s_serial = 0xFFFFEu;
        list_at(0x5000)[7] ^= 1;
        b = draw(0x5000, 80);
        CHECK((b & last) == last && s_get(b, &one) && one.gen != two.gen);
        run(100);
        list_at(0x5000)[7] ^= 1;                        /* after the last comes 1, 0 names nothing */
        b = draw(0x5000, 80);
        CHECK(b >> 12 == 1 && s_get(b, &two) && two.gen != one.gen);
        run(100);
    }

    /* everything at once: 1500 places, 60 pages, writes in between, lists of
     * 8 KB that do not all fit */
    for (i = 0; i < WINDOW / 2; i += 2)
        list_at(0)[i] = (uint16_t)rnd(3000);
    for (i = 0; i < 1500000; i++) {
        uint32_t k = rnd(rnd(4) ? 200 : 1500), va = 0x10000u + k * 0x980u, count = 16 + k * 7 % 4000;
        if (s_to - s_from > 40 || !rnd(6))
            run(rnd(30));
        draw(va, count);
        if (!rnd(200))
            list_at(va)[rnd(count)] = (uint16_t)rnd(3000);
        if (!rnd(100))
            list_at(0x10000)[rnd(1u << 20)] ^= (uint16_t)rnd(2);
    }
    run(100);
    nv2a_index_list_stats(&st);
    printf("ok: %u asks, %u by name (%u under test), %u copies, %u pages written beside a list, %u kept (%u KB), "
           "%u given up, %u without room, %llu faults\n", st.asks, st.sent, s_uses, st.copied, st.again, st.kept,
           st.bytes >> 10, st.given_up, st.no_room, (unsigned long long)guest_dirty_faults());
    CHECK(st.sent == s_uses && st.sent > st.asks / 4 && st.bytes <= (8u << 20));
    return 0;
}
