// How far each pixel of the title's scene has come since the frame before, for an upscaler:
// the scene's draws again, over its depths, where they are equal. Holes a texture cuts out
// need no texture so: the depth there is of what lies behind.
#version 460
#define MOTION
#include "draw.glsl"
#include "moved.glsl"

void main()
{
    float near = gl_FragCoord.w;

#ifdef DEPTH_REPLACE        // as batch.frag has it
    float w = 1.0 / gl_FragCoord.w;
    w += draws[push.index].offset + draws[push.index].slope * max(abs(dFdx(w)), abs(dFdy(w)));
    gl_FragDepth = near = 1.0 / max(w, 1.0);
#endif
    moved(near);
}
