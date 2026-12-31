// Vertices made on the CPU (Nv2aVshOutput), positions in pixels: the rectangle a
// clear of some colour channels draws.
#version 460
#include "draw.glsl"
#include "vertex.glsl"

layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 d0;
layout(location = 2) in vec4 d1;
layout(location = 3) in vec4 fog;
layout(location = 4) in vec4 tex[4];
layout(location = 8) in vec4 b0;
layout(location = 9) in vec4 b1;
layout(location = 10) in vec4 size;

void main()
{
    emit(pos, d0, d1, b0, b1, size.x, fog.x, tex);
}
