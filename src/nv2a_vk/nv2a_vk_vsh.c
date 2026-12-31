/* A title's vertex program as SPIR-V of its own (nv2a_vk_vsh.h). */
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_vsh.h"

enum { OP_NAME = 5, OP_TYPE_INT = 21, OP_TYPE_FLOAT = 22, OP_TYPE_POINTER = 32,
       OP_CONSTANT = 43, OP_CONSTANT_COMPOSITE = 44, OP_FUNCTION = 54, OP_FUNCTION_END = 56,
       OP_FUNCTION_CALL = 57, OP_LOAD = 61, OP_STORE = 62, OP_ACCESS_CHAIN = 65,
       OP_VECTOR_SHUFFLE = 79, OP_F_NEGATE = 127, OP_LABEL = 248, OP_RETURN = 253 };
#define STORAGE_INPUT 1u

/* own.vert's names, in this order. */
enum { F_AT, F_FROM, F_PACKED, F_SHORTS, F_ARL, F_MUL, F_ADD, F_MAD, F_DP3, F_DPH, F_DP4, F_DST,
       F_MIN, F_MAX, F_SLT, F_SGE, F_RCP, F_RCC, F_RSQ, F_EXP, F_LOG, F_LIT, F_PROGRAM, FUNCTIONS };
static const char *const s_functions[FUNCTIONS] = {
    "c_at", "c_from", "v_packed", "v_shorts", "m_arl", "m_mul", "m_add", "m_mad", "m_dp3",
    "m_dph", "m_dp4", "m_dst", "m_min", "m_max", "m_slt", "m_sge", "i_rcp", "i_rcc", "i_rsq", "i_exp",
    "i_log", "i_lit", "program" };
/* oPos, then the output registers from 3; 1 and 2 are none. */
static const char *const s_outputs[13] = {
    "p_pos", NULL, NULL, "p_d0", "p_d1", "p_fog", "p_size", "p_b0", "p_b1", "p_t0", "p_t1",
    "p_t2", "p_t3" };

typedef struct { uint32_t *w; size_t n, room; int bad; } Words;

static void put(Words *o, uint32_t w)
{
    if (o->n == o->room) {
        size_t room = o->room ? 2 * o->room : 4096;
        uint32_t *more = (uint32_t *)realloc(o->w, room * sizeof *more);

        if (!more) {
            o->bad = 1;
            return;
        }
        o->w = more;
        o->room = room;
    }
    o->w[o->n++] = w;
}

static void put_all(Words *o, const uint32_t *w, size_t n)
{
    while (n--)
        put(o, *w++);
}

typedef struct {
    Words types, body;          /* constants; program()'s instructions */
    uint32_t next;              /* the first id not used */
    uint32_t f32, s32, vec4, in_vec4, inputs;
    uint32_t fn[FUNCTIONS], out[13];
    uint32_t attr[16], fixed[192];      /* read before */
    uint32_t zero, start;       /* 0, 0, 0, 0 and 0, 0, 0, 1 */
    uint32_t a0;
} Make;

static uint32_t constant(Make *m, uint32_t type, uint32_t bits)
{
    put(&m->types, 4u << 16 | OP_CONSTANT);
    put(&m->types, type);
    put(&m->types, m->next);
    put(&m->types, bits);
    return m->next++;
}

static uint32_t four(Make *m, uint32_t xyz, uint32_t w)
{
    put(&m->types, 7u << 16 | OP_CONSTANT_COMPOSITE);
    put(&m->types, m->vec4);
    put(&m->types, m->next);
    put(&m->types, xyz);
    put(&m->types, xyz);
    put(&m->types, xyz);
    put(&m->types, w);
    return m->next++;
}

static uint32_t call(Make *m, uint32_t type, int f, uint32_t n, uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t arg[3];

    arg[0] = a;
    arg[1] = b;
    arg[2] = c;
    put(&m->body, (4u + n) << 16 | OP_FUNCTION_CALL);
    put(&m->body, type);
    put(&m->body, m->next);
    put(&m->body, m->fn[f]);
    put_all(&m->body, arg, n);
    return m->next++;
}

static uint32_t shuffle(Make *m, uint32_t a, uint32_t b, const uint32_t from[4])
{
    put(&m->body, 9u << 16 | OP_VECTOR_SHUFFLE);
    put(&m->body, m->vec4);
    put(&m->body, m->next);
    put(&m->body, a);
    put(&m->body, b);
    put_all(&m->body, from, 4);
    return m->next++;
}

/* `v` where the mask's bits (8: x) are set, else `old`. */
static uint32_t written(Make *m, uint32_t old, uint32_t v, uint32_t mask)
{
    uint32_t from[4], i;

    if (!(mask & 15u))
        return old;
    if ((mask & 15u) == 15u)
        return v;
    for (i = 0; i < 4; i++)
        from[i] = i + (mask >> (3 - i) & 1u ? 4u : 0u);
    return shuffle(m, old, v, from);
}

static uint32_t operand(Make *m, uint32_t v, uint32_t swizzle, uint32_t negate)
{
    uint32_t from[4], i;

    if (swizzle != 0x1B) {
        for (i = 0; i < 4; i++)
            from[i] = swizzle >> (6 - 2 * i) & 3u;
        v = shuffle(m, v, v, from);
    }
    if (!negate)
        return v;
    put(&m->body, 4u << 16 | OP_F_NEGATE);
    put(&m->body, m->vec4);
    put(&m->body, m->next);
    put(&m->body, v);
    return m->next++;
}

static uint32_t attribute(Make *m, uint32_t a, uint32_t how)
{
    uint32_t at, v;

    if (m->attr[a])
        return m->attr[a];
    at = constant(m, m->s32, a);
    put(&m->body, 5u << 16 | OP_ACCESS_CHAIN);
    put(&m->body, m->in_vec4);
    put(&m->body, m->next);
    put(&m->body, m->inputs);
    put(&m->body, at);
    put(&m->body, 4u << 16 | OP_LOAD);
    put(&m->body, m->vec4);
    put(&m->body, m->next + 1);
    put(&m->body, m->next);
    v = m->next + 1;
    m->next += 2;
    if (how == NV2A_VK_PACKED)
        v = call(m, m->vec4, F_PACKED, 1, v, 0, 0);
    else if (how > NV2A_VK_SHORTS)
        v = call(m, m->vec4, F_SHORTS, 2, v, constant(m, m->s32, how - NV2A_VK_SHORTS), 0);
    return m->attr[a] = v;
}

static uint32_t constant_register(Make *m, uint32_t c, int from_a0)
{
    if (from_a0)
        return call(m, m->vec4, F_FROM, 2, constant(m, m->s32, c), m->a0, 0);
    if (c >= 192)
        c = 0;
    if (!m->fixed[c])
        m->fixed[c] = call(m, m->vec4, F_AT, 1, constant(m, m->s32, c), 0, 0);
    return m->fixed[c];
}

static int make_program(Make *m, const uint32_t (*program)[4], uint32_t count,
                        const uint8_t how[16])
{
    static const signed char mac[16] = { -1, -1, F_MUL, F_ADD, F_MAD, F_DP3, F_DPH, F_DP4, F_DST,
                                         F_MIN, F_MAX, F_SLT, F_SGE, -1, -1, -1 };
    static const signed char ilu[8] = { -1, -1, F_RCP, F_RCC, F_RSQ, F_EXP, F_LOG, F_LIT };
    uint32_t r[13], o[13], i, k;

    for (i = 0; i < 13; i++) {
        r[i] = i == 12 ? m->start : m->zero;
        o[i] = i == 3 || i == 4 || i >= 7 ? m->start : m->zero;
    }
    for (i = 0; i < count; i++) {
        uint32_t w1 = program[i][1], w2 = program[i][2], w3 = program[i][3];
        uint32_t mop = w1 >> 21 & 15u, iop = w1 >> 25 & 7u;
        uint32_t file[3], reg[3], swizzle[3], negate[3], src[3] = { 0, 0, 0 };
        uint32_t dst = w3 >> 20 & 15u, outs = w3 >> 12 & 15u;
        uint32_t v = m->zero, s = m->zero, reads;

        if (mop > 13)
            return 0;
        file[0] = w2 >> 26 & 3u;
        file[1] = w2 >> 11 & 3u;
        file[2] = w3 >> 28 & 3u;
        reg[0] = w2 >> 28;
        reg[1] = w2 >> 13 & 15u;
        reg[2] = (w2 & 3u) << 2 | w3 >> 30;
        swizzle[0] = w1 & 255u;
        swizzle[1] = w2 >> 17 & 255u;
        swizzle[2] = w2 >> 2 & 255u;
        negate[0] = w1 >> 8 & 1u;
        negate[1] = w2 >> 25 & 1u;
        negate[2] = w2 >> 10 & 1u;
        reads = (mop ? 1u : 0u) | (mop == 2 || (mop >= 4 && mop <= 12) ? 2u : 0u)
              | (mop == 3 || mop == 4 || iop ? 4u : 0u);
        for (k = 0; k < 3; k++) {
            if (!(reads >> k & 1u))
                continue;
            src[k] = file[k] == 1 ? r[reg[k] <= 12 ? reg[k] : 0]
                   : file[k] == 2 ? attribute(m, w1 >> 9 & 15u, how[w1 >> 9 & 15u])
                   : constant_register(m, w1 >> 13 & 255u, w3 >> 1 & 1u);
            src[k] = operand(m, src[k], swizzle[k], negate[k]);
        }
        if (mop == 1 || mop == 13)
            v = src[0];
        else if (mop == 3)
            v = call(m, m->vec4, F_ADD, 2, src[0], src[2], 0);
        else if (mop)
            v = call(m, m->vec4, mac[mop], mop == 4 ? 3 : 2, src[0], src[1], src[2]);
        if (iop)
            s = iop == 1 ? src[2] : call(m, m->vec4, ilu[iop], 1, src[2], 0, 0);
        if (mop == 13)
            m->a0 = call(m, m->s32, F_ARL, 1, src[0], 0, 0);
        else if (mop && dst <= 12)
            r[dst] = written(m, r[dst], v, w3 >> 24);
        if (iop) {
            uint32_t d = mop ? 1u : dst;

            if (d <= 12)
                r[d] = written(m, r[d], s, w3 >> 16);
        }
        if (outs && (w3 & 0x800u)) {
            uint32_t to = w3 >> 3 & 255u, from = w3 & 4u ? s : v;

            if (to == 0)
                r[12] = written(m, r[12], from, outs);
            else if (to < 13)
                o[to] = written(m, o[to], from, outs);
        }
    }
    o[0] = r[12];
    for (i = 0; i < 13; i++)
        if (s_outputs[i]) {
            put(&m->body, 3u << 16 | OP_STORE);
            put(&m->body, m->out[i]);
            put(&m->body, o[i]);
        }
    return 1;
}

/* A name glslang gave: a function's goes on with "(" and its parameters. */
static int named(const uint32_t *text, const char *name)
{
    size_t n = strlen(name);
    const char *s = (const char *)text;

    return strncmp(s, name, n) == 0 && (s[n] == 0 || s[n] == '(');
}

uint32_t *nv2a_vk_vsh(const uint32_t (*program)[4], uint32_t count, const uint8_t how[16],
                      const uint32_t *from, size_t from_words, size_t *words)
{
    size_t at, first = 0, begin = 0, end = 0;
    Make m;
    Words out;
    uint32_t i, zero, one;
    int ok = 1;

    memset(&m, 0, sizeof m);
    memset(&out, 0, sizeof out);
    m.next = from[3];
    for (at = 5; at < from_words; at += from[at] >> 16) {
        const uint32_t *w = from + at;
        uint32_t op = w[0] & 0xFFFFu;

        if (!(w[0] >> 16))
            return NULL;
        if (op == OP_NAME) {
            for (i = 0; i < FUNCTIONS; i++)
                if (named(w + 2, s_functions[i]))
                    m.fn[i] = w[1];
            for (i = 0; i < 13; i++)
                if (s_outputs[i] && named(w + 2, s_outputs[i]))
                    m.out[i] = w[1];
            if (named(w + 2, "i_v"))
                m.inputs = w[1];
        } else if (op == OP_TYPE_FLOAT && w[2] == 32) {
            m.f32 = w[1];
        } else if (op == OP_TYPE_INT && w[2] == 32 && w[3] == 1) {
            m.s32 = w[1];
        } else if (op == OP_FUNCTION) {
            if (!first)
                first = at;
            if (w[2] == m.fn[F_MUL])
                m.vec4 = w[1];
            if (w[2] == m.fn[F_PROGRAM])
                begin = at;
        } else if (op == OP_FUNCTION_END && begin && !end) {
            end = at;
        }
    }
    for (at = 5; at < first; at += from[at] >> 16)
        if ((from[at] & 0xFFFFu) == OP_TYPE_POINTER && from[at + 2] == STORAGE_INPUT
            && from[at + 3] == m.vec4)
            m.in_vec4 = from[at + 1];
    for (i = 0; i < FUNCTIONS; i++)
        ok &= m.fn[i] != 0;
    for (i = 0; i < 13; i++)
        ok &= !s_outputs[i] || m.out[i];
    if (!ok || !m.f32 || !m.s32 || !m.vec4 || !m.in_vec4 || !m.inputs || !begin || !end)
        return NULL;

    zero = constant(&m, m.f32, 0);
    one = constant(&m, m.f32, 0x3F800000u);
    m.zero = four(&m, zero, zero);
    m.start = four(&m, zero, one);
    m.a0 = constant(&m, m.s32, 0);
    ok = make_program(&m, program, count, how);

    /* Without the names: those of program()'s own variables would name nothing. */
    put_all(&out, from, 5);
    for (at = 5; at < first; at += from[at] >> 16)
        if ((from[at] & 0xFFFFu) != OP_NAME)
            put_all(&out, from + at, from[at] >> 16);
    put_all(&out, m.types.w, m.types.n);
    put_all(&out, from + first, begin - first + (from[begin] >> 16));
    put(&out, 2u << 16 | OP_LABEL);
    put(&out, m.next++);
    put_all(&out, m.body.w, m.body.n);
    put(&out, 1u << 16 | OP_RETURN);
    put_all(&out, from + end, from_words - end);
    if (ok && !out.bad && !m.types.bad && !m.body.bad) {
        out.w[3] = m.next;
        *words = out.n;
    } else {
        free(out.w);
        out.w = NULL;
    }
    free(m.types.w);
    free(m.body.w);
    return out.w;
}
