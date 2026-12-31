// The fixed-function vertex stage: skinning, the transform, lighting, texture
// coordinate generation and matrices, and the fog distance, rule for rule as
// ffp_vertex() and the functions it calls in nv2a_transform.c do them on the
// CPU, which stays the reference. The vertex arrays are read as program.vert
// reads them; an attribute without an array reads as absent, as there.
//
// The header (nv2a_vk_vtx.h), in words: 0 the matrices, the title's registers
// 0x0440-0x07BF; 1 the rest it needs (reg() says which); 2 the constants;
// 3 which attributes have arrays; 4-5 the anti-aliasing scale; 6 the
// attribute read as the diffuse colour, the one read as texture coordinate 0
// << 8, RECOMP_FFP_FLIP_NORMALS << 16.
#version 460
#include "draw.glsl"
#include "vertex.glsl"

#ifdef OWN_STATE
// The state that decides what is done here is known: nv2a_vk_shrink() makes a shader of
// what is left. The order is fixed_words()'s, nv2a_vk.c.
#define KNOWN true
layout(constant_id = 1) const uint K_SWITCHES = 0u;     // skinning; 8: lit, 16: normals
                                                        // made unit ones, 32: fog, its
                                                        // distance << 6, 512: lit behind,
                                                        // 1024 << st: a texture matrix,
                                                        // 1 << 14: lit with highlights,
                                                        // 15: apart, 16: a local eye
layout(constant_id = 2) const uint K_MATERIAL = 0u;
layout(constant_id = 3) const uint K_LIGHTS = 0u;
layout(constant_id = 4) const uint K_ARRAYS = 0u;
layout(constant_id = 5) const uint K_MISC = 0u;
layout(constant_id = 6) const uint K_GENERATED = 0u;    // two bits a coordinate
layout(constant_id = 7) const uint K_FORMATS_0 = 0u;    // a byte an attribute: type, size
layout(constant_id = 8) const uint K_FORMATS_1 = 0u;    // << 3, 64: whole words
layout(constant_id = 9) const uint K_FORMATS_2 = 0u;
layout(constant_id = 10) const uint K_FORMATS_3 = 0u;
#else
#define KNOWN false
const uint K_SWITCHES = 0u, K_MATERIAL = 0u, K_LIGHTS = 0u, K_ARRAYS = 0u, K_MISC = 0u,
           K_GENERATED = 0u, K_FORMATS_0 = 0u, K_FORMATS_1 = 0u, K_FORMATS_2 = 0u, K_FORMATS_3 = 0u;
#endif

uint known_format(uint a)
{
    uint four = a < 4u ? K_FORMATS_0 : a < 8u ? K_FORMATS_1 : a < 12u ? K_FORMATS_2 : K_FORMATS_3;

    return four >> 8u * (a & 3u) & 0xFFu;
}

uint arrays() { return KNOWN ? K_ARRAYS : words[push.vertex + 3u]; }
uint format_of(uint a) { return known_format(a) & 7u | (known_format(a) >> 3 & 7u) << 8; }
bool whole_words(uint a) { return (known_format(a) & 64u) != 0u; }
#include "fetch.glsl"

uint reg(uint a)
{
    uint i;

    if (a >= 0x0440u && a < 0x07C0u)
        return words[words[push.vertex] + (a - 0x0440u) / 4u];
    if (a < 0x0440u)
        i = (a - 0x0280u) / 4u;
    else if (a < 0x0A20u)
        i = 112u + (a - 0x09C0u) / 4u;
    else if (a < 0x0E00u)
        i = 136u + (a - 0x0C00u) / 4u;
    else if (a < 0x1400u)
        i = 264u + (a - 0x1000u) / 4u;
    else
        i = 520u + (a - 0x17A0u) / 4u;
    return words[words[push.vertex + 1u] + i];
}

float regf(uint a) { return uintBitsToFloat(reg(a)); }
vec4 row(uint a) { return vec4(regf(a), regf(a + 4u), regf(a + 8u), regf(a + 12u)); }
vec3 row3(uint a) { return vec3(regf(a), regf(a + 4u), regf(a + 8u)); }

uint misc() { return KNOWN ? K_MISC : words[push.vertex + 6u]; }
bool has(uint a) { return (arrays() >> a & 1u) != 0u; }
uint skinning() { return KNOWN ? K_SWITCHES & 7u : reg(0x0328u); }
// One of K_SWITCHES, or the register it is of.
bool on(uint bit, uint a) { return KNOWN ? (K_SWITCHES & bit) != 0u : reg(a) != 0u; }
uint fog_from() { return KNOWN ? K_SWITCHES >> 6 & 7u : reg(0x02A0u); }
uint generated_from(uint st, uint i)
{
    if (KNOWN) {
        uint from = K_GENERATED >> 2u * (3u * st + i) & 3u;

        return from == 0u ? 0u : from == 1u ? 0x2402u : from == 2u ? 0x8511u : 0x8512u;
    }
    return reg(0x03C0u + 16u * st + 4u * i);
}
// fetch_attr(): absent, 0 0 0 1.
vec4 attr(uint a) { return has(a) ? fetch(a) : vec4(0.0, 0.0, 0.0, 1.0); }
// ffp_normal(): the array's normal, or with none the current one.
vec3 normal() { return fetch(2u).xyz; }

// M times v, M's rows at a, a + 16 ... Precise, as what a skinned position is made of: one
// state's own shader and the one for any state place a vertex alike.
vec4 times(uint a, vec4 v)
{
    precise vec4 p = vec4(dot(row(a), v), dot(row(a + 16u), v), dot(row(a + 32u), v),
                          dot(row(a + 48u), v));

    return p;
}

vec3 times3(uint a, vec3 v)
{
    return vec3(dot(row3(a), v), dot(row3(a + 16u), v), dot(row3(a + 32u), v));
}

// skin_matrices()
int skin()
{
    uint m = skinning();

    return m >= 1u && m <= 6u ? int((m + 3u) / 2u) : 0;
}

// skinned_eye()
void skinned(vec4 pos, out vec4 e, out vec3 n)
{
    uint mode = skinning();
    int mats = skin();
    vec4 wt = attr(1u);
    vec3 nrm = normal();
    precise vec4 at = vec4(0.0);
    precise float left = 1.0;

    n = vec3(0.0);
    for (int k = 0; k < mats; k++) {
        precise float w = (mode & 1u) != 0u && k == mats - 1 ? left : wt[k];

        left -= w;
        at += w * times(0x0480u + 64u * uint(k), pos);
        n += w * times3(0x0580u + 64u * uint(k), nrm);
    }
    e = at;
}

// highlight(): SET_SPECULAR_PARAMS' curve of n.h, about a power of it.
float highlight(vec3 n, vec3 l, vec3 e, uint light, bool infinite)
{
    bool local = KNOWN ? (K_SWITCHES >> 16 & 1u) != 0u : (reg(0x0294u) & 0x10000u) != 0u;
    vec3 h = l;
    float x, under;

    if (local) {
        vec3 v = constant(56).xyz - e;                      // SET_EYE_POSITION

        h += v / max(length(v), 1e-8);
        h /= max(length(h), 1e-8);
    } else if (infinite) {
        h = row3(light + 0x28u);
    }
    x = max(dot(n, h), 0.0);
    under = regf(0x09E4u) * x + regf(0x09E8u);
    return under > 1e-8 ? max(x + regf(0x09E0u), 0.0) / under : 0.0;
}

// lit_color(): false when not lit.
bool lit(bool back, vec4 pos, vec4 eye, vec3 skin_n, out vec4 o, out vec3 shine)
{
    bool shiny = !back && (KNOWN ? (K_SWITCHES >> 14 & 1u) != 0u : (reg(0x03B8u) & 1u) != 0u);
    uint colmat = (KNOWN ? K_MATERIAL : reg(0x0298u)) >> (back ? 8u : 0u), from;
    uint mask = KNOWN ? K_LIGHTS : reg(0x03BCu);
    uint colour = misc() & 0xFFu;
    bool have_vc = has(colour);
    vec4 vc = attr(colour);
    vec3 e, n;
    float len;

    o = vec4(0.0);
    shine = vec3(0.0);
    if (!on(8u, 0x0314u))
        return false;
    if (skin() != 0) {
        e = eye.xyz;
        n = skin_n;
    } else {
        if (!has(0u))
            return false;
        e = times3(0x0480u, pos.xyz) + vec3(regf(0x048Cu), regf(0x049Cu), regf(0x04ACu));
        n = times3(0x0480u, normal());
    }
    len = length(n);
    if (len > 1e-8)
        n /= len;
    if (back)
        n = -n;
    if (!back && (misc() >> 16 & 1u) != 0u && dot(n, e) > 0.0)
        n = -n;

    o.rgb = row3(back ? 0x17A0u : 0x0A10u);
    from = (colmat >> 2 & 3u) != 0u ? colmat >> 2 & 3u : colmat & 3u;
    if (from != 0u && (from == 1u ? have_vc : has(4u)))
        o.rgb += row3(back ? 0x17B0u : 0x03A8u) * (from == 1u ? vc.rgb : attr(4u).rgb);
    for (uint i = 0u; i < 8u; i++) {
        uint kind = mask >> (2u * i) & 3u, b = 0x1000u + i * 0x80u, m = back ? 0x0C00u + i * 0x40u : b;
        vec3 l, amb, dif;
        float att = 1.0, ndl;
        bool reached = true;

        if (kind == 0u)
            continue;
        if (kind == 1u) {                                   // infinite
            l = row3(b + 0x34u);
        } else {                                            // local, spot
            float d;

            l = row3(b + 0x5Cu) - e;
            d = length(l);
            reached = !(d > regf(b + 0x24u) && regf(b + 0x24u) > 0.0);
            if (d > 1e-8)
                l /= d;
            att = regf(b + 0x68u) + regf(b + 0x6Cu) * d + regf(b + 0x70u) * d * d;
            att = att > 1e-8 ? 1.0 / att : 1.0;
        }
        if (reached) {
            ndl = max(dot(n, l), 0.0);
            amb = row3(m);
            dif = row3(m + 0x0Cu);
            if (have_vc && (colmat >> 2 & 3u) == 1u) amb *= vc.rgb;
            if (have_vc && (colmat >> 4 & 3u) == 1u) dif *= vc.rgb;
            o.rgb += att * (amb + dif * ndl);
            if (shiny && ndl > 0.0) {
                vec3 spc = row3(b + 0x18u);

                from = colmat >> 6 & 3u;
                if (from == 1u && have_vc) spc *= vc.rgb;
                if (from == 2u && has(4u)) spc *= attr(4u).rgb;
                shine += att * spc * highlight(n, l, e, b, kind == 1u);
            }
        }
    }
    if (!(KNOWN ? (K_SWITCHES >> 15 & 1u) != 0u : (reg(0x0294u) & 1u) != 0u)) {
        o.rgb += shine;
        shine = vec3(0.0);
    }
    shine = clamp(shine, 0.0, 1.0);
    o.a = have_vc && (colmat >> 4 & 3u) == 1u ? vc.a : regf(back ? 0x17ACu : 0x03B4u);
    o = clamp(o, 0.0, 1.0);
    return true;
}

// texture_generation()
void generated(vec4 pos, vec4 eye, vec3 skin_n, inout vec4 tex[4])
{
    vec3 n = vec3(0.0), r = vec3(0.0), s = vec3(0.0);
    bool known = false;

    for (uint st = 0u; st < 4u; st++)
        for (uint i = 0u; i < 3u; i++) {
            uint mode = generated_from(st, i);

            if (mode != 0x8511u && mode != 0x8512u && (mode != 0x2402u || i == 2u))
                continue;
            if (!known) {
                vec3 u;
                float len, d;

                if (skin() != 0) {
                    u = eye.xyz;
                    n = skin_n;
                } else {
                    if (!has(0u) || !has(2u))
                        return;
                    u = times(0x0480u, pos).xyz;
                    n = times3(0x0580u, attr(2u).xyz);
                }
                len = length(n);
                if (on(16u, 0x03A4u) && len > 1e-8)
                    n /= len;
                len = length(u);
                if (len > 1e-8)
                    u /= len;
                d = 2.0 * dot(n, u);
                r = u - d * n;
                len = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0));
                s.xy = (len > 1e-8 ? r.xy / len : vec2(0.0)) + 0.5;
                known = true;
            }
            tex[st][i] = mode == 0x8511u ? n[i] : mode == 0x8512u ? r[i] : s[i];
        }
}

// ffp_fog()
float fog_distance(vec4 eye)
{
    vec4 plane = constant(57);
    float d;

    switch (fog_from()) {
    case 1u:
        return length(eye.xyz);
    case 2u:
    case 3u:
        d = dot(plane, eye);
        return fog_from() == 3u ? abs(d) : d;
    case 6u:
        return attr(5u).x;
    default:                            // with no array, the current alpha
        return fetch(4u).w;
    }
}

void main()
{
    vec4 pos = attr(0u), in_ = pos, eye = vec4(0.0), clip, p, d0, b0, tex[4];
    vec3 n = vec3(0.0), d1, b1;
    float fog = 0.0;
    bool skinned_on = skin() != 0;

    if (skinned_on) {
        skinned(pos, eye, n);
        in_ = eye;
    }
    // As batch.vert: DP4s, RCC and MAD, so the depths are a program's.
    for (int i = 0; i < 4; i++)
        clip[i] = sum4(mul(in_, row(0x0680u + 16u * uint(i))));
    if (!has(0u) || abs(clip.w) < 1e-19) {
        p = vec4(0.0);                                      // no image, as ffp_vertex()
    } else {
        p = clip;
        p.xyz = mad(clip, vec4(rcc(clip.w)), constant(59)).xyz;
        p = placed(p, push.vertex + 4u);
    }
    if (on(32u, 0x02A4u))
        fog = fog_distance(skinned_on ? eye : times(0x0480u, pos));

    if (!lit(false, pos, eye, n, d0, d1))
        d0 = fetch(misc() & 0xFFu);                         // no array: the current colour
    d0 = clamp(d0, 0.0, 1.0);
    if (!on(512u, 0x17C4u) || !lit(true, pos, eye, n, b0, b1))
        b0 = vec4(0.0, 0.0, 0.0, 1.0);

    tex[0] = attr(misc() >> 8 & 0xFFu);
    for (uint st = 1u; st < 4u; st++)
        tex[st] = attr(9u + st);
    generated(pos, eye, n, tex);
    for (uint st = 0u; st < 4u; st++)
        if (on(1024u << st, 0x0420u + 4u * st))
            tex[st] = times(0x06C0u + 64u * st, tex[st]);
    emit(p, d0, vec4(d1, 0.0), b0, vec4(0.0, 0.0, 0.0, 1.0), 0.0, fog, tex);
}
