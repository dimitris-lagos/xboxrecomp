/* A shader for one state, from the shader for any state (nv2a_vk_shrink.h). */
#include <math.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_shrink.h"

enum { OP_UNDEF = 1, OP_NAME = 5, OP_MEMBER_NAME = 6, OP_LINE = 8, OP_EXT_INST_IMPORT = 11,
       OP_EXT_INST = 12, OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16, OP_TYPE_VOID = 19,
       OP_TYPE_BOOL = 20, OP_TYPE_INT = 21, OP_TYPE_FLOAT = 22, OP_TYPE_VECTOR = 23,
       OP_TYPE_ARRAY = 28, OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_TYPE_FUNCTION = 33,
       OP_CONSTANT_TRUE = 41, OP_CONSTANT_FALSE = 42, OP_CONSTANT = 43,
       OP_CONSTANT_COMPOSITE = 44, OP_CONSTANT_NULL = 46, OP_SPEC_TRUE = 48, OP_SPEC_FALSE = 49,
       OP_SPEC = 50, OP_SPEC_COMPOSITE = 51, OP_SPEC_OP = 52, OP_FUNCTION = 54,
       OP_FUNCTION_PARAMETER = 55, OP_FUNCTION_END = 56, OP_FUNCTION_CALL = 57, OP_VARIABLE = 59,
       OP_LOAD = 61, OP_STORE = 62, OP_ACCESS_CHAIN = 65, OP_DECORATE = 71,
       OP_MEMBER_DECORATE = 72, OP_VECTOR_SHUFFLE = 79, OP_COMPOSITE_CONSTRUCT = 80,
       OP_COMPOSITE_EXTRACT = 81, OP_COMPOSITE_INSERT = 82, OP_SAMPLED_IMAGE = 86,
       OP_SAMPLE_IMPLICIT = 87, OP_SAMPLE_EXPLICIT = 88, OP_FETCH = 95, OP_GATHER = 96,
       OP_IMAGE = 100, OP_QUERY_SIZE_LOD = 103, OP_QUERY_SIZE = 104, OP_F_TO_U = 109,
       OP_F_TO_S = 110, OP_S_TO_F = 111, OP_U_TO_F = 112, OP_BITCAST = 124, OP_S_NEGATE = 126,
       OP_F_NEGATE = 127, OP_I_ADD = 128, OP_F_ADD = 129, OP_I_SUB = 130, OP_F_SUB = 131,
       OP_I_MUL = 132, OP_F_MUL = 133, OP_U_DIV = 134, OP_F_DIV = 136, OP_U_MOD = 137,
       OP_VECTOR_TIMES_SCALAR = 142, OP_DOT = 148, OP_LOGICAL_EQUAL = 164,
       OP_LOGICAL_NOT_EQUAL = 165, OP_LOGICAL_OR = 166, OP_LOGICAL_AND = 167, OP_LOGICAL_NOT = 168,
       OP_SELECT = 169, OP_I_EQUAL = 170, OP_I_NOT_EQUAL = 171, OP_U_GREATER = 172,
       OP_S_GREATER = 173, OP_U_GREATER_EQUAL = 174, OP_S_GREATER_EQUAL = 175, OP_U_LESS = 176,
       OP_S_LESS = 177, OP_U_LESS_EQUAL = 178, OP_S_LESS_EQUAL = 179, OP_F_EQUAL = 180,
       OP_F_UNORD_NOT_EQUAL = 183, OP_F_LESS = 184, OP_F_GREATER = 186, OP_F_LESS_EQUAL = 188,
       OP_F_GREATER_EQUAL = 190, OP_SHIFT_RIGHT = 194, OP_SHIFT_RIGHT_SIGNED = 195,
       OP_SHIFT_LEFT = 196, OP_OR = 197, OP_XOR = 198, OP_AND = 199, OP_NOT = 200,
       OP_BIT_FIELD_U = 203, OP_DPDX = 207,
       OP_FWIDTH_COARSE = 215, OP_PHI = 245, OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247,
       OP_LABEL = 248, OP_BRANCH = 249, OP_BRANCH_CONDITIONAL = 250, OP_SWITCH = 251,
       OP_RETURN = 253, OP_RETURN_VALUE = 254, OP_UNREACHABLE = 255, OP_COPY_LOGICAL = 400,
       OP_DEMOTE = 5380 };
enum { CLASS_INPUT = 1, CLASS_OUTPUT = 3, CLASS_PRIVATE = 6, CLASS_FUNCTION = 7 };
enum { DECORATION_SPEC_ID = 1, DECORATION_BUILTIN = 11, DECORATION_NO_CONTRACTION = 42 };

#define NONE 0xFFFFFFFFu
#define HEADS 4096u
#define DEEPEST 64              /* calls and branches within one another */

/* A value: known, or what an instruction written out gives, or made of others. */
enum { KNOWN, GIVEN, PARTS, UNSET, POINTER };
typedef struct Value Value;
struct Value {
    uint8_t kind, count;        /* parts; or a pointer's steps */
    uint32_t type;              /* a pointer's: what it is to */
    uint32_t bits;              /* KNOWN; GIVEN: its id; POINTER: the variable */
    uint32_t id;                /* once it has been written out as a constant, or 0 */
    const Value *of[];
};

typedef struct Out Out;
struct Out {                    /* an instruction written out */
    Out *next, *before, *same;  /* in its block; in the table of those there are */
    uint32_t hash, live;
    uint32_t result;            /* its place among the words, or 0 */
    uint32_t exact;             /* NoContraction */
    uint32_t n, w[];
};

typedef struct Block Block;
struct Block {
    Block *next;
    Out *first, *last;
    uint32_t label, condition;  /* 0: goes on to `to` */
    uint32_t to, other, merge;
    uint32_t gone;
};

typedef struct Chunk { struct Chunk *next; } Chunk;

typedef struct {
    const uint32_t *w;
    size_t n;
    uint32_t bound, next;               /* ids of the source; of what is written */
    const uint32_t **def;               /* by id, the instruction that gives it */
    const Value **is;                   /* and what it is in the call that runs */
    const Value **held;                 /* by a variable's place */
    uint32_t *place;                    /* of a variable, from 1; 0: not one that is followed */
    uint8_t *exact;                     /* by id */
    Out **gives;                        /* by id - bound */
    uint32_t gives_room;
    uint32_t variables, glsl, main;
    Value *undef;
    Out *globals, *globals_last;        /* added types and constants */
    Out *heads[HEADS];
    Out *log[65536];                    /* in the order they came into the table */
    uint32_t logged;
    Block *blocks, *block;
    uint32_t budget, deep;
    Chunk *chunks;
    uint8_t *at;
    size_t left;
    jmp_buf fail;
} S;

static void fail(S *s)
{
    longjmp(s->fail, 1);
}

static void *get(S *s, size_t bytes)
{
    enum { CHUNK = 1 << 18 };
    void *p;

    bytes = (bytes + 15) & ~(size_t)15;
    if (bytes > s->left) {
        size_t size = bytes + 16 > CHUNK ? bytes + 16 : CHUNK;
        Chunk *c = (Chunk *)calloc(1, size);

        if (!c)
            fail(s);
        c->next = s->chunks;
        s->chunks = c;
        s->at = (uint8_t *)c + 16;
        s->left = size - 16;
    }
    p = s->at;
    s->at += bytes;
    s->left -= bytes;
    return p;
}

/* ---- types ---------------------------------------------------------------- */

static uint32_t op_of(const uint32_t *w)
{
    return w[0] & 0xFFFFu;
}

static const uint32_t *def(S *s, uint32_t id)
{
    if (id >= s->bound || !s->def[id])
        fail(s);
    return s->def[id];
}

static uint32_t length_of(S *s, uint32_t array)
{
    const uint32_t *n = def(s, def(s, array)[3]);

    if (op_of(n) != OP_CONSTANT || n[3] > 64)
        fail(s);
    return n[3];
}

/* How many parts it has; 0: none. */
static uint32_t parts_of(S *s, uint32_t type)
{
    const uint32_t *t = def(s, type);

    switch (op_of(t)) {
    case OP_TYPE_VECTOR: return t[3];
    case OP_TYPE_ARRAY:  return length_of(s, type);
    case OP_TYPE_STRUCT: return (t[0] >> 16) - 2;
    default:             return 0;
    }
}

static uint32_t part_type(S *s, uint32_t type, uint32_t i)
{
    const uint32_t *t = def(s, type);

    return op_of(t) == OP_TYPE_STRUCT ? t[2 + i] : t[2];
}

static int is_vector(S *s, uint32_t type)
{
    return op_of(def(s, type)) == OP_TYPE_VECTOR;
}

/* ---- writing out ---------------------------------------------------------- */

static uint32_t new_id(S *s, Out *o)
{
    uint32_t i = s->next - s->bound;

    if (i == s->gives_room)
        fail(s);
    s->gives[i] = o;
    return s->next++;
}

static Out *out(S *s, uint32_t op, uint32_t n)
{
    Out *o = (Out *)get(s, sizeof *o + n * sizeof(uint32_t));

    o->n = n;
    o->w[0] = n << 16 | op;
    return o;
}

static void put_in(Block *b, Out *o)
{
    if (b->last)
        b->last->next = o;
    else
        b->first = o;
    b->last = o;
}

static Out *global(S *s, uint32_t op, uint32_t n)
{
    Out *o = out(s, op, n);

    if (s->globals_last)
        s->globals_last->next = o;
    else
        s->globals = o;
    s->globals_last = o;
    return o;
}

/* o, whose result has place 2: at the end of the block, or the same one's id from before.
 * A block sees those of the blocks it can only be reached through (forget()). */
static uint32_t give(S *s, Out *o, uint32_t exact)
{
    uint32_t h = 2166136261u + exact, i;
    Out *k;

    for (i = 0; i < o->n; i++)
        h = (h ^ o->w[i]) * 16777619u;
    h ^= h >> 15;
    for (k = s->heads[h % HEADS]; k; k = k->same)
        if (k->hash == h && k->n == o->n && k->exact == exact && k->w[0] == o->w[0]
            && k->w[1] == o->w[1] && memcmp(k->w + 3, o->w + 3, (o->n - 3) * 4) == 0)
            return k->w[2];
    o->hash = h;
    o->exact = exact;
    o->result = 2;
    o->w[2] = new_id(s, o);
    if (s->logged == sizeof s->log / sizeof *s->log)
        fail(s);
    o->same = s->heads[h % HEADS];
    s->heads[h % HEADS] = o;
    s->log[s->logged++] = o;
    put_in(s->block, o);
    return o->w[2];
}

static void forget(S *s, uint32_t to)
{
    while (s->logged > to) {
        Out *o = s->log[--s->logged];

        s->heads[o->hash % HEADS] = o->same;
    }
}

/* ---- values --------------------------------------------------------------- */

static Value *value(S *s, int kind, uint32_t type, uint32_t bits, uint32_t count)
{
    Value *v = (Value *)get(s, sizeof *v + count * sizeof(Value *));

    v->kind = (uint8_t)kind;
    v->count = (uint8_t)count;
    v->type = type;
    v->bits = bits;
    return v;
}

static const Value *known(S *s, uint32_t type, uint32_t bits)
{
    return value(s, KNOWN, type, bits, 0);
}

static const Value *given(S *s, uint32_t type, uint32_t id)
{
    return value(s, GIVEN, type, id, 0);
}

static int is(const Value *v, uint32_t bits)
{
    return v->kind == KNOWN && v->bits == bits;
}

static int all_known(const Value *v)
{
    uint32_t i;

    if (v->kind != PARTS)
        return v->kind == KNOWN;
    for (i = 0; i < v->count; i++)
        if (!all_known(v->of[i]))
            return 0;
    return 1;
}

static int same(const Value *a, const Value *b)
{
    uint32_t i;

    if (a == b)
        return 1;
    if (a->kind != b->kind || a->type != b->type || a->bits != b->bits || a->count != b->count)
        return 0;
    for (i = 0; i < a->count; i++)
        if (!same(a->of[i], b->of[i]))
            return 0;
    return 1;
}

static const Value *part(S *s, const Value *v, uint32_t i)
{
    uint32_t type;
    Out *o;

    if (v->kind == PARTS) {
        if (i >= v->count)
            fail(s);
        return v->of[i];
    }
    if (i >= parts_of(s, v->type) || v->kind == KNOWN || v->kind == POINTER)
        fail(s);
    type = part_type(s, v->type, i);
    if (v->kind == UNSET)
        return value(s, UNSET, type, 0, 0);
    o = out(s, OP_COMPOSITE_EXTRACT, 5);
    o->w[1] = type;
    o->w[3] = v->bits;
    o->w[4] = i;
    return given(s, type, give(s, o, 0));
}

/* v with its part i another, as a new value. */
static Value *split(S *s, const Value *v)
{
    uint32_t n = parts_of(s, v->type), i;
    Value *to = value(s, PARTS, v->type, 0, n);

    if (!n)
        fail(s);
    for (i = 0; i < n; i++)
        to->of[i] = part(s, v, i);
    return to;
}

/* A constant's id: one of the same type and bits, the source's or added. */
static uint32_t constant_id(S *s, const Value *v)
{
    static const uint32_t none = 0;
    uint32_t of[16], n = 0, i, op;
    const uint32_t *w = &none;
    Out *o;

    if (v->id)
        return v->id;
    if (v->kind == PARTS) {
        op = OP_CONSTANT_COMPOSITE;
        if (v->count > 16)
            fail(s);
        for (i = 0; i < v->count; i++)
            of[n++] = constant_id(s, v->of[i]);
        w = of;
    } else if (v->kind == UNSET) {
        op = OP_UNDEF;
    } else if (op_of(def(s, v->type)) == OP_TYPE_BOOL) {
        op = v->bits ? OP_CONSTANT_TRUE : OP_CONSTANT_FALSE;
    } else {
        op = OP_CONSTANT;
        w = &v->bits;
        n = 1;
    }
    for (o = s->globals; o; o = o->next)
        if (o->w[0] == ((3 + n) << 16 | op) && o->w[1] == v->type && !memcmp(o->w + 3, w, n * 4))
            break;
    if (!o) {
        o = global(s, op, 3 + n);
        o->w[1] = v->type;
        o->w[2] = new_id(s, o);
        o->result = 2;
        memcpy(o->w + 3, w, n * 4);
    }
    ((Value *)v)->id = o->w[2];
    return o->w[2];
}

static uint32_t pointer_type(S *s, uint32_t class_, uint32_t to)
{
    uint32_t i;
    Out *o;

    for (i = 0; i < s->bound; i++)
        if (s->def[i] && op_of(s->def[i]) == OP_TYPE_POINTER && s->def[i][2] == class_
            && s->def[i][3] == to)
            return i;
    for (o = s->globals; o; o = o->next)
        if ((o->w[0] & 0xFFFF) == OP_TYPE_POINTER && o->w[2] == class_ && o->w[3] == to)
            return o->w[1];
    o = global(s, OP_TYPE_POINTER, 4);
    o->w[1] = new_id(s, o);
    o->result = 1;
    o->w[2] = class_;
    o->w[3] = to;
    return o->w[1];
}

static uint32_t class_of(S *s, uint32_t variable)
{
    return def(s, variable)[3];
}

static uint32_t id_of(S *s, const Value *v)
{
    uint32_t i, whole = 0, from = 0;
    const Out *of[4];
    Out *o;

    if (v->kind == GIVEN)
        return v->bits;
    if (v->kind == UNSET || all_known(v))
        return constant_id(s, v);
    if (v->kind == POINTER) {
        if (s->place[v->bits] && def(s, v->bits)[3] != CLASS_OUTPUT)
            fail(s);                    /* there will be no such variable */
        if (!v->count)
            return v->bits;
        o = out(s, OP_ACCESS_CHAIN, 4 + v->count);
        o->w[1] = pointer_type(s, class_of(s, v->bits), v->type);
        o->w[3] = v->bits;
        for (i = 0; i < v->count; i++)
            o->w[4 + i] = id_of(s, v->of[i]);
        return give(s, o, 0);
    }
    if (is_vector(s, v->type)) {        /* taken from a vector: that, or its parts in an order */
        for (i = 0; i < v->count && v->of[i]->kind == GIVEN; i++) {
            of[i] = s->gives[v->of[i]->bits - s->bound];
            if (!of[i] || (of[i]->w[0] & 0xFFFF) != OP_COMPOSITE_EXTRACT || of[i]->n != 5
                || (i && of[i]->w[3] != from))
                break;
            from = of[i]->w[3];
            whole += of[i]->w[4] == i;
        }
        if (i == v->count) {
            const Out *vector = from >= s->bound ? s->gives[from - s->bound] : NULL;

            if (whole == i && vector && vector->w[1] == v->type)
                return from;
            o = out(s, OP_VECTOR_SHUFFLE, 5 + i);
            o->w[1] = v->type;
            o->w[3] = o->w[4] = from;
            for (i = 0; i < v->count; i++)
                o->w[5 + i] = of[i]->w[4];
            return give(s, o, 0);
        }
    }
    o = out(s, OP_COMPOSITE_CONSTRUCT, 3 + v->count);
    o->w[1] = v->type;
    for (i = 0; i < v->count; i++)
        o->w[3 + i] = id_of(s, v->of[i]);
    return give(s, o, 0);
}

/* The same parts as another type that is laid out in the same way. */
static const Value *as_type(S *s, const Value *v, uint32_t type)
{
    Value *to;
    uint32_t i;

    if (v->type == type)
        return v;
    if (v->kind == UNSET)
        return value(s, UNSET, type, 0, 0);
    to = value(s, PARTS, type, 0, parts_of(s, type));
    if (v->kind != PARTS || v->count != to->count)
        fail(s);
    for (i = 0; i < v->count; i++)
        to->of[i] = as_type(s, v->of[i], part_type(s, type, i));
    return to;
}

static const Value *of_id(S *s, uint32_t id)
{
    const uint32_t *w;
    Value *v;
    uint32_t i, n;

    if (id >= s->bound)
        fail(s);
    if (s->is[id])
        return s->is[id];
    w = def(s, id);
    switch (op_of(w)) {                 /* else one that main() gave */
    case OP_CONSTANT_TRUE:  return s->is[id] = known(s, w[1], 1);
    case OP_CONSTANT_FALSE: return s->is[id] = known(s, w[1], 0);
    case OP_CONSTANT:
        if (w[0] >> 16 != 4)
            fail(s);
        return s->is[id] = known(s, w[1], w[3]);
    case OP_UNDEF: return s->is[id] = value(s, UNSET, w[1], 0, 0);
    case OP_CONSTANT_COMPOSITE:
        n = (w[0] >> 16) - 3;
        v = value(s, PARTS, w[1], 0, n);
        for (i = 0; i < n; i++)
            v->of[i] = of_id(s, w[3 + i]);
        return s->is[id] = v;
    case OP_VARIABLE:
        return s->is[id] = value(s, POINTER, def(s, w[1])[3], id, 0);
    default:
        fail(s);
        return NULL;
    }
}

/* ---- working one out ------------------------------------------------------ */

static float f(uint32_t bits)
{
    float v;

    memcpy(&v, &bits, 4);
    return v;
}

static uint32_t b(float v)
{
    uint32_t bits;

    memcpy(&bits, &v, 4);
    return bits;
}

/* One operation on numbers that are known; 0: not one that is done here. */
static int work_out(uint32_t op, const uint32_t *a, uint32_t *to)
{
    int32_t x = (int32_t)a[0], y = (int32_t)a[1];

    switch (op) {
    case OP_F_TO_U:
        if (!(f(a[0]) >= 0 && f(a[0]) < 4294967296.0f))
            return 0;
        *to = (uint32_t)f(a[0]);
        return 1;
    case OP_F_TO_S:
        if (!(f(a[0]) >= -2147483648.0f && f(a[0]) < 2147483648.0f))
            return 0;
        *to = (uint32_t)(int32_t)f(a[0]);
        return 1;
    case OP_S_TO_F:   *to = b((float)x); return 1;
    case OP_U_TO_F:   *to = b((float)a[0]); return 1;
    case OP_BITCAST:  *to = a[0]; return 1;
    case OP_S_NEGATE: *to = 0u - a[0]; return 1;
    case OP_F_NEGATE: *to = a[0] ^ 0x80000000u; return 1;
    case OP_I_ADD:    *to = a[0] + a[1]; return 1;
    case OP_I_SUB:    *to = a[0] - a[1]; return 1;
    case OP_I_MUL:    *to = a[0] * a[1]; return 1;
    case OP_F_ADD:    *to = b(f(a[0]) + f(a[1])); return 1;
    case OP_F_SUB:    *to = b(f(a[0]) - f(a[1])); return 1;
    case OP_F_MUL:    *to = b(f(a[0]) * f(a[1])); return 1;
    case OP_F_DIV:
        if (f(a[1]) == 0)
            return 0;
        *to = b(f(a[0]) / f(a[1]));
        return 1;
    case OP_U_DIV: case OP_U_MOD:
        if (!a[1])
            return 0;
        *to = op == OP_U_DIV ? a[0] / a[1] : a[0] % a[1];
        return 1;
    case OP_LOGICAL_EQUAL: case OP_I_EQUAL: *to = a[0] == a[1]; return 1;
    case OP_LOGICAL_NOT_EQUAL: case OP_I_NOT_EQUAL: *to = a[0] != a[1]; return 1;
    case OP_LOGICAL_OR: case OP_OR:   *to = a[0] | a[1]; return 1;
    case OP_LOGICAL_AND: case OP_AND: *to = a[0] & a[1]; return 1;
    case OP_XOR:         *to = a[0] ^ a[1]; return 1;
    case OP_LOGICAL_NOT: *to = !a[0]; return 1;
    case OP_NOT:         *to = ~a[0]; return 1;
    case OP_U_GREATER:       *to = a[0] > a[1]; return 1;
    case OP_U_GREATER_EQUAL: *to = a[0] >= a[1]; return 1;
    case OP_U_LESS:          *to = a[0] < a[1]; return 1;
    case OP_U_LESS_EQUAL:    *to = a[0] <= a[1]; return 1;
    case OP_S_GREATER:       *to = x > y; return 1;
    case OP_S_GREATER_EQUAL: *to = x >= y; return 1;
    case OP_S_LESS:          *to = x < y; return 1;
    case OP_S_LESS_EQUAL:    *to = x <= y; return 1;
    case OP_F_EQUAL:           *to = f(a[0]) == f(a[1]); return 1;
    case OP_F_UNORD_NOT_EQUAL: *to = f(a[0]) != f(a[1]); return 1;
    case OP_F_LESS:            *to = f(a[0]) < f(a[1]); return 1;
    case OP_F_GREATER:         *to = f(a[0]) > f(a[1]); return 1;
    case OP_F_LESS_EQUAL:      *to = f(a[0]) <= f(a[1]); return 1;
    case OP_F_GREATER_EQUAL:   *to = f(a[0]) >= f(a[1]); return 1;
    case OP_SHIFT_RIGHT: case OP_SHIFT_RIGHT_SIGNED: case OP_SHIFT_LEFT:
        if (a[1] > 31)
            return 0;
        *to = op == OP_SHIFT_RIGHT ? a[0] >> a[1] : op == OP_SHIFT_LEFT ? a[0] << a[1]
            : (uint32_t)(x >> a[1]);
        return 1;
    default:
        return 0;
    }
}

/* The same of GLSL.std.450. */
static int work_out_glsl(uint32_t inst, const uint32_t *a, uint32_t *to)
{
    enum { F_ABS = 4, FLOOR = 8, FRACT = 10, F_MIN = 37, U_MIN = 38, F_MAX = 40, U_MAX = 41,
           F_CLAMP = 43 };

    switch (inst) {
    case F_ABS: *to = a[0] & 0x7FFFFFFFu; return 1;
    case FLOOR: *to = b(floorf(f(a[0]))); return 1;
    case FRACT: *to = b(f(a[0]) - floorf(f(a[0]))); return 1;
    case F_MIN: *to = f(a[1]) < f(a[0]) ? a[1] : a[0]; return 1;
    case F_MAX: *to = f(a[0]) < f(a[1]) ? a[1] : a[0]; return 1;
    case U_MIN: *to = a[0] < a[1] ? a[0] : a[1]; return 1;
    case U_MAX: *to = a[0] > a[1] ? a[0] : a[1]; return 1;
    case F_CLAMP:
        *to = f(a[0]) < f(a[1]) ? a[1] : a[0];
        *to = f(a[2]) < f(*to) ? a[2] : *to;
        return 1;
    default: return 0;
    }
}

/* What one known operand decides alone. */
static const Value *decided(S *s, uint32_t op, uint32_t type, const Value *const *a, uint32_t n)
{
    if (n != 2)
        return NULL;
    switch (op) {
    case OP_AND: case OP_I_MUL: case OP_LOGICAL_AND:
        if (is(a[0], 0) || is(a[1], 0))
            return known(s, type, 0);
        if (op != OP_AND)
            return is(a[0], 1) ? a[1] : is(a[1], 1) ? a[0] : NULL;
        return NULL;
    case OP_LOGICAL_OR:
        if (is(a[0], 1) || is(a[1], 1))
            return known(s, type, 1);
        return is(a[0], 0) ? a[1] : is(a[1], 0) ? a[0] : NULL;
    case OP_OR: case OP_XOR: case OP_I_ADD:
        return is(a[0], 0) ? a[1] : is(a[1], 0) ? a[0] : NULL;
    case OP_SHIFT_LEFT: case OP_SHIFT_RIGHT: case OP_I_SUB:
        return is(a[1], 0) ? a[0] : NULL;
    default:
        return NULL;
    }
}

/* `inst`: GLSL.std.450's, with op OP_EXT_INST. Part by part where all are known. */
static const Value *compute(S *s, uint32_t op, uint32_t inst, uint32_t type,
                            const Value *const *a, uint32_t n, uint32_t exact)
{
    uint32_t parts = parts_of(s, type), i, j, bits[3], r;
    const Value *v;
    Out *o;

    if (op == OP_SELECT && a[0]->kind == KNOWN)
        return a[a[0]->bits ? 1 : 2];
    if (op == OP_SELECT && all_known(a[0]) && a[0]->kind == PARTS) {
        Value *to = value(s, PARTS, type, 0, parts);

        for (i = 0; i < parts; i++)
            to->of[i] = part(s, a[a[0]->of[i]->bits ? 1 : 2], i);
        return to;
    }
    if (n <= 3 && op != OP_DOT) {
        for (j = 0; j < n && all_known(a[j]); j++)
            ;
        if (j == n) {
            Value *to = value(s, PARTS, type, 0, parts);

            for (i = 0; i < (parts ? parts : 1); i++) {
                memset(bits, 0, sizeof bits);
                for (j = 0; j < n; j++) {
                    v = a[j]->kind == PARTS ? part(s, a[j], i) : a[j];
                    if (v->kind != KNOWN)
                        break;
                    bits[j] = v->bits;
                }
                if (j < n || !(op == OP_EXT_INST ? work_out_glsl(inst, bits, &r)
                               : work_out(op == OP_VECTOR_TIMES_SCALAR ? OP_F_MUL : op, bits, &r)))
                    break;
                v = known(s, parts ? part_type(s, type, i) : type, r);
                if (!parts)
                    return v;
                to->of[i] = v;
            }
            if (i == parts && parts)
                return to;
        }
    }
    if (op != OP_EXT_INST && (v = decided(s, op, type, a, n)) != NULL && v->type == type)
        return v;
    r = op == OP_EXT_INST ? 5 : 3;
    o = out(s, op, r + n);
    o->w[1] = type;
    if (op == OP_EXT_INST) {
        o->w[3] = s->glsl;
        o->w[4] = inst;
    }
    for (i = 0; i < n; i++)
        o->w[r + i] = id_of(s, a[i]);
    return given(s, type, give(s, o, exact));
}

/* ---- memory --------------------------------------------------------------- */

/* For the steps to a part. */
static uint32_t integer_type(S *s)
{
    uint32_t id;

    for (id = 0; id < s->bound; id++)
        if (s->def[id] && op_of(s->def[id]) == OP_TYPE_INT && s->def[id][2] == 32
            && s->def[id][3] == 1)
            return id;
    fail(s);
    return 0;
}

static const Value *load(S *s, const Value *p, uint32_t type)
{
    const uint32_t *t = def(s, type);
    uint32_t i, n;
    Out *o;

    if (p->kind != POINTER)
        fail(s);
    if (s->place[p->bits]) {
        const Value *v = s->held[s->place[p->bits]];

        for (i = 0; i < p->count; i++) {
            if (p->of[i]->kind != KNOWN)
                fail(s);
            v = part(s, v, p->of[i]->bits);
        }
        return v;
    }
    if (op_of(t) == OP_TYPE_STRUCT || op_of(t) == OP_TYPE_ARRAY) {
        Value *v = value(s, PARTS, type, 0, n = parts_of(s, type));
        uint32_t whole = integer_type(s);

        for (i = 0; i < n; i++) {
            Value *q = value(s, POINTER, part_type(s, type, i), p->bits, p->count + 1u);

            memcpy((void *)q->of, p->of, p->count * sizeof *p->of);
            q->of[p->count] = known(s, whole, i);
            v->of[i] = load(s, q, q->type);
        }
        return v;
    }
    o = out(s, OP_LOAD, 4);
    o->w[1] = type;
    o->w[3] = id_of(s, p);
    return given(s, type, give(s, o, 0));
}

static const Value *with(S *s, const Value *v, const Value *p, uint32_t step, const Value *to)
{
    Value *n;
    uint32_t i;

    if (step == p->count)
        return to;
    if (p->of[step]->kind != KNOWN)
        fail(s);
    i = p->of[step]->bits;
    n = split(s, v);
    if (i >= n->count)
        fail(s);
    n->of[i] = with(s, n->of[i], p, step + 1, to);
    return n;
}

static void store(S *s, const Value *p, const Value *v)
{
    uint32_t at = p->kind == POINTER ? s->place[p->bits] : 0;

    if (!at)
        fail(s);
    s->held[at] = with(s, s->held[at], p, 0, v);
}

/* ---- running -------------------------------------------------------------- */

typedef struct {
    int returned;               /* else it came to where it was to stop, */
    uint32_t from;              /* from this block of the source */
    const Value *v;
} Way;

static Way run(S *s, const uint32_t *w, uint32_t came_from, uint32_t stop, const Value **phis);

static Block *new_block(S *s, uint32_t label)
{
    Block *k = (Block *)get(s, sizeof *k);

    k->label = label;
    if (s->block)
        s->block->next = k;
    else
        s->blocks = k;
    return s->block = k;
}

/* x at the end of block xs, y at the end of ys, where both go on to `to`. */
static const Value *either(S *s, const Value *x, Block *xs, const Value *y, Block *ys, Block *to)
{
    Block *at = s->block;
    Out *o;

    if (!x || !y)                       /* of a call only one of them made */
        return NULL;
    if (same(x, y) || (y->kind == UNSET && x->kind == KNOWN))
        return x;
    if (x->kind == UNSET && y->kind == KNOWN)
        return y;
    if (x->kind == POINTER || y->kind == POINTER || x->type != y->type)
        fail(s);
    if (parts_of(s, x->type) && (!is_vector(s, x->type) || (x->kind == PARTS && y->kind == PARTS))) {
        uint32_t i, n = parts_of(s, x->type);
        Value *v = value(s, PARTS, x->type, 0, n);

        for (i = 0; i < n; i++)
            v->of[i] = either(s, part(s, x, i), xs, part(s, y, i), ys, to);
        return v;
    }
    o = out(s, OP_PHI, 7);
    o->w[1] = x->type;
    s->block = xs;
    o->w[3] = id_of(s, x);
    o->w[4] = xs->label;
    s->block = ys;
    o->w[5] = id_of(s, y);
    o->w[6] = ys->label;
    s->block = at;
    o->result = 2;
    o->w[2] = new_id(s, o);
    put_in(to, o);
    return given(s, x->type, o->w[2]);
}

static const uint32_t *end_of_block(const uint32_t *w)
{
    for (;; w += w[0] >> 16) {
        uint32_t op = op_of(w);

        if (op >= OP_BRANCH && op <= OP_UNREACHABLE)
            return w;
    }
}

/* Whether the function can end before `stop` from a block. */
static int ends(S *s, uint32_t label, uint32_t stop, uint8_t *seen)
{
    const uint32_t *w;
    uint32_t i;

    if (label == stop || seen[label])
        return 0;
    seen[label] = 1;
    w = end_of_block(def(s, label));
    switch (op_of(w)) {
    case OP_BRANCH:             return ends(s, w[1], stop, seen);
    case OP_BRANCH_CONDITIONAL: return ends(s, w[2], stop, seen) || ends(s, w[3], stop, seen);
    case OP_SWITCH:
        if (ends(s, w[2], stop, seen))
            return 1;
        for (i = 4; i < w[0] >> 16; i += 2)
            if (ends(s, w[i], stop, seen))
                return 1;
        return 0;
    default: return op_of(w) != OP_UNREACHABLE;
    }
}

static uint32_t phis_at(S *s, uint32_t label, uint32_t from, const Value **v)
{
    const uint32_t *w = def(s, label);
    uint32_t n = 0, i;

    for (w += w[0] >> 16; op_of(w) == OP_PHI; w += w[0] >> 16) {
        for (i = 3; i < w[0] >> 16 && w[i + 1] != from; i += 2)
            ;
        if (i >= w[0] >> 16 || n == 8)
            fail(s);
        v[n++] = of_id(s, w[i]);
    }
    return n;
}

/* Both ways of a condition not known. They meet at the source's merge block or, where one
 * of them may end the function, each goes on to its end. */
static Way both(S *s, uint32_t condition, const uint32_t *branch, uint32_t from, uint32_t merge,
                uint32_t stop, const Value **phis, uint32_t *n_phis)
{
    size_t bytes = (s->variables + 1) * sizeof *s->held;
    const Value **before = (const Value **)get(s, bytes), **x_held = (const Value **)get(s, bytes);
    const Value *x_phis[8], *y_phis[8];
    uint8_t *seen = (uint8_t *)get(s, s->bound);
    Block *head = s->block, *xs, *ys, *to;
    uint32_t meet = merge, logged = s->logged, i;
    Way x, y;

    if (!merge || ++s->deep > DEEPEST)
        fail(s);
    if (ends(s, branch[2], merge, seen) || ends(s, branch[3], merge, seen)) {
        if (stop)
            fail(s);
        meet = 0;
    }
    memcpy((void *)before, s->held, bytes);
    head->condition = condition;
    head->to = new_id(s, NULL);
    head->other = new_id(s, NULL);
    head->merge = new_id(s, NULL);
    new_block(s, head->to);
    x = run(s, def(s, branch[2]), from, meet, NULL);
    if (!x.returned)
        *n_phis = phis_at(s, meet, x.from, x_phis);
    xs = s->block;
    forget(s, logged);
    memcpy((void *)x_held, s->held, bytes);
    memcpy((void *)s->held, before, bytes);
    new_block(s, head->other);
    y = run(s, def(s, branch[3]), from, meet, NULL);
    if (!y.returned)
        phis_at(s, meet, y.from, y_phis);
    ys = s->block;
    forget(s, logged);
    if (x.returned != y.returned)
        fail(s);
    to = new_block(s, head->merge);
    xs->to = ys->to = to->label;
    for (i = 1; i <= s->variables; i++)
        s->held[i] = either(s, x_held[i], xs, s->held[i], ys, to);
    for (i = 0; !x.returned && i < *n_phis; i++)
        phis[i] = either(s, x_phis[i], xs, y_phis[i], ys, to);
    if (x.returned && x.v)
        x.v = either(s, x.v, xs, y.v, ys, to);
    forget(s, logged);
    s->deep--;
    return x;
}

static const Value *call(S *s, const uint32_t *w)
{
    const uint32_t *in = def(s, w[3]);
    uint32_t i = 4;
    Way way;

    for (in += in[0] >> 16; op_of(in) == OP_FUNCTION_PARAMETER; in += in[0] >> 16) {
        if (i >= w[0] >> 16)
            fail(s);
        s->is[in[2]] = of_id(s, w[i++]);
    }
    if (op_of(in) != OP_LABEL || ++s->deep > DEEPEST)
        fail(s);
    way = run(s, in, 0, 0, NULL);
    s->deep--;
    return way.v;
}

static const Value *shuffled(S *s, const uint32_t *w)
{
    const Value *x = of_id(s, w[3]), *y = of_id(s, w[4]);
    uint32_t n = (w[0] >> 16) - 5, first = parts_of(s, x->type), i;
    Value *v = value(s, PARTS, w[1], 0, n);

    for (i = 0; i < n; i++)
        v->of[i] = w[5 + i] == NONE ? value(s, UNSET, part_type(s, w[1], i), 0, 0)
                 : w[5 + i] < first ? part(s, x, w[5 + i]) : part(s, y, w[5 + i] - first);
    return v;
}

static const Value *constructed(S *s, const uint32_t *w)
{
    uint32_t n = parts_of(s, w[1]), i, j, at = 0;
    Value *v = value(s, PARTS, w[1], 0, n);

    for (i = 3; i < w[0] >> 16; i++) {
        const Value *x = of_id(s, w[i]);
        uint32_t of = is_vector(s, w[1]) && is_vector(s, x->type) ? parts_of(s, x->type) : 0;

        if (at + (of ? of : 1) > n)
            fail(s);
        if (!of)
            v->of[at++] = x;
        for (j = 0; j < of; j++)
            v->of[at++] = part(s, x, j);
    }
    if (at != n)
        fail(s);
    return v;
}

/* An instruction of an image: ids, and at `literal` a word that is none. */
static const Value *of_image(S *s, const uint32_t *w, uint32_t literal)
{
    uint32_t n = w[0] >> 16, i;
    Out *o = out(s, op_of(w), n);

    o->w[1] = w[1];
    for (i = 3; i < n; i++)
        o->w[i] = i == literal ? w[i] : id_of(s, of_id(s, w[i]));
    if (op_of(w) != OP_SAMPLED_IMAGE)
        return given(s, w[1], give(s, o, 0));
    o->result = 2;                      /* used in its own block only */
    o->w[2] = new_id(s, o);
    put_in(s->block, o);
    return given(s, w[1], o->w[2]);
}

/* An instruction of a set other than GLSL.std.450, as it is. */
static const Value *other_set(S *s, const uint32_t *w)
{
    uint32_t n = w[0] >> 16, i;
    Out *o = out(s, OP_EXT_INST, n);

    o->w[1] = w[1];
    o->w[3] = w[3];
    o->w[4] = w[4];
    for (i = 5; i < n; i++)
        o->w[i] = id_of(s, of_id(s, w[i]));
    return given(s, w[1], give(s, o, 0));
}

static const Value *one(S *s, const uint32_t *w)
{
    uint32_t op = op_of(w), n = w[0] >> 16, i, first = op == OP_EXT_INST ? 5 : 3;
    const Value *a[8], *v;
    Value *p;

    switch (op) {
    case OP_FUNCTION_CALL: return call(s, w);
    case OP_LOAD:          return load(s, of_id(s, w[3]), w[1]);
    case OP_UNDEF:         return value(s, UNSET, w[1], 0, 0);
    case OP_COPY_LOGICAL:  return as_type(s, of_id(s, w[3]), w[1]);
    case OP_VECTOR_SHUFFLE: return shuffled(s, w);
    case OP_COMPOSITE_CONSTRUCT: return constructed(s, w);
    case OP_COMPOSITE_EXTRACT:
        for (v = of_id(s, w[3]), i = 4; i < n; i++)
            v = part(s, v, w[i]);
        return v;
    case OP_ACCESS_CHAIN:
        v = of_id(s, w[3]);
        if (v->kind != POINTER || v->count + n - 4 > 16)
            fail(s);
        p = value(s, POINTER, def(s, w[1])[3], v->bits, v->count + n - 4);
        memcpy((void *)p->of, v->of, v->count * sizeof *v->of);
        for (i = 4; i < n; i++)
            p->of[v->count + i - 4] = of_id(s, w[i]);
        return p;
    case OP_SAMPLED_IMAGE: case OP_IMAGE: case OP_QUERY_SIZE_LOD: case OP_QUERY_SIZE:
        return of_image(s, w, 0);
    case OP_SAMPLE_IMPLICIT: case OP_SAMPLE_EXPLICIT: case OP_FETCH: return of_image(s, w, 5);
    case OP_GATHER: return of_image(s, w, 6);
    case OP_EXT_INST:
        if (w[3] != s->glsl)            /* AMD's, of an input's corner: no more known here */
            return other_set(s, w);
        break;
    default:
        break;
    }
    if (!(op == OP_EXT_INST || (op >= OP_F_TO_U && op <= OP_DOT && op != 116 && op != 117)
          || (op >= 154 && op <= OP_BIT_FIELD_U) || (op >= OP_DPDX && op <= OP_FWIDTH_COARSE))
        || n - first > 8)
        fail(s);
    for (i = first; i < n; i++)
        a[i - first] = of_id(s, w[i]);
    return compute(s, op, op == OP_EXT_INST ? w[4] : 0, w[1], a, n - first, s->exact[w[2]]);
}

/* From the block at w, come to from another, to a return or to the block `stop`. `phis`:
 * what w's are; else they are looked up by `came_from`. */
static Way run(S *s, const uint32_t *w, uint32_t came_from, uint32_t stop, const Value **phis)
{
    const Value *meet[8];
    uint32_t merge = 0, label = w[1], to = 0, i, n;
    Way way;

    memset(&way, 0, sizeof way);
    for (;;) {
        if (op_of(w) == OP_LABEL) {
            label = w[1];
            if (label == stop) {
                way.from = came_from;
                return way;
            }
            if (!phis) {
                phis_at(s, label, came_from, meet);
                phis = meet;
            }
            merge = 0;
            for (n = 0, w += w[0] >> 16; op_of(w) == OP_PHI; w += w[0] >> 16)
                s->is[w[2]] = phis[n++];
            phis = NULL;
        }
        if (!s->budget--)
            fail(s);
        switch (op_of(w)) {
        case OP_LINE: case 317: case OP_LOOP_MERGE:
            break;
        case OP_SELECTION_MERGE:
            merge = w[1];
            break;
        case OP_VARIABLE:
            s->held[s->place[w[2]]] = w[0] >> 16 > 4 ? of_id(s, w[4])
                                    : value(s, UNSET, def(s, w[1])[3], 0, 0);
            s->is[w[2]] = value(s, POINTER, def(s, w[1])[3], w[2], 0);
            break;
        case OP_STORE:
            store(s, of_id(s, w[1]), of_id(s, w[2]));
            break;
        case OP_DEMOTE:
            put_in(s->block, out(s, OP_DEMOTE, 1));
            break;
        case OP_BRANCH:
            to = w[1];
            break;
        case OP_BRANCH_CONDITIONAL: {
            const Value *c = of_id(s, w[1]);
            uint32_t met = 0;

            if (c->kind == KNOWN) {
                to = w[c->bits ? 2 : 3];
                break;
            }
            way = both(s, id_of(s, c), w, label, merge, stop, meet, &met);
            if (way.returned)
                return way;
            phis = meet;
            to = merge;
            break;
        }
        case OP_SWITCH: {
            const Value *c = of_id(s, w[1]);

            if (c->kind != KNOWN)
                fail(s);
            to = w[2];
            for (i = 3; i < w[0] >> 16; i += 2)
                if (w[i] == c->bits)
                    to = w[i + 1];
            break;
        }
        case OP_RETURN: case OP_RETURN_VALUE:
            way.returned = 1;
            way.v = op_of(w) == OP_RETURN ? NULL : of_id(s, w[1]);
            return way;
        case OP_FUNCTION_CALL:
            s->is[w[2]] = call(s, w);
            break;
        default:
            s->is[w[2]] = one(s, w);
            break;
        }
        if (to) {
            w = def(s, to);
            came_from = label;
            to = 0;
        } else {
            w += w[0] >> 16;
        }
    }
}

/* ---- the whole ------------------------------------------------------------ */

/* The source's words up to its first function, its constants as they are to be. */
static void read_source(S *s, uint32_t *w, const uint32_t *constants, uint32_t count)
{
    size_t at, k;
    uint32_t op, n, i, in_function = 0;

    for (at = 5; at < s->n; at += n) {      /* what each id is */
        uint32_t *d = w + at, id = 0;

        op = op_of(d);
        n = d[0] >> 16;
        if (!n || at + n > s->n)
            fail(s);
        if (op == OP_ENTRY_POINT)
            s->main = d[2];
        else if (op == OP_DECORATE && d[2] == DECORATION_NO_CONTRACTION && d[1] < s->bound)
            s->exact[d[1]] = 1;
        else if (op == OP_EXT_INST_IMPORT) {
            id = d[1];
            if (!strcmp((const char *)&d[2], "GLSL.std.450"))
                s->glsl = id;
        }
        else if (op >= OP_TYPE_VOID && op <= OP_TYPE_FUNCTION)
            id = d[1];
        else if (op == OP_LABEL)
            id = d[1];
        else if (op >= OP_CONSTANT_TRUE && op <= OP_VARIABLE && op != OP_FUNCTION_END)
            id = d[2];
        else if (op == OP_UNDEF)
            id = d[2];
        if (op == OP_VARIABLE) {
            uint32_t class_ = d[3];

            if (class_ == CLASS_FUNCTION || class_ == CLASS_PRIVATE || class_ == CLASS_OUTPUT)
                s->place[id] = ++s->variables;
        }
        if (id >= s->bound)
            fail(s);
        s->def[id] = d;
        in_function |= op == OP_FUNCTION;
        if (!in_function && op >= OP_CONSTANT_NULL && op <= OP_SPEC_OP
            && op != OP_SPEC_TRUE && op != OP_SPEC_FALSE && op != OP_SPEC && op != OP_SPEC_OP)
            fail(s);
    }
    s->def[0] = NULL;
    for (at = 5; at < s->n && op_of(w + at) != OP_FUNCTION; at += w[at] >> 16) {
        uint32_t *d = w + at, *c;

        if (op_of(d) != OP_DECORATE || d[2] != DECORATION_SPEC_ID || d[3] >= count)
            continue;
        c = (uint32_t *)def(s, d[1]);
        if (op_of(c) == OP_SPEC)
            c[3] = constants[d[3]];
        else
            c[0] = 3u << 16 | (constants[d[3]] ? OP_CONSTANT_TRUE : OP_CONSTANT_FALSE);
    }
    for (at = 5; at < s->n && op_of(w + at) != OP_FUNCTION; at += w[at] >> 16) {
        uint32_t *d = w + at;

        op = op_of(d);
        if (op == OP_SPEC_TRUE || op == OP_SPEC_FALSE)
            d[0] = 3u << 16 | (op - OP_SPEC_TRUE + OP_CONSTANT_TRUE);
        else if (op == OP_SPEC)
            d[0] = (d[0] & 0xFFFF0000u) | OP_CONSTANT;
        else if (op == OP_SPEC_OP) {        /* worked out when it is used */
            uint32_t of[3] = { 0, 0, 0 }, r;

            n = (d[0] >> 16) - 4;
            for (i = 0; i < n && i < 3; i++) {
                const Value *v = of_id(s, d[4 + i]);

                if (v->kind != KNOWN)
                    fail(s);
                of[i] = v->bits;
            }
            if (n > 3)
                fail(s);
            if (d[3] == OP_SELECT)
                r = of[of[0] ? 1 : 2];
            else if (!work_out(d[3], of, &r))
                fail(s);
            s->is[d[2]] = known(s, d[1], r);
        }
        if (op != OP_VARIABLE)
            continue;
        k = s->place[d[2]];
        if (k)
            s->held[k] = d[0] >> 16 > 4 ? of_id(s, d[4])
                       : value(s, UNSET, def(s, d[1])[3], 0, 0);
    }
}

static void mark(uint8_t *live, const uint32_t *w, uint32_t from, uint32_t n)
{
    while (from < n)
        live[w[from++]] = 1;
}

/* The operands of o that are ids. */
static void mark_out(uint8_t *live, const Out *o)
{
    uint32_t op = o->w[0] & 0xFFFF, i;

    if (op == OP_DEMOTE)
        return;
    if (op == OP_TYPE_POINTER) {
        live[o->w[3]] = 1;
        return;
    }
    if (op != OP_STORE)
        live[o->w[1]] = 1;
    if (op == OP_CONSTANT)
        return;
    if (op == OP_COMPOSITE_EXTRACT)
        live[o->w[3]] = 1;
    else if (op == OP_VECTOR_SHUFFLE)
        mark(live, o->w, 3, 5);
    else if (op == OP_PHI)
        for (i = 3; i < o->n; i += 2)
            live[o->w[i]] = 1;
    else if (op == OP_STORE)
        mark(live, o->w, 1, o->n);
    else
        for (i = 3; i < o->n; i++)
            if (!(op == OP_EXT_INST && i == 4) && !(op == OP_GATHER && i == 6)
                && !((op == OP_SAMPLE_IMPLICIT || op == OP_SAMPLE_EXPLICIT || op == OP_FETCH)
                     && i == 5))
                live[o->w[i]] = 1;
}

/* From the last instruction to the first, as nothing goes back: those whose result is
 * used, or that do something. A choice with nothing left in either way goes. */
static void find_live(S *s, uint8_t *live)
{
    Block **all, *k;
    uint32_t n = 0, i, j;

    for (k = s->blocks; k; k = k->next)
        n++;
    all = (Block **)get(s, n * sizeof *all);
    for (n = 0, k = s->blocks; k; k = k->next)
        all[n++] = k;
    for (i = n; i-- > 0;) {
        Out *o, *before = NULL;

        k = all[i];
        if (k->condition) {
            int left = 0;

            for (j = i + 1; all[j]->label != k->merge; j++)
                left |= !all[j]->gone;
            for (o = all[j]->first; o; o = o->next)
                left |= o->live && (o->w[0] & 0xFFFF) == OP_PHI;
            if (left) {
                live[k->condition] = 1;
            } else {
                for (j = i + 1; all[j]->label != k->merge; j++)
                    all[j]->gone = 2;
                k->condition = 0;
                k->to = k->merge;
            }
        }
        for (o = k->first; o; o = o->next) {
            o->before = before;
            before = o;
        }
        k->gone = !k->condition;
        for (o = k->last; o; o = o->before) {
            if (o->result && !live[o->w[o->result]])
                continue;
            o->live = 1;
            k->gone = 0;
            mark_out(live, o);
        }
    }
}

typedef struct { uint32_t *w; size_t n, room; } Words;

static void put(S *s, Words *o, const uint32_t *w, size_t n)
{
    if (o->n + n > o->room) {
        size_t room = 2 * o->room + n + 4096;
        uint32_t *more = (uint32_t *)get(s, room * sizeof *more);

        if (o->n)
            memcpy(more, o->w, o->n * sizeof *more);
        o->w = more;
        o->room = room;
    }
    memcpy(o->w + o->n, w, n * sizeof *w);
    o->n += n;
}

static void put3(S *s, Words *o, uint32_t n, uint32_t x, uint32_t y, uint32_t z, uint32_t v)
{
    uint32_t w[4];

    w[0] = n << 16 | x;
    w[1] = y;
    w[2] = z;
    w[3] = v;
    put(s, o, w, n);
}

/* Which of the source's types, constants and variables are used, and of those added. */
static void find_live_globals(S *s, uint8_t *live, const uint32_t *main)
{
    const uint32_t *w, *end;
    size_t n = 0, at;
    const uint32_t **all;
    uint32_t i;
    Out *o;

    live[s->main] = live[main[1]] = live[main[4]] = 1;
    for (o = s->globals; o; o = o->next) {  /* one may use those before it */
        o->live = 1;
        mark_out(live, o);
    }
    for (at = 5; op_of(s->w + at) != OP_FUNCTION; at += s->w[at] >> 16)
        n++;
    all = (const uint32_t **)get(s, n * sizeof *all);
    for (n = 0, at = 5; op_of(s->w + at) != OP_FUNCTION; at += s->w[at] >> 16)
        all[n++] = s->w + at;
    while (n-- > 0) {
        uint32_t op = op_of(all[n]);

        w = all[n];
        end = w + (w[0] >> 16);
        if (op >= OP_TYPE_VOID && op <= OP_TYPE_FUNCTION) {
            if (!live[w[1]])
                continue;
            if (op == OP_TYPE_VECTOR || op == 25 || op == 27 || op == 29)
                live[w[2]] = 1;             /* and images, sampled ones, runtime arrays */
            else if (op == OP_TYPE_POINTER)
                live[w[3]] = 1;
            else if (op == OP_TYPE_ARRAY || op == OP_TYPE_STRUCT || op == OP_TYPE_FUNCTION)
                for (i = 2; w + i < end; i++)
                    live[w[i]] = 1;
        } else if (op >= OP_CONSTANT_TRUE && op <= OP_VARIABLE && live[w[2]]) {
            live[w[1]] = 1;
            if (op == OP_CONSTANT_COMPOSITE)
                for (i = 3; w + i < end; i++)
                    live[w[i]] = 1;
        }
    }
}

static void put_globals(S *s, Words *o, const uint8_t *live)
{
    const uint32_t *w;
    size_t at;
    int types = 0;

    for (at = 5; op_of(s->w + at) != OP_FUNCTION; at += s->w[at] >> 16) {
        uint32_t op, n;

        w = s->w + at;
        op = op_of(w);
        n = w[0] >> 16;
        if (op == OP_ENTRY_POINT) {         /* its name, then the variables */
            size_t head = o->n;
            uint32_t i = 3;

            while (w[i] >> 24 && (w[i] >> 16 & 0xFF) && (w[i] >> 8 & 0xFF) && (w[i] & 0xFF))
                i++;
            i++;
            put(s, o, w, i);
            for (; i < n; i++)
                if (live[w[i]])
                    put(s, o, w + i, 1);
            o->w[head] = (uint32_t)(o->n - head) << 16 | OP_ENTRY_POINT;
            continue;
        }
        if (op == OP_NAME || op == OP_MEMBER_NAME || op == OP_LINE || op == 317
            || (op >= 2 && op <= 4) || op == 7 || op == 330)    /* what only people read */
            continue;
        if (op >= OP_TYPE_VOID && op <= OP_VARIABLE && !types) {
            const Out *k;                   /* before them, the added decorations */
            const Block *in;

            types = 1;
            for (in = s->blocks; in; in = in->next)
                for (k = in->first; k && !(in->gone == 2); k = k->next)
                    if (k->live && k->exact)
                        put3(s, o, 3, OP_DECORATE, k->w[2], DECORATION_NO_CONTRACTION, 0);
        }
        if ((op == OP_DECORATE && (!live[w[1]] || w[2] == DECORATION_SPEC_ID))
            || (op == OP_MEMBER_DECORATE && !live[w[1]])
            || (op >= OP_TYPE_VOID && op <= OP_TYPE_FUNCTION && !live[w[1]])
            || (op >= OP_CONSTANT_TRUE && op <= OP_VARIABLE && !live[w[2]])
            || (op == OP_UNDEF && !live[w[2]]))
            continue;
        put(s, o, w, n);
    }
}

static uint32_t *write_out(S *s, size_t *words)
{
    uint8_t *live = (uint8_t *)get(s, s->next + 1);
    const uint32_t *main = def(s, s->main);
    Words o;
    Block *k;
    Out *i;
    uint32_t *made;

    memset(&o, 0, sizeof o);
    find_live(s, live);
    find_live_globals(s, live, main);
    put(s, &o, s->w, 5);
    o.w[3] = s->next;
    put_globals(s, &o, live);
    for (i = s->globals; i; i = i->next)
        put(s, &o, i->w, i->n);
    put(s, &o, main, main[0] >> 16);
    for (k = s->blocks; k; k = k->next) {
        if (k->gone == 2)
            continue;
        put3(s, &o, 2, OP_LABEL, k->label, 0, 0);
        for (i = k->first; i; i = i->next)
            if (i->live)
                put(s, &o, i->w, i->n);
        if (k->condition) {
            put3(s, &o, 3, OP_SELECTION_MERGE, k->merge, 0, 0);
            put3(s, &o, 4, OP_BRANCH_CONDITIONAL, k->condition, k->to, k->other);
        } else if (k->to) {
            put3(s, &o, 2, OP_BRANCH, k->to, 0, 0);
        } else {
            put3(s, &o, 1, OP_RETURN, 0, 0, 0);
        }
    }
    put3(s, &o, 1, OP_FUNCTION_END, 0, 0, 0);
    made = (uint32_t *)malloc(o.n * sizeof *made);
    if (!made)
        fail(s);
    memcpy(made, o.w, o.n * sizeof *made);
    *words = o.n;
    return made;
}

/* Those that main() set. */
static void store_members(S *s, uint32_t variable, const Value *v)
{
    uint32_t i, whole = integer_type(s);

    for (i = 0; i < v->count; i++) {
        Value *to = value(s, POINTER, v->of[i]->type, variable, 1);
        Out *o;

        if (v->of[i]->kind == UNSET)
            continue;
        to->of[0] = known(s, whole, i);
        o = out(s, OP_STORE, 3);
        o->w[1] = id_of(s, to);
        o->w[2] = id_of(s, v->of[i]);
        put_in(s->block, o);
    }
}

/* What main() left in the shader's outputs. */
static void store_outputs(S *s)
{
    uint32_t id;

    for (id = 1; id < s->bound; id++) {
        const uint32_t *d = s->def[id];
        const Value *v;
        Out *o;

        if (!d || op_of(d) != OP_VARIABLE || d[3] != CLASS_OUTPUT)
            continue;
        v = s->held[s->place[id]];
        if (op_of(def(s, v->type)) == OP_TYPE_STRUCT && v->kind == PARTS) { /* gl_PerVertex */
            store_members(s, id, v);
            continue;
        }
        if (v->kind == UNSET)
            continue;
        o = out(s, OP_STORE, 3);
        o->w[1] = id;
        o->w[2] = id_of(s, v);
        put_in(s->block, o);
    }
}

uint32_t *nv2a_vk_shrink(const uint32_t *from, size_t from_words, const uint32_t *constants,
                         uint32_t count, size_t *words)
{
    S *s = (S *)calloc(1, sizeof *s);
    uint32_t *volatile made = NULL;
    Chunk *c;

    if (!s)
        return NULL;
    if (setjmp(s->fail) == 0) {
        uint32_t *w = (uint32_t *)get(s, (from_words + 1) * sizeof *w);

        memcpy(w, from, from_words * sizeof *w);
        s->w = w;
        s->n = from_words;
        s->bound = s->next = w[3];
        s->gives_room = 200000;
        s->budget = 400000;
        s->def = (const uint32_t **)get(s, s->bound * sizeof *s->def);
        s->is = (const Value **)get(s, s->bound * sizeof *s->is);
        s->held = (const Value **)get(s, (s->bound + 1) * sizeof *s->held);
        s->place = (uint32_t *)get(s, s->bound * sizeof *s->place);
        s->exact = (uint8_t *)get(s, s->bound);
        s->gives = (Out **)get(s, s->gives_room * sizeof *s->gives);
        read_source(s, w, constants, count);
        new_block(s, new_id(s, NULL));
        {
            const uint32_t *main = def(s, s->main);

            run(s, main + (main[0] >> 16), 0, 0, NULL);
        }
        store_outputs(s);
        made = write_out(s, words);
    }
    while ((c = s->chunks) != NULL) {
        s->chunks = c->next;
        free(c);
    }
    free(s);
    return made;
}
