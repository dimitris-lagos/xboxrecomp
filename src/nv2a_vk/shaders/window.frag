// The picture scaled, then through the display palette as in palette.comp.
#version 460

layout(set = 0, binding = 0) uniform sampler2D picture;
layout(set = 0, binding = 1, std140) uniform Palette {
    uvec4 rgb[64];              // 256 entries, 0x00BBGGRR
};
layout(location = 0) in vec2 at;
layout(location = 0) out vec4 shown;

uint entry(uint i)
{
    return rgb[i >> 2][i & 3u];
}

void main()
{
    uvec3 i = uvec3(clamp(textureLod(picture, at, 0.0).rgb, 0.0, 1.0) * 255.0 + 0.5);

    shown = vec4(float(entry(i.r) & 255u), float(entry(i.g) >> 8 & 255u),
                 float(entry(i.b) >> 16 & 255u), 255.0) / 255.0;
}
