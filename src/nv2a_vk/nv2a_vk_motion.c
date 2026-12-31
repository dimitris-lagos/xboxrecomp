/* nv2a_vk_motion.h. */
#include "nv2a_vk_motion.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CONSTANT_BYTES (NV2A_VK_MOTION_FLOATS * sizeof(float))
enum { SLOTS = 8192, DRAWS = SLOTS / 2 };
#define NONE NV2A_VK_MOTION_NONE
#define FAR_OFF 4.0f    /* times as far as the nearest pair of its lot: another one */

typedef struct {
    uint64_t key;
    uint32_t set;               /* of constants */
    uint32_t next;              /* the next draw with this key, in the frame's order */
    uint32_t last;              /* the first one's: where the next goes */
    uint32_t was;               /* the draw of the frame before that it was, or NONE */
    float far_off;              /* from that one */
    int taken;
} Draw;

typedef struct {
    Draw draws[DRAWS];
    uint32_t slot[SLOTS];       /* the first draw with a key, + 1 */
    uint32_t count;
    float (*sets)[NV2A_VK_MOTION_FLOATS];
    uint32_t set_count, set_room, revision;
} Frame;

static Frame *s_now, *s_was;
static Nv2aVkMotionStats s_stats;
static int s_matched;           /* s_now with s_was, as it stands */

uint64_t nv2a_vk_motion_hash(uint64_t h, const void *bytes, uint32_t n)
{
    const uint8_t *p = (const uint8_t *)bytes;
    uint64_t v;

    for (; n; p += v > n ? n : v, n -= (uint32_t)(v > n ? n : v)) {
        v = 0;
        memcpy(&v, p, n < 8 ? n : 8);
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
        v = 8;
    }
    return h;
}

static uint32_t *slot_of(Frame *f, uint64_t key)
{
    uint32_t i = (uint32_t)(key ^ key >> 29) & (SLOTS - 1);

    while (f->slot[i] && f->draws[f->slot[i] - 1].key != key)
        i = (i + 1) & (SLOTS - 1);
    return &f->slot[i];
}

static uint32_t set_kept(Frame *f, const float *constants, uint32_t revision)
{
    if (f->set_count && f->revision == revision)
        return f->set_count - 1;
    if (f->set_count == f->set_room) {
        uint32_t room = f->set_room ? f->set_room * 2 : 256;
        void *more = realloc(f->sets, room * CONSTANT_BYTES);

        if (!more)
            return NONE;
        f->sets = (float (*)[NV2A_VK_MOTION_FLOATS])more;
        f->set_room = room;
    }
    memcpy(f->sets[f->set_count], constants, CONSTANT_BYTES);
    f->revision = revision;
    return f->set_count++;
}

enum { BLOCK = 16, BLOCKS = NV2A_VK_MOTION_FLOATS / BLOCK };
static uint8_t s_block[BLOCKS];         /* those in which draws of one key differ */
static uint32_t s_blocks;

static void look_where(const Frame *f, uint32_t first, uint8_t *differ)
{
    const float *a = f->sets[f->draws[first].set], *b;
    uint32_t i, k;

    for (i = f->draws[first].next; i != NONE; i = f->draws[i].next) {
        b = f->sets[f->draws[i].set];
        for (k = 0; k < BLOCKS && a != b; k++)
            if (!differ[k])
                differ[k] = memcmp(a + k * BLOCK, b + k * BLOCK, BLOCK * sizeof *a) != 0;
    }
}

/* How far apart two sets are where it can tell one draw from another, each number by its own
 * size: a matrix of a world thousands wide would drown the rest. Stops at `most`. */
static float apart(const float *a, const float *b, float most)
{
    float sum = 0.0f;
    uint32_t i, k;

    for (i = 0; i < s_blocks && sum < most; i++) {
        const uint32_t from = s_block[i] * BLOCK;

        for (k = from; k < from + BLOCK; k++) {
            float d = fabsf(a[k] - b[k]), of = fabsf(a[k]) + fabsf(b[k]);

            if (d > 0.0f)
                sum += d / (of + 1.0e-6f);
            else if (!(d == 0.0f) && memcmp(a + k, b + k, sizeof *a))
                sum += 1.0f;            /* a NaN */
        }
    }
    return sum;
}

uint32_t nv2a_vk_motion_draw(uint64_t key, const float *constants, uint32_t revision)
{
    uint32_t *slot, n;
    Draw *d;

    if (!s_now) {
        s_now = (Frame *)calloc(1, sizeof *s_now);
        s_was = (Frame *)calloc(1, sizeof *s_was);
        if (!s_now || !s_was) {
            nv2a_vk_motion_free();
            return NONE;
        }
    }
    s_stats.draws++;
    n = s_now->count;
    if (n == DRAWS)
        return NONE;
    d = &s_now->draws[n];
    d->set = set_kept(s_now, constants, revision);
    if (d->set == NONE)
        return NONE;
    d->key = key;
    d->next = d->was = NONE;
    d->last = n;
    d->taken = 0;
    slot = slot_of(s_now, key);
    if (*slot) {
        Draw *first = &s_now->draws[*slot - 1];

        s_now->draws[first->last].next = n;
        first->last = n;
    } else {
        *slot = n + 1;
    }
    s_now->count++;
    s_matched = 0;
    return n;
}

/* The nearest of those from `first` on that are not taken. */
static void nearest(Draw *d, uint32_t first)
{
    uint32_t i;

    d->was = NONE;
    d->far_off = 3.0e38f;
    for (i = first; i != NONE; i = s_was->draws[i].next)
        if (!s_was->draws[i].taken) {
            float far_off = apart(s_now->sets[d->set], s_was->sets[s_was->draws[i].set], d->far_off);

            if (far_off < d->far_off) {
                d->far_off = far_off;
                d->was = i;
            }
        }
}

/* One mesh drawn at many places: some may have come or gone since, so the order alone would
 * give a tree the place of its neighbour. How far each has come holds the camera's way too,
 * which may be more than what lies between two of them; so no distance says by itself whether
 * it is the same one. But of all pairs the right ones are the nearest: these first, and one that is
 * new is left with nothing, or with what is far off for this lot. */
static void match_equals(uint32_t first, uint32_t first_was)
{
    Draw *all = s_now->draws;
    uint8_t differ[BLOCKS];
    float least = 3.0e38f;
    uint32_t i;

    memset(differ, 0, sizeof differ);
    look_where(s_now, first, differ);
    look_where(s_was, first_was, differ);
    for (i = s_blocks = 0; i < BLOCKS; i++)
        if (differ[i])
            s_block[s_blocks++] = (uint8_t)i;
    for (i = first; i != NONE; i = all[i].next)
        nearest(&all[i], first_was);
    for (;;) {
        uint32_t best = NONE;

        for (i = first; i != NONE; i = all[i].next)
            if (!all[i].taken && all[i].was != NONE
                && (best == NONE || all[i].far_off < all[best].far_off))
                best = i;
        if (best == NONE)
            break;
        if (s_was->draws[all[best].was].taken) {
            nearest(&all[best], first_was);
            continue;
        }
        all[best].taken = 1;
        if (least > all[best].far_off)
            least = all[best].far_off;
        if (all[best].far_off > FAR_OFF * least + 1.0f) {
            all[best].was = NONE;
            s_stats.unsure++;
            continue;
        }
        s_was->draws[all[best].was].taken = 1;
        s_stats.among++;
        s_stats.found++;
    }
}

static void match(void)
{
    uint32_t i;

    s_matched = 1;
    for (i = 0; i < s_was->count; i++)
        s_was->draws[i].taken = 0;
    for (i = 0; i < s_now->count; i++) {
        s_now->draws[i].taken = 0;
        s_now->draws[i].was = NONE;
    }
    s_stats.found = s_stats.among = s_stats.unsure = 0;
    for (i = 0; i < s_now->count; i++) {
        Draw *d = &s_now->draws[i];
        uint32_t was;

        if (*slot_of(s_now, d->key) != i + 1)
            continue;                           /* done with the first of its key */
        was = *slot_of(s_was, d->key);
        if (!was)
            continue;
        if (d->next != NONE || s_was->draws[was - 1].next != NONE) {
            match_equals(i, was - 1);
        } else {
            d->was = was - 1;
            s_stats.found++;
        }
    }
}

const float *nv2a_vk_motion_was(uint32_t draw)
{
    if (!s_now || draw >= s_now->count)
        return NULL;
    if (!s_matched)
        match();
    draw = s_now->draws[draw].was;
    return draw == NONE ? NULL : s_was->sets[s_was->draws[draw].set];
}

static void emptied(Frame *f)
{
    memset(f->slot, 0, sizeof f->slot);
    f->count = f->set_count = 0;
}

void nv2a_vk_motion_end(Nv2aVkMotionStats *of_it)
{
    Frame *f = s_was;

    if (of_it)
        *of_it = s_stats;
    memset(&s_stats, 0, sizeof s_stats);
    s_matched = 0;
    if (!f)
        return;
    emptied(f);
    s_was = s_now;
    s_now = f;
}

void nv2a_vk_motion_forget(void)
{
    if (s_now) {
        emptied(s_now);
        emptied(s_was);
    }
    memset(&s_stats, 0, sizeof s_stats);
}

void nv2a_vk_motion_free(void)
{
    if (s_now)
        free(s_now->sets);
    if (s_was)
        free(s_was->sets);
    free(s_now);
    free(s_was);
    s_now = s_was = NULL;
}
