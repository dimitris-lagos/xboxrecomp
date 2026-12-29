/* nv2a_mesh_pool.h: the rules checked on a made-up race, fifo against streams.
 * Usage: pool_test [chunks] [frames] */
#include "nv2a_mesh_pool.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    uint32_t bytes, stride, chunk1, turn, pos, seen, packed;
    uint64_t arrays, key;
    int ever;
} Mesh;

static Nv2aMeshPool P;
static Nv2aMeshWrites W;
static uint32_t s_frame;
static uint32_t s_last_draw[MESH_POOL_CHUNKS], s_hi[MESH_POOL_CHUNKS], s_hi_turn[MESH_POOL_CHUNKS];
static int s_bad;
/* this frame */
static uint32_t f_back, f_new, f_written, f_moved;
/* all frames */
static uint64_t a_back, a_new, a_written, a_moved, a_hits;
static uint32_t a_back_frames500, a_back_max, a_work_max, a_work_frames500;

#define CHECK(c, ...) do { if (!(c)) { if (s_bad++ < 20) { printf("FAIL frame %u: ", s_frame); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static void place(Mesh *m, int stream)
{
    uint32_t k, pos;
    int discard;
    if (!nv2a_mesh_pool_put(&P, s_frame, stream, m->bytes, m->stride, &k, &pos, &discard)) {
        CHECK(0, "no place for %u bytes", m->bytes);
        m->chunk1 = 0;
        return;
    }
    CHECK(pos % m->stride == 0, "pos %u not a multiple of %u", pos, m->stride);
    CHECK(pos + m->bytes <= P.chunk_bytes, "past the chunk's end");
    if (s_hi_turn[k] != P.chunk[k].turn) {      /* the chunk begins again */
        CHECK(pos == 0, "a new turn that does not start at 0");
        CHECK(discard || s_last_draw[k] == 0xFFFFFFFFu || s_frame - s_last_draw[k] >= MESH_POOL_QUIET_FRAMES,
              "chunk %u written %u frames after its last draw, without DISCARD", k, s_frame - s_last_draw[k]);
        s_hi_turn[k] = P.chunk[k].turn;
        s_hi[k] = 0;
    } else {
        CHECK(!discard, "DISCARD in the middle of a turn");
    }
    CHECK(pos >= s_hi[k], "chunk %u: %u written over (high mark %u)", k, pos, s_hi[k]);
    s_hi[k] = pos + m->bytes;
    nv2a_mesh_pool_stored(&P, k);
    m->chunk1 = k + 1;
    m->turn = P.chunk[k].turn;
    m->pos = pos;
    m->seen = m->packed = s_frame;
    s_last_draw[k] = s_frame;
}

/* One draw of m; changed: the title wrote its arrays since the last pack. */
static void draw(Mesh *m, int changed)
{
    const int held = m->chunk1 && P.chunk[m->chunk1 - 1].turn == m->turn;
    if (held && !changed) {
        if (!P.fifo && nv2a_mesh_pool_drawn(&P, s_frame, m->chunk1 - 1, m->bytes, m->packed, &m->seen)) {
            const uint32_t from = m->chunk1 - 1;
            f_moved += m->bytes;
            place(m, MESH_KEPT);
            CHECK(m->chunk1 - 1 != from || P.forced, "moved into the chunk it leaves");
        } else {
            s_last_draw[m->chunk1 - 1] = s_frame;
            a_hits++;
        }
        return;
    }
    if (nv2a_mesh_written(&W, s_frame, m->arrays, m->key, held && changed) && !P.fifo) {
        f_written += m->bytes;
        place(m, MESH_WRITTEN);
    } else {
        if (changed || !m->ever)
            f_new += m->bytes;
        else
            f_back += m->bytes;
        place(m, MESH_NEW);
    }
    m->ever = 1;
}

static uint32_t rnd(void)
{
    static uint32_t x = 2463534242u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

#define HOT 320
#define TRACK 600
#define SOME 15
#define BURST 60
static Mesh hot[HOT], track[TRACK], some[SOME], marks, grown[4096], burst[BURST];

static void run(const char *name, uint32_t chunks, uint32_t frames, int fifo, int mixed)
{
    uint32_t i, k, grow = 0, ngrown = 0, key = 1;
    memset(&P, 0, sizeof P); memset(&W, 0, sizeof W);
    memset(s_last_draw, 0xFF, sizeof s_last_draw); memset(s_hi, 0, sizeof s_hi); memset(s_hi_turn, 0, sizeof s_hi_turn);
    a_back = a_new = a_written = a_moved = a_hits = 0;
    a_back_frames500 = a_back_max = a_work_max = a_work_frames500 = 0;
    nv2a_mesh_pool_start(&P, chunks, 2u << 20, fifo);
    /* 34 car meshes of 43 KB, 80 of 19 KB, the rest 21 KB: about 7.4 MB drawn every frame */
    for (i = 0; i < HOT; i++) {
        memset(&hot[i], 0, sizeof hot[i]);
        hot[i].stride = 28;
        hot[i].bytes = (i < 34 ? 43000u : i < 114 ? 19000u : 21000u) / 28 * 28;
        hot[i].arrays = hot[i].key = key++;
    }
    /* the course: 12 MB, each mesh in the picture for 150 of a lap's 1500 frames */
    for (i = 0; i < TRACK; i++) {
        memset(&track[i], 0, sizeof track[i]);
        track[i].stride = 28;
        track[i].bytes = (8000 + rnd() % 24000) / 28 * 28;
        track[i].arrays = track[i].key = key++;
    }
    for (i = 0; i < SOME; i++) {
        memset(&some[i], 0, sizeof some[i]);
        some[i].stride = 24;
        some[i].bytes = 12768;
        some[i].arrays = some[i].key = key++;
    }
    memset(&marks, 0, sizeof marks);
    marks.stride = 24; marks.bytes = 105000 / 24 * 24; marks.arrays = marks.key = key++;
    memset(grown, 0, sizeof grown);
    memset(burst, 0, sizeof burst);

    for (s_frame = 1; s_frame <= frames; s_frame++) {
        uint32_t work;
        nv2a_mesh_pool_flip(&P, s_frame);
        f_back = f_new = f_written = f_moved = 0;
        if (mixed == 2 && s_frame == 2500) {    /* another race: other cars, another course */
            for (i = 0; i < HOT; i++) { hot[i].chunk1 = 0; hot[i].ever = 0; hot[i].arrays = hot[i].key = key++; }
            for (i = 0; i < TRACK; i++) { track[i].chunk1 = 0; track[i].ever = 0; track[i].arrays = track[i].key = key++; }
        }
        for (i = 0; i < HOT; i++)
            if ((mixed != 1 && mixed != 3) || s_frame > i * 7 % 1200)  /* mixed: they turn up one by one, between the course's */
                draw(&hot[i], 0);
        for (i = 0; i < TRACK; i++) {
            const uint32_t at = i * 1500 / TRACK, now = s_frame % 1500;
            if ((now + 1500 - at) % 1500 < (mixed == 3 ? 700u : 150u))  /* 3: a wide view, a crowded pool */
                draw(&track[i], 0);
        }
        for (i = 0; i < SOME; i++)
            draw(&some[i], (s_frame + i * 2) % 30 == 0);
        draw(&marks, s_frame % 4 != 0);         /* rewritten in three frames of four */
        /* the growing one: a mesh never seen before in every frame, from the same arrays */
        {
            Mesh *g = &grown[ngrown++ % 4096];
            memset(g, 0, sizeof *g);
            grow = grow > 105000 ? 0 : grow + 240;
            g->stride = 24; g->bytes = (grow / 24 + 1) * 24;
            g->arrays = 0xABCDEF; g->key = key++;
            draw(g, 0);
            /* a second pass of the same frame draws it again: a hit */
            draw(g, 0);
        }
        /* now and then a corner brings 1.4 to 2.9 MB at once, in the picture for 60 frames */
        if (mixed == 3 && s_frame > 1300 && s_frame % 200 < 60) {
            const uint32_t n = 28 + s_frame / 200 * 11 % 33;
            for (i = 0; i < n; i++) {
                if (s_frame % 200 == 0) {
                    memset(&burst[i], 0, sizeof burst[i]);
                    burst[i].stride = 20; burst[i].bytes = 50000; burst[i].arrays = burst[i].key = key++;
                }
                if (s_frame % 200 == 0 || burst[i].ever)
                    draw(&burst[i], 0);
            }
        }
        CHECK(f_moved <= MESH_POOL_MOVE_BYTES || f_moved <= 105000, "moved %u bytes in a frame", f_moved);
        if (s_frame > 1300) {                   /* after the start */
            a_back += f_back; a_new += f_new; a_written += f_written; a_moved += f_moved;
            if (f_back > a_back_max) a_back_max = f_back;
            if (f_back > 500000) a_back_frames500++;
            work = f_back + f_moved;
            if (work > a_work_max) a_work_max = work;
            if (work > 500000) a_work_frames500++;
        }
    }
    k = frames - 1300;
    printf("%-8s %2u chunks: back %6.1f MB (most %4u KB a frame, %3u frames over 500 KB); moved %5.1f MB; "
           "new %6.1f MB; written %6.1f MB; most given-up+moved in a frame %4u KB; chunks begun %u, early %u, "
           "forced %u, left while drawn %u; streams %llu/%llu/%llu MB; %u frames\n",
           name, chunks, a_back / 1048576.0, a_back_max >> 10, a_back_frames500, a_moved / 1048576.0,
           a_new / 1048576.0, a_written / 1048576.0, a_work_max >> 10, P.turns, P.early, P.forced, P.left,
           (unsigned long long)(P.bytes[0] >> 20), (unsigned long long)(P.bytes[1] >> 20),
           (unsigned long long)(P.bytes[2] >> 20), k);
}

int main(int argc, char **argv)
{
    const uint32_t chunks = argc > 1 ? (uint32_t)atoi(argv[1]) : 16, frames = argc > 2 ? (uint32_t)atoi(argv[2]) : 3400;
    /* the table of written arrays by itself */
    {
        static Nv2aMeshWrites t;
        int r0 = nv2a_mesh_written(&t, 10, 7, 100, 0), r1 = nv2a_mesh_written(&t, 11, 7, 101, 0),
            r2 = nv2a_mesh_written(&t, 12, 7, 102, 0), r3 = nv2a_mesh_written(&t, 13, 7, 102, 0),
            r4 = nv2a_mesh_written(&t, 60, 7, 102, 0), r5 = nv2a_mesh_written(&t, 61, 7, 102, 1);
        s_frame = 0;
        CHECK(!r0 && !r1 && r2 && r3 && !r4 && !r5, "written arrays: %d %d %d %d %d %d", r0, r1, r2, r3, r4, r5);
    }
    run("fifo", chunks, frames, 1, 0);
    run("streams", chunks, frames, 0, 0);
    run("fifo-mix", chunks, frames, 1, 1);
    run("strm-mix", chunks, frames, 0, 1);
    run("fifo-2nd", chunks, frames, 1, 2);
    run("strm-2nd", chunks, frames, 0, 2);
    run("fifo-big", chunks, frames > 13000 ? frames : 13000, 1, 3);
    run("strm-big", chunks, frames > 13000 ? frames : 13000, 0, 3);
    if (chunks >= 16)
        CHECK(P.early <= 2, "%u chunks begun with DISCARD in the race with large frames", P.early);
    printf("%s\n", s_bad ? "FAIL" : "PASS");
    return s_bad != 0;
}
