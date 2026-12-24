// A surface's A8R8G8B8 pixels as a depth buffer's depths, and with STENCIL its
// stencils: what depths.frag makes of them, back again (nv2a_vk.c, zeta_from_colours).
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require
#ifdef STENCIL
#extension GL_ARB_shader_stencil_export : require
#endif

layout(set = 0, binding = 1) uniform texture2D images2d[];
layout(set = 0, binding = 1) uniform texture2DMS images2dms[];

layout(push_constant) uniform Push {
    uint image;                 // of the colours
    uint how;                   // bit 1: floating-point depths; bit 2: the buffer has 1
                                // over each; bit 3: the image has several samples
} push;

const float most = uintBitsToFloat(0x7F7FFF80u);        // nv2a_vk_depth_most

void main()
{
    ivec2 at = ivec2(gl_FragCoord.xy);
    uvec4 c = uvec4(((push.how & 8u) != 0u ? texelFetch(images2dms[push.image], at, 0)
                                            : texelFetch(images2d[push.image], at, 0))
                    * 255.0 + 0.5);
    uint z = c.a << 16 | c.r << 8 | c.g;
    bool is_float = (push.how & 2u) != 0u;

    if ((push.how & 4u) != 0u) {        // as zeta_holds() has them
        gl_FragDepth = 1.0 / max(is_float ? uintBitsToFloat(z << 7) : float(z), 1.0);
    } else if (!is_float) {
        gl_FragDepth = float(z) / 16777215.0;
    } else {                            // in two steps: 1 / most is too small a number
        precise float f = uintBitsToFloat(z << 7) * exp2(-64.0);

        f *= exp2(64.0) / most;
        gl_FragDepth = z >= 0xFF0000u ? 1.0 : f;
    }
#ifdef STENCIL
    gl_FragStencilRefARB = int(c.b);
#endif
}
