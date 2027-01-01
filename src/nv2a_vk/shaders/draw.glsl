// One batch's state, as nv2a_vk.c's GpuDraw lays it out (std430). The words
// are the title's own register values unless they say otherwise.
struct Stage {
    uint kind;          // what the image is: 0 none, 1 2D, 2 3D, 3 cube
    uint image;         // into the descriptor array of that kind
    uint smp;
    uint flags;         // 1: alpha kill, 2: the image has four border texels
                        // on each side, 4: depths, 8: four compared, 16: what
                        // is there is 1 over each, 32: read within limits
                        // (nv2a_vk_edges.h)
    vec2 scale;         // coordinates to normalised ones
    vec2 lum;           // bump luminance: scale, offset; or what a depth is
                        // taken times, both of them
    vec4 bump;          // a1 a2 a3 a4 (NV_texture_shader's offset matrix)
};

struct Draw {
    vec4 surface;       // 2 / width, 2 / height, 1 / depth range, point size
    uint color_icw[8], alpha_icw[8], color_ocw[8], alpha_ocw[8];
    uint factor0[8], factor1[8];
    uint final0, final1, final_c0, final_c1;
    uint control, stage_program, other_stage, clip_plane;
    uint flags;         // 1: combiners set up, 2: fog on, 4: flat shading,
                        // 8: the surface has blue first (B8, G8B8)
                        // 16: dithered to five bits, 32: six for green
                        // 64: no specular colour, 128: its alpha is 1
                        // 256: the program's point size, 512: point sprites
                        // 1024: depths take another 2^-64, 2048: and clamp
                        // from bit 12: log2 of the samples of a pixel
                        // from bit 14: cut-outs, 1: as soft as their alpha, 2: an
                        // edge a pixel wide, 3: a test for each sample
                        // from bit 16: the scale in 16ths, or 0
                        // 1 << 24: the depth buffer holds 1 over each depth
                        // 1 << 25: the depth is w, 1 << 26: no w outside `range`
                        // 1 << 27: added here to the faded surface (faded())
                        // 1 << 28: each sample shaded, but as the pixel
                        // 1 << 29: push.projections is set
                        // 1 << 30: `offset` and `slope` are added to each pixel's w
    uint alpha_func;    // 0: no test, else the GL compare function
    uint alpha_ref;
    uint fog_color;
    uint fog_mode;
    float fog0, fog1;
    uint dot_mapping;
    vec3 eye;
    uint shadow_func;
    vec2 range;         // of w
    float offset;       // push.offset
    uint fade_image;    // faded(): the surface before this, among the 2D ones
    uint fade_by;       // what it is taken times, R8G8B8; bit 24: six bits of green
    uint limits;        // where its rectangles' are, in vec4s: one a stage
    float slope;        // a w-buffer's offset by its slope (1 << 30)
    uint moved;         // the scene for an upscaler, right and down: snorm 2x16, of a 256th
                        // of the clip space
    Stage stage[4];
};

layout(std430, set = 0, binding = 0) readonly buffer Draws { Draw draws[]; };
// Back faces have colours of their own.
layout(constant_id = 0) const bool TWO_SIDED = false;

layout(push_constant) uniform Push {
    uint index;         // into draws
    uint vertex;        // program.vert: where its header is, in words
#ifdef OWN_PROGRAM
    uint constants;     // where the title's are, in fours of words
#endif
    // Read for each vertex, so not from a buffer: 2 ms more a frame on an Adreno 740.
    layout(offset = 12) float offset;           // what is added to depths
#ifdef MOTION
    layout(offset = 16) uint before;            // as constants, a frame ago; ~0: none
#else
    layout(offset = 16) vec4 projections[2];    // nv2a_vk_projection.h: two in each
    layout(offset = 48) float lost;
#endif
} push;

// Fog distances past any real one: an infinite distance (W fog on a vertex
// whose RHW is 0, as 2D quads and movies send) and NaN. Small enough that
// interpolating them stays finite.
const float FOG_FAR = 1.0e29, FOG_NONE = 1.0e30, FOG_NAN = -1.0e30;

// The fixed-function fog factor from the interpolated distance, per pixel as
// the console works out EXP and EXP2; the ABS modes take the distance's
// absolute value. The rest as fog_factor() in nv2a_soft.c.
float fog_factor(float d)
{
    uint mode = draws[push.index].fog_mode;
    float a = draws[push.index].fog0, b = draws[push.index].fog1, f;

    if ((draws[push.index].flags & 2u) == 0u || d <= 0.5 * FOG_NAN)
        return 1.0;
    if (d >= 0.5 * FOG_NONE)
        return mode == 0x801u || mode == 0x802u || mode == 0x803u ? 0.0 : 1.0;
    if (mode == 0x802u || mode == 0x803u || mode == 0x804u)
        d = abs(d);
    if (mode == 0x800u || mode == 0x802u)
        f = a + exp2(d * b * 16.0) - 1.5;
    else if (mode == 0x801u || mode == 0x803u)
        f = a + exp2(-d * d * b * b * 32.0) - 1.5;
    else
        f = a + d * b - 1.0;
    return (floatBitsToUint(f) & 0x7FFFFFFFu) > 0x7F800000u ? 1.0 : clamp(f, 0.0, 1.0);
}
