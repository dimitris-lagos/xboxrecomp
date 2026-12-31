/* How near its edges a flat picture's texture is read (nv2a_vk_edges.h). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_edges.h"
#include "nv2a_vk_tex.h"

#define VERTICES_MOST 1024u     /* of a batch looked at */
#define REMEMBERED 4096u        /* batches */
#define PROBES 4u

enum { TRIANGLE_STRIP = 6, TRIANGLE_FAN = 7, QUADS = 8, POLYGON = 10 };

static struct {
    uint64_t key;               /* 0: free */
    uint32_t count, stages;
    float (*limits)[4];         /* NULL: none */
} s_known[REMEMBERED];

static uint64_t mixed(uint64_t h, uint64_t more)
{
    h = (h ^ more) * 0x9E3779B97F4A7C15ull;
    return h ^ h >> 29;
}

static float reg_float(const Nv2aRawBatch *b, uint32_t method)
{
    float f;

    memcpy(&f, &b->regs[method / 4], 4);
    return f;
}

/* Rectangles that may be flat on the screen, as text and menus are. The fixed function's
 * are when no position changes w; a program's are taken to be when they have nothing to
 * do with the depth buffer. */
static int may_be_flat(const Nv2aRawBatch *b, const Nv2aVkVertices *v)
{
    const Nv2aRenderState *r = b->state;
    uint32_t n = b->index_count, i;

    if (b->prim == QUADS ? n % 4 != 0 || n > VERTICES_MOST
        : n != 4 || (b->prim != TRIANGLE_STRIP && b->prim != TRIANGLE_FAN && b->prim != POLYGON))
        return 0;
    if (b->transform == NV2A_TRANSFORM_FIXED) {         /* SET_COMPOSITE_MATRIX, its w */
        if (reg_float(b, 0x06B0) != 0.0f || reg_float(b, 0x06B4) != 0.0f
            || reg_float(b, 0x06B8) != 0.0f)
            return 0;
    } else if (r->stencil_enable
               || (r->depth_test_enable && (r->depth_write || r->depth_func != 0x207)))
        return 0;
    /* The shader tells the rectangle by the vertex's number: they have to be in order. */
    if (!v->gather)
        for (i = 0; i < n; i++)
            if (b->indices[i] - b->index_first - v->first != i)
                return 0;
    return 1;
}

/* All that decides a batch's positions and texture coordinates. */
static uint64_t key_of(const Nv2aRawBatch *b, const Nv2aVkVertices *v, const uint8_t *mem,
                       const float size[4][2])
{
    static struct { uint64_t constants, program; uint32_t cr, pr, start; int known; } s;
    uint32_t plain[4] = { b->prim | (uint32_t)b->transform << 8, b->index_count,
                          b->target->aa_sx, b->target->aa_sy };
    uint64_t h = nv2a_vk_hash(plain, sizeof plain);
    uint32_t i, a;

    if (b->transform == NV2A_TRANSFORM_FIXED)
        h = mixed(h, nv2a_vk_hash(&b->regs[0x0280 / 4], 0x17D0 - 0x0280));
    else {
        if (!s.known || s.cr != b->constants_revision)
            s.constants = nv2a_vk_hash(b->constants, NV2A_VSH_CONSTANTS * 16u);
        if (!s.known || s.pr != b->program_revision || s.start != b->program_start)
            s.program = nv2a_vk_hash(b->program[b->program_start],
                                     (NV2A_VSH_SLOTS - b->program_start) * 16u);
        s.cr = b->constants_revision;
        s.pr = b->program_revision;
        s.start = b->program_start;
        s.known = 1;
        h = mixed(mixed(h, s.constants), s.program);
    }
    h = mixed(h, nv2a_vk_hash(v->header, sizeof v->header));
    h = mixed(h, nv2a_vk_hash(size, 8 * sizeof(float)));
    if (!v->gather)
        for (i = 0; i < v->ranges; i++)
            h = mixed(h, nv2a_vk_hash(mem + v->range[i].from, v->range[i].bytes));
    else
        for (i = 0; i < b->index_count; i++)
            for (a = 0; a < v->attrs; a++)
                h = mixed(h, nv2a_vk_hash(mem + v->attr[a].offset
                                          + (size_t)(b->indices[i] - b->index_first) * v->attr[a].stride,
                                          v->attr[a].bytes));
    return h | 1;
}

/* Where the GPU has it: positions are cut to 1/16 of a pixel. */
static float placed(float p) { return floorf(p * 16.0f) / 16.0f; }

/* A rectangle's limits in a stage. 0: it is not square to the screen, one texel to a
 * pixel and at least a pixel large. */
static int rectangle(const Nv2aVshOutput *v, uint32_t prim, uint32_t st, const float size[2],
                     float limit[4])
{
    uint32_t i, a;

    for (i = 0; i < 4; i++) {
        const Nv2aVshOutput *me = &v[i], *next = &v[(i + 1) & 3];
        const Nv2aVshOutput *across = &v[prim == TRIANGLE_STRIP ? 3 - i : i ^ 2];

        if (me->pos[3] != 1.0f || me->tex[st][3] != 1.0f)
            return 0;
        for (a = 0; a < 2; a++) {
            float from = placed(me->pos[a]), to = placed(across->pos[a]);
            float texels = (across->tex[st][a] - me->tex[st][a]) * size[a];
            float step, one, other;

            /* the 0.07: what the cut may take off a side */
            if (!(fabsf(to - from) >= 1.0f) || !(fabsf(fabsf(texels) - fabsf(to - from)) <= 0.07f)
                || (next->pos[a] != me->pos[a] && next->pos[a] != across->pos[a]))
                return 0;
            if (from > to)
                continue;
            step = (texels > 0.0f ? 1.0f : -1.0f) / size[a];
            one = me->tex[st][a] + (ceilf(from - 0.5f) + 0.5f - from) * step;
            other = me->tex[st][a] + (ceilf(to - 0.5f) - 0.5f - from) * step;
            limit[a] = one < other ? one : other;
            limit[a + 2] = one < other ? other : one;
        }
    }
    return 1;
}

/* The stages in which some rectangle has limits. */
static uint32_t find(const Nv2aRawBatch *b, const float size[4][2], float (*out)[4])
{
    static Nv2aVshOutput v[VERTICES_MOST];
    uint32_t n = b->index_count, i, st, stages = 0;

    /* The first rectangle tells of most that are in perspective, as particles are. */
    if (!nv2a_batch_transform(0, 4, v) || v[0].pos[3] != 1.0f || v[1].pos[3] != 1.0f
        || (n > 4 && !nv2a_batch_transform(4, n - 4, v + 4)))
        return 0;
    for (i = 0; i < n; i++) {
        st = i % 4;
        if (size[st][0] != 0.0f && rectangle(&v[i - st], b->prim, st, size[st], out[i]))
            stages |= 1u << st;
        else {
            out[i][0] = out[i][1] = -1e30f;
            out[i][2] = out[i][3] = 1e30f;
        }
    }
    return stages;
}

void nv2a_vk_edges(const Nv2aRawBatch *b, const Nv2aVkVertices *v, const uint8_t *mem,
                   const float size[4][2], Nv2aVkEdges *out)
{
    static float found[VERTICES_MOST][4];
    uint64_t key;
    uint32_t at, i;

    memset(out, 0, sizeof *out);
    if ((size[0][0] == 0.0f && size[1][0] == 0.0f && size[2][0] == 0.0f && size[3][0] == 0.0f)
        || !may_be_flat(b, v))
        return;
    key = key_of(b, v, mem, size);
    at = (uint32_t)(key >> 40) % REMEMBERED;
    for (i = 1; i < PROBES && s_known[at].key && s_known[at].key != key; i++)
        at = (at + 1) % REMEMBERED;
    if (s_known[at].key != key) {
        uint32_t stages = find(b, size, found);

        free(s_known[at].limits);
        s_known[at].limits = NULL;
        s_known[at].key = key;
        s_known[at].count = b->index_count;
        s_known[at].stages = 0;
        if (stages) {
            s_known[at].limits = (float (*)[4])malloc(b->index_count * sizeof *found);
            if (!s_known[at].limits) {
                s_known[at].key = 0;
                return;
            }
            memcpy(s_known[at].limits, found, b->index_count * sizeof *found);
            s_known[at].stages = stages;
        }
    }
    out->limits = (const float (*)[4])s_known[at].limits;
    out->count = s_known[at].stages ? s_known[at].count : 0;
    out->stages = s_known[at].stages;
}
