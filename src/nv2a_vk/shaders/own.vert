// One of the title's vertex programs as a shader of its own: nv2a_vk_vsh.c puts its
// instructions, one after another, where program() is, as calls of the functions here,
// which it finds by their names. They do what program.vert's do, and its notes hold.
#version 460
#define OWN_PROGRAM
#include "draw.glsl"
#include "vertex.glsl"

const float INF = uintBitsToFloat(0x7F800000u);

layout(location = 0) in vec4 i_v[16];
layout(std430, set = 0, binding = 5) readonly buffer Fours { vec4 fours[]; };

vec4 p_pos, p_d0, p_d1, p_fog, p_size, p_b0, p_b1, p_t0, p_t1, p_t2, p_t3;

#ifdef MOTION       // for motion.frag: run with the constants of a frame ago too
layout(location = 13) out vec3 o_now;       // place in the picture, 0..1, times w; and w
layout(location = 14) out vec3 o_was;
uint constants;
#else
#define constants push.constants
#endif

vec4 c_at(const int c) { return fours[constants + uint(c)]; }
vec4 c_from(const int c, const int a0)
{
    int i = c + a0;

    return fours[constants + (i < 0 || i >= 192 ? 0u : uint(i))];
}

// Packed 11:11:10, whose bytes came as 0..1.
vec4 v_packed(const vec4 v)
{
    int w = int(packUnorm4x8(v));

    return vec4(float(bitfieldExtract(w, 0, 11)) / 1023.0,
                float(bitfieldExtract(w, 11, 11)) / 1023.0,
                float(bitfieldExtract(w, 22, 10)) / 511.0, 1.0);
}

// n integers of 16 bits, whose bits came as 0..1 (not every card has them as a format).
vec4 v_shorts(const vec4 v, const int n)
{
    vec4 s = floor(v * 65535.0 + 0.5);

    s -= mix(vec4(0.0), vec4(65536.0), greaterThanEqual(s, vec4(32768.0)));
    return vec4(s.xyz, n < 4 ? 1.0 : s.w);
}

int m_arl(const vec4 a) { return int(floor(a.x + 0.001)); }
vec4 m_mul(const vec4 a, const vec4 b) { return mul(a, b); }
vec4 m_add(const vec4 a, const vec4 c) { precise vec4 p = a + c; return p; }
vec4 m_mad(const vec4 a, const vec4 b, const vec4 c) { return mad(a, b, c); }
vec4 m_dp3(const vec4 a, const vec4 b)
{
    precise vec4 p = mul(a, b);
    precise float s = p.x + p.y;

    s = s + p.z;
    return vec4(s);
}
vec4 m_dph(const vec4 a, const vec4 b)
{
    precise vec4 p = mul(a, b);
    precise float s = p.x + p.y;

    s = s + p.z;
    s = s + b.w;
    return vec4(s);
}
vec4 m_dp4(const vec4 a, const vec4 b) { return vec4(sum4(mul(a, b))); }
vec4 m_dst(const vec4 a, const vec4 b) { return vec4(1.0, mul(a, b).y, a.z, b.w); }
vec4 m_min(const vec4 a, const vec4 b) { return mix(b, a, lessThan(a, b)); }
vec4 m_max(const vec4 a, const vec4 b) { return mix(b, a, greaterThanEqual(a, b)); }
vec4 m_slt(const vec4 a, const vec4 b) { return vec4(lessThan(a, b)); }
vec4 m_sge(const vec4 a, const vec4 b) { return vec4(greaterThanEqual(a, b)); }

vec4 i_rcp(const vec4 c) { return vec4(rcp(c.x)); }
vec4 i_rcc(const vec4 c) { return vec4(rcc(c.x)); }
vec4 i_rsq(const vec4 c) { return vec4(c.x == 0.0 ? INF : 1.0 / sqrt(abs(c.x))); }
vec4 i_exp(const vec4 c)
{
    float f = floor(c.x);

    return vec4(exp2(f), c.x - f, exp2(c.x), 1.0);
}
vec4 i_log(const vec4 c)
{
    uint bits = floatBitsToUint(c.x) & 0x7FFFFFFFu;

    if (bits < 0x00800000u)
        return vec4(-INF, 1.0, -INF, 1.0);
    if (bits >= 0x7F800000u)
        return vec4(INF, 1.0, INF, 1.0);
    return vec4(float(int(bits >> 23) - 127),
                uintBitsToFloat(bits & 0x007FFFFFu | 0x3F800000u), log2(abs(c.x)), 1.0);
}
vec4 i_lit(const vec4 c)
{
    float nh = max(c.y, 0.0), p = clamp(c.w, -127.9961, 127.9961);
    float f = nh == 0.0 ? (p == 0.0 ? 1.0 : p > 0.0 ? 0.0 : INF) : exp2(p * log2(nh));

    return vec4(1.0, max(c.x, 0.0), c.x > 0.0 ? f : 0.0, 1.0);
}

// What is not called here glslang leaves out.
void program()
{
    vec4 v = v_packed(i_v[0]) + v_shorts(i_v[1], 2);
    int a0 = m_arl(v);

    p_pos = c_at(0) + c_from(1, a0) + m_mul(v, v) + m_add(v, v) + m_mad(v, v, v)
          + m_dp3(v, v) + m_dph(v, v) + m_dp4(v, v) + m_dst(v, v) + m_min(v, v) + m_max(v, v)
          + m_slt(v, v) + m_sge(v, v) + i_rcp(v) + i_rcc(v) + i_rsq(v) + i_exp(v) + i_log(v)
          + i_lit(v);
}

// To 0..1, NaN to 0.
vec4 colour(vec4 c)
{
    return mix(mix(vec4(0.0), c, greaterThanEqual(c, vec4(0.0))), vec4(1.0),
               greaterThan(c, vec4(1.0)));
}

#ifdef MOTION
vec3 in_picture(const vec4 pos)
{
    return vec3(pos.xy * draws[push.index].surface.xy * 0.5 * pos.w, pos.w);
}
#endif

void main()
{
    vec4 pos, tex[4];

#ifdef MOTION
    o_was = vec3(0.0, 0.0, -1.0);
    if (push.before != ~0u) {
        constants = push.before;
        program();
        if (finite(p_pos.x) && finite(p_pos.y) && finite(p_pos.w) && p_pos.w != 0.0)
            o_was = in_picture(placed(p_pos, push.vertex + 4u));
    }
    constants = push.constants;
#endif
    program();
    pos = p_pos;
    if (floatBitsToUint(pos.w) == 0u || floatBitsToUint(pos.w) == 0x7F800000u)
        pos.w = 1.0;
    pos = placed(pos, push.vertex + 4u);
#ifdef MOTION
    o_now = in_picture(pos);
#endif
    tex[0] = p_t0;
    tex[1] = p_t1;
    tex[2] = p_t2;
    tex[3] = p_t3;
    emit(pos, colour(p_d0), colour(p_d1), colour(p_b0), colour(p_b1),
         p_size.x * uintBitsToFloat(words[push.vertex + 5u]), p_fog.x, tex);
}
