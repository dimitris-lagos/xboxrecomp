// One surface's pixels in another's place (nv2a_vk.c, place_pass). Each pixel
// of the target is a number in its layout, rows of one length or swizzled (the
// bits of x and y in turn, x first, the longer one's last); that number, less
// where the owner starts, a pixel of the owner, if it has one; and that pixel a
// value as the target has it: as it is, with signed channels as nv2a_vk_tex.c's
// put_signed makes them, or as a depth.
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 1) uniform texture2D images2d[];

layout(push_constant) uniform Push {
    uint image;                 // the owner's
    uint to, to_width;          // a layout: bit 0 swizzled, log2 width from bit 8 and
    uint from, from_width;      // height from bit 16; width: texels to the next row.
                                // In `to`, the scale in 16ths from bit 1, the value from bit
                                // 24 (0 as it is, 1 signed channels, which bits
                                // 28-31 say (A R G B), 2 depths, 3 floating-point)
    int delta;                  // the owner's first texel, numbered as the target's
    uint texels;                // the owner's
} push;

layout(location = 0) out vec4 color;

const float most = uintBitsToFloat(0x7F7FFF80u);        // nv2a_vk_depth_most

uint number_of(uvec2 p, uint how, uint width)
{
    uvec2 bits = uvec2((how >> 8) & 0xFFu, (how >> 16) & 0xFFu);
    uint n = 0u, at = 0u;

    if ((how & 1u) == 0u)
        return p.y * width + p.x;
    for (uint i = 0u; i < max(bits.x, bits.y); i++) {
        if (i < bits.x) n |= ((p.x >> i) & 1u) << at++;
        if (i < bits.y) n |= ((p.y >> i) & 1u) << at++;
    }
    return n;
}

uvec2 place_of(uint n, uint how, uint width)
{
    uvec2 bits = uvec2((how >> 8) & 0xFFu, (how >> 16) & 0xFFu), p = uvec2(0u);
    uint at = 0u;

    if ((how & 1u) == 0u)
        return uvec2(n % width, n / width);
    for (uint i = 0u; i < max(bits.x, bits.y); i++) {
        if (i < bits.x) p.x |= ((n >> at++) & 1u) << i;
        if (i < bits.y) p.y |= ((n >> at++) & 1u) << i;
    }
    return p;
}

void main()
{
    uint k = (push.to >> 1) & 0x7Fu, kind = (push.to >> 24) & 0xFu;
    uvec2 p = uvec2(gl_FragCoord.xy);
    // The title's pixel under this one's centre, and how far into it that is, in 32nds of a
    // drawn pixel (nv2a_vk_scale.h).
    uvec2 centre = 16u * (2u * p + 1u), of = centre / (2u * k), into = centre % (2u * k);
    int m = int(number_of(of, push.to, push.to_width)) - push.delta;
    vec4 t;

    if (m < 0 || uint(m) >= push.texels)
        discard;                        // not the owner's: left as it is
    of = place_of(uint(m), push.from, push.from_width);
    p = clamp((of * 2u * k + into) / 32u, (of * k + 7u) / 16u, ((of + 1u) * k + 7u) / 16u - 1u);
    t = texelFetch(images2d[push.image], ivec2(p), 0);
    if (kind == 0u) {
        color = t;
    } else if (kind == 1u) {            // signed bytes over 128, the rest over 255
        uvec4 c = uvec4(t * 255.0 + 0.5);
        uvec4 bit = uvec4(2u, 4u, 8u, 1u);

        for (int i = 0; i < 4; i++)
            color[i] = ((push.to >> 28) & bit[i]) != 0u
                     ? float(int(c[i] << 24u) >> 24) * 256.0 / 32767.0
                     : float(c[i] * 32767u / 255u) / 32767.0;
    } else {                            // a depth buffer's A8R8G8B8 as depths
        uvec4 c = uvec4(t * 255.0 + 0.5);
        uint z = c.a << 16 | c.r << 8 | c.g;

        if (kind == 2u) {
            color = vec4(float(z) / 16777215.0);
        } else {                        // in two steps: 1 / most is too small a number
            precise float f = uintBitsToFloat(z << 7) * exp2(-64.0);

            f *= exp2(64.0) / most;
            color = vec4(z >= 0xFF0000u ? 1.0 : f);
        }
    }
}
