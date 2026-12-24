/* A vertex program as a shader of its own (nv2a_vk_unroll.h). */
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_unroll.h"

/*
 * What glslang makes of the interpreter's loop:
 *
 *     header: OpLoopMerge merge next; OpBranch test
 *     test:   ... OpBranchConditional c body merge
 *     body:   three OpLoads from the buffer, the instruction's words; ...
 *             ... OpBranch next
 *     next:   ... OpBranch header
 *     merge:
 *
 * It becomes the body once for each instruction, one after the other, the
 * first under the header's label. Every id a body defines gets a new one in
 * each copy, and the three loads become constants.
 */

enum {
    OP_EXT_INST = 12, OP_CONSTANT = 43, OP_FUNCTION = 54, OP_CALL = 57, OP_VARIABLE = 59,
    OP_LOAD = 61, OP_STORE = 62, OP_ACCESS_CHAIN = 65,
    OP_FIRST_PLAIN = 109, OP_LAST_PLAIN = 199,      /* conversions, arithmetic, comparisons, bits */
    OP_PHI = 245, OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247, OP_LABEL = 248,
    OP_BRANCH = 249, OP_BRANCH_CONDITIONAL = 250
};
#define STORAGE_BUFFER 12u
#define NO_ID          0xFFFFFFFFu
#define LEAST_ID       128u     /* a body's: no literal in one is as large */

typedef struct {
    size_t label, body, next, merge, after;     /* where they start; after merge's label */
    uint32_t header_id, body_id, next_id, merge_id, uint_type;
    size_t load[3];
} Loop;

static uint32_t op_at(const uint32_t *c, size_t at) { return c[at] & 0xFFFFu; }
static size_t   len_at(const uint32_t *c, size_t at) { return c[at] >> 16; }

/* The id an instruction in a body defines, or NO_ID; *known: it may be there. */
static uint32_t defines(const uint32_t *c, size_t at, int *known)
{
    uint32_t op = op_at(c, at);

    *known = 1;
    switch (op) {
    case OP_LABEL:
        return c[at + 1];
    case OP_STORE: case OP_SELECTION_MERGE: case OP_BRANCH: case OP_BRANCH_CONDITIONAL:
        return NO_ID;
    case OP_EXT_INST: case OP_CALL: case OP_LOAD: case OP_ACCESS_CHAIN: case OP_PHI:
        return c[at + 2];
    default:
        *known = op >= OP_FIRST_PLAIN && op <= OP_LAST_PLAIN;
        return *known ? c[at + 2] : NO_ID;
    }
}

static size_t label_at(const uint32_t *c, size_t from, size_t words, uint32_t id)
{
    for (; from < words; from += len_at(c, from))
        if (op_at(c, from) == OP_LABEL && c[from + 1] == id)
            return from;
    return 0;
}

/* The loop whose OpLoopMerge is at `at`, if it is the one over the instructions. */
static int loop_at(const uint32_t *c, size_t words, size_t at, size_t label, uint32_t buffer,
                   Loop *l)
{
    uint32_t chain[3], chains = 0, loads = 0, i;
    size_t p, test;

    l->label = label;
    l->header_id = c[label + 1];
    l->merge_id = c[at + 1];
    l->next_id = c[at + 2];
    p = at + len_at(c, at);
    if (p >= words || op_at(c, p) != OP_BRANCH)
        return 0;
    test = label_at(c, p, words, c[p + 1]);
    for (p = test; test && p < words && op_at(c, p) != OP_BRANCH_CONDITIONAL; p += len_at(c, p))
        ;
    if (!test || p >= words || c[p + 3] != l->merge_id)
        return 0;
    l->body_id = c[p + 2];
    l->body = label_at(c, p, words, l->body_id);
    l->next = l->body ? label_at(c, l->body, words, l->next_id) : 0;
    l->merge = l->next ? label_at(c, l->next, words, l->merge_id) : 0;
    if (!l->merge)
        return 0;
    l->after = l->merge + len_at(c, l->merge);
    for (p = l->body; p < l->next; p += len_at(c, p)) {
        if (op_at(c, p) == OP_ACCESS_CHAIN && c[p + 3] == buffer) {
            if (chains == 3)
                return 0;
            chain[chains++] = c[p + 2];
        } else if (op_at(c, p) == OP_LOAD) {
            for (i = 0; i < chains && chain[i] != c[p + 3]; i++)
                ;
            if (i < chains) {
                if (i != loads)
                    return 0;           /* not in the order of the words */
                l->uint_type = c[p + 1];
                l->load[loads++] = p;
            }
        }
    }
    return loads == 3;
}

/* Where the types and constants end, and the loop. */
static int look(const uint32_t *c, size_t words, size_t *functions, Loop *l)
{
    uint32_t buffer = NO_ID;
    size_t p, label = 0;
    int found = 0;

    *functions = 0;
    if (words < 5 || c[0] != 0x07230203u)
        return 0;
    for (p = 5; p < words; p += len_at(c, p)) {
        uint32_t op = op_at(c, p);

        if (!len_at(c, p) || p + len_at(c, p) > words)
            return 0;
        if (op == OP_VARIABLE && c[p + 3] == STORAGE_BUFFER && !*functions && buffer == NO_ID)
            buffer = c[p + 2];
        else if (op == OP_FUNCTION && !*functions)
            *functions = p;
        else if (op == OP_LABEL)
            label = p;
    }
    for (p = *functions; *functions && p < words && !found; p += len_at(c, p)) {
        if (op_at(c, p) == OP_LABEL)
            label = p;
        else if (op_at(c, p) == OP_LOOP_MERGE)
            found = loop_at(c, words, p, label, buffer, l);
    }
    return found;
}

uint32_t *nv2a_vk_unroll(const uint32_t *code, size_t words, const uint32_t (*ins)[4],
                         uint32_t count, size_t *out_words)
{
    uint32_t *out = NULL, *slot = NULL, bound, ids = 0, i, k, constants, copies;
    size_t p, n, functions, most;
    Loop l;

    if (!count || !look(code, words, &functions, &l))
        return NULL;
    bound = code[3];
    slot = malloc(bound * sizeof *slot);        /* a body's ids, counted from 0 */
    if (!slot)
        return NULL;
    memset(slot, 0xFF, bound * sizeof *slot);
    for (p = l.body; p < l.next; p += len_at(code, p)) {
        int known;
        uint32_t id = defines(code, p, &known);

        if (!known || (id != NO_ID && (id < LEAST_ID || id >= bound))) {
            free(slot);
            return NULL;
        }
        if (id != NO_ID)
            slot[id] = ids++;
    }
    most = words + (size_t)count * (l.next - l.body + 3 * 4);
    out = malloc(most * sizeof *out);
    if (!out) {
        free(slot);
        return NULL;
    }
    constants = bound;
    copies = constants + 3 * count;
    memcpy(out, code, functions * sizeof *out);
    n = functions;
    out[3] = copies + ids * count;
    for (i = 0; i < count; i++)
        for (k = 0; k < 3; k++) {
            out[n++] = 4u << 16 | OP_CONSTANT;
            out[n++] = l.uint_type;
            out[n++] = constants + 3 * i + k;
            out[n++] = ins[i][1 + k];
        }
    memcpy(out + n, code + functions, (l.label - functions) * sizeof *out);
    n += l.label - functions;
    for (i = 0; i < count; i++) {
        uint32_t base = copies + ids * i;

        for (p = l.body; p < l.next; p += len_at(code, p)) {
            size_t len = len_at(code, p), w;

            if (p == l.load[0] || p == l.load[1] || p == l.load[2])
                continue;
            out[n++] = code[p];
            for (w = 1; w < len; w++) {
                uint32_t id = code[p + w];

                if (id == l.next_id)
                    id = i + 1 == count ? l.merge_id : base + ids + slot[l.body_id];
                else if (id == l.body_id)
                    id = i ? base + slot[id] : l.header_id;
                else if (id == code[l.load[0] + 2])
                    id = constants + 3 * i;
                else if (id == code[l.load[1] + 2])
                    id = constants + 3 * i + 1;
                else if (id == code[l.load[2] + 2])
                    id = constants + 3 * i + 2;
                else if (id < bound && slot[id] != NO_ID)
                    id = base + slot[id];
                out[n++] = id;
            }
        }
    }
    memcpy(out + n, code + l.merge, (words - l.merge) * sizeof *out);
    n += words - l.merge;
    free(slot);
    *out_words = n;
    return out;
}
