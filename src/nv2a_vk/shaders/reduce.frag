// What motion.frag wrote of the title's scene, which has two samples to a pixel's width,
// brought to the picture's size: of the nearest of a pixel's samples.
#version 460

layout(set = 0, binding = 0) uniform sampler2D motion;
layout(set = 0, binding = 1) uniform sampler2D news;
layout(set = 0, binding = 2) uniform sampler2D depth;

layout(push_constant) uniform Push { ivec2 size; };     // the picture's

layout(location = 0) out vec2 o_motion;
layout(location = 1) out float o_new;
layout(location = 2) out float o_depth;

void main()
{
    ivec2 per = max(textureSize(depth, 0) / size, ivec2(1)), at = ivec2(gl_FragCoord.xy) * per;

    o_motion = vec2(0.0);
    o_new = 0.0;
    o_depth = -1.0;
    for (int y = 0; y < per.y; y++)
        for (int x = 0; x < per.x; x++) {
            ivec2 p = at + ivec2(x, y);
            float d = texelFetch(depth, p, 0).x;

            o_new = max(o_new, texelFetch(news, p, 0).x);
            if (d > o_depth) {
                o_depth = d;
                o_motion = texelFetch(motion, p, 0).xy;
            }
        }
}
