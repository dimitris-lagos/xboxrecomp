// The upscaled scene under what the title drew over it (nv2a_vk_upscale.h): that was drawn
// once over black and once over grey, which says how much of what is under it is left.
#version 460

layout(set = 0, binding = 0) uniform sampler2D scene;
layout(set = 0, binding = 1) uniform sampler2D over_black;
layout(set = 0, binding = 2) uniform sampler2D over_grey;

layout(location = 0) out vec4 o_color;

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 black = texelFetch(over_black, p, 0).rgb, grey = texelFetch(over_grey, p, 0).rgb;
    vec3 left = clamp((grey - black) * (255.0 / 128.0), 0.0, 1.0);

    o_color = vec4(clamp(texelFetch(scene, p, 0).rgb, 0.0, 1.0) * left + black, 1.0);
}
