// A finished picture into the window's image (nv2a_vk_window_draw.c): a strip of four
// corners, over the viewport.
#version 460

layout(push_constant) uniform From {
    vec4 from;                  // the picture's part: left, top, right, bottom
};
layout(location = 0) out vec2 at;

void main()
{
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);

    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
    at = mix(from.xy, from.zw, corner);
}
