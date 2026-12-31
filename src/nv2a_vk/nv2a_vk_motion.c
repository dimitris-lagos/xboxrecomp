/* nv2a_vk_motion.h. */
#include "nv2a_vk_motion.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CONSTANT_BYTES (NV2A_VK_MOTION_FLOATS * sizeof(float))
enum { SLOTS = 8192, DRAWS = SLOTS / 2, NONE = 0xFFFFFFFFu };

typedef struct {
    uint64_t key;
    uint32_t set;               /* of constants */
    uint32_t next;              /* the next draw with this key, in the frame's order */
    uint32_t last;              /* the first one's: where the next goes */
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

/* How far apart two sets are, each number by its own size: a matrix of a world thousands
 * wide would drown the rest. Stops at `most`. */
static float apart(const float *a, const float *b, float most)
{
    float sum = 0.0f;
    uint32_t i, k;

    for (i = 0; i < NV2A_VK_MOTION_FLOATS && sum < most; i += 16)
        if (memcmp(a + i, b + i, 16 * sizeof *a))
            for (k = i; k < i + 16; k++) {
                float d = fabsf(a[k] - b[k]), of = fabsf(a[k]) + fabsf(b[k]);

                if (d > 0.0f)
                    sum += d / (of + 1.0e-6f);
                else if (!(d == 0.0f) && memcmp(a + k, b + k, sizeof *a))
                    sum += 1.0f;        /* a NaN */
            }
    return sum;
}

const float *nv2a_vk_motion_draw(uint64_t key, const float *constants, uint32_t revision)
{
    uint32_t *slot, i, best = NONE;
    Draw *d;

    if (!s_now) {
        s_now = (Frame *)calloc(1, sizeof *s_now);
        s_was = (Frame *)calloc(1, sizeof *s_was);
        if (!s_now || !s_was) {
            nv2a_vk_motion_free();
            return NULL;
        }
    }
    s_stats.draws++;
    if (s_now->count < DRAWS) {
        d = &s_now->draws[s_now->count];
        d->set = set_kept(s_now, constants, revision);
        if (d->set != NONE) {
            d->key = key;
            d->next = NONE;
            d->last = s_now->count;
            d->taken = 0;
            slot = slot_of(s_now, key);
            if (*slot) {
                Draw *first = &s_now->draws[*slot - 1];

                s_now->draws[first->last].next = s_now->count;
                first->last = s_now->count;
            } else {
                *slot = s_now->count + 1;
            }
            s_now->count++;
        }
    }
    slot = slot_of(s_was, key);
    if (!*slot)
        return NULL;
    /* One mesh drawn at many places: some may have come or gone since, so the order alone
     * would give a tree the place of its neighbour. The nearest constants, then. */
    for (i = *slot - 1; i != NONE; i = s_was->draws[i].next)
        if (!s_was->draws[i].taken && best == NONE)
            best = i;
    if (best == NONE)
        return NULL;
    if (s_was->draws[*slot - 1].next != NONE) {
        float least = 3.0e38f;

        for (i = best; i != NONE; i = s_was->draws[i].next)
            if (!s_was->draws[i].taken) {
                float far_off = apart(constants, s_was->sets[s_was->draws[i].set], least);

                if (far_off < least) {
                    least = far_off;
                    best = i;
                }
            }
        /* Nearer to one of the others than twice the way it would have come: it is not known
         * which it was. Without this, one that is new takes its neighbour's place, that one the
         * next one's, and so all along the row. */
        for (i = *slot - 1; i != NONE && least > 0.0f; i = s_was->draws[i].next)
            if (i != best && s_was->draws[i].set != s_was->draws[best].set) {
                float between = apart(s_was->sets[s_was->draws[best].set],
                                      s_was->sets[s_was->draws[i].set], 2.0f * least);

                if (between > 0.0f && between < 2.0f * least) {
                    s_stats.unsure++;
                    return NULL;
                }
            }
        s_stats.among++;
    }
    s_was->draws[best].taken = 1;
    s_stats.found++;
    return s_was->sets[s_was->draws[best].set];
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
