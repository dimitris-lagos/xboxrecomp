/* nv2a_vertex_pack.h against the packing it replaces (d3d9_pack_inputs of 0.17.92, kept here as the
 * reference): random draws, byte for byte. Then the speed of both. Usage: pack_test [draws] */
#include "nv2a_vertex_pack.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static const struct { uint8_t type, bytes; } s_vf[8] = {
    { 0, 0 }, { 0, 4 }, { 0, 8 }, { 0, 12 }, { 0, 16 }, { 0, 4 }, { 0, 4 }, { 0, 8 },
};
static uint32_t s_bad_attr;
#define d3d9_colour_of nv2a_vf_colour_of

static int d3d9_attr_whole(const Nv2aGpuAttr *at, uint32_t count)
{
    return at->data && (!count || (uint64_t)(count - 1) * at->stride
                                  + nv2a_gpu_attr_bytes(at->type, at->size) <= at->span);
}

static uint64_t d3d9_vertex_format(const Nv2aGpuDraw *d, uint32_t mask)
{
    uint64_t f = 0;
    uint32_t a, argb;
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        uint32_t v = VF_F4;
        if (!(mask & (1u << a)))
            continue;
        if (!at->data)
            v = d3d9_colour_of(at->current, &argb) ? VF_COLOUR : VF_F4;
        else if (d3d9_attr_whole(at, d->vertex_count) && at->size && at->size <= 4)
            switch (at->type) {
            case 0: v = VF_COLOUR; break;
            case 1: case 2: v = VF_F1 + at->size - 1; break;
            case 4: v = at->size == 4 ? VF_COLOUR : VF_F1 + at->size - 1; break;
            case 5: v = at->size <= 2 ? VF_S2 : VF_S4; break;
            case 6: v = VF_F3; break;
            default: break;
            }
        f |= (uint64_t)v << (4 * a);
    }
    return f;
}

static uint8_t *d3d9_pack_inputs(const Nv2aGpuDraw *d, uint64_t format, uint32_t *stride)
{
    static uint8_t *buf;
    static size_t cap;
    const uint32_t count = d->vertex_count;
    uint32_t a, k, off = 0, st = 0;
    size_t need;

    for (a = 0; a < 16; a++)
        st += s_vf[(format >> (4 * a)) & 15].bytes;
    *stride = st;
    need = (size_t)count * st;
    if (need > cap) {
        uint8_t *nb = (uint8_t *)realloc(buf, need);
        if (!nb)
            return NULL;
        buf = nb;
        cap = need;
    }
    for (a = 0; a < 16; a++) {
        const Nv2aGpuAttr *at = &d->attr[a];
        const uint32_t v = (uint32_t)(format >> (4 * a)) & 15, n = s_vf[v].bytes;
        const uint8_t *from = at->data;
        uint8_t *o = buf + off;
        uint32_t c = 0;
        if (!v)
            continue;
        off += n;
        if (!from) {
            const void *one = at->current;
            if (v == VF_COLOUR && d3d9_colour_of(at->current, &c))
                one = &c;
            for (k = 0; k < count; k++, o += st)
                memcpy(o, one, n);
        } else if (v == VF_COLOUR && at->type == 4) {       /* R,G,B,A in memory */
            for (k = 0; k < count; k++, o += st, from += at->stride) {
                o[0] = from[2]; o[1] = from[1]; o[2] = from[0]; o[3] = from[3];
            }
        } else if (v == VF_COLOUR || v == VF_S2 || v == VF_S4 || (at->type == 2 && v != VF_F4)) {
            const uint32_t have = nv2a_gpu_attr_bytes(at->type, at->size);
            for (k = 0; k < count; k++, o += st, from += at->stride) {
                memcpy(o, from, have);
                if (have < n) {                             /* one short of two, three of four */
                    const int16_t w = v == VF_S4;
                    memcpy(o + have, &w, 2);
                }
            }
        } else {
            for (k = 0; k < count; k++, o += st) {
                const size_t q = (size_t)k * at->stride;
                float f[4];
                if (q + nv2a_gpu_attr_bytes(at->type, at->size) <= at->span) {
                    nv2a_gpu_attr_decode(at->type, at->size, from + q, f);
                } else {
                    memcpy(f, at->current, 16);
                    s_bad_attr++;
                }
                memcpy(o, f, n);
            }
        }
    }
    return buf;
}

static uint32_t rnd(void)
{
    static uint32_t x = 2463534242u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

static uint8_t s_guest[1 << 20];
static uint8_t s_out[4 << 20];

static double now_ms(void)
{
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

/* A draw of `count` vertices in the layout of a course mesh: float3, packed normal, `pairs` short pairs. */
static void world_draw(Nv2aGpuDraw *d, uint32_t count, uint32_t pairs)
{
    const uint32_t stride = 16 + 4 * pairs;
    uint32_t i;
    memset(d, 0, sizeof *d);
    d->vertex_count = count;
    d->attr[0].type = 2; d->attr[0].size = 3; d->attr[0].stride = stride; d->attr[0].data = s_guest;
    d->attr[2].type = 6; d->attr[2].size = 3; d->attr[2].stride = stride; d->attr[2].data = s_guest + 12;
    for (i = 0; i < pairs; i++) {
        d->attr[9 + i].type = 5; d->attr[9 + i].size = 2; d->attr[9 + i].stride = stride;
        d->attr[9 + i].data = s_guest + 16 + 4 * i;
    }
    for (i = 0; i < 16; i++)
        d->attr[i].span = d->attr[i].data ? (uint32_t)(sizeof s_guest - (d->attr[i].data - s_guest)) : 0;
}

/* The shapes with a loop of their own: every one is recognised, and gives the bytes of the reference, with
 * every short there is, at any place in memory, and nothing past its end. */
static int shapes(void)
{
    static const struct { uint32_t stride, n; struct { uint8_t attr, type, size, at; } in[4]; } s_shape[] = {
        { 20, 4, { { 0, 1, 3, 0 }, { 2, 1, 3, 6 }, { 3, 4, 4, 12 }, { 9, 1, 2, 16 } } },
        { 20, 3, { { 0, 1, 3, 0 }, { 2, 1, 3, 6 }, { 3, 4, 4, 12 } } },
        { 20, 2, { { 0, 1, 3, 0 }, { 2, 1, 3, 6 } } },
        { 20, 2, { { 0, 1, 3, 0 }, { 9, 1, 2, 16 } } },
        { 20, 1, { { 0, 1, 3, 0 } } },
        { 24, 3, { { 0, 2, 3, 0 }, { 2, 6, 3, 12 }, { 9, 5, 2, 20 } } },
        { 24, 2, { { 0, 2, 3, 0 }, { 9, 2, 2, 16 } } },
        { 24, 2, { { 0, 2, 3, 0 }, { 9, 5, 2, 20 } } },
        { 24, 1, { { 0, 2, 3, 0 } } },
        { 64, 3, { { 0, 2, 4, 0 }, { 2, 2, 4, 32 }, { 3, 2, 4, 48 } } },
    };
    uint32_t i, k, c, place, bad = 0, wrong = 0;
    for (i = 0; i < 65536; i++) {
        const int16_t h = (int16_t)i;
        memcpy(s_guest + 0x80000 + 2 * i, &h, 2);
    }
    for (i = 0; i < sizeof s_shape / sizeof s_shape[0]; i++)
        for (c = 0; c < 6; c++)
            for (place = 0; place < 9; place += place ? 7 : 1) {    /* 0, 1, and 8: the shorts that lay in the colour */
                static const uint32_t counts[6] = { 1, 2, 3, 57, 1000, 6553 };  /* the last: every short */
                Nv2aPackRun run[16], again[16];
                Nv2aGpuDraw d;
                uint32_t st, st2, nruns, mask = 0;
                uint8_t *o = s_out;
                const uint8_t *old;
                uint64_t format;
                memset(&d, 0, sizeof d);
                d.vertex_count = s_shape[i].stride == 64 && c == 5 ? 2000 : counts[c];
                for (k = 0; k < s_shape[i].n; k++) {
                    Nv2aGpuAttr *at = &d.attr[s_shape[i].in[k].attr];
                    mask |= 1u << s_shape[i].in[k].attr;
                    at->type = s_shape[i].in[k].type;
                    at->size = s_shape[i].in[k].size;
                    at->stride = s_shape[i].stride;
                    at->data = s_guest + 0x80000 + place + s_shape[i].in[k].at;
                    at->span = (d.vertex_count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size);
                }
                format = d3d9_vertex_format(&d, mask);
                old = d3d9_pack_inputs(&d, format, &st);
                nruns = nv2a_vertex_pack_plan(&d, format, run, &st2);
                memcpy(again, run, sizeof run);
                if (nv2a_vertex_pack_shapes(again, nruns, d.vertex_count, &o) != d.vertex_count) {
                    printf("shape %u is not recognised\n", i);
                    wrong++;
                }
                memset(s_out, 0xEE, (size_t)d.vertex_count * st + 16);
                nv2a_vertex_pack_rows(run, nruns, d.vertex_count, s_out + place, &bad);
                if (st != st2 || bad || memcmp(old, s_out + place, (size_t)d.vertex_count * st)
                    || s_out[place + (size_t)d.vertex_count * st] != 0xEE) {
                    printf("shape %u, %u vertices, +%u: differs\n", i, d.vertex_count, place);
                    wrong++;
                }
            }
    printf("shapes: %u wrong\n", wrong);
    return wrong != 0;
}

int main(int argc, char **argv)
{
    const uint32_t draws = argc > 1 ? (uint32_t)atoi(argv[1]) : 200000;
    static const uint32_t types[8] = { 0, 1, 2, 4, 5, 6, 2, 99 };
    uint32_t n, a, i, wrong = 0, bad_new = 0, kinds[8] = { 0 }, merged = 0, whole_copy = 0;

    for (i = 0; i < sizeof s_guest; i++)
        s_guest[i] = (uint8_t)(rnd() >> 11);
    wrong += (uint32_t)shapes();
    for (i = 0; i < sizeof s_guest; i++)
        s_guest[i] = (uint8_t)(rnd() >> 11);
    for (n = 0; n < draws; n++) {
        Nv2aGpuDraw d;
        Nv2aPackRun run[16];
        uint32_t mask = 0, st_old, st_new, nruns, vstride = 0, off = 0, bad0 = s_bad_attr, bad1 = 0, r;
        uint64_t format;
        const uint8_t *old;
        const int interleaved = rnd() % 4 != 0, fvf = rnd() % 3 == 0;
        memset(&d, 0, sizeof d);
        d.vertex_count = rnd() % 8 == 0 ? rnd() % 3 : rnd() % 300;
        for (a = 0; a < 16; a++) {
            Nv2aGpuAttr *at = &d.attr[a];
            if (rnd() % 3)
                continue;
            mask |= 1u << a;
            for (i = 0; i < 4; i++)
                at->current[i] = rnd() % 2 ? (float)(rnd() % 256) / 255.0f : (float)(int32_t)rnd() / 65536.0f;
            if (rnd() % 6 == 0)
                continue;                                   /* no array */
            at->type = fvf ? 2 : types[rnd() % 8];
            at->size = rnd() % 16 == 0 ? rnd() % 7 : 1 + rnd() % 4;
            if (fvf && rnd() % 4 == 0) { at->type = 0; at->size = 4; }
            at->data = s_guest + off;                       /* its place inside the vertex, for now */
            off += nv2a_gpu_attr_bytes(at->type, at->size) + (fvf ? 0 : rnd() % 3 * 4);
        }
        vstride = off + (fvf ? 0 : rnd() % 2 * 4);
        for (a = 0; a < 16; a++) {
            Nv2aGpuAttr *at = &d.attr[a];
            if (!at->data)
                continue;
            if (interleaved) {
                at->stride = vstride;
                at->data += 64 + rnd() % 2;                 /* aligned or not */
            } else {
                at->stride = rnd() % 10 == 0 ? 0 : nv2a_gpu_attr_bytes(at->type, at->size) + rnd() % 3 * 2;
                at->data = s_guest + (rnd() % 1000) * 4 + a * 40000;
            }
            at->span = d.vertex_count ? (d.vertex_count - 1) * at->stride + nv2a_gpu_attr_bytes(at->type, at->size) : 0;
            if (rnd() % 12 == 0)
                at->span = at->span * (rnd() % 100) / 100;  /* the array ends early */
            else if (rnd() % 2)
                at->span += rnd() % 64;
        }
        format = d3d9_vertex_format(&d, mask);
        old = d3d9_pack_inputs(&d, format, &st_old);
        nruns = nv2a_vertex_pack_plan(&d, format, run, &st_new);
        for (r = 0; r < nruns; r++) {
            kinds[run[r].op]++;
            merged += run[r].op == PK_COPY && run[r].words > 4;
        }
        whole_copy += nruns == 1 && run[0].op == PK_COPY && run[0].step == 4u * run[0].words;
        memset(s_out, 0xEE, (size_t)d.vertex_count * st_new + 16);
        nv2a_vertex_pack_rows(run, nruns, d.vertex_count, s_out, &bad1);
        bad_new += bad1;
        if (st_old != st_new || bad1 != s_bad_attr - bad0 || (old && memcmp(old, s_out, (size_t)d.vertex_count * st_old))
            || s_out[(size_t)d.vertex_count * st_new] != 0xEE) {
            if (wrong++ < 10)
                printf("draw %u differs: format %llx, %u vertices, stride %u/%u, bad %u/%u, %u runs\n", n,
                       (unsigned long long)format, d.vertex_count, st_old, st_new, s_bad_attr - bad0, bad1, nruns);
        }
    }
    printf("%u draws, %u differ; elements past their array %u; runs: copy %u (of several inputs %u), normal %u, "
           "rgba %u, short %u, byte %u, pad %u, decode %u; whole-vertex copies %u\n", draws, wrong, bad_new, kinds[0],
           merged, kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], whole_copy);

    /* speed, on this machine: a course mesh of 1500 vertices, and a 105 KB mesh of floats and a colour */
    {
        Nv2aGpuDraw d;
        Nv2aPackRun run[16];
        uint32_t st, nruns, rep, bad = 0, pairs;
        uint64_t format;
        double t0, t1, t2;
        for (pairs = 1; pairs <= 3; pairs += 2) {
            world_draw(&d, 1500, pairs);
            format = d3d9_vertex_format(&d, 0x0005u | ((1u << pairs) - 1) << 9);
            t0 = now_ms();
            for (rep = 0; rep < 4000; rep++) {
                const uint8_t *p = d3d9_pack_inputs(&d, format, &st);
                memcpy(s_out, p, 1500 * st);
            }
            t1 = now_ms();
            for (rep = 0; rep < 4000; rep++) {
                nruns = nv2a_vertex_pack_plan(&d, format, run, &st);
                nv2a_vertex_pack_rows(run, nruns, 1500, s_out, &bad);
            }
            t2 = now_ms();
            printf("course mesh, %u pairs, %u bytes a vertex: before %.2f ns a byte, rows %.2f (%u runs)\n", pairs, st,
                   (t1 - t0) * 1e6 / (4000.0 * 1500 * st), (t2 - t1) * 1e6 / (4000.0 * 1500 * st), nruns);
        }
        memset(&d, 0, sizeof d);
        d.vertex_count = 4375;                              /* 24 bytes each: 105 KB */
        d.attr[0].type = 2; d.attr[0].size = 3; d.attr[0].stride = 24; d.attr[0].data = s_guest;
        d.attr[3].type = 0; d.attr[3].size = 4; d.attr[3].stride = 24; d.attr[3].data = s_guest + 12;
        d.attr[9].type = 2; d.attr[9].size = 2; d.attr[9].stride = 24; d.attr[9].data = s_guest + 16;
        d.attr[0].span = d.attr[3].span = d.attr[9].span = 4375 * 24;
        format = d3d9_vertex_format(&d, 0x0209u);
        t0 = now_ms();
        for (rep = 0; rep < 2000; rep++) {
            const uint8_t *p = d3d9_pack_inputs(&d, format, &st);
            memcpy(s_out, p, 4375 * st);
        }
        t1 = now_ms();
        for (rep = 0; rep < 2000; rep++) {
            nruns = nv2a_vertex_pack_plan(&d, format, run, &st);
            nv2a_vertex_pack_rows(run, nruns, 4375, s_out, &bad);
        }
        t2 = now_ms();
        printf("floats and a colour, %u bytes a vertex: before %.2f ns a byte, rows %.2f (%u runs)\n", st,
               (t1 - t0) * 1e6 / (2000.0 * 4375 * st), (t2 - t1) * 1e6 / (2000.0 * 4375 * st), nruns);
    }
    printf("%s\n", wrong ? "FAIL" : "PASS");
    return wrong != 0;
}
