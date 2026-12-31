// How far each pixel of the title's scene has come since the frame before, for an upscaler:
// the scene's draws again, over its depths, where they are equal. Holes a texture cuts out
// need no texture so: the depth there is of what lies behind.
#version 460
#define MOTION
#include "draw.glsl"

layout(location = 13) in vec3 now;      // own.vert's
layout(location = 14) in vec3 was;

layout(location = 0) out vec2 o_motion;     // where it was less where it is, in pictures
layout(location = 1) out float o_new;       // how little of the frames before counts
layout(location = 2) out float o_depth;     // 1 / w

void main()
{
    float near = gl_FragCoord.w;

#ifdef DEPTH_REPLACE        // as batch.frag has it
    float w = 1.0 / gl_FragCoord.w;
    w += draws[push.index].offset + draws[push.index].slope * max(abs(dFdx(w)), abs(dFdy(w)));
    gl_FragDepth = near = 1.0 / max(w, 1.0);
#endif
    bool known = push.before != ~0u && was.z > 0.0 && now.z > 0.0;
    vec2 by = known ? was.xy / was.z - now.xy / now.z : vec2(0.0);

    known = known && all(lessThan(abs(by), vec2(2.0)));
    o_motion = known ? by : vec2(0.0);
    o_new = known ? 0.0 : 1.0;        // less lets through what lay there before
    o_depth = near;
}
