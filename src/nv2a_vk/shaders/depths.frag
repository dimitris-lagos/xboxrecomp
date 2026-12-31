// A depth buffer's depths and stencils as the A8R8G8B8 texels of the same 32
// bits. (Colours as depths, the other way, are place.frag's, and zeta.frag's
// into a depth buffer.)
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 1) uniform texture2D images2d[];
layout(set = 0, binding = 1) uniform utexture2D uimages2d[];

layout(push_constant) uniform Push {
    uint image;                 // of the depths
    uint how;                   // bit 1: floating-point ones; bit 2: the image has 1
                                // over each
    uint x, y;                  // of the first texel
    uint stencil;
} push;

layout(location = 0) out vec4 color;

const float most = uintBitsToFloat(0x7F7FFF80u);        // nv2a_vk_depth_most

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy) + ivec2(push.x, push.y);
    vec4 t = texelFetch(images2d[push.image], p, 0);
    uint z;

    if ((push.how & 4u) != 0u)
        z = (push.how & 2u) == 0u ? uint(round(min(1.0 / t.r, 16777215.0)))
                                  : floatBitsToUint(min(1.0 / t.r, most)) >> 7;
    else
        z = (push.how & 2u) == 0u ? uint(round(t.r * 16777215.0))
                                  : floatBitsToUint(t.r * most) >> 7;
    z = min(z, 0xFFFFFFu);
    color = vec4(z >> 8 & 0xFFu, z & 0xFFu, texelFetch(uimages2d[push.stencil], p, 0).r, z >> 16)
          / 255.0;
}
