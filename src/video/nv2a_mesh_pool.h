#ifndef NV2A_MESH_POOL_H
#define NV2A_MESH_POOL_H

/* Where packed meshes lie in a few large dynamic vertex buffers ("chunks")
 * that are made once. No Direct3D in here: the back end asks where a mesh
 * goes and with which lock, and copies it there itself, so the rules can be
 * tested without a card.
 *
 * A chunk is only ever written from its start to its end (NOOVERWRITE), and
 * from its start again only after it was given up -- every mesh in it
 * forgotten -- and MESH_POOL_QUIET_FRAMES flips have passed since the last
 * draw from it, so that the card has read whatever was drawn from it. A chunk that must be written sooner is
 * written with DISCARD, which lets the driver swap it and may stall.
 *
 * Three streams fill a chunk each, so that what dies together lies together:
 *   MESH_NEW      a mesh packed for the first time;
 *   MESH_WRITTEN  a mesh from arrays the title keeps writing: its copy is
 *                 dead a frame or two later, so a chunk of them empties by
 *                 itself;
 *   MESH_KEPT     a mesh that was still drawn when its chunk had to go.
 *
 * A few chunks (`ahead`) are always empty or on their way to it, so that a
 * stream finds one the card is done with. When there are too few, the chunk
 * to empty is the one whose meshes are drawn least (bytes a frame), not the
 * oldest. It is not given up at once: while it is "leaving", a mesh drawn
 * from it is packed again into MESH_KEPT, at most MESH_POOL_MOVE_BYTES a
 * frame, and drawn from its old place until its turn comes. The chunk is
 * given up when nothing was drawn from it for MESH_POOL_IDLE_FRAMES; a mesh
 * drawn again later than that is packed again like a new one. A chunk of
 * written meshes leaves as soon as it is full; a mesh in it that the title
 * stopped writing (MESH_POOL_SETTLED_FRAMES old) is moved like any other.
 *
 * MESH_POOL_SPARE chunks are to be really empty, for the frame that brings a
 * few megabytes at once: when there are fewer, the leaving chunk drawn least
 * is given up early if no more than MESH_POOL_SPILL_BYTES of it are still in
 * the picture. Packing those again costs less than a wait for the card.
 *
 * fifo: the rule before this one, for comparison: one stream, the chunks in a
 * circle, the next one given up a chunk ahead. */

#include <stdint.h>
#include <string.h>

#define MESH_POOL_CHUNKS 64
#define MESH_POOL_STREAMS_LEAST 8       /* fewer chunks: fifo */
#define MESH_POOL_QUIET_FRAMES 3        /* flips after which the card has read what was drawn before */
#define MESH_POOL_IDLE_FRAMES 8         /* not drawn from for these: nothing in it is in the picture */
#define MESH_POOL_MOVE_BYTES (96u << 10) /* of meshes moved out of leaving chunks, a frame */
#define MESH_POOL_SPARE 2               /* chunks to have empty, not only on their way to it */
#define MESH_POOL_SPILL_BYTES (192u << 10) /* still drawn from a leaving chunk that is given up for that */
#define MESH_POOL_SETTLED_FRAMES 8      /* a written mesh this old is not being written any more */

enum { MESH_NEW, MESH_KEPT, MESH_WRITTEN, MESH_STREAMS };
enum { MESH_CHUNK_EMPTY, MESH_CHUNK_FILLING, MESH_CHUNK_FULL, MESH_CHUNK_LEAVING };

typedef struct {
    uint32_t turn;                      /* counts up when its meshes are given up; never 0 */
    uint32_t given_up;                  /* the frame then */
    uint32_t used;                      /* the frame of the last draw from it */
    uint32_t drawn, heat;               /* bytes of its meshes drawn in this frame, each once; and lately */
    uint8_t state, stream;              /* MESH_CHUNK_, and the stream that filled it */
    uint8_t written;                    /* since it was made */
    uint8_t discard;                    /* its next lock must be a DISCARD */
} Nv2aMeshChunk;

typedef struct {
    Nv2aMeshChunk chunk[MESH_POOL_CHUNKS];
    uint32_t n, chunk_bytes;
    uint32_t ahead;                     /* chunks kept empty or leaving */
    int fifo;
    struct { uint32_t at, pos; } head[MESH_STREAMS];    /* at == MESH_POOL_CHUNKS: no chunk yet */
    uint32_t moved;                     /* bytes moved out of leaving chunks in this frame */
    /* since the start */
    uint32_t turns;                     /* chunks begun */
    uint32_t early;                     /* of them with DISCARD: the card might still read them */
    uint32_t forced;                    /* of them taken from meshes still held: no chunk was empty */
    uint32_t spilled;                   /* leaving chunks given up early, to have some empty */
    uint32_t left;                      /* chunks that had to leave while drawn from */
    uint32_t moves;                     /* meshes moved out of leaving chunks */
    uint64_t moved_bytes, bytes[MESH_STREAMS];
} Nv2aMeshPool;

static inline void nv2a_mesh_pool_give_up(Nv2aMeshPool *p, uint32_t frame, uint32_t k)
{
    Nv2aMeshChunk *c = &p->chunk[k];
    c->turn++;
    c->given_up = frame;
    c->drawn = c->heat = 0;
    c->state = MESH_CHUNK_EMPTY;
}

/* `chunks` empty chunks of `chunk_bytes`; whatever lay in the pool is given up. */
static inline void nv2a_mesh_pool_start(Nv2aMeshPool *p, uint32_t chunks, uint32_t chunk_bytes, int fifo)
{
    uint32_t k;
    for (k = 0; k < MESH_POOL_CHUNKS; k++) {
        const uint32_t turn = p->chunk[k].turn + 1;
        memset(&p->chunk[k], 0, sizeof p->chunk[k]);
        p->chunk[k].turn = turn ? turn : 1;
    }
    p->n = chunks < MESH_POOL_CHUNKS ? chunks : MESH_POOL_CHUNKS;
    p->chunk_bytes = chunk_bytes;
    p->fifo = fifo || p->n < MESH_POOL_STREAMS_LEAST;
    p->ahead = p->n >= 12 ? 3 : 2;
    p->moved = 0;
    for (k = 0; k < MESH_STREAMS; k++) {
        p->head[k].at = MESH_POOL_CHUNKS;
        p->head[k].pos = 0;
    }
    if (p->fifo)
        p->head[MESH_NEW].at = 0;
}

/* The chunk to empty next: the one whose meshes are drawn least, of those
 * equal the one not drawn from for longest. MESH_POOL_CHUNKS: none. */
static inline uint32_t nv2a_mesh_pool_victim(const Nv2aMeshPool *p, uint32_t frame, int leaving_too)
{
    uint32_t k, v = MESH_POOL_CHUNKS;
    for (k = 0; k < p->n; k++) {
        const Nv2aMeshChunk *c = &p->chunk[k];
        if (c->state != MESH_CHUNK_FULL && !(leaving_too && c->state == MESH_CHUNK_LEAVING))
            continue;
        if (v == MESH_POOL_CHUNKS || c->heat < p->chunk[v].heat
            || (c->heat == p->chunk[v].heat && frame - c->used > frame - p->chunk[v].used))
            v = k;
    }
    return v;
}

/* Has the card read everything that was drawn from the chunk? */
static inline int nv2a_mesh_pool_quiet(const Nv2aMeshChunk *c, uint32_t frame)
{
    return !c->written || frame - c->used >= MESH_POOL_QUIET_FRAMES;
}

/* The stream's chunk `full` has no room left: an empty one for it, the one
 * the card has been done with for longest. */
static inline uint32_t nv2a_mesh_pool_next(Nv2aMeshPool *p, uint32_t frame, uint32_t full, int stream)
{
    uint32_t k, best = MESH_POOL_CHUNKS, best_age = 0;
    int best_quiet = 0;
    Nv2aMeshChunk *c;

    /* A full chunk of written meshes leaves at once: its copies are written
     * over within a frame or two, and then nothing is drawn from it. */
    if (full != MESH_POOL_CHUNKS)
        p->chunk[full].state = p->chunk[full].stream == MESH_WRITTEN ? MESH_CHUNK_LEAVING : MESH_CHUNK_FULL;
    for (k = 0; k < p->n; k++) {
        const uint32_t age = frame - p->chunk[k].used;
        const int quiet = nv2a_mesh_pool_quiet(&p->chunk[k], frame);
        if (p->chunk[k].state != MESH_CHUNK_EMPTY)
            continue;
        if (best == MESH_POOL_CHUNKS || quiet > best_quiet || (quiet == best_quiet && age > best_age)) {
            best = k;
            best_quiet = quiet;
            best_age = age;
        }
    }
    if (best == MESH_POOL_CHUNKS) {             /* the streams outran the emptying */
        best = nv2a_mesh_pool_victim(p, frame, 1);
        if (best == MESH_POOL_CHUNKS)
            return best;
        best_quiet = nv2a_mesh_pool_quiet(&p->chunk[best], frame);
        nv2a_mesh_pool_give_up(p, frame, best);
        p->forced++;
    }
    c = &p->chunk[best];
    if (!best_quiet) {                          /* the card may still read it */
        c->discard = 1;
        p->early++;
    }
    c->state = MESH_CHUNK_FILLING;
    c->stream = (uint8_t)stream;
    c->used = frame;
    p->turns++;
    return best;
}

/* fifo: the next chunk of the circle, and the one after it given up. */
static inline uint32_t nv2a_mesh_pool_next_fifo(Nv2aMeshPool *p, uint32_t frame, uint32_t full)
{
    const uint32_t k = (full + 1) % p->n;
    if (p->chunk[k].written && frame - p->chunk[k].given_up < MESH_POOL_QUIET_FRAMES) {
        p->chunk[k].discard = 1;
        p->early++;
    }
    nv2a_mesh_pool_give_up(p, frame, (k + 1) % p->n);
    p->turns++;
    return k;
}

/* A place for a mesh of `bytes`, at a multiple of `stride`: *chunk and *pos.
 * *discard: lock with DISCARD, else with NOOVERWRITE; tell
 * nv2a_mesh_pool_stored() when the lock succeeded. 0: it does not fit. */
static inline int nv2a_mesh_pool_put(Nv2aMeshPool *p, uint32_t frame, int stream, uint32_t bytes, uint32_t stride,
                                     uint32_t *chunk, uint32_t *pos, int *discard)
{
    uint32_t k, at;
    if (!p->n || !bytes || !stride || bytes > p->chunk_bytes)
        return 0;
    if (p->fifo)
        stream = MESH_NEW;
    k = p->head[stream].at;
    at = (p->head[stream].pos + stride - 1) / stride * stride;
    if (k == MESH_POOL_CHUNKS || at + bytes > p->chunk_bytes) {
        k = p->fifo ? nv2a_mesh_pool_next_fifo(p, frame, k) : nv2a_mesh_pool_next(p, frame, k, stream);
        if (k == MESH_POOL_CHUNKS) {
            p->head[stream].at = k;
            return 0;
        }
        p->head[stream].at = k;
        at = 0;
    }
    p->head[stream].pos = at + bytes;
    p->chunk[k].written = 1;
    p->chunk[k].used = frame;
    p->chunk[k].drawn += bytes;
    p->bytes[stream] += bytes;
    *chunk = k;
    *pos = at;
    *discard = p->chunk[k].discard;
    return 1;
}

static inline void nv2a_mesh_pool_stored(Nv2aMeshPool *p, uint32_t chunk)
{
    p->chunk[chunk].discard = 0;
}

/* A mesh of `bytes` in `chunk` is drawn; it was packed in frame `packed`, and
 * *seen is its own note of the frame it was last counted in. 1: the chunk is
 * leaving and this frame has room to move the mesh: pack it again now, into
 * MESH_KEPT. 0: draw it where it is. */
static inline int nv2a_mesh_pool_drawn(Nv2aMeshPool *p, uint32_t frame, uint32_t chunk, uint32_t bytes,
                                       uint32_t packed, uint32_t *seen)
{
    Nv2aMeshChunk *c = &p->chunk[chunk];
    if (c->state == MESH_CHUNK_LEAVING
        && (c->stream != MESH_WRITTEN || frame - packed >= MESH_POOL_SETTLED_FRAMES)
        && (!p->moved || p->moved + bytes <= MESH_POOL_MOVE_BYTES)) {
        p->moved += bytes;
        p->moved_bytes += bytes;
        p->moves++;
        return 1;
    }
    c->used = frame;
    if (*seen != frame) {
        *seen = frame;
        c->drawn += bytes;
    }
    return 0;
}

/* Frame `frame` begins: how much of each chunk was in the last picture, and
 * room made ahead of the streams. */
static inline void nv2a_mesh_pool_flip(Nv2aMeshPool *p, uint32_t frame)
{
    uint32_t k, ahead = 0, empty = 0, least = MESH_POOL_CHUNKS;
    p->moved = 0;
    if (p->fifo)
        return;
    for (k = 0; k < p->n; k++) {
        Nv2aMeshChunk *c = &p->chunk[k];
        const uint32_t cooled = c->heat - (c->heat + 3) / 4;
        c->heat = c->drawn > cooled ? c->drawn : cooled;
        c->drawn = 0;
        if (c->state == MESH_CHUNK_LEAVING && frame - c->used > MESH_POOL_IDLE_FRAMES)
            nv2a_mesh_pool_give_up(p, frame, k);        /* nothing in it is drawn any more */
        ahead += c->state == MESH_CHUNK_EMPTY || c->state == MESH_CHUNK_LEAVING;
        empty += c->state == MESH_CHUNK_EMPTY;
        if (c->state == MESH_CHUNK_LEAVING && (least == MESH_POOL_CHUNKS || c->heat < p->chunk[least].heat))
            least = k;
    }
    if (empty < MESH_POOL_SPARE && least != MESH_POOL_CHUNKS && p->chunk[least].heat <= MESH_POOL_SPILL_BYTES) {
        nv2a_mesh_pool_give_up(p, frame, least);
        p->spilled++;
    }
    while (ahead < p->ahead && (k = nv2a_mesh_pool_victim(p, frame, 0)) != MESH_POOL_CHUNKS) {
        if (frame - p->chunk[k].used > MESH_POOL_IDLE_FRAMES) {
            nv2a_mesh_pool_give_up(p, frame, k);
        } else {
            p->chunk[k].state = MESH_CHUNK_LEAVING;
            p->left++;
        }
        ahead++;
    }
}

/* ---- arrays the title keeps writing ------------------------------------
 *
 * Skid marks, smoke, a display: the title writes the array every frame or
 * two, and often draws a vertex or two more each time, which makes it a mesh
 * never seen before. Its copies go to MESH_WRITTEN. `arrays` names where the
 * inputs lie and how they are read, without the vertex count and without the
 * values of inputs that have no array; `key` is the whole mesh. */
#define MESH_WRITES 1024                /* a power of two */
#define MESH_WRITES_FRAMES 4            /* written again within these: still being written */
#define MESH_WRITES_LEAST 2             /* that many times in a row */

typedef struct {
    struct {
        uint64_t arrays, key;           /* the mesh last packed from these arrays */
        uint32_t frame;                 /* of the last pack that found them written */
        uint32_t writes;                /* such packs in a row */
    } at[MESH_WRITES];
} Nv2aMeshWrites;

/* A mesh is packed from `arrays` as `key`; `changed`: its pages were written
 * since it was last packed as this key. 1: the title keeps writing them. */
static inline int nv2a_mesh_written(Nv2aMeshWrites *t, uint32_t frame, uint64_t arrays, uint64_t key, int changed)
{
    uint32_t i = (uint32_t)arrays & (MESH_WRITES - 1);
    if (t->at[i].arrays != arrays) {
        t->at[i].arrays = arrays;
        t->at[i].key = key;
        t->at[i].frame = frame;
        t->at[i].writes = 0;
        return 0;
    }
    if (changed || t->at[i].key != key) {       /* other bytes, or another count of them */
        t->at[i].writes = frame - t->at[i].frame <= MESH_WRITES_FRAMES ? t->at[i].writes + 1 : 1;
        t->at[i].frame = frame;
        t->at[i].key = key;
    }
    return t->at[i].writes >= MESH_WRITES_LEAST && frame - t->at[i].frame <= MESH_WRITES_FRAMES;
}

#endif
