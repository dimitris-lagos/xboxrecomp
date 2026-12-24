// The title's vertex program, interpreted: its instruction words, constants
// and raw vertex data are read from the buffer, one vertex an invocation.
//
// The operations follow the OpenGL extensions NV_vertex_program and
// NV_vertex_program1_1 (section 2.14.1.10), and their rule that 0 times
// anything is 0. The instruction words are laid out as the table at the top
// of nv2a_vsh_interp.c says. Not in either document and done as there: the
// 0.001 ARL adds, temporary 12 being oPos, an ILU op paired with a MAC op
// writing R1, and what an index out of range reads.
#version 460
#include "draw.glsl"
#include "vertex.glsl"

const float INF = uintBitsToFloat(0x7F800000u);

#include "fetch.glsl"

// EXACT_DEPTH: the registers in double, so that surfaces a few depth steps
// apart keep their order; batch.frag gets the depth unrounded (vertex.glsl).
#ifdef EXACT_DEPTH
#define REG4 dvec4
#define REG(v) dvec4(v)
#define VEC(v) vec4(v)
#define FLT(v) float(v)
#else
#define REG4 vec4
#define REG(v) v
#define VEC(v) v
#define FLT(v) v
#endif

REG4 operand(REG4 v, uint swizzle, bool negate)
{
    REG4 s = REG4(v[swizzle >> 6 & 3u], v[swizzle >> 4 & 3u], v[swizzle >> 2 & 3u],
                  v[swizzle & 3u]);

    return negate ? -s : s;
}

bvec4 mask_of(uint m)
{
    return bvec4((m & 8u) != 0u, (m & 4u) != 0u, (m & 2u) != 0u, (m & 1u) != 0u);
}

#ifdef EXACT_DEPTH
vec4 ilu(uint op, vec4 c);

// As mac() below, nothing rounded to float in between.
dvec4 mac(uint op, dvec4 a, dvec4 b, dvec4 c)
{
    precise dvec4 p = a * b;
    precise double s;

    p = mix(p, dvec4(0.0), equal(a, dvec4(0.0)));
    p = mix(p, dvec4(0.0), equal(b, dvec4(0.0)));
    switch (op) {
    case 2u: return p;                                          // MUL
    case 3u: p = a + c; return p;                               // ADD
    case 4u: p = p + c; return p;                               // MAD
    case 5u: s = p.x + p.y + p.z; return dvec4(s);              // DP3
    case 6u: s = p.x + p.y + p.z + b.w; return dvec4(s);        // DPH
    case 7u: s = p.x + p.y + p.z + p.w; return dvec4(s);        // DP4
    case 8u: return dvec4(1.0, p.y, a.z, b.w);                  // DST
    case 9u: return mix(b, a, lessThan(a, b));                  // MIN
    case 10u: return mix(b, a, greaterThanEqual(a, b));         // MAX
    case 11u: return dvec4(lessThan(a, b));                     // SLT
    case 12u: return dvec4(greaterThanEqual(a, b));             // SGE
    default: return a;                                          // MOV
    }
}

// RCP and RCC in double too, RCC within rcc()'s limits; the rest as ilu().
dvec4 ilu_reg(uint op, dvec4 c)
{
    double x = c.x, r;

    if (op != 2u && op != 3u)
        return dvec4(ilu(op, vec4(c)));
    if (x == 0.0)
        return dvec4(op == 3u ? rcc(float(x)) : rcp(float(x)));
    r = 1.0 / x;
    if (op == 3u)
        r = sign(r) * clamp(abs(r), double(uintBitsToFloat(0x1F800000u)),
                            double(uintBitsToFloat(0x5F800000u)));
    return dvec4(r);
}
#else
#define ilu_reg ilu

vec4 mac(uint op, vec4 a, vec4 b, vec4 c)
{
    precise vec4 p = mul(a, b);
    precise float s;

    switch (op) {
    case 2u: return p;                                          // MUL
    case 3u: p = a + c; return p;                               // ADD
    case 4u: return mad(a, b, c);                               // MAD
    case 5u: s = p.x + p.y; s = s + p.z; return vec4(s);        // DP3
    case 6u: s = p.x + p.y; s = s + p.z; s = s + b.w; return vec4(s);   // DPH
    case 7u: return vec4(sum4(p));                              // DP4
    case 8u: return vec4(1.0, p.y, a.z, b.w);                   // DST
    case 9u: return mix(b, a, lessThan(a, b));                  // MIN
    case 10u: return mix(b, a, greaterThanEqual(a, b));         // MAX
    case 11u: return vec4(lessThan(a, b));                      // SLT
    case 12u: return vec4(greaterThanEqual(a, b));              // SGE
    default: return a;                                          // MOV
    }
}
#endif

vec4 ilu(uint op, vec4 c)
{
    float x = c.x, f;
    uint bits = floatBitsToUint(x);

    switch (op) {
    case 2u: case 3u:                                           // RCP, RCC
        return vec4(op == 3u ? rcc(x) : rcp(x));
    case 4u:                                                    // RSQ
        return vec4(x == 0.0 ? INF : 1.0 / sqrt(abs(x)));
    case 5u:                                                    // EXP
        f = floor(x);
        return vec4(exp2(f), x - f, exp2(x), 1.0);
    case 6u:                                                    // LOG
        bits &= 0x7FFFFFFFu;
        if (bits < 0x00800000u)
            return vec4(-INF, 1.0, -INF, 1.0);
        if (bits >= 0x7F800000u)
            return vec4(INF, 1.0, INF, 1.0);
        return vec4(float(int(bits >> 23) - 127),
                    uintBitsToFloat(bits & 0x007FFFFFu | 0x3F800000u), log2(abs(x)), 1.0);
    case 7u: {                                                  // LIT
        float nh = max(c.y, 0.0), p = clamp(c.w, -127.9961, 127.9961);
        f = nh == 0.0 ? (p == 0.0 ? 1.0 : p > 0.0 ? 0.0 : INF) : exp2(p * log2(nh));
        return vec4(1.0, max(c.x, 0.0), c.x > 0.0 ? f : 0.0, 1.0);
    }
    default:                                                    // MOV
        return c;
    }
}

// To 0..1, NaN to 0.
vec4 colour(vec4 c)
{
    return mix(mix(vec4(0.0), c, greaterThanEqual(c, vec4(0.0))), vec4(1.0),
               greaterThan(c, vec4(1.0)));
}

void main()
{
    REG4 r[13], o[13];
    vec4 pos, tex[4];
    uint at = words[push.vertex], end = at + 4u * words[push.vertex + 1u];
    int a0 = 0;

    for (int i = 0; i < 13; i++) {
        r[i] = i == 12 ? REG4(0.0, 0.0, 0.0, 1.0) : REG4(0.0);
        o[i] = i == 3 || i == 4 || i >= 7 ? REG4(0.0, 0.0, 0.0, 1.0) : REG4(0.0);
    }
    for (; at < end; at += 4u) {
        uint w1 = words[at + 1u], w2 = words[at + 2u], w3 = words[at + 3u];
        uint mop = w1 >> 21 & 15u, iop = w1 >> 25 & 7u;
        uint ma = w2 >> 26 & 3u, mb = w2 >> 11 & 3u, mc = w3 >> 28 & 3u;
        uint ra = w2 >> 28, rb = w2 >> 13 & 15u, rc = (w2 & 3u) << 2 | w3 >> 30;
        uint dst = w3 >> 20 & 15u, outs = w3 >> 12 & 15u;
        REG4 vtx = REG4(0.0), con = REG4(0.0), a, b, c, m = REG4(0.0), s = REG4(0.0);

        // A source is a temporary (1), the attribute (2) or the constant
        // (3, and 0).
        if (ma == 2u || mb == 2u || mc == 2u)
            vtx = REG(fetch(w1 >> 9 & 15u));
        if (ma == 3u || mb == 3u || mc == 3u || ma == 0u || mb == 0u || mc == 0u)
            con = REG(constant(int(w1 >> 13 & 255u) + ((w3 & 2u) != 0u ? a0 : 0)));
        a = ma == 1u ? r[ra <= 12u ? ra : 0u] : ma == 2u ? vtx : con;
        b = mb == 1u ? r[rb <= 12u ? rb : 0u] : mb == 2u ? vtx : con;
        c = mc == 1u ? r[rc <= 12u ? rc : 0u] : mc == 2u ? vtx : con;
        a = operand(a, w1 & 255u, (w1 & 0x100u) != 0u);
        b = operand(b, w2 >> 17 & 255u, (w2 & 0x02000000u) != 0u);
        c = operand(c, w2 >> 2 & 255u, (w2 & 0x400u) != 0u);

        if (mop == 13u)                         // ARL: a0 alone
            a0 = int(floor(a.x + 0.001));
        if (mop != 0u)
            m = mac(mop, a, b, c);
        if (iop != 0u)
            s = ilu_reg(iop, c);
        if (mop != 0u && mop != 13u && dst <= 12u)
            r[dst] = mix(r[dst], m, mask_of(w3 >> 24));
        if (iop != 0u) {
            uint d = mop != 0u ? 1u : dst;
            if (d <= 12u)
                r[d] = mix(r[d], s, mask_of(w3 >> 16));
        }
        if (outs != 0u && (w3 & 0x800u) != 0u) {
            uint to = w3 >> 3 & 255u;
            REG4 v = (w3 & 4u) != 0u ? s : m;
            if (to == 0u)
                r[12] = mix(r[12], v, mask_of(outs));
            else if (to < 13u)
                o[to] = mix(o[to], v, mask_of(outs));
        }
    }

    // What transform_vertex() in nv2a_pb_exec.c does with w = 0 and +inf.
    pos = VEC(r[12]);
#ifdef EXACT_DEPTH
    g_exact_z = r[12].z;
    g_has_exact_z = true;
#endif
    if (floatBitsToUint(pos.w) == 0u || floatBitsToUint(pos.w) == 0x7F800000u)
        pos.w = 1.0;
    pos = placed(pos, push.vertex + 4u);
    for (int i = 0; i < 4; i++)
        tex[i] = VEC(o[9 + i]);
    emit(pos, colour(VEC(o[3])), colour(VEC(o[4])), colour(VEC(o[7])), colour(VEC(o[8])),
         FLT(o[6].x) * uintBitsToFloat(words[push.vertex + 5u]), FLT(o[5].x), tex);
}
