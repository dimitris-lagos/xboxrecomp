// The settings menu (src/video/settings_menu.h) over the finished picture: a
// texel to each of the window's pixels. Its alpha is premultiplied.
#version 460
#extension GL_EXT_samplerless_texture_functions : require

layout(binding = 0) uniform texture2D menu;
layout(push_constant) uniform Push { ivec2 at; };
layout(location = 0) out vec4 colour;

void main()
{
    colour = texelFetch(menu, ivec2(gl_FragCoord.xy) - at, 0);
}
